// csv_mod.cpp — _csv 模块。

#include "../nat_args.h"
#include "../pyl.h"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace pyl {

namespace {

constexpr uint32_t kCsvNotSet = 0xFFFFFFFFu; // 未设码点（CPython NOT_SET=(Py_UCS4)-1）
constexpr uint32_t kCsvEol = 0xFFFFFFFEu;    // 行界哨兵（CPython EOL=(Py_UCS4)-2）
constexpr int64_t kCsvLimitDefault = 128 * 1024;
// QUOTE_* 序数（quote_styles[] 同序）
constexpr int32_t kQMin = 0, kQAll = 1, kQNonNum = 2, kQNone = 3, kQStrings = 4, kQNotNull = 5;

enum CsvState : uint8_t {
    CSV_START_RECORD,
    CSV_START_FIELD,
    CSV_ESCAPED_CHAR,
    CSV_IN_FIELD,
    CSV_IN_QUOTED_FIELD,
    CSV_ESCAPE_IN_QUOTED_FIELD,
    CSV_QUOTE_IN_QUOTED_FIELD,
    CSV_EAT_CRNL,
    CSV_AFTER_ESCAPED_CRNL
};

// ---------------- 抛错（公共实身 pyl_throw_module_exc；printf 包装留本地） ----
[[noreturn]] static void csv_throw(VM &vm, const char *fmt, ...) {
    char msg[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    pyl_throw_module_exc(vm, "_csv", "Error", "_csv: %s", msg);
}

// PyNumber_Check 近似（QUOTE_NONNUMERIC 判定）：bool/int/BigInt/float/Decimal
static bool csv_is_numeric(Value v) {
    if (v_is_bool(v) || v_is_int(v) || v_is_double(v) || v_is_bigint(v))
        return true;
    return v_is_ptr(v) && v_ptr(v)->tt == T_DECIMAL;
}

static Dict *csv_globals(VM &vm) {
    Value mv = VAL_NONE;
    if (dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "_csv"), &mv) && v_is_ptr(mv) &&
        v_ptr(mv)->tt == T_MODULE)
        return ((Module *)v_ptr(mv))->globals;
    return nullptr;
}

static Dict *csv_registry(VM &vm) {
    Dict *g = csv_globals(vm);
    Value v = VAL_NONE;
    if (g && dict_get_str(vm, ::pyl::root_arg(vm, g), pyl_str_c(vm, "_dialects"), &v) && v_is_ptr(v) &&
        v_ptr(v)->tt == T_DICT)
        return (Dict *)v_ptr(v);
    return nullptr;
}

static int64_t csv_field_limit(VM &vm) {
    Dict *g = csv_globals(vm);
    Value v = VAL_NONE;
    if (g && dict_get_str(vm, ::pyl::root_arg(vm, g), pyl_str_c(vm, "#field_limit"), &v)) {
        int64_t n = kCsvLimitDefault;
        if (v_as_int64(vm, v, &n))
            return n;
    }
    return kCsvLimitDefault;
}

// 码点是否属 lineterminator（CPython PyUnicode_FindChar(lt, c) 同判）
static bool csv_cp_in_lt(CsvDialect *d, uint32_t c) {
    const uint8_t *p = (const uint8_t *)d->lineterminator->data;
    uint32_t n = d->lineterminator->len;
    while (n) {
        uint32_t adv = 0;
        uint32_t lc = pyl_utf8_get(p, n, &adv);
        if (lc == c)
            return true;
        p += adv;
        n -= adv;
    }
    return false;
}

// ---------------- Dialect 构造（CPython dialect_new 同型） ----

// 单码点 str 取值（_set_char / _set_char_or_none 文案对齐；VAL_UNDEF=未给——allow_none 时等同
// None，必填位由调用方先行替换默认值）
static uint32_t csv_set_char(VM &vm, Value v, const char *name, bool allow_none) {
    if (v == VAL_UNDEF || v_is_none(v)) {
        if (allow_none)
            return kCsvNotSet;
        pyl_error(vm, EXC_TYPE, "\"%s\" must be string, not NoneType", name);
    }
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "\"%s\" must be string or None, not %s", name, pyl_type_name(vm, v));
    Str *s = (Str *)v_ptr(v);
    if (pyl_str_cplen_vm(vm, s) != 1)
        pyl_error(vm, EXC_TYPE, "\"%s\" must be a 1-character string", name);
    uint32_t adv = 0;
    return pyl_utf8_get((const uint8_t *)s->data, s->len, &adv);
}

static bool csv_set_bool(VM &vm, Value v, bool dflt) {
    if (v == VAL_UNDEF)
        return dflt; // 未给走默认；显式 None → False（CPython IsTrue(None)）
    return pyl_truthy(vm, v);
}

// 未知 kw 检查（native 侧不代为校验——文案对齐 PyArg "unexpected keyword"）
static void csv_kw_check(VM &vm, Handle<Dict> kw, const char *fn) {
    if (!kw)
        return;
    static const char *kAllow[] = {"dialect",   "delimiter", "doublequote",      "escapechar", "lineterminator",
                                   "quotechar", "quoting",   "skipinitialspace", "strict",     nullptr};
    for (uint32_t i = 0; i < kw->esize; i++) {
        Entry &e = kw->entries[i];
        if (e.k == VAL_UNDEF)
            continue;
        // 审计-15 H-29：非 str 关键字键不得强转 Str* 解引用。
        if (!(v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "%s() keywords must be strings", fn);
        Str *k = (Str *)v_ptr(e.k);
        bool ok = false;
        for (int j = 0; kAllow[j]; j++)
            if (k->len == strlen(kAllow[j]) && memcmp(k->data, kAllow[j], k->len) == 0) {
                ok = true;
                break;
            }
        if (!ok)
            pyl_error(vm, EXC_TYPE, "%s() got an unexpected keyword argument '%.*s'", fn, (int)k->len, k->data);
    }
}

static bool csv_kw_has(const char *name, Handle<Dict> kw) {
    if (!kw)
        return false;
    uint32_t n = (uint32_t)strlen(name);
    for (uint32_t i = 0; i < kw->esize; i++) {
        Entry &e = kw->entries[i];
        if (e.k == VAL_UNDEF)
            continue;
        if (!(v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR))
            continue; // H-29：非 str 键跳过
        Str *k = (Str *)v_ptr(e.k);
        if (k->len == n && memcmp(k->data, name, n) == 0)
            return true;
    }
    return false;
}

static bool csv_kw_get(VM &vm, Handle<Dict> kw, const char *name, Value *out) {
    *out = VAL_UNDEF;
    if (!kw)
        return false;
    return dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, name), out);
}

static bool csv_kw_any_of_eight(Handle<Dict> kw) {
    static const char *kEight[] = {"delimiter", "doublequote",      "escapechar", "lineterminator", "quotechar",
                                   "quoting",   "skipinitialspace", "strict",     nullptr};
    for (int i = 0; kEight[i]; i++)
        if (csv_kw_has(kEight[i], kw))
            return true;
    return false;
}

// str 名 → 注册表实例；其余原样（VAL_UNDEF 直通）
static Value csv_base_resolve(VM &vm, Value base) {
    if (v_is_ptr(base) && v_ptr(base)->tt == T_STR) {
        Dict *reg = csv_registry(vm);
        Value dv = VAL_NONE;
        if (!reg || !dict_get_str(vm, ::pyl::root_arg(vm, reg), (Str *)v_ptr(base), &dv))
            csv_throw(vm, "unknown dialect");
        return dv;
    }
    return base;
}

// core：base（VAL_UNDEF=纯默认）+ kw 八名覆盖 → 新建 CsvDialect。
static Value csv_make_dialect(VM &vm, Value base, Handle<Dict> kw) {
    if (v_is_ptr(base) && v_ptr(base)->tt == T_CSVDIALECT && !csv_kw_any_of_eight(kw))
        return base;
    base = csv_base_resolve(vm, base);
    Root<Value> lp_base(RootLocalTag{}, vm, base);
    // kw 经 Handle 槽自动更新（取值循环里的属性读取可触发 GC）

    // 取值序：kw 覆盖 > base 属性（trygetattr）> 内置默认（CPython DIALECT_GETATTR 同序）
    // 只用槽保存，不留裸 Value 数组：后面的属性读取/真值判定可跑用户代码并搬迁前面取到的值，
    // 裸元素不会随 GC 更新（旧版靠 scope.pin 保活，但读回时仍是 from-space 旧地址）。
    RootScope scope(vm);
    static const char *kNames[8] = {"delimiter", "doublequote", "escapechar",       "lineterminator",
                                    "quotechar", "quoting",     "skipinitialspace", "strict"};
    bool from_kw[8] = {false, false, false, false, false, false, false, false};
    RootScope::Slot vs[8];
    for (int i = 0; i < 8; i++)
        vs[i] = scope.slot(VAL_UNDEF);
    auto V = [&](int i) -> Value { return scope.get(vs[i]); };
    for (int i = 0; i < 8; i++) { // nogc: 至多 8 轮（参数个数，表增长以 8 为界）；取到的值立即进槽
        Value got = VAL_UNDEF;
        if (csv_kw_get(vm, kw, kNames[i], &got) && got != VAL_UNDEF)
            from_kw[i] = true;
        if (!from_kw[i] && base != VAL_UNDEF) {
            Value tmp = VAL_NONE;
            got = VAL_UNDEF;
            // native Dialect base 走拦截函数直读（pyl_trygetattr 只认 INSTANCE/TYPE/ MODULE+方法表——native
            // 数据属性梯不在其内，误信即全默认）
            if (v_is_ptr(base) && v_ptr(base)->tt == T_CSVDIALECT) {
                if (csv_dialect_getattr(vm, (CsvDialect *)v_ptr(base), pyl_str_c(vm, kNames[i]), &tmp))
                    got = tmp;
            } else if (pyl_trygetattr(vm, base, pyl_str_c(vm, kNames[i]), &tmp)) {
                got = tmp;
            }
        }
        scope.set(vs[i], got); // 取值即钉；槽是唯一真相
    }
    // 内置默认（显式 None 不替换——交由 csv_set_char 按各字段规则报错）
    if (V(0) == VAL_UNDEF)
        scope.set(vs[0], v_ptrv(pyl_str_c(vm, ","))); // delimiter
    if (V(4) == VAL_UNDEF)
        scope.set(vs[4], v_ptrv(pyl_str_c(vm, "\""))); // quotechar
    if (V(3) == VAL_UNDEF)
        scope.set(vs[3], v_ptrv(pyl_str_c(vm, "\r\n"))); // lineterminator

    // 校验与提取（全部在 alloc 前完成——构造窗内只余纯存储）。每次读都从槽重取：
    // csv_set_bool / v_as_int64 可跑 __bool__/__index__，期间早先取到的值可能已被搬迁。
    uint32_t delim = csv_set_char(vm, V(0), "delimiter", false);
    bool dbl = csv_set_bool(vm, V(1), true);
    uint32_t esc = csv_set_char(vm, V(2), "escapechar", true);
    uint32_t quote = csv_set_char(vm, V(4), "quotechar", true);
    bool skip = csv_set_bool(vm, V(6), false);
    bool strict = csv_set_bool(vm, V(7), false);
    if (!(v_is_ptr(V(3)) && v_ptr(V(3))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "lineterminator must be set");
    int64_t q = kQMin;
    if (V(5) != VAL_UNDEF) {
        if (!v_as_int64(vm, V(5), &q))
            pyl_error(vm, EXC_TYPE, "\"quoting\" must be an integer");
        if (q < kQMin || q > kQNotNull)
            pyl_error(vm, EXC_TYPE, "bad \"quoting\" value");
    }
    // quotechar=None 且 quoting 未显式给 → QUOTE_NONE（CPython py2.3 兼容特例）
    if (quote == kCsvNotSet && V(5) == VAL_UNDEF)
        q = kQNone;
    if (q != kQNone && quote == kCsvNotSet)
        pyl_error(vm, EXC_TYPE, "quotechar must be set if quoting enabled");
    if (delim == kCsvNotSet)
        pyl_error(vm, EXC_TYPE, "\"delimiter\" must be a 1-character string");

    CsvDialect *d = (CsvDialect *)gc_alloc(vm, T_CSVDIALECT, sizeof(CsvDialect));
    d->lineterminator = nullptr; // 先清：R11 gc_alloc 不清零；遍历/释放钩子对空字段判空
    d->delimiter = delim;
    d->quotechar = quote;
    d->escapechar = esc;
    d->doublequote = dbl ? 1 : 0;
    d->skipinitialspace = skip ? 1 : 0;
    d->strict = strict ? 1 : 0;
    d->quoting = (int32_t)q;
    d->lineterminator = (Str *)v_ptr(V(3));
    gc_barrier(vm, (GCObject *)d, V(3)); // d 新建（屏为 no-op）——与字段写纪律同型保留
    return v_ptrv(d);                    // 取值窗由作用域回收（d 由 rd 钉至返回）
}

// reader/writer/Dialect/register_dialect 共用入口
static Value csv_resolve_dialect(VM &vm, uint32_t args_base, int nargs, int dial_slot, Handle<Dict> kw, bool has_dial,
                                 bool dflt_excel) {
    csv_kw_check(vm, kw, "dialect");
    Value base = VAL_UNDEF;
    if (has_dial) {
        base = ARG(dial_slot);
    } else {
        Value v = VAL_UNDEF;
        if (csv_kw_get(vm, kw, "dialect", &v) && !v_is_none(v))
            base = v;
    }
    if (base == VAL_UNDEF && dflt_excel)
        base = v_ptrv(pyl_str_c(vm, "excel"));
    return csv_make_dialect(vm, base, kw);
}

// ---------------- reader 状态机 ----

static void csv_parse_reset(VM &vm, CsvReader *r) {
    // 字段表逐行重建：fresh list 即刻入 reader 字段位
    r->fields = v_ptrv(pyl_new_list(vm));
    // 🔴写屏：reader 迭代多轮后可已 OLD
    gc_barrier(vm, (GCObject *)r, r->fields);
    r->field_len = 0;
    r->field_blen = 0;
    r->state = CSV_START_RECORD;
    r->numeric_field = 0;
}

static void csv_save_field(VM &vm, CsvReader *r) {
    // 数值态先转换（field 缓冲在转换报错路径仍完整——报错文案可用）
    Value fv = VAL_NONE;
    if (r->numeric_field) {
        double d = 0;
        if (!str_to_double((const char *)r->field, r->field_blen, &d))
            pyl_error(vm, EXC_VALUE, "could not convert string to float: '%.*s'", (int)r->field_blen,
                      (const char *)r->field);
        fv = v_dblv(d);
    } else {
        fv = v_ptrv(pyl_str_raw(vm, (const char *)r->field, r->field_blen));
    }
    r->field_len = 0;
    r->field_blen = 0;
    r->numeric_field = 0;
    list_push(vm, (List *)v_ptr(r->fields), fv);
}

// 入码点：src/adv = 原行字节切片（EOL 哨兵传 nullptr/0 → 按 c 编码写入）
static void csv_add_char(VM &vm, CsvReader *r, uint32_t c, const uint8_t *src, uint32_t adv, int64_t limit) {
    if ((int64_t)r->field_len >= limit)
        csv_throw(vm, "field larger than field limit (%ld)", (long)limit);
    if ((uint64_t)r->field_blen + 4 > r->field_cap) {
        // 容量按 64 位算并设硬上限
        uint64_t nc = r->field_cap ? (uint64_t)r->field_cap * 2 : 4096;
        if (nc > 0x7FFFFFFFull)
            csv_throw(vm, "field too large");
        r->field = (uint8_t *)pyl_realloc_checked(vm, r->field, r->field_cap, (uint32_t)nc);
        r->field_cap = (uint32_t)nc;
    }
    if (src && adv) {
        memcpy(r->field + r->field_blen, src, adv);
        r->field_blen += adv;
    } else {
        char nb[4];
        uint32_t bn = pyl_utf8_enc(nb, c);
        memcpy(r->field + r->field_blen, nb, bn);
        r->field_blen += bn;
    }
    r->field_len++;
}

// _csv.c parse_process_char 逐态移植（含 kCsvEol 哨兵——行界与转义态的 EOL→'\n'语义在各态内自处理）
static void csv_process_char(VM &vm, CsvReader *r, CsvDialect *d, uint32_t c, const uint8_t *src, uint32_t adv,
                             int64_t limit) {
    switch (r->state) {
    case CSV_START_RECORD:
        if (c == kCsvEol)
            return; // 空行 → 本"行"产出 []（外层 do-while 退出条件）
        if (c == '\n' || c == '\r') {
            r->state = CSV_EAT_CRNL;
            return;
        }
        r->state = CSV_START_FIELD;
        [[fallthrough]];
    case CSV_START_FIELD:
        if (c == '\n' || c == '\r' || c == kCsvEol) {
            csv_save_field(vm, r); // 空字段收尾
            r->state = (c == kCsvEol) ? CSV_START_RECORD : CSV_EAT_CRNL;
        } else if (c == d->quotechar && d->quoting != kQNone) {
            r->state = CSV_IN_QUOTED_FIELD;
        } else if (c == d->escapechar) {
            if (d->quoting == kQNonNum)
                r->numeric_field = 1;
            r->state = CSV_ESCAPED_CHAR;
        } else if (c == ' ' && d->skipinitialspace) {
            // 忽略字段首空格
        } else if (c == d->delimiter) {
            csv_save_field(vm, r);
        } else {
            if (d->quoting == kQNonNum)
                r->numeric_field = 1;
            csv_add_char(vm, r, c, src, adv, limit);
            r->state = CSV_IN_FIELD;
        }
        return;
    case CSV_ESCAPED_CHAR:
        if (c == '\n' || c == '\r') {
            csv_add_char(vm, r, c, nullptr, 0, limit);
            r->state = CSV_AFTER_ESCAPED_CRNL;
            return;
        }
        if (c == kCsvEol)
            c = '\n';
        csv_add_char(vm, r, c, nullptr, 0, limit);
        r->state = CSV_IN_FIELD;
        return;
    case CSV_AFTER_ESCAPED_CRNL:
        if (c == kCsvEol)
            return;
        [[fallthrough]];
    case CSV_IN_FIELD:
        if (c == '\n' || c == '\r' || c == kCsvEol) {
            csv_save_field(vm, r);
            r->state = (c == kCsvEol) ? CSV_START_RECORD : CSV_EAT_CRNL;
        } else if (c == d->escapechar) {
            r->state = CSV_ESCAPED_CHAR;
        } else if (c == d->delimiter) {
            csv_save_field(vm, r);
            r->state = CSV_START_FIELD;
        } else {
            csv_add_char(vm, r, c, src, adv, limit);
        }
        return;
    case CSV_IN_QUOTED_FIELD:
        if (c == kCsvEol)
            return; // 引号内换行：静默跨行
        if (c == d->escapechar) {
            r->state = CSV_ESCAPE_IN_QUOTED_FIELD;
        } else if (c == d->quotechar && d->quoting != kQNone) {
            r->state = d->doublequote ? CSV_QUOTE_IN_QUOTED_FIELD : CSV_IN_FIELD;
        } else {
            csv_add_char(vm, r, c, src, adv, limit);
        }
        return;
    case CSV_ESCAPE_IN_QUOTED_FIELD:
        if (c == kCsvEol)
            c = '\n';
        csv_add_char(vm, r, c, nullptr, 0, limit);
        r->state = CSV_IN_QUOTED_FIELD;
        return;
    case CSV_QUOTE_IN_QUOTED_FIELD:
        if (d->quoting != kQNone && c == d->quotechar) {
            csv_add_char(vm, r, c, nullptr, 0, limit); // "" → "
            r->state = CSV_IN_QUOTED_FIELD;
        } else if (c == d->delimiter) {
            csv_save_field(vm, r);
            r->state = CSV_START_FIELD;
        } else if (c == '\n' || c == '\r' || c == kCsvEol) {
            csv_save_field(vm, r);
            r->state = (c == kCsvEol) ? CSV_START_RECORD : CSV_EAT_CRNL;
        } else if (!d->strict) {
            csv_add_char(vm, r, c, src, adv, limit);
            r->state = CSV_IN_FIELD;
        } else {
            char db[5], qb[5];
            uint32_t dn = pyl_utf8_enc(db, d->delimiter);
            uint32_t qn = pyl_utf8_enc(qb, d->quotechar);
            db[dn] = 0;
            qb[qn] = 0;
            csv_throw(vm, "'%s' expected after '%s'", db, qb);
        }
        return;
    case CSV_EAT_CRNL:
        if (c == '\n' || c == '\r')
            return;
        if (c == kCsvEol) {
            r->state = CSV_START_RECORD;
            return;
        }
        csv_throw(vm, "new-line character seen in unquoted field - "
                      "do you need to open the file with newline=''?");
    }
}

// ---------------- writer 两遍 join（_csv.c join_append_data 同型） ----

struct CsvJoin {
    StrBuf *sb = nullptr; // 拼装目标（SbGuard 登记；measure 相位只计数不写）
    uint32_t len = 0;     // 字节计（两相位共用——copy 相位 len 增量与 measure 一致）
    int num_fields = 0;
};

static void csv_j_put(VM &vm, CsvJoin *j, bool copy, const char *p, uint32_t n) {
    if (copy)
        j->sb->put(vm, p, n);
    j->len += n;
}

static void csv_j_putcp(VM &vm, CsvJoin *j, bool copy, uint32_t cp) {
    char b[4];
    uint32_t n = pyl_utf8_enc(b, cp);
    csv_j_put(vm, j, copy, b, n);
}

// 单字段单相位（_csv.c join_append_data 同型）：measure 相位定 quoted/长度，copy 相位发首引号与字节。
static void csv_join_field(VM &vm, CsvDialect *d, CsvJoin *j, Str *field, bool *quoted, bool copy_phase) {
    if (j->num_fields > 0)
        csv_j_putcp(vm, j, copy_phase, d->delimiter);
    if (copy_phase && *quoted)
        csv_j_putcp(vm, j, copy_phase, d->quotechar);
    if (field) {
        const uint8_t *p = (const uint8_t *)field->data;
        uint32_t n = field->len;
        while (n) { // nogc: 环内不产 GC 对象，csv_throw 只在出错路径
            uint32_t adv = 0;
            uint32_t c = pyl_utf8_get(p, n, &adv);
            bool special = c == d->delimiter || c == d->escapechar || c == d->quotechar || c == '\n' || c == '\r' ||
                           csv_cp_in_lt(d, c);
            if (special) {
                bool want_escape = false;
                if (d->quoting == kQNone) {
                    want_escape = true;
                } else {
                    if (c == d->quotechar) {
                        if (d->doublequote)
                            csv_j_putcp(vm, j, copy_phase, d->quotechar); // "" 双写
                        else
                            want_escape = true;
                    } else if (c == d->escapechar) {
                        want_escape = true;
                    }
                    if (!want_escape)
                        *quoted = true;
                }
                if (want_escape) {
                    if (d->escapechar == kCsvNotSet)
                        csv_throw(vm, "need to escape, but no escapechar set");
                    csv_j_putcp(vm, j, copy_phase, d->escapechar);
                }
            }
            csv_j_put(vm, j, copy_phase, (const char *)p, adv);
            p += adv;
            n -= adv;
        }
    }
    if (*quoted) {
        if (copy_phase)
            csv_j_putcp(vm, j, copy_phase, d->quotechar);
        else {
            char b[4];
            uint32_t qn = pyl_utf8_enc(b, d->quotechar);
            j->len += 2 * qn; // 首尾两引号（measure 只计数——首引号由 copy 相位按终态补发）
        }
    }
}

// 单字段封装（空字段+空格分隔符规则 + measure→copy 两相位 + num_fields 递增）。
static void csv_join_append(VM &vm, CsvDialect *d, CsvJoin *j, Str *field, bool quoted) {
    uint32_t flen = field ? field->len : 0;
    if (!flen && d->delimiter == ' ' && d->skipinitialspace) {
        if (d->quoting == kQNone || (field == nullptr && (d->quoting == kQStrings || d->quoting == kQNotNull)))
            csv_throw(vm, "empty field must be quoted if delimiter is a space "
                          "and skipinitialspace is true");
        quoted = true;
    }
    csv_join_field(vm, d, j, field, &quoted, false);
    csv_join_field(vm, d, j, field, &quoted, true);
    j->num_fields++;
}

// writerow 主体（wself=T_CSVWRITER；返回 write 返回值）
static Value csv_writerow_val(VM &vm, Value wself, Value seq) {
    CsvWriter *w = (CsvWriter *)v_ptr(wself);
    CsvDialect *d = (CsvDialect *)v_ptr(w->dialect);

    // 可迭代性：TypeError → csv.Error（CPython GetIter 失败转 Error "iterable expected"）
    Value it = VAL_NONE;
    Root<Value> lp_seq(RootLocalTag{}, vm, seq);
    {
        Coroutine *volatile entry_co = vm.co;
        CallInfo *volatile entry_ci = vm.co->ci;
        uint32_t volatile entry_top = vm.co->stack_top;
        uint32_t volatile entry_roots_n = vm.co->roots_n;
        uint32_t volatile pause_d0 = vm.pause_n;
        uint32_t volatile addr_root_n0 = vm.addr_root_n;
        try {
            it = pyl_getiter(vm, seq);
        } catch (const PylThrown &) {
            pyl_land_recover(vm, entry_co, entry_ci, entry_top, entry_roots_n, pause_d0, addr_root_n0);
            if (exc_is(vm, vm.err, EXC_TYPE)) {
                vm.err = VAL_NONE;
                vm.err_pending = 0;
                csv_throw(vm, "iterable expected, not %s", pyl_type_name(vm, seq));
            }
            throw;
        } catch (...) {
            // L20：非 PylThrown（bad_alloc 等）也必须恢复落点
            pyl_land_recover(vm, entry_co, entry_ci, entry_top, entry_roots_n, pause_d0, addr_root_n0);
            throw;
        }
    }
    Root<Value> ipin(vm, it); // 迭代器建即钉（容器源=现造 T_ITER）——早于 StrBuf 登记与 IterGuard 构造

    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    CsvJoin j = {&sb, 0, 0};
    bool null_field = false;
    {
        IterGuard ig(vm, it); // 迭代器+当前元素双根（元素槽兼承 strvalue 产物）
        Value fv = VAL_NONE;
        while (true) {
            // 迭代器/当前元素由 IterGuard 挂根；本轮取值前完成。
            if (!ig.next(&fv))
                break;
            bool quoted = false;
            null_field = v_is_none(fv);
            switch (d->quoting) {
            case kQNonNum:
                quoted = !csv_is_numeric(fv);
                break;
            case kQAll:
                quoted = true;
                break;
            case kQStrings:
                quoted = v_is_ptr(fv) && v_ptr(fv)->tt == T_STR;
                break;
            case kQNotNull:
                quoted = !v_is_none(fv);
                break;
            default:
                quoted = false;
                break;
            }
            Str *fs = nullptr;
            if (v_is_ptr(fv) && v_ptr(fv)->tt == T_STR) {
                fs = (Str *)v_ptr(fv);
            } else if (!null_field) {
                Value sv = v_ptrv(pyl_strvalue(vm, fv));
                ig.rebind(sv); // __str__ 产物顶替元素入根（跨 join 扩容窗）
                fs = (Str *)v_ptr(sv);
            }
            csv_join_append(vm, d, &j, fs, quoted);
        }
    }
    // 单一空字段规则（num_fields>0 而 len==0："" 被首引号规则吞掉 → 降计重发）
    if (j.num_fields > 0 && j.len == 0) {
        if (d->quoting == kQNone || (null_field && (d->quoting == kQStrings || d->quoting == kQNotNull)))
            csv_throw(vm, "single empty field record must be quoted");
        j.num_fields--;
        csv_join_append(vm, d, &j, nullptr, true);
    }
    // 行终结符（直接 copy 追加——字段两相位已在 join_append 内完成）
    csv_j_put(vm, &j, true, d->lineterminator->data, d->lineterminator->len);

    Str *line = sb.finish(vm, false);
    Root<Value> lp(vm, v_ptrv(line)); // fresh 行串跨 pyl_call 窗
    Value wv = w->write;              // 只作为被调函数传出：pyl_call 入口先压栈成根，无需挂根（R17）
    Value args[1] = {v_ptrv(line)};
    return pyl_call(vm, wv, args, 1);
}

// ---------------- 模块函数 ----

static Value csv_reader_fn(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "reader() expects an iterable");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "reader() takes at most 2 arguments");
    Value dialv = csv_resolve_dialect(vm, args_base, nargs, 1, kw, nargs > 1, true);
    // 🔴构造窗（stress 实证）：T_CSVDIALECT 结构非移动，keep_nonmoving 只保活到 reader 字段接管。
    RootScope scope(vm);
    CsvDialect *dial = scope.keep_nonmoving(v_is_ptr(dialv) ? (CsvDialect *)v_ptr(dialv) : nullptr);
    Value it = pyl_getiter(vm, ARG(0)); // 非可迭代 → TypeError（CPython 同）
    CsvReader *r = (CsvReader *)gc_alloc(vm, T_CSVREADER, sizeof(CsvReader));
    r->input_iter = VAL_NONE; // 先清：R11 半建窗
    r->dialect = VAL_NONE;
    r->fields = VAL_NONE;
    r->field = nullptr;
    r->field_cap = 0;
    r->field_len = 0;
    r->field_blen = 0;
    r->state = CSV_START_RECORD;
    r->numeric_field = 0;
    r->line_num = 0;
    r->iter_seq = 0;
    r->input_iter = it;
    gc_barrier(vm, (GCObject *)r, it);
    r->dialect = dial ? v_ptrv(dial) : VAL_NONE;
    gc_barrier(vm, (GCObject *)r, r->dialect);
    r->fields = v_ptrv(pyl_new_list(vm));
    gc_barrier(vm, (GCObject *)r, r->fields);
    return v_ptrv(r);
}

// n_callable 同型（write 方法可调用判定）
static bool csv_is_callable(VM &vm, Value v) {
    if (!v_is_ptr(v))
        return false;
    switch (v_ptr(v)->tt) {
    case T_NATIVE:
    case T_FUNCTION:
    case T_BOUND:
    case T_TYPE:
    case T_WRAPPER:
        if (v_ptr(v)->tt == T_WRAPPER && ((Wrapper *)v_ptr(v))->kind == W_PROPERTY)
            return false;
        return true;
    case T_INSTANCE: {
        Instance *in = (Instance *)v_ptr(v);
        return type_find_attr(vm, in->type, pyl_str_c(vm, "__call__")) != VAL_UNDEF;
    }
    default:
        return false;
    }
}

static Value csv_writer_fn(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "writer() expects a file-like object");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "writer() takes at most 2 arguments");
    Value dialv = csv_resolve_dialect(vm, args_base, nargs, 1, kw, nargs > 1, true);
    // 🔴构造窗（同 csv_reader_fn）：T_CSVDIALECT 非移动，keep_nonmoving 只保活。
    RootScope scope(vm);
    CsvDialect *dial = scope.keep_nonmoving(v_is_ptr(dialv) ? (CsvDialect *)v_ptr(dialv) : nullptr);
    Value wv = VAL_NONE;
    if (!pyl_trygetattr(vm, ARG(0), pyl_str_c(vm, "write"), &wv) || !csv_is_callable(vm, wv))
        pyl_error(vm, EXC_TYPE, "argument 1 must have a \"write\" method");
    CsvWriter *w = (CsvWriter *)gc_alloc(vm, T_CSVWRITER, sizeof(CsvWriter));
    w->write = VAL_NONE; // 先清：R11 半建窗
    w->dialect = VAL_NONE;
    w->write = wv;
    gc_barrier(vm, (GCObject *)w, wv);
    w->dialect = dial ? v_ptrv(dial) : VAL_NONE;
    gc_barrier(vm, (GCObject *)w, w->dialect);
    return v_ptrv(w);
}

static Value csv_register_dialect_fn(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1 || nargs > 2)
        pyl_error(vm, EXC_TYPE, "register_dialect() takes 1 or 2 arguments");
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "dialect name must be a string");
    csv_kw_check(vm, kw, "register_dialect");
    Value base = VAL_UNDEF;
    if (nargs > 1) {
        base = ARG(1);
    } else {
        Value v = VAL_UNDEF;
        if (csv_kw_get(vm, kw, "dialect", &v) && !v_is_none(v))
            base = v;
    }
    base = csv_base_resolve(vm, base);
    Root<Value> lp_base(RootLocalTag{}, vm, base);
    Value dv = csv_make_dialect(vm, base, kw);
    Dict *reg = csv_registry(vm);
    if (!reg)
        pyl_error(vm, EXC_RUNTIME, "_csv module not registered");
    // 自定义构造产物是 T_CSVDIALECT（非移动）：挂根保活即可，入表不须槽重取。
    RootScope scope(vm);
    CsvDialect *dial = scope.keep_nonmoving(v_is_ptr(dv) ? (CsvDialect *)v_ptr(dv) : nullptr);
    dict_set(vm, ::pyl::root_arg(vm, reg), ARG(0), dial ? v_ptrv(dial) : VAL_NONE);
    return VAL_NONE;
}

static Value csv_unregister_dialect_fn(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "unregister_dialect() takes 1 argument");
    Dict *reg = csv_registry(vm);
    if (!reg || !dict_del(vm, ::pyl::root_arg(vm, reg), ARG(0)))
        csv_throw(vm, "unknown dialect");
    return VAL_NONE;
}

static Value csv_get_dialect_fn(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "get_dialect() takes 1 argument");
    Dict *reg = csv_registry(vm);
    Value dv = VAL_NONE;
    if (!reg || !dict_get(vm, ::pyl::root_arg(vm, reg), ARG(0), &dv))
        csv_throw(vm, "unknown dialect");
    return dv;
}

static Value csv_list_dialects_fn(VM &vm, uint32_t, int, Handle<Dict>) {
    List *out = pyl_new_list(vm);
    Dict *reg = csv_registry(vm);
    if (reg) {
        for (uint32_t i = 0; i < reg->esize; i++) {
            Entry &e = reg->entries[i];
            if (e.k == VAL_UNDEF)
                continue;
            list_push(vm, out, e.k);
        }
    }
    return v_ptrv(out);
}

static Value csv_field_size_limit_fn(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (kw && kw->elive)
        pyl_error(vm, EXC_TYPE, "field_size_limit() takes no keyword arguments");
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "field_size_limit() takes at most 1 argument");
    int64_t old = csv_field_limit(vm);
    if (nargs == 1) {
        int64_t n = 0;
        if (!v_as_int64(vm, ARG(0), &n))
            pyl_error(vm, EXC_TYPE, "limit must be an integer");
        Dict *g = csv_globals(vm);
        if (!g)
            pyl_error(vm, EXC_RUNTIME, "_csv module not registered");
        dict_set_str(vm, ::pyl::root_arg(vm, g), pyl_str_c(vm, "#field_limit"), pyl_int(vm, n));
    }
    return pyl_int(vm, old);
}

// ---------------- 方法（PK_CSVWRITER） ----

static Value csv_w_writerow(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (kw && kw->elive)
        pyl_error(vm, EXC_TYPE, "writerow() takes no keyword arguments");
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "writerow() takes exactly one argument");
    return csv_writerow_val(vm, ARG(0), ARG(1));
}

static Value csv_w_writerows(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (kw && kw->elive)
        pyl_error(vm, EXC_TYPE, "writerows() takes no keyword arguments");
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "writerows() takes exactly one argument");
    IterGuard ig(vm, ARG(1)); // 外层行迭代（行元素槽跨 writerow 重入钉住）
    Value row = VAL_NONE;
    while (true) {
        if (!ig.next(&row))
            break;
        csv_writerow_val(vm, ARG(0), row);
    }
    return VAL_NONE;
}

// ---------------- 注册 ----
static void csv_mod_fn(VM &vm, Module *m, const char *name, NativeFn fn) {
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), name, fn);
}

static void csv_method(VM &vm, PrimKind k, const char *name, NativeFn fn) {
    reg_method(vm, k, name, fn); // 唯一实身（methods.cpp）
}

} // namespace

// ================= 对外面（pyl.h 声明；object.cpp/vm.cpp 咽喉点委托） =================

// Dialect 构造（vm.cpp prim_type_call PK_CSVDIALECT 分发）
Value csv_dialect_construct(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return csv_resolve_dialect(vm, args_base, nargs, 0, kw, nargs >= 1, false);
}

// Dialect 只读属性（object.cpp pyl_getattr 咽喉点；false = 落方法表/报缺）
bool csv_dialect_getattr(VM &vm, CsvDialect *d, Str *name, Value *out) {
    const char *n = name->data;
    char buf[4];
    if (!strcmp(n, "delimiter")) {
        if (d->delimiter == kCsvNotSet) {
            *out = VAL_NONE;
            return true;
        }
        *out = v_ptrv(pyl_str_new(vm, buf, pyl_utf8_enc(buf, d->delimiter), false));
        return true;
    }
    if (!strcmp(n, "quotechar")) {
        if (d->quotechar == kCsvNotSet) {
            *out = VAL_NONE;
            return true;
        }
        *out = v_ptrv(pyl_str_new(vm, buf, pyl_utf8_enc(buf, d->quotechar), false));
        return true;
    }
    if (!strcmp(n, "escapechar")) {
        if (d->escapechar == kCsvNotSet) {
            *out = VAL_NONE;
            return true;
        }
        *out = v_ptrv(pyl_str_new(vm, buf, pyl_utf8_enc(buf, d->escapechar), false));
        return true;
    }
    if (!strcmp(n, "lineterminator")) {
        *out = v_ptrv(d->lineterminator);
        return true;
    }
    if (!strcmp(n, "quoting")) {
        *out = pyl_int(vm, d->quoting);
        return true;
    }
    if (!strcmp(n, "doublequote")) {
        *out = d->doublequote ? VAL_TRUE : VAL_FALSE;
        return true;
    }
    if (!strcmp(n, "skipinitialspace")) {
        *out = d->skipinitialspace ? VAL_TRUE : VAL_FALSE;
        return true;
    }
    if (!strcmp(n, "strict")) {
        *out = d->strict ? VAL_TRUE : VAL_FALSE;
        return true;
    }
    return false;
}

// reader 前进（object.cpp pyl_iternext 分支委托；调用方已 Root<Value> 钉 reader）
bool csv_reader_next(VM &vm, Value reader, Value *out) {
    CsvReader *r = (CsvReader *)v_ptr(reader);
    CsvDialect *d = (CsvDialect *)v_ptr(r->dialect);
    int64_t limit = csv_field_limit(vm);
    csv_parse_reset(vm, r);
    // 重入检测用序号而不是 fields 的地址：fields 是可搬 List，GC 会改写 reader 里的值，
    // 地址比较会把正常搬迁误判成重入。
    uint32_t my_seq = ++r->iter_seq;
    Value lineobj = VAL_NONE;
    while (true) {
        // input_iter 从 reader 字段现取：pyl_iternext 期间 GC 可能已把可搬对象改写
        bool got = pyl_iternext(vm, r->input_iter, &lineobj);
        if (r->iter_seq != my_seq || !(v_is_ptr(r->fields) && v_ptr(r->fields)->tt == T_LIST))
            csv_throw(vm, "reentrant call inside csv.reader.__next__");
        if (!got) {
            // 输入尽头：未完字段按 strict 抛/宽松收尾（CPython Reader_iternext 同型）
            if (r->field_len != 0 || r->state == CSV_IN_QUOTED_FIELD) {
                if (d->strict)
                    csv_throw(vm, "unexpected end of data");
                csv_save_field(vm, r);
                break;
            }
            return false; // 干净耗尽
        }
        Root<Value> lp(vm, lineobj); // 行串跨本行处理内分配（字段串/表扩容）挂根
        if (!(v_is_ptr(lineobj) && v_ptr(lineobj)->tt == T_STR))
            csv_throw(vm,
                      "iterator should return strings, not %s "
                      "(the file should be opened in text mode)",
                      pyl_type_name(vm, lineobj));
        Str *s = (Str *)v_ptr(lineobj);
        r->line_num++;
        const uint8_t *p = (const uint8_t *)s->data;
        const uint8_t *e = p + s->len;
        // nogc: 逐字符解析不跑用户代码，字段串随 reader 可达——逐字符设释放点只是开销
        while (p < e) {
            uint32_t adv = 0;
            uint32_t c = pyl_utf8_get(p, (uint32_t)(e - p), &adv);
            csv_process_char(vm, r, d, c, p, adv, limit);
            p += adv;
        }
        csv_process_char(vm, r, d, kCsvEol, nullptr, 0, limit); // 行界
        if (r->state == CSV_START_RECORD)
            break;
    }
    *out = r->fields;
    r->fields = VAL_NONE; // 交调用方（值位转移——下一轮 reset 重建）
    return true;
}

// ---------------- 模块注册（vm_bootstrap；re/zlib 同区——Error 类依赖 _prelude） ----
void rt_register_csv(VM &vm) {
    Module *m = (Module *)v_ptr(native_register_module(vm, "_csv"));

    // QUOTE_* 常量（quote_styles[] 同序 0..5）
    static const struct {
        const char *n = nullptr;
        int v;
    } kQuotes[] = {
        {"QUOTE_MINIMAL", 0}, {"QUOTE_ALL", 1},     {"QUOTE_NONNUMERIC", 2},
        {"QUOTE_NONE", 3},    {"QUOTE_STRINGS", 4}, {"QUOTE_NOTNULL", 5},
    };
    for (auto &q : kQuotes)
        dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, q.n), pyl_int(vm, q.v));
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__version__"), v_ptrv(pyl_str_c(vm, "1.0")));
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__doc__"),
                 v_ptrv(pyl_str_c(vm, "CSV parsing and writing (PEP 305 interface)")));

    // 类型对象（vm_create 已建 prim_types）
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "Dialect"), v_ptrv(vm.prim_types[PK_CSVDIALECT]));
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "Reader"), v_ptrv(vm.prim_types[PK_CSVREADER]));
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "Writer"), v_ptrv(vm.prim_types[PK_CSVWRITER]));

    // 注册表 + 字段上限（隐藏键：# 前缀非标识符——属性语法不可达）
    Dict *reg = pyl_new_dict(vm);
    Root<Dict> rreg(vm, reg); // 建即钉：下一行 dict_set 的键实参 pyl_str_c 仍会分配
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "_dialects"), v_ptrv(reg));
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "#field_limit"), pyl_int(vm, kCsvLimitDefault));

    // _csv.Error（继承 Exception；解析/写出失败抛其实例——re.error/zlib.error 同型）
    {
        Value cc = VAL_NONE;
        Str *kcc = pyl_str_c(vm, "__create_class__");
        if (dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), kcc, &cc) && vm.exc_types[EXC_EXCEPTION]) {
            Value bases[1] = {v_ptrv(vm.exc_types[EXC_EXCEPTION])};
            Value args[3];
            // 实参到 pyl_call 入口复制入栈之间只有分配——不是 GC 点，无需挂根（传不钉）
            args[0] = v_ptrv(pyl_str_c(vm, "Error"));
            args[1] = v_ptrv(pyl_new_tuple(vm, bases, 1));
            args[2] = v_ptrv(pyl_new_dict(vm));
            Value cls = pyl_call(vm, cc, args, 3);
            dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "Error"), cls);
        }
    }

    csv_mod_fn(vm, m, "reader", csv_reader_fn);
    csv_mod_fn(vm, m, "writer", csv_writer_fn);
    csv_mod_fn(vm, m, "register_dialect", csv_register_dialect_fn);
    csv_mod_fn(vm, m, "unregister_dialect", csv_unregister_dialect_fn);
    csv_mod_fn(vm, m, "get_dialect", csv_get_dialect_fn);
    csv_mod_fn(vm, m, "list_dialects", csv_list_dialects_fn);
    csv_mod_fn(vm, m, "field_size_limit", csv_field_size_limit_fn);
    csv_method(vm, PK_CSVWRITER, "writerow", csv_w_writerow);
    csv_method(vm, PK_CSVWRITER, "writerows", csv_w_writerows);
}

} // namespace pyl

// csv_core.cpp — _csv.pil 原生核（外置 .pil，C ABI）
// ============================================================================
// 2026-12-23 内核瘦身轮：从内置 src/runtime/csv_mod.cpp 迁出。语言层 stdlib/csv.pyl
// 承担公共 API 形状；本插件提供 _csv 模块的解析/写出状态机与三个插件对象
// （Dialect / reader / writer）。函数名、参数形状与错误文案与内置版保持一致。
// 编译：g++ $PIL_CXXFLAGS -shared src/ext/csv/csv_core.cpp -o build/Lib/_csv.pil
// ============================================================================
#include "host/pylua_ext.h"
#include "host/pylua_ext.hpp"

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <new>
#include <string>

struct ExtFail {};

static constexpr uint32_t kCsvNotSet = 0xFFFFFFFFu; // 未设码点（CPython NOT_SET）
static constexpr uint32_t kCsvEol = 0xFFFFFFFEu;    // 行界哨兵（CPython EOL）
static constexpr int64_t kCsvLimitDefault = 128 * 1024;
static constexpr int32_t kQMin = 0, kQAll = 1, kQNonNum = 2, kQNone = 3, kQStrings = 4, kQNotNull = 5;

static const char *const K_DIALECT_ATTRS[8] = {"delimiter", "doublequote", "escapechar",       "lineterminator",
                                               "quotechar", "quoting",     "skipinitialspace", "strict"};
static const char *const K_ALLOWED_KW[9] = {"dialect",   "delimiter", "doublequote",      "escapechar", "lineterminator",
                                            "quotechar", "quoting",   "skipinitialspace", "strict"};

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

// ---------------- 小工具 ----------------

static uint32_t utf8_get(const uint8_t *p, size_t avail, uint32_t *adv) {
    const uint8_t c = p[0];
    if (c < 0x80) {
        *adv = 1;
        return c;
    }
    if (c >= 0xF5) {
        *adv = 1;
        return 0xFFFD;
    }
    const uint32_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
    if (need == 1 || avail < need) {
        *adv = 1;
        return 0xFFFD;
    }
    uint32_t cp = c & (0xFFu >> (need + 1));
    for (uint32_t i = 1; i < need; i++) {
        const uint8_t cc = p[i];
        if ((cc & 0xC0) != 0x80) {
            *adv = 1;
            return 0xFFFD;
        }
        cp = (cp << 6) | (cc & 0x3F);
    }
    static const uint32_t kMin[5] = {0, 0, 0x80u, 0x800u, 0x10000u};
    if (cp < kMin[need] || (cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu) {
        *adv = need;
        return 0xFFFD;
    }
    *adv = need;
    return cp;
}

static uint32_t utf8_enc(char *buf, uint32_t cp) {
    if (cp < 0x80) {
        buf[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        buf[0] = (char)(0xC0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        buf[0] = (char)(0xE0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    buf[0] = (char)(0xF0 | (cp >> 18));
    buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    buf[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

static std::string cp_to_string(uint32_t cp) {
    char b[4];
    uint32_t n = utf8_enc(b, cp);
    return std::string(b, n);
}

static bool single_codepoint(const char *p, size_t n, uint32_t *out) {
    if (!p || n == 0)
        return false;
    uint32_t adv = 0;
    uint32_t cp = utf8_get((const uint8_t *)p, n, &adv);
    if (adv != n)
        return false;
    *out = cp;
    return true;
}

static bool cp_in_lt(const std::string &lt, uint32_t c) {
    const uint8_t *p = (const uint8_t *)lt.data();
    size_t n = lt.size();
    while (n) {
        uint32_t adv = 0;
        uint32_t lc = utf8_get(p, n, &adv);
        if (lc == c)
            return true;
        p += adv;
        n -= adv;
    }
    return false;
}

static std::string type_name_copy(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v) {
    const char *s = api->type_name(vm, v);
    return s ? std::string(s) : std::string("?");
}

static pyl_value new_str_cp(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t cp) {
    char b[4];
    uint32_t n = utf8_enc(b, cp);
    return api->new_str(vm, b, n);
}

[[noreturn]] static void fail_builtin(const pyl_ApiV1 *api, pyl_vm *vm, const char *cls, const std::string &msg) {
    api->raise_exception(vm, "builtins", cls, msg.c_str());
    throw ExtFail{};
}

[[noreturn]] static void csv_throw(const pyl_ApiV1 *api, pyl_vm *vm, const char *fmt, ...) {
    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);
    api->raise_exception(vm, "_csv", "Error", msg);
    throw ExtFail{};
}

// ---------------- 对象定义 ----------------

struct CsvDialect {
    uint32_t delimiter = kCsvNotSet;
    uint32_t quotechar = kCsvNotSet;
    uint32_t escapechar = kCsvNotSet;
    bool doublequote = true;
    bool skipinitialspace = false;
    bool strict = false;
    int32_t quoting = kQMin;
    std::string lineterminator;
};

struct CsvReader {
    const pyl_ApiV1 *api = nullptr; // 非拥有；free 钩子归还持久句柄用
    pyl_vm *vm = nullptr;
    pyl_value input_iter = PYL_NONE;
    pyl_value dialect = PYL_NONE;
    std::string field;
    uint32_t field_len = 0;
    uint8_t state = CSV_START_RECORD;
    bool numeric_field = false;
    int64_t line_num = 0;
    uint32_t iter_seq = 0;

    ~CsvReader() {
        if (api) {
            api->handle_release(vm, input_iter);
            api->handle_release(vm, dialect);
        }
    }
};

struct CsvWriter {
    const pyl_ApiV1 *api = nullptr; // 非拥有；free 钩子归还持久句柄用
    pyl_vm *vm = nullptr;
    pyl_value write_fn = PYL_NONE;
    pyl_value dialect = PYL_NONE;

    ~CsvWriter() {
        if (api) {
            api->handle_release(vm, write_fn);
            api->handle_release(vm, dialect);
        }
    }
};

struct CsvVmState {
    int64_t field_limit = kCsvLimitDefault;
};

static const char kCsvStateKey = 0;

static CsvVmState *csv_state(const pyl_ApiV1 *api, pyl_vm *vm) {
    if (void *p = api->vm_state_get(vm, &kCsvStateKey))
        return static_cast<CsvVmState *>(p);
    std::unique_ptr<CsvVmState> owner(new (std::nothrow) CsvVmState());
    if (!owner)
        throw std::bad_alloc();
    if (api->vm_state_set(vm, &kCsvStateKey, owner.get(), [](void *p) { delete static_cast<CsvVmState *>(p); }) != 0)
        throw std::bad_alloc();
    return owner.release();
}

extern const pyl_obj_hooks DIALECT_HOOKS;

static bool dialect_attr(const pyl_ApiV1 *api, pyl_vm *vm, CsvDialect *d, const char *name, pyl_value *out) {
    if (!strcmp(name, "delimiter")) {
        *out = d->delimiter == kCsvNotSet ? PYL_NONE : new_str_cp(api, vm, d->delimiter);
        return true;
    }
    if (!strcmp(name, "quotechar")) {
        *out = d->quotechar == kCsvNotSet ? PYL_NONE : new_str_cp(api, vm, d->quotechar);
        return true;
    }
    if (!strcmp(name, "escapechar")) {
        *out = d->escapechar == kCsvNotSet ? PYL_NONE : new_str_cp(api, vm, d->escapechar);
        return true;
    }
    if (!strcmp(name, "lineterminator")) {
        *out = api->new_str(vm, d->lineterminator.data(), d->lineterminator.size());
        return true;
    }
    if (!strcmp(name, "quoting")) {
        *out = api->new_int(vm, d->quoting);
        return true;
    }
    if (!strcmp(name, "doublequote")) {
        *out = d->doublequote ? PYL_TRUE : PYL_FALSE;
        return true;
    }
    if (!strcmp(name, "skipinitialspace")) {
        *out = d->skipinitialspace ? PYL_TRUE : PYL_FALSE;
        return true;
    }
    if (!strcmp(name, "strict")) {
        *out = d->strict ? PYL_TRUE : PYL_FALSE;
        return true;
    }
    return false;
}

static CsvDialect *as_dialect(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v) {
    void *p = nullptr;
    int hit = api->plugin_self(vm, v, &DIALECT_HOOKS, &p);
    if (api->pending(vm))
        throw ExtFail{};
    return hit ? static_cast<CsvDialect *>(p) : nullptr;
}

static pyl_value dialect_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    try {
        CsvDialect *d = static_cast<CsvDialect *>(self);
        pyl_value out = PYL_NONE;
        if (d && dialect_attr(api, vm, d, name, &out)) {
            if (api->pending(vm))
                return PYL_UNDEF;
            return out;
        }
        *err = 1;
        return PYL_NONE;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise(vm, "_csv: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_csv: C++ exception escaped plugin hook");
        return PYL_UNDEF;
    }
}

static pyl_value dialect_repr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    (void)self;
    (void)err;
    return api->new_str(vm, "<_csv.Dialect object>", 21);
}

static void dialect_free(void *self) { delete static_cast<CsvDialect *>(self); }

const pyl_obj_hooks DIALECT_HOOKS = {
    sizeof(pyl_obj_hooks), "_csv.Dialect", dialect_getattr, nullptr, dialect_free,
    0,                     0,               nullptr,          nullptr, nullptr,
    nullptr,               nullptr,         nullptr,          nullptr, dialect_repr,
    nullptr};

// ---------------- 关键字校验 / 方言构造 ----------------

static bool is_allowed_kw(const std::string &key) {
    for (int i = 0; i < 9; i++) {
        if (key == K_ALLOWED_KW[i])
            return true;
    }
    return false;
}

static bool has_any_kw(const pyl_ApiV1 *api, pyl_vm *vm) {
    pyl_value kwd = api->kwargs(vm);
    if (api->pending(vm))
        throw ExtFail{};
    if (kwd == PYL_NONE || kwd == PYL_UNDEF)
        return false;
    int err = 0;
    int64_t n = api->len(vm, kwd, &err);
    if (api->pending(vm))
        throw ExtFail{};
    if (err)
        return true;
    return n > 0;
}

static void kw_check(const pyl_ApiV1 *api, pyl_vm *vm, const char *fn) {
    pyl_value kwd = api->kwargs(vm);
    if (api->pending(vm))
        throw ExtFail{};
    if (kwd == PYL_NONE || kwd == PYL_UNDEF)
        return;
    int err = 0;
    pyl_value it = api->getiter(vm, kwd, &err);
    if (api->pending(vm))
        throw ExtFail{};
    if (err) {
        api->raise(vm, "_csv: kwargs iteration failed");
        throw ExtFail{};
    }
    while (true) {
        pyl_value k = PYL_NONE;
        int r = api->iternext(vm, it, &k, &err);
        if (api->pending(vm))
            throw ExtFail{};
        if (r < 0) {
            if (!api->pending(vm))
                api->raise_value(vm, k);
            throw ExtFail{};
        }
        if (r == 0)
            break;
        if (api->type(vm, k) != PYL_T_STR)
            fail_builtin(api, vm, "TypeError", std::string(fn) + "() keywords must be strings");
        size_t n = 0;
        const char *p = api->str_data(vm, k, &n);
        std::string key(p ? p : "", n);
        if (!is_allowed_kw(key))
            fail_builtin(api, vm, "TypeError",
                         std::string(fn) + "() got an unexpected keyword argument '" + key + "'");
    }
}

static pyl_value get_registry(const pyl_ApiV1 *api, pyl_vm *vm) {
    int err = 0;
    pyl_value reg = api->find_global(vm, "_csv", "_dialects", &err);
    if (api->pending(vm))
        throw ExtFail{};
    if (err || reg == PYL_UNDEF || reg == PYL_NONE) {
        api->raise(vm, "_csv module not registered");
        throw ExtFail{};
    }
    return reg;
}

static uint32_t set_char(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, const char *name, bool allow_none) {
    if (v == PYL_UNDEF || v == PYL_NONE) {
        if (allow_none)
            return kCsvNotSet;
        fail_builtin(api, vm, "TypeError", std::string("\"") + name + "\" must be string, not NoneType");
    }
    if (api->type(vm, v) != PYL_T_STR) {
        std::string tn = type_name_copy(api, vm, v);
        fail_builtin(api, vm, "TypeError",
                     std::string("\"") + name + "\" must be string or None, not " + tn);
    }
    size_t n = 0;
    const char *p = api->str_data(vm, v, &n);
    uint32_t cp = 0;
    if (!single_codepoint(p, n, &cp))
        fail_builtin(api, vm, "TypeError", std::string("\"") + name + "\" must be a 1-character string");
    return cp;
}

static bool set_bool(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v, bool dflt) {
    if (v == PYL_UNDEF)
        return dflt;
    int err = 0;
    int t = api->truth(vm, v, &err);
    if (err || api->pending(vm)) {
        if (!api->pending(vm))
            api->raise(vm, "_csv: invalid boolean argument");
        throw ExtFail{};
    }
    return t != 0;
}

static pyl_value make_dialect(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value base) {
    if (base != PYL_UNDEF && api->type(vm, base) == PYL_T_STR) {
        pyl_value reg = get_registry(api, vm);
        int err = 0;
        pyl_value dv = api->getitem(vm, reg, base, &err);
        if (api->pending(vm))
            throw ExtFail{};
        if (err)
            csv_throw(api, vm, "unknown dialect");
        base = dv;
    }
    bool has_eight = false;
    for (int i = 0; i < 8; i++) {
        if (api->kwarg(vm, K_DIALECT_ATTRS[i]) != PYL_UNDEF) {
            has_eight = true;
            break;
        }
    }
    if (api->pending(vm))
        throw ExtFail{};
    CsvDialect *bd = base == PYL_UNDEF ? nullptr : as_dialect(api, vm, base);
    if (bd && !has_eight)
        return base;
    pyl_value vals[8];
    for (int i = 0; i < 8; i++) {
        pyl_value kv = api->kwarg(vm, K_DIALECT_ATTRS[i]);
        if (api->pending(vm))
            throw ExtFail{};
        if (kv != PYL_UNDEF) {
            vals[i] = kv;
            continue;
        }
        vals[i] = PYL_UNDEF;
        if (base == PYL_UNDEF)
            continue;
        if (bd) {
            pyl_value tmp = PYL_NONE;
            if (dialect_attr(api, vm, bd, K_DIALECT_ATTRS[i], &tmp))
                vals[i] = tmp;
            if (api->pending(vm))
                throw ExtFail{};
        } else {
            int err = 0;
            pyl_value g = api->getattr(vm, base, K_DIALECT_ATTRS[i], &err);
            if (api->pending(vm))
                throw ExtFail{};
            if (!err)
                vals[i] = g;
        }
    }
    if (vals[0] == PYL_UNDEF)
        vals[0] = api->new_str(vm, ",", 1);
    if (vals[4] == PYL_UNDEF)
        vals[4] = api->new_str(vm, "\"", 1);
    if (vals[3] == PYL_UNDEF)
        vals[3] = api->new_str(vm, "\r\n", 2);
    if (api->pending(vm))
        throw ExtFail{};
    uint32_t delim = set_char(api, vm, vals[0], "delimiter", false);
    bool dbl = set_bool(api, vm, vals[1], true);
    uint32_t esc = set_char(api, vm, vals[2], "escapechar", true);
    uint32_t quote = set_char(api, vm, vals[4], "quotechar", true);
    bool skip = set_bool(api, vm, vals[6], false);
    bool strict = set_bool(api, vm, vals[7], false);
    if (api->type(vm, vals[3]) != PYL_T_STR)
        fail_builtin(api, vm, "TypeError", "lineterminator must be set");
    size_t ltn = 0;
    const char *ltp = api->str_data(vm, vals[3], &ltn);
    std::string lt(ltp ? ltp : "", ltn);
    int64_t q = kQMin;
    if (vals[5] != PYL_UNDEF) {
        int ok = 0;
        int64_t x = api->as_int(vm, vals[5], &ok);
        if (api->pending(vm))
            throw ExtFail{};
        if (!ok)
            fail_builtin(api, vm, "TypeError", "\"quoting\" must be an integer");
        if (x < kQMin || x > kQNotNull)
            fail_builtin(api, vm, "TypeError", "bad \"quoting\" value");
        q = x;
    }
    if (quote == kCsvNotSet && vals[5] == PYL_UNDEF)
        q = kQNone;
    if (q != kQNone && quote == kCsvNotSet)
        fail_builtin(api, vm, "TypeError", "quotechar must be set if quoting enabled");
    if (delim == kCsvNotSet)
        fail_builtin(api, vm, "TypeError", "\"delimiter\" must be a 1-character string");
    std::unique_ptr<CsvDialect> owner(new (std::nothrow) CsvDialect());
    if (!owner)
        throw std::bad_alloc();
    owner->delimiter = delim;
    owner->quotechar = quote;
    owner->escapechar = esc;
    owner->doublequote = dbl;
    owner->skipinitialspace = skip;
    owner->strict = strict;
    owner->quoting = (int32_t)q;
    owner->lineterminator = lt;
    pyl_value obj = PYL_NONE;
    if (pylua::new_object_protected(api, vm, &DIALECT_HOOKS, owner, &obj))
        throw ExtFail{};
    return obj;
}

static pyl_value resolve_dialect(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value positional, bool has_positional,
                                 bool dflt_excel) {
    kw_check(api, vm, "dialect");
    pyl_value base = PYL_UNDEF;
    if (has_positional) {
        base = positional;
    } else {
        pyl_value v = api->kwarg(vm, "dialect");
        if (api->pending(vm))
            throw ExtFail{};
        if (v != PYL_UNDEF && v != PYL_NONE)
            base = v;
    }
    if (base == PYL_UNDEF && dflt_excel)
        base = api->new_str(vm, "excel", 5);
    if (api->pending(vm))
        throw ExtFail{};
    return make_dialect(api, vm, base);
}

// ---------------- reader 状态机 ----------------

static void parse_reset(CsvReader *r) {
    r->field.clear();
    r->field_len = 0;
    r->state = CSV_START_RECORD;
    r->numeric_field = false;
}

static double field_to_double(const pyl_ApiV1 *api, pyl_vm *vm, const std::string &s) {
    int err = 0;
    pyl_value floatfn = api->find_global(vm, "builtins", "float", &err);
    if (api->pending(vm))
        throw ExtFail{};
    if (err) {
        api->raise(vm, "_csv: builtins.float unavailable");
        throw ExtFail{};
    }
    pyl_value arg = api->new_str(vm, s.data(), s.size());
    if (api->pending(vm))
        throw ExtFail{};
    pyl_value res = api->pcall(vm, floatfn, &arg, 1, &err);
    if (api->pending(vm))
        throw ExtFail{};
    if (err) {
        fail_builtin(api, vm, "ValueError", "could not convert string to float: '" + s + "'");
    }
    int ok = 0;
    double d = api->as_float(vm, res, &ok);
    if (api->pending(vm))
        throw ExtFail{};
    if (!ok)
        fail_builtin(api, vm, "ValueError", "could not convert string to float: '" + s + "'");
    return d;
}

static void save_field(const pyl_ApiV1 *api, pyl_vm *vm, CsvReader *r, pyl_value fields) {
    pyl_value fv = PYL_NONE;
    if (r->numeric_field) {
        double d = field_to_double(api, vm, r->field);
        fv = api->new_float(d);
    } else {
        fv = api->new_str(vm, r->field.data(), r->field.size());
    }
    if (api->pending(vm))
        throw ExtFail{};
    r->field.clear();
    r->field_len = 0;
    r->numeric_field = false;
    if (api->list_push(vm, fields, fv) != 0 || api->pending(vm))
        throw ExtFail{};
}

static void add_char(const pyl_ApiV1 *api, pyl_vm *vm, CsvReader *r, uint32_t c, const char *src, uint32_t adv,
                     int64_t limit) {
    if ((int64_t)r->field_len >= limit)
        csv_throw(api, vm, "field larger than field limit (%ld)", (long)limit);
    if (src && adv) {
        if (r->field.size() + adv > 0x7FFFFFFFull)
            csv_throw(api, vm, "field too large");
        r->field.append(src, adv);
    } else {
        char b[4];
        uint32_t add = utf8_enc(b, c);
        if (r->field.size() + add > 0x7FFFFFFFull)
            csv_throw(api, vm, "field too large");
        r->field.append(b, add);
    }
    r->field_len++;
}

static void process_char(const pyl_ApiV1 *api, pyl_vm *vm, CsvReader *r, CsvDialect *d, uint32_t c, const char *src,
                         uint32_t adv, int64_t limit, pyl_value fields) {
    switch (r->state) {
    case CSV_START_RECORD:
        if (c == kCsvEol)
            return;
        if (c == '\n' || c == '\r') {
            r->state = CSV_EAT_CRNL;
            return;
        }
        r->state = CSV_START_FIELD;
        [[fallthrough]];
    case CSV_START_FIELD:
        if (c == '\n' || c == '\r' || c == kCsvEol) {
            save_field(api, vm, r, fields);
            r->state = (c == kCsvEol) ? CSV_START_RECORD : CSV_EAT_CRNL;
        } else if (c == d->quotechar && d->quoting != kQNone) {
            r->state = CSV_IN_QUOTED_FIELD;
        } else if (c == d->escapechar) {
            if (d->quoting == kQNonNum)
                r->numeric_field = true;
            r->state = CSV_ESCAPED_CHAR;
        } else if (c == ' ' && d->skipinitialspace) {
            // 忽略字段首空格
        } else if (c == d->delimiter) {
            save_field(api, vm, r, fields);
        } else {
            if (d->quoting == kQNonNum)
                r->numeric_field = true;
            add_char(api, vm, r, c, src, adv, limit);
            r->state = CSV_IN_FIELD;
        }
        return;
    case CSV_ESCAPED_CHAR:
        if (c == '\n' || c == '\r') {
            add_char(api, vm, r, c, nullptr, 0, limit);
            r->state = CSV_AFTER_ESCAPED_CRNL;
            return;
        }
        if (c == kCsvEol)
            c = '\n';
        add_char(api, vm, r, c, nullptr, 0, limit);
        r->state = CSV_IN_FIELD;
        return;
    case CSV_AFTER_ESCAPED_CRNL:
        if (c == kCsvEol)
            return;
        [[fallthrough]];
    case CSV_IN_FIELD:
        if (c == '\n' || c == '\r' || c == kCsvEol) {
            save_field(api, vm, r, fields);
            r->state = (c == kCsvEol) ? CSV_START_RECORD : CSV_EAT_CRNL;
        } else if (c == d->escapechar) {
            r->state = CSV_ESCAPED_CHAR;
        } else if (c == d->delimiter) {
            save_field(api, vm, r, fields);
            r->state = CSV_START_FIELD;
        } else {
            add_char(api, vm, r, c, src, adv, limit);
        }
        return;
    case CSV_IN_QUOTED_FIELD:
        if (c == kCsvEol)
            return;
        if (c == d->escapechar) {
            r->state = CSV_ESCAPE_IN_QUOTED_FIELD;
        } else if (c == d->quotechar && d->quoting != kQNone) {
            r->state = d->doublequote ? CSV_QUOTE_IN_QUOTED_FIELD : CSV_IN_FIELD;
        } else {
            add_char(api, vm, r, c, src, adv, limit);
        }
        return;
    case CSV_ESCAPE_IN_QUOTED_FIELD:
        if (c == kCsvEol)
            c = '\n';
        add_char(api, vm, r, c, nullptr, 0, limit);
        r->state = CSV_IN_QUOTED_FIELD;
        return;
    case CSV_QUOTE_IN_QUOTED_FIELD:
        if (d->quoting != kQNone && c == d->quotechar) {
            add_char(api, vm, r, c, nullptr, 0, limit);
            r->state = CSV_IN_QUOTED_FIELD;
        } else if (c == d->delimiter) {
            save_field(api, vm, r, fields);
            r->state = CSV_START_FIELD;
        } else if (c == '\n' || c == '\r' || c == kCsvEol) {
            save_field(api, vm, r, fields);
            r->state = (c == kCsvEol) ? CSV_START_RECORD : CSV_EAT_CRNL;
        } else if (!d->strict) {
            add_char(api, vm, r, c, src, adv, limit);
            r->state = CSV_IN_FIELD;
        } else {
            std::string ds = cp_to_string(d->delimiter);
            std::string qs = cp_to_string(d->quotechar);
            csv_throw(api, vm, "'%s' expected after '%s'", ds.c_str(), qs.c_str());
        }
        return;
    case CSV_EAT_CRNL:
        if (c == '\n' || c == '\r')
            return;
        if (c == kCsvEol) {
            r->state = CSV_START_RECORD;
            return;
        }
        csv_throw(api, vm,
                  "new-line character seen in unquoted field - do you need to open the file with newline=''?");
    }
}

static bool reader_next_impl(const pyl_ApiV1 *api, pyl_vm *vm, CsvReader *r, pyl_value *out) {
    CsvDialect *d = as_dialect(api, vm, r->dialect);
    if (!d) {
        api->raise(vm, "_csv: reader dialect is not a Dialect object");
        throw ExtFail{};
    }
    int64_t limit = csv_state(api, vm)->field_limit;
    parse_reset(r);
    pyl_value fields = api->new_list(vm);
    if (api->pending(vm))
        throw ExtFail{};
    uint32_t my_seq = ++r->iter_seq;
    while (true) {
        uint32_t iter_mk = api->temp_mark(vm);
        struct IterMkGuard {
            const pyl_ApiV1 *api;
            pyl_vm *vm;
            uint32_t mk;
            ~IterMkGuard() { api->temp_release(vm, mk); }
        } img{api, vm, iter_mk};
        pyl_value lineobj = PYL_NONE;
        int err = 0;
        int rr = api->iternext(vm, r->input_iter, &lineobj, &err);
        if (api->pending(vm))
            throw ExtFail{};
        if (rr < 0) {
            if (!api->pending(vm))
                api->raise_value(vm, lineobj);
            throw ExtFail{};
        }
        if (r->iter_seq != my_seq)
            csv_throw(api, vm, "reentrant call inside csv.reader.__next__");
        if (rr == 0) {
            if (r->field_len != 0 || r->state == CSV_IN_QUOTED_FIELD) {
                if (d->strict)
                    csv_throw(api, vm, "unexpected end of data");
                save_field(api, vm, r, fields);
                break;
            }
            return false;
        }
        if (api->type(vm, lineobj) != PYL_T_STR) {
            std::string tn = type_name_copy(api, vm, lineobj);
            csv_throw(api, vm,
                      "iterator should return strings, not %s (the file should be opened in text mode)",
                      tn.c_str());
        }
        size_t n = 0;
        const char *p = api->str_data(vm, lineobj, &n);
        std::string line(p ? p : "", n);
        r->line_num++;
        const uint8_t *q = (const uint8_t *)line.data();
        const uint8_t *e = q + line.size();
        while (q < e) {
            uint32_t adv = 0;
            uint32_t c = utf8_get(q, (size_t)(e - q), &adv);
            process_char(api, vm, r, d, c, (const char *)q, adv, limit, fields);
            q += adv;
        }
        process_char(api, vm, r, d, kCsvEol, nullptr, 0, limit, fields);
        if (r->state == CSV_START_RECORD)
            break;
    }
    *out = fields;
    return true;
}

static pyl_value reader_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    try {
        CsvReader *r = static_cast<CsvReader *>(self);
        if (!strcmp(name, "dialect"))
            return r->dialect;
        if (!strcmp(name, "line_num"))
            return api->new_int(vm, r->line_num);
        *err = 1;
        return PYL_NONE;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise(vm, "_csv: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_csv: C++ exception escaped plugin hook");
        return PYL_UNDEF;
    }
}

static int reader_iter(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value *out) {
    (void)api;
    (void)vm;
    (void)self;
    (void)out;
    return 0;
}

static int reader_next_hook(const pyl_ApiV1 *api, pyl_vm *vm, void *self, pyl_value *out) {
    try {
        return reader_next_impl(api, vm, static_cast<CsvReader *>(self), out) ? 1 : 0;
    } catch (const ExtFail &) {
        return 0;
    } catch (const std::bad_alloc &) {
        api->raise(vm, "_csv: out of memory");
        return 0;
    } catch (...) {
        api->raise(vm, "_csv: C++ exception escaped plugin hook");
        return 0;
    }
}

static pyl_value reader_repr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    (void)err;
    char buf[64];
    int n = snprintf(buf, sizeof buf, "<_csv.reader object at %p>", self);
    if (n < 0)
        n = 0;
    if ((size_t)n >= sizeof buf)
        n = (int)sizeof buf - 1;
    return api->new_str(vm, buf, (size_t)n);
}

static void reader_free(void *self) { delete static_cast<CsvReader *>(self); }

static const pyl_obj_hooks READER_HOOKS = {
    sizeof(pyl_obj_hooks), "_csv.reader",  reader_getattr, nullptr,       reader_free,
    0,                     0,              nullptr,       reader_iter,   reader_next_hook,
    nullptr,               nullptr,        nullptr,       nullptr,       reader_repr,
    nullptr};

// ---------------- writer ----------------

struct CsvJoin {
    std::string &out;
    size_t len = 0;
    int num_fields = 0;
};

static void j_put(CsvJoin *j, bool copy, const char *p, size_t n) {
    if (copy)
        j->out.append(p, n);
    j->len += n;
}

static void j_putcp(CsvJoin *j, bool copy, uint32_t cp) {
    char b[4];
    uint32_t n = utf8_enc(b, cp);
    j_put(j, copy, b, n);
}

static void join_field(const pyl_ApiV1 *api, pyl_vm *vm, CsvDialect *d, CsvJoin *j, const std::string *field,
                       bool *quoted, bool copy_phase) {
    if (j->num_fields > 0)
        j_putcp(j, copy_phase, d->delimiter);
    if (copy_phase && *quoted)
        j_putcp(j, copy_phase, d->quotechar);
    if (field) {
        const uint8_t *p = (const uint8_t *)field->data();
        size_t n = field->size();
        while (n) {
            uint32_t adv = 0;
            uint32_t c = utf8_get(p, n, &adv);
            bool special = c == d->delimiter || c == d->escapechar || c == d->quotechar || c == '\n' ||
                           c == '\r' || cp_in_lt(d->lineterminator, c);
            if (special) {
                bool want_escape = false;
                if (d->quoting == kQNone) {
                    want_escape = true;
                } else {
                    if (c == d->quotechar) {
                        if (d->doublequote)
                            j_putcp(j, copy_phase, d->quotechar);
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
                        csv_throw(api, vm, "need to escape, but no escapechar set");
                    j_putcp(j, copy_phase, d->escapechar);
                }
            }
            j_put(j, copy_phase, (const char *)p, adv);
            p += adv;
            n -= adv;
        }
    }
    if (*quoted) {
        if (copy_phase)
            j_putcp(j, copy_phase, d->quotechar);
        else {
            char b[4];
            uint32_t qn = utf8_enc(b, d->quotechar);
            j->len += 2 * qn;
        }
    }
}

static void join_append(const pyl_ApiV1 *api, pyl_vm *vm, CsvDialect *d, CsvJoin *j, const std::string *field,
                        bool quoted) {
    size_t flen = field ? field->size() : 0;
    if (flen == 0 && d->delimiter == ' ' && d->skipinitialspace) {
        if (d->quoting == kQNone ||
            (field == nullptr && (d->quoting == kQStrings || d->quoting == kQNotNull)))
            csv_throw(api, vm, "empty field must be quoted if delimiter is a space "
                               "and skipinitialspace is true");
        quoted = true;
    }
    join_field(api, vm, d, j, field, &quoted, false);
    join_field(api, vm, d, j, field, &quoted, true);
    j->num_fields++;
}

static bool is_numeric(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v) {
    int t = api->type(vm, v);
    if (t == PYL_T_BOOL || t == PYL_T_INT || t == PYL_T_FLOAT)
        return true;
    std::string tn = type_name_copy(api, vm, v);
    return tn == "Decimal";
}

static std::string strvalue_bytes(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value v) {
    int err = 0;
    pyl_value strfn = api->find_global(vm, "builtins", "str", &err);
    if (api->pending(vm))
        throw ExtFail{};
    if (err) {
        api->raise(vm, "_csv: builtins.str unavailable");
        throw ExtFail{};
    }
    pyl_value sv = api->pcall(vm, strfn, &v, 1, &err);
    if (api->pending(vm))
        throw ExtFail{};
    if (err) {
        if (!api->pending(vm))
            api->raise_value(vm, sv);
        throw ExtFail{};
    }
    if (api->type(vm, sv) != PYL_T_STR) {
        api->raise(vm, "_csv: str() returned non-str");
        throw ExtFail{};
    }
    size_t n = 0;
    const char *p = api->str_data(vm, sv, &n);
    return std::string(p ? p : "", n);
}

// 取迭代器：iter() 错误保留原异常；csv_type_error=true 时 TypeError 转 _csv.Error
static pyl_value iter_checked(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value seq, bool csv_type_error) {
    int err = 0;
    pyl_value iterfn = api->find_global(vm, "builtins", "iter", &err);
    if (api->pending(vm))
        throw ExtFail{};
    if (err) {
        api->raise(vm, "_csv: builtins.iter unavailable");
        throw ExtFail{};
    }
    pyl_value res = api->pcall(vm, iterfn, &seq, 1, &err);
    if (api->pending(vm))
        throw ExtFail{};
    if (err) {
        bool is_type = false;
        if (csv_type_error) {
            int ferr = 0;
            pyl_value terr = api->find_global(vm, "builtins", "TypeError", &ferr);
            if (api->pending(vm))
                throw ExtFail{};
            if (!ferr) {
                int ir = api->isinstance(vm, res, terr, &ferr);
                if (api->pending(vm))
                    throw ExtFail{};
                if (!ferr && ir == 1)
                    is_type = true;
            }
        }
        if (is_type) {
            std::string tn = type_name_copy(api, vm, seq);
            csv_throw(api, vm, "iterable expected, not %s", tn.c_str());
        }
        if (!api->pending(vm))
            api->raise_value(vm, res);
        throw ExtFail{};
    }
    return res;
}

static pyl_value writerow_impl(const pyl_ApiV1 *api, pyl_vm *vm, CsvWriter *w, pyl_value seq) {
    CsvDialect *d = as_dialect(api, vm, w->dialect);
    if (!d) {
        api->raise(vm, "_csv: writer dialect is not a Dialect object");
        throw ExtFail{};
    }
    pyl_value it = iter_checked(api, vm, seq, true);
    std::string line;
    CsvJoin j{line, 0, 0};
    bool null_field = false;
    while (true) {
        uint32_t field_mk = api->temp_mark(vm);
        struct FieldMkGuard {
            const pyl_ApiV1 *api;
            pyl_vm *vm;
            uint32_t mk;
            ~FieldMkGuard() { api->temp_release(vm, mk); }
        } fmg{api, vm, field_mk};
        pyl_value fv = PYL_NONE;
        int err = 0;
        int rr = api->iternext(vm, it, &fv, &err);
        if (api->pending(vm))
            throw ExtFail{};
        if (rr < 0) {
            if (!api->pending(vm))
                api->raise_value(vm, fv);
            throw ExtFail{};
        }
        if (rr == 0)
            break;
        bool quoted = false;
        null_field = (fv == PYL_NONE);
        switch (d->quoting) {
        case kQNonNum:
            quoted = !is_numeric(api, vm, fv);
            break;
        case kQAll:
            quoted = true;
            break;
        case kQStrings:
            quoted = api->type(vm, fv) == PYL_T_STR;
            break;
        case kQNotNull:
            quoted = fv != PYL_NONE;
            break;
        default:
            quoted = false;
            break;
        }
        std::string fbytes;
        const std::string *fp = nullptr;
        if (!null_field) {
            if (api->type(vm, fv) == PYL_T_STR) {
                size_t n = 0;
                const char *p = api->str_data(vm, fv, &n);
                fbytes.assign(p ? p : "", n);
            } else {
                fbytes = strvalue_bytes(api, vm, fv);
            }
            fp = &fbytes;
        }
        join_append(api, vm, d, &j, fp, quoted);
    }
    if (j.num_fields > 0 && j.len == 0) {
        if (d->quoting == kQNone ||
            (null_field && (d->quoting == kQStrings || d->quoting == kQNotNull)))
            csv_throw(api, vm, "single empty field record must be quoted");
        j.num_fields--;
        join_append(api, vm, d, &j, nullptr, true);
    }
    j_put(&j, true, d->lineterminator.data(), d->lineterminator.size());
    pyl_value linev = api->new_str(vm, line.data(), line.size());
    if (api->pending(vm))
        throw ExtFail{};
    int err = 0;
    pyl_value res = api->pcall(vm, w->write_fn, &linev, 1, &err);
    if (api->pending(vm))
        throw ExtFail{};
    if (err) {
        if (!api->pending(vm))
            api->raise_value(vm, res);
        throw ExtFail{};
    }
    return res;
}

static pyl_value writer_writerow_fn(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                    void *user);

static pyl_value writer_writerows_fn(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                     void *user);

static pyl_value writer_getattr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, const char *name, int *err) {
    try {
        CsvWriter *w = static_cast<CsvWriter *>(self);
        if (!strcmp(name, "dialect"))
            return w->dialect;
        if (!strcmp(name, "writerow"))
            return api->new_function(vm, writer_writerow_fn, self);
        if (!strcmp(name, "writerows"))
            return api->new_function(vm, writer_writerows_fn, self);
        *err = 1;
        return PYL_NONE;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        api->raise(vm, "_csv: out of memory");
        return PYL_UNDEF;
    } catch (...) {
        api->raise(vm, "_csv: C++ exception escaped plugin hook");
        return PYL_UNDEF;
    }
}

static pyl_value writer_writerow_fn(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                    void *user) {
    (void)ab;
    (void)kw;
    try {
        if (has_any_kw(api, vm))
            fail_builtin(api, vm, "TypeError", "writerow() takes no keyword arguments");
        if (nargs != 1)
            fail_builtin(api, vm, "TypeError", "writerow() takes exactly one argument");
        return writerow_impl(api, vm, static_cast<CsvWriter *>(user), api->arg(vm, 0));
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        return api->raise(vm, "_csv: out of memory");
    } catch (...) {
        return api->raise(vm, "_csv: C++ exception escaped plugin entry");
    }
}

static pyl_value writer_writerows_fn(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                     void *user) {
    (void)ab;
    (void)kw;
    try {
        if (has_any_kw(api, vm))
            fail_builtin(api, vm, "TypeError", "writerows() takes no keyword arguments");
        if (nargs != 1)
            fail_builtin(api, vm, "TypeError", "writerows() takes exactly one argument");
        CsvWriter *w = static_cast<CsvWriter *>(user);
        pyl_value it = iter_checked(api, vm, api->arg(vm, 0), false);
        while (true) {
            uint32_t row_mk = api->temp_mark(vm);
            struct RowMkGuard {
                const pyl_ApiV1 *api;
                pyl_vm *vm;
                uint32_t mk;
                ~RowMkGuard() { api->temp_release(vm, mk); }
            } rmg{api, vm, row_mk};
            pyl_value row = PYL_NONE;
            int err = 0;
            int rr = api->iternext(vm, it, &row, &err);
            if (api->pending(vm))
                throw ExtFail{};
            if (rr < 0) {
                if (!api->pending(vm))
                    api->raise_value(vm, row);
                throw ExtFail{};
            }
            if (rr == 0)
                break;
            writerow_impl(api, vm, w, row);
        }
        return PYL_NONE;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        return api->raise(vm, "_csv: out of memory");
    } catch (...) {
        return api->raise(vm, "_csv: C++ exception escaped plugin entry");
    }
}

static pyl_value writer_repr(const pyl_ApiV1 *api, pyl_vm *vm, void *self, int *err) {
    (void)err;
    char buf[64];
    int n = snprintf(buf, sizeof buf, "<_csv.writer object at %p>", self);
    if (n < 0)
        n = 0;
    if ((size_t)n >= sizeof buf)
        n = (int)sizeof buf - 1;
    return api->new_str(vm, buf, (size_t)n);
}

static void writer_free(void *self) { delete static_cast<CsvWriter *>(self); }

static const pyl_obj_hooks WRITER_HOOKS = {
    sizeof(pyl_obj_hooks), "_csv.writer",  writer_getattr, nullptr,       writer_free,
    0,                     0,              nullptr,       nullptr,       nullptr,
    nullptr,               nullptr,        nullptr,       nullptr,       writer_repr,
    nullptr};

// ---------------- 模块函数 ----------------

static pyl_value f_reader(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        if (nargs < 1)
            fail_builtin(api, vm, "TypeError", "reader() expects an iterable");
        if (nargs > 2)
            fail_builtin(api, vm, "TypeError", "reader() takes at most 2 arguments");
        pyl_value pos = nargs > 1 ? api->arg(vm, 1) : PYL_UNDEF;
        pyl_value dialv = resolve_dialect(api, vm, pos, nargs > 1, true);
        if (!as_dialect(api, vm, dialv)) {
            api->raise(vm, "_csv: reader dialect is not a Dialect object");
            throw ExtFail{};
        }
        pyl_value it = iter_checked(api, vm, api->arg(vm, 0), false);
        std::unique_ptr<CsvReader> owner(new (std::nothrow) CsvReader());
        if (!owner)
            throw std::bad_alloc();
        owner->api = api;
        owner->vm = vm;
        if (api->pending(vm))
            throw ExtFail{};
        pyl_value h_it = it;
        if (api->handle_retain_slot(vm, &h_it) < 0)
            throw ExtFail{};
        owner->input_iter = h_it;
        if (api->pending(vm))
            throw ExtFail{};
        pyl_value h_dial = dialv;
        if (api->handle_retain_slot(vm, &h_dial) < 0)
            throw ExtFail{};
        owner->dialect = h_dial;
        if (api->pending(vm))
            throw ExtFail{};
        pyl_value obj = PYL_NONE;
        if (pylua::new_object_protected(api, vm, &READER_HOOKS, owner, &obj))
            throw ExtFail{};
        return obj;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        return api->raise(vm, "_csv: out of memory");
    } catch (...) {
        return api->raise(vm, "_csv: C++ exception escaped plugin entry");
    }
}

static pyl_value f_writer(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        if (nargs < 1)
            fail_builtin(api, vm, "TypeError", "writer() expects a file-like object");
        if (nargs > 2)
            fail_builtin(api, vm, "TypeError", "writer() takes at most 2 arguments");
        pyl_value pos = nargs > 1 ? api->arg(vm, 1) : PYL_UNDEF;
        pyl_value dialv = resolve_dialect(api, vm, pos, nargs > 1, true);
        if (!as_dialect(api, vm, dialv)) {
            api->raise(vm, "_csv: writer dialect is not a Dialect object");
            throw ExtFail{};
        }
        int err = 0;
        pyl_value wv = api->getattr(vm, api->arg(vm, 0), "write", &err);
        if (api->pending(vm))
            throw ExtFail{};
        if (err)
            fail_builtin(api, vm, "TypeError", "argument 1 must have a \"write\" method");
        int cerr = 0;
        pyl_value cfn = api->find_global(vm, "builtins", "callable", &cerr);
        if (api->pending(vm))
            throw ExtFail{};
        if (cerr) {
            api->raise(vm, "_csv: builtins.callable unavailable");
            throw ExtFail{};
        }
        pyl_value cr = api->pcall(vm, cfn, &wv, 1, &cerr);
        if (api->pending(vm))
            throw ExtFail{};
        if (cerr) {
            if (!api->pending(vm))
                api->raise_value(vm, cr);
            throw ExtFail{};
        }
        bool callable = (cr == PYL_TRUE);
        if (cr != PYL_TRUE && cr != PYL_FALSE) {
            int tr = 0;
            int tv = api->truth(vm, cr, &tr);
            if (tr || api->pending(vm)) {
                if (!api->pending(vm))
                    api->raise(vm, "_csv: invalid boolean argument");
                throw ExtFail{};
            }
            callable = tv != 0;
        }
        if (!callable)
            fail_builtin(api, vm, "TypeError", "argument 1 must have a \"write\" method");
        std::unique_ptr<CsvWriter> owner(new (std::nothrow) CsvWriter());
        if (!owner)
            throw std::bad_alloc();
        owner->api = api;
        owner->vm = vm;
        if (api->pending(vm))
            throw ExtFail{};
        pyl_value h_wf = wv;
        if (api->handle_retain_slot(vm, &h_wf) < 0)
            throw ExtFail{};
        owner->write_fn = h_wf;
        if (api->pending(vm))
            throw ExtFail{};
        pyl_value h_dial = dialv;
        if (api->handle_retain_slot(vm, &h_dial) < 0)
            throw ExtFail{};
        owner->dialect = h_dial;
        if (api->pending(vm))
            throw ExtFail{};
        pyl_value obj = PYL_NONE;
        if (pylua::new_object_protected(api, vm, &WRITER_HOOKS, owner, &obj))
            throw ExtFail{};
        return obj;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        return api->raise(vm, "_csv: out of memory");
    } catch (...) {
        return api->raise(vm, "_csv: C++ exception escaped plugin entry");
    }
}

static pyl_value f_register_dialect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        if (nargs < 1 || nargs > 2)
            fail_builtin(api, vm, "TypeError", "register_dialect() takes 1 or 2 arguments");
        pyl_value name = api->arg(vm, 0);
        if (api->type(vm, name) != PYL_T_STR)
            fail_builtin(api, vm, "TypeError", "dialect name must be a string");
        kw_check(api, vm, "register_dialect");
        pyl_value base = PYL_UNDEF;
        if (nargs > 1) {
            base = api->arg(vm, 1);
        } else {
            pyl_value v = api->kwarg(vm, "dialect");
            if (api->pending(vm))
                throw ExtFail{};
            if (v != PYL_UNDEF && v != PYL_NONE)
                base = v;
        }
        pyl_value dv = make_dialect(api, vm, base);
        pyl_value reg = get_registry(api, vm);
        int err = 0;
        int rc = api->setitem(vm, reg, name, dv, &err);
        if (api->pending(vm))
            throw ExtFail{};
        if (rc != 0 || err) {
            api->raise(vm, "_csv module not registered");
            throw ExtFail{};
        }
        return PYL_NONE;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        return api->raise(vm, "_csv: out of memory");
    } catch (...) {
        return api->raise(vm, "_csv: C++ exception escaped plugin entry");
    }
}

static pyl_value f_unregister_dialect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                      void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        if (nargs != 1)
            fail_builtin(api, vm, "TypeError", "unregister_dialect() takes 1 argument");
        pyl_value reg = get_registry(api, vm);
        int err = 0;
        pyl_value popfn = api->getattr(vm, reg, "pop", &err);
        if (api->pending(vm))
            throw ExtFail{};
        if (err) {
            api->raise(vm, "_csv module not registered");
            throw ExtFail{};
        }
        pyl_value key = api->arg(vm, 0);
        pyl_value res = api->pcall(vm, popfn, &key, 1, &err);
        if (api->pending(vm))
            throw ExtFail{};
        if (err)
            csv_throw(api, vm, "unknown dialect");
        (void)res;
        return PYL_NONE;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        return api->raise(vm, "_csv: out of memory");
    } catch (...) {
        return api->raise(vm, "_csv: C++ exception escaped plugin entry");
    }
}

static pyl_value f_get_dialect(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        if (nargs != 1)
            fail_builtin(api, vm, "TypeError", "get_dialect() takes 1 argument");
        pyl_value reg = get_registry(api, vm);
        int err = 0;
        pyl_value dv = api->getitem(vm, reg, api->arg(vm, 0), &err);
        if (api->pending(vm))
            throw ExtFail{};
        if (err)
            csv_throw(api, vm, "unknown dialect");
        return dv;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        return api->raise(vm, "_csv: out of memory");
    } catch (...) {
        return api->raise(vm, "_csv: C++ exception escaped plugin entry");
    }
}

static pyl_value f_list_dialects(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    try {
        pyl_value reg = get_registry(api, vm);
        pyl_value out = api->new_list(vm);
        if (api->pending(vm))
            throw ExtFail{};
        int err = 0;
        pyl_value it = api->getiter(vm, reg, &err);
        if (api->pending(vm))
            throw ExtFail{};
        if (err) {
            api->raise(vm, "_csv module not registered");
            throw ExtFail{};
        }
        while (true) {
            pyl_value k = PYL_NONE;
            int r = api->iternext(vm, it, &k, &err);
            if (api->pending(vm))
                throw ExtFail{};
            if (r < 0) {
                if (!api->pending(vm))
                    api->raise_value(vm, k);
                throw ExtFail{};
            }
            if (r == 0)
                break;
            if (api->list_push(vm, out, k) != 0 || api->pending(vm))
                throw ExtFail{};
        }
        return out;
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        return api->raise(vm, "_csv: out of memory");
    } catch (...) {
        return api->raise(vm, "_csv: C++ exception escaped plugin entry");
    }
}

static pyl_value f_field_size_limit(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                    void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        if (has_any_kw(api, vm))
            fail_builtin(api, vm, "TypeError", "field_size_limit() takes no keyword arguments");
        if (nargs > 1)
            fail_builtin(api, vm, "TypeError", "field_size_limit() takes at most 1 argument");
        CsvVmState *st = csv_state(api, vm);
        int64_t old = st->field_limit;
        if (nargs == 1) {
            int ok = 0;
            int64_t n = api->as_int(vm, api->arg(vm, 0), &ok);
            if (api->pending(vm))
                throw ExtFail{};
            if (!ok)
                fail_builtin(api, vm, "TypeError", "limit must be an integer");
            st->field_limit = n;
        }
        return api->new_int(vm, old);
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        return api->raise(vm, "_csv: out of memory");
    } catch (...) {
        return api->raise(vm, "_csv: C++ exception escaped plugin entry");
    }
}

static pyl_value f_dialect_ctor(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw, void *user) {
    (void)ab;
    (void)kw;
    (void)user;
    try {
        pyl_value pos = nargs >= 1 ? api->arg(vm, 0) : PYL_UNDEF;
        return resolve_dialect(api, vm, pos, nargs >= 1, false);
    } catch (const ExtFail &) {
        return PYL_UNDEF;
    } catch (const std::bad_alloc &) {
        return api->raise(vm, "_csv: out of memory");
    } catch (...) {
        return api->raise(vm, "_csv: C++ exception escaped plugin entry");
    }
}

static void mod_set(const pyl_ApiV1 *api, pyl_vm *vm, pyl_value m, const char *name, pyl_value v) {
    if (api->pending(vm) || v == PYL_UNDEF) {
        if (!api->pending(vm))
            api->raise(vm, "_csv: failed to initialize '%s'", name);
        throw ExtFail{};
    }
    if (api->module_set(vm, m, name, v) != 0 || api->pending(vm)) {
        if (!api->pending(vm))
            api->raise(vm, "_csv: module_set failed");
        throw ExtFail{};
    }
}

static pyl_value make_error_class(const pyl_ApiV1 *api, pyl_vm *vm) {
    int err = 0;
    pyl_value cc = api->find_global(vm, "builtins", "__create_class__", &err);
    if (api->pending(vm) || err)
        return PYL_UNDEF;
    pyl_value exc = api->find_global(vm, "builtins", "Exception", &err);
    if (api->pending(vm) || err)
        return PYL_UNDEF;
    pyl_value bases = api->new_tuple(vm, &exc, 1);
    pyl_value ns = api->new_dict(vm);
    pyl_value name = api->new_str(vm, "Error", 5);
    if (api->pending(vm))
        throw ExtFail{};
    pyl_value args[3] = {name, bases, ns};
    pyl_value cls = api->pcall(vm, cc, args, 3, &err);
    if (api->pending(vm))
        throw ExtFail{};
    if (err) {
        if (!api->pending(vm))
            api->raise_value(vm, cls);
        throw ExtFail{};
    }
    return cls;
}

template <class T> static pyl_value type_of(const pyl_ApiV1 *api, pyl_vm *vm, const pyl_obj_hooks *hooks) {
    std::unique_ptr<T> probe_owner(new (std::nothrow) T());
    if (!probe_owner)
        throw std::bad_alloc();
    probe_owner->api = api;
    probe_owner->vm = vm;
    pyl_value pv = PYL_NONE;
    if (pylua::new_object_protected(api, vm, hooks, probe_owner, &pv))
        throw ExtFail{};
    int err = 0;
    pyl_value t = api->getattr(vm, pv, "__class__", &err);
    if (api->pending(vm))
        throw ExtFail{};
    return err ? PYL_NONE : t;
}

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__csv(const pyl_ApiV1 *api, pyl_vm *vm, uint32_t ab, int nargs, pyl_kw *kw,
                                     void *user) try {
    (void)ab;
    (void)nargs;
    (void)kw;
    (void)user;
    pyl_value m = api->new_module(vm, "_csv");
    if (api->pending(vm) || m == PYL_UNDEF)
        return PYL_UNDEF;
    (void)csv_state(api, vm);
    static const struct {
        const char *n;
        int v;
    } kQuotes[] = {{"QUOTE_MINIMAL", 0}, {"QUOTE_ALL", 1},     {"QUOTE_NONNUMERIC", 2},
                   {"QUOTE_NONE", 3},    {"QUOTE_STRINGS", 4}, {"QUOTE_NOTNULL", 5}};
    for (const auto &q : kQuotes)
        mod_set(api, vm, m, q.n, api->new_int(vm, q.v));
    mod_set(api, vm, m, "__version__", api->new_str(vm, "1.0", 3));
    static const char kDoc[] = "CSV parsing and writing (PEP 305 interface)";
    mod_set(api, vm, m, "__doc__", api->new_str(vm, kDoc, sizeof(kDoc) - 1));
    pyl_value reg = api->new_dict(vm);
    mod_set(api, vm, m, "_dialects", reg);
    pyl_value errcls = make_error_class(api, vm);
    mod_set(api, vm, m, "Error", errcls);
    mod_set(api, vm, m, "Dialect", api->new_function(vm, f_dialect_ctor, nullptr));
    mod_set(api, vm, m, "Reader", type_of<CsvReader>(api, vm, &READER_HOOKS));
    mod_set(api, vm, m, "Writer", type_of<CsvWriter>(api, vm, &WRITER_HOOKS));
    mod_set(api, vm, m, "reader", api->new_function(vm, f_reader, nullptr));
    mod_set(api, vm, m, "writer", api->new_function(vm, f_writer, nullptr));
    mod_set(api, vm, m, "register_dialect", api->new_function(vm, f_register_dialect, nullptr));
    mod_set(api, vm, m, "unregister_dialect", api->new_function(vm, f_unregister_dialect, nullptr));
    mod_set(api, vm, m, "get_dialect", api->new_function(vm, f_get_dialect, nullptr));
    mod_set(api, vm, m, "list_dialects", api->new_function(vm, f_list_dialects, nullptr));
    mod_set(api, vm, m, "field_size_limit", api->new_function(vm, f_field_size_limit, nullptr));
    return m;
} catch (const ExtFail &) {
    return PYL_UNDEF;
} catch (const std::bad_alloc &) {
    return api->raise(vm, "_csv: out of memory");
} catch (...) {
    return api->raise(vm, "_csv: C++ exception escaped plugin entry");
}

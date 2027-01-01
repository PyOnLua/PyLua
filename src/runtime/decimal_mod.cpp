// ---- _decimal 模块——runtime/decimal_mod.cpp ----
// 内置原生核心：Decimal/Context 值类型构造、PK_DECIMAL/PK_DECCTX
// 方法表、getcontext/setcontext、异常类注册通道（_use_exceptions——脚本 decimal.pyl 定义 9 类信号异常后注册，未注册时
// core 层回落内建异常）、格式化原语（_sci/_eng/_fmt——format 引擎在脚本层）。模块名
// _decimal（双下划线=私有底座）；import decimal 走 stdlib/decimal.pyl 前端（ctypes 同型分层，但底座内置不外置）。
// ============================================================================
#include <cstdio>
#include <cstring>
#include <string>

#include "../core/decimal_internal.h"

namespace pyl {
// 裸 mpd_t* 在送入 dec_wrap（其内部已有属主守卫）之前的异常兜底。
// 移交前必须 p=nullptr，避免与 dec_wrap 的守卫二次释放。
struct MpdRawHold {
    mpd_t *p = nullptr;
    ~MpdRawHold() {
        if (p)
            dec_free_mpd(p);
    }
};

namespace {

Value dm_arg(VM &vm, uint32_t ab, int i) { return vm.co->vs.slots[ab + i]; }

Value dm_self(VM &vm, uint32_t ab) { return vm.co->vs.slots[ab]; }

// ROUND_*：CPython 形态为字符串常量（decimal.py 传统）——模块面/属性面用名字，native 内部用 mpd 枚举
static const struct {
    const char *name;
    int mode;
} kRoundModes[] = {
    {"ROUND_UP", MPD_ROUND_UP},
    {"ROUND_DOWN", MPD_ROUND_DOWN},
    {"ROUND_CEILING", MPD_ROUND_CEILING},
    {"ROUND_FLOOR", MPD_ROUND_FLOOR},
    {"ROUND_HALF_UP", MPD_ROUND_HALF_UP},
    {"ROUND_HALF_DOWN", MPD_ROUND_HALF_DOWN},
    {"ROUND_HALF_EVEN", MPD_ROUND_HALF_EVEN},
    {"ROUND_05UP", MPD_ROUND_05UP},
    {"ROUND_TRUNC", MPD_ROUND_TRUNC},
};
static int dec_round_from_value(VM &vm, Value v) { // -1 = 非法
    if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
        Str *s = (Str *)v_ptr(v);
        for (auto &r : kRoundModes)
            if (s->len == strlen(r.name) && !memcmp(s->data, r.name, s->len))
                return r.mode;
        return -1;
    }
    int64_t i;
    if (v_as_int64(vm, v, &i) && i >= 0 && i <= MPD_ROUND_TRUNC)
        return (int)i;
    return -1;
}
static const char *dec_round_name(int mode) {
    for (auto &r : kRoundModes)
        if (r.mode == mode)
            return r.name;
    return "ROUND_HALF_EVEN";
}

// 可选 context 参（位置 pos 或 kw "context"；None/缺省 → 当前 ctx）
DecCtx *opt_ctx(VM &vm, uint32_t ab, int na, Handle<Dict> kw, int pos) {
    Value cv;
    bool has = false;
    if (na > pos) {
        cv = dm_arg(vm, ab, pos);
        has = true;
    } else if (kw) {
        Str *kn = pyl_str_c(vm, "context");
        has = dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), kn, &cv);
    }
    if (!has || v_is_none(cv))
        return dec_ctx_current(vm);
    if (!v_is_decctx(cv))
        pyl_error(vm, EXC_TYPE, "optional argument must be a decimal.Context");
    return dec_as_ctx(cv);
}

// 可选 rounding 参（ROUND_* 字符串名或 int；None/缺省 → -1 = 不覆写）
int opt_rounding(VM &vm, uint32_t ab, int na, Handle<Dict> kw, int pos) {
    Value rv;
    bool has = false;
    if (na > pos) {
        rv = dm_arg(vm, ab, pos);
        has = true;
    } else if (kw) {
        Str *kn = pyl_str_c(vm, "rounding");
        has = dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), kn, &rv);
    }
    if (!has || v_is_none(rv))
        return -1;
    int m = dec_round_from_value(vm, rv);
    if (m < 0)
        pyl_error(vm, EXC_TYPE, "rounding argument must be one of the ROUND_* constants");
    return m;
}

// 方法操作数：Decimal/int(精确)/float(比较类用) → 值（VAL_UNDEF=不可转）
Value dm_operand(VM &vm, uint32_t ab, int na, int pos, bool allow_float) {
    if (na <= pos)
        return VAL_UNDEF;
    Value v = dm_arg(vm, ab, pos);
    if (v_is_decimal(v) || v_is_int_kind(vm, v) || v_is_bigint(v))
        return v;
    if (allow_float && v_is_double(v))
        return v;
    pyl_error(vm, EXC_TYPE, "operand must be a Decimal, int or float, not '%s'", pyl_type_name(vm, v));
}

// 通用收尾：wrap + 信号检查（产物过信号窗——信号检查可抛、可重入）
Value dm_finish(VM &vm, DecCtx *c, mpd_t *r, uint32_t status) {
    Value rv = dec_wrap(vm, r);
    Root<Value> p(vm, rv);
    dec_signal_check(vm, c, status);
    return p.get();
}

struct OpSlots {
    RootScope::Slot vs[3]; // 操作数槽：十进制值可搬，后续一律 scope.get(vs[i]) 重取
    mpd_t *m[3];
    int n = 0;
};
OpSlots dm_ops(VM &vm, RootScope &scope, uint32_t ab, int na, int count, bool allow_float) {
    OpSlots s{};
    for (int i = 0; i < count; i++) { // nogc: 至多 3 轮（操作数个数），结果已由 scope.slot 显式挂根
        if (na <= i + 1)
            break;
        Value ov = dm_operand(vm, ab, na, i + 1, allow_float);
        if (ov == VAL_UNDEF)
            break;
        Value dv = dec_operand_or_null(vm, ov);
        s.vs[i] = scope.slot(dv);
        dv = scope.get(s.vs[i]);
        if (dv == VAL_UNDEF)
            pyl_error(vm, EXC_TYPE, "cannot convert operand to decimal");
        s.m[i] = dec_ptr(dv);
        s.n++;
    }
    return s;
}

// ---------------- SHAPE A：一元 + 可选 ctx ----
#define DM_UNARY(NAME, MPCALL)                                                                                         \
    static Value dm_##NAME(VM &vm, uint32_t ab, int na, Handle<Dict> kw) {                                             \
        Value self = dm_self(vm, ab);                                                                                  \
        DecCtx *c = opt_ctx(vm, ab, na, kw, 1);                                                                        \
        mpd_context_t mc = dec_mpdctx(c);                                                                              \
        (void)mc;                                                                                                      \
        mpd_t *r = dec_mpd_new_checked(vm);                                                                            \
        uint32_t st = 0;                                                                                               \
        MPCALL;                                                                                                        \
        return dm_finish(vm, c, r, st);                                                                                \
    }

DM_UNARY(exp, mpd_qexp(r, dec_ptr(self), &mc, &st))
DM_UNARY(ln, mpd_qln(r, dec_ptr(self), &mc, &st))
DM_UNARY(log10, mpd_qlog10(r, dec_ptr(self), &mc, &st))
DM_UNARY(sqrt, mpd_qsqrt(r, dec_ptr(self), &mc, &st))
DM_UNARY(normalize, mpd_qreduce(r, dec_ptr(self), &mc, &st))
DM_UNARY(next_minus, mpd_qnext_minus(r, dec_ptr(self), &mc, &st))
DM_UNARY(next_plus, mpd_qnext_plus(r, dec_ptr(self), &mc, &st))
DM_UNARY(copy_abs, {
    uint32_t s2 = 0;
    mpd_qcopy_abs(r, dec_ptr(self), &s2);
    (void)s2;
})
DM_UNARY(copy_negate, {
    uint32_t s2 = 0;
    mpd_qcopy_negate(r, dec_ptr(self), &s2);
    (void)s2;
})
DM_UNARY(conjugate, {
    uint32_t s2 = 0;
    mpd_qcopy(r, dec_ptr(self), &s2);
    (void)s2;
})

// logb（一元，指数值）
DM_UNARY(logb, mpd_qlogb(r, dec_ptr(self), &mc, &st))

// plus/minus（施 context 舍入——CPython 一元 ± 同型）
DM_UNARY(plus, mpd_qplus(r, dec_ptr(self), &mc, &st))
DM_UNARY(minus, mpd_qminus(r, dec_ptr(self), &mc, &st))
DM_UNARY(apply, mpd_qplus(r, dec_ptr(self), &mc, &st)) // 旧名别名

// ---------------- SHAPE B：二元 + 可选 ctx ----
#define DM_BIN(NAME, MPCALL)                                                                                           \
    static Value dm_##NAME(VM &vm, uint32_t ab, int na, Handle<Dict> kw) {                                             \
        Value self = dm_self(vm, ab);                                                                                  \
        RootScope scope(vm); /* 操作数的根进作用域 */                                                                  \
        OpSlots s = dm_ops(vm, scope, ab, na, 1, false);                                                               \
        if (s.n < 1)                                                                                                   \
            pyl_error(vm, EXC_TYPE, "missing required argument");                                                      \
        DecCtx *c = opt_ctx(vm, ab, na, kw, s.n + 1);                                                                  \
        mpd_context_t mc = dec_mpdctx(c);                                                                              \
        (void)mc;                                                                                                      \
        mpd_t *r = dec_mpd_new_checked(vm);                                                                            \
        uint32_t st = 0;                                                                                               \
        MPCALL;                                                                                                        \
        return dm_finish(vm, c, r, st);                                                                                \
    }

DM_BIN(max, mpd_qmax(r, dec_ptr(self), s.m[0], &mc, &st))
DM_BIN(max_mag, mpd_qmax_mag(r, dec_ptr(self), s.m[0], &mc, &st))
DM_BIN(min, mpd_qmin(r, dec_ptr(self), s.m[0], &mc, &st))
DM_BIN(min_mag, mpd_qmin_mag(r, dec_ptr(self), s.m[0], &mc, &st))
DM_BIN(remainder_near, mpd_qrem_near(r, dec_ptr(self), s.m[0], &mc, &st))
DM_BIN(logical_and, mpd_qand(r, dec_ptr(self), s.m[0], &mc, &st))
DM_BIN(logical_or, mpd_qor(r, dec_ptr(self), s.m[0], &mc, &st))
DM_BIN(logical_xor, mpd_qxor(r, dec_ptr(self), s.m[0], &mc, &st))
DM_BIN(next_toward, mpd_qnext_toward(r, dec_ptr(self), s.m[0], &mc, &st))
DM_BIN(rotate, mpd_qrotate(r, dec_ptr(self), s.m[0], &mc, &st))
DM_BIN(shift, mpd_qshift(r, dec_ptr(self), s.m[0], &mc, &st))
DM_BIN(scaleb, mpd_qscaleb(r, dec_ptr(self), s.m[0], &mc, &st))

// copy_sign（无 ctx 参——信号不产生）
static Value dm_copy_sign(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    Value self = dm_self(vm, ab);
    RootScope scope(vm); // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 1, false);
    if (s.n < 1)
        pyl_error(vm, EXC_TYPE, "missing required argument");
    mpd_t *r = dec_mpd_new_checked(vm);
    uint32_t st = 0;
    mpd_qcopy(r, dec_ptr(self), &st);
    mpd_set_sign(r, mpd_sign(s.m[0]));
    return dm_finish(vm, nullptr, r, 0);
}

// logical_invert（一元，无 ctx 溢出？有 ctx——IBM spec logical 族走 ctx prec）
DM_UNARY(logical_invert, mpd_qinvert(r, dec_ptr(self), &mc, &st))

// compare（→ int -1/0/1；qNaN 安静返回 NaN，sNaN 信号 InvalidOperation）
static Value dm_compare(VM &vm, uint32_t ab, int na, Handle<Dict> kw) {
    Value self = dm_self(vm, ab);
    RootScope scope(vm);                            // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 1, true); // float 允许（比较精确）
    if (s.n < 1)
        pyl_error(vm, EXC_TYPE, "missing required argument");
    DecCtx *c = opt_ctx(vm, ab, na, kw, s.n + 1);
    if (mpd_issnan(dec_ptr(self)) || mpd_issnan(s.m[0])) {
        dec_signal_check(vm, c, MPD_Invalid_operation);
        return dec_construct(vm, v_ptrv(pyl_str_c(vm, "NaN")), nullptr);
    }
    if (mpd_isnan(dec_ptr(self)) || mpd_isnan(s.m[0]))
        return dec_construct(vm, v_ptrv(pyl_str_c(vm, "NaN")), nullptr);
    uint32_t st = 0;
    int cr = mpd_qcmp(dec_ptr(self), s.m[0], &st);
    dec_signal_check(vm, c, st);
    return pyl_int(vm, cr);
}

// compare_total / compare_total_mag（→ int；NaN 全序、无信号）
static Value dm_compare_total_impl(VM &vm, uint32_t ab, int na, bool mag) {
    Value self = dm_self(vm, ab);
    RootScope scope(vm); // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 1, false);
    if (s.n < 1)
        pyl_error(vm, EXC_TYPE, "missing required argument");
    mpd_t *res = dec_mpd_new_checked(vm);
    if (mag)
        mpd_compare_total_mag(res, dec_ptr(self), s.m[0]);
    else
        mpd_compare_total(res, dec_ptr(self), s.m[0]);
    uint32_t st2 = 0;
    mpd_ssize_t cr = mpd_qget_ssize(res, &st2);
    mpd_del(res);
    return pyl_int(vm, (int64_t)cr);
}
static Value dm_compare_total(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    return dm_compare_total_impl(vm, ab, na, false);
}
static Value dm_compare_total_mag(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    return dm_compare_total_impl(vm, ab, na, true);
}

// compare_signal（→ int；NaN 恒信号）
static Value dm_compare_signal(VM &vm, uint32_t ab, int na, Handle<Dict> kw) {
    Value self = dm_self(vm, ab);
    RootScope scope(vm); // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 1, true);
    if (s.n < 1)
        pyl_error(vm, EXC_TYPE, "missing required argument");
    DecCtx *c = opt_ctx(vm, ab, na, kw, s.n + 1);
    mpd_context_t mc = dec_mpdctx(c);
    mpd_t *rr = dec_mpd_new_checked(vm);
    uint32_t st = 0;
    mpd_qcompare_signal(rr, dec_ptr(self), s.m[0], &mc, &st);
    mpd_ssize_t cr = 0;
    if (!mpd_isnan(rr)) {
        uint32_t s2 = 0;
        cr = mpd_qget_ssize(rr, &s2); // -1/0/1（decimal 编码读回）
    }
    mpd_del(rr);
    dec_signal_check(vm, c, st);
    return pyl_int(vm, (int64_t)cr);
}

// ---------------- SHAPE C：谓词 ----
#define DM_PRED(NAME, COND)                                                                                            \
    static Value dm_##NAME(VM &vm, uint32_t ab, int, Handle<Dict>) {                                                   \
        Value self = dm_self(vm, ab);                                                                                  \
        return COND ? VAL_TRUE : VAL_FALSE;                                                                            \
    }

DM_PRED(is_canonical, mpd_iscanonical(dec_ptr(self)))
DM_PRED(is_finite, mpd_isfinite(dec_ptr(self)))
DM_PRED(is_infinite, mpd_isinfinite(dec_ptr(self)))
DM_PRED(is_nan, mpd_isnan(dec_ptr(self)))
DM_PRED(is_qnan, mpd_isqnan(dec_ptr(self)))
DM_PRED(is_signed, mpd_issigned(dec_ptr(self)))
DM_PRED(is_snan, mpd_issnan(dec_ptr(self)))
DM_PRED(is_zero, mpd_iszero(dec_ptr(self)))
DM_PRED(is_integer, mpd_isinteger(dec_ptr(self)))

static Value dm_is_subnormal(VM &vm, uint32_t ab, int na, Handle<Dict> kw) {
    Value self = dm_self(vm, ab);
    DecCtx *c = opt_ctx(vm, ab, na, kw, 1);
    mpd_context_t mc = dec_mpdctx(c);
    return mpd_issubnormal(dec_ptr(self), &mc) ? VAL_TRUE : VAL_FALSE;
}

// ---------------- SHAPE D：杂项 ----
static Value dm_adjusted(VM &vm, uint32_t ab, int, Handle<Dict>) {
    return pyl_int(vm, mpd_adjexp(dec_ptr(dm_self(vm, ab))));
}

static Value dm_radix(VM &vm, uint32_t, int, Handle<Dict>) { return pyl_int(vm, 10); }

// as_tuple：(sign, digits 元组, exponent)（NaN/Inf：exponent 为 'n'/'F'——CPython 同型；差异：无 DecimalTuple
// 具名元组形态，文档记档）
static Value dm_as_tuple(VM &vm, uint32_t ab, int, Handle<Dict>) {
    Value self = dm_self(vm, ab);
    mpd_t *d = dec_ptr(self);
    Tuple *t = nullptr;
    if (mpd_isspecial(d)) {
        Value iv3[3];
        iv3[0] = pyl_int(vm, mpd_issigned(d) ? 1 : 0);
        Value dv = v_ptrv(pyl_new_tuple(vm, nullptr, 0));
        iv3[1] = dv;
        Str *vs = pyl_str_c(vm, mpd_issnan(d) ? "N" : (mpd_isnan(d) ? "n" : "F"));
        iv3[2] = v_ptrv(vs);
        t = pyl_new_tuple(vm, iv3, 3);
    } else {
        char *scis = mpd_to_sci(d, 1);
        if (!scis)
            pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
        DecParsed p = dec_parse_sci(scis);
        mpd_free(scis);
        List *lst = pyl_new_list(vm);
        for (size_t i = 0; i < p.digits.size(); i++)
            list_push(vm, lst, pyl_int(vm, p.digits[i] - '0'));
        Value dv = v_ptrv(pyl_new_tuple(vm, lst->items, lst->size));
        Value iv3[3] = {pyl_int(vm, p.neg ? 1 : 0), dv, pyl_int(vm, p.exp10)};
        t = pyl_new_tuple(vm, iv3, 3);
    }
    return v_ptrv(t);
}

// as_integer_ratio
static Value dm_as_integer_ratio(VM &vm, uint32_t ab, int, Handle<Dict>) {
    Value self = dm_self(vm, ab);
    mpd_t *d = dec_ptr(self);
    if (mpd_isspecial(d))
        pyl_error(vm, EXC_VALUE, "cannot convert Infinity or NaN to integer ratio");
    char *scis = mpd_to_sci(d, 1);
    if (!scis)
        pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
    DecParsed p = dec_parse_sci(scis);
    mpd_free(scis);
    if (p.exp10 > 1000000 || p.exp10 < -1000000)
        pyl_error(vm, EXC_OVERFLOW, "decimal: exponent too large for as_integer_ratio");
    int64_t k = p.exp10 < 0 ? -p.exp10 : 0;
    // 正指数：值 = digits × 10^exp10，本身就是整数——分子补零、分母为 1。
    std::string nstr = (p.neg ? "-" : "") + p.digits + (p.exp10 > 0 ? std::string((size_t)p.exp10, '0') : "");
    bool okn = false, okd = false;
    BigInt *num = bi_from_dec(vm, nstr.c_str(), (uint32_t)nstr.size(), &okn);
    BigInt *den = nullptr;
    if (k == 0) {
        den = bi_from_i64(vm, 1);
        okd = true;
    } else {
        // 分母另建名对象：同一条表达式里的临时 std::string 在 bi_from_dec 长跳时不会析构
        std::string dstr;
        dstr.push_back('1');
        dstr.append((size_t)k, '0');
        den = bi_from_dec(vm, dstr.c_str(), (uint32_t)dstr.size(), &okd);
    }
    if (!okn || !okd)
        pyl_error(vm, EXC_VALUE, "ratio conversion failed");
    if (k > 0 && num->len != 0) {
        // gcd(|num|, 10^k)：辗转相除（OP_MOD 在非负对上余数恒非负）。
        Value a = num->neg ? big_arith(vm, OP_MUL, num, bi_from_i64(vm, -1)) : v_ptrv(num);
        Value b = v_ptrv(den);
        auto is_zero = [](Value v) {
            if (v_is_int(v))
                return v_int(v) == 0;
            return v_is_ptr(v) && v_ptr(v)->tt == T_BIGINT && ((BigInt *)v_ptr(v))->len == 0;
        };
        while (!is_zero(b)) { // nogc: 纯 BigInt 算术无重入 GC 点
            Value r2 = big_arith(vm, OP_MOD, bi_of_value(vm, a), bi_of_value(vm, b));
            a = b;
            b = r2;
        }
        bool unit = v_is_int(a) && v_int(a) == 1; // gcd==1 免除
        if (!unit) {
            Value n2 = big_arith(vm, OP_IDIV, num, bi_of_value(vm, a));
            Value d2 = big_arith(vm, OP_IDIV, den, bi_of_value(vm, a));
            num = bi_of_value(vm, n2);
            den = bi_of_value(vm, d2);
        }
    }
    Value nv = bi_canonical(vm, num);
    Value dv = bi_canonical(vm, den);
    Value iv2[2] = {nv, dv};
    Tuple *t = pyl_new_tuple(vm, iv2, 2);
    return v_ptrv(t);
}

// number_class（→ str：'+Normal' 等；mpd_class 直出）
static Value dm_number_class(VM &vm, uint32_t ab, int na, Handle<Dict> kw) {
    Value self = dm_self(vm, ab);
    DecCtx *c = opt_ctx(vm, ab, na, kw, 1);
    mpd_context_t mc = dec_mpdctx(c);
    const char *s = mpd_class(dec_ptr(self), &mc);
    return v_ptrv(pyl_str_c(vm, s));
}

// to_eng_string / str 形态
static Value dm_to_eng_string(VM &vm, uint32_t ab, int na, Handle<Dict> kw) {
    Value self = dm_self(vm, ab);
    DecCtx *c = opt_ctx(vm, ab, na, kw, 1);
    char *s = mpd_to_eng(dec_ptr(self), c->capitals);
    if (!s)
        pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
    std::string r(s);
    mpd_free(s);
    return v_ptrv(pyl_str_new(vm, r.data(), (uint32_t)r.size(), false));
}

// quantize(exp[, rounding[, context]])——legacy 兼容：第二位参为 Context 时直接作 ctx（CPython _decimal 同型）
static Value dm_quantize(VM &vm, uint32_t ab, int na, Handle<Dict> kw) {
    Value self = dm_self(vm, ab);
    RootScope scope(vm); // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 1, false);
    if (s.n < 1)
        pyl_error(vm, EXC_TYPE, "missing required argument");
    DecCtx *c = nullptr;
    int rounding = -1;
    if (na > 2 && v_is_decctx(dm_arg(vm, ab, 2))) {
        c = dec_as_ctx(dm_arg(vm, ab, 2)); // legacy 位置 context
    } else {
        rounding = opt_rounding(vm, ab, na, kw, 2);
        c = opt_ctx(vm, ab, na, kw, 3);
    }
    mpd_context_t mc = dec_mpdctx(c);
    if (rounding >= 0)
        mc.round = (uint8_t)rounding;
    mpd_t *r = dec_mpd_new_checked(vm);
    uint32_t st = 0;
    mpd_qquantize(r, dec_ptr(self), s.m[0], &mc, &st);
    return dm_finish(vm, c, r, st);
}

// to_integral_value(rounding=None, context=None)（无信号；rounding 缺省=ctx 舍入；legacy：位置 Context 直认）
static Value dm_to_integral_value(VM &vm, uint32_t ab, int na, Handle<Dict> kw) {
    Value self = dm_self(vm, ab);
    DecCtx *c = nullptr;
    int rounding = -1;
    if (na > 1 && v_is_decctx(dm_arg(vm, ab, 1))) {
        c = dec_as_ctx(dm_arg(vm, ab, 1));
    } else {
        rounding = opt_rounding(vm, ab, na, kw, 1);
        c = opt_ctx(vm, ab, na, kw, 2);
    }
    mpd_context_t mc = dec_mpdctx(c);
    if (rounding >= 0)
        mc.round = (uint8_t)rounding;
    mpd_t *r = dec_mpd_new_checked(vm);
    uint32_t st = 0;
    mpd_qround_to_int(r, dec_ptr(self), &mc, &st);
    return dm_finish(vm, c, r, st);
}

// to_integral_exact(rounding=None, context=None)（信号 Inexact/Rounded）
static Value dm_to_integral_exact(VM &vm, uint32_t ab, int na, Handle<Dict> kw) {
    Value self = dm_self(vm, ab);
    DecCtx *c = nullptr;
    int rounding = -1;
    if (na > 1 && v_is_decctx(dm_arg(vm, ab, 1))) {
        c = dec_as_ctx(dm_arg(vm, ab, 1));
    } else {
        rounding = opt_rounding(vm, ab, na, kw, 1);
        c = opt_ctx(vm, ab, na, kw, 2);
    }
    mpd_context_t mc = dec_mpdctx(c);
    if (rounding >= 0)
        mc.round = (uint8_t)rounding;
    mpd_t *r = dec_mpd_new_checked(vm);
    uint32_t st = 0;
    mpd_qround_to_intx(r, dec_ptr(self), &mc, &st);
    return dm_finish(vm, c, r, st);
}

// to_integral = to_integral_value（CPython 兼容别名）
static Value dm_to_integral(VM &vm, uint32_t ab, int na, Handle<Dict> kw) {
    return dm_to_integral_value(vm, ab, na, kw);
}

// fma(other, third[, context])
static Value dm_fma(VM &vm, uint32_t ab, int na, Handle<Dict> kw) {
    Value self = dm_self(vm, ab);
    RootScope scope(vm); // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 2, false);
    if (s.n < 2)
        pyl_error(vm, EXC_TYPE, "fma() takes at least 2 arguments");
    DecCtx *c = opt_ctx(vm, ab, na, kw, 3);
    mpd_context_t mc = dec_mpdctx(c);
    mpd_t *r = dec_mpd_new_checked(vm);
    uint32_t st = 0;
    mpd_qfma(r, dec_ptr(self), s.m[0], s.m[1], &mc, &st);
    return dm_finish(vm, c, r, st);
}

// 拷贝（共享 mpd 不安全——值拷贝）
static Value dm_copy(VM &vm, uint32_t ab, int, Handle<Dict>) {
    Value self = dm_self(vm, ab);
    mpd_t *r = dec_mpd_new_checked(vm);
    uint32_t st = 0;
    mpd_qcopy(r, dec_ptr(self), &st);
    return dm_finish(vm, nullptr, r, st);
}

// from_float（类方法：W_CLASSMETHOD 包装，arg 0 = cls，arg 1 = v）
static Value dm_from_float(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    if (na != 2)
        pyl_error(vm, EXC_TYPE, "from_float() takes exactly one argument (%d given)", na > 0 ? na - 1 : 0);
    Value v = dm_arg(vm, ab, 1);
    if (v_is_double(v)) {
        Value r = dec_from_double_exact(vm, v_dbl(v));
        Root<Value> p(vm, r);
        dec_signal_check(vm, nullptr, kSigBits[DEC_S_FLOATOP]);
        return p.get();
    }
    if (v_is_int(v) || (v_is_ptr(v) && (v_ptr(v)->tt == T_INT64 || v_ptr(v)->tt == T_BIGINT)))
        return dec_construct(vm, v, nullptr);
    pyl_error(vm, EXC_TYPE, "argument must be int or float");
    return VAL_NONE;
}

} // namespace

// ---------------- Context 属性拦截 ----
bool dec_ctx_getattr(VM &vm, DecCtx *c, Str *name, Value *out) {
    const char *n = name->data;
    if (!strcmp(n, "prec")) {
        *out = pyl_int(vm, c->prec);
        return true;
    }
    if (!strcmp(n, "Emin")) {
        *out = pyl_int(vm, c->emin);
        return true;
    }
    if (!strcmp(n, "Emax")) {
        *out = pyl_int(vm, c->emax);
        return true;
    }
    if (!strcmp(n, "rounding")) {
        *out = v_ptrv(pyl_str_c(vm, dec_round_name(c->round)));
        return true;
    }
    if (!strcmp(n, "clamp")) {
        *out = pyl_int(vm, c->clamp);
        return true;
    }
    if (!strcmp(n, "capitals")) {
        *out = pyl_int(vm, c->capitals);
        return true;
    }
    if (!strcmp(n, "flags") || !strcmp(n, "traps")) {
        // 先判指针再装盒：原先 v_ptrv(指针) 之后才用 v_is_ptr 判——v_is_ptr 只看标签，空指针照样通过，返回的是包着
        // nullptr 的值
        Dict *sd = !strcmp(n, "flags") ? c->flags : c->traps;
        if (sd)
            *out = v_ptrv(sd);
        else {
            // 未注册期防御（bootstrap 建的 ctx 在 _use_exceptions 前可能空）
            *out = v_ptrv(pyl_new_dict(vm));
        }
        return true;
    }
    return false; // 落方法表（add/sqrt/__enter__…）
}

// 六个标量字段的"校验+赋值"公共体：dec_ctx_setattr 与 dec_ctx_construct 同口径。
static bool dec_ctx_set_scalar(VM &vm, DecCtx *c, const char *n, Value v) {
    int64_t i;
    if (!strcmp(n, "prec")) {
        if (!v_as_int64(vm, v, &i))
            pyl_error(vm, EXC_TYPE, "'prec' must be an integer");
        if (i < 1 || i > MPD_MAX_PREC)
            pyl_error(vm, EXC_VALUE, "valid prec range is [1, MAX_PREC]");
        c->prec = i;
    } else if (!strcmp(n, "Emin")) {
        if (!v_as_int64(vm, v, &i))
            pyl_error(vm, EXC_TYPE, "'Emin' must be an integer");
        if (i > 0 || i < MPD_MIN_EMIN)
            pyl_error(vm, EXC_VALUE, "valid Emin range is [MIN_EMIN, 0]");
        c->emin = i;
    } else if (!strcmp(n, "Emax")) {
        if (!v_as_int64(vm, v, &i))
            pyl_error(vm, EXC_TYPE, "'Emax' must be an integer");
        if (i < 0 || i > MPD_MAX_EMAX)
            pyl_error(vm, EXC_VALUE, "valid Emax range is [0, MAX_EMAX]");
        c->emax = i;
    } else if (!strcmp(n, "rounding")) {
        int r = dec_round_from_value(vm, v);
        if (r < 0)
            pyl_error(vm, EXC_VALUE, "rounding must be one of the ROUND_* constants");
        c->round = (uint8_t)r;
    } else if (!strcmp(n, "clamp")) {
        if (!v_as_int64(vm, v, &i))
            pyl_error(vm, EXC_TYPE, "'clamp' must be an integer");
        if (i != 0 && i != 1)
            pyl_error(vm, EXC_VALUE, "valid clamp values are 0 and 1");
        c->clamp = (uint8_t)i;
    } else if (!strcmp(n, "capitals")) {
        if (!v_as_int64(vm, v, &i))
            pyl_error(vm, EXC_TYPE, "'capitals' must be an integer");
        if (i != 0 && i != 1)
            pyl_error(vm, EXC_VALUE, "valid capitals values are 0 and 1");
        c->capitals = (uint8_t)i;
    } else {
        return false;
    }
    return true;
}

void dec_ctx_setattr(VM &vm, DecCtx *c, Str *name, Value v) {
    const char *n = name->data;
    if (dec_ctx_set_scalar(vm, c, n, v))
        return;
    if (!strcmp(n, "flags") || !strcmp(n, "traps")) {
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_DICT))
            pyl_error(vm, EXC_TYPE, "'%s' must be a dict (signal -> bool)", n);
        if (!strcmp(n, "flags"))
            c->flags = (Dict *)v_ptr(v);
        else
            c->traps = (Dict *)v_ptr(v);
        gc_barrier(vm, (GCObject *)c, v); // 替换子引用——写屏障保幼年字典
    } else {
        pyl_error(vm, EXC_ATTRIBUTE, "'Context' object has no attribute '%s'", n);
    }
}

// Context 构造器：Context(prec=None, rounding=None, Emin=None, Emax=None, capitals=None, clamp=None, flags=None,
// traps=None)
Value dec_ctx_construct(VM &vm, uint32_t ab, int na, Handle<Dict> kw) {
    static const char *kNames[8] = {
        "prec", "rounding", "Emin", "Emax", "capitals", "clamp", "flags", "traps",
    };
    RootScope scope(vm);
    RootScope::Slot vs[8];
    for (int i = 0; i < 8; i++)
        vs[i] = scope.slot(VAL_UNDEF);
    for (int i = 0; i < na && i < 8; i++)
        scope.set(vs[i], dm_arg(vm, ab, i));
    if (kw) { // 8 次查 kw：Handle 槽随 GC 自动更新
        for (int i = 0; i < 8; i++) {
            if (scope.get(vs[i]) != VAL_UNDEF)
                continue;
            Str *kn = pyl_str_c(vm, kNames[i]);
            Value v;
            if (dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), kn, &v))
                scope.set(vs[i], v);
        }
    }
    Value cv = dec_ctx_new_value(vm); // 默认 preset + 全键 flags/traps
    // T_DECCTX 结构非移动：挂根保活即可，返回值不须按搬迁槽重取。
    RootScope::Slot cvslot = scope.slot(cv);
    DecCtx *c = dec_as_ctx(scope.get(cvslot));
    // 标量六字段（kNames[0..5]：prec/rounding/Emin/Emax/capitals/clamp）——校验+赋值与 setattr 同口径单一实身
    for (int i = 0; i < 6; i++) { // nogc: 每轮只做校验赋值，本轮不产出对象
        Value fv = scope.get(vs[i]);
        if (fv == VAL_UNDEF || v_is_none(fv))
            continue;
        dec_ctx_set_scalar(vm, c, kNames[i], fv);
    }
    // flags/traps：从给定 dict 拷入（键=信号类）
    for (int fi = 6; fi <= 7; fi++) { // nogc: 每轮只调 dict_set，本轮不产出对象
        Value fv = scope.get(vs[fi]);
        if (fv == VAL_UNDEF || v_is_none(fv))
            continue;
        if (!(v_is_ptr(fv) && v_ptr(fv)->tt == T_DICT))
            pyl_error(vm, EXC_TYPE, "'%s' must be a dict (signal -> bool)", kNames[fi]);
        Dict *dst = fi == 6 ? c->flags : c->traps;
        if (!dst)
            continue;
        Root<Value> ps(vm, fv);
        for (uint32_t e = 0;; e++) { // nogc: 每轮只调 dict_set，本轮不产出对象
            Dict *src = (Dict *)v_ptr(ps.get());
            if (!src->entries || e >= src->esize)
                break;
            if (src->entries[e].k == VAL_UNDEF)
                continue;
            dict_set(vm, ::pyl::root_arg(vm, fi == 6 ? c->flags : c->traps), src->entries[e].k,
                     v_truthy_raw(src->entries[e].v) // nopin: src 每轮循环先声明；实参求值在 dict_set 前完成
                         ? VAL_TRUE
                         : VAL_FALSE);
        }
    }
    return scope.get(cvslot);
}

// round(d[, n])：无 n → to_integral_value(HALF_EVEN)
Value dec_round_builtin(VM &vm, Value d, int64_t nd, bool has_nd) {
    if (has_nd && (nd < -MPD_MAX_PREC || nd > MPD_MAX_PREC))
        pyl_error(vm, EXC_VALUE, "invalid decimal round digits");
    DecCtx *cur = dec_ctx_current(vm);
    mpd_context_t mc = dec_mpdctx(cur);
    mc.round = MPD_ROUND_HALF_EVEN;
    mpd_t *r = dec_mpd_new_checked(vm);
    MpdRawHold hr{r};
    uint32_t st = 0;
    if (!has_nd) {
        mpd_qround_to_int(r, dec_ptr(d), &mc, &st);
    } else {
        char eb[32];
        snprintf(eb, sizeof eb, "1E%lld", (long long)-nd);
        uint32_t s2 = 0;
        mpd_t *q = dec_mpd_new_checked(vm); // 此处 OOM 长跳：r 由 ghr 释放
        MpdRawHold hq{q};
        mpd_qset_string_exact(q, eb, &s2);
        mpd_qquantize(r, dec_ptr(d), q, &mc, &st);
        mpd_del(q);
        hq.p = nullptr;
        st |= s2;
    }
    hr.p = nullptr; // 所有权交 dec_wrap（其内部守卫接管）
    return dm_finish(vm, cur, r, st);
}

// ---------------- Context 方法（PK_DECCTX 表） ----
namespace {

Value cm_self(VM &vm, uint32_t ab) { return vm.co->vs.slots[ab]; }

// ctx 内建操作：x（+y（+z））→ Decimal（信号计入 ctx 自身）
#define CM_OP1(NAME, MPCALL)                                                                                           \
    static Value cm_##NAME(VM &vm, uint32_t ab, int na, Handle<Dict>) {                                                \
        DecCtx *c = dec_as_ctx(cm_self(vm, ab));                                                                       \
        RootScope scope(vm); /* 操作数的根进作用域 */                                                                  \
        OpSlots s = dm_ops(vm, scope, ab, na, 1, false);                                                               \
        if (s.n < 1)                                                                                                   \
            pyl_error(vm, EXC_TYPE, "missing required argument");                                                      \
        mpd_context_t mc = dec_mpdctx(c);                                                                              \
        (void)mc;                                                                                                      \
        mpd_t *r = dec_mpd_new_checked(vm);                                                                            \
        uint32_t st = 0;                                                                                               \
        MPCALL;                                                                                                        \
        return dm_finish(vm, c, r, st);                                                                                \
    }
#define CM_OP2(NAME, MPCALL)                                                                                           \
    static Value cm_##NAME(VM &vm, uint32_t ab, int na, Handle<Dict>) {                                                \
        DecCtx *c = dec_as_ctx(cm_self(vm, ab));                                                                       \
        RootScope scope(vm); /* 操作数的根进作用域 */                                                                  \
        OpSlots s = dm_ops(vm, scope, ab, na, 2, false);                                                               \
        if (s.n < 2)                                                                                                   \
            pyl_error(vm, EXC_TYPE, "missing required argument");                                                      \
        mpd_context_t mc = dec_mpdctx(c);                                                                              \
        (void)mc;                                                                                                      \
        mpd_t *r = dec_mpd_new_checked(vm);                                                                            \
        uint32_t st = 0;                                                                                               \
        MPCALL;                                                                                                        \
        return dm_finish(vm, c, r, st);                                                                                \
    }

CM_OP1(c_abs, mpd_qabs(r, s.m[0], &mc, &st))
CM_OP1(c_exp, mpd_qexp(r, s.m[0], &mc, &st))
CM_OP1(c_ln, mpd_qln(r, s.m[0], &mc, &st))
CM_OP1(c_log10, mpd_qlog10(r, s.m[0], &mc, &st))
CM_OP1(c_logb, mpd_qlogb(r, s.m[0], &mc, &st))
CM_OP1(c_minus, mpd_qminus(r, s.m[0], &mc, &st))
CM_OP1(c_plus, mpd_qplus(r, s.m[0], &mc, &st))
CM_OP1(c_sqrt, mpd_qsqrt(r, s.m[0], &mc, &st))
CM_OP1(c_normalize, mpd_qreduce(r, s.m[0], &mc, &st))
CM_OP1(c_next_minus, mpd_qnext_minus(r, s.m[0], &mc, &st))
CM_OP1(c_next_plus, mpd_qnext_plus(r, s.m[0], &mc, &st))
CM_OP1(c_to_integral, mpd_qround_to_int(r, s.m[0], &mc, &st))
CM_OP1(c_to_integral_value, mpd_qround_to_int(r, s.m[0], &mc, &st))
CM_OP1(c_to_integral_exact, mpd_qround_to_intx(r, s.m[0], &mc, &st))

CM_OP2(c_add, mpd_qadd(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_subtract, mpd_qsub(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_multiply, mpd_qmul(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_divide, mpd_qdiv(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_divideint, mpd_qdivint(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_remainder, mpd_qrem(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_remainder_near, mpd_qrem_near(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_max, mpd_qmax(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_max_mag, mpd_qmax_mag(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_min, mpd_qmin(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_min_mag, mpd_qmin_mag(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_next_toward, mpd_qnext_toward(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_quantize, mpd_qquantize(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_rotate, mpd_qrotate(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_scaleb, mpd_qscaleb(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_shift, mpd_qshift(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_logical_and, mpd_qand(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_logical_or, mpd_qor(r, s.m[0], s.m[1], &mc, &st))
CM_OP2(c_logical_xor, mpd_qxor(r, s.m[0], s.m[1], &mc, &st))

static Value cm_power(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    RootScope scope(vm); // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 3, false);
    if (s.n < 2)
        pyl_error(vm, EXC_TYPE, "power() takes at least 2 arguments");
    mpd_context_t mc = dec_mpdctx(c);
    mpd_t *r = dec_mpd_new_checked(vm);
    MpdRawHold hr{r};
    uint32_t st = 0;
    if (s.n >= 3) {
        // 原实现这里分配了一个从未使用的 q（死分配），一并删除。
        mpd_qpowmod(r, s.m[0], s.m[1], s.m[2], &mc, &st);
    } else {
        mpd_qpow(r, s.m[0], s.m[1], &mc, &st);
    }
    hr.p = nullptr;
    return dm_finish(vm, c, r, st);
}

static Value cm_fma(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    RootScope scope(vm); // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 3, false);
    if (s.n < 3)
        pyl_error(vm, EXC_TYPE, "fma() takes 3 arguments");
    mpd_context_t mc = dec_mpdctx(c);
    mpd_t *r = dec_mpd_new_checked(vm);
    uint32_t st = 0;
    mpd_qfma(r, s.m[0], s.m[1], s.m[2], &mc, &st);
    return dm_finish(vm, c, r, st);
}

static Value cm_divmod(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    RootScope scope(vm); // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 2, false);
    if (s.n < 2)
        pyl_error(vm, EXC_TYPE, "missing required argument");
    mpd_context_t mc = dec_mpdctx(c);
    mpd_t *q = dec_mpd_new_checked(vm);
    MpdRawHold hq{q};
    mpd_t *r = dec_mpd_new_checked(vm); // 此处 OOM 长跳：q 由 ghq 释放
    MpdRawHold hr{r};
    uint32_t st = 0;
    mpd_qdivmod(q, r, s.m[0], s.m[1], &mc, &st); // IBM spec 截断语义（同 dec_arith 注）
    hq.p = nullptr;                              // 所有权交 dec_wrap
    Value qv = dec_wrap(vm, q);
    hr.p = nullptr;
    Value rv = dec_wrap(vm, r);
    Root<Value> lpq(RootLocalTag{}, vm, qv);
    Root<Value> lpr(RootLocalTag{}, vm, rv);
    dec_signal_check(vm, c, st);
    Value iv2[2] = {qv, rv};
    Tuple *t = pyl_new_tuple(vm, iv2, 2);
    return v_ptrv(t);
}

// ceil/floor（→ int：to_integral 后取整值）
static Value cm_ceilfloor(VM &vm, uint32_t ab, int na, bool ceil) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    RootScope scope(vm); // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 1, false);
    if (s.n < 1)
        pyl_error(vm, EXC_TYPE, "missing required argument");
    mpd_context_t mc = dec_mpdctx(c);
    mc.round = ceil ? MPD_ROUND_CEILING : MPD_ROUND_FLOOR;
    mpd_t *r = dec_mpd_new_checked(vm);
    uint32_t st = 0;
    mpd_qround_to_int(r, s.m[0], &mc, &st);
    Value rv = dm_finish(vm, c, r, st);
    Root<Value> p(vm, rv);
    Value iv = dec_to_int(vm, (Decimal *)v_ptr(rv));
    return iv;
}
static Value cm_ceil(VM &vm, uint32_t ab, int na, Handle<Dict>) { return cm_ceilfloor(vm, ab, na, true); }
static Value cm_floor(VM &vm, uint32_t ab, int na, Handle<Dict>) { return cm_ceilfloor(vm, ab, na, false); }

static Value cm_copy(VM &vm, uint32_t ab, int, Handle<Dict>) {
    DecCtx *src = dec_as_ctx(cm_self(vm, ab));
    Value cv = dec_ctx_new_value(vm);
    DecCtx *c = dec_as_ctx(cv);
    RootScope scope(vm); // T_DECCTX 非移动：挂根保活，返回 cv 不须槽重取
    scope.pin(cv);
    c->prec = src->prec;
    c->emax = src->emax;
    c->emin = src->emin;
    c->round = src->round;
    c->clamp = src->clamp;
    c->capitals = src->capitals;
    // flags/traps 拷入（键序保持）
    for (int fi = 0; fi < 2; fi++) { // nogc: 每轮只调 dict_set，本轮不产出对象
        Dict *from0 = fi == 0 ? src->flags : src->traps;
        Dict *to0 = fi == 0 ? c->flags : c->traps;
        if (!from0 || !to0)
            continue;
        Root<Value> pf(vm, v_ptrv(from0));
        for (uint32_t e = 0;; e++) { // nogc: 每轮只调 dict_set，本轮不产出对象
            Dict *from = (Dict *)v_ptr(pf.get());
            if (!from->entries || e >= from->esize)
                break;
            if (from->entries[e].k == VAL_UNDEF)
                continue;
            dict_set(vm, ::pyl::root_arg(vm, fi == 0 ? c->flags : c->traps), from->entries[e].k,
                     v_truthy_raw(from->entries[e].v) // nopin: from 每轮先取 pf.get()；实参求值在 dict_set 前
                         ? VAL_TRUE
                         : VAL_FALSE);
        }
    }
    return cv;
}

static Value cm_clear_flags(VM &vm, uint32_t ab, int, Handle<Dict>) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    if (c->flags) {
        Dict *d = c->flags;
        for (uint32_t e = 0; e < d->esize; e++)
            if (d->entries[e].k != VAL_UNDEF)
                d->entries[e].v = VAL_FALSE;
    }
    return VAL_NONE;
}

static Value cm_clear_traps(VM &vm, uint32_t ab, int, Handle<Dict>) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    if (c->traps) {
        Dict *d = c->traps;
        for (uint32_t e = 0; e < d->esize; e++)
            if (d->entries[e].k != VAL_UNDEF)
                d->entries[e].v = VAL_FALSE;
    }
    return VAL_NONE;
}

static Value cm_create_decimal(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    if (na < 2)
        pyl_error(vm, EXC_TYPE, "create_decimal() takes 1 argument");
    Value v = dm_arg(vm, ab, 1);
    if (v_is_double(v))
        pyl_error(vm, EXC_TYPE, "create_decimal() does not accept floats; use create_decimal_from_float()");
    Value r = dec_construct(vm, v, nullptr);
    // 施 ctx 舍入（CPython create_decimal = construct + ctx 舍入）
    mpd_context_t mc = dec_mpdctx(c);
    mpd_t *rr = dec_mpd_new_checked(vm);
    uint32_t st = 0;
    mpd_qplus(rr, dec_ptr(r), &mc, &st);
    return dm_finish(vm, c, rr, st);
}

static Value cm_create_decimal_from_float(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    if (na < 2 || !v_is_double(dm_arg(vm, ab, 1)))
        pyl_error(vm, EXC_TYPE, "create_decimal_from_float() takes one float argument");
    Value exact = dec_from_double_exact(vm, v_dbl(dm_arg(vm, ab, 1)));
    mpd_context_t mc = dec_mpdctx(c);
    mpd_t *rr = dec_mpd_new_checked(vm);
    uint32_t st = kSigBits[DEC_S_FLOATOP];
    mpd_qplus(rr, dec_ptr(exact), &mc, &st);
    return dm_finish(vm, c, rr, st);
}

// Etiny/Etop
static Value cm_Etiny(VM &vm, uint32_t ab, int, Handle<Dict>) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    return pyl_int(vm, c->emin - (c->prec - 1));
}
static Value cm_Etop(VM &vm, uint32_t ab, int, Handle<Dict>) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    return pyl_int(vm, c->emax - (c->prec - 1));
}

static Value cm_same_quantum(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    (void)c;
    RootScope scope(vm); // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 2, false);
    if (s.n < 2)
        pyl_error(vm, EXC_TYPE, "missing required argument");
    bool r = mpd_same_quantum(s.m[0], s.m[1]);
    return r ? VAL_TRUE : VAL_FALSE;
}

// d.same_quantum(other)（CPython Decimal 方法）
static Value dm_same_quantum(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    Value self = dm_self(vm, ab);
    RootScope scope(vm); // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 1, false);
    if (s.n < 1)
        pyl_error(vm, EXC_TYPE, "missing required argument");
    bool r = mpd_same_quantum(dec_ptr(self), s.m[0]);
    return r ? VAL_TRUE : VAL_FALSE;
}

// to_sci_string/to_eng_string（capitals 随 ctx）
static Value cm_to_sci_string(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    RootScope scope(vm); // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 1, false);
    if (s.n < 1)
        pyl_error(vm, EXC_TYPE, "missing required argument");
    char *str = mpd_to_sci(s.m[0], c->capitals);
    if (!str)
        pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
    std::string r(str);
    mpd_free(str);
    return v_ptrv(pyl_str_new(vm, r.data(), (uint32_t)r.size(), false));
}
static Value cm_to_eng_string(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    RootScope scope(vm); // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 1, false);
    if (s.n < 1)
        pyl_error(vm, EXC_TYPE, "missing required argument");
    char *str = mpd_to_eng(s.m[0], c->capitals);
    if (!str)
        pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
    std::string r(str);
    mpd_free(str);
    return v_ptrv(pyl_str_new(vm, r.data(), (uint32_t)r.size(), false));
}

static Value cm_number_class(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    RootScope scope(vm); // 操作数的根进作用域
    OpSlots s = dm_ops(vm, scope, ab, na, 1, false);
    if (s.n < 1)
        pyl_error(vm, EXC_TYPE, "missing required argument");
    mpd_context_t mc = dec_mpdctx(c);
    const char *r = mpd_class(s.m[0], &mc);
    return v_ptrv(pyl_str_c(vm, r));
}

// with 语句：__enter__（暂存旧当前 → self 设为当前）/__exit__（恢复）
static Value cm_enter(VM &vm, uint32_t ab, int, Handle<Dict>) {
    Value self = cm_self(vm, ab);
    DecCtx *c = dec_as_ctx(self);
    c->saved = v_is_decctx(vm.dec_ctx) ? vm.dec_ctx : VAL_NONE;
    gc_barrier(vm, (GCObject *)c, c->saved);
    vm.dec_ctx = self;
    return self;
}
static Value cm_exit(VM &vm, uint32_t ab, int, Handle<Dict>) {
    DecCtx *c = dec_as_ctx(cm_self(vm, ab));
    if (c->saved != VAL_NONE && v_is_decctx(c->saved))
        vm.dec_ctx = c->saved;
    return VAL_FALSE;
}

} // namespace

// ---------------- 模块函数 ----
namespace {

static Value mf_getcontext(VM &vm, uint32_t, int, Handle<Dict>) { return v_ptrv(dec_ctx_current(vm)); }

static Value mf_setcontext(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    if (na != 1)
        pyl_error(vm, EXC_TYPE, "setcontext() takes 1 argument");
    dec_ctx_set_current(vm, dm_arg(vm, ab, 0));
    return VAL_NONE;
}

static Value mf_getdefaultcontext(VM &vm, uint32_t, int, Handle<Dict>) {
    // CPython 无此名（default 即 preset）——供脚本 localcontext 用
    return dec_ctx_new_value(vm);
}

static Value mf_copy_context(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    if (na != 1 || !v_is_decctx(dm_arg(vm, ab, 0)))
        pyl_error(vm, EXC_TYPE, "copy_context() takes 1 Context argument");
    // 复用 cm_copy 形态
    DecCtx *src = dec_as_ctx(dm_arg(vm, ab, 0));
    Value cv = dec_ctx_new_value(vm);
    DecCtx *c = dec_as_ctx(cv);
    RootScope scope(vm); // T_DECCTX 非移动：挂根保活，返回 cv 不须槽重取
    scope.pin(cv);
    c->prec = src->prec;
    c->emax = src->emax;
    c->emin = src->emin;
    c->round = src->round;
    c->clamp = src->clamp;
    c->capitals = src->capitals;
    for (int fi = 0; fi < 2; fi++) { // nogc: 每轮只调 dict_set，本轮不产出对象
        Dict *from0 = fi == 0 ? src->flags : src->traps;
        Dict *to0 = fi == 0 ? c->flags : c->traps;
        if (!from0 || !to0)
            continue;
        Root<Value> pf(vm, v_ptrv(from0));
        for (uint32_t e = 0;; e++) { // nogc: 每轮只调 dict_set，本轮不产出对象
            Dict *from = (Dict *)v_ptr(pf.get());
            if (!from->entries || e >= from->esize)
                break;
            if (from->entries[e].k == VAL_UNDEF)
                continue;
            dict_set(vm, ::pyl::root_arg(vm, fi == 0 ? c->flags : c->traps), from->entries[e].k,
                     v_truthy_raw(from->entries[e].v) // nopin: from 每轮先取 pf.get()；实参求值在 dict_set 前
                         ? VAL_TRUE
                         : VAL_FALSE);
        }
    }
    return cv;
}

// _use_exceptions(Clamped, InvalidOperation, DivisionByZero, Inexact, Rounded, Subnormal, Overflow, Underflow,
// FloatOperation)
static Value mf_use_exceptions(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    if (na != 9)
        pyl_error(vm, EXC_TYPE, "_use_exceptions() takes 9 signal classes");
    for (int i = 0; i < 9; i++) {
        Value v = dm_arg(vm, ab, i);
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TYPE))
            pyl_error(vm, EXC_TYPE, "_use_exceptions() arguments must be classes");
        dec_register_exc(vm, i, v);
    }
    dec_ctx_after_register(vm); // bootstrap 期建的当前 ctx 补全键 + 默认陷阱
    return VAL_NONE;
}

// _set_format_hook(fn)：脚本 __format__ 引擎挂入 prim 类型 dict（strconv.cpp 取）
static Value mf_set_format_hook(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    if (na != 1)
        pyl_error(vm, EXC_TYPE, "_set_format_hook() takes 1 argument");
    Value fn = dm_arg(vm, ab, 0);
    Type *t = vm.prim_types[PK_DECIMAL];
    if (!t || !t->dict)
        pyl_error(vm, EXC_RUNTIME, "Decimal type not initialized");
    dict_set_str_internal(vm, ::pyl::root_arg(vm, t->dict), pyl_rstr(vm, RID_FORMAT), fn);
    return VAL_NONE;
}

// _sci(d[, capitals]) / _eng(d[, capitals])：sci/eng 形态（脚本 format 引擎用）
static Value mf_sci(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    if (na < 1 || !v_is_decimal(dm_arg(vm, ab, 0)))
        pyl_error(vm, EXC_TYPE, "_sci() takes a Decimal");
    int caps = 1;
    if (na >= 2) {
        int64_t i;
        if (v_as_int64(vm, dm_arg(vm, ab, 1), &i))
            caps = (int)i;
    }
    char *s = mpd_to_sci(dec_ptr(dm_arg(vm, ab, 0)), caps);
    if (!s)
        pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
    std::string r(s);
    mpd_free(s);
    return v_ptrv(pyl_str_new(vm, r.data(), (uint32_t)r.size(), false));
}
static Value mf_eng(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    if (na < 1 || !v_is_decimal(dm_arg(vm, ab, 0)))
        pyl_error(vm, EXC_TYPE, "_eng() takes a Decimal");
    int caps = 1;
    if (na >= 2) {
        int64_t i;
        if (v_as_int64(vm, dm_arg(vm, ab, 1), &i))
            caps = (int)i;
    }
    char *s = mpd_to_eng(dec_ptr(dm_arg(vm, ab, 0)), caps);
    if (!s)
        pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
    std::string r(s);
    mpd_free(s);
    return v_ptrv(pyl_str_new(vm, r.data(), (uint32_t)r.size(), false));
}

// _fmt(d, fmtstr)：mpd_qformat 原语（printf 型 spec——脚本组装 ".2f" 等传入）。
static Value mf_fmt(VM &vm, uint32_t ab, int na, Handle<Dict>) {
    if (na < 2 || !v_is_decimal(dm_arg(vm, ab, 0)) ||
        !(v_is_ptr(dm_arg(vm, ab, 1)) && v_ptr(dm_arg(vm, ab, 1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "_fmt() takes a Decimal and a format string");
    Str *fmt = (Str *)v_ptr(dm_arg(vm, ab, 1));
    std::string f(fmt->data, fmt->len);
    DecCtx *c = dec_ctx_current(vm);
    mpd_context_t mc = dec_mpdctx(c);
    uint32_t st = 0;
    char *s = mpd_qformat(dec_ptr(dm_arg(vm, ab, 0)), f.c_str(), &mc, &st);
    if (!s)
        pyl_error(vm, EXC_VALUE, "Invalid format specifier: '%s'", f.c_str());
    std::string r(s);
    mpd_free(s);
    dec_signal_check(vm, c, st);
    return v_ptrv(pyl_str_new(vm, r.data(), (uint32_t)r.size(), false));
}

void dm_mod_fn(VM &vm, Module *m, const char *name, NativeFn fn) {
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), name, fn);
}

void dm_method(VM &vm, PrimKind k, const char *name, NativeFn fn) {
    reg_method(vm, k, name, fn); // 唯一实身（methods.cpp）
}

Value bigconst(VM &vm, const char *s) {
    bool ok = false;
    BigInt *b = bi_from_dec(vm, s, (uint32_t)strlen(s), &ok);
    return bi_canonical(vm, b);
}

} // namespace

// ---------------- 模块注册 ----
void rt_register_decimal_core(VM &vm) {
    Module *m = (Module *)v_ptr(native_register_module(vm, "_decimal"));

    // Decimal/Context 类型对象（prim_types——type(d)/isinstance/构造器同源）
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "Decimal"), v_ptrv(vm.prim_types[PK_DECIMAL]));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "Context"), v_ptrv(vm.prim_types[PK_DECCTX]));

    // ROUND_*（= mpd 舍入模式序数；ctx.rounding 同域）ROUND_*：字符串常量（CPython decimal.py 传统形态——名字即值）
    for (auto &r : kRoundModes)
        dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, r.name), v_ptrv(pyl_str_c(vm, r.name)));

    // 上界常量（bigint 域）
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "MAX_PREC"), bigconst(vm, "999999999999999999"));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "MAX_EMAX"), bigconst(vm, "999999999999999999"));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "MIN_EMIN"), bigconst(vm, "-999999999999999999"));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "MIN_ETINY"), bigconst(vm, "-1999999999999999997"));

    // 模块函数
    dm_mod_fn(vm, m, "getcontext", mf_getcontext);
    dm_mod_fn(vm, m, "setcontext", mf_setcontext);
    dm_mod_fn(vm, m, "getdefaultcontext", mf_getdefaultcontext);
    dm_mod_fn(vm, m, "copy_context", mf_copy_context);
    dm_mod_fn(vm, m, "_use_exceptions", mf_use_exceptions);
    dm_mod_fn(vm, m, "_set_format_hook", mf_set_format_hook);
    dm_mod_fn(vm, m, "_sci", mf_sci);
    dm_mod_fn(vm, m, "_eng", mf_eng);
    dm_mod_fn(vm, m, "_fmt", mf_fmt);

    // Decimal 方法表（PK_DECIMAL）
    struct MEntry {
        const char *n = nullptr;
        NativeFn f;
    };
    static const MEntry kDecMethods[] = {
        {"adjusted", dm_adjusted},
        {"as_tuple", dm_as_tuple},
        {"as_integer_ratio", dm_as_integer_ratio},
        {"compare", dm_compare},
        {"compare_signal", dm_compare_signal},
        {"compare_total", dm_compare_total},
        {"compare_total_mag", dm_compare_total_mag},
        {"conjugate", dm_conjugate},
        {"copy", dm_copy},
        {"copy_abs", dm_copy_abs},
        {"copy_negate", dm_copy_negate},
        {"copy_sign", dm_copy_sign},
        {"exp", dm_exp},
        {"fma", dm_fma},
        {"is_canonical", dm_is_canonical},
        {"is_finite", dm_is_finite},
        {"is_infinite", dm_is_infinite},
        {"is_nan", dm_is_nan},
        {"is_qnan", dm_is_qnan},
        {"is_signed", dm_is_signed},
        {"is_snan", dm_is_snan},
        {"is_subnormal", dm_is_subnormal},
        {"is_zero", dm_is_zero},
        {"is_integer", dm_is_integer},
        {"ln", dm_ln},
        {"log10", dm_log10},
        {"logb", dm_logb},
        {"logical_and", dm_logical_and},
        {"logical_invert", dm_logical_invert},
        {"logical_or", dm_logical_or},
        {"logical_xor", dm_logical_xor},
        {"max", dm_max},
        {"max_mag", dm_max_mag},
        {"min", dm_min},
        {"min_mag", dm_min_mag},
        {"next_minus", dm_next_minus},
        {"next_plus", dm_next_plus},
        {"next_toward", dm_next_toward},
        {"normalize", dm_normalize},
        {"number_class", dm_number_class},
        {"plus", dm_plus},
        {"minus", dm_minus},
        {"apply", dm_apply},
        {"quantize", dm_quantize},
        {"radix", dm_radix},
        {"remainder_near", dm_remainder_near},
        {"rotate", dm_rotate},
        {"scaleb", dm_scaleb},
        {"same_quantum", dm_same_quantum},
        {"shift", dm_shift},
        {"sqrt", dm_sqrt},
        {"to_eng_string", dm_to_eng_string},
        {"to_integral", dm_to_integral},
        {"to_integral_exact", dm_to_integral_exact},
        {"to_integral_value", dm_to_integral_value},
    };
    for (auto &e : kDecMethods)
        dm_method(vm, PK_DECIMAL, e.n, e.f);

    // real/imag（属性形态——方法表位由 getattr 直读分支处理；此处挂零参方法兜底）注意

    // Context 方法表（PK_DECCTX）
    static const MEntry kCtxMethods[] = {
        {"__enter__", cm_enter},
        {"__exit__", cm_exit},
        {"abs", cm_c_abs},
        {"add", cm_c_add},
        {"ceil", cm_ceil},
        {"copy", cm_copy},
        {"create_decimal", cm_create_decimal},
        {"create_decimal_from_float", cm_create_decimal_from_float},
        {"divide", cm_c_divide},
        {"divideint", cm_c_divideint},
        {"divmod", cm_divmod},
        {"exp", cm_c_exp},
        {"floor", cm_floor},
        {"fma", cm_fma},
        {"ln", cm_c_ln},
        {"log10", cm_c_log10},
        {"logb", cm_c_logb},
        {"logical_and", cm_c_logical_and},
        {"logical_or", cm_c_logical_or},
        {"logical_xor", cm_c_logical_xor},
        {"max", cm_c_max},
        {"max_mag", cm_c_max_mag},
        {"min", cm_c_min},
        {"min_mag", cm_c_min_mag},
        {"minus", cm_c_minus},
        {"multiply", cm_c_multiply},
        {"next_minus", cm_c_next_minus},
        {"next_plus", cm_c_next_plus},
        {"next_toward", cm_c_next_toward},
        {"normalize", cm_c_normalize},
        {"number_class", cm_number_class},
        {"plus", cm_c_plus},
        {"power", cm_power},
        {"quantize", cm_c_quantize},
        {"remainder", cm_c_remainder},
        {"remainder_near", cm_c_remainder_near},
        {"rotate", cm_c_rotate},
        {"same_quantum", cm_same_quantum},
        {"scaleb", cm_c_scaleb},
        {"shift", cm_c_shift},
        {"sqrt", cm_c_sqrt},
        {"subtract", cm_c_subtract},
        {"to_eng_string", cm_to_eng_string},
        {"to_integral", cm_c_to_integral},
        {"to_integral_exact", cm_c_to_integral_exact},
        {"to_integral_value", cm_c_to_integral_value},
        {"to_sci_string", cm_to_sci_string},
        {"clear_flags", cm_clear_flags},
        {"clear_traps", cm_clear_traps},
        {"Etiny", cm_Etiny},
        {"Etop", cm_Etop},
    };
    for (auto &e : kCtxMethods)
        dm_method(vm, PK_DECCTX, e.n, e.f);

    // from_float：类方法（W_CLASSMETHOD 包装，支持 Decimal.from_float 与 Decimal(1).from_float）
    {
        Native *n = (Native *)gc_alloc(vm, T_NATIVE, sizeof(Native));
        n->name = nullptr;
        n->owner = VAL_NONE;
        n->name = pyl_str_c(vm, "from_float");
        n->fn = dm_from_float;
        n->user = nullptr;
        n->user_free = nullptr;
        Wrapper *w = (Wrapper *)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
        w->kind = W_CLASSMETHOD;
        w->a = v_ptrv(n);
        w->b = VAL_NONE;
        w->c = VAL_NONE;
        w->d = VAL_NONE;
        dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.prim_types[PK_DECIMAL]->dict), n->name, v_ptrv(w));
    }
}

} // namespace pyl

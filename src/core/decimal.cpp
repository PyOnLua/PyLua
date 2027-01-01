// ---- decimal 核心值类型——core/decimal.cpp ----
// 分层：一切触 mpd_t 的路径在 core 层（性能核心，内置宿主）
// ============================================================================
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <strings.h> // strncasecmp

#include "decimal_internal.h"

namespace pyl {

// splitmix64 finalizer（object.cpp mix64 同式——哈希跨 TU 一致性所迫的逐字复制）
static uint64_t dec_mix64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xBF58476D1CE4E5B9ull;
    x ^= x >> 27;
    x *= 0x94D049BB133111EBull;
    x ^= x >> 31;
    return x;
}

// ---------------- 信号体系 ----
const uint32_t kSigBits[9] = {
    MPD_Clamped,   MPD_Invalid_operation, MPD_Division_by_zero, MPD_Inexact, MPD_Rounded,
    MPD_Subnormal, MPD_Overflow,          MPD_Underflow,        0x40000000u,
};
// SignalDict 显示序（对拍 CPython 3.12 repr(ctx.traps)）
const int kSigDictOrder[9] = {
    DEC_S_INVALID,   DEC_S_FLOATOP, DEC_S_DIVBYZERO, DEC_S_OVERFLOW, DEC_S_UNDERFLOW,
    DEC_S_SUBNORMAL, DEC_S_INEXACT, DEC_S_ROUNDED,   DEC_S_CLAMPED,
};

uint32_t dec_map_status(uint32_t status) {
    if (status & (MPD_Conversion_syntax | MPD_Division_impossible | MPD_Division_undefined | MPD_Invalid_context))
        status |= MPD_Invalid_operation;
    return status;
}

void dec_register_exc(VM &vm, int idx, Value cls) { vm.dec_exc[idx] = cls; }
// non-reentrant: 读取 VM 异常类槽，无用户代码/GC 点。
Value dec_exc_cls(VM &vm, int idx) {
    Value v = vm.dec_exc[idx];
    return (v_is_ptr(v) && v_ptr(v)->tt == T_TYPE) ? v : VAL_UNDEF;
}

void dec_free_mpd(void *p) {
    if (p)
        mpd_del((mpd_t *)p);
}

// maybe-reentrant: pyl_call 调用异常类构造（可执行用户代码）；此前仅 non-reentrant 分配/写入。
[[noreturn]] void dec_raise(VM &vm, int idx) {
    static const ExcKind kFallback[9] = {
        EXC_ARITH, EXC_ARITH, EXC_ZERODIV, EXC_ARITH, EXC_ARITH, EXC_ARITH, EXC_OVERFLOW, EXC_ARITH, EXC_TYPE,
    };
    static const char *kNames[9] = {
        "Clamped",   "InvalidOperation", "DivisionByZero", "Inexact",        "Rounded",
        "Subnormal", "Overflow",         "Underflow",      "FloatOperation",
    };
    Value cls = dec_exc_cls(vm, idx);
    if (cls == VAL_UNDEF)
        pyl_error(vm, kFallback[idx], "decimal.%s", kNames[idx]);
    List *lst = pyl_new_list(vm);
    list_push(vm, lst, cls);
    // CPython 异常 args = ([信号类],)：列表作为唯一位置实参，不能再包一层 tuple
    Value cargs[1] = {v_ptrv(lst)};
    Value inst = pyl_call(vm, cls, cargs, 1); // pyl_call 入口复制 callee/实参成根（传不钉）
    pyl_throw(vm, inst);
}

void dec_signal_check(VM &vm, DecCtx *c, uint32_t status) {
    status = dec_map_status(status);
    if (!status)
        return; // 无信号：免 9 轮 flags/traps 查询
    if (status & MPD_Malloc_error)
        pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
    Root<Value> pc(vm, c ? v_ptrv(c) : VAL_NONE); // dict_set/dict_get 可重入，保活非当前上下文 c
    for (int i = 0; i < 9; i++) {                 // nogc: 至多 9 轮（信号个数），不跑用户代码
        if (!(status & kSigBits[i]))
            continue;
        Value cls = dec_exc_cls(vm, i);
        if (cls == VAL_UNDEF)
            continue; // 未注册（bootstrap 期/私有 _decimal 边界）
        if (!c) {
            c = dec_ctx_current(vm);
            pc.rebind(v_ptrv(c));
        }
        if (c->flags) {
            // cls 是 Type：结构非移动，且 vm.dec_exc[] 每轮都被 GC 扫描——无需临时根。
            dict_set(vm, ::pyl::root_arg(vm, c->flags), cls, VAL_TRUE);
        }
        Value tv;
        if (c->traps && dict_get(vm, ::pyl::root_arg(vm, c->traps), cls, &tv) && tv == VAL_TRUE)
            dec_raise(vm, i);
    }
}

// ---------------- Context ----
mpd_context_t dec_mpdctx(DecCtx *c) {
    mpd_context_t mc;
    memset(&mc, 0, sizeof mc);
    mc.prec = c->prec;
    mc.emax = c->emax;
    mc.emin = c->emin;
    mc.round = c->round;
    mc.clamp = c->clamp;
    return mc; // traps=0：陷阱语义自管（_q 族恒返 status，mpd 自身不 trap）
}

void dec_ctx_build_sets(VM &vm, DecCtx *c) {
    Dict *fl = pyl_new_dict(vm);
    Root<Dict> rf(vm, fl);
    c->flags = fl;
    gc_barrier(vm, (GCObject *)c, v_ptrv(fl)); // OLD DecCtx 收幼年 flags 字典
    Dict *tr = pyl_new_dict(vm);
    Root<Dict> rt(vm, tr);
    c->traps = tr;
    gc_barrier(vm, (GCObject *)c, v_ptrv(tr)); // OLD DecCtx 收幼年 traps 字典
    for (int i = 0; i < 9; i++) {              // nogc: 至多 9 轮（信号个数），每轮只调 dict_set
        Value cls = dec_exc_cls(vm, kSigDictOrder[i]);
        if (cls == VAL_UNDEF)
            continue; // 未注册（bootstrap 期）——_use_exceptions 补
        // cls 是 Type（非移动，vm.dec_exc 恒根）：跨 dict_set 无需 pin。
        dict_set(vm, ::pyl::root_arg(vm, c->flags), cls, VAL_FALSE);
        dict_set(vm, ::pyl::root_arg(vm, c->traps), cls, VAL_FALSE);
    }
}

void dec_ctx_default_traps(VM &vm, DecCtx *c) {
    static const int kDef[3] = {DEC_S_INVALID, DEC_S_DIVBYZERO, DEC_S_OVERFLOW};
    for (int i = 0; i < 3; i++) { // nogc: 至多 3 轮，每轮只调 dict_set
        Value cls = dec_exc_cls(vm, kDef[i]);
        if (cls == VAL_UNDEF || !c->traps)
            continue;
        // cls 是 Type（非移动，vm.dec_exc 恒根）：无需 pin。
        dict_set(vm, ::pyl::root_arg(vm, c->traps), cls, VAL_TRUE);
    }
}

DecCtx *dec_ctx_alloc(VM &vm) {
    DecCtx *c = (DecCtx *)gc_alloc(vm, T_DECCTX, sizeof(DecCtx));
    c->flags = nullptr; // 先清三脚本引用（gc_trav_decctx 半建窗判空契约）
    c->traps = nullptr;
    c->saved = VAL_NONE;
    Root<DecCtx> rc(vm, c);
    // CPython getcontext 缺省 preset（decimal.py DEFAULT + 三陷阱）
    c->prec = 28;
    c->emax = 999999;
    c->emin = -999999;
    c->round = MPD_ROUND_HALF_EVEN;
    c->clamp = 0;
    c->capitals = 1;
    dec_ctx_build_sets(vm, c);
    dec_ctx_default_traps(vm, c);
    return c;
}

Value dec_ctx_new_value(VM &vm) { return v_ptrv(dec_ctx_alloc(vm)); }

DecCtx *dec_ctx_current(VM &vm) {
    if (v_is_decctx(vm.dec_ctx))
        return (DecCtx *)v_ptr(vm.dec_ctx);
    DecCtx *c = dec_ctx_alloc(vm);
    vm.dec_ctx = v_ptrv(c); // 根扫描挂根（gc.cpp gc_mark_roots）
    return c;
}

void dec_ctx_set_current(VM &vm, Value ctx) {
    if (!v_is_decctx(ctx))
        pyl_error(vm, EXC_TYPE, "argument must be a decimal.Context");
    vm.dec_ctx = ctx;
}

void dec_ctx_after_register(VM &vm) {
    // _use_exceptions 注册时：bootstrap 期建的当前 ctx flags/traps 补全键 + 默认陷阱
    DecCtx *c = v_is_decctx(vm.dec_ctx) ? (DecCtx *)v_ptr(vm.dec_ctx) : nullptr;
    if (!c)
        return;
    if (c->flags && c->flags->esize == 0) {
        dec_ctx_build_sets(vm, c);
        dec_ctx_default_traps(vm, c);
    }
}

// ---------------- 值构造 ----
mpd_t *dec_mpd_new_checked(VM &vm) {
    mpd_t *m = mpd_qnew();
    if (!m)
        pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
    return m;
}

Value dec_wrap(VM &vm, mpd_t *owned) {
    // gc_alloc 可 OOM 长跳：mpd 在移交 GC 对象之前必须有属主兜底
    struct MpdHold {
        mpd_t *p = nullptr;
        ~MpdHold() { dec_free_mpd(p); }
    } hold;
    hold.p = owned;
    Decimal *dec = (Decimal *)gc_alloc(vm, T_DECIMAL, sizeof(Decimal));
    dec->d = nullptr; // 先清（gc_alloc 不清零；遍历与 gc_free_decimal 对空字段判空）
    dec->d = owned;
    hold.p = nullptr; // 所有权已移交 GC 对象（gc_free_decimal 负责释放）
    return v_ptrv(dec);
}

Value dec_from_cstr_exact(VM &vm, const char *s) {
    uint32_t status = 0;
    mpd_t *m = dec_mpd_new_checked(vm);
    // m 在移交给 dec_wrap 之前必须是异常安全的：中间 std::string 可抛 bad_alloc。
    struct MpdHold {
        mpd_t *p = nullptr;
        ~MpdHold() { dec_free_mpd(p); }
    } hold;
    hold.p = m;
    // 前后空白剥除（CPython 构造器语义：按 Unicode 空白归一；内部空白仍语法错）
    auto is_ws = [](uint32_t c) {
        return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v' || (c >= 0x1c && c <= 0x1f) ||
               c == 0x85 || c == 0xa0 || c == 0x1680 || (c >= 0x2000 && c <= 0x200a) || c == 0x2028 || c == 0x2029 ||
               c == 0x202f || c == 0x205f || c == 0x3000;
    };
    const char *p = s;
    const char *e = s + strlen(s);
    while (p < e) {
        uint32_t adv = 1;
        uint32_t cp = pyl_utf8_decode_tolerant(p, e, &adv);
        if (!is_ws(cp))
            break;
        p += adv ? adv : 1;
    }
    while (e > p) {
        const char *k = e - 1;
        while (k > p && ((unsigned char)*k & 0xC0) == 0x80)
            k--;
        uint32_t adv = 1;
        uint32_t cp = pyl_utf8_decode_tolerant(k, e, &adv);
        // 尾部含非法 UTF-8 续字节时 adv 不能覆盖整段（如 "1 \x80"）：不得把坏字节当空白吞掉（L6）
        if (!is_ws(cp) || adv != (uint32_t)(e - k))
            break;
        e = k;
    }
    std::string stripped(p, (size_t)(e - p));
    mpd_qset_string_exact(m, stripped.c_str(), &status);
    status = dec_map_status(status);
    if (status & MPD_Conversion_syntax)
        pyl_error(vm, EXC_VALUE, "Invalid literal for Decimal: '%s'", stripped.c_str());
    if (status & MPD_Malloc_error)
        pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
    // H-39：巨指数/越界不是静默 NaN——按 decimal 信号置 flag/默认陷阱 raise InvalidOperation。
    if (status & MPD_Invalid_operation)
        dec_signal_check(vm, nullptr, status);
    hold.p = nullptr; // 所有权移交 dec_wrap（其内部另有 RAII 兜底）
    return dec_wrap(vm, m);
}

Value dec_from_int_exact(VM &vm, Value v) {
    if (v_is_decimal(v))
        return v;
    if (v_is_bigint(v)) {
        Str *s = bi_to_str(vm, (BigInt *)v_ptr(v));
        Root<Str> rs(vm, s);
        return dec_from_cstr_exact(vm, s->data);
    }
    int64_t i;
    if (!v_as_int64(vm, v, &i))
        pyl_error(vm, EXC_TYPE, "cannot convert non-integer to Decimal exactly");
    char buf[32];
    snprintf(buf, sizeof buf, "%lld", (long long)i);
    return dec_from_cstr_exact(vm, buf);
}

// 非数值对 → VAL_UNDEF
Value dec_operand_or_null(VM &vm, Value v) {
    if (v_is_decimal(v))
        return v;
    if (v_is_int_kind(vm, v) || v_is_bigint(v))
        return dec_from_int_exact(vm, v);
    if (v_is_double(v))
        return dec_from_double_exact(vm, v_dbl(v));
    return VAL_UNDEF;
}

// float → 精确 Decimal：f = m*2^e = k*2^(e-53)（k=m*2^53 精确）
Value dec_from_double_exact(VM &vm, double f) {
    if (f != f) {
        mpd_t *m = dec_mpd_new_checked(vm);
        mpd_set_qnan(m);
        return dec_wrap(vm, m);
    }
    if (f == HUGE_VAL || f == -HUGE_VAL) {
        mpd_t *m = dec_mpd_new_checked(vm);
        mpd_set_infinity(m);
        mpd_set_sign(m, std::signbit(f) ? 1 : 0);
        return dec_wrap(vm, m);
    }
    if (f == 0.0)
        return dec_from_cstr_exact(vm, std::signbit(f) ? "-0" : "0");
    int e;
    double m = frexp(f, &e);
    bool neg = std::signbit(f);
    uint64_t k = (uint64_t)(int64_t)ldexp(fabs(m), 53); // 精确（|m| 尾数 ≤53 位）
    int64_t s = (int64_t)e - 53;
    Value bv = v_ptrv(bi_from_u64(vm, k));
    Root<Value> pb(vm, bv);
    Value out = bv;
    if (s > 0) {
        Value p2 = big_pow_i(vm, 2, s);
        out = big_arith(vm, OP_MUL, bi_of_value(vm, bv), bi_of_value(vm, p2));
    } else if (s < 0) {
        Value p5 = big_pow_i(vm, 5, -s);
        out = big_arith(vm, OP_MUL, bi_of_value(vm, bv), bi_of_value(vm, p5));
    }
    Str *ds = bi_to_str(vm, bi_of_value(vm, out));
    Root<Str> rds(vm, ds);
    std::string digs(ds->data, ds->len);
    int64_t scale = s < 0 ? -s : 0;
    // 规范形：k 的 2 因子使积带尾零——剥至最简（'0.5' 而非 '0.5000...0'；CPython 同）
    while (scale > 0 && digs.size() > 1 && digs.back() == '0') {
        digs.pop_back();
        scale--;
    }
    char buf[32];
    snprintf(buf, sizeof buf, "%lld", (long long)scale);
    std::string str = (neg ? "-" : "") + digs + (scale > 0 ? "E-" + std::string(buf) : "");
    return dec_from_cstr_exact(vm, str.c_str());
}

Value dec_construct(VM &vm, Value arg, DecCtx *use_ctx) {
    if (v_is_decimal(arg)) { // 拷贝（mpd 生命周期随 GC 宿主独立）
        mpd_t *m = dec_mpd_new_checked(vm);
        uint32_t status = 0;
        mpd_qcopy(m, dec_ptr(arg), &status);
        Value res = dec_wrap(vm, m); // 先交由 GC 托管，再做信号检查防异常 泄漏 m
        Root<Value> pr(vm, res);
        dec_signal_check(vm, use_ctx, status);
        return pr.get();
    }
    if (v_is_int_kind(vm, arg) || v_is_bigint(arg))
        return dec_from_int_exact(vm, arg);
    if (v_is_double(arg)) { // FloatOperation 信号（默认不陷阱；构造器精确转换）
        Value r = dec_from_double_exact(vm, v_dbl(arg));
        Root<Value> pr(vm, r);
        dec_signal_check(vm, use_ctx ? use_ctx : dec_ctx_current(vm), kSigBits[DEC_S_FLOATOP]);
        return pr.get();
    }
    if (v_is_ptr(arg)) {
        GCObject *o = v_ptr(arg);
        if (o->tt == T_STR) {
            Str *s = (Str *)o;
            // 内嵌 NUL 会被 C 串接口静默截断（Decimal("123\0x") → 123）——拒绝（审计-11 L4）
            if (memchr(s->data, '\0', s->len))
                pyl_error(vm, EXC_VALUE, "Invalid literal for Decimal: embedded null character");
            std::string t(s->data, s->len);
            return dec_from_cstr_exact(vm, t.c_str());
        }
        if (o->tt == T_TUPLE) { // (sign, (d0,d1,...), exponent)（as_tuple 往返）
            Tuple *t = (Tuple *)o;
            if (t->len != 3)
                pyl_error(vm, EXC_VALUE, "Invalid tuple for Decimal construction");
            Value sv = t->items[0], dv = t->items[1], ev = t->items[2];
            Root<Value> rdv(RootLocalTag{}, vm, dv), rev(RootLocalTag{}, vm, ev);
            int64_t sign = 0;
            if (!v_as_int64(vm, sv, &sign) || sign < 0 || sign > 1)
                pyl_error(vm, EXC_VALUE, "Invalid sign for Decimal construction");
            dv = rdv.get();
            if (!(v_is_ptr(dv) && v_ptr(dv)->tt == T_TUPLE))
                pyl_error(vm, EXC_VALUE, "Invalid digits for Decimal construction");
            uint32_t dlen = ((Tuple *)v_ptr(dv))->len;
            std::string ds;
            for (uint32_t i = 0; i < dlen; i++) {
                Tuple *dg = (Tuple *)v_ptr(rdv.get());
                int64_t d;
                if (!v_as_int64(vm, dg->items[i], &d) || d < 0 || d > 9)
                    pyl_error(vm, EXC_VALUE, "Invalid digit for Decimal construction");
                ds.push_back((char)('0' + d));
            }
            if (ds.empty())
                ds = "0";
            ev = rev.get();
            if (v_is_ptr(ev) && v_ptr(ev)->tt == T_STR) { // 'F'/'n'/'N' 特值形态（CPython 精确匹配）
                Str *es = (Str *)v_ptr(ev);
                const char kind = es->len == 1 ? es->data[0] : 0;
                if (kind != 'n' && kind != 'N' && kind != 'F')
                    pyl_error(vm, EXC_VALUE, "string argument in the third position must be 'F', 'n' or 'N'");
                // NaN/sNaN 保留 payload digits（L13）：mpd_qset_string_exact 直接解析 NaN123/sNaN123
                std::string special = sign ? "-" : "";
                if (kind == 'n')
                    special += "NaN" + ds;
                else if (kind == 'N')
                    special += "sNaN" + ds;
                else
                    special += "Infinity";
                return dec_from_cstr_exact(vm, special.c_str());
            }
            int64_t ex = 0;
            if (!v_as_int64(vm, ev, &ex))
                pyl_error(vm, EXC_VALUE, "Invalid exponent for Decimal construction");
            char eb[32];
            snprintf(eb, sizeof eb, "%lld", (long long)ex);
            std::string str = (sign ? "-" : "") + ds + "E" + eb;
            return dec_from_cstr_exact(vm, str.c_str());
        }
    }
    pyl_error(vm, EXC_TYPE, "argument must be int, float, str, tuple or Decimal, not '%s'", pyl_type_name(vm, arg));
}

// ---------------- sci 串解析 ----
DecParsed dec_parse_sci(const char *s) {
    DecParsed r{};
    const char *p = s;
    if (*p == '-') {
        r.neg = true;
        p++;
    } else if (*p == '+')
        p++;
    if (!strncasecmp(p, "sNaN", 4)) {
        r.special = true;
        r.spec = 3;
        return r;
    }
    if (!strncasecmp(p, "NaN", 3)) {
        r.special = true;
        r.spec = 2;
        return r;
    }
    if (!strncasecmp(p, "Infinity", 8)) {
        r.special = true;
        r.spec = 1;
        return r;
    }
    int64_t frac = 0; // 小数位数字数（非点号数——'-1.23E+4' frac=2、exp10=+2）
    bool after_dot = false;
    for (; *p && *p != 'E' && *p != 'e'; p++) {
        if (*p >= '0' && *p <= '9') {
            r.digits.push_back(*p);
            if (after_dot)
                frac++;
        } else if (*p == '.') {
            after_dot = true;
        }
    }
    if (*p == 'E' || *p == 'e') {
        long long ev = strtoll(p + 1, nullptr, 10);
        // 饱和到 ±LLONG_MAX/2：下方 `-= frac` 在 LLONG_MIN 上会下溢 UB（审计-11 L4）
        if (ev > LLONG_MAX / 2)
            ev = LLONG_MAX / 2;
        if (ev < LLONG_MIN / 2)
            ev = LLONG_MIN / 2;
        r.exp10 = ev;
    }
    r.exp10 -= frac;
    if (r.digits.empty())
        r.digits = "0";
    size_t nz = r.digits.find_first_not_of('0');
    if (nz == std::string::npos)
        r.digits = "0";
    else if (nz > 0)
        r.digits.erase(0, nz);
    return r;
}

// ---------------- 算术 ----
static const char *dec_arith_name(Op op) {
    switch (op) {
    case OP_ADD:
        return "+";
    case OP_SUB:
        return "-";
    case OP_MUL:
        return "*";
    case OP_DIV:
        return "/";
    case OP_IDIV:
        return "//";
    case OP_MOD:
        return "%";
    case OP_POW:
        return "**";
    default:
        return "?";
    }
}

Value dec_arith(VM &vm, Op op, Value a, Value b) {
    bool ad = v_is_decimal(a), bd = v_is_decimal(b);
    if (!ad && !bd)
        pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: '%s' and '%s'", dec_arith_name(op),
                  pyl_type_name(vm, a), pyl_type_name(vm, b));
    // CPython：float 混算一律 TypeError（比较除外——走 pyl_cmp/pyl_eq）
    Value other = ad ? b : a;
    (void)other;
    if (!bd && v_is_double(other))
        pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: 'decimal.Decimal' and 'float'",
                  dec_arith_name(op));
    if (!ad && !bd)
        pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: '%s' and '%s'", dec_arith_name(op),
                  pyl_type_name(vm, a), pyl_type_name(vm, b));
    if (!bd && !v_is_int_kind(vm, other) && !v_is_bigint(other))
        pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: 'decimal.Decimal' and '%s'", dec_arith_name(op),
                  pyl_type_name(vm, other));
    if (!ad && !v_is_int_kind(vm, other) && !v_is_bigint(other))
        pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: '%s' and 'decimal.Decimal'", dec_arith_name(op),
                  pyl_type_name(vm, other));

    RootScope scope(vm);                   // 操作数的根进作用域（原值 / int·float 精确转的新建 Decimal）
    Value va = dec_operand_or_null(vm, a); // a 侧（Decimal 原值或 int 精确转）
    Value vb = dec_operand_or_null(vm, b);
    Root<Value> lpva(RootLocalTag{}, vm, va);
    Root<Value> lpvb(RootLocalTag{}, vm, vb);
    const mpd_t *A = v_is_decimal(va) ? dec_ptr(va) : dec_ptr(vb); // 见下（A=a 序）
    const mpd_t *B = v_is_decimal(vb) ? dec_ptr(vb) : dec_ptr(va);
    // 保持原左右序（非交换运算）；两侧非 Decimal 情形已在上文排除
    const mpd_t *L, *R;
    if (v_is_decimal(a)) {
        L = dec_ptr(a);
        R = v_is_decimal(b) ? dec_ptr(b) : dec_ptr(vb);
    } else {
        L = dec_ptr(va);
        R = dec_ptr(b);
    }
    (void)A;
    (void)B;

    DecCtx *c = dec_ctx_current(vm);
    mpd_context_t mc = dec_mpdctx(c);
    struct MpdPairHold {
        mpd_t *p1 = nullptr;
        mpd_t *p2 = nullptr;
        ~MpdPairHold() {
            dec_free_mpd(p1);
            dec_free_mpd(p2);
        }
    } hold;
    mpd_t *r = nullptr;
    uint32_t status = 0;
    if (op == OP_IDIV || op == OP_MOD) {
        // 🔴 IBM spec 语义——divide-integer 截断向零、余数符号随被除数
        hold.p1 = dec_mpd_new_checked(vm);
        hold.p2 = dec_mpd_new_checked(vm);
        uint32_t st2 = 0;
        mpd_qdivmod(hold.p1, hold.p2, L, R, &mc, &st2);
        if (op == OP_IDIV) {
            r = hold.p1;
            hold.p1 = nullptr;
        } else {
            r = hold.p2;
            hold.p2 = nullptr;
        }
        status |= st2;
    } else {
        hold.p1 = dec_mpd_new_checked(vm);
        switch (op) {
        case OP_ADD:
            mpd_qadd(hold.p1, L, R, &mc, &status);
            break;
        case OP_SUB:
            mpd_qsub(hold.p1, L, R, &mc, &status);
            break;
        case OP_MUL:
            mpd_qmul(hold.p1, L, R, &mc, &status);
            break;
        case OP_DIV:
            mpd_qdiv(hold.p1, L, R, &mc, &status);
            break;
        case OP_POW:
            mpd_qpow(hold.p1, L, R, &mc, &status);
            break;
        default:
            pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: 'decimal.Decimal'", dec_arith_name(op));
        }
        r = hold.p1;
        hold.p1 = nullptr;
    }
    Value rv = dec_wrap(vm, r);
    Root<Value> lprv(RootLocalTag{}, vm, rv); // 产物过信号检查（dict_set/raise 可重入 GC）
    dec_signal_check(vm, c, status);
    return rv;
}

Value dec_divmod(VM &vm, Value a, Value b) {
    bool ad = v_is_decimal(a), bd = v_is_decimal(b);
    if (!ad && !bd)
        return VAL_UNDEF; // 调用方（divmod 内建）先分流——防御
    if ((ad && v_is_double(b)) || (bd && v_is_double(a)))
        pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for divmod: '%s' and '%s'", pyl_type_name(vm, a),
                  pyl_type_name(vm, b));
    RootScope scope(vm); // 操作数的根进作用域（原值 / int·float 精确转的新建 Decimal）
    Value va = dec_operand_or_null(vm, a);
    Value vb = dec_operand_or_null(vm, b);
    Root<Value> lpva(RootLocalTag{}, vm, va);
    Root<Value> lpvb(RootLocalTag{}, vm, vb);
    if (va == VAL_UNDEF || vb == VAL_UNDEF) {
        pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for divmod: '%s' and '%s'", pyl_type_name(vm, a),
                  pyl_type_name(vm, b));
    }
    const mpd_t *L, *R;
    if (v_is_decimal(a)) {
        L = dec_ptr(a);
        R = v_is_decimal(b) ? dec_ptr(b) : dec_ptr(vb);
    } else {
        L = dec_ptr(va);
        R = dec_ptr(b);
    }
    DecCtx *c = dec_ctx_current(vm);
    mpd_context_t mc = dec_mpdctx(c);
    struct MpdDivHold {
        mpd_t *q = nullptr;
        mpd_t *r = nullptr;
        ~MpdDivHold() {
            dec_free_mpd(q);
            dec_free_mpd(r);
        }
    } hold;
    hold.q = dec_mpd_new_checked(vm);
    hold.r = dec_mpd_new_checked(vm);
    uint32_t status = 0;
    mpd_qdivmod(hold.q, hold.r, L, R, &mc, &status); // IBM spec 截断语义（勿做 Python floor 修正）
    mpd_t *q = hold.q;
    hold.q = nullptr;
    Value qv = dec_wrap(vm, q);
    mpd_t *r = hold.r;
    hold.r = nullptr;
    Value rv = dec_wrap(vm, r);
    Root<Value> lpq(RootLocalTag{}, vm, qv);
    Root<Value> lpr(RootLocalTag{}, vm, rv);
    dec_signal_check(vm, c, status);
    Value items[2] = {qv, rv};
    Tuple *t = pyl_new_tuple(vm, items, 2);
    return v_ptrv(t);
}

// ---------------- 比较 ----
bool dec_eq_values(VM &vm, Value a, Value b) {
    RootScope scope(vm); // 操作数的根进作用域（原值 / int·float 精确转的新建 Decimal）
    Value va = dec_operand_or_null(vm, a);
    Value vb = dec_operand_or_null(vm, b);
    Root<Value> lpva(RootLocalTag{}, vm, va);
    Root<Value> lpvb(RootLocalTag{}, vm, vb);
    if (va == VAL_UNDEF || vb == VAL_UNDEF) {
        return false; // 非数值对（调用方已门控——防御）
    }
    const mpd_t *A = dec_ptr(va);
    const mpd_t *B = dec_ptr(vb);
    if (mpd_issnan(A) || mpd_issnan(B)) {
        // sNaN 参与 ==：信号 InvalidOperation（默认陷阱 → raise；未陷阱 → False）
        uint32_t st = 0;
        mpd_context_t mc = dec_mpdctx(dec_ctx_current(vm));
        mpd_t *tmp = mpd_qnew();
        if (tmp) {
            mpd_qcheck_nans(tmp, A, B, &mc, &st);
            mpd_del(tmp);
        }
        dec_signal_check(vm, nullptr, st);
        return false;
    }
    if (mpd_isnan(A) || mpd_isnan(B)) { // qNaN == 恒 False（安静，无信号）
        return false;
    }
    uint32_t status = 0;
    int cr = mpd_qcmp(A, B, &status);
    dec_signal_check(vm, nullptr, status);
    return cr == 0;
}

int dec_cmp_values(VM &vm, Value a, Value b) {
    RootScope scope(vm); // 操作数的根进作用域（原值 / int·float 精确转的新建 Decimal）
    Value va = dec_operand_or_null(vm, a);
    Value vb = dec_operand_or_null(vm, b);
    Root<Value> lpva(RootLocalTag{}, vm, va);
    Root<Value> lpvb(RootLocalTag{}, vm, vb);
    if (va == VAL_UNDEF || vb == VAL_UNDEF) {
        return 3; // 非数值对——调用方落 TypeError 路径
    }
    const mpd_t *A = dec_ptr(va);
    const mpd_t *B = dec_ptr(vb);
    if (mpd_isnan(A) || mpd_isnan(B)) {
        // 任何 NaN 的有序比较信号 InvalidOperation（默认陷阱 → raise；未陷阱 → 无序）
        uint32_t st = MPD_Invalid_operation;
        // 先取/当前上下文：dec_ctx_current 可能 GC 分配并 OOM 异常，早于 tmp 分配即可免泄漏
        mpd_context_t mc = dec_mpdctx(dec_ctx_current(vm));
        mpd_t *tmp = mpd_qnew();
        if (tmp) {
            uint32_t s2 = 0;
            mpd_qcheck_nans(tmp, A, B, &mc, &s2);
            mpd_del(tmp);
            st |= s2;
        }
        dec_signal_check(vm, nullptr, st);
        return 2; // 无序（有序比较 False）
    }
    uint32_t status = 0;
    int cr = mpd_qcmp(A, B, &status);
    dec_signal_check(vm, nullptr, status);
    return cr;
}

// ---------------- 哈希 ----
// eq ⇒ hash 相等（dict 一致性；与本项目 float/int mix64 体系对齐）
static BigInt *dec_bi_from_parsed(VM &vm, const DecParsed &p, bool keep_frac) {
    std::string s;
    if (p.neg)
        s.push_back('-');
    if (p.exp10 >= 0) {
        constexpr int64_t DEC_MAX_EXPAND_DIGITS = 4000000;
        if (p.exp10 > DEC_MAX_EXPAND_DIGITS - (int64_t)p.digits.size())
            pyl_error(vm, EXC_OVERFLOW, "decimal: exponent too large to expand to an integer");
        s += p.digits + std::string((size_t)p.exp10, '0');
    } else if (!keep_frac) { // 截断（int 语义）
        int64_t k = -p.exp10;
        if ((size_t)k >= p.digits.size())
            s += "0";
        else
            s += p.digits.substr(0, p.digits.size() - (size_t)k);
    } else { // 全 digits（num/10^k 的 num）
        s += p.digits;
    }
    bool ok = false;
    return bi_from_dec(vm, s.c_str(), (uint32_t)s.size(), &ok);
}

// digits × 10^exp10（exp10>=0）的 BigInt 值：平方-乘构造，不生成"补零十进制串"
// （4M 位字符串的展开/解析是 CPU/内存 DoS；指数按二进制只需 ~log2(exp) 次乘法）。
static Value dec_int_value_pow(VM &vm, const std::string &digits, int64_t exp10, bool neg) {
    bool ok = false;
    BigInt *c = bi_from_dec(vm, digits.c_str(), (uint32_t)digits.size(), &ok);
    if (!ok)
        pyl_error(vm, EXC_VALUE, "decimal: invalid coefficient");
    Root<Value> pc(vm, v_ptrv(c));
    Root<Value> pt(vm, v_ptrv(bi_from_i64(vm, 10)));
    int64_t e = exp10;
    while (e > 0) {
        if (e & 1) {
            Value r = big_arith(vm, OP_MUL, bi_of_value(vm, pc.get()), bi_of_value(vm, pt.get()));
            pc.rebind(r);
        }
        e >>= 1;
        if (e) {
            Value b = pt.get();
            Value r = big_arith(vm, OP_MUL, bi_of_value(vm, b), bi_of_value(vm, b));
            pt.rebind(r);
        }
    }
    if (neg) {
        Value r = big_arith(vm, OP_MUL, bi_of_value(vm, pc.get()), bi_from_i64(vm, -1));
        pc.rebind(r);
    }
    return pc.get();
}

// 超大整数指数（>4M 位）的退化哈希：规格化 (sign, digits, exp10) 的 FNV。同值 Decimal
// 必同哈希（去尾零后表示唯一）；与同值 int 的哈希不再保证（该量级 int 键不可实战使用）。
static uint64_t dec_hash_int_spec(const std::string &digits_in, int64_t exp10, bool neg) {
    std::string digs = digits_in;
    int64_t e = exp10;
    while (digs.size() > 1 && digs.back() == '0') {
        digs.pop_back();
        e++;
    }
    uint64_t h = 1469598103934665603ull ^ (uint64_t)(neg ? 1 : 0);
    for (size_t i = 0; i < digs.size(); i++) {
        h ^= (uint8_t)digs[i];
        h *= 1099511628211ull;
    }
    for (int i = 0; i < 8; i++) {
        h ^= (uint8_t)((uint64_t)e >> (i * 8));
        h *= 1099511628211ull;
    }
    return (uint32_t)(h ^ (h >> 32));
}

uint64_t dec_hash(VM &vm, Decimal *dec) {
    mpd_t *d = dec_ptr(v_ptrv(dec));
    if (mpd_issnan(d))
        pyl_error(vm, EXC_TYPE, "Cannot hash a signaling NaN value"); // CPython 3.12 同
    if (mpd_isnan(d))
        return dec_mix64((uintptr_t)dec); // qNaN：恒等式哈希（eq 恒 False——无相等对可冲突）
    if (mpd_isinfinite(d))                // 与 pyl_hash(float ±inf) 同位模式（含符号位）
        return dec_mix64(mpd_sign(d) ? 0xFFF0000000000000ull : 0x7FF0000000000000ull);
    if (mpd_iszero(d))
        return dec_mix64(0);
    char *scis = mpd_to_sci(d, 1);
    if (!scis)
        pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
    DecParsed p = dec_parse_sci(scis);
    mpd_free(scis);
    if (p.special)
        return dec_mix64(0x7FF0000000000000ull); // 防御（Inf 已处理）
    // 小数形但实为整数（尾零）：先归一到 bigint 哈希，否则 '...000.0' 与同值 int 哈希不等
    if (p.exp10 < 0) {
        int64_t k = -p.exp10;
        std::string digs0 = p.digits;
        while (k > 0 && digs0.size() > 1 && digs0.back() == '0') {
            digs0.pop_back();
            k--;
        }
        if (k == 0) {
            DecParsed q = p;
            q.digits = digs0;
            q.exp10 = 0;
            BigInt *b = dec_bi_from_parsed(vm, q, false);
            Root<BigInt> rb(vm, b);
            return pyl_hash(vm, bi_canonical(vm, b));
        }
    }
    if (p.exp10 >= 0) { // 整值 → bigint → pyl_hash（不展开补零串；>4M 位退化为规格化哈希）
        int64_t total = (int64_t)p.digits.size() + p.exp10;
        if (total <= 4000000) {
            Value iv = dec_int_value_pow(vm, p.digits, p.exp10, p.neg);
            Root<Value> piv(vm, iv);
            Value cv = bi_canonical(vm, bi_of_value(vm, piv.get()));
            piv.rebind(cv);
            return pyl_hash(vm, piv.get());
        }
        return dec_hash_int_spec(p.digits, p.exp10, p.neg);
    }
    // H-36：若该 Decimal 的值恰等于某个 double 的精确十进制展开（Decimal(float) 等），
    // 用正确舍入的十进制→double 反查并直接走引擎 float 哈希，保证 d==f ⇒ hash 相等。
    {
        std::string lit;
        lit.reserve(p.digits.size() + 32);
        if (p.neg)
            lit.push_back('-');
        lit += p.digits;
        lit.push_back('e');
        lit += std::to_string((long long)p.exp10);
        double dv = 0.0;
        if (str_to_double_l10n(lit.c_str(), &dv) && dv != 0.0 && dv == dv && dv != HUGE_VAL && dv != -HUGE_VAL) {
            Value back = dec_from_double_exact(vm, dv);
            Root<Value> pback(vm, back);
            if (v_is_decimal(pback.get())) {
                uint32_t st = 0;
                int cr = mpd_qcmp(dec_ptr(pback.get()), d, &st);
                if (cr == 0)
                    return pyl_hash(vm, v_dblv(dv));
            }
        }
    }
    int64_t k = -p.exp10;
    std::string digs = p.digits;
    while (k > 0 && digs.size() > 1 && digs.back() == '0') {
        digs.pop_back();
        k--;
    }
    uint64_t h = 1469598103934665603ull ^ (uint64_t)(p.neg ? 1 : 0);
    for (size_t i = 0; i < digs.size(); i++) {
        h ^= (uint8_t)digs[i];
        h *= 1099511628211ull;
    }
    for (int i = 0; i < 8; i++) {
        h ^= (uint8_t)((uint64_t)k >> (i * 8));
        h *= 1099511628211ull;
    }
    return (uint32_t)(h ^ (h >> 32));
}

// ---------------- str / repr / 真值 / 强转 ----
std::string dec_sci_str_ctx(VM &vm, mpd_t *d, bool eng) {
    DecCtx *c = dec_ctx_current(vm);
    char *s = eng ? mpd_to_eng(d, c->capitals) : mpd_to_sci(d, c->capitals);
    if (!s)
        pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
    std::string r(s);
    mpd_free(s);
    // capitals=0 时 mpd 连指数 e 一并小写——CPython 指数恒 'E'（对拍）：回大写
    if (!c->capitals) {
        for (size_t i = 1; i + 1 < r.size(); i++)
            if (r[i] == 'e' && (r[i + 1] == '+' || r[i + 1] == '-' || (r[i + 1] >= '0' && r[i + 1] <= '9')))
                r[i] = 'E';
    }
    return r;
}

Str *dec_to_str(VM &vm, Decimal *dec) {
    std::string s = dec_sci_str_ctx(vm, dec_ptr(v_ptrv(dec)), false);
    return pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
}

Str *dec_to_repr(VM &vm, Decimal *dec) {
    Str *inner = dec_to_str(vm, dec);
    std::string s = "Decimal('" + std::string(inner->data, inner->len) + "')";
    return pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
}

bool dec_truthy(Decimal *dec) {
    mpd_t *d = dec_ptr(v_ptrv(dec));
    if (mpd_isspecial(d))
        return true; // NaN/Inf 为真（对拍）
    return !mpd_iszero(d);
}

Value dec_to_int(VM &vm, Decimal *dec) {
    mpd_t *d = dec_ptr(v_ptrv(dec));
    if (mpd_isnan(d)) // CPython：qNaN/sNaN 均 ValueError（不发 InvalidOperation 信号）
        pyl_error(vm, EXC_VALUE, "cannot convert NaN to integer");
    if (mpd_isinfinite(d))
        pyl_error(vm, EXC_OVERFLOW, "cannot convert Infinity to integer");
    if (mpd_iszero(d))
        return pyl_int(vm, 0);
    // 小系数快路径：直接将 mpd 十进制 limb 组成 uint64，再按指数移位/截断，
    // 免 mpd_to_sci 字符串分配 + 重新解析 + BigInt 构造（常见金融/度量值均落此域）。
    if (d->len > 0 && d->digits <= 18 && d->exp >= -18 && d->exp <= 18) {
        uint64_t base = 1;
        for (int i = 0; i < MPD_RDIGITS; i++)
            base *= 10;
        unsigned __int128 coef = 0;
        for (mpd_ssize_t i = d->len; i-- > 0;)
            coef = coef * base + (uint64_t)d->data[i];
        bool neg = mpd_sign(d) != 0;
        if (d->exp < 0) {
            mpd_ssize_t k = -d->exp;
            if (k >= d->digits)
                return pyl_int(vm, 0); // |value| < 1：向零截断为 0
            uint64_t div = 1;
            for (mpd_ssize_t i = 0; i < k; i++)
                div *= 10;
            uint64_t q = (uint64_t)(coef / div);
            int64_t sv = (int64_t)q;
            return pyl_int(vm, neg ? -sv : sv);
        }
        unsigned __int128 mag = coef;
        for (mpd_ssize_t i = 0; i < d->exp; i++)
            mag *= 10;
        if (mag <= (unsigned __int128)INT64_MAX)
            return pyl_int(vm, neg ? -(int64_t)mag : (int64_t)mag);
    }
    char *scis = mpd_to_sci(d, 1);
    if (!scis)
        pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
    DecParsed p = dec_parse_sci(scis);
    mpd_free(scis);
    BigInt *b = dec_bi_from_parsed(vm, p, false); // 截断向零（CPython int 语义）
    return bi_canonical(vm, b);
}

double dec_to_double(VM &vm, Decimal *dec) {
    mpd_t *d = dec_ptr(v_ptrv(dec));
    if (mpd_issnan(d)) // CPython：sNaN 转 float 抛 ValueError
        pyl_error(vm, EXC_VALUE, "cannot convert signaling NaN to float");
    if (mpd_isnan(d))
        return std::numeric_limits<double>::quiet_NaN();
    if (mpd_isinfinite(d))
        return mpd_sign(d) ? -HUGE_VAL : HUGE_VAL;
    // 直接走 mpd_to_sci + locale 无关解析
    char *scis = mpd_to_sci(d, 1);
    if (!scis)
        pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
    double r = 0.0;
    str_to_double_l10n(scis, &r); // mpd_to_sci 输出恒为 '.' 小数点
    mpd_free(scis);
    return r;
}

// ---------------- 一元 / abs ----
Value dec_unary(VM &vm, Op op, Value a) {
    if (!v_is_decimal(a))
        pyl_error(vm, EXC_TYPE, "bad operand type for unary -: 'decimal.Decimal'");

    DecCtx *c = dec_ctx_current(vm);
    mpd_context_t mc = dec_mpdctx(c);
    mpd_t *r = dec_mpd_new_checked(vm);
    uint32_t status = 0;
    if (op == OP_SUB) { // 一元负号须走 context 舍入/负零规范化/sNaN 信号（M24）
        mpd_qminus(r, dec_ptr(a), &mc, &status);
    } else if (op == OP_ADD)
        mpd_qplus(r, dec_ptr(a), &mc, &status); // +d 施 context 舍入
    else {
        mpd_del(r);
        pyl_error(vm, EXC_TYPE, "bad operand type for unary operator");
    }
    Value rv = dec_wrap(vm, r);
    Root<Value> pr(vm, rv); // 产物过信号检查（信号可抛、可重入）
    dec_signal_check(vm, c, status);
    return pr.get();
}

Value dec_abs(VM &vm, Value a) {
    DecCtx *c = dec_ctx_current(vm);
    mpd_context_t mc = dec_mpdctx(c);
    mpd_t *r = dec_mpd_new_checked(vm);
    uint32_t status = 0;
    mpd_qabs(r, dec_ptr(a), &mc, &status);
    Value rv = dec_wrap(vm, r);
    Root<Value> pr(vm, rv); // 产物过信号检查（信号可抛、可重入）
    dec_signal_check(vm, c, status);
    return pr.get();
}

} // namespace pyl

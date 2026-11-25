// ============================================================================
// decimal 核心值类型（v0.15，libmpdec 2.5.1 底座）——core/decimal.cpp
// ============================================================================
// 分层（2026-11-24 裁定）：一切触 mpd_t 的路径在 core 层（性能核心，内置宿主）；
// 异常层级/localcontext/format 引擎在 stdlib/decimal.pyl 前端。异常类经
// _use_exceptions 注册进 vm.dec_exc（pyl_arith 隐式 context 路径零 dict 查找），
// 未注册时 raise 回落内建异常（私有 __decimal 模块边界，文档记档）。
//
// 语义对齐 CPython 3.12（其 _decimal 同为 libmpdec 2.5.1；对拍 2026-11-24 钉死）：
// - traps/flags = 信号类→bool 映射（T_DICT 直存，九键恒在；[sig]=True/False 翻值）
// - Decimal op int 精确不舍入；op float 一律 TypeError；比较与 float/int 恒精确
// - qNaN：== 恒 False（安静）；有序比较信号 InvalidOperation（默认陷阱 → raise）
// - sNaN：任何运算/== 信号 InvalidOperation；raise args=([cls],)
// - //：floor；%：符号随被除数（mpd_qdivmod 截断对 + Python 符号修正）
// - int()：截断向零；float()：经 bigint（超界 OverflowError）
// - hash：与本项目 float/int 哈希体系对齐（eq ⇒ hash 相等，mix64 体系——CPython
//   的 2^61-1 模体系数值不同但不变式相同；>4e18 整值与 float 哈希分歧为存量 quirk）
//
// GC 契约：Decimal.d = mpd_t*（malloc 侧，GC 不可见）——gc_free_decimal→dec_free_mpd
//（= mpd_del，禁碰 VM）；DecCtx.flags/traps/saved 为脚本引用（gc_trav_decctx 标记，
// 半建窗判空契约见 gc.cpp）。构造窗纪律：GC 宿主先建挂根（字段先清），mpd 载荷后
// 建即挂入（re_compile_wrapped OOM 教训同型）；返回前产物 pin 过 dec_signal_check
//（其 dict_set/raise 路径可重入 GC）。
// ============================================================================
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <strings.h>  // strncasecmp
#include <string>

#include "decimal_internal.h"

namespace pyl {

// splitmix64 finalizer（object.cpp mix64 同式——哈希跨 TU 一致性所迫的逐字复制）
static uint64_t dec_mix64(uint64_t x) {  // notneedpin
  x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ull;
  x ^= x >> 27; x *= 0x94D049BB133111EBull;
  x ^= x >> 31;
  return x;
}

// ---------------- 信号体系 ----------------
const uint32_t kSigBits[9] = {
  MPD_Clamped, MPD_Invalid_operation, MPD_Division_by_zero, MPD_Inexact,
  MPD_Rounded, MPD_Subnormal, MPD_Overflow, MPD_Underflow, 0,
};
// SignalDict 显示序（对拍 CPython 3.12 repr(ctx.traps)）
const int kSigDictOrder[9] = {
  DEC_S_INVALID, DEC_S_FLOATOP, DEC_S_DIVBYZERO, DEC_S_OVERFLOW, DEC_S_UNDERFLOW,
  DEC_S_SUBNORMAL, DEC_S_INEXACT, DEC_S_ROUNDED, DEC_S_CLAMPED,
};

uint32_t dec_map_status(uint32_t status) {  // notneedpin
  if (status & (MPD_Conversion_syntax | MPD_Division_impossible | MPD_Division_undefined |
                MPD_Invalid_context))
    status |= MPD_Invalid_operation;
  return status;
}

void dec_register_exc(VM& vm, int idx, Value cls) { vm.dec_exc[idx] = cls; }  // notneedpin
Value dec_exc_cls(VM& vm, int idx) {  // notneedpin
  Value v = vm.dec_exc[idx];
  return (v_is_ptr(v) && v_ptr(v)->tt == T_TYPE) ? v : VAL_UNDEF;
}

void dec_free_mpd(void* p) {  // notneedpin
  if (p) mpd_del((mpd_t*)p);
}

[[noreturn]] void dec_raise(VM& vm, int idx) {
  static const ExcKind kFallback[9] = {
    EXC_ARITH, EXC_ARITH, EXC_ZERODIV, EXC_ARITH, EXC_ARITH,
    EXC_ARITH, EXC_OVERFLOW, EXC_ARITH, EXC_TYPE,
  };
  static const char* kNames[9] = {
    "Clamped", "InvalidOperation", "DivisionByZero", "Inexact", "Rounded",
    "Subnormal", "Overflow", "Underflow", "FloatOperation",
  };
  Value cls = dec_exc_cls(vm, idx);
  if (cls == VAL_UNDEF) pyl_error(vm, kFallback[idx], "decimal.%s", kNames[idx]);
  List* lst = pyl_new_list(vm);
  Rooted<List*> rl(vm, lst);
  list_push(vm, lst, cls);
  Value a1[1] = {v_ptrv(lst)};
  Tuple* t = pyl_new_tuple(vm, a1, 1);
  Rooted<Tuple*> rt(vm, t);
  Value cargs[1] = {v_ptrv(t)};
  Value inst = pyl_call(vm, cls, cargs, 1);
  pyl_throw(vm, inst);
}

void dec_signal_check(VM& vm, DecCtx* c, uint32_t status) {
  status = dec_map_status(status);
  if (status & MPD_Malloc_error) pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
  for (int i = 0; i < 9; i++) {  // nokeep: 至多 9 轮（信号个数），不跑用户代码
    if (!(status & kSigBits[i])) continue;
    Value cls = dec_exc_cls(vm, i);
    if (cls == VAL_UNDEF) continue;  // 未注册（bootstrap 期/私有 __decimal 边界）
    if (!c) c = dec_ctx_current(vm);
    if (c->flags) {
      PinGuard p(vm, cls);  // dict_set 可重入 GC
      dict_set(vm, c->flags, cls, VAL_TRUE);
    }
    Value tv;
    if (c->traps && dict_get(vm, c->traps, cls, &tv) && tv == VAL_TRUE)
      dec_raise(vm, i);
  }
}

// ---------------- Context ----------------
mpd_context_t dec_mpdctx(DecCtx* c) {  // notneedpin
  mpd_context_t mc;
  memset(&mc, 0, sizeof mc);
  mc.prec = c->prec;
  mc.emax = c->emax;
  mc.emin = c->emin;
  mc.round = c->round;
  mc.clamp = c->clamp;
  return mc;  // traps=0：陷阱语义自管（_q 族恒返 status，mpd 自身不 trap）
}

void dec_ctx_build_sets(VM& vm, DecCtx* c) {
  Dict* fl = pyl_new_dict(vm);
  Rooted<Dict*> rf(vm, fl);
  c->flags = fl;
  Dict* tr = pyl_new_dict(vm);
  Rooted<Dict*> rt(vm, tr);
  c->traps = tr;
  for (int i = 0; i < 9; i++) {  // nokeep: 至多 9 轮（信号个数），每轮只调 dict_set
    Value cls = dec_exc_cls(vm, kSigDictOrder[i]);
    if (cls == VAL_UNDEF) continue;  // 未注册（bootstrap 期）——_use_exceptions 补
    PinGuard p(vm, cls);
    dict_set(vm, c->flags, cls, VAL_FALSE);
    // traps 也是全 9 个信号齐全（缺省 False；三个缺省陷阱由 dec_ctx_default_traps 置 True）
    //——CPython 同此：len(ctx.traps) == 9、ctx.traps[decimal.Inexact] 为 False
    //（2026-11-26，审核报告高危 34：原先只有三个 True，其余键缺失 → KeyError）
    dict_set(vm, c->traps, cls, VAL_FALSE);
  }
}

void dec_ctx_default_traps(VM& vm, DecCtx* c) {
  static const int kDef[3] = {DEC_S_INVALID, DEC_S_DIVBYZERO, DEC_S_OVERFLOW};
  for (int i = 0; i < 3; i++) {  // nokeep: 至多 3 轮，每轮只调 dict_set
    Value cls = dec_exc_cls(vm, kDef[i]);
    if (cls == VAL_UNDEF || !c->traps) continue;
    PinGuard p(vm, cls);
    dict_set(vm, c->traps, cls, VAL_TRUE);
  }
}

DecCtx* dec_ctx_alloc(VM& vm) {
  DecCtx* c = (DecCtx*)gc_alloc(vm, T_DECCTX, sizeof(DecCtx));
  c->flags = nullptr;  // 先清三脚本引用（gc_trav_decctx 半建窗判空契约）
  c->traps = nullptr;
  c->saved = VAL_NONE;
  Rooted<DecCtx*> rc(vm, c);
  // CPython getcontext() 缺省 preset（decimal.py DEFAULT + 三陷阱）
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

Value dec_ctx_new_value(VM& vm) { return v_ptrv(dec_ctx_alloc(vm)); }

DecCtx* dec_ctx_current(VM& vm) {
  if (v_is_decctx(vm.dec_ctx)) return (DecCtx*)v_ptr(vm.dec_ctx);
  DecCtx* c = dec_ctx_alloc(vm);
  vm.dec_ctx = v_ptrv(c);  // 根扫描挂根（gc.cpp gc_mark_roots）
  return c;
}

void dec_ctx_set_current(VM& vm, Value ctx) {  // notneedpin
  if (!v_is_decctx(ctx))
    pyl_error(vm, EXC_TYPE, "argument must be a decimal.Context");
  vm.dec_ctx = ctx;
}

void dec_ctx_after_register(VM& vm) {
  // _use_exceptions 注册时：bootstrap 期建的当前 ctx flags/traps 补全键 + 默认陷阱
  DecCtx* c = v_is_decctx(vm.dec_ctx) ? (DecCtx*)v_ptr(vm.dec_ctx) : nullptr;
  if (!c) return;
  if (c->flags && c->flags->esize == 0) {
    dec_ctx_build_sets(vm, c);
    dec_ctx_default_traps(vm, c);
  }
}

// ---------------- 值构造 ----------------
mpd_t* dec_mpd_new_checked(VM& vm) {  // notneedpin
  mpd_t* m = mpd_qnew();
  if (!m) pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
  return m;
}

Value dec_wrap(VM& vm, mpd_t* owned) {  // notneedpin
  Decimal* dec = (Decimal*)gc_alloc(vm, T_DECIMAL, sizeof(Decimal));
  dec->d = nullptr;  // 先清（gc_alloc 不清零；遍历与 gc_free_decimal 对空字段判空）
  dec->d = owned;
  return v_ptrv(dec);
}

Value dec_from_cstr_exact(VM& vm, const char* s) {
  uint32_t status = 0;
  mpd_t* m = dec_mpd_new_checked(vm);
  // 前后空白剥除（CPython 构造器语义；内部空白仍语法错）
  while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') s++;
  const char* e = s + strlen(s);
  while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\n' || e[-1] == '\r')) e--;
  std::string stripped(s, (size_t)(e - s));
  mpd_qset_string_exact(m, stripped.c_str(), &status);
  status = dec_map_status(status);
  if (status & MPD_Conversion_syntax) {
    mpd_del(m);
    pyl_error(vm, EXC_VALUE, "Invalid literal for Decimal: '%s'", stripped.c_str());
  }
  if (status & MPD_Malloc_error) {
    mpd_del(m);
    pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
  }
  return dec_wrap(vm, m);
}

Value dec_from_int_exact(VM& vm, Value v) {
  if (v_is_decimal(v)) return v;
  if (v_is_bigint(v)) {
    Str* s = bi_to_str(vm, (BigInt*)v_ptr(v));
    Rooted<Str*> rs(vm, s);
    return dec_from_cstr_exact(vm, s->data);
  }
  int64_t i;
  if (!v_as_int64(vm, v, &i))
    pyl_error(vm, EXC_TYPE, "cannot convert non-integer to Decimal exactly");
  char buf[32];
  snprintf(buf, sizeof buf, "%lld", (long long)i);
  return dec_from_cstr_exact(vm, buf);
}

// 非数值对 → VAL_UNDEF；Decimal/int 系/float → 精确 mpd（float 亦精确——比较/构造用）。
// int/float 侧会新建 Decimal——调用方一律把返回值放进作用域根（RootScope::slot）后
// 再取 mpd；原"出参句柄 pin（0=未钉）"与各消费函数的逐出口摘根退役（2026-11-25）
Value dec_operand_or_null(VM& vm, Value v) {
  if (v_is_decimal(v)) return v;
  if (v_is_int_kind(vm, v) || v_is_bigint(v)) return dec_from_int_exact(vm, v);
  if (v_is_double(v)) return dec_from_double_exact(vm, v_dbl(v));
  return VAL_UNDEF;
}

// float → 精确 Decimal：f = m*2^e = k*2^(e-53)（k=m*2^53 精确）；
// s=e-53 ≥ 0 → k*2^s；s < 0 → k*5^|s| × 10^-|s|（二进制分数恒有限十进制）
Value dec_from_double_exact(VM& vm, double f) {
  if (f != f) {
    mpd_t* m = dec_mpd_new_checked(vm);
    mpd_set_qnan(m);
    return dec_wrap(vm, m);
  }
  if (f == HUGE_VAL || f == -HUGE_VAL) {
    mpd_t* m = dec_mpd_new_checked(vm);
    mpd_set_infinity(m);
    mpd_set_sign(m, std::signbit(f) ? 1 : 0);
    return dec_wrap(vm, m);
  }
  int e;
  double m = frexp(f, &e);
  bool neg = std::signbit(f);
  uint64_t k = (uint64_t)(int64_t)ldexp(fabs(m), 53);  // 精确（|m| 尾数 ≤53 位）
  int64_t s = (int64_t)e - 53;
  Value bv = v_ptrv(bi_from_u64(vm, k));
  PinGuard pb(vm, bv);
  Value out = bv;
  if (s > 0) {
    Value p2 = big_pow_i(vm, 2, s);
    out = big_arith(vm, OP_MUL, bi_of_value(vm, bv), bi_of_value(vm, p2));
  } else if (s < 0) {
    Value p5 = big_pow_i(vm, 5, -s);
    out = big_arith(vm, OP_MUL, bi_of_value(vm, bv), bi_of_value(vm, p5));
  }
  Str* ds = bi_to_str(vm, bi_of_value(vm, out));
  Rooted<Str*> rds(vm, ds);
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

Value dec_construct(VM& vm, Value arg, DecCtx* use_ctx) {
  if (v_is_decimal(arg)) {  // 拷贝（mpd 生命周期随 GC 宿主独立）
    mpd_t* m = dec_mpd_new_checked(vm);
    uint32_t status = 0;
    mpd_qcopy(m, dec_ptr(arg), &status);
    dec_signal_check(vm, use_ctx, status);
    return dec_wrap(vm, m);
  }
  if (v_is_int_kind(vm, arg) || v_is_bigint(arg)) return dec_from_int_exact(vm, arg);
  if (v_is_double(arg)) {  // FloatOperation 信号（默认不陷阱；构造器精确转换）
    Value r = dec_from_double_exact(vm, v_dbl(arg));
    PinGuard pr(vm, r);
    dec_signal_check(vm, use_ctx ? use_ctx : dec_ctx_current(vm),
                     kSigBits[DEC_S_FLOATOP]);
    return r;
  }
  if (v_is_ptr(arg)) {
    GCObject* o = v_ptr(arg);
    if (o->tt == T_STR) {
      Str* s = (Str*)o;
      std::string t(s->data, s->len);
      return dec_from_cstr_exact(vm, t.c_str());
    }
    if (o->tt == T_TUPLE) {  // (sign, (d0,d1,...), exponent)（as_tuple 往返）
      Tuple* t = (Tuple*)o;
      if (t->len != 3)
        pyl_error(vm, EXC_VALUE, "Invalid tuple for Decimal construction");
      Value sv = t->items[0], dv = t->items[1], ev = t->items[2];
      int64_t sign = 0;
      if (!v_as_int64(vm, sv, &sign) || sign < 0 || sign > 1)
        pyl_error(vm, EXC_VALUE, "Invalid sign for Decimal construction");
      if (!(v_is_ptr(dv) && v_ptr(dv)->tt == T_TUPLE))
        pyl_error(vm, EXC_VALUE, "Invalid digits for Decimal construction");
      Tuple* dg = (Tuple*)v_ptr(dv);
      std::string ds;
      for (uint32_t i = 0; i < dg->len; i++) {
        int64_t d;
        if (!v_as_int64(vm, dg->items[i], &d) || d < 0 || d > 9)
          pyl_error(vm, EXC_VALUE, "Invalid digit for Decimal construction");
        ds.push_back((char)('0' + d));
      }
      if (ds.empty()) ds = "0";
      if (v_is_ptr(ev) && v_ptr(ev)->tt == T_STR) {  // 'n'/'F' 特值形态
        char kind = ((Str*)v_ptr(ev))->len ? ((Str*)v_ptr(ev))->data[0] : 0;
        mpd_t* m = dec_mpd_new_checked(vm);
        if (kind == 'n' || kind == 'N') mpd_set_qnan(m);
        else if (kind == 'F' || kind == 'f') mpd_set_infinity(m);
        else {
          mpd_del(m);
          pyl_error(vm, EXC_VALUE, "Invalid exponent for Decimal construction");
        }
        mpd_set_sign(m, (uint8_t)sign);
        return dec_wrap(vm, m);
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
  pyl_error(vm, EXC_TYPE, "argument must be int, float, str, tuple or Decimal, not '%s'",
            pyl_type_name(vm, arg));
}

// ---------------- sci 串解析 ----------------
DecParsed dec_parse_sci(const char* s) {  // notneedpin
  DecParsed r{};
  const char* p = s;
  if (*p == '-') { r.neg = true; p++; }
  else if (*p == '+') p++;
  if (!strncasecmp(p, "sNaN", 4)) { r.special = true; r.spec = 3; return r; }
  if (!strncasecmp(p, "NaN", 3)) { r.special = true; r.spec = 2; return r; }
  if (!strncasecmp(p, "Infinity", 8)) { r.special = true; r.spec = 1; return r; }
  int64_t frac = 0;  // 小数位数字数（非点号数——'-1.23E+4' frac=2、exp10=+2）
  bool after_dot = false;
  for (; *p && *p != 'E' && *p != 'e'; p++) {
    if (*p >= '0' && *p <= '9') {
      r.digits.push_back(*p);
      if (after_dot) frac++;
    } else if (*p == '.') {
      after_dot = true;
    }
  }
  if (*p == 'E' || *p == 'e') r.exp10 = strtoll(p + 1, nullptr, 10);
  r.exp10 -= frac;
  if (r.digits.empty()) r.digits = "0";
  size_t nz = r.digits.find_first_not_of('0');
  if (nz == std::string::npos) r.digits = "0";
  else if (nz > 0) r.digits.erase(0, nz);
  return r;
}

// ---------------- 算术 ----------------
static const char* dec_arith_name(Op op) {  // notneedpin
  switch (op) {
    case OP_ADD: return "+"; case OP_SUB: return "-"; case OP_MUL: return "*";
    case OP_DIV: return "/"; case OP_IDIV: return "//"; case OP_MOD: return "%";
    case OP_POW: return "**" ; default: return "?";
  }
}

Value dec_arith(VM& vm, Op op, Value a, Value b) {
  bool ad = v_is_decimal(a), bd = v_is_decimal(b);
  if (!ad && !bd)
    pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: '%s' and '%s'",
              dec_arith_name(op), pyl_type_name(vm, a), pyl_type_name(vm, b));
  // CPython：float 混算一律 TypeError（比较除外——走 pyl_cmp/pyl_eq）
  Value other = ad ? b : a;  (void)other;
  if (!bd && v_is_double(other))
    pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: 'decimal.Decimal' and 'float'",
              dec_arith_name(op));
  if (!ad && !bd)
    pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: '%s' and '%s'",
              dec_arith_name(op), pyl_type_name(vm, a), pyl_type_name(vm, b));
  if (!bd && !v_is_int_kind(vm, other) && !v_is_bigint(other))
    pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: 'decimal.Decimal' and '%s'",
              dec_arith_name(op), pyl_type_name(vm, other));
  if (!ad && !v_is_int_kind(vm, other) && !v_is_bigint(other))
    pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: '%s' and 'decimal.Decimal'",
              dec_arith_name(op), pyl_type_name(vm, other));

  RootScope scope(vm);  // 操作数的根进作用域（原值 / int·float 精确转的新建 Decimal）
  Value va = scope.keep(dec_operand_or_null(vm, a));  // a 侧（Decimal 原值或 int 精确转）
  Value vb = scope.keep(dec_operand_or_null(vm, b));
  const mpd_t* A = v_is_decimal(va) ? dec_ptr(va) : dec_ptr(vb);  // 见下（A=a 序）
  const mpd_t* B = v_is_decimal(vb) ? dec_ptr(vb) : dec_ptr(va);
  // 保持原左右序（非交换运算）；两侧非 Decimal 情形已在上文排除
  const mpd_t *L, *R;
  if (v_is_decimal(a)) { L = dec_ptr(a); R = v_is_decimal(b) ? dec_ptr(b) : dec_ptr(vb); }
  else { L = dec_ptr(va); R = dec_ptr(b); }
  (void)A; (void)B;

  DecCtx* c = dec_ctx_current(vm);
  mpd_context_t mc = dec_mpdctx(c);
  mpd_t* r = dec_mpd_new_checked(vm);
  uint32_t status = 0;
  switch (op) {
    case OP_ADD: mpd_qadd(r, L, R, &mc, &status); break;
    case OP_SUB: mpd_qsub(r, L, R, &mc, &status); break;
    case OP_MUL: mpd_qmul(r, L, R, &mc, &status); break;
    case OP_DIV: mpd_qdiv(r, L, R, &mc, &status); break;
    case OP_POW: mpd_qpow(r, L, R, &mc, &status); break;
    case OP_IDIV:
    case OP_MOD: {
      // 🔴 IBM spec 语义（CPython decimal 对拍 2026-11-24 实证：-7 % 2 = -1、
      // -7 // 2 = -3）——divide-integer 截断向零、余数符号随被除数；与 Python int
      // 的 floor 语义不同（spec 高于 int 惯例），勿做符号修正
      mpd_t* q = dec_mpd_new_checked(vm);
      mpd_t* rr = dec_mpd_new_checked(vm);
      uint32_t st2 = 0;
      mpd_qdivmod(q, rr, L, R, &mc, &st2);
      if (op == OP_IDIV) { mpd_del(rr); mpd_del(r); r = q; }
      else { mpd_del(q); mpd_del(r); r = rr; }
      status |= st2;
      break;
    }
    default:
      mpd_del(r);
      pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: 'decimal.Decimal'",
                dec_arith_name(op));
  }
  Value rv = dec_wrap(vm, r);
  scope.keep(rv);  // 产物过信号检查（dict_set/raise 可重入 GC）
  dec_signal_check(vm, c, status);
  return rv;
}

Value dec_divmod(VM& vm, Value a, Value b) {
  bool ad = v_is_decimal(a), bd = v_is_decimal(b);
  if (!ad && !bd) return VAL_UNDEF;  // 调用方（divmod 内建）先分流——防御
  Value other = ad ? b : a;
  if ((ad && v_is_double(b)) || (bd && v_is_double(a)))
    pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for divmod: '%s' and '%s'",
              pyl_type_name(vm, a), pyl_type_name(vm, b));
  RootScope scope(vm);  // 操作数的根进作用域（原值 / int·float 精确转的新建 Decimal）
  Value va = scope.keep(dec_operand_or_null(vm, a));
  Value vb = scope.keep(dec_operand_or_null(vm, b));
  if (va == VAL_UNDEF || vb == VAL_UNDEF) {
    pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for divmod: '%s' and '%s'",
              pyl_type_name(vm, a), pyl_type_name(vm, b));
  }
  const mpd_t *L, *R;
  if (v_is_decimal(a)) { L = dec_ptr(a); R = v_is_decimal(b) ? dec_ptr(b) : dec_ptr(vb); }
  else { L = dec_ptr(va); R = dec_ptr(b); }
  DecCtx* c = dec_ctx_current(vm);
  mpd_context_t mc = dec_mpdctx(c);
  mpd_t* q = dec_mpd_new_checked(vm);
  mpd_t* r = dec_mpd_new_checked(vm);
  uint32_t status = 0;
  mpd_qdivmod(q, r, L, R, &mc, &status);  // IBM spec 截断语义（勿做 Python floor 修正）
  Value qv = dec_wrap(vm, q);
  scope.keep(qv);
  Value rv = dec_wrap(vm, r);
  scope.keep(rv);
  dec_signal_check(vm, c, status);
  Value items[2] = {qv, rv};
  Tuple* t = pyl_new_tuple(vm, items, 2);
  return v_ptrv(t);
}

// ---------------- 比较 ----------------
bool dec_eq_values(VM& vm, Value a, Value b) {
  RootScope scope(vm);  // 操作数的根进作用域（原值 / int·float 精确转的新建 Decimal）
  Value va = scope.keep(dec_operand_or_null(vm, a));
  Value vb = scope.keep(dec_operand_or_null(vm, b));
  if (va == VAL_UNDEF || vb == VAL_UNDEF) {
    return false;  // 非数值对（调用方已门控——防御）
  }
  const mpd_t* A = dec_ptr(va);
  const mpd_t* B = dec_ptr(vb);
  if (mpd_issnan(A) || mpd_issnan(B)) {
    // sNaN 参与 ==：信号 InvalidOperation（默认陷阱 → raise；未陷阱 → False）
    uint32_t st = 0;
    mpd_context_t mc = dec_mpdctx(dec_ctx_current(vm));
    mpd_t* tmp = mpd_qnew();
    if (tmp) { mpd_qcheck_nans(tmp, A, B, &mc, &st); mpd_del(tmp); }
    dec_signal_check(vm, nullptr, st);
    return false;
  }
  if (mpd_isnan(A) || mpd_isnan(B)) {  // qNaN == 恒 False（安静，无信号）
    return false;
  }
  uint32_t status = 0;
  int cr = mpd_qcmp(A, B, &status);
  dec_signal_check(vm, nullptr, status);
  return cr == 0;
}

int dec_cmp_values(VM& vm, Value a, Value b) {
  RootScope scope(vm);  // 操作数的根进作用域（原值 / int·float 精确转的新建 Decimal）
  Value va = scope.keep(dec_operand_or_null(vm, a));
  Value vb = scope.keep(dec_operand_or_null(vm, b));
  if (va == VAL_UNDEF || vb == VAL_UNDEF) {
    return 3;  // 非数值对——调用方落 TypeError 路径
  }
  const mpd_t* A = dec_ptr(va);
  const mpd_t* B = dec_ptr(vb);
  if (mpd_isnan(A) || mpd_isnan(B)) {
    // 任何 NaN 的有序比较信号 InvalidOperation（默认陷阱 → raise；未陷阱 → 无序）
    uint32_t st = MPD_Invalid_operation;
    mpd_t* tmp = mpd_qnew();
    if (tmp) {
      uint32_t s2 = 0;
      mpd_context_t mc = dec_mpdctx(dec_ctx_current(vm));
      mpd_qcheck_nans(tmp, A, B, &mc, &s2);
      mpd_del(tmp);
      st |= s2;
    }
    dec_signal_check(vm, nullptr, st);
    return 2;  // 无序（有序比较 False）
  }
  uint32_t status = 0;
  int cr = mpd_qcmp(A, B, &status);
  dec_signal_check(vm, nullptr, status);
  return cr;
}

// ---------------- 哈希 ----------------
// eq ⇒ hash 相等（dict 一致性；与本项目 float/int mix64 体系对齐）：
// - 整值 → 精确 bigint → pyl_hash（三整数表示同值同哈希）
// - 非整值：精确双探针（d 的 double 值精确回转 == d）→ pyl_hash(double) 分支复制
// - 其余 → 规范形 FNV（相等值规范形相同：尾零剥离后 digits+k 唯一）
static BigInt* dec_bi_from_parsed(VM& vm, const DecParsed& p, bool keep_frac) {  // notneedpin
  std::string s;
  if (p.neg) s.push_back('-');
  if (p.exp10 >= 0) {
    // 巨指数护栏（2026-11-25，审核报告"致命 17"）：exp10 来自用户输入（Decimal("1E+100000000000")），
    // 按它分配 std::string 在 -fno-exceptions 下分配失败只能 std::terminate——进程直接消失，没有任何
    // 报错（float / int / hash 三个入口实测如此）。展开后超过百万位就抛 OverflowError，交给脚本
    constexpr int64_t DEC_MAX_EXPAND_DIGITS = 1000000;
    if (p.exp10 > DEC_MAX_EXPAND_DIGITS - (int64_t)p.digits.size())
      pyl_error(vm, EXC_OVERFLOW, "decimal: exponent too large to expand to an integer");
    s += p.digits + std::string((size_t)p.exp10, '0');
  } else if (!keep_frac) {  // 截断（int() 语义）
    int64_t k = -p.exp10;
    if ((size_t)k >= p.digits.size()) s += "0";
    else s += p.digits.substr(0, p.digits.size() - (size_t)k);
  } else {  // 全 digits（num/10^k 的 num）
    s += p.digits;
  }
  bool ok = false;
  return bi_from_dec(vm, s.c_str(), (uint32_t)s.size(), &ok);
}

uint64_t dec_hash(VM& vm, Decimal* dec) {
  mpd_t* d = dec_ptr(v_ptrv(dec));
  if (mpd_issnan(d))
    pyl_error(vm, EXC_TYPE, "Cannot hash a signaling NaN value");  // CPython 3.12 同
  if (mpd_isnan(d))
    return dec_mix64((uintptr_t)dec);  // qNaN：恒等式哈希（eq 恒 False——无相等对可冲突）
  if (mpd_isinfinite(d)) return dec_mix64(0x7FF0000000000000ull);  // pyl_hash(float inf) 同值
  if (mpd_iszero(d)) return dec_mix64(0);
  char* scis = mpd_to_sci(d, 1);
  if (!scis) pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
  DecParsed p = dec_parse_sci(scis);
  mpd_free(scis);
  if (p.special) return dec_mix64(0x7FF0000000000000ull);  // 防御（Inf 已处理）
  if (p.exp10 >= 0) {  // 整值 → bigint → pyl_hash
    BigInt* b = dec_bi_from_parsed(vm, p, false);
    Rooted<BigInt*> rb(vm, b);
    return pyl_hash(vm, bi_canonical(vm, b));
  }
  int64_t k = -p.exp10;
  std::string digs = p.digits;
  while (k > 0 && digs.size() > 1 && digs.back() == '0') { digs.pop_back(); k--; }
  // 精确双探针：dv = num/10^k（近似）；decimal(dv 的精确展开) == d ⟺ d 是 double 值
  //（num/k 均取剥零后的 digs——'2.50' 与 '2.5' 归一同途）
  // 位数控在 double 范围内（2026-11-25，审核报告"致命 17"）：此前把未剥位的 digits 整个交给
  // bi_to_double——超过 309 位的小数 hash() 抛 OverflowError（CPython 正常）。先按 330 位剥尾
  //（同 dec_to_double）；整数部分本身就超过 309 位时不可能等于某个 double 值，跳过探针
  {
    int64_t k2 = k;
    std::string d2 = digs;
    while (d2.size() > 330 && k2 > 0) { d2.pop_back(); k2--; }
    if (d2.size() <= 309) {
      DecParsed q2 = p;
      q2.digits = d2;
      BigInt* num = dec_bi_from_parsed(vm, q2, true);
      Rooted<BigInt*> rn(vm, num);
      double dn = bi_to_double(vm, num);
      double dv = k2 <= 308 ? dn / pow(10.0, (double)k2) : dn * pow(10.0, (double)(-k2));
      if (dv != 0.0 && dv == dv && dv != HUGE_VAL && dv != -HUGE_VAL) {
        Value back = dec_from_double_exact(vm, dv);
        uint32_t st = 0;
        int cr = mpd_qcmp(dec_ptr(back), d, &st);
        if (cr == 0) {  // 与 float 哈希一致（object.cpp pyl_hash T_DOUBLE 分支同式）
          double dd = dv;
          if (dd == 0.0) dd = 0.0;
          if (fabs(dd) < 4e18 && dd == (double)(int64_t)dd)
            return dec_mix64((uint64_t)(int64_t)dd);
          return dec_mix64(__builtin_bit_cast(uint64_t, dd) & ~0x8000000000000000ull);
        }
      }
    }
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

// ---------------- str / repr / 真值 / 强转 ----------------
std::string dec_sci_str_ctx(VM& vm, mpd_t* d, bool eng) {
  DecCtx* c = dec_ctx_current(vm);
  char* s = eng ? mpd_to_eng(d, c->capitals) : mpd_to_sci(d, c->capitals);
  if (!s) pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
  std::string r(s);
  mpd_free(s);
  // capitals=0 时 mpd 连指数 e 一并小写——CPython 指数恒 'E'（对拍）：回大写
  if (!c->capitals) {
    for (size_t i = 1; i + 1 < r.size(); i++)
      if (r[i] == 'e' && (r[i + 1] == '+' || r[i + 1] == '-' ||
                          (r[i + 1] >= '0' && r[i + 1] <= '9')))
        r[i] = 'E';
  }
  return r;
}

Str* dec_to_str(VM& vm, Decimal* dec) {
  std::string s = dec_sci_str_ctx(vm, dec_ptr(v_ptrv(dec)), false);
  return pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
}

Str* dec_to_repr(VM& vm, Decimal* dec) {
  Str* inner = dec_to_str(vm, dec);
  std::string s = "Decimal('" + std::string(inner->data, inner->len) + "')";
  return pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
}

bool dec_truthy(Decimal* dec) {  // notneedpin
  mpd_t* d = dec_ptr(v_ptrv(dec));
  if (mpd_isspecial(d)) return true;  // NaN/Inf 为真（对拍）
  return !mpd_iszero(d);
}

Value dec_to_int(VM& vm, Decimal* dec) {
  mpd_t* d = dec_ptr(v_ptrv(dec));
  if (mpd_isnan(d)) {
    dec_signal_check(vm, nullptr, MPD_Invalid_operation);
    pyl_error(vm, EXC_VALUE, "cannot convert NaN to integer");
  }
  if (mpd_isinfinite(d))
    pyl_error(vm, EXC_OVERFLOW, "cannot convert Infinity to integer");
  char* scis = mpd_to_sci(d, 1);
  if (!scis) pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
  DecParsed p = dec_parse_sci(scis);
  mpd_free(scis);
  BigInt* b = dec_bi_from_parsed(vm, p, false);  // 截断向零（CPython int() 语义）
  return bi_canonical(vm, b);
}

double dec_to_double(VM& vm, Decimal* dec) {  // notneedpin
  mpd_t* d = dec_ptr(v_ptrv(dec));
  if (mpd_isnan(d)) return std::numeric_limits<double>::quiet_NaN();
  if (mpd_isinfinite(d)) return mpd_sign(d) ? -HUGE_VAL : HUGE_VAL;
  char* scis = mpd_to_sci(d, 1);
  if (!scis) pyl_error(vm, EXC_MEMORY, "decimal: out of memory");
  DecParsed p = dec_parse_sci(scis);
  mpd_free(scis);
  // 整数部分超过 double 范围（≥ 310 位）：直接 ±inf（CPython 同），不去构造巨整数
  //（巨指数的整数展开有百万位上限，见 dec_bi_from_parsed；2026-11-25，审核报告"致命 17"）
  {
    int64_t int_digits = p.exp10 >= 0 ? p.exp10 + (int64_t)p.digits.size()
                                      : std::max<int64_t>(0, (int64_t)p.digits.size() + p.exp10);
    if (int_digits > 309) return p.neg ? -HUGE_VAL : HUGE_VAL;
  }
  if (p.exp10 >= 0) {
    BigInt* b = dec_bi_from_parsed(vm, p, false);
    return bi_to_double(vm, b);
  }
  // num / 10^k（双精度近似；>309 位先剥尾位防 bi_to_double 溢出报错）
  int64_t k = -p.exp10;
  std::string digs = p.digits;
  while (digs.size() > 330 && k > 0) { digs.pop_back(); k--; }
  DecParsed q = p;
  q.digits = digs;
  q.exp10 = -k;
  BigInt* num = dec_bi_from_parsed(vm, q, true);
  double dn = bi_to_double(vm, num);
  double dd = k <= 308 ? pow(10.0, (double)k) : HUGE_VAL;
  double r = (dd == HUGE_VAL) ? (dn / HUGE_VAL) : dn / dd;  // → 0.0（下溢语义）
  return p.neg ? -r : r;
}

// ---------------- 一元 / abs ----------------
Value dec_unary(VM& vm, Op op, Value a) {
  if (!v_is_decimal(a))
    pyl_error(vm, EXC_TYPE, "bad operand type for unary -: 'decimal.Decimal'");

  DecCtx* c = dec_ctx_current(vm);
  mpd_context_t mc = dec_mpdctx(c);
  mpd_t* r = dec_mpd_new_checked(vm);
  uint32_t status = 0;
  if (op == OP_SUB) mpd_qcopy_negate(r, dec_ptr(a), &status);  // 符号翻转（不舍入）
  else if (op == OP_ADD) mpd_qplus(r, dec_ptr(a), &mc, &status);  // +d 施 context 舍入
  else {
    mpd_del(r);
    pyl_error(vm, EXC_TYPE, "bad operand type for unary operator");
  }
  Value rv = dec_wrap(vm, r);
  PinGuard pr(vm, rv);  // 产物过信号检查（信号可抛、可重入）
  dec_signal_check(vm, c, status);
  return rv;
}

Value dec_abs(VM& vm, Value a) {
  DecCtx* c = dec_ctx_current(vm);
  mpd_context_t mc = dec_mpdctx(c);
  mpd_t* r = dec_mpd_new_checked(vm);
  uint32_t status = 0;
  mpd_qabs(r, dec_ptr(a), &mc, &status);
  Value rv = dec_wrap(vm, r);
  PinGuard pr(vm, rv);  // 产物过信号检查（信号可抛、可重入）
  dec_signal_check(vm, c, status);
  return rv;
}

}  // namespace pyl

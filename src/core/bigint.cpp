// bigint.cpp — 任意精度整数（v0.5，D8 "bignum 列远期" 落地）。
// 表示：base 10^9 小端肢（uint32_t）+ 独立符号位；规范化（无前导零肢，零 = len 0）。
// 选 base 10^9：十进制 I/O（字面量/str）免进制转换，且全部中间积 < 10^18
// 落在 uint64（含 Knuth D 除法的 qhat 估计与两肢检验）。
// 不变量：|v| 在 i64 界内的整数永不以 BigInt 存在（bi_canonical 统一降级为
// int48/Int64）→ 三种整数表示取值域互斥（eq/比较/哈希据此简化）。
// 乘法 O(n²) 教科书（Karatsuba 列远期）。纯 C 路径无 GC 安全点 → 借用指针全程有效。

#include "../pyl.h"

namespace pyl {

namespace {

constexpr uint32_t BI_BASE = 1000000000u;  // 10^9

BigInt* bi_alloc(VM& vm, uint32_t len, bool neg) {
  BigInt* b = (BigInt*)gc_alloc(vm, T_BIGINT, sizeof(BigInt) + len * sizeof(uint32_t));
  b->len = len;
  b->neg = neg;
  return b;
}

void bi_trim(BigInt* b) {
  while (b->len && b->limbs[b->len - 1] == 0) b->len--;
  if (b->len == 0) b->neg = 0;
}

bool bi_is_zero(const BigInt* b) { return b->len == 0; }

// 有符号 i64 取值（fits 才 true）
bool bi_as_i64_signed(const BigInt* b, int64_t* out) {
  if (b->len == 0) { *out = 0; return true; }
  if (b->len == 1) {
    *out = b->neg ? -(int64_t)b->limbs[0] : (int64_t)b->limbs[0];
    return true;
  }
  if (b->len == 2) {
    uint64_t m = (uint64_t)b->limbs[0] + (uint64_t)b->limbs[1] * BI_BASE;
    if (m <= (uint64_t)INT64_MAX) {
      *out = b->neg ? -(int64_t)m : (int64_t)m;
      return true;
    }
    if (b->neg && m == (uint64_t)INT64_MAX + 1) {
      *out = INT64_MIN;
      return true;
    }
  }
  return false;
}

// 幅度比较（len 大者大；等长自高位逐肢）
int ucmp(const BigInt* a, const BigInt* b) {
  if (a->len != b->len) return a->len < b->len ? -1 : 1;
  for (uint32_t i = a->len; i-- > 0;)
    if (a->limbs[i] != b->limbs[i]) return a->limbs[i] < b->limbs[i] ? -1 : 1;
  return 0;
}

BigInt* uadd(VM& vm, const BigInt* a, const BigInt* b) {
  const BigInt* hi = a->len >= b->len ? a : b;
  const BigInt* lo = hi == a ? b : a;
  BigInt* r = bi_alloc(vm, hi->len + 1, false);
  uint32_t carry = 0;
  for (uint32_t i = 0; i < lo->len; i++) {
    uint32_t s = hi->limbs[i] + lo->limbs[i] + carry;
    carry = s >= BI_BASE;
    r->limbs[i] = carry ? s - BI_BASE : s;
  }
  for (uint32_t i = lo->len; i < hi->len; i++) {
    uint32_t s = hi->limbs[i] + carry;
    carry = s >= BI_BASE;
    r->limbs[i] = carry ? s - BI_BASE : s;
  }
  r->limbs[hi->len] = carry;
  bi_trim(r);
  return r;
}

// a - b（幅度，要求 |a| ≥ |b|）
BigInt* usub(VM& vm, const BigInt* a, const BigInt* b) {
  BigInt* r = bi_alloc(vm, a->len, false);
  int32_t borrow = 0;
  for (uint32_t i = 0; i < a->len; i++) {
    int64_t d = (int64_t)a->limbs[i] - (i < b->len ? b->limbs[i] : 0) - borrow;
    borrow = d < 0;
    r->limbs[i] = (uint32_t)(borrow ? d + BI_BASE : d);
  }
  bi_trim(r);
  return r;
}

BigInt* umul(VM& vm, const BigInt* a, const BigInt* b) {
  BigInt* r = bi_alloc(vm, a->len + b->len, false);
  memset(r->limbs, 0, (size_t)(a->len + b->len) * sizeof(uint32_t));  // gc_alloc 不清零（契约）
  for (uint32_t i = 0; i < a->len; i++) {
    if (!a->limbs[i]) continue;
    uint64_t ai = a->limbs[i], carry = 0;
    for (uint32_t j = 0; j < b->len; j++) {
      // 每步 ≤ (10^9-1) + (10^9-1)² + 进位 < 2^63
      uint64_t cur = r->limbs[i + j] + ai * b->limbs[j] + carry;
      r->limbs[i + j] = (uint32_t)(cur % BI_BASE);
      carry = cur / BI_BASE;
    }
    uint32_t k = i + b->len;
    while (carry) {
      uint64_t cur = r->limbs[k] + carry;
      r->limbs[k] = (uint32_t)(cur % BI_BASE);
      carry = cur / BI_BASE;
      k++;
    }
  }
  bi_trim(r);
  return r;
}

// 幅度 × 小整数（m < 10^9）。keep_extra：为除法规范化保留顶肢（不 trim，
// 使 limbs[len-1+1] 位置仍属已写域）
BigInt* umul_small(VM& vm, const BigInt* a, uint32_t m, bool keep_extra) {
  BigInt* r = bi_alloc(vm, a->len + 1, false);
  uint64_t carry = 0;
  for (uint32_t i = 0; i < a->len; i++) {
    uint64_t cur = (uint64_t)a->limbs[i] * m + carry;
    r->limbs[i] = (uint32_t)(cur % BI_BASE);
    carry = cur / BI_BASE;
  }
  r->limbs[a->len] = (uint32_t)carry;
  if (!keep_extra) bi_trim(r);
  else r->len = a->len + 1;  // 顶肢可为 0（除法主循环要读它）
  return r;
}

// 幅度除法（Knuth D，base 10^9；qhat 估计与两肢检验中间量 < 10^18 落 uint64）
void udivmod(VM& vm, const BigInt* a, const BigInt* b, BigInt** q_out, BigInt** r_out) {
  int c = ucmp(a, b);
  if (c < 0) {
    *q_out = bi_alloc(vm, 0, false);
    BigInt* r = bi_alloc(vm, a->len, false);
    memcpy(r->limbs, a->limbs, a->len * sizeof(uint32_t));
    *r_out = r;
    return;
  }
  if (c == 0) {
    BigInt* q = bi_alloc(vm, 1, false);
    q->limbs[0] = 1;
    *q_out = q;
    *r_out = bi_alloc(vm, 0, false);
    return;
  }
  if (b->len == 1) {  // 单肢除数：逐肢短除
    uint32_t d = b->limbs[0];
    BigInt* q = bi_alloc(vm, a->len, false);
    uint64_t rem = 0;
    for (uint32_t i = a->len; i-- > 0;) {
      uint64_t cur = rem * BI_BASE + a->limbs[i];
      q->limbs[i] = (uint32_t)(cur / d);
      rem = cur % d;
    }
    bi_trim(q);
    BigInt* r = bi_alloc(vm, 1, false);
    r->limbs[0] = (uint32_t)rem;
    bi_trim(r);
    *q_out = q;
    *r_out = r;
    return;
  }
  uint32_t n = b->len, m = a->len - n;
  // 规范化：顶肢 ×norm ≥ 5×10^8（qhat 两肢检验的前提）
  uint32_t norm = BI_BASE / (b->limbs[n - 1] + 1);
  BigInt* u = umul_small(vm, a, norm, true);   // m+n+1 肢（顶肢可为 0）
  BigInt* v = umul_small(vm, b, norm, false);  // trim 后仍 n 肢（顶肢≥5e8 不失肢）
  BigInt* q = bi_alloc(vm, m + 1, false);
  for (int64_t j = m; j >= 0; j--) {
    uint64_t num = (uint64_t)u->limbs[j + n] * BI_BASE + u->limbs[j + n - 1];
    uint64_t qhat = num / v->limbs[n - 1];
    uint64_t rhat = num % v->limbs[n - 1];
    while (qhat >= BI_BASE ||
           qhat * v->limbs[n - 2] > rhat * BI_BASE + u->limbs[j + n - 2]) {
      qhat--;
      rhat += v->limbs[n - 1];
      if (rhat >= BI_BASE) break;
    }
    // 乘减（borrow 用 int64；p 中间量 < 10^18）
    int64_t borrow = 0;
    uint64_t carry = 0;
    for (uint32_t i = 0; i < n; i++) {
      uint64_t p = qhat * v->limbs[i] + carry;
      carry = p / BI_BASE;
      int64_t t = (int64_t)u->limbs[i + j] - (int64_t)(p % BI_BASE) - borrow;
      borrow = t < 0;
      u->limbs[i + j] = (uint32_t)(borrow ? t + BI_BASE : t);
    }
    int64_t t = (int64_t)u->limbs[j + n] - (int64_t)carry - borrow;
    if (t < 0) {  // qhat 过大：回加除数一次（Knuth 定理：至多一次）
      u->limbs[j + n] = (uint32_t)(t + BI_BASE);
      qhat--;
      uint64_t c2 = 0;
      for (uint32_t i = 0; i < n; i++) {
        uint64_t s = (uint64_t)u->limbs[i + j] + v->limbs[i] + c2;
        u->limbs[i + j] = (uint32_t)(s % BI_BASE);
        c2 = s / BI_BASE;
      }
      u->limbs[j + n] = (u->limbs[j + n] + (uint32_t)c2) % BI_BASE;
    } else {
      u->limbs[j + n] = (uint32_t)t;
    }
    q->limbs[j] = (uint32_t)qhat;
  }
  bi_trim(q);
  // 余数 = u 低 n 肢 ÷ norm（整除；norm ≤ 5×10^8 → 单肢短除）
  uint32_t rn = u->len < n ? u->len : n;
  BigInt* r = bi_alloc(vm, rn, false);
  uint64_t rem = 0;
  for (uint32_t i = rn; i-- > 0;) {
    uint64_t cur = rem * BI_BASE + u->limbs[i];
    r->limbs[i] = (uint32_t)(cur / norm);
    rem = cur % norm;
  }
  bi_trim(r);
  *q_out = q;
  *r_out = r;
}

// 有符号 divmod，Python 地板语义（// 向 -inf 收敛，% 符号随除数）
void signed_divmod(VM& vm, const BigInt* a, const BigInt* b, BigInt** q_out, BigInt** r_out) {
  BigInt *q, *r;
  udivmod(vm, a, b, &q, &r);
  if (!bi_is_zero(r) && (a->neg != b->neg)) {
    BigInt* one = bi_from_i64(vm, 1);
    BigInt* q2 = uadd(vm, q, one);       // |q|+1
    q2->neg = 1;                          // 结果为负（异号）
    BigInt* r2 = usub(vm, b, r);          // |b|-|r|，符号随除数
    r2->neg = b->neg ? 1 : 0;
    *q_out = q2;
    *r_out = r2;
    return;
  }
  q->neg = (a->neg != b->neg) && !bi_is_zero(q) ? 1 : 0;
  r->neg = b->neg && !bi_is_zero(r) ? 1 : 0;
  *q_out = q;
  *r_out = r;
}

}  // namespace

BigInt* bi_of_value(VM& vm, Value v) {
  if (v_is_bigint(v)) return (BigInt*)v_ptr(v);
  int64_t i;
  if (v_as_int64(vm, v, &i)) return bi_from_i64(vm, i);
  pyl_error(vm, EXC_TYPE, "expected int, got '%s'", pyl_type_name(vm, v));
}

BigInt* bi_from_i64(VM& vm, int64_t v) {
  bool neg = v < 0;
  uint64_t m = neg ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;  // INT64_MIN 安全
  if (m == 0) return bi_alloc(vm, 0, false);
  uint32_t buf[3];
  uint32_t n = 0;
  while (m) {
    buf[n++] = (uint32_t)(m % BI_BASE);
    m /= BI_BASE;
  }
  BigInt* b = bi_alloc(vm, n, neg);
  memcpy(b->limbs, buf, n * sizeof(uint32_t));
  return b;
}

BigInt* bi_from_base(VM& vm, int base, const char* digits, uint32_t n) {
  // 逐位 r = r*base + d（乘加均在肢上原位；扩肢重分配）
  BigInt* r = bi_alloc(vm, 2, false);
  r->len = 0;
  for (uint32_t i = 0; i < n; i++) {
    int d;
    char c = digits[i];
    if (c >= '0' && c <= '9') d = c - '0';
    else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
    else if (c == '_') continue;
    else break;
    if (d >= base) break;
    uint64_t carry = d;
    for (uint32_t j = 0; j < r->len; j++) {
      uint64_t cur = (uint64_t)r->limbs[j] * base + carry;
      r->limbs[j] = (uint32_t)(cur % BI_BASE);
      carry = cur / BI_BASE;
    }
    if (carry) {
      BigInt* nr = bi_alloc(vm, r->len + 1, false);
      memcpy(nr->limbs, r->limbs, r->len * sizeof(uint32_t));
      nr->limbs[r->len] = (uint32_t)carry;
      r = nr;
    }
  }
  bi_trim(r);
  return r;
}

BigInt* bi_from_dec(VM& vm, const char* s, uint32_t n, bool* ok) {
  *ok = false;
  uint32_t i = 0;
  bool neg = false;
  if (n > 0 && (s[0] == '+' || s[0] == '-')) { neg = s[0] == '-'; i = 1; }
  if (i >= n) return bi_alloc(vm, 0, false);
  for (uint32_t k = i; k < n; k++)
    if ((s[k] < '0' || s[k] > '9') && s[k] != '_') return bi_alloc(vm, 0, false);
  *ok = true;
  BigInt* b = bi_from_base(vm, 10, s + i, n - i);
  if (neg && !bi_is_zero(b)) b->neg = 1;
  return b;
}

Str* bi_to_str(VM& vm, BigInt* b) {
  if (b->len == 0) return pyl_str_c(vm, "0");
  char tmp[16];
  int w = snprintf(tmp, sizeof(tmp), "%u", b->limbs[b->len - 1]);
  StrBuf sb;
  sb.init();
  if (b->neg) sb.putc1(vm, '-');
  sb.put(vm, tmp, (uint32_t)w);
  for (uint32_t i = b->len - 1; i-- > 0;) {
    char limb[16];
    snprintf(limb, sizeof(limb), "%09u", b->limbs[i]);
    sb.put(vm, limb, 9);
  }
  return sb.finish(vm, false);
}

double bi_to_double(VM& vm, BigInt* b) {
  double r = 0.0;
  for (uint32_t i = b->len; i-- > 0;) r = r * 1e9 + (double)b->limbs[i];
  if (r == HUGE_VAL || r == -HUGE_VAL)
    pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
  return b->neg ? -r : r;
}

Value bi_canonical(VM& vm, BigInt* b) {
  int64_t v;
  if (bi_as_i64_signed(b, &v)) return pyl_int(vm, v);
  return v_ptrv(b);
}

int bi_cmp_i64(BigInt* b, int64_t v) {
  bool vneg = v < 0;
  uint64_t vmag = vneg ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
  uint32_t vbuf[3];
  uint32_t vlen = 0;
  uint64_t t = vmag;
  while (t) { vbuf[vlen++] = (uint32_t)(t % BI_BASE); t /= BI_BASE; }
  if (b->len == 0 && vlen == 0) return 0;
  if (b->neg != vneg) return b->neg ? -1 : 1;
  int sign = b->neg ? -1 : 1;
  if (b->len != vlen) return (b->len < vlen ? -1 : 1) * sign;
  for (uint32_t i = vlen; i-- > 0;)
    if (b->limbs[i] != vbuf[i]) return (b->limbs[i] < vbuf[i] ? -1 : 1) * sign;
  return 0;
}

Value big_pow_i(VM& vm, int64_t base, int64_t exp) {
  if (exp < 0) pyl_error(vm, EXC_VALUE, "negative exponent");
  BigInt* r = bi_from_i64(vm, 1);
  BigInt* sq = bi_from_i64(vm, base);
  int64_t e = exp;
  while (e > 0) {
    if (e & 1) r = umul(vm, r, sq);
    e >>= 1;
    if (e) sq = umul(vm, sq, sq);
  }
  if (base < 0 && (exp & 1) && r->len) r->neg = 1;  // 负底奇指数 → 负
  return bi_canonical(vm, r);
}

Value big_arith(VM& vm, Op op, BigInt* a, BigInt* b) {
  bool aneg = a->neg, bneg = b->neg;
  switch (op) {
    case OP_ADD: case OP_SUB: {
      bool bsign = op == OP_SUB ? !bneg : bneg;  // 统一按加法处理 ±b
      if (a->len == 0) {
        BigInt* r = bi_alloc(vm, b->len, false);
        memcpy(r->limbs, b->limbs, b->len * sizeof(uint32_t));
        if (bsign && !bi_is_zero(b)) r->neg = 1;
        return bi_canonical(vm, r);
      }
      if (b->len == 0) return bi_canonical(vm, a);
      if (aneg == bsign) {
        BigInt* r = uadd(vm, a, b);
        if (aneg && !bi_is_zero(r)) r->neg = 1;
        return bi_canonical(vm, r);
      }
      int c = ucmp(a, b);
      if (c == 0) return pyl_int(vm, 0);
      if (c > 0) {
        BigInt* r = usub(vm, a, b);
        if (aneg && !bi_is_zero(r)) r->neg = 1;
        return bi_canonical(vm, r);
      }
      BigInt* r = usub(vm, b, a);
      if (bsign && !bi_is_zero(r)) r->neg = 1;
      return bi_canonical(vm, r);
    }
    case OP_MUL: {
      if (bi_is_zero(a) || bi_is_zero(b)) return pyl_int(vm, 0);
      BigInt* r = umul(vm, a, b);
      if (aneg != bneg) r->neg = 1;
      return bi_canonical(vm, r);
    }
    case OP_DIV: {  // / 恒 float
      double da = bi_to_double(vm, a), db = bi_to_double(vm, b);
      if (db == 0.0) pyl_error(vm, EXC_ZERODIV, "division by zero");
      return v_dblv(da / db);
    }
    case OP_IDIV: case OP_MOD: {
      if (bi_is_zero(b)) pyl_error(vm, EXC_ZERODIV, "integer division or modulo by zero");
      BigInt *q, *r;
      signed_divmod(vm, a, b, &q, &r);
      return bi_canonical(vm, op == OP_IDIV ? q : r);
    }
    case OP_POW: {
      int64_t e;
      if (!bi_as_i64_signed(b, &e))
        pyl_error(vm, EXC_OVERFLOW, "exponent too large for big integer power");
      if (e < 0) {
        if (bi_is_zero(a)) pyl_error(vm, EXC_ZERODIV, "zero to a negative power");
        return v_dblv(pow(bi_to_double(vm, a), (double)e));
      }
      int64_t base;
      if (bi_as_i64_signed(a, &base)) return big_pow_i(vm, base, e);
      // bigint 底：重复平方；符号 = 底负且指数奇
      BigInt* result = bi_from_i64(vm, 1);
      BigInt* sq = bi_alloc(vm, a->len, false);
      memcpy(sq->limbs, a->limbs, a->len * sizeof(uint32_t));
      int64_t k = e;
      while (k > 0) {
        if (k & 1) result = umul(vm, result, sq);
        k >>= 1;
        if (k) sq = umul(vm, sq, sq);
      }
      if (a->neg && (e & 1) && !bi_is_zero(result)) result->neg = 1;
      return bi_canonical(vm, result);
    }
    default:
      pyl_error(vm, EXC_TYPE, "unsupported operation for big integers");
  }
}

Value big_shift(VM& vm, BigInt* a, int64_t n, bool left) {
  if (n < 0) pyl_error(vm, EXC_VALUE, "negative shift count");
  if (a->len == 0) return pyl_int(vm, 0);
  if (left) {
    // a << n = a × 2^n（2^n 经幂得到 bigint；O(n²) 乘，v1 够用）
    BigInt* p2 = bi_of_value(vm, big_pow_i(vm, 2, n));
    BigInt* r = umul(vm, a, p2);
    if (a->neg && r->len) r->neg = 1;
    return bi_canonical(vm, r);
  }
  // a >> n = a // 2^n（Python 地板语义：负数右移向 -inf）
  BigInt* p2 = bi_of_value(vm, big_pow_i(vm, 2, n));  // 2^n 小值时 canonical 为 i64
  BigInt *q, *r;
  signed_divmod(vm, a, p2, &q, &r);
  return bi_canonical(vm, q);
}

}  // namespace pyl

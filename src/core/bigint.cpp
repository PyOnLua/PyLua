// bigint.cpp — 任意精度整数（v0.5，D8 "bignum 列远期" 落地）。
// 表示：base 10^9 小端肢（uint32_t）+ 独立符号位；规范化（无前导零肢，零 = len 0）。
// 选 base 10^9：十进制 I/O（字面量/str）免进制转换，且全部中间积 < 10^18
// 落在 uint64（含 Knuth D 除法的 qhat 估计与两肢检验）。
// 不变量：|v| 在 i64 界内的整数永不以 BigInt 存在（bi_canonical 统一降级为
// int48/Int64）→ 三种整数表示取值域互斥（eq/比较/哈希据此简化）。
// 乘法 O(n²) 教科书（Karatsuba 列远期）。纯 C 路径无 GC 安全点 → 借用指针全程有效。

#include "../pyl.h"
#include <vector>
#include <string>

namespace pyl {

namespace {

constexpr uint32_t BI_BASE = 1000000000u;  // 10^9

// 超大幂/左移护栏（v0.11 廉价堵洞）：结果位数估算达此限即入口抛 OverflowError——
// O(n²) 乘法下 2**10**8 量级是小时级假死且紧密循环不可中断；1e8 bit 处 CPython
// （Karatsuba）也要 10s+/百 MB 级，日常对拍（175_bigint）不受影响。Karatsuba 落地后可放宽。
constexpr uint64_t BI_MAX_BITS = 100000000ull;  // 1e8 bit ≈ 12.5MB / 三千万位十进制

uint64_t bi_bitlen(uint64_t x) {  // 位长（入口护栏估算用，每次调用一趟 ≤64 迭代）
  uint64_t n = 0;
  while (x) { n++; x >>= 1; }
  return n;
}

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
    return false;
  }
  if (b->len == 3) {
    // 3 肢：幅度 ∈ [10^18, 10^27)。int64 装得下的那一截（[10^18, 2^63)）同样必须规范化回 int
    //（2026-11-25，核实代理顺带发现、不在审核报告里）：此前只认 2 肢以内，(1 << 62)、
    //(10**19)//2、2**63-1、abs(-(1 << 62)) 这类值留在 BigInt 表示里——与同一数值的 int 表示
    // == 和 hash 都不相等、字典里成两个键、math.gcd / random.randrange 报 TypeError
    //（"三整数表示同值同哈希"的互斥域不变量被打破）。幅度 < 10^9 × 10^18 = 10^27，
    // 128 位累加不回绕
    const unsigned __int128 B2 = (unsigned __int128)BI_BASE * BI_BASE;
    unsigned __int128 m = (unsigned __int128)b->limbs[2] * B2 +
                          (unsigned __int128)b->limbs[1] * BI_BASE + b->limbs[0];
    if (m <= (unsigned __int128)INT64_MAX) {
      *out = b->neg ? -(int64_t)m : (int64_t)m;
      return true;
    }
    if (b->neg && m == (unsigned __int128)INT64_MAX + 1) {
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

// ---- 乘法（v0.11 #19：Karatsuba 分治 + 教科书基线）----
constexpr uint32_t KARA_CUT = 24;  // 阈值（肢）：低于此教科书更快；bench 实测标定

static BigInt* umul_kara(VM& vm, const BigInt* a, const BigInt* b);

BigInt* umul_base(VM& vm, const BigInt* a, const BigInt* b) {  // O(n²) 教科书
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

// x[lo..hi) 肢切片 → 新 BigInt（trim 规范；len 0 即零）
static BigInt* limb_slice(VM& vm, const BigInt* x, uint32_t lo, uint32_t hi) {
  if (lo >= hi) return bi_alloc(vm, 0, false);
  BigInt* r = bi_alloc(vm, hi - lo, false);
  memcpy(r->limbs, x->limbs + lo, (size_t)(hi - lo) * sizeof(uint32_t));
  bi_trim(r);
  return r;
}
// r[off..] += x（进位传播；调用方保证 off+x->len < r->len 且留余量——
// 逐段累加的总和恒 < B^r->len，进位链数学上不越界）
static void add_into(BigInt* r, uint32_t off, const BigInt* x) {
  uint32_t carry = 0, i = 0;
  for (; i < x->len; i++) {
    uint32_t s = r->limbs[off + i] + x->limbs[i] + carry;
    carry = s >= BI_BASE;
    r->limbs[off + i] = carry ? s - BI_BASE : s;
  }
  for (; carry; i++) {
    uint32_t s = r->limbs[off + i] + 1;
    carry = s >= BI_BASE;
    r->limbs[off + i] = carry ? s - BI_BASE : s;
  }
}

// Karatsuba：z = z2·B²ᵐ + (z1−z2−z0)·Bᵐ + z0，三递归半乘。
// z1−z0−z2 = al·bh + ah·bl ≥ 0（数学恒非负 → 两次无符号 usub 安全，无有符号中间量）
static BigInt* umul_kara(VM& vm, const BigInt* a, const BigInt* b) {
  if (a->len < KARA_CUT || b->len < KARA_CUT) return umul_base(vm, a, b);
  uint32_t m = (a->len > b->len ? a->len : b->len) / 2;
  BigInt* al = limb_slice(vm, a, 0, m < a->len ? m : a->len);
  BigInt* ah = limb_slice(vm, a, m < a->len ? m : a->len, a->len);
  BigInt* bl = limb_slice(vm, b, 0, m < b->len ? m : b->len);
  BigInt* bh = limb_slice(vm, b, m < b->len ? m : b->len, b->len);
  BigInt* z0 = umul_kara(vm, al, bl);
  BigInt* z2 = umul_kara(vm, ah, bh);
  BigInt* z1 = umul_kara(vm, uadd(vm, al, ah), uadd(vm, bl, bh));
  z1 = usub(vm, z1, z0);
  z1 = usub(vm, z1, z2);
  BigInt* r = bi_alloc(vm, a->len + b->len, false);
  memset(r->limbs, 0, (size_t)(a->len + b->len) * sizeof(uint32_t));
  add_into(r, 0, z0);
  add_into(r, m, z1);
  add_into(r, 2 * m, z2);
  bi_trim(r);
  return r;
}

BigInt* umul(VM& vm, const BigInt* a, const BigInt* b) {
  if (a->len >= KARA_CUT && b->len >= KARA_CUT) {
    // 原整体 freeze 窗已删（2026-11-24 移除 emergency GC）：分配点不再是 GC 点，裸
    // 局部跨 bi_alloc 无需防护。同型窗（dc_divmod/udivmod/pow/shift/bits/bitwise）一并
    // 删除——其中"窗内分配失败 longjmp 跳过 freeze--、此后 GC 永久关闭"的隐患随之消失
    return umul_kara(vm, a, b);
  }
  return umul_base(vm, a, b);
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
// ---- D&C 分治除法（v0.11 #19 补；Burnikel-Ziegler 同族，O(M(n)·log n)）----
void udivmod(VM& vm, const BigInt* a, const BigInt* b, BigInt** q_out, BigInt** r_out);
// 自证不变式：q_hi = ⌊u_hi/v⌋, r_hi = u_hi mod v；则
//   u = q_hi·v·B^h + (r_hi·B^h + u_lo) ⇒ 商 = q_hi·B^h + ⌊u_mid/v⌋，
//   u_mid = r_hi·B^h + u_lo < 2v·B^h ⇒ q_lo ≤ 2B^h−1（h+1 肢内）。
// 递归：u_hi/u_mid 规模 ~m/2；乘减走 Karatsuba umul。base：m ≤ 2n 一次 Knuth D。
// 递归中间量均为裸局部（原整树 freeze 入口包裹——2026-11-24 删除，分配点不再是 GC 点）。
static void dc_divmod_rec(VM& vm, const BigInt* a, const BigInt* b, BigInt** q_out, BigInt** r_out) {
  uint32_t m = a->len, n = b->len;
  if (m <= 2 * n) {  // base：一次 Knuth D（udivmod 内部自规范化）
    udivmod(vm, a, b, q_out, r_out);
    return;
  }
  uint32_t h = m / 2;               // 低半肢数（保证 m-h ≥ n：m > 2n ⇒ h < m-n）
  BigInt* u_hi = limb_slice(vm, a, h, m);
  BigInt* u_lo = limb_slice(vm, a, 0, h);
  BigInt *q_hi, *r_hi;
  dc_divmod_rec(vm, u_hi, b, &q_hi, &r_hi);
  // u_mid = r_hi·B^h + u_lo（手工拼接，避免一次乘 B^h 的 O(M(n)) 浪费）
  BigInt* u_mid = bi_alloc(vm, h + r_hi->len + 1, false);
  memset(u_mid->limbs, 0, (size_t)(h + r_hi->len + 1) * sizeof(uint32_t));
  memcpy(u_mid->limbs, u_lo->limbs, u_lo->len * sizeof(uint32_t));
  memcpy(u_mid->limbs + h, r_hi->limbs, r_hi->len * sizeof(uint32_t));
  bi_trim(u_mid);
  BigInt *q_lo, *r_lo;
  dc_divmod_rec(vm, u_mid, b, &q_lo, &r_lo);
  // 商 = q_hi·B^h + q_lo（同理手工拼接）
  BigInt* q = bi_alloc(vm, h + q_hi->len + 1, false);
  memset(q->limbs, 0, (size_t)(h + q_hi->len + 1) * sizeof(uint32_t));
  memcpy(q->limbs, q_lo->limbs, q_lo->len * sizeof(uint32_t));
  memcpy(q->limbs + h, q_hi->limbs, q_hi->len * sizeof(uint32_t));
  bi_trim(q);
  *q_out = q;
  *r_out = r_lo;
}

static void dc_divmod(VM& vm, const BigInt* a, const BigInt* b, BigInt** q_out, BigInt** r_out) {
  dc_divmod_rec(vm, a, b, q_out, r_out);
}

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
  if (b->len >= 32 && a->len > 2 * b->len) {  // v0.11：大数走 D&C 分治
    dc_divmod(vm, a, b, q_out, r_out);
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

// 幅收集公共体（i64/u64 两构造器的三肢循环同体）
static BigInt* bi_from_mag(VM& vm, uint64_t m, bool neg) {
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

BigInt* bi_from_i64(VM& vm, int64_t v) {
  bool neg = v < 0;
  uint64_t m = neg ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;  // INT64_MIN 安全
  return bi_from_mag(vm, m, neg);
}

// u64 正域（2026-11-23 ctypes 轮）：>INT64_MAX 时唯一的整数构造通道（宿主内供
// new_int_u64 ABI 槽）；≤INT64_MAX 收敛 bi_from_i64 同径
BigInt* bi_from_u64(VM& vm, uint64_t v) {
  if (v <= (uint64_t)INT64_MAX) return bi_from_i64(vm, (int64_t)v);
  return bi_from_mag(vm, v, false);
}

// u64 正域读回（as_int_u64 ABI 槽内供）：负值/超 [0,2^64) 返回 false
bool bi_as_u64(BigInt* b, uint64_t* out) {
  if (b->neg) return false;
  if (b->len == 0) { *out = 0; return true; }
  if (b->len > 3) return false;  // ≥10^18*10^9 量级上界粗判，下方精确复核
  __uint128_t acc = 0;
  for (uint32_t i = b->len; i-- > 0;) acc = acc * BI_BASE + b->limbs[i];
  if (acc > (__uint128_t)UINT64_MAX) return false;
  *out = (uint64_t)acc;
  return true;
}

// r = r * mult + add 的全肢乘加（原位）：limbs[0..len)，返回越出最高肢的进位。肢 < 10^9 < 2^30、
// mult ≤ 2^32 ⇒ 乘积加进位 < 2^63，64 位内不溢出。mult 为编译期常量时（base=10 的 9 位组）
// 除法/取模被换成乘移——逐位路径对变量 base 是每肢一次 64 位硬件除法
static inline uint64_t bi_muladd_limbs(uint32_t* limbs, uint32_t len, uint64_t mult, uint64_t add) {
  uint64_t carry = add;
  for (uint32_t j = 0; j < len; j++) {
    uint64_t cur = (uint64_t)limbs[j] * mult + carry;
    limbs[j] = (uint32_t)(cur % BI_BASE);
    carry = cur / BI_BASE;
  }
  return carry;
}

BigInt* bi_from_base(VM& vm, int base, const char* digits, uint32_t n) {
  if (base == 10) {
    // 十进制分组（2026-11-28 批次5A-A6；CPython longobject.c long_from_non_binary_base 的
    // convwidth 同型）：9 位一组（10^9−1 < 2^30 < BI_BASE），每组一次全肢乘加 r = r·10^9 + 组值
    // ——全肢遍历次数降到 1/9。原逐位路径 O(n²)：10 万位实测 1.0s（CPython 0.044s）。
    // 肢容量按 n/9+1 预留（n 位十进制数的肢数上界：值 < 10^n < (10^9)^(n/9+1)），不再每进
    // 一肢重分配一次。非法字符/越界数字处停止，规则同逐位路径（调用方已做完整校验）
    const uint32_t cap = n / 9 + 2;
    BigInt* r = bi_alloc(vm, cap, false);
    r->len = 0;
    auto put = [&](uint64_t v) {  // 追加一肢（进位 < mult ≤ 10^9，恒一肢放得下）
      if (r->len < cap) {
        r->limbs[r->len++] = (uint32_t)v;
        return;
      }
      BigInt* nr = bi_alloc(vm, r->len + 1, false);  // 容量外——理论上不可达，防御性扩容
      memcpy(nr->limbs, r->limbs, r->len * sizeof(uint32_t));
      nr->limbs[r->len] = (uint32_t)v;
      r = nr;
    };
    uint64_t chunk = 0;
    uint32_t cd = 0;
    auto flush9 = [&]() {
      uint64_t carry = bi_muladd_limbs(r->limbs, r->len, 1000000000ull, chunk);
      if (carry) put(carry);
      chunk = 0;
      cd = 0;
    };
    for (uint32_t i = 0; i < n; i++) {
      char c = digits[i];
      int d = pyl_hexval(c);
      if (d < 0) {
        if (c == '_') continue;
        break;
      }
      if (d >= 10) break;
      chunk = chunk * 10 + (uint64_t)d;
      if (++cd == 9) flush9();
    }
    if (cd) {  // 末尾不足 9 位的一组
      uint64_t mult = 1;
      for (uint32_t k = 0; k < cd; k++) mult *= 10;
      uint64_t carry = bi_muladd_limbs(r->limbs, r->len, mult, chunk);
      if (carry) put(carry);
    }
    bi_trim(r);
    return r;
  }
  // 其它进制：逐位 r = r*base + d（乘加均在肢上原位；扩肢重分配）
  BigInt* r = bi_alloc(vm, 2, false);
  r->len = 0;
  for (uint32_t i = 0; i < n; i++) {
    char c = digits[i];
    int d = pyl_hexval(c);
    if (d < 0) {
      if (c == '_') continue;
      break;
    }
    if (d >= base) break;
    uint64_t carry = bi_muladd_limbs(r->limbs, r->len, (uint64_t)base, (uint64_t)d);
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
  if (!num_underscores_ok(s, n, 10)) return bi_alloc(vm, 0, false);  // 下划线位置（见 strconv.cpp）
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
  pyl_sb_register(vm, &sb);  // P2（2026-11-23）：put 的 OOM/用户异常窗——longjmp 出口兜底
  if (b->neg) sb.putc1(vm, '-');
  sb.put(vm, tmp, (uint32_t)w);
  for (uint32_t i = b->len - 1; i-- > 0;) {
    char limb[16];
    snprintf(limb, sizeof(limb), "%09u", b->limbs[i]);
    sb.put(vm, limb, 9);
  }
  Str* _sb_r = sb.finish(vm, false);
  pyl_sb_unregister(vm, &sb);
  return _sb_r;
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
  // 护栏：结果位数 ≈ bitlen(|base|)×exp；|base|≤1 恒等不拦（1**10**9 恒 1）。
  // 2**10**7=1e7 bit 合法（77s 慢跑属文档预警），2**10**8 起入口即抛。
  uint64_t m = base < 0 ? -(uint64_t)base : (uint64_t)base;
  if (m > 1 && (uint64_t)exp >= BI_MAX_BITS / bi_bitlen(m))
    pyl_error(vm, EXC_OVERFLOW, "integer power result too large (over 100000000 bits)");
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
      uint64_t bl = 30ull * a->len;  // 结果位数上界估算（每肢 < 2^30）
      if (bl && (uint64_t)e >= BI_MAX_BITS / bl)
        pyl_error(vm, EXC_OVERFLOW, "integer power result too large (over 100000000 bits)");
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

namespace {
// 2^32 肢转换（实现于下方位运算区；右移位截断复用）
std::vector<uint32_t> bi_to_bits(const BigInt* b);
BigInt* bits_to_bi(VM& vm, const std::vector<uint32_t>& v);
// 右移位截断（v0.11）：转 2^32 肢丢低位再转回——省 2^n 幂构造与 Knuth D
//（两段 O(n²) 紧循环 vs 幂 O(M(n)log n)+除法 O(n·m)）；负数地板语义：
// -|a| >> n = -⌈|a|/2^n⌉（丢位非零则无符号商 +1）
BigInt* shift_right_bits(VM& vm, const BigInt* a, uint64_t n) {
  std::vector<uint32_t> bits = bi_to_bits(a);
  uint64_t drop = n >> 5, rem = n & 31;
  bool dropped_nonzero = false;  // 被丢位是否非零（负数地板修正依据）
  for (uint64_t k = 0; k < drop && k < bits.size(); k++)
    if (bits[k]) { dropped_nonzero = true; break; }
  if (drop >= bits.size()) {
    // 全部位被丢：0 / -1（地板）——零幅 BigInt 表达（正 trim 成 0；负幅 1 + neg）
    BigInt* q0 = bi_alloc(vm, 1, false);
    q0->limbs[0] = a->neg ? 1 : 0;
    bi_trim(q0);
    if (a->neg && q0->len) q0->neg = 1;
    return q0;
  }
  bits.erase(bits.begin(), bits.begin() + (ptrdiff_t)drop);  // 丢整肢
  if (rem) {
    // 仅 bits[0] 的低 rem 位是真丢位（其余肢低位经 (32-rem) 左移入下一低位肢）
    if (bits[0] & ((1u << rem) - 1)) dropped_nonzero = true;
    for (uint32_t k = 0; k < bits.size(); k++) {
      uint32_t nx = bits[k] >> rem;
      if (k + 1 < bits.size()) nx |= bits[k + 1] << (32 - rem);
      bits[k] = nx;
    }
  }
  BigInt* q = bits_to_bi(vm, bits);
  if (a->neg) {
    if (dropped_nonzero) {  // -⌈x/2^n⌉ = -((x>>n)+1)
      BigInt* one = bi_from_i64(vm, 1);
      BigInt* adj = uadd(vm, q, one);
      adj->neg = 1;
      return adj;
    }
    q->neg = 1;
  }
  return q;
}
}  // namespace

Value big_shift(VM& vm, BigInt* a, int64_t n, bool left) {
  if (n < 0) pyl_error(vm, EXC_VALUE, "negative shift count");
  if (a->len == 0) return pyl_int(vm, 0);
  if (left) {
    // 护栏：结果位数 ≈ 30*len(a)+n（1 << 10**8 起入口即抛）
    if (30ull * a->len + (uint64_t)n >= BI_MAX_BITS)
      pyl_error(vm, EXC_OVERFLOW, "shift result too large (over 100000000 bits)");
    // a << n = a × 2^n（2^n 经幂得到 bigint；O(n²) 乘，v1 够用）
    BigInt* p2 = bi_of_value(vm, big_pow_i(vm, 2, n));
    BigInt* r = umul(vm, a, p2);
    if (a->neg && r->len) r->neg = 1;
    return bi_canonical(vm, r);
  }
  // 右移巨 n short-circuit：n ≥ 全部位数上界（30/肢）时商恒 0（正）/ -1（负，地板
  // 语义）——不再先算 2^n 再整除（1 >> 10**7 曾为此付 77s 幂价才得 0）
  if ((uint64_t)n >= 30ull * a->len) return pyl_int(vm, a->neg ? -1 : 0);
  // 右移分派（v0.11）：小 n 走幂+Knuth D（除数 2^n 肢数小，O(商×除数) 远优——
  // 1Mbit>>65 实测位截断反慢百倍）；大 n 走 2^32 位截断（转换两段 O(n²) 恒定，
  // Knuth D 随除数线性变差）。阈值 4096 bit ≈ 除数 137 肢交叉点
  if ((uint64_t)n <= 4096) {
    BigInt* p2 = bi_of_value(vm, big_pow_i(vm, 2, n));
    BigInt *q, *r;
    signed_divmod(vm, a, p2, &q, &r);
    return bi_canonical(vm, q);
  }
  BigInt* q = shift_right_bits(vm, a, (uint64_t)n);
  return bi_canonical(vm, q);
}

// ---------------- 位运算（v0.7：& | ^ ~ 与 %x/%o）----------------
// base 10^9 肢无法直接按位运算 → 转 base 2^32 肢计算后转回（转换 O(n²)，可接受）。
// 负数按 Python 无限二补码语义，用恒等式归一到无符号位运算（m = -n-1 ≥ 0）：
//   p&n = p - uand(p, m)   p|n = -(m - uand(m, p) + 1)   p^n = -(uxor(p, m) + 1)
//   n&n = -(uand(ma, mb) + 1)   n|n 同式   n^n = uxor(ma, mb)
namespace {
// 幅度 → base 2^32 小端肢。 limbs 为 base-1e9 小端 → 自高位肢起
// value = value*1e9 + limb（MSB-first 竖式；低位先做会把低位肢推高——曾错）
std::vector<uint32_t> bi_to_bits(const BigInt* b) {
  std::vector<uint32_t> out;
  for (uint32_t i = b->len; i-- > 0;) {
    uint64_t carry = b->limbs[i];
    for (uint32_t j = 0; j < out.size(); j++) {
      uint64_t cur = (uint64_t)out[j] * 1000000000ull + carry;
      out[j] = (uint32_t)(cur & 0xFFFFFFFFull);
      carry = cur >> 32;
    }
    while (carry) {
      out.push_back((uint32_t)(carry & 0xFFFFFFFFull));
      carry >>= 32;
    }
  }
  return out;
}

// base 2^32 小端肢（幅度）→ BigInt：自高位起 value = value*2^32 + limb
// v0.11 修：预分配单次 bi_alloc（原 while(carry) 每进一位全量重分配+拷贝 →
// O(n²) 内存且 freeze 下全部滞留，1Mbit 右移实测 ~2.2GB 爆 OOM；v0.7 小数未暴露）。
// 原 freeze 窗已删（2026-11-24 移除 emergency GC，分配点不再是 GC 点）
BigInt* bits_to_bi(VM& vm, const std::vector<uint32_t>& v) {
  if (v.empty()) return bi_alloc(vm, 0, false);
  // 容量上界：每 10^9 肢容 log2(10^9)≈29.9 bit——分母取 29 才安全（曾误用 30，
  // 6251 肢越界写 23 肢 → 堆损坏静默 abort）
  uint32_t cap = (uint32_t)(v.size() * 32 / 29 + 2);
  BigInt* r = bi_alloc(vm, cap, false);
  uint32_t len = 0;
  for (uint32_t k = (uint32_t)v.size(); k-- > 0;) {  // MSB-first 竖式
    uint64_t carry = v[k];
    for (uint32_t j = 0; j < len; j++) {
      uint64_t cur = (uint64_t)r->limbs[j] * 4294967296ull + carry;
      r->limbs[j] = (uint32_t)(cur % BI_BASE);
      carry = cur / BI_BASE;
    }
    while (carry) {  // 进位只追加高位新肢（[len..cap) 预留，只写不读）
      r->limbs[len++] = (uint32_t)(carry % BI_BASE);
      carry /= BI_BASE;
    }
  }
  r->len = len;  // 截断预留区（bi_alloc 不清零——垃圾尾不读；trim 只看 [0,len)）
  bi_trim(r);
  return r;
}

std::vector<uint32_t> u_bits(const std::vector<uint32_t>& a, const std::vector<uint32_t>& b,
                             int op) {  // 0=and 1=or 2=xor
  size_t n = op == 0 ? (a.size() < b.size() ? a.size() : b.size())
                     : (a.size() > b.size() ? a.size() : b.size());
  std::vector<uint32_t> out(n);
  for (size_t i = 0; i < n; i++) {
    uint32_t x = i < a.size() ? a[i] : 0;
    uint32_t y = i < b.size() ? b[i] : 0;
    out[i] = op == 0 ? (x & y) : op == 1 ? (x | y) : (x ^ y);
  }
  return out;
}
}  // namespace

static Value big_bitwise(VM& vm, Op op, BigInt* a, BigInt* b) {
  // 恒等式辅助：m = -x-1 ≥ 0（前置 x<0，即 |x|-1）
  auto m_of = [&](BigInt* x) {
    BigInt* ax = bi_alloc(vm, x->len, false);
    memcpy(ax->limbs, x->limbs, x->len * sizeof(uint32_t));
    bi_trim(ax);
    return usub(vm, ax, bi_from_i64(vm, 1));  // |x|-1（|x|≥1）
  };
  // -(x)-1 其中 x 为值（big_arith 已 canonical；返回同为值）
  auto neg_dec = [&](Value x) {
    Value s1 = big_arith(vm, OP_ADD, bi_of_value(vm, x), bi_from_i64(vm, 1));
    return big_arith(vm, OP_MUL, bi_of_value(vm, s1), bi_from_i64(vm, -1));
  };
  bool an = a->neg, bn = b->neg;
  BigInt *ma = nullptr, *mb = nullptr;
  if (an) ma = m_of(a);
  if (bn) mb = m_of(b);
  if (!an && !bn) {
    std::vector<uint32_t> res = u_bits(bi_to_bits(a), bi_to_bits(b),
                                       op == OP_BAND ? 0 : op == OP_BOR ? 1 : 2);
    return bi_canonical(vm, bits_to_bi(vm, res));
  }
  if (an && bn) {
    // 实证恒等式（CPython 对拍）：x&y = -(ma|mb)-1；x|y = -(ma&mb)-1；x^y = ma^mb
    //（ma=-x-1, mb=-y-1；由 x&y = ~(~x|~y)、x|y = ~(~x&~y) 推得）
    int sel = op == OP_BAND ? 1 : op == OP_BOR ? 0 : 2;  // AND 用 or-bits、OR 用 and-bits
    std::vector<uint32_t> u = u_bits(bi_to_bits(ma), bi_to_bits(mb), sel);
    if (op == OP_BXOR) return bi_canonical(vm, bits_to_bi(vm, u));
    return neg_dec(bi_canonical(vm, bits_to_bi(vm, u)));  // -(u)-1
  }
  BigInt* pos = an ? b : a;
  BigInt* m = an ? ma : mb;
  std::vector<uint32_t> pb = bi_to_bits(pos);
  std::vector<uint32_t> mbits = bi_to_bits(m);
  if (op == OP_BAND)  // pos & neg = pos - uand(pos, m)
    return big_arith(vm, OP_SUB, pos, bits_to_bi(vm, u_bits(pb, mbits, 0)));
  if (op == OP_BOR)   // pos | neg = -(m - uand(m, pos)) - 1
    return neg_dec(big_arith(vm, OP_SUB, m, bits_to_bi(vm, u_bits(mbits, pb, 0))));
  // pos ^ neg = -(uxor(pos, m)) - 1
  return neg_dec(bi_canonical(vm, bits_to_bi(vm, u_bits(pb, mbits, 2))));
}

// ~bigint = -x-1
Value big_bitwise_op(VM& vm, Op op, BigInt* a, BigInt* b) {  // pyl.h 导出
  return big_bitwise(vm, op, a, b);
}

Value big_bnot(VM& vm, BigInt* a) {
  Value s1 = big_arith(vm, OP_ADD, a, bi_from_i64(vm, 1));
  return big_arith(vm, OP_MUL, bi_of_value(vm, s1), bi_from_i64(vm, -1));
}

// bigint → hex/oct 字符串（无符号部分；符号前缀 '-'; v0.7 供 %x/%o）
Str* bi_to_base_str(VM& vm, BigInt* b, int base) {  // base 16/8/2（%x/%o 与 hex()/oct()/bin()）
  if (b->len == 0) return pyl_str_c(vm, "0");
  const char* HEX = PYL_HEX_LC;
  std::vector<uint32_t> bits = bi_to_bits(b);
  std::string out;
  if (base == 16) {
    bool started = false;
    for (uint32_t i = bits.size(); i-- > 0;) {
      uint32_t w = bits[i];
      for (int s = 28; s >= 0; s -= 4) {
        int d = (w >> s) & 0xF;
        if (!started && !d) continue;  // 顶肢前导零
        started = true;
        out.push_back(HEX[d]);
      }
    }
    if (out.empty()) out.push_back('0');
  } else if (base == 2) {  // bin：位串去前导零
    std::string bits_s;
    for (uint32_t i = bits.size(); i-- > 0;)
      for (int s = 31; s >= 0; s--) bits_s.push_back((bits[i] >> s) & 1 ? '1' : '0');
    size_t first1 = bits_s.find('1');
    out = first1 == std::string::npos ? "0" : bits_s.substr(first1);
  } else {  // oct：3 位一组，从最高有效位起
    // 收集全部位串
    std::string bits_s;
    for (uint32_t i = bits.size(); i-- > 0;)
      for (int s = 31; s >= 0; s--) bits_s.push_back((bits[i] >> s) & 1 ? '1' : '0');
    size_t first1 = bits_s.find('1');
    if (first1 == std::string::npos) return pyl_str_c(vm, "0");
    bits_s = bits_s.substr(first1);
    size_t pad = (3 - bits_s.size() % 3) % 3;
    if (pad) bits_s = std::string(pad, '0') + bits_s;
    for (size_t i = 0; i < bits_s.size(); i += 3)
      out.push_back((char)('0' + ((bits_s[i]-'0')*4 + (bits_s[i+1]-'0')*2 + (bits_s[i+2]-'0'))));
  }
  StrBuf sb;
  sb.init();
  pyl_sb_register(vm, &sb);  // P2（2026-11-23）：put 的 OOM/用户异常窗——longjmp 出口兜底
  if (b->neg) sb.putc1(vm, '-');
  sb.put(vm, out.data(), (uint32_t)out.size());
  Str* _sb_r = sb.finish(vm, false);
  pyl_sb_unregister(vm, &sb);
  return _sb_r;
}

}  // namespace pyl


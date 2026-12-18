// bigint.cpp — 任意精度整数。

#include "../pyl.h"
#include <string>
#include <vector>

namespace pyl {

namespace {

constexpr uint32_t BI_BASE = 1000000000u; // 10^9

// 超大幂/左移护栏：结果位数估算达此限即入口抛 OverflowError——O(n²) 乘法下 2**10**8 量级是小时级假死且紧密循环不可中断
constexpr uint64_t BI_MAX_BITS = 100000000ull; // 1e8 bit ≈ 12.5MB / 三千万位十进制

// 单次进制/位转换的工作量预算（≈肢操作数）。bi_to_bits/bits_to_bi 与非常用进制
// int(str, base) 都是 O(n²) 紧循环，脚本可用超长串/巨大值让单线程 VM 挂起数分钟；
// 超预算直接报 OverflowError（CPython 对 int<->str 亦有默认位数上限）。
constexpr uint64_t BI_CONV_OPS_MAX = 500000000ull;
[[noreturn]] void bi_conv_too_big(VM &vm) {
    pyl_error(vm, EXC_OVERFLOW, "integer conversion too large (work budget exceeded)");
}

uint64_t bi_bitlen(uint64_t x) { // 位长（入口护栏估算用，每次调用一趟 ≤64 迭代）
    uint64_t n = 0;
    while (x) {
        n++;
        x >>= 1;
    }
    return n;
}

BigInt *bi_alloc(VM &vm, uint32_t len, bool neg) {
    BigInt *b = (BigInt *)gc_alloc(vm, T_BIGINT, sizeof(BigInt) + len * sizeof(uint32_t));
    b->len = len;
    b->neg = neg;
    return b;
}

void bi_trim(BigInt *b) {
    while (b->len && b->limbs[b->len - 1] == 0)
        b->len--;
    if (b->len == 0)
        b->neg = 0;
}

bool bi_is_zero(const BigInt *b) { return b->len == 0; }

// 有符号 i64 取值（fits 才 true）
bool bi_as_i64_signed(const BigInt *b, int64_t *out) {
    if (b->len == 0) {
        *out = 0;
        return true;
    }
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
        // 3 肢：幅度 ∈ [10^18, 10^27)。int64 装得下的那一截（[10^18, 2^63)）同样必须规范化回 int：此前只认 2 肢以内，(1
        // << 62)、(10**19)//2、2**63-1、abs(-(1 << 62)) 这类值留在 BigInt 表示里——与同一数值的 int 表示== 和 hash
        // 都不相等、字典里成两个键、math.gcd / random.randrange 报
        // TypeError（"三整数表示同值同哈希"的互斥域不变量被打破）。幅度 < 10^9 × 10^18 = 10^27，128 位累加不回绕
        const unsigned __int128 B2 = (unsigned __int128)BI_BASE * BI_BASE;
        unsigned __int128 m =
            (unsigned __int128)b->limbs[2] * B2 + (unsigned __int128)b->limbs[1] * BI_BASE + b->limbs[0];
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
int ucmp(const BigInt *a, const BigInt *b) {
    if (a->len != b->len)
        return a->len < b->len ? -1 : 1;
    for (uint32_t i = a->len; i-- > 0;)
        if (a->limbs[i] != b->limbs[i])
            return a->limbs[i] < b->limbs[i] ? -1 : 1;
    return 0;
}

BigInt *uadd(VM &vm, const BigInt *a, const BigInt *b) {
    const BigInt *hi = a->len >= b->len ? a : b;
    const BigInt *lo = hi == a ? b : a;
    BigInt *r = bi_alloc(vm, hi->len + 1, false);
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
BigInt *usub(VM &vm, const BigInt *a, const BigInt *b) {
    BigInt *r = bi_alloc(vm, a->len, false);
    int32_t borrow = 0;
    for (uint32_t i = 0; i < a->len; i++) {
        int64_t d = (int64_t)a->limbs[i] - (i < b->len ? b->limbs[i] : 0) - borrow;
        borrow = d < 0;
        r->limbs[i] = (uint32_t)(borrow ? d + BI_BASE : d);
    }
    bi_trim(r);
    return r;
}

// ---- 乘法 ----
constexpr uint32_t KARA_CUT = 24;

static BigInt *umul_kara(VM &vm, const BigInt *a, const BigInt *b);

BigInt *umul_base(VM &vm, const BigInt *a, const BigInt *b) { // O(n²) 教科书
    BigInt *r = bi_alloc(vm, a->len + b->len, false);
    memset(r->limbs, 0, (size_t)(a->len + b->len) * sizeof(uint32_t)); // gc_alloc 不清零（契约）
    for (uint32_t i = 0; i < a->len; i++) {
        if (!a->limbs[i])
            continue;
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
static BigInt *limb_slice(VM &vm, const BigInt *x, uint32_t lo, uint32_t hi) {
    if (lo >= hi)
        return bi_alloc(vm, 0, false);
    BigInt *r = bi_alloc(vm, hi - lo, false);
    memcpy(r->limbs, x->limbs + lo, (size_t)(hi - lo) * sizeof(uint32_t));
    bi_trim(r);
    return r;
}
// r[off..] += x（进位传播；调用方保证 off+x->len < r->len 且留余量——逐段累加的总和恒 < B^r->len，进位链数学上不越界）
static void add_into(BigInt *r, uint32_t off, const BigInt *x) {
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
static BigInt *umul_kara(VM &vm, const BigInt *a, const BigInt *b) {
    if (a->len < KARA_CUT || b->len < KARA_CUT)
        return umul_base(vm, a, b);
    uint32_t m = (a->len > b->len ? a->len : b->len) / 2;
    BigInt *al = limb_slice(vm, a, 0, m < a->len ? m : a->len);
    BigInt *ah = limb_slice(vm, a, m < a->len ? m : a->len, a->len);
    BigInt *bl = limb_slice(vm, b, 0, m < b->len ? m : b->len);
    BigInt *bh = limb_slice(vm, b, m < b->len ? m : b->len, b->len);
    BigInt *z0 = umul_kara(vm, al, bl);
    BigInt *z2 = umul_kara(vm, ah, bh);
    BigInt *z1 = umul_kara(vm, uadd(vm, al, ah), uadd(vm, bl, bh));
    z1 = usub(vm, z1, z0);
    z1 = usub(vm, z1, z2);
    BigInt *r = bi_alloc(vm, a->len + b->len, false);
    memset(r->limbs, 0, (size_t)(a->len + b->len) * sizeof(uint32_t));
    add_into(r, 0, z0);
    add_into(r, m, z1);
    add_into(r, 2 * m, z2);
    bi_trim(r);
    return r;
}

BigInt *umul(VM &vm, const BigInt *a, const BigInt *b) {
    if (a->len >= KARA_CUT && b->len >= KARA_CUT) {
        // 原整体 freeze 窗已删：分配点不再是 GC 点，裸局部跨 bi_alloc 无需防护。
        return umul_kara(vm, a, b);
    }
    return umul_base(vm, a, b);
}

// 幅度 × 小整数（m < 10^9）。
BigInt *umul_small(VM &vm, const BigInt *a, uint32_t m, bool keep_extra) {
    BigInt *r = bi_alloc(vm, a->len + 1, false);
    uint64_t carry = 0;
    for (uint32_t i = 0; i < a->len; i++) {
        uint64_t cur = (uint64_t)a->limbs[i] * m + carry;
        r->limbs[i] = (uint32_t)(cur % BI_BASE);
        carry = cur / BI_BASE;
    }
    r->limbs[a->len] = (uint32_t)carry;
    if (!keep_extra)
        bi_trim(r);
    else
        r->len = a->len + 1; // 顶肢可为 0（除法主循环要读它）
    return r;
}

// 幅度除法（Knuth D，base 10^9；qhat 估计与两肢检验中间量 < 10^18 落 uint64）
// ---- D&C 分治除法 ----
void udivmod(VM &vm, const BigInt *a, const BigInt *b, BigInt **q_out, BigInt **r_out);
// 自证不变式：q_hi = ⌊u_hi/v⌋, r_hi = u_hi mod v
static void dc_divmod_rec(VM &vm, const BigInt *a, const BigInt *b, BigInt **q_out, BigInt **r_out) {
    uint32_t m = a->len, n = b->len;
    if (m <= 2 * n) { // base：一次 Knuth D（udivmod 内部自规范化）
        udivmod(vm, a, b, q_out, r_out);
        return;
    }
    uint32_t h = m / 2; // 低半肢数（保证 m-h ≥ n：m > 2n ⇒ h < m-n）
    BigInt *u_hi = limb_slice(vm, a, h, m);
    BigInt *u_lo = limb_slice(vm, a, 0, h);
    BigInt *q_hi, *r_hi;
    dc_divmod_rec(vm, u_hi, b, &q_hi, &r_hi);
    // u_mid = r_hi·B^h + u_lo（手工拼接，避免一次乘 B^h 的 O(M(n)) 浪费）
    BigInt *u_mid = bi_alloc(vm, h + r_hi->len + 1, false);
    memset(u_mid->limbs, 0, (size_t)(h + r_hi->len + 1) * sizeof(uint32_t));
    memcpy(u_mid->limbs, u_lo->limbs, u_lo->len * sizeof(uint32_t));
    memcpy(u_mid->limbs + h, r_hi->limbs, r_hi->len * sizeof(uint32_t));
    bi_trim(u_mid);
    BigInt *q_lo, *r_lo;
    dc_divmod_rec(vm, u_mid, b, &q_lo, &r_lo);
    // 商 = q_hi·B^h + q_lo（同理手工拼接）
    BigInt *q = bi_alloc(vm, h + q_hi->len + 1, false);
    memset(q->limbs, 0, (size_t)(h + q_hi->len + 1) * sizeof(uint32_t));
    memcpy(q->limbs, q_lo->limbs, q_lo->len * sizeof(uint32_t));
    memcpy(q->limbs + h, q_hi->limbs, q_hi->len * sizeof(uint32_t));
    bi_trim(q);
    *q_out = q;
    *r_out = r_lo;
}

static void dc_divmod(VM &vm, const BigInt *a, const BigInt *b, BigInt **q_out, BigInt **r_out) {
    dc_divmod_rec(vm, a, b, q_out, r_out);
}

void udivmod(VM &vm, const BigInt *a, const BigInt *b, BigInt **q_out, BigInt **r_out) {
    int c = ucmp(a, b);
    if (c < 0) {
        *q_out = bi_alloc(vm, 0, false);
        BigInt *r = bi_alloc(vm, a->len, false);
        memcpy(r->limbs, a->limbs, a->len * sizeof(uint32_t));
        *r_out = r;
        return;
    }
    if (c == 0) {
        BigInt *q = bi_alloc(vm, 1, false);
        q->limbs[0] = 1;
        *q_out = q;
        *r_out = bi_alloc(vm, 0, false);
        return;
    }
    if (b->len == 1) { // 单肢除数：逐肢短除
        uint32_t d = b->limbs[0];
        BigInt *q = bi_alloc(vm, a->len, false);
        uint64_t rem = 0;
        for (uint32_t i = a->len; i-- > 0;) {
            uint64_t cur = rem * BI_BASE + a->limbs[i];
            q->limbs[i] = (uint32_t)(cur / d);
            rem = cur % d;
        }
        bi_trim(q);
        BigInt *r = bi_alloc(vm, 1, false);
        r->limbs[0] = (uint32_t)rem;
        bi_trim(r);
        *q_out = q;
        *r_out = r;
        return;
    }
    if (b->len >= 32 && a->len > 2 * b->len) {
        dc_divmod(vm, a, b, q_out, r_out);
        return;
    }
    uint32_t n = b->len, m = a->len - n;
    // 规范化：顶肢 ×norm ≥ 5×10^8（qhat 两肢检验的前提）
    uint32_t norm = BI_BASE / (b->limbs[n - 1] + 1);
    BigInt *u = umul_small(vm, a, norm, true);  // m+n+1 肢（顶肢可为 0）
    BigInt *v = umul_small(vm, b, norm, false); // trim 后仍 n 肢（顶肢≥5e8 不失肢）
    BigInt *q = bi_alloc(vm, m + 1, false);
    for (int64_t j = m; j >= 0; j--) {
        uint64_t num = (uint64_t)u->limbs[j + n] * BI_BASE + u->limbs[j + n - 1];
        uint64_t qhat = num / v->limbs[n - 1];
        uint64_t rhat = num % v->limbs[n - 1];
        while (qhat >= BI_BASE || qhat * v->limbs[n - 2] > rhat * BI_BASE + u->limbs[j + n - 2]) {
            qhat--;
            rhat += v->limbs[n - 1];
            if (rhat >= BI_BASE)
                break;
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
        if (t < 0) { // qhat 过大：回加除数一次（Knuth 定理：至多一次）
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
    BigInt *r = bi_alloc(vm, rn, false);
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
void signed_divmod(VM &vm, const BigInt *a, const BigInt *b, BigInt **q_out, BigInt **r_out) {
    BigInt *q, *r;
    udivmod(vm, a, b, &q, &r);
    if (!bi_is_zero(r) && (a->neg != b->neg)) {
        BigInt *one = bi_from_i64(vm, 1);
        BigInt *q2 = uadd(vm, q, one); // |q|+1
        q2->neg = 1;                   // 结果为负（异号）
        BigInt *r2 = usub(vm, b, r);   // |b|-|r|，符号随除数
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

} // namespace

BigInt *bi_of_value(VM &vm, Value v) {
    if (v_is_bigint(v))
        return (BigInt *)v_ptr(v);
    int64_t i;
    if (v_as_int64(vm, v, &i))
        return bi_from_i64(vm, i);
    pyl_error(vm, EXC_TYPE, "expected int, got '%s'", pyl_type_name(vm, v));
}

// 幅收集公共体（i64/u64 两构造器的三肢循环同体）
static BigInt *bi_from_mag(VM &vm, uint64_t m, bool neg) {
    if (m == 0)
        return bi_alloc(vm, 0, false);
    uint32_t buf[3];
    uint32_t n = 0;
    while (m) {
        buf[n++] = (uint32_t)(m % BI_BASE);
        m /= BI_BASE;
    }
    BigInt *b = bi_alloc(vm, n, neg);
    memcpy(b->limbs, buf, n * sizeof(uint32_t));
    return b;
}

BigInt *bi_from_i64(VM &vm, int64_t v) {
    bool neg = v < 0;
    uint64_t m = neg ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v; // INT64_MIN 安全
    return bi_from_mag(vm, m, neg);
}

// u64 正域：>INT64_MAX 时唯一的整数构造通道（宿主内供new_int_u64 ABI 槽）
BigInt *bi_from_u64(VM &vm, uint64_t v) {
    if (v <= (uint64_t)INT64_MAX)
        return bi_from_i64(vm, (int64_t)v);
    return bi_from_mag(vm, v, false);
}

// u64 正域读回（as_int_u64 ABI 槽内供）：负值/超 [0,2^64) 返回 false
bool bi_as_u64(BigInt *b, uint64_t *out) {
    if (b->neg)
        return false;
    if (b->len == 0) {
        *out = 0;
        return true;
    }
    if (b->len > 3)
        return false; // ≥10^18*10^9 量级上界粗判，下方精确复核
    __uint128_t acc = 0;
    for (uint32_t i = b->len; i-- > 0;)
        acc = acc * BI_BASE + b->limbs[i];
    if (acc > (__uint128_t)UINT64_MAX)
        return false;
    *out = (uint64_t)acc;
    return true;
}

// ---------------- 字节序转换（int.to_bytes / int.from_bytes 底座） ----------------
// |b| 的最小大端字节串（零 → 空）。按 256 反复整除十进肢；每趟 O(len)。
// 1e9 < 2^30：每肢最多 4 字节，reserve 按 4*len 估上界。
Bytes *bi_mag_bytes(VM &vm, BigInt *b) {
    if (b->len == 0)
        return pyl_new_bytes(vm, nullptr, 0);
    // 输出约 4*len 字节，每字节遍历全部肢体 → O(len²)；超预算直接报 OverflowError（M12）
    if ((uint64_t)b->len * (uint64_t)b->len * 4ull > BI_CONV_OPS_MAX)
        bi_conv_too_big(vm);
    std::vector<uint32_t> mag(b->limbs, b->limbs + b->len);
    std::vector<uint8_t> le; // 低位在前，出口反转
    le.reserve((size_t)b->len * 4);
    while (!mag.empty()) {
        uint32_t rem = 0;
        for (uint32_t i = (uint32_t)mag.size(); i-- > 0;) {
            uint64_t cur = (uint64_t)rem * BI_BASE + mag[i];
            mag[i] = (uint32_t)(cur / 256);
            rem = (uint32_t)(cur % 256);
        }
        le.push_back((uint8_t)rem);
        while (!mag.empty() && mag.back() == 0)
            mag.pop_back();
    }
    Bytes *out = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + le.size());
    out->hash = 0;
    out->len = (uint32_t)le.size();
    for (size_t i = 0; i < le.size(); i++)
        ((uint8_t *)out->data)[i] = le[le.size() - 1 - i];
    return out;
}

// 无符号幅度 → BigInt（零 → len 0）。逐字节 b = b*256 + byte，O(n·len)，无大整数乘法依赖。
// 肢容量按 8n/29+2（1e9 的位宽 < 30）留足；不规范化负号（调用方按需置）。
BigInt *bi_from_mag_bytes(VM &vm, const uint8_t *p, uint32_t n, bool little) {
    if (n == 0)
        return bi_alloc(vm, 0, false);
    // H-38：逐字节乘 256 是 O(n²)；超预算直接报错，防超大 bytes 把线程挂死。
    {
        uint64_t limbs = ((uint64_t)n * 8) / 29 + 2;
        if ((uint64_t)n > 1 && (uint64_t)n * limbs / 2 > BI_CONV_OPS_MAX)
            bi_conv_too_big(vm);
    }
    uint64_t cap64 = ((uint64_t)n * 8) / 29 + 2;
    if (cap64 > 0xFFFFFFFFull)
        pyl_error(vm, EXC_OVERFLOW, "int too large");
    uint32_t cap = (uint32_t)cap64;
    BigInt *r = bi_alloc(vm, cap, false);
    uint32_t len = 0;
    for (uint32_t k = 0; k < n; k++) {
        uint32_t byte = p[little ? n - 1 - k : k]; // 统一按大端顺序处理
        uint64_t carry = byte;
        uint32_t j = 0;
        for (; j < len; j++) {
            uint64_t cur = (uint64_t)r->limbs[j] * 256 + carry;
            r->limbs[j] = (uint32_t)(cur % BI_BASE);
            carry = cur / BI_BASE;
        }
        while (carry) { // 单字节乘加至多进一肢
            r->limbs[len++] = (uint32_t)(carry % BI_BASE);
            carry /= BI_BASE;
        }
    }
    r->len = len;
    bi_trim(r);
    return r;
}

// 把 |b| 按大端填进 out[0..length)：先反复整除 256 取低位，再倒序落位（零填零）。
// false = 幅度超过 length 字节（调用方按语义报 OverflowError）。
bool bi_fill_be(VM &vm, BigInt *b, uint8_t *out, uint32_t length) {
    memset(out, 0, length);
    if (b->len == 0)
        return true;
    // H-38：逐字节除法 O(bytes×limbs)；按实际需要处理的字节数做预算（尾零填充提前返回）。
    {
        uint64_t need_bytes = (uint64_t)b->len * 30 / 8 + 1;
        uint64_t loops = length < need_bytes ? (uint64_t)length : need_bytes;
        if (loops * (uint64_t)b->len > BI_CONV_OPS_MAX)
            bi_conv_too_big(vm);
    }
    std::vector<uint32_t> mag(b->limbs, b->limbs + b->len);
    for (uint32_t k = 0; k < length; k++) {
        uint32_t rem = 0;
        for (uint32_t i = (uint32_t)mag.size(); i-- > 0;) {
            uint64_t cur = (uint64_t)rem * BI_BASE + mag[i];
            mag[i] = (uint32_t)(cur / 256);
            rem = (uint32_t)(cur % 256);
        }
        out[length - 1 - k] = (uint8_t)rem;
        while (!mag.empty() && mag.back() == 0)
            mag.pop_back();
        if (mag.empty())
            return true; // 余位保持零
    }
    return mag.empty();
}

// r = r * mult + add 的全肢乘加（原位）
static inline uint64_t bi_muladd_limbs(uint32_t *limbs, uint32_t len, uint64_t mult, uint64_t add) {
    uint64_t carry = add;
    for (uint32_t j = 0; j < len; j++) {
        uint64_t cur = (uint64_t)limbs[j] * mult + carry;
        limbs[j] = (uint32_t)(cur % BI_BASE);
        carry = cur / BI_BASE;
    }
    return carry;
}

// 字面量数字值（0-35）：pyl_hexval 只到 f，base 17..36 需 a-z 全段
static inline int lit_digit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'Z')
        return c - 'A' + 10;
    return -1;
}

BigInt *bi_from_base(VM &vm, int base, const char *digits, uint32_t n) {
    if (base == 10) {
        // BI_BASE == 10^9：十进制从右向左每 9 位直填一肢——O(n)，无需逐组全肢乘加（旧版 O(n²)）
        uint32_t end = 0; // 有效前缀终点（跳过 '_'；非法/超基数字截断）
        for (uint32_t i = 0; i < n; i++) {
            char c = digits[i];
            int d = lit_digit(c);
            if (d < 0) {
                if (c == '_')
                    continue;
                break;
            }
            if (d >= 10)
                break;
            end = i + 1;
        }
        const uint32_t cap = end / 9 + 2;
        BigInt *r = bi_alloc(vm, cap, false);
        uint32_t len = 0, limb = 0, mult = 1, group = 0;
        for (uint32_t i = end; i-- > 0;) {
            char c = digits[i];
            int d = lit_digit(c);
            if (d < 0)
                continue; // '_'（非 '_' 的非法字符已被前缀截断排除）
            limb += (uint32_t)d * mult;
            mult *= 10;
            if (++group == 9) {
                if (len < cap)
                    r->limbs[len++] = limb;
                limb = 0;
                mult = 1;
                group = 0;
            }
        }
        if (group && len < cap)
            r->limbs[len++] = limb;
        r->len = len;
        bi_trim(r);
        return r;
    }
    // 其它进制：逐位 r = r*base + d（乘加均在肢上原位）；按位宽预分配总肢数，扩肢为防御分支
    uint32_t bits = 1;
    while (bits < 31 && ((uint32_t)1 << bits) < (uint32_t)base)
        bits++;
    {
        // 工作量 ≈ n 位 × 平均肢数(m≈n·bits/30)/2；超预算报错而不是让单线程 VM 挂死
        unsigned __int128 work = (unsigned __int128)n * (((unsigned __int128)bits * n) / 30 + 2) / 2;
        if (work > BI_CONV_OPS_MAX)
            bi_conv_too_big(vm);
    }
    uint32_t cap = (uint32_t)(((uint64_t)n * bits) / 30 + 2);
    BigInt *r = bi_alloc(vm, cap, false);
    r->len = 0;
    for (uint32_t i = 0; i < n; i++) {
        char c = digits[i];
        int d = lit_digit(c);
        if (d < 0) {
            if (c == '_')
                continue;
            break;
        }
        if (d >= base)
            break;
        uint64_t carry = bi_muladd_limbs(r->limbs, r->len, (uint64_t)base, (uint64_t)d);
        if (carry) {
            if (r->len < cap) {
                r->limbs[r->len++] = (uint32_t)carry;
            } else {
                uint32_t oldlen = r->len;
                BigInt *nr = bi_alloc(vm, oldlen + 1, false);
                memcpy(nr->limbs, r->limbs, oldlen * sizeof(uint32_t));
                nr->limbs[oldlen] = (uint32_t)carry;
                nr->len = oldlen + 1;
                r = nr;
                cap = r->len;
            }
        }
    }
    bi_trim(r);
    return r;
}

// int(str, base)：完整校验（符号/前后空白/前缀/下划线/非法尾字符），base 0 按前缀推断
BigInt *bi_from_int_literal(VM &vm, const char *s, uint32_t n, int base, bool *ok) {
    *ok = false;
    uint32_t b = 0, e = n;
    auto sp = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v'; };
    while (b < e && sp(s[b]))
        b++;
    while (e > b && sp(s[e - 1]))
        e--;
    bool neg = false, after_prefix = false;
    if (b < e && (s[b] == '+' || s[b] == '-')) {
        neg = s[b] == '-';
        b++;
    }
    if (base == 0) {
        base = 10;
        if (e - b >= 2 && s[b] == '0') {
            char p = (char)(s[b + 1] | 0x20);
            if (p == 'x') {
                base = 16;
                b += 2;
                after_prefix = true;
            } else if (p == 'o') {
                base = 8;
                b += 2;
                after_prefix = true;
            } else if (p == 'b') {
                base = 2;
                b += 2;
                after_prefix = true;
            }
        }
    } else if (base == 16 && e - b >= 2 && s[b] == '0' && (s[b + 1] | 0x20) == 'x') {
        b += 2;
        after_prefix = true;
    } else if (base == 8 && e - b >= 2 && s[b] == '0' && (s[b + 1] | 0x20) == 'o') {
        b += 2;
        after_prefix = true;
    } else if (base == 2 && e - b >= 2 && s[b] == '0' && (s[b + 1] | 0x20) == 'b') {
        b += 2;
        after_prefix = true;
    }
    if (base < 2 || base > 36 || b >= e)
        return nullptr;
    bool any = false, prev_us = false;
    for (uint32_t i = b; i < e; i++) {
        char c = s[i];
        if (c == '_') {
            // PEP 515：前缀后允许一个下划线（0x_ff）；首/尾/连续下划线非法
            if ((!any && !after_prefix) || prev_us || i + 1 >= e)
                return nullptr;
            prev_us = true;
            after_prefix = false;
            continue;
        }
        int d = lit_digit(c);
        if (d < 0 || d >= base)
            return nullptr;
        any = true;
        prev_us = false;
    }
    if (!any)
        return nullptr;
    BigInt *r = bi_from_base(vm, base, s + b, e - b);
    if (neg && r->len)
        r->neg = 1;
    *ok = true;
    return r;
}

BigInt *bi_from_dec(VM &vm, const char *s, uint32_t n, bool *ok) {
    *ok = false;
    uint32_t i = 0;
    bool neg = false;
    if (n > 0 && (s[0] == '+' || s[0] == '-')) {
        neg = s[0] == '-';
        i = 1;
    }
    if (i >= n)
        return bi_alloc(vm, 0, false);
    for (uint32_t k = i; k < n; k++)
        if ((s[k] < '0' || s[k] > '9') && s[k] != '_')
            return bi_alloc(vm, 0, false);
    if (!num_underscores_ok(s, n, 10))
        return bi_alloc(vm, 0, false); // 下划线位置（见 strconv.cpp）
    *ok = true;
    BigInt *b = bi_from_base(vm, 10, s + i, n - i);
    if (neg && !bi_is_zero(b))
        b->neg = 1;
    return b;
}

Str *bi_to_str(VM &vm, BigInt *b) {
    if (b->len == 0)
        return pyl_str_c(vm, "0");
    char tmp[16];
    int w = snprintf(tmp, sizeof(tmp), "%u", b->limbs[b->len - 1]);
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    if (b->neg)
        sb.putc1(vm, '-');
    sb.put(vm, tmp, (uint32_t)w);
    for (uint32_t i = b->len - 1; i-- > 0;) {
        char limb[16];
        snprintf(limb, sizeof(limb), "%09u", b->limbs[i]);
        sb.put(vm, limb, 9);
    }
    return sb.finish(vm, false);
}

double bi_to_double(VM &vm, BigInt *b) {
    double r = 0.0;
    for (uint32_t i = b->len; i-- > 0;)
        r = r * 1e9 + (double)b->limbs[i];
    if (r == HUGE_VAL || r == -HUGE_VAL)
        pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
    return b->neg ? -r : r;
}

Value bi_canonical(VM &vm, BigInt *b) {
    int64_t v;
    if (bi_as_i64_signed(b, &v))
        return pyl_int(vm, v);
    return v_ptrv(b);
}

int bi_cmp_i64(BigInt *b, int64_t v) {
    bool vneg = v < 0;
    uint64_t vmag = vneg ? (uint64_t)(-(v + 1)) + 1 : (uint64_t)v;
    uint32_t vbuf[3];
    uint32_t vlen = 0;
    uint64_t t = vmag;
    while (t) {
        vbuf[vlen++] = (uint32_t)(t % BI_BASE);
        t /= BI_BASE;
    }
    if (b->len == 0 && vlen == 0)
        return 0;
    if (b->neg != vneg)
        return b->neg ? -1 : 1;
    int sign = b->neg ? -1 : 1;
    if (b->len != vlen)
        return (b->len < vlen ? -1 : 1) * sign;
    for (uint32_t i = vlen; i-- > 0;)
        if (b->limbs[i] != vbuf[i])
            return (b->limbs[i] < vbuf[i] ? -1 : 1) * sign;
    return 0;
}

Value big_pow_i(VM &vm, int64_t base, int64_t exp) {
    if (exp < 0)
        pyl_error(vm, EXC_VALUE, "negative exponent");
    if (base == 0)
        return pyl_int(vm, exp == 0 ? 1 : 0);
    if (base == 1)
        return pyl_int(vm, 1);
    if (base == -1)
        return pyl_int(vm, (exp & 1) ? -1 : 1);
    // 护栏：结果位数 ≈ bitlen(|base|)×exp
    uint64_t m = base < 0 ? -(uint64_t)base : (uint64_t)base;
    if (m > 1 && (uint64_t)exp >= BI_MAX_BITS / bi_bitlen(m))
        pyl_error(vm, EXC_OVERFLOW, "integer power result too large (over 100000000 bits)");
    BigInt *r = bi_from_i64(vm, 1);
    BigInt *sq = bi_from_i64(vm, base);
    int64_t e = exp;
    while (e > 0) {
        if (e & 1)
            r = umul(vm, r, sq);
        e >>= 1;
        if (e)
            sq = umul(vm, sq, sq);
    }
    if (base < 0 && (exp & 1) && r->len)
        r->neg = 1; // 负底奇指数 → 负
    return bi_canonical(vm, r);
}

Value big_arith(VM &vm, Op op, BigInt *a, BigInt *b) {
    bool aneg = a->neg, bneg = b->neg;
    switch (op) {
    case OP_ADD:
    case OP_SUB: {
        bool bsign = op == OP_SUB ? !bneg : bneg; // 统一按加法处理 ±b
        if (a->len == 0) {
            BigInt *r = bi_alloc(vm, b->len, false);
            memcpy(r->limbs, b->limbs, b->len * sizeof(uint32_t));
            if (bsign && !bi_is_zero(b))
                r->neg = 1;
            return bi_canonical(vm, r);
        }
        if (b->len == 0)
            return bi_canonical(vm, a);
        if (aneg == bsign) {
            BigInt *r = uadd(vm, a, b);
            if (aneg && !bi_is_zero(r))
                r->neg = 1;
            return bi_canonical(vm, r);
        }
        int c = ucmp(a, b);
        if (c == 0)
            return pyl_int(vm, 0);
        if (c > 0) {
            BigInt *r = usub(vm, a, b);
            if (aneg && !bi_is_zero(r))
                r->neg = 1;
            return bi_canonical(vm, r);
        }
        BigInt *r = usub(vm, b, a);
        if (bsign && !bi_is_zero(r))
            r->neg = 1;
        return bi_canonical(vm, r);
    }
    case OP_MUL: {
        if (bi_is_zero(a) || bi_is_zero(b))
            return pyl_int(vm, 0);
        BigInt *r = umul(vm, a, b);
        if (aneg != bneg)
            r->neg = 1;
        return bi_canonical(vm, r);
    }
    case OP_DIV: { // / 恒 float
        if (bi_is_zero(b))
            pyl_error(vm, EXC_ZERODIV, "division by zero");
        if (a->len <= 30 && b->len <= 30) {
            double da = bi_to_double(vm, a), db = bi_to_double(vm, b);
            if (db == 0.0)
                pyl_error(vm, EXC_ZERODIV, "division by zero");
            return v_dblv(da / db);
        }
        auto top_limbs = [](const BigInt *x, int *shift_limbs) -> double {
            uint32_t take = x->len < 3 ? x->len : 3;
            double m = 0.0;
            for (uint32_t i = 0; i < take; i++)
                m = m * 1e9 + (double)x->limbs[x->len - 1 - i];
            *shift_limbs = (int)(x->len - take);
            return m;
        };
        int sa = 0, sb = 0;
        double ma = top_limbs(a, &sa), mb = top_limbs(b, &sb);
        int diff = sa - sb;
        double r = 0.0;
        if (diff > 36)
            pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
        if (diff >= -37) {
            if (diff >= 9) {
                // diff 单位是 limb（每肢 1e9），须乘 1e9^diff；旧版每轮减 9 只乘一次 1e9，
                // 结果错位 1e72 且漏检溢出（H18）。逐步乘以便每步检测 inf，diff<=36 已有上限。
                r = ma / mb;
                for (int d = 0; d < diff && !std::isinf(r); d++)
                    r *= 1e9;
            } else {
                r = (ma / mb) * pow(1e9, (double)diff);
            }
            if (std::isinf(r))
                pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
        }
        if (a->neg != b->neg && r != 0.0)
            r = -r;
        return v_dblv(r);
    }
    case OP_IDIV:
    case OP_MOD: {
        if (bi_is_zero(b))
            pyl_error(vm, EXC_ZERODIV, "integer division or modulo by zero");
        BigInt *q, *r;
        signed_divmod(vm, a, b, &q, &r);
        return bi_canonical(vm, op == OP_IDIV ? q : r);
    }
    case OP_POW: {
        int64_t base;
        bool a_small = bi_as_i64_signed(a, &base);
        int64_t e;
        if (!bi_as_i64_signed(b, &e)) {
            // 指数超出 int64：特殊底数直接短路；负指数按 CPython 转浮点幂（巨幅下溢 0.0 / ±1→1.0）
            if (b->neg) {
                if (a_small && base == 0)
                    pyl_error(vm, EXC_ZERODIV, "zero to a negative power");
                if (a_small && base == 1)
                    return v_dblv(1.0);
                if (a_small && base == -1) // (-1)**(-odd_bigint) = -1.0（L7）
                    return v_dblv((b->len && (b->limbs[0] & 1)) ? -1.0 : 1.0);
                return v_dblv(0.0);
            }
            if (a_small) {
                if (base == 0)
                    return pyl_int(vm, 0);
                if (base == 1)
                    return pyl_int(vm, 1);
                if (base == -1)
                    return pyl_int(vm, (b->limbs[0] & 1) ? -1 : 1);
            }
            pyl_error(vm, EXC_OVERFLOW, "exponent too large for big integer power");
        }
        if (e < 0) {
            if (bi_is_zero(a))
                pyl_error(vm, EXC_ZERODIV, "zero to a negative power");
            return v_dblv(pow(bi_to_double(vm, a), (double)e));
        }
        if (a_small)
            return big_pow_i(vm, base, e);
        // bigint 底：重复平方；符号 = 底负且指数奇
        uint64_t bl = 30ull * a->len; // 结果位数上界估算（每肢 < 2^30）
        if (bl && (uint64_t)e >= BI_MAX_BITS / bl)
            pyl_error(vm, EXC_OVERFLOW, "integer power result too large (over 100000000 bits)");
        BigInt *result = bi_from_i64(vm, 1);
        BigInt *sq = bi_alloc(vm, a->len, false);
        memcpy(sq->limbs, a->limbs, a->len * sizeof(uint32_t));
        int64_t k = e;
        while (k > 0) {
            if (k & 1)
                result = umul(vm, result, sq);
            k >>= 1;
            if (k)
                sq = umul(vm, sq, sq);
        }
        if (a->neg && (e & 1) && !bi_is_zero(result))
            result->neg = 1;
        return bi_canonical(vm, result);
    }
    default:
        pyl_error(vm, EXC_TYPE, "unsupported operation for big integers");
    }
}

namespace {
// 2^32 肢转换（实现于下方位运算区；右移位截断复用）
std::vector<uint32_t> bi_to_bits(VM &vm, const BigInt *b);
BigInt *bits_to_bi(VM &vm, const std::vector<uint32_t> &v);
// 右移位截断：转 2^32 肢丢低位再转回——省 2^n 幂构造与 Knuth D（两段 O(n²) 紧循环 vs 幂 O(M(n)log n)+除法 O(n·m)）
BigInt *shift_right_bits(VM &vm, const BigInt *a, uint64_t n) {
    std::vector<uint32_t> bits = bi_to_bits(vm, a);
    uint64_t drop = n >> 5, rem = n & 31;
    bool dropped_nonzero = false; // 被丢位是否非零（负数地板修正依据）
    for (uint64_t k = 0; k < drop && k < bits.size(); k++)
        if (bits[k]) {
            dropped_nonzero = true;
            break;
        }
    if (drop >= bits.size()) {
        // 全部位被丢：0 / -1（地板）——零幅 BigInt 表达（正 trim 成 0；负幅 1 + neg）
        BigInt *q0 = bi_alloc(vm, 1, false);
        q0->limbs[0] = a->neg ? 1 : 0;
        bi_trim(q0);
        if (a->neg && q0->len)
            q0->neg = 1;
        return q0;
    }
    bits.erase(bits.begin(), bits.begin() + (ptrdiff_t)drop); // 丢整肢
    if (rem) {
        // 仅 bits[0] 的低 rem 位是真丢位（其余肢低位经 (32-rem) 左移入下一低位肢）
        if (bits[0] & ((1u << rem) - 1))
            dropped_nonzero = true;
        for (uint32_t k = 0; k < bits.size(); k++) {
            uint32_t nx = bits[k] >> rem;
            if (k + 1 < bits.size())
                nx |= bits[k + 1] << (32 - rem);
            bits[k] = nx;
        }
    }
    BigInt *q = bits_to_bi(vm, bits);
    if (a->neg) {
        if (dropped_nonzero) { // -⌈x/2^n⌉ = -((x>>n)+1)
            BigInt *one = bi_from_i64(vm, 1);
            BigInt *adj = uadd(vm, q, one);
            adj->neg = 1;
            return adj;
        }
        q->neg = 1;
    }
    return q;
}
} // namespace

Value big_shift(VM &vm, BigInt *a, int64_t n, bool left) {
    if (n < 0)
        pyl_error(vm, EXC_VALUE, "negative shift count");
    if (a->len == 0)
        return pyl_int(vm, 0);
    if (left) {
        // 护栏：结果位数 ≈ 30*len(a)+n（1 << 10**8 起入口即抛）
        if (30ull * a->len + (uint64_t)n >= BI_MAX_BITS)
            pyl_error(vm, EXC_OVERFLOW, "shift result too large (over 100000000 bits)");
        // a << n = a × 2^n（2^n 经幂得到 bigint；O(n²) 乘，v1 够用）
        BigInt *p2 = bi_of_value(vm, big_pow_i(vm, 2, n));
        BigInt *r = umul(vm, a, p2);
        if (a->neg && r->len)
            r->neg = 1;
        return bi_canonical(vm, r);
    }
    // 右移巨 n short-circuit
    if ((uint64_t)n >= 30ull * a->len)
        return pyl_int(vm, a->neg ? -1 : 0);
    if ((uint64_t)n <= 4096) {
        BigInt *p2 = bi_of_value(vm, big_pow_i(vm, 2, n));
        BigInt *q, *r;
        signed_divmod(vm, a, p2, &q, &r);
        return bi_canonical(vm, q);
    }
    BigInt *q = shift_right_bits(vm, a, (uint64_t)n);
    return bi_canonical(vm, q);
}

// ---------------- 位运算 ----
// base 10^9 肢无法直接按位运算 → 转 base 2^32 肢计算后转回（转换 O(n²)）。
namespace {
// 幅度 → base 2^32 小端肢。
std::vector<uint32_t> bi_to_bits(VM &vm, const BigInt *b) {
    {
        uint64_t n = b->len;
        if (n && (n * n * 30) / 64 > BI_CONV_OPS_MAX)
            bi_conv_too_big(vm);
    }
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

BigInt *bits_to_bi(VM &vm, const std::vector<uint32_t> &v) {
    if (v.empty())
        return bi_alloc(vm, 0, false);
    // 容量上界：每 10^9 肢容 log2(10^9)≈29.9 bit——分母取 29 才安全（曾误用 30，6251 肢越界写 23 肢 → 堆损坏静默 abort）
    uint32_t cap = (uint32_t)(v.size() * 32 / 29 + 2);
    {
        uint64_t n = v.size();
        if (n && (n * n * 32) / 58 > BI_CONV_OPS_MAX)
            bi_conv_too_big(vm);
    }
    BigInt *r = bi_alloc(vm, cap, false);
    uint32_t len = 0;
    for (uint32_t k = (uint32_t)v.size(); k-- > 0;) { // MSB-first 竖式
        uint64_t carry = v[k];
        for (uint32_t j = 0; j < len; j++) {
            uint64_t cur = (uint64_t)r->limbs[j] * 4294967296ull + carry;
            r->limbs[j] = (uint32_t)(cur % BI_BASE);
            carry = cur / BI_BASE;
        }
        while (carry) { // 进位只追加高位新肢（[len..cap) 预留，只写不读）
            r->limbs[len++] = (uint32_t)(carry % BI_BASE);
            carry /= BI_BASE;
        }
    }
    r->len = len; // 截断预留区（bi_alloc 不清零——垃圾尾不读；trim 只看 [0,len)）
    bi_trim(r);
    return r;
}

std::vector<uint32_t> u_bits(const std::vector<uint32_t> &a, const std::vector<uint32_t> &b,
                             int op) { // 0=and 1=or 2=xor
    size_t n = op == 0 ? (a.size() < b.size() ? a.size() : b.size()) : (a.size() > b.size() ? a.size() : b.size());
    std::vector<uint32_t> out(n);
    for (size_t i = 0; i < n; i++) {
        uint32_t x = i < a.size() ? a[i] : 0;
        uint32_t y = i < b.size() ? b[i] : 0;
        out[i] = op == 0 ? (x & y) : op == 1 ? (x | y) : (x ^ y);
    }
    return out;
}
} // namespace

static Value big_bitwise(VM &vm, Op op, BigInt *a, BigInt *b) {
    // 恒等式辅助：m = -x-1 ≥ 0（前置 x<0，即 |x|-1）
    auto m_of = [&](BigInt *x) {
        BigInt *ax = bi_alloc(vm, x->len, false);
        memcpy(ax->limbs, x->limbs, x->len * sizeof(uint32_t));
        bi_trim(ax);
        return usub(vm, ax, bi_from_i64(vm, 1)); // |x|-1（|x|≥1）
    };
    // -(x)-1 其中 x 为值（big_arith 已 canonical；返回同为值）
    auto neg_dec = [&](Value x) {
        Value s1 = big_arith(vm, OP_ADD, bi_of_value(vm, x), bi_from_i64(vm, 1));
        return big_arith(vm, OP_MUL, bi_of_value(vm, s1), bi_from_i64(vm, -1));
    };
    bool an = a->neg, bn = b->neg;
    BigInt *ma = nullptr, *mb = nullptr;
    if (an)
        ma = m_of(a);
    if (bn)
        mb = m_of(b);
    if (!an && !bn) {
        std::vector<uint32_t> res = u_bits(bi_to_bits(vm, a), bi_to_bits(vm, b),
                                           op == OP_BAND  ? 0
                                           : op == OP_BOR ? 1
                                                          : 2);
        return bi_canonical(vm, bits_to_bi(vm, res));
    }
    if (an && bn) {
        // 实证恒等式（CPython 对拍）：x&y = -(ma|mb)-1
        int sel = op == OP_BAND ? 1 : op == OP_BOR ? 0 : 2; // AND 用 or-bits、OR 用 and-bits
        std::vector<uint32_t> u = u_bits(bi_to_bits(vm, ma), bi_to_bits(vm, mb), sel);
        if (op == OP_BXOR)
            return bi_canonical(vm, bits_to_bi(vm, u));
        return neg_dec(bi_canonical(vm, bits_to_bi(vm, u))); // -(u)-1
    }
    BigInt *pos = an ? b : a;
    BigInt *m = an ? ma : mb;
    std::vector<uint32_t> pb = bi_to_bits(vm, pos);
    std::vector<uint32_t> mbits = bi_to_bits(vm, m);
    if (op == OP_BAND) { // pos & neg = pos - uand(pos, m)
        std::vector<uint32_t> u = u_bits(pb, mbits, 0);
        return big_arith(vm, OP_SUB, pos, bits_to_bi(vm, u));
    }
    if (op == OP_BOR) { // pos | neg = -(m - uand(m, pos)) - 1
        std::vector<uint32_t> u = u_bits(mbits, pb, 0);
        return neg_dec(big_arith(vm, OP_SUB, m, bits_to_bi(vm, u)));
    }
    // pos ^ neg = -(uxor(pos, m)) - 1
    std::vector<uint32_t> u = u_bits(pb, mbits, 2);
    return neg_dec(bi_canonical(vm, bits_to_bi(vm, u)));
}

// ~bigint = -x-1
Value big_bitwise_op(VM &vm, Op op, BigInt *a, BigInt *b) { // pyl.h 导出
    return big_bitwise(vm, op, a, b);
}

Value big_bnot(VM &vm, BigInt *a) {
    Value s1 = big_arith(vm, OP_ADD, a, bi_from_i64(vm, 1));
    return big_arith(vm, OP_MUL, bi_of_value(vm, s1), bi_from_i64(vm, -1));
}

// bigint → hex/oct 字符串
Str *bi_to_base_str(VM &vm, BigInt *b, int base) { // base 16/8/2（%x/%o 与 hex/oct/bin）
    if (b->len == 0)
        return pyl_str_c(vm, "0");
    const char *HEX = PYL_HEX_LC;
    std::vector<uint32_t> bits = bi_to_bits(vm, b);
    std::string out;
    if (base == 16) {
        bool started = false;
        for (uint32_t i = bits.size(); i-- > 0;) {
            uint32_t w = bits[i];
            for (int s = 28; s >= 0; s -= 4) {
                int d = (w >> s) & 0xF;
                if (!started && !d)
                    continue; // 顶肢前导零
                started = true;
                out.push_back(HEX[d]);
            }
        }
        if (out.empty())
            out.push_back('0');
    } else if (base == 2) { // bin：位串去前导零
        std::string bits_s;
        for (uint32_t i = bits.size(); i-- > 0;)
            for (int s = 31; s >= 0; s--)
                bits_s.push_back((bits[i] >> s) & 1 ? '1' : '0');
        size_t first1 = bits_s.find('1');
        out = first1 == std::string::npos ? "0" : bits_s.substr(first1);
    } else { // oct：3 位一组，从最高有效位起
        // 收集全部位串
        std::string bits_s;
        for (uint32_t i = bits.size(); i-- > 0;)
            for (int s = 31; s >= 0; s--)
                bits_s.push_back((bits[i] >> s) & 1 ? '1' : '0');
        size_t first1 = bits_s.find('1');
        if (first1 == std::string::npos)
            return pyl_str_c(vm, "0");
        bits_s = bits_s.substr(first1);
        size_t pad = (3 - bits_s.size() % 3) % 3;
        if (pad)
            bits_s = std::string(pad, '0') + bits_s;
        for (size_t i = 0; i < bits_s.size(); i += 3)
            out.push_back((char)('0' + ((bits_s[i] - '0') * 4 + (bits_s[i + 1] - '0') * 2 + (bits_s[i + 2] - '0'))));
    }
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    if (b->neg)
        sb.putc1(vm, '-');
    sb.put(vm, out.data(), (uint32_t)out.size());
    return sb.finish(vm, false);
}

} // namespace pyl

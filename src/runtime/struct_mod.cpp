// perf_kernels.cpp — 高频标准库原生内核（_bisect / _heapq）。
// 脚本前端 stdlib/bisect.pyl、stdlib/heapq.pyl 直接转出这些原生实现，
// 避免 Python 层逐元素循环与函数调用开销；语义与既有脚本实现保持同型。

#include "stdlib_internal.h"
#include "../pyl.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace pyl {

#define PARG(i) (vm.co->vs.slots[ab + (i)])

Value n_bisect_left(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value n_bisect_right(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value n_insort_left(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value n_insort_right(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value n_heapify(VM &vm, uint32_t ab, int nargs, Handle<Dict>);
Value n_heappush(VM &vm, uint32_t ab, int nargs, Handle<Dict>);
Value n_heappop(VM &vm, uint32_t ab, int nargs, Handle<Dict>);
Value n_heappushpop(VM &vm, uint32_t ab, int nargs, Handle<Dict>);
Value n_heapreplace(VM &vm, uint32_t ab, int nargs, Handle<Dict>);
Value n_heapify_max(VM &vm, uint32_t ab, int nargs, Handle<Dict>);
Value n_heappop_max(VM &vm, uint32_t ab, int nargs, Handle<Dict>);
Value n_heapreplace_max(VM &vm, uint32_t ab, int nargs, Handle<Dict>);
Value n_heapq_topn(VM &vm, uint32_t ab, int nargs, Handle<Dict>, bool largest);
Value n_heapq_nlargest_fast(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value n_heapq_nsmallest_fast(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);

// ---------------- struct ----------------
struct StItem {
    char code;
    uint32_t size; // s/p/x: 总宽度；标量：单元字节数
    uint32_t off;
    bool width;
};
struct StFmt {
    bool native = true;
    bool big = false;
    std::vector<StItem> items;
    uint32_t size = 0;
    uint32_t nvalues = 0;
};

static bool st_host_le() {
    uint16_t x = 1;
    return *(const uint8_t *)&x == 1;
}
static uint32_t st_std_size(char c, bool native) {
    switch (c) {
    case 'b': case 'B': case 'c': case '?': return 1;
    case 'h': case 'H': case 'e': return 2;
    case 'i': case 'I': case 'f': return 4;
    case 'l': case 'L':
        if (native) {
#ifdef _WIN32
            return 4;
#else
            return 8;
#endif
        }
        return 4;
    case 'q': case 'Q': case 'd': return 8;
    case 'n': case 'N': case 'P': return 8;
    default: return 0;
    }
}
static bool st_valid_code(char c, bool native, uint32_t *sz) {
    if (c == 's' || c == 'p' || c == 'x') {
        *sz = 1;
        return true;
    }
    if ((c == 'n' || c == 'N' || c == 'P') && !native)
        return false;
    uint32_t s = st_std_size(c, native);
    if (!s)
        return false;
    *sz = s;
    return true;
}
static uint64_t st_align(uint64_t off, uint32_t a) {
    uint64_t r = off % a;
    return r ? off + (a - r) : off;
}
static void st_parse(VM &vm, Value fmtv, StFmt *out) {
    if (!(v_is_ptr(fmtv) && v_ptr(fmtv)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "struct format must be a string");
    Str *fs = (Str *)v_ptr(fmtv);
    const char *f = fs->data;
    uint32_t flen = fs->len;
    out->native = true;
    out->big = !st_host_le();
    out->items.clear();
    out->size = 0;
    out->nvalues = 0;
    uint32_t i = 0;
    if (flen > 0) {
        char m = f[0];
        if (m == '@' || m == '=' || m == '<' || m == '>' || m == '!') {
            i = 1;
            out->native = (m == '@');
            if (m == '@' || m == '=')
                out->big = !st_host_le();
            else
                out->big = (m == '>' || m == '!');
        }
    }
    constexpr uint64_t kMaxStructSize = 0x3FFFFFFFull;
    constexpr uint64_t kMaxStructItems = 1ull << 20;
    uint64_t off = 0;
    while (i < flen) {
        char ch = f[i];
        if (ch == ' ' || ch == '\t') {
            i++;
            continue;
        }
        uint64_t count = 0;
        bool seen = false;
        while (i < flen && f[i] >= '0' && f[i] <= '9') {
            uint64_t digit = (uint64_t)(f[i] - '0');
            if (count > (kMaxStructSize - digit) / 10ull)
                pyl_error(vm, EXC_VALUE, "struct format size overflow");
            count = count * 10ull + digit;
            i++;
            seen = true;
        }
        if (i >= flen)
            pyl_error(vm, EXC_VALUE, "bad struct format");
        char code = f[i++];
        uint32_t unit = 0;
        if (!st_valid_code(code, out->native, &unit))
            pyl_error(vm, EXC_VALUE, "bad struct format");
        if (code == 's' || code == 'p' || code == 'x') {
            uint64_t width = seen ? count : 1;
            if (width > kMaxStructSize || off > kMaxStructSize - width)
                pyl_error(vm, EXC_VALUE, "struct format size overflow");
            if (out->items.size() >= kMaxStructItems)
                pyl_error(vm, EXC_VALUE, "struct format too many items");
            out->items.push_back(StItem{code, (uint32_t)width, (uint32_t)off, true});
            off += width;
            if (code != 'x')
                out->nvalues++;
        } else {
            uint64_t rep = seen ? count : 1;
            if (rep > kMaxStructItems || out->items.size() + rep > kMaxStructItems)
                pyl_error(vm, EXC_VALUE, "struct format too many items");
            for (uint64_t k = 0; k < rep; k++) {
                uint64_t aligned = out->native ? st_align(off, unit) : off;
                if (aligned > kMaxStructSize || unit > kMaxStructSize - aligned)
                    pyl_error(vm, EXC_VALUE, "struct format size overflow");
                out->items.push_back(StItem{code, unit, (uint32_t)aligned, false});
                off = aligned + unit;
                out->nvalues++;
            }
        }
    }
    out->size = (uint32_t)off;
}
static void st_write_uint(uint8_t *dst, uint64_t v, uint32_t size, bool big) {
    for (uint32_t k = 0; k < size; k++) {
        uint32_t shift = big ? (size - 1 - k) * 8u : k * 8u;
        dst[k] = (uint8_t)((v >> shift) & 0xffu);
    }
}
static uint64_t st_read_uint(const uint8_t *src, uint32_t size, bool big) {
    uint64_t v = 0;
    for (uint32_t k = 0; k < size; k++) {
        uint32_t shift = big ? (size - 1 - k) * 8u : k * 8u;
        v |= ((uint64_t)src[k]) << shift;
    }
    return v;
}
static void st_pack_int(VM &vm, Value v, char code, uint32_t size, bool big, uint8_t *dst) {
    bool is_signed = (code == 'b' || code == 'h' || code == 'i' || code == 'l' || code == 'q' || code == 'n');
    Root<Value> pv(vm, v);
    bool neg = false;
    unsigned __int128 mag = 0;
    bool is_int = false;
    int64_t iv = 0;
    if (v_as_int64(vm, pv.get(), &iv)) {
        is_int = true;
        if (iv < 0) {
            neg = true;
            mag = (unsigned __int128)(-(iv + 1)) + 1;
        } else {
            mag = (unsigned __int128)(uint64_t)iv;
        }
    } else if (v_is_bigint(pv.get())) {
        BigInt *b = (BigInt *)v_ptr(pv.get());
        is_int = true;
        neg = b->neg != 0;
        if (b->len > 3)
            pyl_error(vm, EXC_VALUE, "argument out of range");
        unsigned __int128 m = 0;
        for (uint32_t k = b->len; k-- > 0;)
            m = (m << 30) | b->limbs[k];
        mag = m;
    }
    if (!is_int)
        pyl_error(vm, EXC_VALUE, "required argument is not an integer");
    uint32_t bits = size * 8u;
    unsigned __int128 val;
    if (is_signed) {
        unsigned __int128 maxpos = (((unsigned __int128)1) << (bits - 1)) - 1;
        unsigned __int128 maxneg = ((unsigned __int128)1) << (bits - 1);
        if (neg) {
            if (mag > maxneg)
                pyl_error(vm, EXC_VALUE, "argument out of range");
            val = (~mag + 1) & ((((unsigned __int128)1) << bits) - 1);
        } else {
            if (mag > maxpos)
                pyl_error(vm, EXC_VALUE, "argument out of range");
            val = mag;
        }
    } else {
        if (neg)
            pyl_error(vm, EXC_VALUE, "argument out of range");
        unsigned __int128 maxv = (((unsigned __int128)1) << bits) - 1;
        if (mag > maxv)
            pyl_error(vm, EXC_VALUE, "argument out of range");
        val = mag;
    }
    st_write_uint(dst, (uint64_t)val, size, big);
}
static double st_as_double(VM &vm, Value v) {
    double d;
    if (v_as_double(vm, v, &d))
        return d;
    if (v_is_bigint(v))
        pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
    pyl_error(vm, EXC_TYPE, "must be real number, not '%s'", pyl_type_name(vm, v));
    return 0.0;
}
static uint16_t st_double_to_half(VM &vm, double x) {
    if (x != x)
        return 0x7e00;
    bool neg = std::signbit(x);
    uint16_t sign = neg ? 0x8000 : 0;
    double ax = std::fabs(x);
    if (std::isinf(ax))
        return (uint16_t)(sign | 0x7c00);
    uint64_t bits;
    memcpy(&bits, &ax, sizeof(bits));
    int exp = (int)((bits >> 52) & 0x7ffu);
    uint64_t mant = bits & 0xfffffffffffffull;
    if (exp == 0x7ff)
        return (uint16_t)(sign | 0x7c00);
    int e = exp - 1023;
    if (e > 15)
        pyl_error(vm, EXC_OVERFLOW, "float too large to pack with e format");
    if (e >= -14) {
        uint64_t m = mant >> 42;
        uint64_t rem = mant & ((1ull << 42) - 1);
        uint64_t half = 1ull << 41;
        if (rem > half || (rem == half && (m & 1)))
            m++;
        if (m == 1024) {
            m = 0;
            e++;
        }
        if (e > 15)
            pyl_error(vm, EXC_OVERFLOW, "float too large to pack with e format");
        return (uint16_t)(sign | ((uint32_t)(e + 15) << 10) | m);
    }
    int shift = -14 - e;
    int total = 42 + shift;
    uint64_t full = (1ull << 52) | mant;
    uint64_t m;
    if (total >= 63)
        m = 0;
    else {
        m = full >> total;
        uint64_t rem = full & ((1ull << total) - 1);
        uint64_t half = 1ull << (total - 1);
        if (rem > half || (rem == half && (m & 1)))
            m++;
    }
    if (m >= 1024) {
        m = 0;
        return (uint16_t)(sign | (1 << 10));
    }
    return (uint16_t)(sign | m);
}
static double st_half_to_double(uint16_t bits) {
    double sign = (bits & 0x8000) ? -1.0 : 1.0;
    uint32_t exp = (bits >> 10) & 0x1fu;
    uint32_t mant = bits & 0x3ffu;
    if (exp == 0) {
        if (mant == 0)
            return sign * 0.0;
        return sign * ((double)mant / 16777216.0);
    }
    if (exp == 31) {
        if (mant == 0)
            return sign * std::numeric_limits<double>::infinity();
        return std::numeric_limits<double>::quiet_NaN();
    }
    return sign * (1.0 + (double)mant / 1024.0) * std::pow(2.0, (int)exp - 15);
}
static void st_pack_float(VM &vm, Value v, char code, bool big, uint8_t *dst) {
    double d = st_as_double(vm, v);
    if (code == 'd') {
        uint64_t bits;
        memcpy(&bits, &d, 8);
        st_write_uint(dst, bits, 8, big);
    } else if (code == 'f') {
        float f = (float)d;
        if (std::isfinite(d) && std::isinf(f))
            pyl_error(vm, EXC_OVERFLOW, "float too large to pack with f format");
        uint32_t bits;
        memcpy(&bits, &f, 4);
        st_write_uint(dst, bits, 4, big);
    } else {
        uint16_t bits = st_double_to_half(vm, d);
        st_write_uint(dst, bits, 2, big);
    }
}
// format 解析缓存：按内容直接映射（线程局部，无 GC 引用：只存格式字节与 StFmt 标量/偏移）。
// struct.pack/unpack 高频传同一格式串（字面量）；命中免每次解析 + StItem vector 分配。
constexpr uint32_t ST_FMT_CACHE_N = 16;
struct StFmtCacheEntry {
    bool valid = false;
    uint64_t hash = 0;
    uint32_t len = 0;
    std::string fmt;
    std::shared_ptr<const StFmt> val;
};
static thread_local StFmtCacheEntry g_st_cache[ST_FMT_CACHE_N];
static thread_local std::vector<std::shared_ptr<const StFmt>> g_st_retired;
static std::shared_ptr<const StFmt> st_parse_cached(VM &vm, Value fmtv) {
    if (!(v_is_ptr(fmtv) && v_ptr(fmtv)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "struct format must be a string");
    Str *fs = (Str *)v_ptr(fmtv);
    uint64_t h = 1469598103934665603ull ^ (uint64_t)fs->len;
    for (uint32_t i = 0; i < fs->len; i++) {
        h ^= (uint8_t)fs->data[i];
        h *= 1099511628211ull;
    }
    StFmtCacheEntry &e = g_st_cache[h & (ST_FMT_CACHE_N - 1)];
    if (e.valid && e.val && e.hash == h && e.len == fs->len && (fs->len == 0 || memcmp(e.fmt.data(), fs->data, fs->len) == 0))
        return e.val;
    auto parsed = std::make_shared<StFmt>();
    st_parse(vm, fmtv, parsed.get());
    if (e.val) {
        g_st_retired.push_back(std::move(e.val));
        if (g_st_retired.size() > 64)
            g_st_retired.erase(g_st_retired.begin(), g_st_retired.begin() + 32);
    }
    e.hash = h;
    e.len = fs->len;
    e.fmt.assign(fs->data, fs->len);
    e.val = parsed;
    e.valid = true;
    return e.val;
}
// _heapq._nlargest_fast / _nsmallest_fast：精确 list/tuple 的纯 int/double 有界堆快路。
// 其余输入返回 None 交回 heapq.pyl 的通用实现（保留自定义 key/对象比较/生成器语义）。

static Value n_st_calcsize(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "calcsize() missing argument");
    std::shared_ptr<const StFmt> fm_ptr = st_parse_cached(vm, PARG(0));
    const StFmt &fm = *fm_ptr;
    return pyl_int(vm, (int64_t)fm.size);
}
static Value n_st_pack(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "pack() missing format");
    std::shared_ptr<const StFmt> fm_ptr = st_parse_cached(vm, PARG(0));
    const StFmt &fm = *fm_ptr;
    uint32_t got = (uint32_t)(nargs - 1);
    if (got != fm.nvalues)
        pyl_error(vm, EXC_VALUE, "pack expected %u items for packing (got %u)", fm.nvalues, got);
    // 小格式用栈缓冲（免 vector 堆分配）；大格式仍走 heap vector
    uint8_t stackbuf[64];
    std::vector<uint8_t> heapbuf;
    uint8_t *out = nullptr;
    if (fm.size <= sizeof(stackbuf)) {
        out = stackbuf;
        if (fm.size)
            memset(out, 0, fm.size);
    } else {
        heapbuf.assign(fm.size, 0);
        out = heapbuf.data();
    }
    uint32_t vi = 0;
    for (const StItem &it : fm.items) {
        if (it.code == 'x')
            continue;
        Value val = PARG(1 + vi);
        vi++;
        uint8_t *dst = out + it.off;
        switch (it.code) {
        case 's':
        case 'p': {
            if (!(v_is_ptr(val) && (v_ptr(val)->tt == T_BYTES || v_ptr(val)->tt == T_BYTEARRAY)))
                pyl_error(vm, EXC_VALUE, "argument for '%c' must be a bytes-like object", it.code);
            const uint8_t *bp = v_bl_data(val);
            uint32_t bn = v_bl_len(val);
            if (it.code == 's') {
                uint32_t cp = bn < it.size ? bn : it.size;
                if (cp)
                    memcpy(dst, bp, cp);
            } else {
                if (it.size == 0)
                    break;
                uint32_t limit = it.size - 1;
                uint32_t cp = bn < limit ? bn : limit;
                dst[0] = (uint8_t)(cp > 255 ? 255 : cp);
                if (cp)
                    memcpy(dst + 1, bp, cp);
            }
            break;
        }
        case 'c': {
            if (!(v_is_ptr(val) && (v_ptr(val)->tt == T_BYTES || v_ptr(val)->tt == T_BYTEARRAY)) ||
                v_bl_len(val) != 1)
                pyl_error(vm, EXC_VALUE, "char format requires a bytes object of length 1");
            dst[0] = v_bl_data(val)[0];
            break;
        }
        case '?': {
            bool t = pyl_truthy(vm, val);
            dst[0] = t ? 1 : 0;
            break;
        }
        case 'e':
        case 'f':
        case 'd':
            st_pack_float(vm, val, it.code, fm.big, dst);
            break;
        default:
            st_pack_int(vm, val, it.code, it.size, fm.big, dst);
            break;
        }
    }
    return v_ptrv(pyl_new_bytes(vm, out, fm.size));
}
static Value st_unpack_common(VM &vm, uint32_t ab, int nargs, bool from, bool exact) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "unpack() missing argument");
    std::shared_ptr<const StFmt> fm_ptr = st_parse_cached(vm, PARG(0));
    const StFmt &fm = *fm_ptr;
    Root<Value> pb(vm, PARG(1));
    Value bv = pb.get();
    if (!(v_is_ptr(bv) && (v_ptr(bv)->tt == T_BYTES || v_ptr(bv)->tt == T_BYTEARRAY)))
        pyl_error(vm, EXC_TYPE, "a bytes-like object is required");
    int64_t offset = 0;
    if (from && nargs >= 3) {
        if (!v_as_int64(vm, PARG(2), &offset))
            pyl_error(vm, EXC_TYPE, "offset must be integer");
    }
    if (offset < 0)
        pyl_error(vm, EXC_VALUE, "offset must be non-negative");
    uint32_t blen = v_bl_len(pb.get());
    if (exact) {
        if ((uint64_t)blen != fm.size)
            pyl_error(vm, EXC_VALUE, "unpack requires a buffer of %u bytes", fm.size);
    } else if ((uint64_t)offset + fm.size > blen) {
        pyl_error(vm, EXC_VALUE, "unpack requires a buffer of %u bytes", fm.size);
    }
    RootScope scope(vm);
    uint32_t small_slots[16];
    std::vector<uint32_t> slots;
    uint32_t nslots = 0;
    auto slot_push = [&](uint32_t idx) {
        if (slots.empty() && nslots < 16) {
            small_slots[nslots] = idx;
        } else {
            if (slots.empty())
                slots.assign(small_slots, small_slots + nslots);
            slots.push_back(idx);
        }
        nslots++;
    };
    for (const StItem &it : fm.items) {
        if (it.code == 'x')
            continue;
        uint32_t pos = (uint32_t)offset + it.off;
        const uint8_t *bp = v_bl_data(pb.get());
        uint32_t bsize = v_bl_len(pb.get());
        Value v = VAL_NONE;
        switch (it.code) {
        case 's': {
            uint32_t n = it.size;
            if (pos + n > bsize)
                n = pos <= bsize ? bsize - pos : 0;
            if (n) {
                std::vector<uint8_t> tmp(bp + pos, bp + pos + n);
                v = v_ptrv(pyl_new_bytes(vm, tmp.data(), n));
            } else {
                v = v_ptrv(pyl_new_bytes(vm, nullptr, 0));
            }
            break;
        }
        case 'p': {
            if (it.size == 0) {
                v = v_ptrv(pyl_new_bytes(vm, nullptr, 0));
                break;
            }
            uint32_t ln = pos < bsize ? bp[pos] : 0;
            if (ln > it.size - 1)
                ln = it.size - 1;
            if (pos + 1 + ln > bsize)
                ln = 0;
            if (ln) {
                std::vector<uint8_t> tmp(bp + pos + 1, bp + pos + 1 + ln);
                v = v_ptrv(pyl_new_bytes(vm, tmp.data(), ln));
            } else {
                v = v_ptrv(pyl_new_bytes(vm, nullptr, 0));
            }
            break;
        }
        case 'c': {
            uint8_t b = bp[pos];
            v = v_ptrv(pyl_new_bytes(vm, &b, 1));
            break;
        }
        case '?':
            v = bp[pos] != 0 ? VAL_TRUE : VAL_FALSE;
            break;
        case 'e': {
            uint16_t bits = (uint16_t)st_read_uint(bp + pos, 2, fm.big);
            v = pyl_float(vm, st_half_to_double(bits));
            break;
        }
        case 'f': {
            uint32_t bits = (uint32_t)st_read_uint(bp + pos, 4, fm.big);
            float f;
            memcpy(&f, &bits, 4);
            v = pyl_float(vm, (double)f);
            break;
        }
        case 'd': {
            uint64_t bits = st_read_uint(bp + pos, 8, fm.big);
            double d;
            memcpy(&d, &bits, 8);
            v = pyl_float(vm, d);
            break;
        }
        default: {
            uint64_t raw = st_read_uint(bp + pos, it.size, fm.big);
            bool is_signed =
                (it.code == 'b' || it.code == 'h' || it.code == 'i' || it.code == 'l' || it.code == 'q' ||
                 it.code == 'n');
            if (is_signed) {
                int64_t sv;
                if (it.size == 8) {
                    sv = (int64_t)raw;
                } else {
                    uint64_t signbit = 1ull << (it.size * 8u - 1u);
                    if (raw & signbit)
                        raw |= ~((signbit << 1) - 1);
                    sv = (int64_t)raw;
                }
                v = pyl_int(vm, sv);
            } else {
                if (raw <= (uint64_t)INT64_MAX)
                    v = pyl_int(vm, (int64_t)raw);
                else
                    v = v_ptrv(bi_from_u64(vm, raw));
            }
            break;
        }
        }
        slot_push(scope.slot(v).idx);
    }
    uint32_t n = nslots;
    if (n == 0)
        return v_ptrv(pyl_new_tuple(vm, nullptr, 0));
    const uint32_t *sl = slots.empty() ? small_slots : slots.data();
    Tuple *tp = pyl_new_tuple_n(vm, n);
    Root<Tuple> rt(vm, tp);
    NoGCGuard ng(vm);
    Tuple *t = rt.raw(ng);
    for (uint32_t i = 0; i < n; i++) {
        Value v = vm.co->roots[sl[i]];
        t->items[i] = v;
        if (v_is_ptr(v))
            gc_barrier(vm, (GCObject *)t, v);
    }
    t->len = n;
    t->hash_ok = 0;
    t->hash = 0;
    return v_ptrv(t);
}
static Value n_st_unpack(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    return st_unpack_common(vm, ab, nargs, false, true);
}
static Value n_st_unpack_from(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    return st_unpack_common(vm, ab, nargs, true, false);
}

void rt_register_perf_kernels(VM &vm) {
    {
        Module *bm = stdlib_new_module(vm, "_bisect");
        stdlib_mod_fn(vm, bm, "bisect_left", n_bisect_left);
        stdlib_mod_fn(vm, bm, "bisect_right", n_bisect_right);
        stdlib_mod_fn(vm, bm, "insort_left", n_insort_left);
        stdlib_mod_fn(vm, bm, "insort_right", n_insort_right);
    }
    {
        Module *hm = stdlib_new_module(vm, "_heapq");
        stdlib_mod_fn(vm, hm, "heapify", n_heapify);
        stdlib_mod_fn(vm, hm, "heappush", n_heappush);
        stdlib_mod_fn(vm, hm, "heappop", n_heappop);
        stdlib_mod_fn(vm, hm, "heappushpop", n_heappushpop);
        stdlib_mod_fn(vm, hm, "heapreplace", n_heapreplace);
        stdlib_mod_fn(vm, hm, "heapify_max", n_heapify_max);
        stdlib_mod_fn(vm, hm, "heappop_max", n_heappop_max);
        stdlib_mod_fn(vm, hm, "heapreplace_max", n_heapreplace_max);
        stdlib_mod_fn(vm, hm, "_nlargest_fast", n_heapq_nlargest_fast);
        stdlib_mod_fn(vm, hm, "_nsmallest_fast", n_heapq_nsmallest_fast);
    }
    {
        Module *sm = stdlib_new_module(vm, "_struct");
        stdlib_mod_fn(vm, sm, "calcsize", n_st_calcsize);
        stdlib_mod_fn(vm, sm, "pack", n_st_pack);
        stdlib_mod_fn(vm, sm, "unpack", n_st_unpack);
        stdlib_mod_fn(vm, sm, "unpack_from", n_st_unpack_from);
    }
}

} // namespace pyl

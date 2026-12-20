// u32str.cpp — UTF-32 码点串：构造/互转/hash/比较/拼接/重复/子串搜索/构造器承接。

#include "../pyl.h"

namespace pyl {

// 总量上限：码点数 ≤ 2^28（对象字节 ≤ 1GiB——同 str/bytes repeat 的 0x3FFFFFFF 界；GCObject.size 为
// uint32）。拼接/重复先在 uint64 域算总量再入此门
constexpr uint64_t U32_MAX_LEN = 0x0FFFFFFFull;

U32Str *pyl_u32str_alloc(VM &vm, uint64_t n) {
    if (n > U32_MAX_LEN)
        pyl_error(vm, EXC_OVERFLOW, "u32str: result too large");
    U32Str *u = (U32Str *)gc_alloc(vm, T_U32STR, sizeof(U32Str) + (size_t)n * 4);
    u->len = 0;  // 半建窗防御：gc_alloc 不清零——先清 len/hash
    u->hash = 0; // 但纵深上任何误读都见空串而非垃圾
    return u;
}

// 收尾：定长 + hash。
void pyl_u32str_finalize(U32Str *u, uint32_t n) {
    u->len = n;
    uint64_t h = 1469598103934665603ull;
    auto put = [&](uint32_t b) {
        h ^= b;
        h *= 1099511628211ull;
    };
    for (uint32_t i = 0; i < n; i++) {
        char b[4];
        uint32_t nb = pyl_utf8_enc(b, u->data[i]);
        for (uint32_t k = 0; k < nb; k++)
            put((uint32_t)(uint8_t)b[k]);
    }
    u->hash = (uint32_t)(h ^ (h >> 32));
}

// str → 码点数组（容错解码：非法/截断 → U+FFFD 且恒前进——与 len(s)/s[i] 同口径）。
uint32_t u32_decode_str(Str *s, uint32_t *out, uint32_t cap) {
    const uint8_t *p = (const uint8_t *)s->data;
    uint32_t n = s->len, i = 0, w = 0;
    // ASCII 快路径
    while (i < n && p[i] < 0x80 && w < cap)
        out[w++] = p[i++];
    while (i < n && w < cap) {
        uint32_t adv;
        out[w++] = pyl_utf8_get(p + i, n - i, &adv);
        i += adv;
    }
    return w;
}

U32Str *pyl_new_u32str(VM &vm, const uint32_t *cps, uint32_t n) {
    U32Str *u = pyl_u32str_alloc(vm, n);
    if (n)
        memcpy(u->data, cps, (size_t)n * 4);
    pyl_u32str_finalize(u, n);
    return u;
}

U32Str *pyl_u32str_from_str(VM &vm, Str *s) {
    // ASCII：码点数==字节数，hash 与 str 的 UTF-8 字节 hash 同口径——免解码、免重编码
    if (s->h.marked & GC_ASCII) {
        U32Str *u = pyl_u32str_alloc(vm, s->len);
        const uint8_t *p = (const uint8_t *)s->data;
        for (uint32_t i = 0; i < s->len; i++)
            u->data[i] = p[i];
        u->len = s->len;
        u->hash = str_hash_lazy(s);
        return u;
    }
    // 非 ASCII：精确容量仍需一次 cplen 预扫（用 s->len 当上界会 4× 浪费对象内存）；
    // 解码与 hash 合并在一趟里：输入是规范 UTF-8 时直接对原始字节做 FNV（与 finalize 同值），
    // 出现非规范/非法序列（会被解码成 U+FFFD）才回退 finalize 按码点重编码。
    uint32_t n = pyl_str_cplen_vm(vm, s);
    U32Str *u = pyl_u32str_alloc(vm, n);
    const uint8_t *p = (const uint8_t *)s->data;
    uint32_t len = s->len, i = 0, w = 0;
    uint64_t h = 1469598103934665603ull;
    bool canonical = true;
    while (i < len && w < n) {
        uint32_t adv;
        uint32_t cp = pyl_utf8_get(p + i, len - i, &adv);
        uint32_t cl = cp < 0x80 ? 1u : cp < 0x800 ? 2u : cp < 0x10000 ? 3u : 4u;
        if (cl != adv)
            canonical = false;
        // 非法 3 字节序列（超长/代理项）容错解码为 U+FFFD 且 adv=3，长度比较抓不到；
        // 只有真正的 EF BF BD 才允许沿用原始字节 hash，否则回退按码点重编码。
        if (cp == 0xFFFD && !(adv == 3 && p[i] == 0xEF && p[i + 1] == 0xBF && p[i + 2] == 0xBD))
            canonical = false;
        if (canonical)
            for (uint32_t k = 0; k < adv; k++) {
                h ^= p[i + k];
                h *= 1099511628211ull;
            }
        u->data[w++] = cp;
        i += adv;
    }
    u->len = w;
    if (canonical) {
        u->hash = (uint32_t)(h ^ (h >> 32));
    } else {
        u->hash = 0;
        pyl_u32str_finalize(u, w);
    }
    return u;
}

// 单码点 u32str：0..127 走 VM 缓存（迭代/下标热路径不再每次分配）
U32Str *pyl_u32str_char(VM &vm, uint32_t cp) {
    if (cp < 128) {
        U32Str *&slot = vm.small_cp_strs[cp];
        if (!slot) {
            slot = pyl_new_u32str(vm, &cp, 1);
            if (vm.small_cp_strs_hi < cp + 1)
                vm.small_cp_strs_hi = cp + 1;
        }
        return slot;
    }
    return pyl_new_u32str(vm, &cp, 1);
}

// UTF-8 字节数（现算；用于 _byte_len 与 encode 直写）
uint32_t u32str_utf8_byte_len(U32Str *u) {
    uint32_t bytes = 0;
    for (uint32_t i = 0; i < u->len; i++) {
        uint32_t cp = u->data[i];
        bytes += cp < 0x80 ? 1u : cp < 0x800 ? 2u : cp < 0x10000 ? 3u : 4u;
    }
    return bytes;
}

Str *pyl_u32str_to_str(VM &vm, U32Str *u) {
    // 单 ASCII 码点：与 T_STR 的常驻单例共用同一对象（身份稳定，迭代/索引互相 is 恒真）
    if (u->len == 1 && u->data[0] < 128) {
        char c = (char)u->data[0];
        return pyl_str_new(vm, &c, 1, false);
    }
    uint32_t bytes = 0;
    bool ascii = true;
    for (uint32_t i = 0; i < u->len; i++) {
        uint32_t cp = u->data[i];
        if (cp >= 0x80)
            ascii = false;
        bytes += cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
    }
    // 直建非驻留 Str（pyl_str_raw 同型；NUL 终止——插件 ABI 依赖）。
    Str *s = (Str *)gc_alloc(vm, T_STR, sizeof(Str) + bytes + 1);
    s->len = bytes;
    s->hash = u->hash;
    s->h.marked |= GC_HASH_OK;
    if (ascii)
        s->h.marked |= GC_ASCII;
    if (ascii) { // 全 ASCII：字节数==码点数，窄化直写，免每字符 utf8_enc
        for (uint32_t i = 0; i < u->len; i++)
            s->data[i] = (char)u->data[i];
        s->data[bytes] = 0;
        return s;
    }
    uint32_t w = 0;
    for (uint32_t i = 0; i < u->len; i++)
        w += pyl_utf8_enc(s->data + w, u->data[i]);
    s->data[w] = 0;
    return s;
}

U32Str *pyl_u32str_concat(VM &vm, U32Str *a, U32Str *b) {
    uint64_t total = (uint64_t)a->len + b->len;
    U32Str *out = pyl_u32str_alloc(vm, total);
    if (a->len)
        memcpy(out->data, a->data, (size_t)a->len * 4);
    if (b->len)
        memcpy(out->data + a->len, b->data, (size_t)b->len * 4);
    pyl_u32str_finalize(out, (uint32_t)total);
    return out;
}

// 混合拼接（提升）：a/b 恰一侧为 u32str、另一侧为 str → 结果 u32str
U32Str *pyl_u32str_concat_mix(VM &vm, Value a, Value b) {
    bool u_left = v_is_u32str(a);
    U32Str *u = (U32Str *)v_ptr(u_left ? a : b);
    Str *s = (Str *)v_ptr(u_left ? b : a);
    uint32_t sn = pyl_str_cplen_vm(vm, s);
    uint64_t total = (uint64_t)sn + u->len;
    U32Str *out = pyl_u32str_alloc(vm, total);
    if (u_left) {
        if (u->len)
            memcpy(out->data, u->data, (size_t)u->len * 4);
        u32_decode_str(s, out->data + u->len, sn);
    } else {
        u32_decode_str(s, out->data, sn);
        if (u->len)
            memcpy(out->data + sn, u->data, (size_t)u->len * 4);
    }
    pyl_u32str_finalize(out, (uint32_t)total);
    return out;
}

U32Str *pyl_u32str_repeat(VM &vm, U32Str *u, int64_t n) {
    if (n < 0)
        n = 0;
    // 乘法前做上界判定：uint64 回绕可绕过 U32_MAX_LEN 检查 → memcpy 越界写
    if (u->len && (uint64_t)n > U32_MAX_LEN / u->len)
        pyl_error(vm, EXC_OVERFLOW, "u32str: result too large");
    uint64_t total = (uint64_t)u->len * (uint64_t)n;
    U32Str *out = pyl_u32str_alloc(vm, total);
    for (uint64_t off = 0; off < total; off += u->len)
        memcpy(out->data + off, u->data, (size_t)u->len * 4);
    pyl_u32str_finalize(out, (uint32_t)total);
    return out;
}

// ---------------- 比较 / 子串（全部零分配） ----
// 切片：边界由调用方 slice_bounds 钳位，用无符号计数避免大步长 i += st 有符号溢出 UB
U32Str *pyl_u32str_slice(VM &vm, U32Str *u, int64_t lo, int64_t hi, int64_t st) {
    uint32_t cnt = 0;
    if (st > 0) {
        if (lo < hi)
            cnt = (uint32_t)(((uint64_t)(hi - lo) - 1) / (uint64_t)st + 1);
    } else {
        if (lo > hi) {
            uint64_t ast = (uint64_t)(-(st + 1)) + 1;
            cnt = (uint32_t)(((uint64_t)(lo - hi) - 1) / ast + 1);
        }
    }
    U32Str *out = pyl_u32str_alloc(vm, cnt);
    if (st == 1 && cnt && lo >= 0 && (uint64_t)lo + cnt <= (uint64_t)u->len) {
        memcpy(out->data, u->data + lo, (size_t)cnt * 4); // 步长 1（常见）：整块拷贝
        pyl_u32str_finalize(out, cnt);
        return out;
    }
    uint32_t w = 0;
    for (uint32_t k = 0; k < cnt; k++) {
        int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
        if (i >= 0 && i < (int64_t)u->len)
            out->data[w++] = u->data[i];
    }
    pyl_u32str_finalize(out, w);
    return out;
}

int u32str_cmp(U32Str *a, U32Str *b) {
    uint32_t mn = a->len < b->len ? a->len : b->len;
    for (uint32_t i = 0; i < mn; i++)
        if (a->data[i] != b->data[i])
            return a->data[i] < b->data[i] ? -1 : 1;
    return a->len < b->len ? -1 : a->len > b->len ? 1 : 0;
}

bool u32str_eq_str(VM &vm, U32Str *u, Str *s) {
    // hash 先判：u32str 的 hash 与同文本 str 的 UTF-8 字节 hash 同口径，异 hash 必不等，
    // 省掉"首字符就不同"时的整串 cplen 扫描。（非法 UTF-8 上"容错解码后相等"与 hash 本就不一致，
    // 此处以 hash 为准——与 dict/set 跨型键的实际行为一致。）
    if (u->hash != str_hash_lazy(s))
        return false;
    if (u->len != pyl_str_cplen_vm(vm, s))
        return false;
    const uint8_t *p = (const uint8_t *)s->data;
    uint32_t i = 0;
    for (uint32_t k = 0; k < u->len; k++) {
        uint32_t adv;
        uint32_t cp = pyl_utf8_get(p + i, s->len - i, &adv);
        if (cp != u->data[k])
            return false;
        i += adv;
    }
    return true;
}

int u32str_cmp_str(U32Str *u, Str *s) {
    const uint8_t *p = (const uint8_t *)s->data;
    uint32_t n = s->len, i = 0;
    for (uint32_t k = 0; k < u->len; k++) {
        if (i >= n)
            return 1; // str 先耗尽
        uint32_t adv;
        uint32_t cp = pyl_utf8_get(p + i, n - i, &adv);
        if (u->data[k] != cp)
            return u->data[k] < cp ? -1 : 1;
        i += adv;
    }
    return i < n ? -1 : 0; // u32str 先耗尽
}

bool u32str_contains(U32Str *hay, const uint32_t *ne, uint32_t nn) {
    if (nn == 0)
        return true;
    uint32_t hn = hay->len;
    if (nn > hn)
        return false;
    const uint32_t *h = hay->data;
    uint32_t c0 = ne[0];
    for (uint32_t i = 0; i + nn <= hn; i++) {
        if (h[i] != c0)
            continue; // 首码点预筛
        uint32_t j = 1;
        while (j < nn && h[i + j] == ne[j])
            j++;
        if (j == nn)
            return true;
    }
    return false;
}

bool u32str_contains_strneedle(VM &vm, U32Str *hay, Str *ne) {
    uint32_t nn = pyl_str_cplen_vm(vm, ne);
    if (nn == 0)
        return true;
    if (nn > hay->len)
        return false;
    if (nn <= U32_STACK_CPS) {
        uint32_t buf[U32_STACK_CPS];
        u32_decode_str(ne, buf, nn);
        return u32str_contains(hay, buf, nn);
    }
    // 超长针：落临时 u32str——搜索期零分配（无 GC 点），临时对象无需挂根
    U32Str *tmp = pyl_u32str_from_str(vm, ne);
    return u32str_contains(hay, tmp->data, tmp->len);
}

// 干草堆为 str：码点起点按字节偏移流式推进，每个起点比对针（首码点预筛）
bool u32str_in_str(Str *hay, U32Str *ne) {
    if (ne->len == 0)
        return true;
    const uint8_t *p = (const uint8_t *)hay->data;
    uint32_t n = hay->len, i = 0;
    uint32_t c0 = ne->data[0];
    while (i < n) {
        uint32_t adv;
        uint32_t cp = pyl_utf8_get(p + i, n - i, &adv);
        if (cp == c0) {
            uint32_t j = 1, q = i + adv;
            bool ok = true;
            while (j < ne->len) {
                if (q >= n) {
                    ok = false;
                    break;
                }
                uint32_t a2;
                uint32_t c2 = pyl_utf8_get(p + q, n - q, &a2);
                if (c2 != ne->data[j]) {
                    ok = false;
                    break;
                }
                q += a2;
                j++;
            }
            if (ok)
                return true;
        }
        i += adv;
    }
    return false;
}

// ---------------- 构造器承接 ----
// u32str → 空
Value u32str_ctor(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (kw && kw->elive)
        pyl_error(vm, EXC_TYPE, "u32str() takes no keyword arguments");
    if (nargs == 0)
        return v_ptrv(pyl_new_u32str(vm, nullptr, 0));
    Value a0 = vm.co->vs.slots[args_base];
    if (v_is_u32str(a0))
        return a0;
    if (nargs >= 2) {
        // u32str(bytes, encoding[, errors])：经 codec 解码为 str 再转码点（str(bytes, enc) 同形）
        if (!v_is_byteslike(a0))
            pyl_error(vm, EXC_TYPE, "decoding to u32str: need a bytes-like object, '%s' found", pyl_type_name(vm, a0));
        if (nargs > 3)
            pyl_error(vm, EXC_TYPE, "u32str() takes at most 3 arguments");
        Value ve = vm.co->vs.slots[args_base + 1];
        if (!(v_is_ptr(ve) && v_ptr(ve)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "u32str() decoding of bytes requires str encoding");
        Str *errs = nullptr;
        if (nargs >= 3) {
            Value vr = vm.co->vs.slots[args_base + 2];
            if (!(v_is_ptr(vr) && v_ptr(vr)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "u32str() errors must be str");
            errs = (Str *)v_ptr(vr);
        }
        // codec 解码与 u32str 转码都不跑用户代码——操作数与解码产物到转码完成之间没有 GC点，无需 pin
        Str *s = pyl_codec_decode(vm, v_bl_data(a0), v_bl_len(a0), (Str *)v_ptr(ve), errs);
        U32Str *u = pyl_u32str_from_str(vm, s);
        return v_ptrv(u);
    }
    if (v_is_ptr(a0) && v_ptr(a0)->tt == T_STR)
        return v_ptrv(pyl_u32str_from_str(vm, (Str *)v_ptr(a0)));
    // 其它对象：取 str(x) 的文本（str(x) 同形）。
    Root<Value> pa(vm, a0);
    Str *s = pyl_strvalue(vm, a0);
    return v_ptrv(pyl_u32str_from_str(vm, s));
}

} // namespace pyl
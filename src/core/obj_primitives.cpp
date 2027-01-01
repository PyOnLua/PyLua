// obj_primitives.cpp — 数值、UTF-8、str 码点侧表与 bytes/bytearray

#include "object_internal.h"
#include <algorithm>

namespace pyl {

// ---------------- 数值 ----
Value pyl_int(VM &vm, int64_t i) {
    if (i_fits48(i))
        return v_int48(i);
    Int64 *o = (Int64 *)gc_alloc(vm, T_INT64, sizeof(Int64));
    o->v = i;
    return v_ptrv(o);
}
Value pyl_float(VM &vm, double d) {
    (void)vm;
    return v_dblv(d);
}

bool v_as_int64(VM &vm, Value v, int64_t *out) {
    (void)vm;
    if (v_is_int(v)) {
        *out = v_int(v);
        return true;
    }
    if (v == VAL_TRUE) {
        *out = 1;
        return true;
    }
    if (v == VAL_FALSE) {
        *out = 0;
        return true;
    }
    if (v_is_ptr(v) && v_ptr(v)->tt == T_INT64) {
        *out = ((Int64 *)v_ptr(v))->v;
        return true;
    }
    return false;
}
bool v_is_int_kind(VM &vm, Value v) {
    if (v_is_bigint(v))
        return true;
    int64_t t;
    return v_as_int64(vm, v, &t);
}
// 数值 → double：纯数值判断，不调用 __index__、不抛异常、不重入；
// 非数值或 BigInt 超出 double 有限范围返回 false（不写 out）。
static bool bigint_to_double_nothrow(BigInt *b, double *out) {
    double r = 0.0;
    for (uint32_t i = b->len; i-- > 0;) {
        r = r * 1073741824.0 + (double)b->limbs[i];
        if (r == HUGE_VAL || r == -HUGE_VAL)
            return false;
    }
    *out = b->neg ? -r : r;
    return true;
}
bool v_as_double(VM &vm, Value v, double *out) {
    (void)vm;
    if (v_is_double(v)) {
        *out = v_dbl(v);
        return true;
    }
    int64_t i;
    if (v_as_int64(vm, v, &i)) {
        *out = (double)i;
        return true;
    }
    if (v_is_bigint(v))
        return bigint_to_double_nothrow((BigInt *)v_ptr(v), out);
    return false;
}
bool v_is_num(Value v) {
    if (v_is_double(v) || v_is_int(v) || v == VAL_TRUE || v == VAL_FALSE)
        return true;
    if (!v_is_ptr(v))
        return false;
    return v_ptr(v)->tt == T_INT64 || v_ptr(v)->tt == T_BIGINT;
}

// ---------------- UTF-8 ----
// 唯一容错实现见 pyl.h: pyl_utf8_decode_tolerant（与 codec.cpp:utf8_get 共用）。
uint32_t utf8_decode(const char *p, const char *end, uint32_t *adv) { return pyl_utf8_decode_tolerant(p, end, adv); }
static uint32_t str_cplen_slow(Str *s) {
    if (s->h.marked & GC_ASCII)
        return s->len; // 建串时已判位：全 ASCII → 字节数==码点数
    uint32_t n = s->len;
    const char *p = s->data;
    if (n >= 32) {
        size_t cp = 0;
        if (::pyl::simd::validate_and_count_utf8(p, n, &cp))
            return (uint32_t)cp;
    }
    // ASCII 快路径：8 字节 SWAR 并行检测高位字节（常见热点）
    uint32_t i = 0;
    while (i + 8 <= n) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        if (w & 0x8080808080808080ull)
            goto slow;
        i += 8;
    }
    for (; i < n; i++)
        if ((unsigned char)p[i] >= 0x80)
            goto slow;
    return n;
slow:
    {
        uint32_t cnt = i;
        const char *q = s->data + i, *e = s->data + n;
        while (q < e) {
            if ((unsigned char)*q < 0x80) {
                while (q + 8 <= e) {
                    uint64_t w;
                    memcpy(&w, q, 8);
                    if (w & 0x8080808080808080ull)
                        break;
                    q += 8;
                    cnt += 8;
                }
                while (q < e && (unsigned char)*q < 0x80) {
                    q++;
                    cnt++;
                }
                continue;
            }
            uint32_t adv;
            utf8_decode(q, e, &adv);
            q += adv;
            cnt++;
        }
        return cnt;
    }
}

// ---------------- str 码点位置侧表（_enable_side_table 显式 opt-in） ----------------
// 开放寻址表（键 = Str*；空 = nullptr，墓碑 = (Str*)1），模式同 gc uid 侧表。
// 非 GC 根：条目在 Str 死亡时由 gc_note_dead -> pyl_str_pos_erase 删除；
// 表与 offs 都经块分配器（gc_block_*；offs 小串 4–16 B 落 OldSpace 原始块页）；offs 计入 vm.gc.payload_bytes。
static constexpr uintptr_t STR_POS_TOMB = 1;
static inline uint64_t str_pos_hash(const Str *s) {
    uint64_t h = (uint64_t)((uintptr_t)s >> 4) * 0x9E3779B97F4A7C15ull;
    h ^= h >> 29;
    return h;
}
static inline uint32_t str_pos_offs_count(uint32_t cplen, uint32_t stride) {
    if (stride <= 1)
        return cplen + 1;
    return (cplen + stride - 1u) / stride + 1u;
}
static inline size_t str_pos_offs_bytes(uint32_t cplen, uint32_t stride) {
    return (size_t)str_pos_offs_count(cplen, stride) * sizeof(uint32_t);
}
static StrPosEnt *str_pos_slot(VM &vm, Str *s, bool *found) {
    *found = false;
    if (!vm.str_pos || !vm.str_pos_cap)
        return nullptr;
    const uint32_t cap = vm.str_pos_cap;
    if ((cap & (cap - 1u)) != 0 || cap > (1u << 28))
        return nullptr;
    const uint32_t mask = cap - 1;
    uint32_t i = (uint32_t)(str_pos_hash(s) & mask);
    StrPosEnt *tomb = nullptr;
    for (uint32_t steps = 0; steps < cap; steps++) {
        StrPosEnt *e = &vm.str_pos[i];
        if (!e->s)
            return tomb ? tomb : e;
        if ((uintptr_t)e->s == STR_POS_TOMB) {
            if (!tomb)
                tomb = e;
        } else if (e->s == s) {
            *found = true;
            return e;
        }
        i = (i + 1) & mask;
    }
    *found = false;
    return tomb;
}
__attribute__((noinline)) static bool str_pos_rehash_to(VM &vm, uint32_t ncap) {
    StrPosEnt *ne = (StrPosEnt *)gc_block_alloc(vm, (size_t)ncap * sizeof(StrPosEnt));
    if (!ne)
        return false;
    memset(ne, 0, (size_t)ncap * sizeof(StrPosEnt));
    const uint32_t mask = ncap - 1;
    for (uint32_t i = 0; i < vm.str_pos_cap; i++) {
        StrPosEnt &old = vm.str_pos[i];
        if (!old.s || (uintptr_t)old.s == STR_POS_TOMB)
            continue;
        uint32_t j = (uint32_t)(str_pos_hash(old.s) & mask);
        while (ne[j].s)
            j = (j + 1) & mask;
        ne[j] = old;
    }
    if (vm.str_pos) {
        gc_block_free(vm, vm.str_pos, (size_t)vm.str_pos_cap * sizeof(StrPosEnt));
    }
    vm.str_pos = ne;
    vm.str_pos_cap = ncap;
    vm.str_pos_tomb = 0;
    return true;
}
// 预留 1 个可插入槽，保证插入阶段不分配、不失败。
static bool str_pos_make_room(VM &vm, uint32_t add) {
    const uint64_t used = (uint64_t)vm.str_pos_n + vm.str_pos_tomb + add;
    if (vm.str_pos_cap && used * 2 <= (uint64_t)vm.str_pos_cap)
        return true;
    const uint64_t live = (uint64_t)vm.str_pos_n + add;
    if (vm.str_pos_cap && vm.str_pos_tomb && live * 2 <= (uint64_t)vm.str_pos_cap)
        return str_pos_rehash_to(vm, vm.str_pos_cap); // 墓碑主导：同容量重哈希
    uint32_t ncap = vm.str_pos_cap ? vm.str_pos_cap : 64;
    while (live * 2 > (uint64_t)ncap) {
        if (ncap >= 0x40000000u)
            return false;
        ncap *= 2;
    }
    if (ncap >= 0x40000000u && live * 2 > (uint64_t)ncap)
        return false;
    return str_pos_rehash_to(vm, ncap);
}
static bool str_pos_insert(VM &vm, Str *s, uint64_t uid, uint32_t cplen, uint32_t stride, uint32_t *offs) {
    bool found = false;
    StrPosEnt *e = str_pos_slot(vm, s, &found);
    if (!e) {
        gc_block_free(vm, offs, str_pos_offs_bytes(cplen, stride));
        return false;
    }
    if (found) {
        // 同地址旧条目（升级 stride 32->1 或地址复用残留）：释放旧 offs 后替换
        if (e->offs) {
            const size_t oldb = str_pos_offs_bytes(e->cplen, e->stride);
            gc_payload_sub(vm, oldb);
            if (vm.str_pos_bytes >= oldb)
                vm.str_pos_bytes -= oldb;
            else
                vm.str_pos_bytes = 0;
            gc_block_free(vm, e->offs, oldb);
        }
        e->uid = uid;
        e->cplen = cplen;
        e->stride = stride;
        e->offs = offs;
        if (++vm.str_pos_gen == 0)
            vm.str_pos_gen = 1;
        return true;
    }
    if ((uintptr_t)e->s == STR_POS_TOMB)
        vm.str_pos_tomb--;
    e->s = s;
    e->uid = uid;
    e->cplen = cplen;
    e->stride = stride;
    e->offs = offs;
    vm.str_pos_n++;
    if (++vm.str_pos_gen == 0)
        vm.str_pos_gen = 1;
    return true;
}

bool pyl_str_pos_enable(VM &vm, Str *s) {
    if (!s)
        return false;
    if (s->h.marked & GC_STR_SIDE) {
        bool found = false;
        StrPosEnt *existing = str_pos_slot(vm, s, &found);
        if (found && existing && existing->stride == 1)
            return true; // 幂等：已有全量表
    }
    if (s->h.marked & GC_ASCII)
        return false;
    if (s->len < STR_POS_MIN_BYTES)
        return false;
    if (str_bytes_are_ascii(s->data, s->len))
        return false;

    // 码点数取自尾部槽（顺带把槽算好）；条目里的 cplen 保留，APICHECK 校验两者一致
    const uint32_t cplen = pyl_str_cplen_vm(vm, s);
    const size_t bytes = str_pos_offs_bytes(cplen, 1);
    if (bytes / sizeof(uint32_t) != (size_t)cplen + 1) {
        vm.gc.oom_pending = 1;
        pyl_throw_oom(vm, bytes);
    }
    const uint64_t uid = gc_obj_uid(vm, (GCObject *)s);
    if (!str_pos_make_room(vm, 1)) {
        vm.gc.oom_pending = 1;
        pyl_throw_oom(vm, sizeof(StrPosEnt));
    }
    uint32_t *offs = (uint32_t *)gc_block_alloc(vm, bytes);
    if (!offs) {
        vm.gc.oom_pending = 1;
        pyl_throw_oom(vm, bytes);
    }
    const char *p = s->data;
    const char *end = s->data + s->len;
    for (uint32_t i = 0; i < cplen; i++) {
        offs[i] = (uint32_t)(p - s->data);
        uint32_t adv;
        utf8_decode(p, end, &adv);
        p += adv;
    }
    offs[cplen] = s->len;
    if (!str_pos_insert(vm, s, uid, cplen, 1, offs)) {
        vm.gc.oom_pending = 1;
        pyl_throw_oom(vm, bytes); // insert 内部已释放 offs；不置位
    }
    s->h.marked |= GC_STR_SIDE;
    // 侧表键是 Str* 地址：可搬年轻串启用侧表后固定地址（不迁移侧表，复杂度低且收益低）。
    if (vm.gc.heap)
        vm.gc.heap->pin_forever((GCObject *)s);
    gc_payload_add(vm, bytes);
    vm.str_pos_bytes += bytes;
    return true;
}

void pyl_str_pos_erase(VM &vm, Str *s) {
    if (!vm.str_pos || !vm.str_pos_cap || !s)
        return;
    bool found = false;
    StrPosEnt *e = str_pos_slot(vm, s, &found);
    if (!found || !e)
        return;
    if (e->offs) {
        const size_t bytes = str_pos_offs_bytes(e->cplen, e->stride);
        gc_payload_sub(vm, bytes);
        if (vm.str_pos_bytes >= bytes)
            vm.str_pos_bytes -= bytes;
        else
            vm.str_pos_bytes = 0;
        gc_block_free(vm, e->offs, bytes);
        e->offs = nullptr;
    }
    e->s = (Str *)STR_POS_TOMB;
    e->uid = 0;
    e->cplen = 0;
    e->stride = 0;
    if (vm.str_pos_n)
        vm.str_pos_n--;
    vm.str_pos_tomb++;
    if (++vm.str_pos_gen == 0)
        vm.str_pos_gen = 1;
}

void pyl_str_pos_clear(VM &vm) {
    if (++vm.str_pos_gen == 0)
        vm.str_pos_gen = 1;
    if (vm.str_pos) {
        for (uint32_t i = 0; i < vm.str_pos_cap; i++) {
            StrPosEnt &e = vm.str_pos[i];
            if (!e.s || (uintptr_t)e.s == STR_POS_TOMB)
                continue;
            if (e.offs) {
                const size_t bytes = str_pos_offs_bytes(e.cplen, e.stride);
                gc_payload_sub(vm, bytes);
                gc_block_free(vm, e.offs, bytes);
                e.offs = nullptr;
            }
        }
        gc_block_free(vm, vm.str_pos, (size_t)vm.str_pos_cap * sizeof(StrPosEnt));
    }
    vm.str_pos = nullptr;
    vm.str_pos_cap = 0;
    vm.str_pos_n = 0;
    vm.str_pos_tomb = 0;
    vm.str_pos_bytes = 0;
}

const uint32_t *pyl_str_pos_offsets(VM &vm, Str *s) {
    if (!s || !(s->h.marked & GC_STR_SIDE))
        return nullptr;
    const uint32_t slot = (uint32_t)(((uintptr_t)s >> 4) & 3u);
    if (vm.str_pos_gen && vm.str_pos_cache_tag[slot] == vm.str_pos_gen && vm.str_pos_cache_s[slot] == s)
        return vm.str_pos_cache_offs[slot];
    bool found = false;
    StrPosEnt *e = str_pos_slot(vm, s, &found);
    const uint32_t *res = (found && e && e->stride == 1) ? e->offs : nullptr;
    if (res && vm.str_pos_gen) {
        vm.str_pos_cache_tag[slot] = vm.str_pos_gen;
        vm.str_pos_cache_s[slot] = s;
        vm.str_pos_cache_offs[slot] = res;
    }
    return res;
}

uint32_t pyl_str_cplen_vm(VM &vm, Str *s) {
    (void)vm;
    if (s->h.marked & GC_ASCII)
        return s->len;
    // 非 ASCII 串：尾部码点长度槽（pyl.h）。槽值 0 = 尚未计算 → 慢路径算好写回。
    // str_cplen_slow 是纯循环（不分配、不过安全点），计算与写槽之间 s 不会失效，也无需写屏障（I6）；
    // 槽在对象内、h.size 覆盖范围内，随 GC 搬迁。
    if (pyl_str_has_cp_slot(s)) {
        const uint32_t v = pyl_str_cp_slot_get(s);
        if (v)
            return v;
        const uint32_t n = str_cplen_slow(s);
        pyl_str_cp_slot_set(s, n);
        return n;
    }
    return str_cplen_slow(s); // 防御回退：分配点漏了槽（has_cp_slot 的注释）
}

// 自动惰性步进检查点索引（stride = 32）：长非 ASCII 串首次随机定位/切片/搜索时建表，
// 仅记录每 32 个码点的字节偏移（内存约占 3–4%），失败静默回退线性扫描（不抛错）。
static StrPosEnt *str_pos_ensure_stride(VM &vm, Str *s) {
    if (!s || (s->h.marked & GC_ASCII))
        return nullptr;
    if (s->h.marked & GC_STR_SIDE) {
        bool found = false;
        StrPosEnt *e = str_pos_slot(vm, s, &found);
        return (found && e && e->offs) ? e : nullptr;
    }
    if (s->len < STR_POS_AUTO_MIN_BYTES)
        return nullptr;
    const uint32_t cplen = pyl_str_cplen_vm(vm, s);
    if (cplen == s->len)
        return nullptr;
    uint64_t uid = 0;
    try {
        uid = gc_obj_uid(vm, (GCObject *)s);
    } catch (...) {
        vm.err_pending = 0;
        vm.err = VAL_NONE;
        return nullptr;
    }
    if (!str_pos_make_room(vm, 1))
        return nullptr;
    const uint32_t n = str_pos_offs_count(cplen, STR_POS_AUTO_STRIDE);
    const size_t bytes = (size_t)n * sizeof(uint32_t);
    uint32_t *offs = (uint32_t *)gc_block_alloc(vm, bytes);
    if (!offs)
        return nullptr;
    const char *p = s->data;
    const char *end = s->data + s->len;
    for (uint32_t cp = 0; cp < cplen; cp++) {
        if ((cp & (STR_POS_AUTO_STRIDE - 1u)) == 0)
            offs[cp >> 5] = (uint32_t)(p - s->data);
        uint32_t adv;
        utf8_decode(p, end, &adv);
        p += adv;
    }
    offs[n - 1] = s->len;
    if (!str_pos_insert(vm, s, uid, cplen, STR_POS_AUTO_STRIDE, offs))
        return nullptr;
    s->h.marked |= GC_STR_SIDE;
    if (vm.gc.heap)
        vm.gc.heap->pin_forever((GCObject *)s);
    gc_payload_add(vm, bytes);
    vm.str_pos_bytes += bytes;
    bool found = false;
    StrPosEnt *e = str_pos_slot(vm, s, &found);
    return (found && e) ? e : nullptr;
}

uint32_t pyl_str_cp_to_byte_vm(VM &vm, Str *s, uint32_t cps) {
    if (s->h.marked & GC_ASCII)
        return cps < s->len ? cps : s->len;
    if (StrPosEnt *e = str_pos_ensure_stride(vm, s)) {
        if (cps >= e->cplen)
            return s->len;
        if (e->stride <= 1)
            return e->offs[cps];
        uint32_t bo = e->offs[cps >> 5];
        uint32_t rem = cps & (STR_POS_AUTO_STRIDE - 1u);
        const char *p = s->data + bo;
        const char *end = s->data + s->len;
        while (rem > 0 && p < end) {
            uint32_t adv;
            utf8_decode(p, end, &adv);
            p += adv;
            rem--;
        }
        return (uint32_t)(p - s->data);
    }
    return pyl_str_cp_to_byte(s, cps);
}

uint32_t pyl_str_byte_to_cp_vm(VM &vm, Str *s, uint32_t byte_off) {
    if (byte_off > s->len)
        byte_off = s->len;
    if (s->h.marked & GC_ASCII)
        return byte_off;
    if (StrPosEnt *e = str_pos_ensure_stride(vm, s)) {
        if (byte_off == s->len)
            return e->cplen;
        if (e->stride <= 1)
            return (uint32_t)(std::lower_bound(e->offs, e->offs + e->cplen + 1, byte_off) - e->offs);
        const uint32_t n = str_pos_offs_count(e->cplen, e->stride);
        const uint32_t *it = std::upper_bound(e->offs, e->offs + n, byte_off);
        const uint32_t blk = (it > e->offs) ? (uint32_t)(it - e->offs - 1) : 0u;
        uint32_t cp = blk << 5;
        const char *p = s->data + e->offs[blk];
        const char *target = s->data + byte_off;
        const char *end = s->data + s->len;
        while (p < target && p < end) {
            uint32_t adv;
            utf8_decode(p, end, &adv);
            p += adv;
            cp++;
        }
        return cp;
    }
    uint32_t cp = 0;
    const char *p = s->data, *target = s->data + byte_off, *end = s->data + s->len;
    while (p < target && p < end) {
        uint32_t adv;
        utf8_decode(p, end, &adv);
        p += adv;
        cp++;
    }
    return cp;
}

void pyl_str_pos_check(VM &vm) {
#ifdef PYLUA_APICHECK
    // 码点长度槽不变量（对全部 T_STR，与侧表是否启用无关）：
    //   I4 非 ASCII 串必带槽——h.size 是对齐后的分配大小，短串的对齐填充可能掩盖漏分配；
    //      两段式建串另有 STR_DBG_NO_CP_SLOT 在 pyl_str_finalize 精确拦截；
    //   I5 槽值为 0（尚未计算）或等于实际码点数（容错解码口径）。
    if (vm.gc.heap) {
        vm.gc.heap->for_each_object(
            [](void *, GCObject *o) {
                if (o->tt != T_STR)
                    return;
                Str *s = (Str *)o;
                if (s->h.marked & GC_ASCII)
                    return;
                if ((size_t)s->h.size < pyl_str_alloc_size(s->len, true)) {
                    fprintf(stderr, "[apicheck] str_pos check failed: non-ASCII Str without cp slot (%p)\n", (void *)s);
                    abort();
                }
                const uint32_t v = pyl_str_cp_slot_get(s);
                if (v && v != str_cplen_slow(s)) {
                    fprintf(stderr, "[apicheck] str_pos check failed: cp slot %u != actual cplen (%p)\n", v,
                            (void *)s);
                    abort();
                }
            },
            nullptr);
    }
    auto fail = [](const char *what, const void *p) {
        fprintf(stderr, "[apicheck] str_pos check failed: %s (%p)\n", what, p);
        abort();
    };
    const uint32_t cap = vm.str_pos_cap;
    if (!cap) {
        if (vm.str_pos || vm.str_pos_n || vm.str_pos_tomb || vm.str_pos_bytes)
            fail("empty table with nonzero state", nullptr);
        return;
    }
    if (!vm.str_pos)
        fail("cap nonzero but table null", nullptr);
    if ((cap & (cap - 1u)) != 0 || cap > (1u << 28))
        fail("cap not power of two", nullptr);
    if ((uint64_t)(vm.str_pos_n + vm.str_pos_tomb) * 2 > (uint64_t)cap)
        fail("load > 50%", nullptr);
    uint32_t live = 0, tomb = 0;
    size_t bytes = 0;
    for (uint32_t i = 0; i < cap; i++) {
        StrPosEnt &e = vm.str_pos[i];
        if (!e.s)
            continue;
        if ((uintptr_t)e.s == STR_POS_TOMB) {
            tomb++;
            continue;
        }
        live++;
        Str *s = e.s;
        if (s->h.tt != T_STR)
            fail("entry key not str", s);
        if (!(s->h.marked & GC_STR_SIDE))
            fail("entry key flag clear", s);
        if (!e.offs)
            fail("entry offs null", s);
        if (e.uid == 0)
            fail("entry uid zero", s);
        if (e.uid != gc_obj_uid_peek(vm, (GCObject *)s))
            fail("entry uid mismatch", s);
        if (e.cplen != str_cplen_slow(s))
            fail("entry cplen mismatch", s);
        if (e.stride != 1 && e.stride != STR_POS_AUTO_STRIDE)
            fail("invalid stride", s);
        const uint32_t n = str_pos_offs_count(e.cplen, e.stride);
        if (e.offs[0] != 0)
            fail("offs[0] != 0", s);
        if (e.offs[n - 1] != s->len)
            fail("offs[end] != len", s);
        const char *p = s->data, *end = s->data + s->len;
        for (uint32_t k = 0; k < e.cplen; k++) {
            if (e.stride == 1) {
                uint32_t adv;
                utf8_decode(p, end, &adv);
                if (e.offs[k] != (uint32_t)(p - s->data) || e.offs[k + 1] <= e.offs[k] || e.offs[k + 1] - e.offs[k] != adv)
                    fail("offs invalid / not boundary", s);
                p += adv;
            } else {
                if ((k & (STR_POS_AUTO_STRIDE - 1u)) == 0 && e.offs[k >> 5] != (uint32_t)(p - s->data))
                    fail("stride offs invalid / not boundary", s);
                uint32_t adv;
                utf8_decode(p, end, &adv);
                p += adv;
            }
        }
        if (p != end)
            fail("offs did not cover data", s);
        bytes += str_pos_offs_bytes(e.cplen, e.stride);
    }
    if (live != vm.str_pos_n)
        fail("n mismatch", nullptr);
    if (tomb != vm.str_pos_tomb)
        fail("tomb mismatch", nullptr);
    if (bytes != vm.str_pos_bytes)
        fail("str_pos_bytes mismatch", nullptr);
    struct CheckCtx {
        VM *vm = nullptr;
        uint32_t flagged;
        bool bad;
    };
    CheckCtx ctx{&vm, 0, false};
    if (vm.gc.heap) {
        vm.gc.heap->for_each_object(
            [](void *p, GCObject *o) {
                CheckCtx *c = (CheckCtx *)p;
                if (!o || o->tt != T_STR)
                    return;
                Str *s = (Str *)o;
                if (!(s->h.marked & GC_STR_SIDE))
                    return;
                c->flagged++;
                bool found = false;
                StrPosEnt *e = str_pos_slot(*c->vm, s, &found);
                if (!found || !e || e->s != s)
                    c->bad = true;
            },
            &ctx);
    }
    if (ctx.bad)
        fail("flagged Str without entry", nullptr);
    if (ctx.flagged != live)
        fail("flagged count != entries", nullptr);
#else
    (void)vm;
#endif
}

// ---------------- bytes / bytearray ----
Bytes *pyl_bytes_concat(VM &vm, const void *a, uint32_t an, const void *b, uint32_t bn) {
    uint64_t n64 = (uint64_t)an + bn;
    if (n64 > 0x3FFFFFFFull)
        pyl_error(vm, EXC_OVERFLOW, "bytes too large");
    uint32_t n = (uint32_t)n64;
    Bytes *out = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + n);
    if (an)
        memcpy(out->data, a, an);
    if (bn)
        memcpy(out->data + an, b, bn);
    out->len = n;
    out->hash = 0;
    return out;
}

void bytearray_reserve(VM &vm, ByteArray *b, uint32_t need) {
    if (need <= b->cap)
        return;
    if (need > 0x7FFFFFFFu)
        pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
    if (!b->data && need <= bytearray_inline_cap(b)) { // 内联容量由对象实际分配大小推出
        b->data = b->inline_data;
        b->cap = bytearray_inline_cap(b);
        return;
    }
    const bool was_inline = b->data && b->data == b->inline_data;
    uint32_t nc = b->cap ? b->cap : 8;
    while (nc < need)
        nc *= 2;
    // 池内块（≤ GC_POOL_MAX）反正占满整个尺寸类：零头给容量
    if (nc <= GC_POOL_MAX) {
        const uint32_t u = gc_block_usable_size(vm, nc);
        if (u > nc)
            nc = u;
    }
    if (was_inline) {
        uint8_t *nb = (uint8_t *)gc_block_alloc_checked(vm, nc);
        if (b->size)
            memcpy(nb, b->data, b->size);
        b->data = nb;
        b->cap = nc;
        gc_payload_add(vm, nc); // 内联字节不计 payload，外置后计全量
        return;
    }
    b->data = (uint8_t *)gc_block_grow_checked(vm, b->data, b->cap, nc);
    gc_payload_add(vm, (size_t)nc - b->cap);
    b->cap = nc;
}

void bytearray_check_resize(VM &vm, const ByteArray *b) {
    if (b->exports)
        pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
}

void bytearray_push(VM &vm, ByteArray *b, uint8_t c) {
    if (b->exports) // append 恒变长——导出期直接禁（fresh/临时对象 exports=0 不受影响）
        bytearray_check_resize(vm, b);
    bytearray_reserve(vm, b, b->size + 1);
    b->data[b->size++] = c;
}

ByteArray *pyl_new_bytearray(VM &vm, const void *p, uint32_t n) {
    // 按长度构造：总大小 ≤ kByteArrayInlineMax 时数据整个放进对象（容量由分配大小推出，≥ n），
    // 否则默认对象（内联 36 字节）+ 外置块
    const size_t tail = offsetof(ByteArray, inline_data) + (size_t)n;
    const size_t want = sizeof(ByteArray) > tail ? sizeof(ByteArray) : tail;
    ByteArray *b = (ByteArray *)gc_alloc(vm, T_BYTEARRAY, want <= kByteArrayInlineMax ? want : sizeof(ByteArray));
    b->data = nullptr;
    b->size = b->cap = 0;
    b->exports = 0; // 导出计数（本次轮 memoryview；gc_alloc 不清零）——唯一创建点
    if (n) {
        bytearray_reserve(vm, b, n);
        memcpy(b->data, p, n);
        b->size = n;
    }
    return b;
}

// 内容访问统一走 pyl.h 的 v_bl_data/v_bl_len
bool bytes_content_eq(Value a, Value b) {
    uint32_t an = v_bl_len(a), bn = v_bl_len(b);
    if (an != bn)
        return false;
    return pyl_bytes_equal((const char *)v_bl_data(a), (const char *)v_bl_data(b), an);
}
int bytes_content_cmp(Value a, Value b) {
    uint32_t an = v_bl_len(a), bn = v_bl_len(b);
    uint32_t mn = an < bn ? an : bn;
    int c = mn ? memcmp(v_bl_data(a), v_bl_data(b), mn) : 0;
    if (c)
        return c < 0 ? -1 : 1;
    return an < bn ? -1 : an > bn ? 1 : 0;
}

} // namespace pyl

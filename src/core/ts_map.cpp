// ts_map.cpp — thread_shared SharedMap 实现
#include "thread_shared_internal.h"

namespace pyl {
Value n_ts_create_map(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "create_map() missing required arguments");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "create_map() takes at most 3 arguments (%d given)", nargs);
    int64_t req_buckets = 0, arena_size = 0;
    if (!v_as_int64(vm, TSARG(0), &req_buckets))
        pyl_error(vm, EXC_TYPE, "map capacity must be an integer");
    if (!v_as_int64(vm, TSARG(1), &arena_size))
        pyl_error(vm, EXC_TYPE, "map arena_size must be an integer");
    if (req_buckets < 1 || req_buckets > (1 << 20))
        pyl_error(vm, EXC_VALUE, "map capacity must be in [1, 2^20]");
    uint32_t bucket_cap = 1;
    while ((int64_t)bucket_cap < req_buckets)
        bucket_cap <<= 1;
    if (arena_size < 64 || arena_size > 0x7FFFFFFFll)
        pyl_error(vm, EXC_VALUE, "map arena_size must be in [64, 2^31-1]");
    uint64_t arena_off = align_up64((uint64_t)TS_MAP_BUCKETS_OFF + (uint64_t)bucket_cap * TS_MAP_BUCKET_SIZE, 64);
    uint64_t data_bytes = arena_off + (uint64_t)arena_size;
    Value nv = nargs >= 3 ? TSARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_map");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_map");
    SharedObj *s = (SharedObj *)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
    ts_handle_clear(s);
    ThreadSharedRegion *r =
        ts_alloc_region(vm, SHARED_KIND_MAP, 1, bucket_cap, 0, 0, 0, data_bytes, has_name ? nm : nullptr);
    r->tc = 'B';
    uint8_t *base = (uint8_t *)r + r->data_off;
    *(uint64_t *)(base + TS_MAP_BUMP_OFF) = arena_off; // 初始 bump=arena 起点
    ts_register_region(vm, r, has_name);
    ts_handle_fill(s, r);
    return v_ptrv(s);
}


// ---------------- SharedMap（固定容量桶表 + 共享 Arena + 单自旋锁） ----------------
static void ts_map_bytes_arg(VM &vm, Value v, const uint8_t **p, uint32_t *n, const char *who, const char *what) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
        Str *s = (Str *)v_ptr(v);
        *p = (const uint8_t *)s->data;
        *n = s->len;
        return;
    }
    if (v_is_ptr(v) && (v_ptr(v)->tt == T_BYTES || v_ptr(v)->tt == T_BYTEARRAY || v_ptr(v)->tt == T_MEMVIEW)) {
        if (!pyl_buffer_view(vm, v, p, n))
            pyl_error(vm, EXC_TYPE, "%s %s must be bytes-like", who, what);
        return;
    }
    pyl_error(vm, EXC_TYPE, "%s %s must be str or bytes-like, not %s", who, what, pyl_type_name(vm, v));
}

static SharedObj *ts_map_from_value(VM &vm, Value bv, const char *who) {
    if (!(v_is_ptr(bv) && v_ptr(bv)->tt == T_SHARED))
        pyl_error(vm, EXC_TYPE, "%s requires a thread_shared Block", who);
    SharedObj *s = (SharedObj *)v_ptr(bv);
    if (s->kind != SHARED_KIND_MAP)
        pyl_error(vm, EXC_TYPE, "%s requires a SharedMap block", who);
    return s;
}

uint64_t ts_map_arena_off(const ThreadSharedRegion *r) {
    return align_up64((uint64_t)TS_MAP_BUCKETS_OFF + (uint64_t)r->elem_count * TS_MAP_BUCKET_SIZE, 64);
}

struct TsMapLock {
    uint8_t *base;
    explicit TsMapLock(uint8_t *b) : base(b) {
        std::atomic_ref<uint32_t> lk(*reinterpret_cast<uint32_t *>(base + TS_MAP_LOCK_OFF));
        int spins = 0;
        while (lk.exchange(1u, std::memory_order_acquire) != 0) {
            while (lk.load(std::memory_order_relaxed) != 0) {
                if (++spins > 64) {
                    std::this_thread::yield();
                    spins = 0;
                }
            }
        }
    }
    ~TsMapLock() {
        std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t *>(base + TS_MAP_LOCK_OFF))
            .store(0u, std::memory_order_release);
    }
    TsMapLock(const TsMapLock &) = delete;
    TsMapLock &operator=(const TsMapLock &) = delete;
};

static uint32_t ts_map_hash(const uint8_t *p, uint32_t n) {
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return (uint32_t)(h ^ (h >> 32));
}

static inline TsMapBucket *ts_map_bucket(SharedObj *s, uint32_t idx) {
    return (TsMapBucket *)(s->data + TS_MAP_BUCKETS_OFF + (size_t)idx * TS_MAP_BUCKET_SIZE);
}

static TsMapBucket *ts_map_find_locked(SharedObj *s, const uint8_t *k, uint32_t kl, uint32_t hash) {
    ThreadSharedRegion *r = ts_region_of(s);
    uint32_t cap = r->elem_count;
    uint32_t mask = cap - 1;
    uint32_t idx = hash & mask;
    for (uint32_t n = 0; n < cap; n++) {
        TsMapBucket *b = ts_map_bucket(s, idx);
        if (b->state == TS_MAP_BUCKET_EMPTY)
            return nullptr;
        if (b->state == TS_MAP_BUCKET_OCCUPIED && b->hash == hash && b->key_len == kl &&
            (kl == 0 || memcmp(s->data + b->key_off, k, kl) == 0))
            return b;
        idx = (idx + 1) & mask;
    }
    return nullptr;
}

static uint64_t ts_map_alloc_locked(SharedObj *s, uint32_t payload) {
    ThreadSharedRegion *r = ts_region_of(s);
    uint64_t need = align_up64(sizeof(TsMapBlock) + (uint64_t)payload, 8);
    if (need > 0xFFFFFFFFull)
        return 0;
    uint8_t *ctrl = s->data;
    uint64_t prev = 0;
    uint64_t cur = *(uint64_t *)(ctrl + TS_MAP_FREE_OFF);
    while (cur) {
        TsMapBlock *b = (TsMapBlock *)(s->data + cur);
        if ((uint64_t)b->size >= need) {
            uint64_t next = b->next_free;
            if (prev == 0)
                *(uint64_t *)(ctrl + TS_MAP_FREE_OFF) = next;
            else
                ((TsMapBlock *)(s->data + prev))->next_free = (uint32_t)next;
            if ((uint64_t)b->size - need >= (uint64_t)(sizeof(TsMapBlock) + 8)) {
                uint64_t rem_off = cur + need;
                TsMapBlock *rem = (TsMapBlock *)(s->data + rem_off);
                rem->size = (uint32_t)((uint64_t)b->size - need);
                rem->next_free = (uint32_t)*(uint64_t *)(ctrl + TS_MAP_FREE_OFF);
                *(uint64_t *)(ctrl + TS_MAP_FREE_OFF) = rem_off;
                b->size = (uint32_t)need;
            }
            return cur;
        }
        prev = cur;
        cur = b->next_free;
    }
    uint64_t bump = *(uint64_t *)(ctrl + TS_MAP_BUMP_OFF);
    if (bump + need > r->data_bytes)
        return 0;
    *(uint64_t *)(ctrl + TS_MAP_BUMP_OFF) = bump + need;
    TsMapBlock *b = (TsMapBlock *)(s->data + bump);
    b->size = (uint32_t)need;
    b->next_free = 0;
    return bump;
}

static void ts_map_free_locked(SharedObj *s, uint64_t block_off) {
    if (!block_off)
        return;
    uint8_t *ctrl = s->data;
    TsMapBlock *b = (TsMapBlock *)(s->data + block_off);
    b->next_free = (uint32_t)*(uint64_t *)(ctrl + TS_MAP_FREE_OFF);
    *(uint64_t *)(ctrl + TS_MAP_FREE_OFF) = block_off;
}

// 0=ok, 1=arena full, 2=bucket table full
static int ts_map_set_locked(SharedObj *s, const uint8_t *k, uint32_t kl, const uint8_t *v, uint32_t vl) {
    ThreadSharedRegion *r = ts_region_of(s);
    uint32_t hash = ts_map_hash(k, kl);
    TsMapBucket *found = ts_map_find_locked(s, k, kl, hash);
    uint64_t payload = (uint64_t)kl + (uint64_t)vl;
    if (payload > 0xFFFFFFFFull)
        return 1;
    if (found) {
        // 同键更新：旧块容量足够时原地复用，避免"arena 刚好满时覆盖失败"（分配新块会临
        // 时翻倍占用）。写前先按外部源指针做 memmove 以兼容源值重叠。
        uint64_t old_block = found->key_off - sizeof(TsMapBlock);
        TsMapBlock *ob = (TsMapBlock *)(s->data + old_block);
        if ((uint64_t)payload + sizeof(TsMapBlock) <= (uint64_t)ob->size) {
            uint64_t key_off = old_block + sizeof(TsMapBlock);
            uint64_t val_off = key_off + kl;
            if (kl)
                memmove(s->data + key_off, k, kl);
            if (vl)
                memmove(s->data + val_off, v, vl);
            found->key_off = key_off;
            found->val_off = val_off;
            found->key_len = kl;
            found->val_len = vl;
            found->hash = hash;
            return 0;
        }
    }
    uint64_t blk = ts_map_alloc_locked(s, (uint32_t)payload);
    if (!blk)
        return 1;
    uint64_t key_off = blk + sizeof(TsMapBlock);
    uint64_t val_off = key_off + kl;
    if (kl)
        memcpy(s->data + key_off, k, kl);
    if (vl)
        memcpy(s->data + val_off, v, vl);
    if (found) {
        uint64_t old_block = found->key_off - sizeof(TsMapBlock);
        found->key_off = key_off;
        found->val_off = val_off;
        found->key_len = kl;
        found->val_len = vl;
        found->hash = hash;
        ts_map_free_locked(s, old_block);
        return 0;
    }
    uint32_t cap = r->elem_count;
    uint32_t mask = cap - 1;
    uint32_t idx = hash & mask;
    TsMapBucket *tomb = nullptr;
    TsMapBucket *target = nullptr;
    bool used_tomb = false;
    for (uint32_t n = 0; n < cap; n++) {
        TsMapBucket *b = ts_map_bucket(s, idx);
        if (b->state == TS_MAP_BUCKET_EMPTY) {
            if (tomb) {
                target = tomb;
                used_tomb = true;
            } else {
                target = b;
            }
            break;
        }
        if (b->state == TS_MAP_BUCKET_TOMB && !tomb)
            tomb = b;
        idx = (idx + 1) & mask;
    }
    if (!target && tomb) {
        target = tomb;
        used_tomb = true;
    }
    if (!target) {
        ts_map_free_locked(s, blk);
        return 2;
    }
    target->key_off = key_off;
    target->val_off = val_off;
    target->key_len = kl;
    target->val_len = vl;
    target->hash = hash;
    target->state = TS_MAP_BUCKET_OCCUPIED;
    uint8_t *ctrl = s->data;
    *(uint32_t *)(ctrl + TS_MAP_COUNT_OFF) += 1;
    if (used_tomb)
        *(uint32_t *)(ctrl + TS_MAP_TOMB_OFF) -= 1;
    return 0;
}

static bool ts_map_del_locked(SharedObj *s, const uint8_t *k, uint32_t kl, uint32_t hash) {
    TsMapBucket *b = ts_map_find_locked(s, k, kl, hash);
    if (!b)
        return false;
    uint64_t old_block = b->key_off - sizeof(TsMapBlock);
    b->state = TS_MAP_BUCKET_TOMB;
    b->key_off = 0;
    b->val_off = 0;
    b->key_len = 0;
    b->val_len = 0;
    b->hash = 0;
    *(uint32_t *)(s->data + TS_MAP_COUNT_OFF) -= 1;
    *(uint32_t *)(s->data + TS_MAP_TOMB_OFF) += 1;
    ts_map_free_locked(s, old_block);
    return true;
}

static void ts_map_clear_locked(SharedObj *s) {
    ThreadSharedRegion *r = ts_region_of(s);
    memset(s->data + TS_MAP_BUCKETS_OFF, 0, (size_t)r->elem_count * TS_MAP_BUCKET_SIZE);
    uint8_t *ctrl = s->data;
    *(uint32_t *)(ctrl + TS_MAP_COUNT_OFF) = 0;
    *(uint32_t *)(ctrl + TS_MAP_TOMB_OFF) = 0;
    *(uint64_t *)(ctrl + TS_MAP_BUMP_OFF) = ts_map_arena_off(r);
    *(uint64_t *)(ctrl + TS_MAP_FREE_OFF) = 0;
}

static void ts_le_put(uint8_t *out, uint64_t v, uint32_t n) {
    for (uint32_t i = 0; i < n; i++)
        out[i] = (uint8_t)(v >> (8 * i));
}
static uint64_t ts_le_get(const uint8_t *in, uint32_t n) {
    uint64_t v = 0;
    for (uint32_t i = 0; i < n; i++)
        v |= (uint64_t)in[i] << (8 * i);
    return v;
}
static int64_t ts_sext(uint64_t u, uint32_t n) {
    if (n >= 8)
        return (int64_t)u;
    uint64_t sign = 1ull << (n * 8 - 1);
    if (u & sign)
        u |= ~((1ull << (n * 8)) - 1ull);
    return (int64_t)u;
}
static uint64_t ts_mask_width(uint32_t n) { return n >= 8 ? ~0ull : ((1ull << (n * 8)) - 1ull); }
static double ts_f32_get(const uint8_t *p) {
    uint32_t b = (uint32_t)ts_le_get(p, 4);
    float f;
    memcpy(&f, &b, 4);
    return (double)f;
}
static void ts_f32_put(uint8_t *p, double d) {
    float f = (float)d;
    uint32_t b;
    memcpy(&b, &f, 4);
    ts_le_put(p, b, 4);
}
static double ts_f64_get(const uint8_t *p) {
    uint64_t b = ts_le_get(p, 8);
    double d;
    memcpy(&d, &b, 8);
    return d;
}
static void ts_f64_put(uint8_t *p, double d) {
    uint64_t b;
    memcpy(&b, &d, 8);
    ts_le_put(p, b, 8);
}

static uint64_t ts_u64_arg(VM &vm, Value v, const char *who, const char *what) {
    if (v_is_bigint(v)) {
        uint64_t u = 0;
        if (!bi_as_u64((BigInt *)v_ptr(v), &u))
            pyl_error(vm, EXC_VALUE, "%s %s out of range for 8-byte unsigned int", who, what);
        return u;
    }
    int64_t x = 0;
    if (!v_as_int64(vm, v, &x))
        pyl_error(vm, EXC_TYPE, "%s %s must be an integer", who, what);
    if (x < 0)
        pyl_error(vm, EXC_VALUE, "%s %s out of range for 8-byte unsigned int", who, what);
    return (uint64_t)x;
}

Value ts_map_num_load_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint32_t width, uint8_t kind,
                                  const char *who) {
    MNEED(1, who);
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "%s() takes at most 2 arguments (%d given)", who, nargs - 1);
    Value defv = nargs >= 3 ? ARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &defv, kw, "default", who);
    int64_t idef = 0;
    double ddef = 0.0;
    uint64_t udef = 0;
    bool udef_big = false;
    if (defv != VAL_UNDEF && defv != VAL_NONE) {
        if (kind == 2) {
            if (!v_as_double(vm, defv, &ddef)) {
                if (v_is_bigint(defv))
                    pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
                pyl_error(vm, EXC_TYPE, "%s default must be a number", who);
            }
        } else if (kind == 1 && width == 8) {
            udef = ts_u64_arg(vm, defv, who, "default");
            udef_big = udef > (uint64_t)INT64_MAX;
        } else {
            if (!v_as_int64(vm, defv, &idef))
                pyl_error(vm, EXC_TYPE, "%s default must be an integer", who);
        }
    }
    SharedObj *s = ts_self_obj(vm, who, SHARED_KIND_MAP);
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    ts_map_bytes_arg(vm, ARG(1), &kp, &kl, who, "key");
    bool found = false, badlen = false;
    uint32_t bad_actual = 0;
    uint8_t tmp[8] = {0};
    {
        TsMapLock lk(s->data);
        TsMapBucket *b = ts_map_find_locked(s, kp, kl, ts_map_hash(kp, kl));
        if (b) {
            if (b->val_len != width) {
                badlen = true;
                bad_actual = b->val_len;
            } else {
                found = true;
                if (width)
                    memcpy(tmp, s->data + b->val_off, width);
            }
        }
    }
    if (badlen)
        pyl_error(vm, EXC_VALUE, "%s: stored value size %u != %u", who, bad_actual, width);
    if (!found) {
        if (kind == 2)
            return pyl_float(vm, ddef);
        if (kind == 1 && width == 8) {
            if (udef_big)
                return v_ptrv(bi_from_u64(vm, udef));
            return pyl_int(vm, (int64_t)udef);
        }
        return pyl_int(vm, idef);
    }
    if (kind == 2)
        return pyl_float(vm, width == 4 ? ts_f32_get(tmp) : ts_f64_get(tmp));
    uint64_t u = ts_le_get(tmp, width);
    if (kind == 0)
        return pyl_int(vm, ts_sext(u, width));
    if (width == 8 && u > (uint64_t)INT64_MAX)
        return v_ptrv(bi_from_u64(vm, u));
    return pyl_int(vm, (int64_t)u);
}

Value ts_map_num_store_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint32_t width, uint8_t kind,
                                   const char *who) {
    MNEED(1, who);
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "%s() takes 2 arguments (%d given)", who, nargs - 1);
    Value valv = nargs >= 3 ? ARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &valv, kw, "value", who);
    if (valv == VAL_UNDEF)
        pyl_error(vm, EXC_TYPE, "%s() missing required argument 'value'", who);
    uint8_t tmp[8] = {0};
    if (kind == 2) {
        double d = 0.0;
        if (!v_as_double(vm, valv, &d)) {
            if (v_is_bigint(valv))
                pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
            pyl_error(vm, EXC_TYPE, "%s value must be a real number", who);
        }
        if (width == 4)
            ts_f32_put(tmp, d);
        else
            ts_f64_put(tmp, d);
    } else if (kind == 1 && width == 8) {
        uint64_t u = ts_u64_arg(vm, valv, who, "value");
        ts_le_put(tmp, u, 8);
    } else {
        int64_t v = 0;
        if (!v_as_int64(vm, valv, &v))
            pyl_error(vm, EXC_TYPE, "%s value must be an integer", who);
        if (kind == 0) {
            int64_t lo, hi;
            if (width == 1) {
                lo = -128;
                hi = 127;
            } else if (width == 2) {
                lo = -32768;
                hi = 32767;
            } else if (width == 4) {
                lo = INT32_MIN;
                hi = INT32_MAX;
            } else {
                lo = INT64_MIN;
                hi = INT64_MAX;
            }
            if (v < lo || v > hi)
                pyl_error(vm, EXC_VALUE, "%s value out of range for %u-byte signed int", who, width);
        } else {
            if (v < 0 || (uint64_t)v > ts_mask_width(width))
                pyl_error(vm, EXC_VALUE, "%s value out of range for %u-byte unsigned int", who, width);
        }
        ts_le_put(tmp, (uint64_t)v & ts_mask_width(width), width);
    }
    SharedObj *s = ts_self_obj(vm, who, SHARED_KIND_MAP);
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    ts_map_bytes_arg(vm, ARG(1), &kp, &kl, who, "key");
    int rc = 0;
    {
        TsMapLock lk(s->data);
        rc = ts_map_set_locked(s, kp, kl, tmp, width);
    }
    if (rc == 1)
        pyl_error(vm, EXC_MEMORY, "shared map arena full");
    if (rc == 2)
        pyl_error(vm, EXC_MEMORY, "shared map bucket capacity full");
    return VAL_NONE;
}

Value ts_map_num_add_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint32_t width, uint8_t kind,
                                 const char *who) {
    MNEED(1, who);
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "%s() takes at most 2 arguments (%d given)", who, nargs - 1);
    Value deltav = nargs >= 3 ? ARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &deltav, kw, "delta", who);
    int64_t idelta = 1;
    double fdelta = 1.0;
    uint64_t udelta = 1;
    if (deltav != VAL_UNDEF && deltav != VAL_NONE) {
        if (kind == 2) {
            if (!v_as_double(vm, deltav, &fdelta)) {
                if (v_is_bigint(deltav))
                    pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
                pyl_error(vm, EXC_TYPE, "%s delta must be a real number", who);
            }
        } else if (kind == 1 && width == 8) {
            if (v_is_bigint(deltav)) {
                udelta = ts_u64_arg(vm, deltav, who, "delta");
            } else {
                if (!v_as_int64(vm, deltav, &idelta))
                    pyl_error(vm, EXC_TYPE, "%s delta must be an integer", who);
                udelta = (uint64_t)idelta;
            }
        } else {
            if (!v_as_int64(vm, deltav, &idelta))
                pyl_error(vm, EXC_TYPE, "%s delta must be an integer", who);
            udelta = (uint64_t)idelta;
        }
    }
    SharedObj *s = ts_self_obj(vm, who, SHARED_KIND_MAP);
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    ts_map_bytes_arg(vm, ARG(1), &kp, &kl, who, "key");
    bool found = false, badlen = false;
    uint32_t bad_actual = 0;
    uint64_t old_u = 0;
    double old_d = 0.0;
    uint8_t newb[8] = {0};
    int rc = 0;
    {
        TsMapLock lk(s->data);
        TsMapBucket *b = ts_map_find_locked(s, kp, kl, ts_map_hash(kp, kl));
        if (b) {
            if (b->val_len != width) {
                badlen = true;
                bad_actual = b->val_len;
            } else {
                found = true;
                uint8_t oldb[8] = {0};
                memcpy(oldb, s->data + b->val_off, width);
                if (kind == 2) {
                    old_d = width == 4 ? ts_f32_get(oldb) : ts_f64_get(oldb);
                    double nd = old_d + fdelta;
                    if (width == 4)
                        ts_f32_put(newb, nd);
                    else
                        ts_f64_put(newb, nd);
                } else {
                    old_u = ts_le_get(oldb, width);
                    uint64_t m = ts_mask_width(width);
                    uint64_t nb = (old_u + (udelta & m)) & m;
                    ts_le_put(newb, nb, width);
                }
                memcpy(s->data + b->val_off, newb, width);
            }
        } else {
            if (kind == 2) {
                if (width == 4)
                    ts_f32_put(newb, fdelta);
                else
                    ts_f64_put(newb, fdelta);
            } else {
                uint64_t m = ts_mask_width(width);
                ts_le_put(newb, udelta & m, width);
            }
            rc = ts_map_set_locked(s, kp, kl, newb, width);
        }
    }
    if (badlen)
        pyl_error(vm, EXC_VALUE, "%s: stored value size %u != %u", who, bad_actual, width);
    if (rc == 1)
        pyl_error(vm, EXC_MEMORY, "shared map arena full");
    if (rc == 2)
        pyl_error(vm, EXC_MEMORY, "shared map bucket capacity full");
    if (kind == 2)
        return pyl_float(vm, found ? old_d : 0.0);
    if (!found)
        return pyl_int(vm, 0);
    if (kind == 0)
        return pyl_int(vm, ts_sext(old_u, width));
    if (width == 8 && old_u > (uint64_t)INT64_MAX)
        return v_ptrv(bi_from_u64(vm, old_u));
    return pyl_int(vm, (int64_t)old_u);
}

// ---------------- SharedMap natives ----------------
Value m_ts_map_put(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "put");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "put() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "put", SHARED_KIND_MAP);
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    const uint8_t *vp = nullptr;
    uint32_t vl = 0;
    ts_map_bytes_arg(vm, ARG(1), &kp, &kl, "put", "key");
    ts_map_bytes_arg(vm, ARG(2), &vp, &vl, "put", "value");
    int rc = 0;
    {
        TsMapLock lk(s->data);
        rc = ts_map_set_locked(s, kp, kl, vp, vl);
    }
    if (rc == 1)
        pyl_error(vm, EXC_MEMORY, "shared map arena full");
    if (rc == 2)
        pyl_error(vm, EXC_MEMORY, "shared map bucket capacity full");
    return VAL_NONE;
}

Value m_ts_map_get(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(1, "get");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "get() takes at most 2 arguments (%d given)", nargs - 1);
    Value def = nargs >= 3 ? ARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &def, kw, "default", "get");
    if (def == VAL_UNDEF)
        def = VAL_NONE;
    return pyl_thread_shared_map_get(vm, MSELF, ARG(1), def, true);
}

Value m_ts_map_get_str(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(1, "get_str");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "get_str() takes at most 2 arguments (%d given)", nargs - 1);
    Value def = nargs >= 3 ? ARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &def, kw, "default", "get_str");
    if (def == VAL_UNDEF)
        def = VAL_NONE;
    Value r = pyl_thread_shared_map_get(vm, MSELF, ARG(1), VAL_UNDEF, true);
    if (r == VAL_UNDEF)
        return def;
    if (v_is_ptr(r) && v_ptr(r)->tt == T_BYTES) {
        Bytes *b = (Bytes *)v_ptr(r);
        Str *s =
            pyl_codec_decode(vm, (const uint8_t *)b->data, b->len, pyl_str_c(vm, "utf-8"), pyl_str_c(vm, "strict"));
        return v_ptrv(s);
    }
    return r;
}

Value m_ts_map_delete(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "delete");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "delete() takes 1 argument (%d given)", nargs - 1);
    return pyl_thread_shared_map_del(vm, MSELF, ARG(1)) ? VAL_TRUE : VAL_FALSE;
}

Value m_ts_map_contains(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "contains");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "contains() takes 1 argument (%d given)", nargs - 1);
    return pyl_thread_shared_map_contains(vm, MSELF, ARG(1)) ? VAL_TRUE : VAL_FALSE;
}

Value m_ts_map_size(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "size() takes no arguments");
    SharedObj *s = ts_self_obj(vm, "size", SHARED_KIND_MAP);
    uint64_t n = pyl_thread_shared_map_count(s);
    return pyl_int(vm, (int64_t)n);
}

Value m_ts_map_clear(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "clear() takes no arguments");
    SharedObj *s = ts_self_obj(vm, "clear", SHARED_KIND_MAP);
    TsMapLock lk(s->data);
    ts_map_clear_locked(s);
    return VAL_NONE;
}

static Value ts_map_list_impl(VM &vm, uint32_t args_base, int nargs, uint8_t which, const char *who) {
    (void)nargs;
    SharedObj *s = ts_self_obj(vm, who, SHARED_KIND_MAP);
    ThreadSharedRegion *r = ts_region_of(s);
    uint32_t cap = r->elem_count;
    // 锁内只拷贝原生字节快照；GC 对象分配全部移到锁外，避免持锁触发 GC/终结器重入
    std::vector<std::pair<std::string, std::string>> snap;
    {
        TsMapLock lk(s->data);
        for (uint32_t i = 0; i < cap; i++) {
            TsMapBucket *b = ts_map_bucket(s, i);
            if (b->state != TS_MAP_BUCKET_OCCUPIED)
                continue;
            std::string k((const char *)s->data + b->key_off, b->key_len);
            std::string v;
            if (which != 0)
                v.assign((const char *)s->data + b->val_off, b->val_len);
            snap.emplace_back(std::move(k), std::move(v));
        }
    }
    List *out = pyl_new_list(vm);
    for (auto &kv : snap) {
        if (which == 0) {
            Bytes *kb = pyl_new_bytes(vm, kv.first.data(), (uint32_t)kv.first.size());
            list_push(vm, out, v_ptrv(kb));
        } else if (which == 1) {
            Bytes *vb = pyl_new_bytes(vm, kv.second.data(), (uint32_t)kv.second.size());
            list_push(vm, out, v_ptrv(vb));
        } else {
            Bytes *kb = pyl_new_bytes(vm, kv.first.data(), (uint32_t)kv.first.size());
            Bytes *vb = pyl_new_bytes(vm, kv.second.data(), (uint32_t)kv.second.size());
            Value kv2[2] = {v_ptrv(kb), v_ptrv(vb)};
            Tuple *t = pyl_new_tuple(vm, kv2, 2);
            list_push(vm, out, v_ptrv(t));
        }
    }
    return v_ptrv(out);
}

Value m_ts_map_keys(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "keys() takes no arguments");
    return ts_map_list_impl(vm, args_base, nargs, 0, "keys");
}
Value m_ts_map_values(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "values() takes no arguments");
    return ts_map_list_impl(vm, args_base, nargs, 1, "values");
}
Value m_ts_map_items(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "items() takes no arguments");
    return ts_map_list_impl(vm, args_base, nargs, 2, "items");
}

#define TS_MAP_NUM_FUNCS(TAG, WIDTH, KIND)                                                                             \
    Value m_ts_map_load_##TAG(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {                                \
        return ts_map_num_load_impl(vm, ab, nargs, kw, (WIDTH), (KIND), "load_" #TAG);                                 \
    }                                                                                                                  \
    Value m_ts_map_store_##TAG(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {                               \
        return ts_map_num_store_impl(vm, ab, nargs, kw, (WIDTH), (KIND), "store_" #TAG);                               \
    }                                                                                                                  \
    Value m_ts_map_add_##TAG(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {                                 \
        return ts_map_num_add_impl(vm, ab, nargs, kw, (WIDTH), (KIND), "add_" #TAG);                                   \
    }

TS_MAP_NUM_FUNCS(i8, 1, 0)
TS_MAP_NUM_FUNCS(i16, 2, 0)
TS_MAP_NUM_FUNCS(i32, 4, 0)
TS_MAP_NUM_FUNCS(i64, 8, 0)
TS_MAP_NUM_FUNCS(u8, 1, 1)
TS_MAP_NUM_FUNCS(u16, 2, 1)
TS_MAP_NUM_FUNCS(u32, 4, 1)
TS_MAP_NUM_FUNCS(u64, 8, 1)
TS_MAP_NUM_FUNCS(f32, 4, 2)
TS_MAP_NUM_FUNCS(f64, 8, 2)

#undef TS_MAP_NUM_FUNCS

uint64_t pyl_thread_shared_map_count(SharedObj *s) {
    if (!s || s->kind != SHARED_KIND_MAP || !s->data)
        return 0;
    TsMapLock lk(s->data);
    return *(uint32_t *)(s->data + TS_MAP_COUNT_OFF);
}

Value pyl_thread_shared_map_get(VM &vm, Value block, Value key, Value def, bool has_def) {
    SharedObj *s = ts_map_from_value(vm, block, "get");
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    ts_map_bytes_arg(vm, key, &kp, &kl, "get", "key");
    bool found = false;
    std::string val;
    {
        TsMapLock lk(s->data);
        TsMapBucket *b = ts_map_find_locked(s, kp, kl, ts_map_hash(kp, kl));
        if (b) {
            found = true;
            val.assign((const char *)s->data + b->val_off, b->val_len);
        }
    }
    if (found) {
        // GC 分配放在锁外：避免持锁期间触发 GC/终结器重入共享表
        Bytes *by = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (uint32_t)val.size());
        by->len = (uint32_t)val.size();
        by->hash = 0;
        if (!val.empty())
            memcpy(by->data, val.data(), val.size());
        return v_ptrv(by);
    }
    if (!has_def) {
        Str *r = pyl_repr(vm, key);
        pyl_error(vm, EXC_KEY, "%s", r->data);
    }
    return def;
}

void pyl_thread_shared_map_set(VM &vm, Value block, Value key, Value value) {
    SharedObj *s = ts_map_from_value(vm, block, "put");
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    const uint8_t *vp = nullptr;
    uint32_t vl = 0;
    ts_map_bytes_arg(vm, key, &kp, &kl, "put", "key");
    ts_map_bytes_arg(vm, value, &vp, &vl, "put", "value");
    int rc = 0;
    {
        TsMapLock lk(s->data);
        rc = ts_map_set_locked(s, kp, kl, vp, vl);
    }
    if (rc == 1)
        pyl_error(vm, EXC_MEMORY, "shared map arena full");
    if (rc == 2)
        pyl_error(vm, EXC_MEMORY, "shared map bucket capacity full");
}

bool pyl_thread_shared_map_del(VM &vm, Value block, Value key) {
    SharedObj *s = ts_map_from_value(vm, block, "delete");
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    ts_map_bytes_arg(vm, key, &kp, &kl, "delete", "key");
    bool ok = false;
    {
        TsMapLock lk(s->data);
        ok = ts_map_del_locked(s, kp, kl, ts_map_hash(kp, kl));
    }
    return ok;
}

bool pyl_thread_shared_map_contains(VM &vm, Value block, Value key) {
    SharedObj *s = ts_map_from_value(vm, block, "contains");
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    ts_map_bytes_arg(vm, key, &kp, &kl, "contains", "key");
    bool found = false;
    {
        TsMapLock lk(s->data);
        found = ts_map_find_locked(s, kp, kl, ts_map_hash(kp, kl)) != nullptr;
    }
    return found;
}

} // namespace pyl

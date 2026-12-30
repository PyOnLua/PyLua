// obj_slice.cpp — 切片归一化、快路径切片读取与序列切片赋值/删除
#include "object_internal.h"

namespace pyl {

void slice_bounds(VM &vm, int64_t len, Handle<Slice> hs, int64_t *out_lo, int64_t *out_hi, int64_t *out_st) {
    Root<Slice> s(vm, hs.value());
    static const char *MUST_INT = "slice indices must be integers or have an __index__ method";
    Root<Value> ps(vm, v_ptrv(s)); // 分量 __index__ 可跑用户代码：Slice 自身可能被搬迁
    int64_t step = 1;
    if (!v_is_none(s->step)) {
        if (!v_as_int64(vm, s->step, &step))
            pyl_error(vm, EXC_TYPE, "%s", MUST_INT);

        if (step == 0)
            pyl_error(vm, EXC_VALUE, "slice step cannot be zero");
    }
    int64_t lo, hi;
    if (v_is_none(s->start)) {
        lo = (step > 0) ? 0 : len - 1;
    } else {
        if (!v_as_int64(vm, s->start, &lo))
            pyl_error(vm, EXC_TYPE, "%s", MUST_INT);

        if (lo < 0)
            lo += len;
    }
    if (v_is_none(s->stop)) {
        hi = (step > 0) ? len : -1;
    } else {
        if (!v_as_int64(vm, s->stop, &hi))
            pyl_error(vm, EXC_TYPE, "%s", MUST_INT);

        if (hi < 0)
            hi += len;
    }
    if (step > 0) {
        if (lo < 0)
            lo = 0;
        if (lo > len)
            lo = len;
        if (hi < 0)
            hi = 0;
        if (hi > len)
            hi = len;
    } else {
        if (lo < -1)
            lo = -1;
        if (lo > len - 1)
            lo = len - 1;
        if (hi < -1)
            hi = -1;
        if (hi > len - 1)
            hi = len - 1;
    }
    *out_lo = lo;
    *out_hi = hi;
    *out_st = step;
}

// slice.indices(length)（CPython slice.indices 同型）：复用上方钳位规约，返回 (start, stop, step)。
// 调用方已校验 length 为非负 int。
Value pyl_slice_indices(VM &vm, Handle<Slice> hs, int64_t len) {
    Root<Slice> s(vm, hs.value());
    int64_t lo, hi, st;
    slice_bounds(vm, len, ::pyl::root_arg(vm, s), &lo, &hi, &st);
    Value items[3] = {pyl_int(vm, lo), pyl_int(vm, hi), pyl_int(vm, st)};
    return v_ptrv(pyl_new_tuple(vm, items, 3));
}

// 切片元素个数
uint32_t slice_count(int64_t lo, int64_t hi, int64_t st) {
    if (st > 0) {
        if (lo >= hi)
            return 0;
        return (uint32_t)(((uint64_t)(hi - lo) - 1) / (uint64_t)st + 1);
    }
    if (lo <= hi)
        return 0;
    uint64_t ast = (uint64_t)(-(st + 1)) + 1;
    return (uint32_t)(((uint64_t)(lo - hi) - 1) / ast + 1);
}

// slice_container 的 UTF-8 偏移表属主：栈上 RAII 析构确定性释放（块分配器，兼容自定义分配器）
struct bslab_release_guard {
    VM &vm;
    char *p;
    size_t bytes;
    bslab_release_guard(VM &v, char *q, size_t b) : vm(v), p(q), bytes(b) {}
    ~bslab_release_guard() {
        if (p)
            gc_block_free(vm, p, bytes);
    }
    void release() { p = nullptr; }
    bslab_release_guard(const bslab_release_guard &) = delete;
    bslab_release_guard &operator=(const bslab_release_guard &) = delete;
};

// 步长切片的内联小拷贝：UTF-8 一个码点 1–4 字节，逐码点调 memcpy 的调用开销比拷贝本身贵一个数量级
// （1 万码点的反转曾因此要 50–90 µs）。其它长度（容错解码下非法序列的步长）回落 memcpy。
static inline void cp_copy(char *dst, const char *src, uint32_t n) {
    switch (n) {
        case 1: dst[0] = src[0]; break;
        case 2: dst[0] = src[0]; dst[1] = src[1]; break;
        case 3: dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; break;
        case 4: dst[0] = src[0]; dst[1] = src[1]; dst[2] = src[2]; dst[3] = src[3]; break;
        default: if (n) memcpy(dst, src, n);
    }
}

// ---- 精确内建切片快路（SLICE_GET 免 Slice 对象/免 pyl_getitem 分派；不跑用户代码） ----
static bool slice_opt_int(Value v, bool *has, int64_t *out) {
    if (v == VAL_NONE) {
        *has = false;
        return true;
    }
    if (v_is_int(v)) {
        *has = true;
        *out = v_int(v);
        return true;
    }
    if (v_is_ptr(v) && v_ptr(v)->tt == T_INT64) {
        *has = true;
        *out = ((Int64 *)v_ptr(v))->v;
        return true;
    }
    return false; // BigInt/float/自定义 __index__ 等：回退通用路径
}
// 与 slice_bounds 同语义（step 非 0，分量已确认是 int/None；无 VM/无回调/无根槽）。
static void slice_bounds_fast(int64_t len, bool has_lo, int64_t lo, bool has_hi, int64_t hi, int64_t step,
                              int64_t *out_lo, int64_t *out_hi) {
    if (!has_lo)
        lo = (step > 0) ? 0 : len - 1;
    else if (lo < 0)
        lo += len;
    if (!has_hi)
        hi = (step > 0) ? len : -1;
    else if (hi < 0)
        hi += len;
    if (step > 0) {
        if (lo < 0)
            lo = 0;
        if (lo > len)
            lo = len;
        if (hi < 0)
            hi = 0;
        if (hi > len)
            hi = len;
    } else {
        if (lo < -1)
            lo = -1;
        if (lo > len - 1)
            lo = len - 1;
        if (hi < -1)
            hi = -1;
        if (hi > len - 1)
            hi = len - 1;
    }
    *out_lo = lo;
    *out_hi = hi;
}
// str 切片核心（已钳位边界）：st==1 定长直建；步长/反转路径 64 位下标快路 + 去边界判断。
static Value slice_str_core_fast(VM &vm, Str *s, uint32_t cplen, int64_t lo, int64_t hi, int64_t st) {
    const bool ascii_src = (s->h.marked & GC_ASCII) != 0;
    if (st == 1) {
        if (hi <= lo)
            return v_ptrv(pyl_str_new(vm, "", 0, false));
        auto sub = [&](const char *q, uint32_t nb, uint32_t cps) -> Value {
            Str *r = pyl_str_alloc(vm, nb, !ascii_src);
            if (nb)
                memcpy(r->data, q, nb);
            bool ascii = ascii_src ? true : str_bytes_are_ascii(r->data, nb);
            return v_ptrv(pyl_str_finalize(vm, r, nb, ascii, cps));
        };
        if (s->h.marked & GC_STR_SIDE) {
            if (const uint32_t *offs = pyl_str_pos_offsets(vm, s))
                return sub(s->data + offs[(uint32_t)lo], offs[(uint32_t)hi] - offs[(uint32_t)lo],
                           (uint32_t)(hi - lo));
        }
        if (cplen == s->len)
            return sub(s->data + (size_t)lo, (uint32_t)(hi - lo), (uint32_t)(hi - lo));
        uint32_t b0 = pyl_str_cp_to_byte_vm(vm, s, (uint32_t)lo);
        uint32_t b1 = pyl_str_cp_to_byte_vm(vm, s, (uint32_t)hi);
        return sub(s->data + b0, b1 >= b0 ? (b1 - b0) : 0u, (uint32_t)(hi - lo));
    }
    const uint32_t scnt = slice_count(lo, hi, st);
    if (!scnt)
        return v_ptrv(pyl_str_new(vm, "", 0, false));
    const bool safe_mul = (scnt <= 1) || (st > -0x40000000ll && st < 0x40000000ll);
    auto idx_at = [&](uint32_t k) -> int64_t {
        return safe_mul ? lo + (int64_t)k * st : (int64_t)((__int128)lo + (__int128)k * (__int128)st);
    };
    if (ascii_src) { // 纯 ASCII：码点下标==字节偏移
        Str *out = pyl_str_alloc(vm, scnt, false);
        for (uint32_t k = 0; k < scnt; k++)
            out->data[k] = s->data[(size_t)idx_at(k)];
        return v_ptrv(pyl_str_finalize(vm, out, scnt, true));
    }
    if (s->h.marked & GC_STR_SIDE) {
        const uint32_t *offs = pyl_str_pos_offsets(vm, s);
        if (offs) {
            size_t total = 0;
            if (st == -1 && lo < (int64_t)cplen && (int64_t)scnt <= lo + 1) {
                total = offs[(uint32_t)lo + 1] - offs[(uint32_t)(lo + 1 - (int64_t)scnt)];
            } else {
                for (uint32_t k = 0; k < scnt; k++) {
                    uint32_t i = (uint32_t)idx_at(k);
                    total += offs[i + 1] - offs[i];
                }
            }
            if (total > 0x7FFFFFFFu)
                pyl_error(vm, EXC_MEMORY, "string too large");
            Str *out = pyl_str_alloc(vm, (uint32_t)total, true);
            uint32_t w = 0;
            for (uint32_t k = 0; k < scnt; k++) {
                uint32_t i = (uint32_t)idx_at(k);
                uint32_t b0 = offs[i], nb = offs[i + 1] - b0;
                cp_copy(out->data + w, s->data + b0, nb);
                w += nb;
            }
            bool ascii = str_bytes_are_ascii(out->data, w);
            return v_ptrv(pyl_str_finalize(vm, out, w, ascii, scnt));
        }
    }
    uint32_t cnt = cplen ? cplen : 1;
    size_t blk_bytes = (size_t)cnt * (sizeof(const char *) + sizeof(uint32_t));
    char *blk = (char *)gc_block_alloc_checked(vm, blk_bytes);
    bslab_release_guard bguard(vm, blk, blk_bytes);
    const char **offs = (const char **)blk;
    uint32_t *advs = (uint32_t *)(blk + (size_t)cnt * sizeof(const char *));
    const char *p = s->data, *e = s->data + s->len;
    for (uint32_t i = 0; i < cplen; i++) {
        offs[i] = p;
        uint32_t adv;
        utf8_decode(p, e, &adv);
        advs[i] = adv;
        p += adv;
    }
    size_t total = 0;
    for (uint32_t k = 0; k < scnt; k++)
        total += advs[(uint32_t)idx_at(k)];
    if (total > 0x7FFFFFFFu)
        pyl_error(vm, EXC_MEMORY, "string too large");
    Str *out = pyl_str_alloc(vm, (uint32_t)total, true);
    uint32_t w = 0;
    for (uint32_t k = 0; k < scnt; k++) {
        uint32_t i = (uint32_t)idx_at(k);
        cp_copy(out->data + w, offs[i], advs[i]);
        w += advs[i];
    }
    gc_block_free(vm, blk, blk_bytes);
    bguard.release();
    bool ascii = str_bytes_are_ascii(out->data, w);
    return v_ptrv(pyl_str_finalize(vm, out, w, ascii, scnt));
}

bool pyl_slice_get_fast(VM &vm, Value obj, Value start, Value stop, Value step, Value *out) {
    if (!v_is_ptr(obj))
        return false;
    const uint8_t tt = v_ptr(obj)->tt;
    if (tt != T_STR && tt != T_BYTES && tt != T_BYTEARRAY)
        return false;
    bool has_lo = false, has_hi = false, has_st = false;
    int64_t lo = 0, hi = 0, st = 1;
    if (!slice_opt_int(start, &has_lo, &lo) || !slice_opt_int(stop, &has_hi, &hi) ||
        !slice_opt_int(step, &has_st, &st))
        return false;
    if (!has_st)
        st = 1;
    if (st == 0)
        return false; // 通用路径抛 "slice step cannot be zero"
    if (tt == T_BYTES || tt == T_BYTEARRAY) {
        const uint32_t n = v_bl_len(obj);
        int64_t lo2, hi2;
        slice_bounds_fast((int64_t)n, has_lo, lo, has_hi, hi, st, &lo2, &hi2);
        const uint32_t cnt = slice_count(lo2, hi2, st);
        const uint8_t *src = v_bl_data(obj);
        if (tt == T_BYTES) {
            Bytes *b = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + cnt);
            b->len = cnt;
            b->hash = 0;
            if (cnt) {
                if (st == 1) {
                    memcpy(b->data, src + lo2, cnt);
                } else {
                    const bool safe_mul = (cnt <= 1) || (st > -0x40000000ll && st < 0x40000000ll);
                    for (uint32_t k = 0; k < cnt; k++) {
                        int64_t i = safe_mul ? lo2 + (int64_t)k * st
                                             : (int64_t)((__int128)lo2 + (__int128)k * (__int128)st);
                        b->data[k] = (char)src[i];
                    }
                }
            }
            *out = v_ptrv(b);
            return true;
        }
        ByteArray *ba = pyl_new_bytearray(vm, nullptr, 0);
        if (cnt) {
            bytearray_reserve(vm, ba, cnt);
            if (st == 1) {
                memcpy(ba->data, src + lo2, cnt);
            } else {
                const bool safe_mul = (cnt <= 1) || (st > -0x40000000ll && st < 0x40000000ll);
                for (uint32_t k = 0; k < cnt; k++) {
                    int64_t i = safe_mul ? lo2 + (int64_t)k * st
                                         : (int64_t)((__int128)lo2 + (__int128)k * (__int128)st);
                    ba->data[k] = src[i];
                }
            }
            ba->size = cnt;
        }
        *out = v_ptrv(ba);
        return true;
    }
    Str *s = (Str *)v_ptr(obj);
    const bool ascii_src = (s->h.marked & GC_ASCII) != 0;
    const uint32_t cplen = ascii_src ? s->len : pyl_str_cplen_vm(vm, s);
    int64_t lo2, hi2;
    slice_bounds_fast((int64_t)cplen, has_lo, lo, has_hi, hi, st, &lo2, &hi2);
    *out = slice_str_core_fast(vm, s, cplen, lo2, hi2, st);
    return true;
}

Value slice_container(VM &vm, Value obj, Slice *sl) {
    // 切片边界转换会跑 __index__：期间 obj 不得搬迁（items/n 在下面按值使用）
    MoveFreeze mf(vm);
    if (v_is_byteslike(obj)) { // 字节级切片（无码点表）→ 同型返回；先计数一次分配
        uint32_t n = v_bl_len(obj);
        int64_t lo, hi, st;
        slice_bounds(vm, (int64_t)n, ::pyl::root_arg(vm, sl), &lo, &hi, &st);
        uint32_t cnt = slice_count(lo, hi, st);
        const uint8_t *src = v_bl_data(obj);
        if (v_ptr(obj)->tt == T_BYTES) {
            Bytes *out = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + cnt);
            out->len = cnt;
            out->hash = 0;
            if (cnt) {
                if (st == 1) {
                    memcpy(out->data, src + lo, cnt); // 连续切片单次拷贝
                } else {
                    int64_t i = lo; // slice_bounds 已钳位：k < cnt 的下标必在 [0, n)
                    for (uint32_t k = 0; k < cnt; k++, i += st)
                        out->data[k] = (char)src[i];
                }
            }
            return v_ptrv(out);
        }
        ByteArray *out = pyl_new_bytearray(vm, nullptr, 0);
        if (cnt) {
            bytearray_reserve(vm, out, cnt);
            if (st == 1) {
                memcpy(out->data, src + lo, cnt);
            } else {
                int64_t i = lo;
                for (uint32_t k = 0; k < cnt; k++, i += st)
                    out->data[k] = src[i];
            }
            out->size = cnt;
        }
        return v_ptrv(out);
    }
    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_STR) {
        Str *s = (Str *)v_ptr(obj);
        const bool ascii_src = (s->h.marked & GC_ASCII) != 0;
        uint32_t cplen = ascii_src ? s->len : pyl_str_cplen_vm(vm, s);
        int64_t lo, hi, st;
        slice_bounds(vm, (int64_t)cplen, ::pyl::root_arg(vm, sl), &lo, &hi, &st);
        if (st == 1) {
            // 连续正向切片：只分配结果（旧版对整串解码并分配 12*len 的偏移表——长串单次切片即巨量内存）
            if (hi <= lo)
                return v_ptrv(pyl_str_new(vm, "", 0, false)); // b[5:2]：lo>hi 时 hi-lo 为负，直接空串
            // 顺手填值：连续切片的码点数 = hi-lo（slice_bounds 已把 lo/hi 钳到 [0, cplen]）
            auto sub = [&](const char *q, uint32_t nb) -> Value {
                if (ascii_src)
                    return v_ptrv(pyl_str_new_ascii(vm, q, nb));
                Str *r = pyl_str_new(vm, q, nb, false);
                pyl_str_cp_hint(r, (uint32_t)(hi - lo));
                return v_ptrv(r);
            };
            if (s->h.marked & GC_STR_SIDE) {
                if (const uint32_t *offs = pyl_str_pos_offsets(vm, s))
                    return sub(s->data + offs[(uint32_t)lo], offs[(uint32_t)hi] - offs[(uint32_t)lo]);
            }
            if (cplen == s->len) // 纯 ASCII：字节 == 码点，直达
                return sub(s->data + (size_t)lo, (uint32_t)(hi - lo));
            uint32_t b0 = pyl_str_cp_to_byte_vm(vm, s, (uint32_t)lo);
            uint32_t b1 = pyl_str_cp_to_byte_vm(vm, s, (uint32_t)hi);
            return sub(s->data + b0, b1 >= b0 ? (b1 - b0) : 0u);
        }
        // 步长切片：按定位方式分三路（纯 ASCII 直取 / 侧表查表 / 通用偏移表），结果都用 cp_copy 内联写
        if (s->h.marked & GC_ASCII) { // 纯 ASCII：码点下标==字节偏移，逐位置取单字节，免偏移表
            uint32_t scnt = slice_count(lo, hi, st);
            if (!scnt)
                return v_ptrv(pyl_str_new(vm, "", 0, false));
            Str *out = pyl_str_alloc(vm, scnt, false); // 源是 ASCII：结果必是 ASCII，无码点长度槽
            uint32_t w = 0;
            for (uint32_t k = 0; k < scnt; k++) {
                int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
                if (i < 0 || i >= (int64_t)s->len)
                    break;
                out->data[w++] = s->data[i];
            }
            return v_ptrv(pyl_str_finalize(vm, out, w, true));
        }
        if (s->h.marked & GC_STR_SIDE) {
            const uint32_t *offs = pyl_str_pos_offsets(vm, s);
            if (offs) {
                uint32_t scnt = slice_count(lo, hi, st);
                if (!scnt)
                    return v_ptrv(pyl_str_new(vm, "", 0, false));
                size_t total = 0;
                if (st == -1 && lo < (int64_t)cplen && (int64_t)scnt <= lo + 1) {
                    // 反转访问的是连续区间：两端查表即得总长，免逐位置累加
                    total = offs[(uint32_t)lo + 1] - offs[(uint32_t)(lo + 1 - (int64_t)scnt)];
                } else {
                    for (uint32_t k = 0; k < scnt; k++) {
                        int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
                        if (i < 0 || i >= (int64_t)cplen)
                            break;
                        total += (size_t)(offs[(uint32_t)i + 1] - offs[(uint32_t)i]);
                    }
                }
                if (total > 0x7FFFFFFFu)
                    pyl_error(vm, EXC_MEMORY, "string too large");
                Str *out = pyl_str_alloc(vm, (uint32_t)total, true);
                uint32_t w = 0, ncp = 0;
                for (uint32_t k = 0; k < scnt; k++) {
                    int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
                    if (i < 0 || i >= (int64_t)cplen)
                        break;
                    uint32_t b0 = offs[(uint32_t)i];
                    uint32_t nb = offs[(uint32_t)i + 1] - b0;
                    cp_copy(out->data + w, s->data + b0, nb);
                    w += nb;
                    ncp++;
                }
                // 顺手填值：结果的码点数 = 实际拷入的码点个数
                return v_ptrv(pyl_str_finalize(vm, out, w, str_bytes_are_ascii(out->data, w), ncp));
            }
        }
        uint32_t scnt = slice_count(lo, hi, st);
        if (!scnt)
            return v_ptrv(pyl_str_new(vm, "", 0, false));
        uint32_t cnt = cplen ? cplen : 1;
        size_t blk_bytes = (size_t)cnt * (sizeof(const char *) + sizeof(uint32_t));
        char *blk = (char *)gc_block_alloc_checked(vm, blk_bytes);
        // 下方建结果串可 OOM：偏移表由 RAII 属主确定性释放（块分配器，兼容自定义分配器）
        bslab_release_guard bguard(vm, blk, blk_bytes);
        const char **offs = (const char **)blk;
        uint32_t *advs = (uint32_t *)(blk + (size_t)cnt * sizeof(const char *));
        const char *p = s->data, *e = s->data + s->len;
        for (uint32_t i = 0; i < cplen; i++) {
            offs[i] = p;
            uint32_t adv;
            utf8_decode(p, e, &adv);
            advs[i] = adv;
            p += adv;
        }
        size_t total = 0;
        for (uint32_t k = 0; k < scnt; k++) {
            int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
            if (i < 0 || i >= (int64_t)cplen)
                break;
            total += advs[i];
        }
        if (total > 0x7FFFFFFFu)
            pyl_error(vm, EXC_MEMORY, "string too large");
        Str *out = pyl_str_alloc(vm, (uint32_t)total, true);
        uint32_t w = 0, ncp = 0;
        for (uint32_t k = 0; k < scnt; k++) {
            int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
            if (i < 0 || i >= (int64_t)cplen)
                break;
            cp_copy(out->data + w, offs[i], advs[i]);
            w += advs[i];
            ncp++;
        }
        gc_block_free(vm, blk, blk_bytes);
        blk = nullptr;
        bguard.release(); // 已手工释放，析构不再二次释放
        // 顺手填值：结果的码点数 = 实际拷入的码点个数
        return v_ptrv(pyl_str_finalize(vm, out, w, str_bytes_are_ascii(out->data, w), ncp));
    }
    Root<Value> pobj(vm, obj);
    auto seq_of = [&](const Value &v, Value **items, uint32_t *len) -> bool {
        if (!v_is_ptr(v))
            return false;
        GCObject *o = v_ptr(v);
        if (o->tt == T_LIST) {
            List *l = (List *)o;
            *items = l->items;
            *len = l->size;
            return true;
        }
        if (o->tt == T_TUPLE) {
            Tuple *t = (Tuple *)o;
            *items = t->items;
            *len = t->len;
            return true;
        }
        return false;
    };
    Value *items = nullptr; // R12：规范 §8 创建即 nullptr
    uint32_t n = 0;
    if (!seq_of(pobj.get(), &items, &n))
        pyl_error(vm, EXC_TYPE, "'%s' object is not sliceable", pyl_type_name(vm, pobj.get()));
    const bool is_tuple = v_ptr(pobj.get())->tt == T_TUPLE;
    int64_t lo, hi, st;
    slice_bounds(vm, (int64_t)n, ::pyl::root_arg(vm, sl), &lo, &hi, &st);
    // slice_bounds 可跑分量 __index__（用户代码/GC），重新取序列载荷与当前长度
    items = nullptr;
    if (!seq_of(pobj.get(), &items, &n))
        pyl_error(vm, EXC_TYPE, "'%s' object is not sliceable", pyl_type_name(vm, pobj.get()));
    if (st > 0) {
        if (lo < 0)
            lo = 0;
        if (lo > (int64_t)n)
            lo = (int64_t)n;
        if (hi < 0)
            hi = 0;
        if (hi > (int64_t)n)
            hi = (int64_t)n;
    } else {
        if (lo < -1)
            lo = -1;
        if (lo > (int64_t)n - 1)
            lo = (int64_t)n - 1;
        if (hi < -1)
            hi = -1;
        if (hi > (int64_t)n - 1)
            hi = (int64_t)n - 1;
    }
    uint32_t scnt = slice_count(lo, hi, st);
    uint32_t wrote = 0;
    if (is_tuple) {
        Tuple *t = pyl_new_tuple_n(vm, scnt);
        if (scnt) {
            if (st == 1) {
                memcpy(t->items, items + lo, (size_t)scnt * sizeof(Value));
                wrote = scnt;
            } else {
                for (uint32_t k = 0; k < scnt; k++) {
                    int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
                    if (i < 0 || i >= (int64_t)n)
                        break;
                    t->items[wrote++] = items[i];
                }
            }
            t->len = wrote;
            if (wrote && gc_fill_barrier_needed(vm, (GCObject *)t))
                for (uint32_t k = 0; k < wrote; k++)
                    gc_barrier_chunk(vm, (GCObject *)t, k >> 6, t->items[k]);
        }
        return v_ptrv(t);
    }
    List *out = pyl_new_list_n(vm, scnt);
    Root<List> pout(vm, out);
    if (scnt) {
        if (st == 1) {
            // 上面已把 lo/hi 钳到 [0,n]；scnt = hi-lo
            memcpy(pout->items, items + lo, (size_t)scnt * sizeof(Value));
            wrote = scnt;
        } else {
            for (uint32_t k = 0; k < scnt; k++) {
                int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
                if (i < 0 || i >= (int64_t)n)
                    break;
                pout->items[wrote++] = items[i];
            }
        }
        pout->size = wrote;
        if (wrote) {
            List *ol = (List *)v_ptr(pout.value());
            for (uint32_t k = 0; k < wrote; k++)
                gc_barrier_chunk(vm, (GCObject *)ol, k >> 6, ol->items[k]);
        }
    }
    return pout.value();
}

static inline void slice_reclamp(int64_t n, int64_t *lo, int64_t *hi, int64_t st) {
    if (st > 0) {
        if (*lo < 0)
            *lo = 0;
        if (*lo > n)
            *lo = n;
        if (*hi < 0)
            *hi = 0;
        if (*hi > n)
            *hi = n;
    } else {
        if (*lo < -1)
            *lo = -1;
        if (*lo > n - 1)
            *lo = n - 1;
        if (*hi < -1)
            *hi = -1;
        if (*hi > n - 1)
            *hi = n - 1;
    }
}

// ---------------- 切片赋值/删除（list） ----
void list_assign_slice(VM &vm, List *l, Slice *sl, Value val) {
    // 跨迭代/切片转换的裸指针窗口：本段只收集不搬迁（值物化与 __index__ 都可能 GC）
    MoveFreeze mf(vm);
    // sl 可能只被宿主的临时 Value 持有：迭代器回调里 gc.collect() 仍可回收（MoveFreeze 只禁
    // 搬迁不禁回收），故挂根；同族 bytearray_assign_slice / arr_assign_slice_impl 同款。
    Root<Slice> rsl(vm, sl);
    // 值物化为列表（可迭代；跨迭代挂根）
    Root<List> vals(vm, pyl_new_list(vm));
    {
        IterGuard ig(vm, val);
        Value out;
        while (true) {
            if (!ig.next(&out))
                break;
            list_push(vm, vals, out);
        }
    }
    int64_t lo, hi, st;
    slice_bounds(vm, (int64_t)l->size, ::pyl::root_arg(vm, rsl), &lo, &hi, &st);
    uint32_t n = l->size;
    slice_reclamp((int64_t)n, &lo, &hi, st);
    if (st == 1 && hi < lo)
        hi = lo; // CPython：ihigh < ilow 归一为 ilow（空正向区间=在 lo 处插入）
    if (st == 1) { // 连续区间替换：长度可变
        uint64_t keep_tail = n > (uint64_t)hi ? n - (uint64_t)hi : 0;
        uint64_t new_size = (uint64_t)lo + vals->size + keep_tail;
        if (new_size > 0x7FFFFFFFu)
            pyl_error(vm, EXC_OVERFLOW, "list too large");
        uint32_t need = (uint32_t)new_size;
        if (need > l->cap) { // 扩容（与 list_push 同倍增策略）
            uint32_t nc = l->cap ? l->cap : 8;
            while (nc < need)
                nc *= 2;
            list_grow(vm, l, nc);
        }
        if (keep_tail) // 尾段左/右移到新位置
            memmove(l->items + lo + vals->size, l->items + hi, keep_tail * sizeof(Value));
        for (uint32_t i = 0; i < vals->size; i++)
            l->items[lo + i] = vals->items[i];
        l->size = need;
        list_set_strat(l, LIST_STRAT_GENERIC);
        gc_barrier_holder(vm, (GCObject *)l); // 尾段移位/整表重排：全块标脏
        return;
    }
    // 步长切片：被替换槽位数必须与值数一致（Python 语义）区间为空（起止与方向矛盾，如 a[5:2:2]、a[2:5:-1]）时槽数为 0
    uint64_t slots = slice_count(lo, hi, st);
    if (slots != vals->size)
        pyl_error(vm, EXC_VALUE, "attempt to assign sequence of size %u to extended slice of size %llu", vals->size,
                  (unsigned long long)slots);
    list_set_strat(l, LIST_STRAT_GENERIC);
    for (uint64_t k = 0; k < slots; k++) {
        int64_t idx = lo + (int64_t)((__int128)k * (__int128)st);
        l->items[idx] = vals->items[k];
        gc_barrier_chunk(vm, (GCObject *)l, (uint32_t)idx >> 6, vals->items[k]);
    }
}

void list_del_slice(VM &vm, List *l, Slice *sl) {
    MoveFreeze mf(vm); // slice_bounds 的 __index__ 可能 GC：本段只收集不搬迁
    Root<Slice> rsl(vm, sl);
    int64_t lo, hi, st;
    slice_bounds(vm, (int64_t)l->size, ::pyl::root_arg(vm, rsl), &lo, &hi, &st);
    uint32_t n = l->size;
    slice_reclamp((int64_t)n, &lo, &hi, st);
    if (st == 1) { // 连续区间删除
        if (lo >= hi)
            return;
        memmove(l->items + lo, l->items + hi, (n - (uint32_t)hi) * sizeof(Value));
        l->size = (uint32_t)(n - (uint32_t)(hi - lo));
        gc_barrier_holder(vm, (GCObject *)l); // 尾段移位：全块标脏
        return;
    }
    // 步长删除：标记后压缩
    bool *drop = (bool *)gc_block_alloc_checked(vm, n ? n : 1);
    memset(drop, 0, n ? n : 1);
    uint32_t scnt = slice_count(lo, hi, st);
    for (uint32_t k = 0; k < scnt; k++) {
        int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
        if (i >= 0 && i < (int64_t)n)
            drop[i] = true;
    }
    uint32_t w = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!drop[i])
            l->items[w++] = l->items[i];
    }
    l->size = w;
    gc_barrier_holder(vm, (GCObject *)l); // 步长删除压缩移位：全块标脏
    gc_block_free(vm, drop, n ? n : 1);
}

// ---------------- bytearray 切片赋值/删除 ----
// 赋值源：bytes 族整段快路径 / int 迭代（元素 0..255；跨迭代挂根）
void bytearray_assign_slice(VM &vm, Value selfv, Handle<Slice> hsl, Value val) {
    Root<Slice> sl(vm, hsl.value());
    Root<Value> pb(vm, selfv); // bytearray 可搬：迭代/取值回调里会跑 GC
    Root<Value> rval(vm, val);
    Root<Slice> rsl(vm, sl.value());
    auto B = [&]() -> ByteArray * { return (ByteArray *)v_ptr(pb.get()); };
    uint32_t vlen;
    ByteArray *tmp = nullptr; // 迭代物化（bytes 族路径为 null，直读源）
    Root<Value> pin(vm, VAL_NONE);
    if (v_is_byteslike(rval.get()) && !(v_is_ptr(rval.get()) && v_ptr(rval.get()) == (GCObject *)B())) {
        vlen = v_bl_len(rval.get());
    } else {
        if (v_is_byteslike(rval.get())) {
            tmp = pyl_new_bytearray(vm, B()->data, B()->size);
            pin.rebind(v_ptrv(tmp));
        } else {
            tmp = pyl_new_bytearray(vm, nullptr, 0);
            pin.rebind(v_ptrv(tmp));
            IterGuard ig(vm, rval.get());
            Value out;
            while (true) {
                if (!ig.next(&out))
                    break;
                int64_t bv;
                if (!v_as_int64(vm, out, &bv) || bv < 0 || bv > 255)
                    pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
                bytearray_push(vm, (ByteArray *)v_ptr(pin.get()), (uint8_t)bv);
            }
        }
        vlen = ((ByteArray *)v_ptr(pin.get()))->size;
    }
    // 区间在右值物化之后按目标当前长度计算（同 list_assign_slice）：生成器回调里改了目标，不能再按陈旧的 lo/hi 写回
    int64_t lo, hi, st;
    slice_bounds(vm, (int64_t)B()->size, ::pyl::root_arg(vm, rsl), &lo, &hi, &st);
    uint32_t n = B()->size;
    slice_reclamp((int64_t)n, &lo, &hi, st);
    if (st == 1 && hi < lo)
        hi = lo;   // 同 list_assign_slice：空正向区间按插入处理
    if (st == 1) { // 连续区间替换：长度可变
        if (!tmp)
            vlen = v_bl_len(rval.get());
        uint64_t keep_tail = n > (uint64_t)hi ? n - (uint64_t)hi : 0;
        uint64_t new_size = (uint64_t)lo + vlen + keep_tail;
        if (new_size > 0x3FFFFFFF)
            pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
        uint32_t need = (uint32_t)new_size;
        if (need != n)
            bytearray_check_resize(vm, B()); // 本轮：同长赋值放行（CPython growth==0 同）
        bytearray_reserve(vm, B(), need ? need : 1);
        if (keep_tail)
            memmove(B()->data + lo + vlen, B()->data + hi, (size_t)keep_tail);
        const uint8_t *src = tmp ? ((ByteArray *)v_ptr(pin.get()))->data : v_bl_data(rval.get());
        if (vlen)
            memcpy(B()->data + lo, src, vlen);
        B()->size = need;
        return;
    }
    // 步长切片：槽数必须与值数一致；空区间槽数为 0（同 list_assign_slice）
    if (!tmp)
        vlen = v_bl_len(rval.get());
    uint64_t slots = slice_count(lo, hi, st);
    if (slots != vlen)
        pyl_error(vm, EXC_VALUE, "attempt to assign bytes of size %u to extended slice of size %llu", vlen,
                  (unsigned long long)slots);
    const uint8_t *src = tmp ? ((ByteArray *)v_ptr(pin.get()))->data : v_bl_data(rval.get());
    for (uint64_t k = 0; k < slots; k++)
        B()->data[lo + (int64_t)((__int128)k * (__int128)st)] = src[k];
}

void bytearray_del_slice(VM &vm, Value selfv, Slice *sl) {
    Root<Value> pb(vm, selfv); // bytearray 可搬：slice_bounds 的 __index__ 可搬走接收者
    Root<Slice> rsl(vm, sl);
    auto B = [&]() -> ByteArray * { return (ByteArray *)v_ptr(pb.get()); };
    int64_t lo, hi, st;
    slice_bounds(vm, (int64_t)B()->size, ::pyl::root_arg(vm, rsl), &lo, &hi, &st);
    uint32_t n = B()->size;
    slice_reclamp((int64_t)n, &lo, &hi, st);
    if (st == 1) { // 连续区间删除
        if (lo >= hi)
            return;
        bytearray_check_resize(vm, B()); // 本轮：删非空区间=变长（导出期禁）
        memmove(B()->data + lo, B()->data + hi, (size_t)(n - (uint32_t)hi));
        B()->size = n - (uint32_t)(hi - lo);
        return;
    }
    // 步长路径：先数在界内将被删的槽数，有删才设门禁（全越界=无变化，放行）
    uint32_t scnt0 = slice_count(lo, hi, st);
    uint32_t hit0 = 0;
    for (uint32_t k = 0; k < scnt0; k++) {
        int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
        if (i >= 0 && i < (int64_t)n)
            hit0++;
    }
    if (hit0)
        bytearray_check_resize(vm, B());
    bool *drop = (bool *)gc_block_alloc_checked(vm, n ? n : 1);
    memset(drop, 0, n ? n : 1);
    uint32_t scnt = slice_count(lo, hi, st);
    for (uint32_t k = 0; k < scnt; k++) {
        int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
        if (i >= 0 && i < (int64_t)n)
            drop[i] = true;
    }
    uint32_t w = 0;
    for (uint32_t i = 0; i < n; i++)
        if (!drop[i])
            B()->data[w++] = B()->data[i];
    B()->size = w;
    gc_block_free(vm, drop, n ? n : 1);
}

// ---------------- 下标协议 ----

} // namespace pyl

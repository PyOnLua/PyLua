// ts_buffer_array.cpp — thread_shared Buffer 与 Array 实现
#include "thread_shared_internal.h"

namespace pyl {
// ---------------- 原生工厂 ----------------
Value n_ts_create_buffer(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "create_buffer() missing required argument 'size'");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "create_buffer() takes at most 2 arguments (%d given)", nargs);
    Value szv = TSARG(0);
    Value nv = nargs >= 2 ? TSARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_buffer");
    int64_t sz = 0;
    if (!v_as_int64(vm, szv, &sz))
        pyl_error(vm, EXC_TYPE, "buffer size must be an integer");
    if (sz < 0 || (uint64_t)sz > 0xFFFFFFFFull)
        pyl_error(vm, EXC_VALUE, "invalid buffer size");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_buffer");
    SharedObj *s = (SharedObj *)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
    ts_handle_clear(s);
    ThreadSharedRegion *r =
        ts_alloc_region(vm, SHARED_KIND_BUFFER, 1, (uint32_t)sz, 0, 0, 0, (uint64_t)sz, has_name ? nm : nullptr);
    r->tc = 'B';
    ts_register_region(vm, r, has_name);
    ts_handle_fill(s, r);
    return v_ptrv(s);
}

Value n_ts_create_array(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "create_array() missing required arguments");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "create_array() takes at most 3 arguments (%d given)", nargs);
    Str *tcs = ts_need_str(vm, TSARG(0), "create_array");
    if (tcs->len != 1 || !ts_tc_ok(tcs->data[0]))
        pyl_error(vm, EXC_VALUE, "bad typecode (must be b, B, h, H, i, I, l, L, q, Q, f or d)");
    char tc = tcs->data[0];
    int64_t count = 0;
    if (!v_as_int64(vm, TSARG(1), &count))
        pyl_error(vm, EXC_TYPE, "array count must be an integer");
    if (count < 0 || (uint64_t)count > 0xFFFFFFFFull)
        pyl_error(vm, EXC_VALUE, "invalid array count");
    Value nv = nargs >= 3 ? TSARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_array");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_array");
    uint32_t isz = mv_itemsize_of((uint8_t)tc);
    uint64_t data_bytes = (uint64_t)count * (uint64_t)isz;
    SharedObj *s = (SharedObj *)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
    ts_handle_clear(s);
    ThreadSharedRegion *r =
        ts_alloc_region(vm, SHARED_KIND_ARRAY, isz, (uint32_t)count, 0, 0, 0, data_bytes, has_name ? nm : nullptr);
    r->tc = (uint8_t)tc;
    ts_register_region(vm, r, has_name);
    ts_handle_fill(s, r);
    return v_ptrv(s);
}


// ---------------- Buffer/Array/Queue 方法 ----------------
Value m_ts_view(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    const char *who = "view";
    if (nargs > 4)
        pyl_error(vm, EXC_TYPE, "view() takes at most 3 arguments (%d given)", nargs - 1);
    Value ov = VAL_UNDEF, lv = VAL_UNDEF, rv = VAL_UNDEF;
    if (nargs >= 2)
        ov = ARG(1);
    if (nargs >= 3)
        lv = ARG(2);
    if (nargs >= 4)
        rv = ARG(3);
    static const char *const view_keys[] = {"offset", "length", "readonly"};
    ts_reject_other_kw(vm, kw, view_keys, 3, who);
    ts_apply_kw(vm, &ov, kw, "offset", who);
    ts_apply_kw(vm, &lv, kw, "length", who);
    ts_apply_kw(vm, &rv, kw, "readonly", who);
    SharedObj *s = ts_self_obj(vm, who, 0xFFFFFFFFu);
    if (s->kind != SHARED_KIND_BUFFER && s->kind != SHARED_KIND_ARRAY)
        pyl_error(vm, EXC_TYPE, "view() is only supported on Buffer/Array blocks");
    int64_t off = 0;
    if (ov != VAL_UNDEF && ov != VAL_NONE) {
        if (!v_as_int64(vm, ov, &off))
            pyl_error(vm, EXC_TYPE, "view offset must be an integer");
    }
    if (off < 0 || (uint64_t)off > s->len)
        pyl_error(vm, EXC_VALUE, "view offset out of range");
    int64_t len = (int64_t)s->len - off;
    if (lv != VAL_UNDEF && lv != VAL_NONE) {
        if (!v_as_int64(vm, lv, &len))
            pyl_error(vm, EXC_TYPE, "view length must be an integer");
        if (len < 0 || (uint64_t)len > (uint64_t)s->len - (uint64_t)off)
            pyl_error(vm, EXC_VALUE, "view length out of range");
    }
    bool ro = false;
    if (rv != VAL_UNDEF)
        ro = pyl_truthy(vm, rv);
    return pyl_new_shared_view(vm, MSELF, (uint32_t)off, (uint32_t)len, 1, ro ? 1 : 0);
}

Value m_ts_read(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "read");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "read() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "read", SHARED_KIND_BUFFER);
    int64_t off = 0, len = 0;
    if (!v_as_int64(vm, ARG(1), &off) || !v_as_int64(vm, ARG(2), &len))
        pyl_error(vm, EXC_TYPE, "read offset/length must be integers");
    if (off < 0 || len < 0 || (uint64_t)off > s->len || (uint64_t)len > (uint64_t)s->len - (uint64_t)off)
        pyl_error(vm, EXC_VALUE, "read range out of bounds");
    return v_ptrv(pyl_new_bytes(vm, s->data + off, (uint32_t)len));
}

Value m_ts_write(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "write");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "write() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "write", SHARED_KIND_BUFFER);
    int64_t off = 0;
    if (!v_as_int64(vm, ARG(1), &off))
        pyl_error(vm, EXC_TYPE, "write offset must be an integer");
    const uint8_t *p = nullptr;
    uint32_t n = 0;
    ts_bytes_arg(vm, ARG(2), &p, &n, "write");
    if (off < 0 || (uint64_t)off > s->len || (uint64_t)n > (uint64_t)s->len - (uint64_t)off)
        pyl_error(vm, EXC_VALUE, "write range out of bounds");
    if (n)
        memmove(s->data + off, p, n);
    return VAL_NONE;
}

Value m_ts_fill(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "fill");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "fill() takes 1 argument (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "fill", SHARED_KIND_BUFFER);
    int64_t val = 0;
    if (!v_as_int64(vm, ARG(1), &val))
        pyl_error(vm, EXC_TYPE, "fill value must be an integer");
    if (val < 0 || val > 255)
        pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
    if (s->len)
        memset(s->data, (int)val, s->len);
    return VAL_NONE;
}

static uint8_t *ts_buf_ptr(VM &vm, SharedObj *s, Value offv, uint32_t width, uint32_t align, const char *who) {
    int64_t off = 0;
    if (!v_as_int64(vm, offv, &off))
        pyl_error(vm, EXC_TYPE, "%s offset must be an integer, not %s", who, pyl_type_name(vm, offv));
    if (off < 0 || (uint64_t)off + width > s->len)
        pyl_error(vm, EXC_VALUE, "%s offset out of range", who);
    if (align > 1 && ((uint64_t)off & (uint64_t)(align - 1)) != 0)
        pyl_error(vm, EXC_VALUE, "%s offset must be %u-byte aligned", who, align);
    return s->data + off;
}

Value m_ts_load_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return ts_map_num_load_impl(vm, args_base, nargs, kw, 8, 0, "load_i64");
    MNEED(1, "load_i64");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "load_i64() takes 1 argument (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "load_i64", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "load_i64");
    int64_t v = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p)).load(std::memory_order_seq_cst);
    return pyl_int(vm, v);
}

Value m_ts_load_i32(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return ts_map_num_load_impl(vm, args_base, nargs, kw, 4, 0, "load_i32");
    MNEED(1, "load_i32");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "load_i32() takes 1 argument (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "load_i32", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 4, 4, "load_i32");
    int32_t v = std::atomic_ref<int32_t>(*reinterpret_cast<int32_t *>(p)).load(std::memory_order_seq_cst);
    return pyl_int(vm, (int64_t)v);
}

Value m_ts_load_f64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return ts_map_num_load_impl(vm, args_base, nargs, kw, 8, 2, "load_f64");
    MNEED(1, "load_f64");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "load_f64() takes 1 argument (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "load_f64", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "load_f64");
    uint64_t bits = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p)).load(std::memory_order_seq_cst);
    double d;
    memcpy(&d, &bits, 8);
    return pyl_float(vm, d);
}

Value m_ts_store_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return ts_map_num_store_impl(vm, args_base, nargs, kw, 8, 0, "store_i64");
    MNEED(2, "store_i64");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "store_i64() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "store_i64", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "store_i64");
    int64_t v = 0;
    if (!v_as_int64(vm, ARG(2), &v))
        pyl_error(vm, EXC_TYPE, "store_i64 value must be an integer");
    std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p)).store(v, std::memory_order_seq_cst);
    return VAL_NONE;
}

Value m_ts_store_i32(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return ts_map_num_store_impl(vm, args_base, nargs, kw, 4, 0, "store_i32");
    MNEED(2, "store_i32");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "store_i32() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "store_i32", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 4, 4, "store_i32");
    int64_t v = 0;
    if (!v_as_int64(vm, ARG(2), &v))
        pyl_error(vm, EXC_TYPE, "store_i32 value must be an integer");
    if (v < INT32_MIN || v > INT32_MAX)
        pyl_error(vm, EXC_VALUE, "store_i32 value out of range");
    std::atomic_ref<int32_t>(*reinterpret_cast<int32_t *>(p)).store((int32_t)v, std::memory_order_seq_cst);
    return VAL_NONE;
}

Value m_ts_store_f64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return ts_map_num_store_impl(vm, args_base, nargs, kw, 8, 2, "store_f64");
    MNEED(2, "store_f64");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "store_f64() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "store_f64", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "store_f64");
    double d = 0;
    if (!v_as_double(vm, ARG(2), &d)) {
        if (v_is_bigint(ARG(2)))
            pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
        pyl_error(vm, EXC_TYPE, "store_f64 value must be a real number");
    }
    uint64_t bits;
    memcpy(&bits, &d, 8);
    std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p)).store(bits, std::memory_order_seq_cst);
    return VAL_NONE;
}

Value m_ts_add_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return ts_map_num_add_impl(vm, args_base, nargs, kw, 8, 0, "add_i64");
    MNEED(2, "add_i64");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "add_i64() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "add_i64", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "add_i64");
    int64_t delta = 0;
    if (!v_as_int64(vm, ARG(2), &delta))
        pyl_error(vm, EXC_TYPE, "add_i64 delta must be an integer");
    int64_t old = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p)).fetch_add(delta, std::memory_order_seq_cst);
    return pyl_int(vm, old);
}

Value m_ts_cas_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(3, "cas_i64");
    if (nargs > 4)
        pyl_error(vm, EXC_TYPE, "cas_i64() takes 3 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "cas_i64", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "cas_i64");
    int64_t oldv = 0, newv = 0;
    if (!v_as_int64(vm, ARG(2), &oldv) || !v_as_int64(vm, ARG(3), &newv))
        pyl_error(vm, EXC_TYPE, "cas_i64 values must be integers");
    int64_t expected = oldv;
    bool ok = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p))
                  .compare_exchange_strong(expected, newv, std::memory_order_seq_cst);
    return ok ? VAL_TRUE : VAL_FALSE;
}

Value m_ts_exchange_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "exchange_i64");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "exchange_i64() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "exchange_i64", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "exchange_i64");
    int64_t val = 0;
    if (!v_as_int64(vm, ARG(2), &val))
        pyl_error(vm, EXC_TYPE, "exchange_i64 value must be an integer");
    int64_t old = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p)).exchange(val, std::memory_order_seq_cst);
    return pyl_int(vm, old);
}

// ---------------- Array 方法 ----------------
static int64_t ts_arr_index(VM &vm, SharedObj *s, Value v, const char *who) {
    int64_t idx = 0;
    if (!v_as_int64(vm, v, &idx))
        pyl_error(vm, EXC_TYPE, "%s index must be an integer, not %s", who, pyl_type_name(vm, v));
    if (idx < 0)
        idx += s->len;
    if (idx < 0 || idx >= (int64_t)s->len)
        pyl_error(vm, EXC_INDEX, "%s index out of range", who);
    return idx;
}

Value m_ts_arr_load(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "load");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "load() takes 1 argument (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "load", SHARED_KIND_ARRAY);
    int64_t idx = ts_arr_index(vm, s, ARG(1), "load");
    uint8_t *p = s->data + (size_t)idx * mv_itemsize_of(s->tc);
    switch (s->tc) {
    case 'b':
        return pyl_int(
            vm, (int64_t)std::atomic_ref<int8_t>(*reinterpret_cast<int8_t *>(p)).load(std::memory_order_seq_cst));
    case 'B':
        return pyl_int(
            vm, (int64_t)std::atomic_ref<uint8_t>(*reinterpret_cast<uint8_t *>(p)).load(std::memory_order_seq_cst));
    case 'h':
        return pyl_int(
            vm, (int64_t)std::atomic_ref<int16_t>(*reinterpret_cast<int16_t *>(p)).load(std::memory_order_seq_cst));
    case 'H':
        return pyl_int(
            vm, (int64_t)std::atomic_ref<uint16_t>(*reinterpret_cast<uint16_t *>(p)).load(std::memory_order_seq_cst));
    case 'i':
    case 'l':
        return pyl_int(
            vm, (int64_t)std::atomic_ref<int32_t>(*reinterpret_cast<int32_t *>(p)).load(std::memory_order_seq_cst));
    case 'I':
    case 'L':
        return pyl_int(
            vm, (int64_t)std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t *>(p)).load(std::memory_order_seq_cst));
    case 'q':
        return pyl_int(vm, std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p)).load(std::memory_order_seq_cst));
    case 'Q': {
        uint64_t u = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p)).load(std::memory_order_seq_cst);
        return u <= (uint64_t)INT64_MAX ? pyl_int(vm, (int64_t)u) : v_ptrv(bi_from_u64(vm, u));
    }
    case 'f': {
        uint32_t bits = std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t *>(p)).load(std::memory_order_seq_cst);
        float f;
        memcpy(&f, &bits, 4);
        return pyl_float(vm, (double)f);
    }
    case 'd': {
        uint64_t bits = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p)).load(std::memory_order_seq_cst);
        double d;
        memcpy(&d, &bits, 8);
        return pyl_float(vm, d);
    }
    default:
        pyl_error(vm, EXC_NOT_IMPL, "unsupported array typecode");
    }
}

Value m_ts_arr_store(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "store");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "store() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "store", SHARED_KIND_ARRAY);
    int64_t idx = ts_arr_index(vm, s, ARG(1), "store");
    uint8_t isz = mv_itemsize_of(s->tc);
    uint8_t *p = s->data + (size_t)idx * isz;
    alignas(8) uint8_t tmp[8] = {0};
    mv_pack_one(vm, tmp, s->tc, isz, ARG(2));
    switch (s->tc) {
    case 'b': {
        int8_t x;
        memcpy(&x, tmp, 1);
        std::atomic_ref<int8_t>(*reinterpret_cast<int8_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'B': {
        uint8_t x;
        memcpy(&x, tmp, 1);
        std::atomic_ref<uint8_t>(*reinterpret_cast<uint8_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'h': {
        int16_t x;
        memcpy(&x, tmp, 2);
        std::atomic_ref<int16_t>(*reinterpret_cast<int16_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'H': {
        uint16_t x;
        memcpy(&x, tmp, 2);
        std::atomic_ref<uint16_t>(*reinterpret_cast<uint16_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'i':
    case 'l': {
        int32_t x;
        memcpy(&x, tmp, 4);
        std::atomic_ref<int32_t>(*reinterpret_cast<int32_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'I':
    case 'L': {
        uint32_t x;
        memcpy(&x, tmp, 4);
        std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'q': {
        int64_t x;
        memcpy(&x, tmp, 8);
        std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'Q': {
        uint64_t x;
        memcpy(&x, tmp, 8);
        std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'f': {
        uint32_t x;
        memcpy(&x, tmp, 4);
        std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'd': {
        uint64_t x;
        memcpy(&x, tmp, 8);
        std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    default:
        pyl_error(vm, EXC_NOT_IMPL, "unsupported array typecode");
    }
    return VAL_NONE;
}

#define TS_ADD_CASE(TC, CTYPE, LO, HI, OUTEXPR)                                                                        \
    case TC: {                                                                                                         \
        if (delta < (int64_t)(LO) || delta > (int64_t)(HI))                                                            \
            pyl_error(vm, EXC_VALUE, "value out of range for typecode '%c'", TC);                                      \
        CTYPE old =                                                                                                    \
            std::atomic_ref<CTYPE>(*reinterpret_cast<CTYPE *>(p)).fetch_add((CTYPE)delta, std::memory_order_seq_cst);  \
        OUTEXPR;                                                                                                       \
    }
#define TS_ADD_UCASE(TC, CTYPE, MAXV, OUTEXPR)                                                                         \
    case TC: {                                                                                                         \
        if (delta < 0 || (uint64_t)delta > (uint64_t)(MAXV))                                                           \
            pyl_error(vm, EXC_VALUE, "value out of range for typecode '%c'", TC);                                      \
        CTYPE old = std::atomic_ref<CTYPE>(*reinterpret_cast<CTYPE *>(p))                                              \
                        .fetch_add((CTYPE)(uint64_t)delta, std::memory_order_seq_cst);                                 \
        OUTEXPR;                                                                                                       \
    }

Value m_ts_arr_add(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "add");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "add() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "add", SHARED_KIND_ARRAY);
    int64_t idx = ts_arr_index(vm, s, ARG(1), "add");
    if (s->tc == 'f' || s->tc == 'd')
        pyl_error(vm, EXC_TYPE, "add() is only supported for integer typecodes");
    uint64_t udelta = 0;
    int64_t delta = 0;
    if (s->tc == 'Q') { // u64 域：允许 BigInt/>=2^63 值（M22）
        Value dv = ARG(2);
        if (v_is_bigint(dv)) {
            if (!bi_as_u64((BigInt *)v_ptr(dv), &udelta))
                pyl_error(vm, EXC_VALUE, "add() delta out of range for typecode 'Q'");
        } else {
            if (!v_as_int64(vm, dv, &delta))
                pyl_error(vm, EXC_TYPE, "add() delta must be an integer");
            if (delta < 0)
                pyl_error(vm, EXC_VALUE, "add() delta out of range for typecode 'Q'");
            udelta = (uint64_t)delta;
        }
    } else if (!v_as_int64(vm, ARG(2), &delta)) {
        pyl_error(vm, EXC_TYPE, "add() delta must be an integer");
    }
    uint8_t *p = s->data + (size_t)idx * mv_itemsize_of(s->tc);
    if (s->tc == 'Q') {
        uint64_t old =
            std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p)).fetch_add(udelta, std::memory_order_seq_cst);
        return old <= (uint64_t)INT64_MAX ? pyl_int(vm, (int64_t)old) : v_ptrv(bi_from_u64(vm, old));
    }
    switch (s->tc) {
        TS_ADD_CASE('b', int8_t, -128, 127, return pyl_int(vm, (int64_t)old))
        TS_ADD_CASE('B', uint8_t, 0, 255, return pyl_int(vm, (int64_t)old))
        TS_ADD_CASE('h', int16_t, -32768, 32767, return pyl_int(vm, (int64_t)old))
        TS_ADD_UCASE('H', uint16_t, 65535, return pyl_int(vm, (int64_t)old))
        TS_ADD_CASE('i', int32_t, INT32_MIN, INT32_MAX, return pyl_int(vm, (int64_t)old))
        TS_ADD_UCASE('I', uint32_t, UINT32_MAX, return pyl_int(vm, (int64_t)old))
    case 'l':
    case 'L': {
        if (s->tc == 'l') {
            if (delta < INT32_MIN || delta > INT32_MAX)
                pyl_error(vm, EXC_VALUE, "value out of range for typecode 'l'");
            int32_t old = std::atomic_ref<int32_t>(*reinterpret_cast<int32_t *>(p))
                              .fetch_add((int32_t)delta, std::memory_order_seq_cst);
            return pyl_int(vm, (int64_t)old);
        }
        if (delta < 0 || (uint64_t)delta > UINT32_MAX)
            pyl_error(vm, EXC_VALUE, "value out of range for typecode 'L'");
        uint32_t old = std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t *>(p))
                           .fetch_add((uint32_t)delta, std::memory_order_seq_cst);
        return pyl_int(vm, (int64_t)old);
    }
    case 'q': {
        int64_t old =
            std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p)).fetch_add(delta, std::memory_order_seq_cst);
        return pyl_int(vm, old);
    }
    case 'Q': // 已在上方 uint64 分支处理（M22）
        pyl_error(vm, EXC_NOT_IMPL, "unsupported array typecode");
    default:
        pyl_error(vm, EXC_NOT_IMPL, "unsupported array typecode");
    }
}

#define TS_CAS_SIGNED_CASE(TC, CTYPE, LO, HI)                                                                          \
    case TC: {                                                                                                         \
        if (oldv < (int64_t)(LO) || oldv > (int64_t)(HI) || newv < (int64_t)(LO) || newv > (int64_t)(HI))              \
            pyl_error(vm, EXC_VALUE, "value out of range for typecode '%c'", TC);                                      \
        CTYPE exp = (CTYPE)oldv;                                                                                       \
        bool ok = std::atomic_ref<CTYPE>(*reinterpret_cast<CTYPE *>(p))                                                \
                      .compare_exchange_strong(exp, (CTYPE)newv, std::memory_order_seq_cst);                           \
        return ok ? VAL_TRUE : VAL_FALSE;                                                                              \
    }
#define TS_CAS_UCASE(TC, CTYPE, MAXV)                                                                                  \
    case TC: {                                                                                                         \
        if (oldv < 0 || newv < 0 || (uint64_t)oldv > (uint64_t)(MAXV) || (uint64_t)newv > (uint64_t)(MAXV))            \
            pyl_error(vm, EXC_VALUE, "value out of range for typecode '%c'", TC);                                      \
        CTYPE exp = (CTYPE)(uint64_t)oldv;                                                                             \
        bool ok = std::atomic_ref<CTYPE>(*reinterpret_cast<CTYPE *>(p))                                                \
                      .compare_exchange_strong(exp, (CTYPE)(uint64_t)newv, std::memory_order_seq_cst);                 \
        return ok ? VAL_TRUE : VAL_FALSE;                                                                              \
    }

Value m_ts_arr_cas(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(3, "cas");
    if (nargs > 4)
        pyl_error(vm, EXC_TYPE, "cas() takes 3 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "cas", SHARED_KIND_ARRAY);
    int64_t idx = ts_arr_index(vm, s, ARG(1), "cas");
    if (s->tc == 'f' || s->tc == 'd')
        pyl_error(vm, EXC_TYPE, "cas() is only supported for integer typecodes");
    uint8_t *p = s->data + (size_t)idx * mv_itemsize_of(s->tc);
    if (s->tc == 'Q') { // u64 域：允许 BigInt/>=2^63 值（M22）
        uint64_t uold = 0, unew = 0;
        Value a2 = ARG(2), a3 = ARG(3);
        auto parse_u64 = [&](Value v, uint64_t *out) {
            if (v_is_bigint(v)) {
                if (!bi_as_u64((BigInt *)v_ptr(v), out))
                    pyl_error(vm, EXC_VALUE, "cas() values out of range for typecode 'Q'");
                return;
            }
            int64_t x = 0;
            if (!v_as_int64(vm, v, &x))
                pyl_error(vm, EXC_TYPE, "cas() values must be integers");
            if (x < 0)
                pyl_error(vm, EXC_VALUE, "cas() values out of range for typecode 'Q'");
            *out = (uint64_t)x;
        };
        parse_u64(a2, &uold);
        parse_u64(a3, &unew);
        uint64_t exp = uold;
        bool ok = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p))
                      .compare_exchange_strong(exp, unew, std::memory_order_seq_cst);
        return ok ? VAL_TRUE : VAL_FALSE;
    }
    int64_t oldv = 0, newv = 0;
    if (!v_as_int64(vm, ARG(2), &oldv) || !v_as_int64(vm, ARG(3), &newv))
        pyl_error(vm, EXC_TYPE, "cas() values must be integers");
    switch (s->tc) {
        TS_CAS_SIGNED_CASE('b', int8_t, -128, 127)
        TS_CAS_UCASE('B', uint8_t, 255)
        TS_CAS_SIGNED_CASE('h', int16_t, -32768, 32767)
        TS_CAS_UCASE('H', uint16_t, 65535)
        TS_CAS_SIGNED_CASE('i', int32_t, INT32_MIN, INT32_MAX)
        TS_CAS_UCASE('I', uint32_t, UINT32_MAX)
        TS_CAS_SIGNED_CASE('l', int32_t, INT32_MIN, INT32_MAX)
        TS_CAS_UCASE('L', uint32_t, UINT32_MAX)
        TS_CAS_SIGNED_CASE('q', int64_t, INT64_MIN, INT64_MAX)
    case 'Q': // 已在上方 uint64 分支处理（M22）
    default:
        pyl_error(vm, EXC_NOT_IMPL, "unsupported array typecode");
    }
}

#undef TS_ADD_CASE
#undef TS_ADD_UCASE
#undef TS_CAS_SIGNED_CASE
#undef TS_CAS_UCASE


} // namespace pyl

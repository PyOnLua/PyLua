// obj_memview.cpp — memoryview 缓冲协议与视图操作

#include "object_internal.h"

namespace pyl {

// ---------------- memoryview（本次轮） ----
// 1 维 'B' 视图。
MemView *pyl_new_memview(VM &vm, Value owner) {
    GCObject *o = v_ptr(owner);
    const uint8_t *d = nullptr; // R12
    uint32_t n;
    uint8_t ro;
    uint32_t itemsize = 1;
    uint8_t fmt = 'B';
    if (o->tt == T_BYTES) {
        Bytes *b = (Bytes *)o;
        d = (const uint8_t *)b->data;
        n = b->len;
        ro = 1;
        // 视图 data 指针指向 bytes 内联数据：可搬年轻 bytes 被借出期间固定地址。
        if (vm.gc.heap)
            vm.gc.heap->pin_forever(o);
    } else if (o->tt == T_ARRAY) {
        Array *a = (Array *)o;
        d = a->data;
        n = a->size;
        ro = 0;
        itemsize = arr_itemsize(a);
        fmt = (uint8_t)arr_typecode_char(a);
    } else if (o->tt == T_SHARED) {
        SharedObj *s = (SharedObj *)o;
        if (s->kind == SHARED_KIND_QUEUE)
            pyl_error(vm, EXC_TYPE, "memoryview() does not accept a Queue block; use reserve()/acquire()");
        if (s->kind == SHARED_KIND_MAP)
            pyl_error(vm, EXC_TYPE, "memoryview() does not accept a SharedMap block");
        if (pyl_shared_kind_is_sync(s->kind))
            pyl_error(vm, EXC_TYPE, "memoryview() does not accept a thread_shared %s block",
                      ::pyl::ts_kind_name(s->kind));
        d = s->data;
        n = s->len;
        ro = 0;
        if (s->kind == SHARED_KIND_ARRAY) {
            itemsize = mv_itemsize_of(s->tc);
            fmt = s->tc;
        }
    } else if (o->tt == T_PLUGIN) {
        PluginObj *po = (PluginObj *)o;
        const pyl_obj_hooks *hk = po->hooks;
        if (!hk || !PYL_OBJ_HAS(hk, buffer) || !hk->buffer)
            pyl_error(vm, EXC_TYPE, "memoryview: plugin object does not export a buffer");
        pyl_buffer_info bi;
        if (!pyl_ext_hook_buffer(vm, po, &bi))
            pyl_error(vm, EXC_TYPE, "memoryview: plugin object does not export a buffer");
        itemsize = bi.itemsize ? (uint32_t)bi.itemsize : 1;
        d = (const uint8_t *)bi.data;
        n = (uint32_t)(bi.len / itemsize);
        ro = bi.readonly ? 1 : 0;
    } else {
        ByteArray *b = (ByteArray *)o;
        if (b->data == b->inline_data) {
            // 内联缓冲随 ByteArray 搬迁，导出前先外置到稳定堆块（视图 data 指针必须地址恒定）
            uint32_t nc = b->cap ? b->cap : bytearray_inline_cap(b);
            uint8_t *nb = (uint8_t *)gc_block_alloc_checked(vm, nc);
            if (b->size)
                memcpy(nb, b->data, b->size);
            b->data = nb;
            b->cap = nc;
            gc_payload_add(vm, nc);
        }
        d = b->data;
        n = b->size;
        ro = 0;
    }
    MemView *m = (MemView *)gc_alloc(vm, T_MEMVIEW, sizeof(MemView) + 2 * sizeof(int64_t));
    m->owner = owner;
    // 视图可能以 OLD 出生（GCS_SWEEP/禁搬窗）：owner 为幼年 ByteArray/Array 时须入记忆集
    gc_barrier(vm, (GCObject *)m, owner);
    m->data = d;
    m->hash = 0;
    m->len = n;
    m->itemsize = itemsize;
    m->ndim = 1;
    m->fmt = fmt;
    m->at_prefix = 0;
    m->readonly = ro;
    m->released = 0;
    m->hash_ok = 0;
    m->contig = 3; // C|F（1 维 stride==itemsize 判据恒真，空视图同）
    mv_shape(m)[0] = (int64_t)n;
    mv_strides(m)[0] = (int64_t)itemsize;
    if (o->tt == T_BYTEARRAY)
        ((ByteArray *)o)->exports++;
    else if (o->tt == T_ARRAY)
        ((Array *)o)->exports++;
    return m;
}

// thread_shared：memoryview 零拷贝视图（owner=SharedObj 保活；region 定长不搬不移）
static Value shared_make_view(VM &vm, Value block, const uint8_t *data, uint32_t count, uint32_t itemsize, uint8_t fmt,
                              int64_t step, uint8_t readonly) {
    __int128 sst = (__int128)step * (__int128)itemsize;
    if (sst > INT64_MAX || sst < INT64_MIN)
        pyl_error(vm, EXC_OVERFLOW, "thread_shared view stride overflow");
    MemView *m = (MemView *)gc_alloc(vm, T_MEMVIEW, sizeof(MemView) + 2 * sizeof(int64_t));
    m->owner = block;
    gc_barrier(vm, (GCObject *)m, block);
    m->data = data;
    m->hash = 0;
    m->len = count;
    m->itemsize = itemsize;
    m->ndim = 1;
    m->fmt = fmt;
    m->at_prefix = 0;
    m->readonly = readonly;
    m->released = 0;
    m->hash_ok = 0;
    int64_t shape[1] = {(int64_t)count};
    int64_t strides[1] = {(int64_t)sst};
    m->contig = mv_contig_of(1, itemsize, shape, strides);
    mv_shape(m)[0] = shape[0];
    mv_strides(m)[0] = strides[0];
    return v_ptrv(m);
}

Value pyl_new_shared_view(VM &vm, Value block, uint32_t offset, uint32_t count, int64_t step, uint8_t readonly) {
    if (!(v_is_ptr(block) && v_ptr(block)->tt == T_SHARED))
        pyl_error(vm, EXC_TYPE, "shared view requires a Block");
    SharedObj *s = (SharedObj *)v_ptr(block);
    if (s->kind == SHARED_KIND_QUEUE)
        pyl_error(vm, EXC_TYPE, "Queue block view must be obtained via reserve()/acquire()");
    if (s->kind == SHARED_KIND_MAP)
        pyl_error(vm, EXC_TYPE, "SharedMap block has no memoryview view");
    if (pyl_shared_kind_is_sync(s->kind))
        pyl_error(vm, EXC_TYPE, "thread_shared %s block has no memoryview view", ::pyl::ts_kind_name(s->kind));
    uint32_t itemsize = 1;
    uint8_t fmt = 'B';
    if (s->kind == SHARED_KIND_ARRAY) {
        itemsize = mv_itemsize_of(s->tc);
        fmt = s->tc;
    }
    if (offset > s->len)
        pyl_error(vm, EXC_VALUE, "shared view range out of bounds");
    if (count > 0) {
        if (offset >= s->len)
            pyl_error(vm, EXC_VALUE, "shared view range out of bounds");
        __int128 last = (__int128)offset + (__int128)(count - 1) * (__int128)step;
        if (last < 0 || last >= (__int128)s->len)
            pyl_error(vm, EXC_VALUE, "shared view range out of bounds");
    }
    const uint8_t *data = s->data + (size_t)offset * (size_t)itemsize;
    return shared_make_view(vm, block, data, count, itemsize, fmt, step, readonly);
}

Value pyl_new_shared_byte_view(VM &vm, Value block, uint64_t byte_off, uint32_t count, uint8_t readonly) {
    if (!(v_is_ptr(block) && v_ptr(block)->tt == T_SHARED))
        pyl_error(vm, EXC_TYPE, "shared view requires a Block");
    SharedObj *s = (SharedObj *)v_ptr(block);
    if (pyl_shared_kind_is_sync(s->kind))
        pyl_error(vm, EXC_TYPE, "thread_shared %s block has no raw byte view", ::pyl::ts_kind_name(s->kind));
    if (!s->region)
        pyl_error(vm, EXC_VALUE, "shared block is detached");
    ThreadSharedRegion *r = (ThreadSharedRegion *)s->region;
    if (r->magic != TS_REGION_MAGIC)
        pyl_error(vm, EXC_VALUE, "shared block is detached");
    if (byte_off > r->data_bytes || (uint64_t)count > r->data_bytes - byte_off)
        pyl_error(vm, EXC_VALUE, "shared view range out of bounds");
    return shared_make_view(vm, block, s->data + (size_t)byte_off, count, 1, 'B', 1, readonly);
}

// 原生格式码 → 元素字节数（Windows x64 LLP64：l/L=4、n/N=8；CPython _struct native_table 同）。
uint32_t mv_itemsize_of(uint8_t fmt) {
    switch (fmt) {
    case 'B':
    case 'b':
    case 'c':
    case '?':
        return 1;
    case 'h':
    case 'H':
    case 'e':
        return 2;
    case 'i':
    case 'I':
    case 'l':
    case 'L':
    case 'f':
        return 4;
    case 'q':
    case 'Q':
    case 'n':
    case 'N':
    case 'd':
    case 'P':
        return 8;
    default:
        return 0;
    }
}

// IEEE binary16 ↔ double（'e' 格式；CPython PyFloat_Pack2/Unpack2 同型）
static double mv_half_to_double(uint16_t h) {
    uint32_t sign = h >> 15, ex = (h >> 10) & 0x1F, fr = h & 0x3FF;
    double v;
    if (ex == 0)
        v = ldexp((double)fr, -24); // 非规约（含 ±0）
    else if (ex == 31)
        v = fr ? (double)NAN : (double)HUGE_VAL; // inf/NaN
    else
        v = ldexp((double)(fr | 0x400), ex - 25);
    return sign ? -v : v;
}
static uint16_t mv_double_to_half(double d, bool *overflow) {
    *overflow = false;
    if (d != d)
        return 0x7E00; // NaN → quiet NaN（CPython 同）
    uint32_t sign = (d < 0 || (d == 0 && std::signbit(d))) ? 0x8000u : 0;
    double a = fabs(d);
    if (a == 0)
        return (uint16_t)sign;
    int e;
    (void)frexp(a, &e); // a = m * 2^e, m ∈ [0.5, 1)；仅取指数
    if (e > 16) {
        *overflow = true;
        return 0;
    } // ≥ 2^17 越界（进位窗在下方二次判）
    if (e < -24)
        return (uint16_t)sign;
    if (e < -13) { // 非规约域：按 2^-24 格点直接取整
        double s = ldexp(a, 24);
        uint32_t q = (uint32_t)s;
        double rem = s - (double)q;
        if (rem > 0.5 || (rem == 0.5 && (q & 1)))
            q++;
        if (q >= 0x400)
            return (uint16_t)(sign | (1u << 10)); // 舍入升入规约最小值 2^-14
        return (uint16_t)(sign | q);
    }
    double s = ldexp(a, 11 - e);
    uint32_t q = (uint32_t)s;
    double rem = s - (double)q;
    if (rem > 0.5 || (rem == 0.5 && (q & 1)))
        q++;
    if (q == 0x800) {
        q = 0x400;
        e++;
    } // 尾数进位归一（65520.0 → 溢出例）
    if (e > 16) {
        *overflow = true;
        return 0;
    }
    return (uint16_t)(sign | ((uint32_t)(e + 14) << 10) | (q & 0x3FF));
}

// 整型族按小端读 size 字节（宿主恒 x64 小端；显式逐字节与平台无关）
static int64_t mv_load_int(const uint8_t *p, uint32_t size, bool is_signed) {
    uint64_t u = 0;
    for (uint32_t i = 0; i < size; i++)
        u |= (uint64_t)p[i] << (8 * i);
    if (!is_signed)
        return (int64_t)(size == 8 ? u : (u & ((1ull << (8 * size)) - 1)));
    if (size == 8)
        return (int64_t)u;
    uint64_t s = 1ull << (8 * size - 1);
    return (int64_t)((u ^ s) - s);
}
static void mv_store_int(uint8_t *p, uint32_t size, uint64_t u) {
    for (uint32_t i = 0; i < size; i++)
        p[i] = (uint8_t)(u >> (8 * i));
}

Value mv_unpack_one(VM &vm, const uint8_t *p, uint8_t fmt, uint32_t itemsize) {
    switch (fmt) {
    case 'B':
        return pyl_int(vm, mv_load_int(p, itemsize, false));
    case 'b':
    case 'h':
    case 'i':
    case 'l':
    case 'q':
    case 'n':
        return pyl_int(vm, mv_load_int(p, itemsize, true));
    case 'H':
    case 'I':
    case 'L':
        return pyl_int(vm, mv_load_int(p, itemsize, false));
    case 'Q':
    case 'N':
    case 'P': {
        uint64_t u = (uint64_t)mv_load_int(p, itemsize, false);
        return u <= (uint64_t)INT64_MAX ? pyl_int(vm, (int64_t)u) : v_ptrv(bi_from_u64(vm, u));
    }
    case '?':
        return *p ? VAL_TRUE : VAL_FALSE;
    case 'c':
        return v_ptrv(pyl_new_bytes(vm, p, 1));
    case 'f': {
        float f;
        memcpy(&f, p, 4);
        return pyl_float(vm, (double)f);
    }
    case 'd': {
        double v;
        memcpy(&v, p, 8);
        return pyl_float(vm, v);
    }
    case 'e': {
        uint16_t h;
        memcpy(&h, p, 2);
        return pyl_float(vm, mv_half_to_double(h));
    }
    default: // 'Zf'/'Zd'（无 complex）与 x/s/p：CPython unpack_single 同款文案
        pyl_error(vm, EXC_NOT_IMPL, "memoryview: format %c not supported", (char)fmt);
    }
}

// 有符号整型族取值并判界：v_as_int64 快路径；BigInt 走精确比较 + bi_canonical 降级
static int64_t mv_pack_int(VM &vm, Value v, uint8_t fmt, int64_t lo, int64_t hi) {
    int64_t x;
    if (v_as_int64(vm, v, &x)) {
        if (x < lo || x > hi)
            pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format '%c'", (char)fmt);
        return x;
    }
    if (v_is_bigint(v)) {
        BigInt *b = (BigInt *)v_ptr(v);
        if (bi_cmp_i64(b, lo) < 0 || bi_cmp_i64(b, hi) > 0)
            pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format '%c'", (char)fmt);
        Value canon = bi_canonical(vm, b); // 已判在 i64 界内 → 必产 int48/Int64
        if (!v_as_int64(vm, canon, &x))
            pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format '%c'", (char)fmt);
        return x;
    }
    pyl_error(vm, EXC_TYPE, "memoryview: invalid type for format '%c'", (char)fmt);
}

void mv_pack_one(VM &vm, uint8_t *p, uint8_t fmt, uint32_t itemsize, Value v) {
    // 下标写专用入口见 mv_setitem_pack：'?' 的 pyl_truthy 会跑用户 __bool__（真重入）
    switch (fmt) {
    case 'b':
    case 'h':
    case 'i':
    case 'l':
    case 'q':
    case 'n': {
        int64_t lo = fmt == 'b'                   ? -128
                     : fmt == 'h'                 ? -32768
                     : (fmt == 'i' || fmt == 'l') ? (int64_t)-0x80000000ll
                                                  : (int64_t)0x8000000000000000ull;
        int64_t hi = fmt == 'b'                   ? 127
                     : fmt == 'h'                 ? 32767
                     : (fmt == 'i' || fmt == 'l') ? (int64_t)0x7FFFFFFFll
                                                  : (int64_t)0x7FFFFFFFFFFFFFFFull;
        mv_store_int(p, itemsize, (uint64_t)mv_pack_int(vm, v, fmt, lo, hi));
        return;
    }
    case 'B':
    case 'H':
    case 'I':
    case 'L': {
        uint32_t sz = fmt == 'B' ? 1 : fmt == 'H' ? 2 : 4;
        uint64_t u;
        int64_t x;
        if (v_as_int64(vm, v, &x)) {
            if (x < 0 || (sz == 8 ? false : x > (int64_t)((1ull << (8 * sz)) - 1)))
                pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format '%c'", (char)fmt);
            u = (uint64_t)x;
        } else if (v_is_bigint(v)) {
            BigInt *b = (BigInt *)v_ptr(v);
            if (!bi_as_u64(b, &u) || (sz == 4 && u > 0xFFFFFFFFull) || (sz == 2 && u > 0xFFFFull) ||
                (sz == 1 && u > 0xFFull))
                pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format '%c'", (char)fmt);
        } else {
            pyl_error(vm, EXC_TYPE, "memoryview: invalid type for format '%c'", (char)fmt);
        }
        mv_store_int(p, sz, u);
        return;
    }
    case 'Q':
    case 'N': { // 8 字节无符号：i64 快路径 + BigInt 正域读回
        uint64_t u;
        int64_t x;
        if (v_as_int64(vm, v, &x)) {
            if (x < 0)
                pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format '%c'", (char)fmt);
            u = (uint64_t)x;
        } else if (v_is_bigint(v)) {
            BigInt *b = (BigInt *)v_ptr(v);
            if (!bi_as_u64(b, &u))
                pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format '%c'", (char)fmt);
        } else {
            pyl_error(vm, EXC_TYPE, "memoryview: invalid type for format '%c'", (char)fmt);
        }
        mv_store_int(p, 8, u);
        return;
    }
    case 'P': { // 无符号指针宽整数：与 'Q'/'N' 及 mv_unpack_one 一致
        uint64_t u;
        int64_t x;
        if (v_as_int64(vm, v, &x)) {
            if (x < 0)
                pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format 'P'");
            u = (uint64_t)x;
        } else if (v_is_bigint(v)) {
            BigInt *b = (BigInt *)v_ptr(v);
            if (!bi_as_u64(b, &u))
                pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format 'P'");
        } else {
            pyl_error(vm, EXC_TYPE, "memoryview: invalid type for format 'P'");
        }
        mv_store_int(p, 8, u);
        return;
    }
    case '?':
        *p = pyl_truthy(vm, v) ? 1 : 0;
        return;
    case 'c': {
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_BYTES))
            pyl_error(vm, EXC_TYPE, "memoryview: invalid type for format 'c'");
        Bytes *b = (Bytes *)v_ptr(v);
        if (b->len != 1)
            pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format 'c'");
        *p = (uint8_t)b->data[0];
        return;
    }
    case 'f':
    case 'd': {
        double d;
        if (!v_as_double(vm, v, &d)) {
            if (v_is_bigint(v))
                pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
            pyl_error(vm, EXC_TYPE, "memoryview: invalid type for format '%c'", (char)fmt);
        }
        if (fmt == 'd')
            memcpy(p, &d, 8);
        else {
            float f = (float)d;
            memcpy(p, &f, 4);
        }
        return;
    }
    case 'e': {
        double d;
        if (!v_as_double(vm, v, &d)) {
            if (v_is_bigint(v))
                pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
            pyl_error(vm, EXC_TYPE, "memoryview: invalid type for format 'e'");
        }
        bool ovf;
        uint16_t h = mv_double_to_half(d, &ovf);
        if (ovf)
            pyl_error(vm, EXC_OVERFLOW, "float too large to pack with e format");
        memcpy(p, &h, 2);
        return;
    }
    default:
        pyl_error(vm, EXC_NOT_IMPL, "memoryview: format %c not supported", (char)fmt);
    }
}

// memoryview 下标写收口
void mv_setitem_pack(VM &vm, Value mv_val, ptrdiff_t off, Value v) {
    MemView *m = (MemView *)v_ptr(mv_val);
    if (m->fmt == '?') {
        Root<Value> lpm(RootLocalTag{}, vm, mv_val);
        bool b = pyl_truthy(vm, v);
        m = (MemView *)v_ptr(mv_val);
        mv_check_live(vm, m);
        *((uint8_t *)m->data + off) = b ? 1 : 0;
        return;
    }
    // 非 '?' 格式的值转换只做数值判断（不重入）；先写进栈上临时区，编码抛错时不破坏目标字节。
    alignas(16) uint8_t tmp[16] = {};
    mv_pack_one(vm, tmp, m->fmt, m->itemsize, v);
    memcpy((uint8_t *)m->data + off, tmp, m->itemsize);
}

// 消费端统一解包：bytes|bytearray|memoryview → 数据指针 + 字节数。
bool pyl_buffer_view(VM &vm, Value v, const uint8_t **data, uint32_t *len) {
    if (!v_is_ptr(v))
        return false;
    uint8_t tt = v_ptr(v)->tt;
    if (tt == T_BYTES) {
        *data = (const uint8_t *)((Bytes *)v_ptr(v))->data;
        *len = ((Bytes *)v_ptr(v))->len;
        return true;
    }
    if (tt == T_BYTEARRAY) {
        *data = ((ByteArray *)v_ptr(v))->data;
        *len = ((ByteArray *)v_ptr(v))->size;
        return true;
    }
    if (tt == T_MEMVIEW) {
        MemView *m = (MemView *)v_ptr(v);
        if (mv_is_released(m))
            pyl_error(vm, EXC_VALUE, "operation forbidden on released memoryview object");
        if (!(m->contig & 1))
            pyl_error(vm, EXC_BUFFER, "memoryview: underlying buffer is not C-contiguous");
        *data = m->data;
        uint64_t bl = (uint64_t)m->len * m->itemsize; // 32 位相乘会回绕（审计-11 L3）
        if (bl > 0xFFFFFFFFu)
            pyl_error(vm, EXC_OVERFLOW, "memoryview: byte length overflow");
        *len = (uint32_t)bl;
        return true;
    }
    if (tt == T_ARRAY) {
        Array *a = (Array *)v_ptr(v);
        *data = a->data;
        uint64_t bl = (uint64_t)a->size * arr_itemsize(a);
        if (bl > 0xFFFFFFFFu)
            pyl_error(vm, EXC_OVERFLOW, "array: byte length overflow");
        *len = (uint32_t)bl;
        return true;
    }
    return false;
}

// ---------------- memoryview 咽喉点共用（本次轮） ----
MemView *mv_of(Value v) { return (MemView *)v_ptr(v); }
void mv_check_live(VM &vm, MemView *m) { // 非 static：methods.cpp 方法族共用（pyl.h 声明）
    if (mv_is_released(m))
        pyl_error(vm, EXC_VALUE, "operation forbidden on released memoryview object");
}
// CPython init_flags 同型：0 维=全置（含标量位）
uint8_t mv_contig_of(uint8_t ndim, uint32_t itemsize, const int64_t *shape, const int64_t *strides) {
    if (ndim == 0)
        return 1 | 2 | 4;
    if (ndim == 1)
        return (shape[0] <= 1 || strides[0] == (int64_t)itemsize) ? (uint8_t)(1 | 2) : (uint8_t)0;
    for (uint32_t i = 0; i < ndim; i++)
        if (shape[i] == 0)
            return 1 | 2;
    bool c = true, f = true;
    int64_t csuf = itemsize, fpref = itemsize;
    for (int i = (int)ndim - 1; i >= 0; i--) {
        if (shape[i] != 1 && strides[i] != csuf)
            c = false;
        csuf *= shape[i];
    }
    for (uint32_t i = 0; i < ndim; i++) {
        if (shape[i] != 1 && strides[i] != fpref)
            f = false;
        fpref *= shape[i];
    }
    return (uint8_t)((c ? 1 : 0) | (f ? 2 : 0));
}
// 派生视图（切片/cast/toreadonly/memoryview(mv) 共用）：共享同一基对象、重算连续位
Value mv_derive(VM &vm, MemView *m, const uint8_t *data, uint32_t len, uint8_t readonly, const int64_t *shape,
                const int64_t *strides) {
    MemView *nm = (MemView *)gc_alloc(vm, T_MEMVIEW, sizeof(MemView) + 2 * sizeof(int64_t) * m->ndim);
    // H-37：Queue 槽视图及链上派生视图的 owner 指向父视图（父 release 后整链失效）；
    // 普通 bytes/bytearray/array/shared 非 Queue 视图保持直接 owner 基对象。
    bool chain = v_is_ptr(m->owner) &&
                 (v_ptr(m->owner)->tt == T_MEMVIEW ||
                  (v_ptr(m->owner)->tt == T_SHARED && ((SharedObj *)v_ptr(m->owner))->kind == SHARED_KIND_QUEUE));
    nm->owner = chain ? v_ptrv(m) : m->owner;
    // 派生视图可能以 OLD 出生（GCS_SWEEP/禁搬窗）：owner 为幼年时须入记忆集（审计-11 C2）
    gc_barrier(vm, (GCObject *)nm, nm->owner);
    nm->data = data;
    nm->hash = 0;
    nm->len = len;
    nm->itemsize = m->itemsize;
    nm->ndim = m->ndim;
    nm->fmt = m->fmt;
    nm->at_prefix = m->at_prefix;
    nm->readonly = readonly;
    nm->released = 0;
    nm->hash_ok = 0;
    nm->contig = mv_contig_of(m->ndim, m->itemsize, shape, strides);
    memcpy(mv_shape(nm), shape, sizeof(int64_t) * m->ndim);
    memcpy(mv_strides(nm), strides, sizeof(int64_t) * m->ndim);
    if (v_is_ptr(m->owner)) {
        GCObject *own = v_ptr(m->owner);
        if (own->tt == T_BYTEARRAY)
            ((ByteArray *)own)->exports++;
        else if (own->tt == T_ARRAY)
            ((Array *)own)->exports++;
    }
    return v_ptrv(nm);
}
// dim 维负回绕 + 越界检查 → 元素地址（CPython lookup_dimension 同型；维号 1 基）
const uint8_t *mv_elem_ptr(VM &vm, MemView *m, int64_t idx, int dim) {
    int64_t n = mv_shape(m)[dim];
    if (idx < 0)
        idx += n;
    if (idx < 0 || idx >= n)
        pyl_error(vm, EXC_INDEX, "index out of bounds on dimension %d", dim + 1);
    return m->data + mv_strides(m)[dim] * idx;
}
// 同上但返回单维字节偏移：多维元组下标须逐维累加偏移——每维从 data 重算会只剩末维（mv[1,2] 读成 ba[2] 的丢偏移缺陷）
ptrdiff_t mv_dim_offset(VM &vm, MemView *m, int64_t idx, int dim) {
    int64_t n = mv_shape(m)[dim];
    if (idx < 0)
        idx += n;
    if (idx < 0 || idx >= n)
        pyl_error(vm, EXC_INDEX, "index out of bounds on dimension %d", dim + 1);
    return (ptrdiff_t)(mv_strides(m)[dim] * idx);
}
// 逻辑 C 序第 k 个元素的地址（1 维；k 已在 [0,len)）——迭代/哈希/tobytes 共用
const uint8_t *mv_elem1(MemView *m, int64_t k) { // 非 static：methods.cpp 共用
    return m->data + mv_strides(m)[0] * k;
}
// 视图 C 序拉平后的字节哈希（连续=整段 str_hash；跨步=逐字节 FNV 同常数折叠——结果 == 同内容 bytes 的哈希，CPython
// Py_HashBuffer 同型）
const uint8_t *mv_flat_addr(MemView *m, int64_t k); // 定义见下（多维 C 序寻址）
uint32_t mv_hash_bytes(MemView *m) {
    uint32_t isz = m->itemsize, n = m->len;
    if (m->contig & 1) {
        uint64_t total = (uint64_t)n * (uint64_t)isz;
        if (total <= 0xFFFFFFFFull)
            return str_hash((const char *)m->data, (uint32_t)total);
        return ::pyl::simd::hash_bytes((const char *)m->data, (size_t)total);
    }
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < n; i++) {
        // 多维非连续视图须按 C 序拉平寻址；mv_elem1 只对 1 维成立（旧版越界读）
        const uint8_t *p = mv_flat_addr(m, (int64_t)i);
        for (uint32_t j = 0; j < isz; j++) {
            h ^= p[j];
            h *= 1099511628211ull;
        }
    }
    return (uint32_t)(h ^ (h >> 32));
}
// `...` 判定（0 维视图索引用）：内建单例 Ellipsis 的同一性
bool mv_is_ellipsis(VM &vm, Value key) {
    Value ev;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "Ellipsis"), &ev))
        return false;
    return key == ev;
}
// C 序扁平下标 k → 元素地址（ND 逐维取商余；1 维直算）
const uint8_t *mv_flat_addr(MemView *m, int64_t k) { // 非 static：methods.cpp 共用
    if (m->ndim == 1)
        return m->data + mv_strides(m)[0] * k;
    int64_t rest = m->len;
    const uint8_t *p = m->data;
    for (int d = 0; d < m->ndim; d++) {
        rest /= mv_shape(m)[d];
        int64_t idx = k / rest;
        k -= idx * rest;
        p += mv_strides(m)[d] * idx;
    }
    return p;
}
// 视图×视图按元素比较（released 恒等语义由调用方处理）：结构（ndim+各维）不等 → False
bool mv_eq_impl(VM &vm, Handle<MemView> hx, Handle<MemView> hy) {
    Root<MemView> x(vm, hx.value());
    Root<MemView> y(vm, hy.value());
    NoGCGuard ng(vm);
    MemView *xp = x.raw(ng), *yp = y.raw(ng);
    if (xp->ndim != yp->ndim)
        return false;
    for (uint32_t i = 0; i < xp->ndim; i++)
        if (mv_shape(xp)[i] != mv_shape(yp)[i])
            return false;
    if (xp->len == 0)
        return true;
    bool fast = xp->fmt == yp->fmt && xp->itemsize == yp->itemsize && xp->fmt != '?' && xp->fmt != 'f' && xp->fmt != 'd' &&
                xp->fmt != 'e' && (xp->contig & 1) && (yp->contig & 1);
    if (fast)
        return memcmp(xp->data, yp->data, (size_t)xp->len * xp->itemsize) == 0;
    for (uint32_t i = 0; i < xp->len; i++) { // nogc: 逐元素比较只产出布尔；unpack 产纯值
                                            // （int/bytes/float/bool），pyl_eq 不重入用户代码
        Value ea = mv_unpack_one(vm, mv_flat_addr(xp, (int64_t)i), xp->fmt, xp->itemsize);
        Value eb = mv_unpack_one(vm, mv_flat_addr(yp, (int64_t)i), yp->fmt, yp->itemsize);
        if (!pyl_eq(vm, ea, eb))
            return false;
    }
    return true;
}
// 视图 × bytes/bytearray
bool mv_eq_buffer(VM &vm, Handle<MemView> hx, Value other) {
    Root<MemView> x(vm, hx.value());
    uint32_t n = v_bl_len(other);
    NoGCGuard ng(vm);
    MemView *xp = x.raw(ng);
    if (xp->ndim != 1 || xp->fmt != 'B' || xp->itemsize != 1 || (uint64_t)mv_shape(xp)[0] != n)
        return false;
    if (xp->len == 0)
        return true;
    if (xp->contig & 1)
        return memcmp(xp->data, v_bl_data(other), n) == 0;
    for (uint32_t i = 0; i < xp->len; i++) { // nogc: 逐元素比较只产出布尔（同 mv_eq_impl）
        Value ea = mv_unpack_one(vm, mv_elem1(xp, (int64_t)i), xp->fmt, xp->itemsize);
        if (!pyl_eq(vm, ea, pyl_int(vm, v_bl_data(other)[i])))
            return false;
    }
    return true;
}
// 数据属性 getset 读（obj/nbytes/itemsize/format/readonly/ndim/shape/strides/suboffsets/
// c_contiguous/f_contiguous/contiguous）：命中写 *out 返回 true；未命中 false（落方法表）。released 后一律
// ValueError（CPython getset 前置 CHECK_RELEASED 同款；pyl_trygetattr 的吞错名单只有 AttributeError，ValueError
// 自然上抛——hasattr 行为同 CPython）
bool mv_getset(VM &vm, MemView *m, Str *name, Value *out) {
    if (mv_is_released(m))
        pyl_error(vm, EXC_VALUE, "operation forbidden on released memoryview object");
    if (str_eq(name, pyl_str_c(vm, "obj"))) {
        *out = m->owner;
        return true;
    }
    if (str_eq(name, pyl_str_c(vm, "nbytes"))) {
        *out = pyl_int(vm, (int64_t)m->len * (int64_t)m->itemsize);
        return true;
    }
    if (str_eq(name, pyl_str_c(vm, "itemsize"))) {
        *out = pyl_int(vm, m->itemsize);
        return true;
    }
    if (str_eq(name, pyl_str_c(vm, "format"))) {
        char f[2] = {(char)m->fmt, 0};
        *out = m->at_prefix ? v_ptrv(pyl_str_fmt(vm, "@%s", f)) : v_ptrv(pyl_str_new(vm, f, 1, false));
        return true;
    }
    if (str_eq(name, pyl_str_c(vm, "readonly"))) {
        *out = m->readonly ? VAL_TRUE : VAL_FALSE;
        return true;
    }
    if (str_eq(name, pyl_str_c(vm, "ndim"))) {
        *out = pyl_int(vm, m->ndim);
        return true;
    }
    if (str_eq(name, pyl_str_c(vm, "shape")) || str_eq(name, pyl_str_c(vm, "strides"))) {
        const int64_t *arr = str_eq(name, pyl_str_c(vm, "shape")) ? mv_shape(m) : mv_strides(m);
        Value elems[64];
        for (uint32_t i = 0; i < m->ndim; i++)
            elems[i] = pyl_int(vm, arr[i]);
        *out = v_ptrv(pyl_new_tuple(vm, elems, m->ndim));
        return true;
    }
    if (str_eq(name, pyl_str_c(vm, "suboffsets"))) {
        Value dummy[1];
        *out = v_ptrv(pyl_new_tuple(vm, dummy, 0)); // 恒空元组（本引擎无 PIL 导出者）
        return true;
    }
    if (str_eq(name, pyl_str_c(vm, "c_contiguous"))) {
        *out = (m->contig & 1) ? VAL_TRUE : VAL_FALSE;
        return true;
    }
    if (str_eq(name, pyl_str_c(vm, "f_contiguous"))) {
        *out = (m->contig & 2) ? VAL_TRUE : VAL_FALSE;
        return true;
    }
    if (str_eq(name, pyl_str_c(vm, "contiguous"))) {
        *out = (m->contig & 7) ? VAL_TRUE : VAL_FALSE;
        return true;
    }
    return false;
}

// MAPPINGPROXY_RO_MSG / mp_unwrap / v_is_mappingproxy defined in object_internal.h

// 二进制读软件缓冲的填充：rbuf 空时 fread 一块。EOF 后 len 恒 0（幂等）
static void file_rbuf_fill(VM &vm, File *f) {
    if (f->rbuf_pos < f->rbuf_len)
        return;
    FILE *fp = file_stream(vm, f);
    f->rbuf_len = fp ? (uint32_t)fread(f->rbuf, 1, sizeof f->rbuf, fp) : 0;
    f->rbuf_pos = 0;
}

// 块读一行：软件缓冲内 memchr 定位'\n'，余量留缓冲由后续 read 族排空——永不 fseek 回退。
static bool file_readline_block(VM &vm, File *f, StrBuf &sb) {
    if (f->std)
        return false;
    if (!f->binary && f->writable)
        return false; // 文本可写：CRT 文本模式翻译下预读回退字节数不可靠，保留逐字节路径
    f->rbuf_on = 1; // 激活：此后 read/seek/tell 走缓冲协同路径
    while (true) {
        if (f->rbuf_pos < f->rbuf_len) {
            char *base = f->rbuf + f->rbuf_pos;
            uint32_t avail = f->rbuf_len - f->rbuf_pos;
            void *nl = memchr(base, '\n', avail);
            if (nl) {
                uint32_t n = (uint32_t)((char *)nl - base) + 1; // 含换行
                sb.put(vm, base, n);
                f->rbuf_pos += n;
                return true;
            }
            sb.put(vm, base, avail); // 本块无换行：全量带走，继续填
            f->rbuf_pos = f->rbuf_len = 0;
        }
        file_rbuf_fill(vm, f);
        if (f->rbuf_len == 0)
            return true; // EOF
    }
}

// 按模式产 str|bytes 的统一读行（'b' 模式 → bytes；EOF → VAL_UNDEF）v0.11 非 UTF-8 文本
static bool enc_utf_xm(Str *e) { // utf-16/utf-32 家族（归一小写比对）
    if (!e)
        return false;
    char buf[8];
    uint32_t n = e->len < 7 ? e->len : 7;
    for (uint32_t i = 0; i < n; i++) {
        char c = e->data[i];
        if (c >= 'A' && c <= 'Z')
            c += 32;
        if (c == '_')
            c = '-';
        buf[i] = c;
    }
    buf[n] = 0;
    return strncmp(buf, "utf-16", 6) == 0 || strncmp(buf, "utf-32", 6) == 0;
}
Value file_readline_value(VM &vm, File *f) {
    if (f->closed || !file_stream(vm, f))
        return VAL_UNDEF;
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    FILE *fp = file_stream(vm, f);
    if (!file_readline_block(vm, f, sb)) {
        int c;
        while ((c = fgetc(fp)) != EOF) {
            sb.putc1(vm, (char)c);
            if (c == '\n')
                break;
        }
    }
    if (sb.len == 0) {
        sb.free_buf(vm);
        return VAL_UNDEF;
    }
    if (f->binary) {
        Bytes *b = pyl_new_bytes(vm, sb.p, sb.len);
        sb.free_buf(vm);
        return v_ptrv(b);
    }
    Str *eff = file_text_encoding(vm, f, fp);
    if (eff) {
        if (enc_utf_xm(eff))
            pyl_error(vm, EXC_VALUE,
                      "text line reading is not supported for '%.*s' "
                      "(use read() instead)",
                      (int)eff->len, eff->data);
        Str *s = pyl_codec_decode(vm, (const uint8_t *)sb.p, sb.len, eff, f->errs);
        sb.free_buf(vm);
        return v_ptrv(s);
    }
    Value r = v_ptrv(sb.finish(vm, false));
    return r;
}

} // namespace pyl

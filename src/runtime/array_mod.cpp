// array_mod.cpp — array 类型化数组模块。

#include "../nat_args.h"
#include "../pyl.h"

#include <cstdint>
#include <cstring>
#include <string>

namespace pyl {

namespace {

// ---- 型码表 ----
// cname 用于溢出报错文案（CPython _array_deserialize 域名同源）
struct ArrTcDef {
    char code;
    uint8_t isz;
    uint8_t is_float;
    uint8_t is_signed;
    const char *cname;
};
static const ArrTcDef k_tcs[] = {
    {'b', 1, 0, 1, "signed char"},
    {'B', 1, 0, 0, "unsigned byte integer"},
    {'h', 2, 0, 1, "short"},
    {'H', 2, 0, 0, "unsigned short integer"},
    {'i', 4, 0, 1, "int"},
    {'I', 4, 0, 0, "unsigned int integer"},
    {'l', (uint8_t)sizeof(long), 0, 1, "long"},
    {'L', (uint8_t)sizeof(long), 0, 0, "unsigned long integer"},
    {'q', 8, 0, 1, "long long"},
    {'Q', 8, 0, 0, "unsigned long long integer"},
    {'f', 4, 1, 0, "float"},
    {'d', 8, 1, 0, "double"},
};
static constexpr uint32_t k_ntc = (uint32_t)(sizeof(k_tcs) / sizeof(k_tcs[0]));

int8_t arr_tc_index(Str *s) {
    if (s->len != 1)
        return -1;
    for (uint32_t i = 0; i < k_ntc; i++)
        if (k_tcs[i].code == s->data[0])
            return (int8_t)i;
    return -1;
}

} // namespace

uint8_t arr_itemsize(const Array *a) { return k_tcs[a->tc].isz; }
char arr_typecode_char(const Array *a) { return k_tcs[a->tc].code; }

Array *pyl_new_array(VM &vm, char tc) {
    int8_t ix = -1;
    for (uint32_t i = 0; i < k_ntc; i++)
        if (k_tcs[i].code == tc) {
            ix = (int8_t)i;
            break;
        }
    if (ix < 0)
        pyl_error(vm, EXC_VALUE, "bad typecode (must be b, B, h, H, i, I, l, L, q, Q, f or d)");
    Array *a = (Array *)gc_alloc(vm, T_ARRAY, sizeof(Array));
    a->data = nullptr; // 先清（gc_alloc 不清零——半建对象被回收扫到不读垃圾字段）
    a->size = 0;
    a->cap = 0;
    a->exports = 0;
    a->tc = (uint8_t)ix;
    return a;
}

void arr_reserve(VM &vm, Array *a, uint32_t need_elems) {
    // 导出期任何改变长度的操作都必须拒绝（CPython 契约）；检查须在容量内早退之前。
    if (a->exports)
        pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
    if (need_elems > 0x7FFFFFFFu)
        pyl_error(vm, EXC_OVERFLOW, "array size overflow");
    if (need_elems <= a->cap)
        return;
    uint32_t nc = a->cap ? a->cap : 8;
    while (nc < need_elems) {
        if (nc > 0x3FFFFFFFu) {
            nc = need_elems;
            break;
        } // 再翻倍会越过 0x7FFFFFFF
        nc *= 2;
    }
    size_t isz = k_tcs[a->tc].isz;
    a->data = (uint8_t *)gc_block_grow_checked(vm, a->data, (size_t)a->cap * isz, (size_t)nc * isz);
    gc_payload_add(vm, (size_t)(nc - a->cap) * isz);
    a->cap = nc;
}

static inline int64_t arr_load_i64(const Array *a, uint32_t i) {
    const ArrTcDef &d = k_tcs[a->tc];
    uint64_t u = 0;
    memcpy(&u, a->data + (size_t)i * d.isz, d.isz); // 小端主机原生
    if (d.is_signed && d.isz < 8) {
        // 窄有符号型：memcpy 只填低字节、高位为零，须按元素宽度补符号扩展
        // （'b'{0xFF} → -1，否则 array('b',[-1])[0] 会读成 255）
        const uint32_t bits = (uint32_t)d.isz * 8;
        if (u & ((uint64_t)1 << (bits - 1)))
            u |= ~(((uint64_t)1 << bits) - 1);
    }
    return (int64_t)u;
}

// ---- 元素读写（object.cpp getitem/setitem/迭代共用） ----

Value arr_get_elem(VM &vm, Array *a, uint32_t i) {
    const ArrTcDef &d = k_tcs[a->tc];
    if (d.is_float) {
        double x;
        if (d.isz == 4) {
            float f;
            memcpy(&f, a->data + (size_t)i * 4, 4);
            x = f;
        } else {
            memcpy(&x, a->data + (size_t)i * 8, 8);
        }
        return v_dblv(x);
    }
    int64_t v = arr_load_i64(a, i);
    if (!d.is_signed && v < 0) {
        // 无符号域按 64 位读回（'B' 等窄型零扩展入 v 恒非负；仅 'Q' 高位可达此路）
        uint64_t u;
        memcpy(&u, a->data + (size_t)i * d.isz, d.isz);
        if (u > (uint64_t)INT64_MAX)
            return v_ptrv(bi_from_u64(vm, u));
        return pyl_int(vm, (int64_t)u);
    }
    return pyl_int(vm, v);
}

void arr_encode_elem(VM &vm, uint8_t tc, uint8_t *p, Value v) {
    const ArrTcDef &d = k_tcs[tc];
    if (d.is_float) {
        double x;
        if (!v_as_double_chk(vm, v, &x))
            pyl_error(vm, EXC_TYPE, "must be real number, not %s", pyl_type_name(vm, v));
        if (d.isz == 4) {
            float f = (float)x;
            memcpy(p, &f, 4);
        } else {
            memcpy(p, &x, 8);
        }
        return;
    }
    int64_t x;
    if (!v_as_int64(vm, v, &x)) {
        if (v_is_ptr(v) && v_ptr(v)->tt == T_BIGINT) {
            // 无符号域收 bigint（'Q' 到 2^64-1；有符号超 i64 恒溢出）
            uint64_t u;
            if (d.is_signed || !bi_as_u64((BigInt *)v_ptr(v), &u))
                pyl_error(vm, EXC_OVERFLOW, "int too large to convert");
            uint64_t umax0 = (d.isz >= 8) ? UINT64_MAX : ((uint64_t)1 << (d.isz * 8)) - 1;
            if (u > umax0)
                pyl_error(vm, EXC_OVERFLOW, "%s is greater than maximum", d.cname);
            memcpy(p, &u, d.isz);
            return;
        }
        pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, v));
    }
    if (!d.is_signed) {
        if (x < 0)
            pyl_error(vm, EXC_OVERFLOW, "can't convert negative int to unsigned");
        uint64_t umax = (d.isz >= 8) ? UINT64_MAX : ((uint64_t)1 << (d.isz * 8)) - 1;
        if ((uint64_t)x > umax)
            pyl_error(vm, EXC_OVERFLOW, "%s is greater than maximum", d.cname);
        uint64_t u = (uint64_t)x;
        memcpy(p, &u, d.isz);
        return;
    }
    int64_t smin = (d.isz >= 8) ? INT64_MIN : -((int64_t)1 << (d.isz * 8 - 1));
    int64_t smax = (d.isz >= 8) ? INT64_MAX : ((int64_t)1 << (d.isz * 8 - 1)) - 1;
    if (x > smax)
        pyl_error(vm, EXC_OVERFLOW, "%s is greater than maximum", d.cname);
    if (x < smin)
        pyl_error(vm, EXC_OVERFLOW, "%s is less than minimum", d.cname);
    memcpy(p, &x, d.isz);
}

void arr_set_elem(VM &vm, Array *a, uint32_t i, Value v) {
    arr_encode_elem(vm, a->tc, a->data + (size_t)i * k_tcs[a->tc].isz, v);
}

bool arr_elem_eq(VM &vm, Handle<Array> ha, uint32_t i, Value v) {
    Root<Array> a(vm, ha.value());
    // == 按元素值（跨型码等值语义的底座：元素装箱后 pyl_eq——int/double 数值等值）
    Value ea;
    {
        NoGCGuard ng(vm);
        ea = arr_get_elem(vm, a.raw(ng), i);
    }
    return pyl_eq(vm, ea, v);
}

bool arr_eq(VM &vm, Handle<Array> ha, Handle<Array> hb) {
    Root<Array> a(vm, ha.value());
    Root<Array> b(vm, hb.value());
    if (a.value() == b.value())
        return true;
    if (a->size != b->size)
        return false;
    for (uint32_t i = 0; i < a->size; i++) {
        if (i >= a->size || i >= b->size)
            return false; // pyl_eq 可跑用户 __eq__ 并缩容任一表
        Value ea, eb;
        {
            NoGCGuard ng(vm);
            Array *ap = a.raw(ng), *bp = b.raw(ng);
            ea = arr_get_elem(vm, ap, i);
            eb = arr_get_elem(vm, bp, i);
        }
        if (!pyl_eq(vm, ea, eb))
            return false;
    }
    return true;
}

namespace {

// ---- 方法（MSELF=Array*） ----

static Value m_arr_append(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "append");
    Root<Value> pa(vm, MSELF); // array 可搬：arr_encode 走 v_as_int64/v_as_double（__index__ 是 GC 点）
    auto A = [&]() -> Array * { return (Array *)v_ptr(pa.get()); };
    arr_reserve(vm, A(), A()->size + 1);
    arr_set_elem(vm, A(), A()->size, MARG(1));
    A()->size += 1;
    return VAL_NONE;
}

// 追加多个元素前的容量请求：a->size + add 用 64 位求和——uint32 相加会回绕成小值，
// 使 arr_reserve 不扩容而随后的 memcpy 按 add 个元素写 → 堆越界写。
static void arr_reserve_add(VM &vm, Array *a, uint32_t add) {
    uint64_t need = (uint64_t)a->size + add;
    if (need > 0x7FFFFFFFu)
        pyl_error(vm, EXC_OVERFLOW, "array size overflow");
    arr_reserve(vm, a, (uint32_t)need);
}

static Value m_arr_extend(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "extend");
    Root<Value> pa(vm, MSELF); // array 可搬：迭代/编码回调里会跑 GC
    auto A = [&]() -> Array * { return (Array *)v_ptr(pa.get()); };
    Value src = MARG(1);
    if (v_is_ptr(src) && v_ptr(src)->tt == T_ARRAY) {
        Array *o = (Array *)v_ptr(src);
        if (o->tc != A()->tc)
            pyl_error(vm, EXC_TYPE, "can only extend with array of same kind");
        uint32_t n = o->size; // a.extend(a)：arr_reserve 可能搬移 a->data，o->data 随之悬垂——先记尺寸
        arr_reserve_add(vm, A(), n);
        if (n) {                                                 // L19：空数组 data 可为空，禁止 memcpy(nullptr,...,0)
            const uint8_t *s = (o == A()) ? A()->data : o->data; // 自扩展：源取搬移后的新指针
            memcpy(A()->data + (size_t)A()->size * arr_itemsize(A()), s, (size_t)n * arr_itemsize(o));
            A()->size += n;
        }
        return VAL_NONE;
    }
    IterGuard ig(vm, src); // 任意可迭代：逐元素 append（__iter__ 可重入——守卫化）
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        arr_reserve(vm, A(), A()->size + 1);
        arr_set_elem(vm, A(), A()->size, out);
        A()->size += 1;
    }
    return VAL_NONE;
}

static Value m_arr_tobytes(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Array *a = (Array *)v_ptr(MSELF);
    uint64_t nb = (uint64_t)a->size * arr_itemsize(a);
    if (nb > 0xFFFFFFFFull)
        pyl_error(vm, EXC_OVERFLOW, "array tobytes too large");
    return v_ptrv(pyl_new_bytes(vm, a->data, (uint32_t)nb));
}

static Value m_arr_frombytes(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "frombytes");
    Root<Value> pa(vm, MSELF); // array 可搬：pyl_buffer_view 可跑用户代码
    auto A = [&]() -> Array * { return (Array *)v_ptr(pa.get()); };
    const uint8_t *d = nullptr; // R12：创建即 nullptr（pyl_buffer_view 出参填充）
    uint32_t n = 0;
    if (!pyl_buffer_view(vm, MARG(1), &d, &n))
        pyl_error(vm, EXC_TYPE, "a bytes-like object is required, not '%s'", pyl_type_name(vm, MARG(1)));
    uint8_t isz = arr_itemsize(A());
    if (n % isz != 0)
        pyl_error(vm, EXC_VALUE, "bytes length not a multiple of item size");
    arr_reserve_add(vm, A(), n / isz);
    if (v_is_ptr(MARG(1)) && v_ptr(MARG(1)) == (GCObject *)A())
        d = A()->data; // 自扩展 realloc 后刷新指针
    if (n)
        memcpy(A()->data + (size_t)A()->size * isz, d, n);
    A()->size += n / isz;
    return VAL_NONE;
}

static Value m_arr_fromlist(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "fromlist");
    Root<Value> pa(vm, MSELF); // array 可搬：迭代/编码回调里会跑 GC
    auto A = [&]() -> Array * { return (Array *)v_ptr(pa.get()); };
    IterGuard ig(vm, MARG(1));
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        arr_reserve(vm, A(), A()->size + 1);
        arr_set_elem(vm, A(), A()->size, out);
        A()->size += 1;
    }
    return VAL_NONE;
}

static Value m_arr_tolist(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Array *a = (Array *)v_ptr(MSELF);
    Root<List> l(vm, pyl_new_list(vm)); // 精确根：结果列表跨逐元素装箱存活
    for (uint32_t i = 0; i < a->size; i++) {
        list_push(vm, l, arr_get_elem(vm, a, i));
    }
    return v_ptrv(l);
}

static Value m_arr_count(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "count");
    Root<Value> pa(vm, MSELF); // array 可搬：arr_elem_eq → pyl_eq 可跑用户 __eq__
    auto A = [&]() -> Array * { return (Array *)v_ptr(pa.get()); };
    uint32_t c = 0;
    for (uint32_t i = 0; i < A()->size; i++) {
        if (arr_elem_eq(vm, ::pyl::root_arg<Array>(vm, A()), i, MARG(1)))
            c++;
    }
    return pyl_int(vm, (int64_t)c);
}

static Value m_arr_index(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "index");
    Root<Value> pa(vm, MSELF); // array 可搬：v_as_int64 / __eq__ 都是 GC 点
    auto A = [&]() -> Array * { return (Array *)v_ptr(pa.get()); };
    int64_t st = 0, en = (int64_t)A()->size;
    if (MNARG(2)) {
        if (!v_as_int64(vm, MARG(2), &st))
            pyl_error(vm, EXC_TYPE, "slice indices must be integers or have an __index__ method");
        if (st < 0)
            st += A()->size;
        if (st < 0)
            st = 0;
        if (st > (int64_t)A()->size)
            st = A()->size;
    }
    if (MNARG(3)) {
        if (!v_as_int64(vm, MARG(3), &en))
            pyl_error(vm, EXC_TYPE, "slice indices must be integers or have an __index__ method");
        if (en < 0)
            en += A()->size;
        if (en < 0)
            en = 0;
        if (en > (int64_t)A()->size)
            en = A()->size;
    }
    for (int64_t i = st; i < en; i++) {
        if (i < 0 || (uint32_t)i >= A()->size)
            break; // __eq__ 重入缩容：边界已失效
        if (arr_elem_eq(vm, ::pyl::root_arg<Array>(vm, A()), (uint32_t)i, MARG(1)))
            return pyl_int(vm, i);
    }
    pyl_error(vm, EXC_VALUE, "array.index(x): x not in array");
    return VAL_NONE;
}

static Value m_arr_insert(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "insert");
    Root<Value> pa(vm, MSELF); // array 可搬：__index__ / arr_encode_elem 都是 GC 点
    auto A = [&]() -> Array * { return (Array *)v_ptr(pa.get()); };
    int64_t i;
    if (!v_as_int64(vm, MARG(1), &i))
        pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, MARG(1)));
    if (i < 0)
        i += A()->size;
    if (i < 0)
        i = 0;
    if (i > (int64_t)A()->size)
        i = A()->size;
    uint8_t isz = arr_itemsize(A());
    uint8_t tmp[8];
    arr_encode_elem(vm, A()->tc, tmp, MARG(2)); // 先校验并编码：防抛错时破坏原数组长度/元素
    if (A()->exports)
        pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
    if (i > (int64_t)A()->size)
        i = A()->size;
    arr_reserve(vm, A(), A()->size + 1);
    memmove(A()->data + (size_t)(i + 1) * isz, A()->data + (size_t)i * isz, (size_t)(A()->size - (uint32_t)i) * isz);
    A()->size += 1;
    memcpy(A()->data + (size_t)i * isz, tmp, isz);
    return VAL_NONE;
}

static Value m_arr_pop(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Root<Value> pa(vm, MSELF); // array 可搬：v_as_int64 可跑 __index__
    auto A = [&]() -> Array * { return (Array *)v_ptr(pa.get()); };
    if (A()->exports)
        pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
    if (A()->size == 0)
        pyl_error(vm, EXC_INDEX, "pop from empty array");
    int64_t i = (int64_t)A()->size - 1;
    if (MNARG(1)) {
        if (!v_as_int64(vm, MARG(1), &i))
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, MARG(1)));
        if (i < 0)
            i += A()->size;
        if (i < 0 || i >= (int64_t)A()->size)
            pyl_error(vm, EXC_INDEX, "pop index out of range");
    }
    uint8_t isz = arr_itemsize(A());
    Value out = arr_get_elem(vm, A(), (uint32_t)i);
    memmove(A()->data + (size_t)i * isz, A()->data + (size_t)(i + 1) * isz,
            (size_t)(A()->size - (uint32_t)i - 1) * isz);
    A()->size -= 1;
    return out;
}

static Value m_arr_remove(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "remove");
    Root<Value> pa(vm, MSELF); // array 可搬：arr_elem_eq → pyl_eq 可跑用户 __eq__
    auto A = [&]() -> Array * { return (Array *)v_ptr(pa.get()); };
    if (A()->exports)
        pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
    for (uint32_t i = 0; i < A()->size; i++) {
        if (arr_elem_eq(vm, ::pyl::root_arg<Array>(vm, A()), i, MARG(1))) {
            if (i >= A()->size)
                break; // __eq__ 重入缩容：目标元素已被移走
            // __eq__ 可重入建 memoryview(a) 导出缓冲：缩容前复核（与入口检查同律）
            if (A()->exports)
                pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
            uint8_t isz = arr_itemsize(A());
            memmove(A()->data + (size_t)i * isz, A()->data + (size_t)(i + 1) * isz, (size_t)(A()->size - i - 1) * isz);
            A()->size -= 1;
            return VAL_NONE;
        }
    }
    pyl_error(vm, EXC_VALUE, "array.remove(x): x not in array");
    return VAL_NONE;
}

static Value m_arr_reverse(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Array *a = (Array *)v_ptr(MSELF);
    if (a->size < 2)
        return VAL_NONE; // 空/单元素：旧版 a->size-1 无符号下溢 → 越界读写
    uint8_t isz = arr_itemsize(a);
    uint8_t tmp[8];
    for (uint32_t i = 0, j = a->size - 1; i < j; i++, j--) {
        memcpy(tmp, a->data + (size_t)i * isz, isz);
        memcpy(a->data + (size_t)i * isz, a->data + (size_t)j * isz, isz);
        memcpy(a->data + (size_t)j * isz, tmp, isz);
    }
    return VAL_NONE;
}

static Value m_arr_buffer_info(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Array *a = (Array *)v_ptr(MSELF);
    // CPython 3.12 实测：(address, length) 二元组（3.15 同型——非 dict）
    Value kv[2] = {pyl_len_val(vm, (uint64_t)(uintptr_t)a->data), pyl_int(vm, (int64_t)a->size)};
    return v_ptrv(pyl_new_tuple(vm, kv, 2));
}

// typecode / itemsize 只读属性
static Value m_arr_typecode(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Array *a = (Array *)v_ptr(MSELF);
    return v_ptrv(pyl_str_new(vm, &k_tcs[a->tc].code, 1, true));
}
static Value m_arr_itemsize(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Array *a = (Array *)v_ptr(MSELF);
    return pyl_int(vm, arr_itemsize(a));
}

} // namespace

// repr / 拼接 / 重复（object.cpp pyl_repr/pyl_arith 调用）
Str *arr_repr(VM &vm, Handle<Array> ha) {
    Root<Array> a(vm, ha.value());
    std::string s = "array('";
    s.push_back(k_tcs[a->tc].code);
    if (a->size == 0) {
        s += "')"; // 空数组无列表部（CPython：repr(array('d')) == "array('d')"）
        return pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
    }
    s += "', [";
    for (uint32_t i = 0; i < a->size; i++) {
        if (i)
            s += ", ";
        Value ev;
        {
            NoGCGuard ng(vm);
            ev = arr_get_elem(vm, a.raw(ng), i);
        }
        Str *r = pyl_repr(vm, ev);
        s.append(r->data, r->len);
    }
    s += "])";
    return pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
}

Array *arr_concat(VM &vm, Array *a, Array *b) {
    if (a->tc != b->tc)
        pyl_error(vm, EXC_TYPE, "bad argument type for built-in operation");
    const uint64_t total = (uint64_t)a->size + (uint64_t)b->size;
    if (total > 0x7FFFFFFFu)
        pyl_error(vm, EXC_OVERFLOW, "array size overflow");
    Array *r = pyl_new_array(vm, k_tcs[a->tc].code);
    arr_reserve(vm, r, (uint32_t)total);
    uint8_t isz = arr_itemsize(a);
    if (a->size)
        memcpy(r->data, a->data, (size_t)a->size * isz); // L19：空数组不传空指针给 memcpy
    if (b->size)
        memcpy(r->data + (size_t)a->size * isz, b->data, (size_t)b->size * isz);
    r->size = (uint32_t)total;
    return r;
}

Array *arr_repeat(VM &vm, Array *a, int64_t n) {
    if (n < 0)
        n = 0;
    Array *r = pyl_new_array(vm, k_tcs[a->tc].code);
    if (a->size == 0 || n == 0)
        return r; // 空数组/零次：避免按 n 次零长 memcpy 空转（如 *10**12 挂起）
    if ((uint64_t)n > 0x7FFFFFFFu / a->size)
        pyl_error(vm, EXC_OVERFLOW, "array size overflow");
    uint64_t total = (uint64_t)a->size * (uint64_t)n;
    if (total > 0x7FFFFFFFu)
        pyl_error(vm, EXC_OVERFLOW, "array size overflow");
    arr_reserve(vm, r, (uint32_t)total);
    uint8_t isz = arr_itemsize(a);
    for (int64_t i = 0; i < n; i++)
        memcpy(r->data + (size_t)((uint64_t)a->size * (uint64_t)i) * isz, a->data, (size_t)a->size * isz);
    r->size = (uint32_t)total;
    return r;
}

// 切片读：array[a:b:c] → 同型码新数组（object.cpp slice_bounds 供界算）
Array *arr_slice(VM &vm, Array *a, int64_t lo, int64_t hi, int64_t st) {
    int64_t n = 0;
    if (st > 0) {
        if (lo < hi)
            n = (int64_t)(((uint64_t)(hi - lo) - 1) / (uint64_t)st + 1);
    } else {
        uint64_t ast = (uint64_t)(-(st + 1)) + 1;
        if (lo > hi)
            n = (int64_t)(((uint64_t)(lo - hi) - 1) / ast + 1);
    }
    Array *r = pyl_new_array(vm, k_tcs[a->tc].code);
    arr_reserve(vm, r, (uint32_t)n);
    uint8_t isz = arr_itemsize(a);
    for (int64_t k = 0; k < n; k++) {
        int64_t idx = lo + k * st;
        memcpy(r->data + (size_t)k * isz, a->data + (size_t)idx * isz, isz);
    }
    r->size = (uint32_t)n;
    return r;
}

namespace {

// 构造：array(typecode[, initializer])——prim_type_call PK_ARRAY 分支转发
Value array_ctor(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "array() takes at least 1 argument (0 given)");
    Value tcv = ARG(0);
    if (!(v_is_ptr(tcv) && v_ptr(tcv)->tt == T_STR && ((Str *)v_ptr(tcv))->len == 1))
        pyl_error(vm, EXC_TYPE, "array() argument 1 must be a unicode character, not %s", pyl_type_name(vm, tcv));
    Root<Array> a(vm, pyl_new_array(vm, ((Str *)v_ptr(tcv))->data[0]));
    if (nargs >= 2) {
        Value init = ARG(1);
        if (v_is_ptr(init) && v_ptr(init)->tt == T_BYTES && a->size == 0) {
            // bytes 初始化走 frombytes 语义（CPython：array('h', b'\x01\x00') 直接装载）
            const ArrTcDef &d = k_tcs[a->tc];
            const uint8_t *bd = nullptr; // R12：创建即 nullptr（pyl_buffer_view 出参填充）
            uint32_t bn = 0;
            pyl_buffer_view(vm, init, &bd, &bn);
            if (bn % d.isz != 0)
                pyl_error(vm, EXC_VALUE, "bytes length not a multiple of item size");
            {
                NoGCGuard ng(vm);
                arr_reserve(vm, a.raw(ng), bn / d.isz);
            }
            if (bn)
                memcpy(a->data, bd, bn); // L19
            a->size = bn / d.isz;
        } else if (!v_is_none(init)) {
            IterGuard ig(vm, init); // 任意可迭代（list/generator/range 等：逐元素）
            Value out;
            while (true) {
                if (!ig.next(&out))
                    break;
                uint32_t cur = a->size;
                {
                    NoGCGuard ng(vm);
                    Array *ap = a.raw(ng);
                    arr_reserve(vm, ap, cur + 1);
                    arr_set_elem(vm, ap, cur, out);
                }
                a->size = cur + 1;
            }
        }
    }
    return a.value();
}

} // namespace

void rt_register_array_core(VM &vm) {
    // 类型对象 + 方法表（csv_mod 同型：方法表挂模块文件内）
    reg_method(vm, PK_ARRAY, "append", m_arr_append);
    reg_method(vm, PK_ARRAY, "extend", m_arr_extend);
    reg_method(vm, PK_ARRAY, "tobytes", m_arr_tobytes);
    reg_method(vm, PK_ARRAY, "frombytes", m_arr_frombytes);
    reg_method(vm, PK_ARRAY, "fromlist", m_arr_fromlist);
    reg_method(vm, PK_ARRAY, "tolist", m_arr_tolist);
    reg_method(vm, PK_ARRAY, "count", m_arr_count);
    reg_method(vm, PK_ARRAY, "index", m_arr_index);
    reg_method(vm, PK_ARRAY, "insert", m_arr_insert);
    reg_method(vm, PK_ARRAY, "pop", m_arr_pop);
    reg_method(vm, PK_ARRAY, "remove", m_arr_remove);
    reg_method(vm, PK_ARRAY, "reverse", m_arr_reverse);
    reg_method(vm, PK_ARRAY, "buffer_info", m_arr_buffer_info);
    // typecode/itemsize 是数据属性（object.cpp lookup/getattr 双路拦截），不作方法登记

    Module *m = (Module *)v_ptr(native_register_module(vm, "array"));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "array"), v_ptrv(vm.prim_types[PK_ARRAY]));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "typecodes"),
                 v_ptrv(pyl_str_new(vm, "bBhHiIlLqQfd", 12, true)));
}

// prim_type_call PK_ARRAY 分支转发（vm.cpp）
Value arr_type_construct(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (kw && kw->elive)
        pyl_error(vm, EXC_TYPE, "array() takes no keyword arguments");
    return array_ctor(vm, args_base, nargs, Handle<Dict>());
}

} // namespace pyl

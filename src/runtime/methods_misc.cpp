// methods_misc.cpp — int 方法、内建继承子类与方法表总注册入口

#include "methods_internal.h"

namespace pyl {

// 方法表登记
Native *reg_method(VM &vm, PrimKind k, const char *name, NativeFn fn) {
    return pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.method_tables[k]), name, fn);
}

// 建 Native 并登记进任意 Dict 的唯一实身
Native *pyl_reg_native(VM &vm, Handle<Dict> htarget, const char *name, NativeFn fn, void *user) {
    Root<Dict> target(vm, htarget.value());
    Native *n = (Native *)gc_alloc(vm, T_NATIVE, sizeof(Native));
    n->name = nullptr;
    n->owner = VAL_NONE;
    n->name = pyl_str_c(vm, name);
    if (n->name)
        gc_barrier(vm, (GCObject *)n, v_ptrv(n->name)); // Native 出生即 OLD、name 可为幼年（L10）
    n->fn = fn;
    n->user = user;
    n->user_free = nullptr;
    n->flags = 0;
    n->mode = NATIVE_SYNC;
    n->fast_id = NAT_FAST_NONE;
    n->block_fn = nullptr;
    dict_set_str_internal(vm, ::pyl::root_arg(vm, target), n->name, v_ptrv(n));
    return n; // n 已由 target 生根
}

// 抛模块级异常类实例（声明注释见 pyl.h）
[[noreturn]] void pyl_throw_module_exc(VM &vm, const char *mod, const char *cls, const char *fallback_fmt,
                                       const char *msg, const char *exc_msg) {
    Value mv, c;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, mod), &mv) && v_is_ptr(mv) &&
        v_ptr(mv)->tt == T_MODULE &&
        dict_get_str_internal(vm, ::pyl::root_arg(vm, ((Module *)v_ptr(mv))->globals), pyl_str_c(vm, cls), &c) && v_is_ptr(c) &&
        v_ptr(c)->tt == T_TYPE) {
        const char *m = exc_msg ? exc_msg : msg;
        Value args[1] = {v_ptrv(pyl_str_new(vm, m, (uint32_t)strlen(m), false))};
        Value inst = pyl_call(vm, c, args, 1); // 传不钉：实参在 pyl_call 入口压栈成根
        pyl_throw(vm, inst);
    }
    pyl_error(vm, EXC_VALUE, fallback_fmt, msg);
}

// ---------------- int：bit_length / to_bytes / from_bytes ----------------
static bool int_byteorder_little(VM &vm, Value v, const char *who) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "%s() byteorder must be str, not '%s'", who, pyl_type_name(vm, v));
    Str *s = (Str *)v_ptr(v);
    if (s->len == 6 && memcmp(s->data, "little", 6) == 0)
        return true;
    if (s->len == 3 && memcmp(s->data, "big", 3) == 0)
        return false;
    pyl_error(vm, EXC_VALUE, "byteorder must be either 'little' or 'big'");
}
static Value m_int_bit_length(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "bit_length() takes no arguments (%d given)", nargs - 1);
    Value self = MSELF;
    int64_t i;
    if (v_as_int64(vm, self, &i)) { // int48 / bool / Int64
        uint64_t m = i < 0 ? (uint64_t)(-(i + 1)) + 1 : (uint64_t)i;
        int64_t bits = 0;
        while (m) {
            bits++;
            m >>= 1;
        }
        return pyl_int(vm, bits);
    }
    BigInt *b = bi_of_value(vm, self);
    if (b->len == 0)
        return pyl_int(vm, 0);
    int64_t bits = (int64_t)(b->len - 1) * 30;
    uint64_t top = b->limbs[b->len - 1];
    while (top) {
        bits++;
        top >>= 1;
    }
    return pyl_int(vm, bits);
}
// int64 直写（to_bytes 快路径；调用方已校验 length 非负且已上限）
static Bytes *int64_to_bytes_impl(VM &vm, int64_t iv, int64_t length, bool signed_, bool little) {
    bool neg = iv < 0;
    if (!signed_ && neg)
        pyl_error(vm, EXC_OVERFLOW, "can't convert negative int to unsigned");
    uint64_t mag = neg ? (uint64_t)(-(iv + 1)) + 1 : (uint64_t)iv;
    uint32_t need = 0;
    for (uint64_t m = mag; m; m >>= 8)
        need++;
    if ((uint64_t)need > (uint64_t)length)
        pyl_error(vm, EXC_OVERFLOW, "int too big to convert");
    Bytes *out = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + (size_t)length);
    out->len = (uint32_t)length;
    out->hash = 0;
    uint8_t *p = (uint8_t *)out->data;
    if (length)
        memset(p, 0, (size_t)length);
    for (int64_t i = length; i-- > 0 && mag;) {
        p[i] = (uint8_t)(mag & 0xFF);
        mag >>= 8;
    }
    if (signed_ && length > 0) {
        if (!neg) {
            if (p[0] & 0x80)
                pyl_error(vm, EXC_OVERFLOW, "int too big to convert"); // 正值占满符号位
        } else {
            bool exactly_min = p[0] == 0x80;
            for (int64_t i = 1; exactly_min && i < length; i++)
                if (p[i] != 0)
                    exactly_min = false;
            if ((p[0] & 0x80) && !exactly_min)
                pyl_error(vm, EXC_OVERFLOW, "int too big to convert");
            for (int64_t i = 0; i < length; i++)
                p[i] = (uint8_t)~p[i];
            int carry = 1;
            for (int64_t i = length; i-- > 0 && carry;) {
                int s = p[i] + carry;
                p[i] = (uint8_t)s;
                carry = s >> 8;
            }
        }
    }
    if (little) { // 大端结果整体反转
        for (int64_t i = 0, j = length - 1; i < j; i++, j--) {
            uint8_t t = p[i];
            p[i] = p[j];
            p[j] = t;
        }
    }
    return out;
}
// int.to_bytes(length=1, byteorder='big', *, signed=False)
static Value m_int_to_bytes(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "to_bytes() takes at most 3 arguments (%d given)", nargs - 1);
    if (nargs == 3 && !kw) { // 常见形态（length, byteorder）零根槽开销快路径
        Value selfv = MSELF, lv = ARG(1), bov = ARG(2);
        if (!v_is_bigint(selfv) && v_is_int_kind(vm, selfv) && v_is_int_kind(vm, lv) && v_is_ptr(bov) &&
            v_ptr(bov)->tt == T_STR) {
            Str *bos = (Str *)v_ptr(bov);
            int bo = -1;
            if (bos->len == 6 && memcmp(bos->data, "little", 6) == 0)
                bo = 1;
            else if (bos->len == 3 && memcmp(bos->data, "big", 3) == 0)
                bo = 0;
            int64_t length, iv;
            if (bo >= 0 && v_as_int64(vm, lv, &length) && v_as_int64(vm, selfv, &iv)) {
                if (length < 0)
                    pyl_error(vm, EXC_VALUE, "length cannot be negative");
                if (length > 0x7FFFFFF0ll)
                    pyl_error(vm, EXC_OVERFLOW, "int too big to convert");
                return v_ptrv(int64_to_bytes_impl(vm, iv, length, false, bo == 1));
            }
        }
    }
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    Value lengthv = VAL_UNDEF, byteorderv = VAL_UNDEF, signedv = VAL_UNDEF, kv;
    Root<Value> lplen(RootLocalTag{}, vm, lengthv), lpbo(RootLocalTag{}, vm, byteorderv),
        lpsign(RootLocalTag{}, vm, signedv);
    if (nargs >= 2)
        lengthv = ARG(1);
    if (nargs >= 3)
        byteorderv = ARG(2);
    if (KW()) {
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "length"), &kv)) {
            if (lengthv != VAL_UNDEF)
                pyl_error(vm, EXC_TYPE, "to_bytes() got multiple values for argument 'length'");
            lengthv = kv;
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "byteorder"), &kv)) {
            if (byteorderv != VAL_UNDEF)
                pyl_error(vm, EXC_TYPE, "to_bytes() got multiple values for argument 'byteorder'");
            byteorderv = kv;
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "signed"), &kv))
            signedv = kv;
    }
    int64_t length = 1;
    if (lengthv != VAL_UNDEF) {
        if (!v_as_int64(vm, lengthv, &length))
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, lengthv));
        if (length < 0)
            pyl_error(vm, EXC_VALUE, "length cannot be negative");
        if (length > 0x7FFFFFF0ll)
            pyl_error(vm, EXC_OVERFLOW, "int too big to convert");
    }
    bool little = byteorderv != VAL_UNDEF ? int_byteorder_little(vm, byteorderv, "to_bytes") : false;
    bool signed_ = signedv != VAL_UNDEF && v_truthy_raw(signedv);
    Value self = MSELF;
    if (!v_is_int_kind(vm, self) && !v_is_bigint(self))
        pyl_error(vm, EXC_TYPE, "descriptor 'to_bytes' requires a 'int' object but received a '%s'",
                  pyl_type_name(vm, self));
    if (!v_is_bigint(self) && v_is_int_kind(vm, self)) { // int64 快路径：不建 BigInt / std::vector
        int64_t iv = 0;
        if (!v_as_int64(vm, self, &iv))
            pyl_error(vm, EXC_TYPE, "descriptor 'to_bytes' requires a 'int' object but received a '%s'",
                      pyl_type_name(vm, self));
        return v_ptrv(int64_to_bytes_impl(vm, iv, length, signed_, little));
    }
    BigInt *b = bi_of_value(vm, self);
    if (!signed_ && b->neg)
        pyl_error(vm, EXC_OVERFLOW, "can't convert negative int to unsigned");
    Bytes *out = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (size_t)length);
    out->len = (uint32_t)length;
    out->hash = 0;
    Root<Value> pg(vm, v_ptrv(out));
    if (!bi_fill_be(vm, b, (uint8_t *)out->data, (uint32_t)length))
        pyl_error(vm, EXC_OVERFLOW, "int too big to convert");
    if (signed_ && length > 0) {
        bool top = (((const uint8_t *)out->data)[0] & 0x80) != 0;
        if (!b->neg) {
            if (top)
                pyl_error(vm, EXC_OVERFLOW, "int too big to convert"); // 正值占满符号位
        } else {
            bool exactly_min = ((const uint8_t *)out->data)[0] == 0x80;
            for (int64_t i = 1; exactly_min && i < length; i++)
                if (((const uint8_t *)out->data)[i] != 0)
                    exactly_min = false;
            if (top && !exactly_min)
                pyl_error(vm, EXC_OVERFLOW, "int too big to convert");
            // 负数：length 字节二补码 = ~|v| + 1
            uint8_t *p = (uint8_t *)out->data;
            for (int64_t i = 0; i < length; i++)
                p[i] = (uint8_t)~p[i];
            int carry = 1;
            for (int64_t i = length; i-- > 0 && carry;) {
                int s = p[i] + carry;
                p[i] = (uint8_t)s;
                carry = s >> 8;
            }
        }
    }
    if (little) { // 大端结果整体反转
        uint8_t *p = (uint8_t *)out->data;
        for (int64_t i = 0, j = length - 1; i < j; i++, j--) {
            uint8_t t = p[i];
            p[i] = p[j];
            p[j] = t;
        }
    }
    return v_ptrv(out);
}
// int.from_bytes(bytes, byteorder='big', *, signed=False)（W_CLASSMETHOD：ARG(0)=cls）
static Value m_int_from_bytes(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "from_bytes() missing required argument 'bytes' (pos 1)");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "from_bytes() takes at most 2 arguments (%d given)", nargs - 1);
    if (nargs == 3 && !kw) { // 常见形态（bytes, byteorder）零根槽开销快路径；长/带符号走通用
        Value cls = ARG(0), dv = ARG(1), bov = ARG(2);
        if (v_is_byteslike(dv) && v_is_ptr(bov) && v_ptr(bov)->tt == T_STR && v_is_ptr(cls) &&
            v_ptr(cls)->tt == T_TYPE && cls == v_ptrv(vm.prim_types[PK_INT])) {
            Str *bos = (Str *)v_ptr(bov);
            int bo = -1;
            if (bos->len == 6 && memcmp(bos->data, "little", 6) == 0)
                bo = 1;
            else if (bos->len == 3 && memcmp(bos->data, "big", 3) == 0)
                bo = 0;
            if (bo >= 0) {
                uint32_t n = v_bl_len(dv);
                const uint8_t *p = v_bl_data(dv);
                bool little = bo == 1;
                if (n < 8 || (n == 8 && (p[little ? 7 : 0] & 0x80) == 0)) {
                    uint64_t acc = 0;
                    if (little) {
                        for (uint32_t i = n; i-- > 0;)
                            acc = (acc << 8) | p[i];
                    } else {
                        for (uint32_t i = 0; i < n; i++)
                            acc = (acc << 8) | p[i];
                    }
                    return pyl_int(vm, (int64_t)acc);
                }
            }
        }
    }
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    Value datav = ARG(1), byteorderv = VAL_UNDEF, signedv = VAL_UNDEF, kv;
    Root<Value> lpdata(RootLocalTag{}, vm, datav), lpbo(RootLocalTag{}, vm, byteorderv),
        lpsign(RootLocalTag{}, vm, signedv);
    if (nargs >= 3)
        byteorderv = ARG(2);
    if (KW()) {
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "byteorder"), &kv)) {
            if (byteorderv != VAL_UNDEF)
                pyl_error(vm, EXC_TYPE, "from_bytes() got multiple values for argument 'byteorder'");
            byteorderv = kv;
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "signed"), &kv))
            signedv = kv;
    }
    bool little = byteorderv != VAL_UNDEF ? int_byteorder_little(vm, byteorderv, "from_bytes") : false;
    bool signed_ = signedv != VAL_UNDEF && v_truthy_raw(signedv);
    const uint8_t *p = nullptr;
    uint32_t n = 0;
    Value pinv = VAL_NONE;
    if (v_is_byteslike(datav)) {
        p = v_bl_data(datav);
        n = v_bl_len(datav);
    } else if (v_is_memview(datav)) {
        MemView *m = (MemView *)v_ptr(datav);
        mv_check_live(vm, m);
        Bytes *flat = mv_to_bytes_flat(vm, m, false);
        pinv = v_ptrv(flat);
        p = (const uint8_t *)flat->data;
        n = flat->len;
    } else {
        pyl_error(vm, EXC_TYPE, "cannot convert '%s' object to bytes", pyl_type_name(vm, datav));
    }
    Root<Value> pg(vm, pinv);
    Value r;
    bool fast_done = false;
    if (n < 8 || (n == 8 && (signed_ || (p[little ? 7 : 0] & 0x80) == 0))) {
        // <=8 字节快路径：直接累加进 uint64 再 canon（免建 BigInt）
        uint64_t acc = 0;
        if (little) {
            for (uint32_t i = n; i-- > 0;)
                acc = (acc << 8) | p[i];
        } else {
            for (uint32_t i = 0; i < n; i++)
                acc = (acc << 8) | p[i];
        }
        int64_t val;
        if (n == 8) {
            val = (int64_t)acc; // 8 字节完整二补码/无符号 <= INT64_MAX
        } else if (signed_ && n > 0 && (p[little ? n - 1 : 0] & 0x80)) {
            val = (int64_t)(acc | (~0ull << (n * 8))); // 符号扩展
        } else {
            val = (int64_t)acc;
        }
        r = pyl_int(vm, val);
        fast_done = true;
    }
    if (!fast_done) {
        bool neg = false;
        std::vector<uint8_t> comp;
        if (signed_ && n > 0 && (p[little ? n - 1 : 0] & 0x80)) { // 最高位为 1：二补码负数
            neg = true;
            comp.assign(p, p + n);
            for (uint32_t i = 0; i < n; i++)
                comp[i] = (uint8_t)~comp[i];
            int carry = 1;
            if (little) { // 小端：LSB 在下标 0
                for (uint32_t i = 0; i < n && carry; i++) {
                    int s = comp[i] + carry;
                    comp[i] = (uint8_t)s;
                    carry = s >> 8;
                }
            } else {
                for (uint32_t i = n; i-- > 0 && carry;) {
                    int s = comp[i] + carry;
                    comp[i] = (uint8_t)s;
                    carry = s >> 8;
                }
            }
            p = comp.data();
        }
        BigInt *b = bi_from_mag_bytes(vm, p, n, little);
        if (neg && b->len)
            b->neg = 1;
        r = bi_canonical(vm, b);
    }
    // CPython：type != int 时返回 type(result)（bool.from_bytes(b'\x05') → True；
    // 脚本 int 子类同理走构造器）。
    Value cls = ARG(0);
    if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE && cls != v_ptrv(vm.prim_types[PK_INT])) {
        Value a[1] = {r};
        return pyl_call(vm, cls, a, 1);
    }
    return r;
}
Value m_ba_append(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "append");
    (void)nargs; // 绑定方法：self=ARG(0)、值=ARG(1)（按索引取参，同 zfill 约定）
    Value av = ARG(1);
    if (v_is_int(av)) { // int48 常见路径：免 Root 构造与 reserve 调用；容量/导出检查语义同 bytearray_push
        int64_t v = v_int(av);
        if (v < 0 || v > 255)
            pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
        ByteArray *b = (ByteArray *)v_ptr(MSELF);
        if (b->size < b->cap && !b->exports) {
            b->data[b->size++] = (uint8_t)v;
            return VAL_NONE;
        }
        bytearray_push(vm, b, (uint8_t)v);
        return VAL_NONE;
    }
    Root<Value> pb(vm, MSELF); // bytearray 可搬：__index__/v_as_int64 可跑用户代码
    int64_t v;
    if (!v_as_int64(vm, av, &v))
        pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, av));
    if (v < 0 || v > 255)
        pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
    bytearray_push(vm, (ByteArray *)v_ptr(pb.get()), (uint8_t)v);
    return VAL_NONE;
}
Value m_ba_extend(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "extend");
    (void)nargs;
    ByteArray *b = (ByteArray *)v_ptr(MSELF);
    Value src = ARG(1);
    if (v_is_byteslike(src)) { // 快路径：整段拷贝
        uint32_t n = v_bl_len(src);
        if (b->exports && n) // 本轮：导出期禁变长（空段 extend 不变长，放行——CPython 同）
            bytearray_check_resize(vm, b);
        uint64_t need = (uint64_t)b->size + n;
        if (need > 0x7FFFFFFFull)
            pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
        bytearray_reserve(vm, b, (uint32_t)need);
        if (n)
            memcpy(b->data + b->size, v_bl_data(src), n);
        b->size += n;
        return VAL_NONE;
    }
    Root<Value> pin(vm, MSELF); // 迭代源可为生成器：跨 resume 挂根（接收者防御钉）
    IterGuard ig(vm, src);
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        int64_t v;
        if (!v_as_int64(vm, out, &v))
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, out));
        if (v < 0 || v > 255)
            pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
        // 接收者可搬：每轮从根槽重取（rebind 只写槽，C 裸指针不会跟着更新）
        bytearray_push(vm, (ByteArray *)v_ptr(pin.get()), (uint8_t)v);
    }
    return VAL_NONE;
}

// ---- 内建继承：dict / list / tuple / set 的子类 ----
// 子类实例携带一个该种内建值作载荷（Instance.payload）。
enum : uint8_t {
    FW_LEN,
    FW_CONTAINS,
    FW_ITER,
    FW_GETITEM,
    FW_SETITEM,
    FW_DELITEM,
    FW_REPR,
    FW_REPR_NAMED, // 后者：set 子类的 repr 带类名，S({1, 2})
    FW_EQ,
    FW_LT,
    FW_LE,
    FW_GT,
    FW_GE,
    FW_HASH,
    FW_ARITH,
    FW_RARITH, // 二元运算（aop = Op）：self 在左 / self 在右
    FW_NEW_EMPTY,
    FW_NEW_TUPLE, // __new__(cls) / __new__(cls[, iterable])
    FW_NEW_VALUE, // __new__(cls, *args)：标量内建子类（str/bytes/bytearray/int/float）
    FW_INIT_FILL, // __init__(self, *args, **kw)：由构造实参填充载荷
    FW_INIT_NOOP, // __init__(self, *args, **kw)：标量载荷已由 __new__ 填好
    FW_STR,
    FW_BOOL,   // __str__ / __bool__：返回载荷的 str / 真值
    FW_PAYLOAD // __int__/__float__/__index__：直接返回载荷
};
// 槽位描述符（编译期常量表的一项；Native.user 指向它）
struct SlotDesc {
    uint8_t fw;
    uint8_t kind;
    uint8_t aop;
    const char *name;
};

static const char *payload_owner(VM &vm, uint8_t kind) {
    Type *t = vm.prim_types[kind];
    return t && t->name ? t->name->data : "?";
}

// 内建方法可见的 self：该内建类型的裸值，或其子类实例（换成载荷）。
static Value payload_self(VM &vm, Value self, uint8_t kind, const char *mname) {
    if (v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE) {
        Instance *in = (Instance *)v_ptr(self);
        if (in->type->payload_kind == kind && inst_payload(in) != VAL_UNDEF)
            return inst_payload(in);
    } else if (pyl_prim_kind(vm, self) == kind &&
               !(v_is_ptr(self) && v_ptr(self)->tt == T_SET && ((Set *)v_ptr(self))->frozen)) {
        return self; // 裸内建值（frozenset 与 set 同种类，但不接收 set 的方法）
    }
    pyl_error(vm, EXC_TYPE, "descriptor '%s' for '%s' objects doesn't apply to a '%s' object", mname,
              payload_owner(vm, kind), pyl_type_name(vm, self));
    return VAL_NONE;
}

// 二元运算 / 比较的对侧：同种载荷的子类实例换成载荷（其余原样）
static Value payload_peer(VM &vm, Value v, uint8_t kind) {
    (void)vm;
    if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        Instance *in = (Instance *)v_ptr(v);
        if (in->type->payload_kind == kind && inst_payload(in) != VAL_UNDEF)
            return inst_payload(in);
    }
    return v;
}

// __new__(cls[, iterable])：cls 是内建类型自身 → 裸的空容器（dict.__new__(dict) 得 {}）
static Value payload_new(VM &vm, const SlotDesc *sd, uint32_t args_base, int nargs) {
    int off = 0;
    if (nargs > 0 && v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_INSTANCE)
        off = 1;
    Type *cls = nullptr;
    if (nargs > off && v_is_ptr(ARG(off)) && v_ptr(ARG(off))->tt == T_TYPE)
        cls = (Type *)v_ptr(ARG(off));
    Type *bt = vm.prim_types[sd->kind];
    const char *bn = payload_owner(vm, sd->kind);
    if (!cls || (cls != bt && cls->payload_kind != sd->kind))
        pyl_error(vm, EXC_TYPE, "%s.__new__(%s): %s is not a subtype of %s", bn,
                  cls && cls->name ? cls->name->data : "?", cls && cls->name ? cls->name->data : "?", bn);
    Value payload;
    if (sd->fw == FW_NEW_VALUE) {
        // 标量内建：把 (cls, *args) 去掉 cls 后交给基类型构造器（off 可为 1：绑定形态多一个 self 槽；审计-11 M12）
        Value base = v_ptrv(bt);
        uint32_t n = nargs > off + 1 ? (uint32_t)(nargs - off - 1) : 0;
        payload = pyl_call(vm, base, n ? vm.co->vs.slots + args_base + off + 1 : nullptr, n);
    } else if (sd->fw == FW_NEW_TUPLE) {
        if (nargs > off + 2)
            pyl_error(vm, EXC_TYPE, "tuple expected at most 1 argument, got %d", nargs - off - 1);
        Root<List> items(vm, pyl_new_list(vm));
        if (nargs == off + 2) {
            IterGuard ig(vm, ARG(off + 1));
            Value v;
            while (true) {
                if (!ig.next(&v))
                    break;
                list_push(vm, items, v);
            }
        }
        payload = v_ptrv(pyl_new_tuple(vm, items->items, items->size));
    } else {
        GCObject *c = sd->kind == PK_DICT        ? (GCObject *)pyl_new_dict(vm)
                      : sd->kind == PK_LIST      ? (GCObject *)pyl_new_list(vm)
                      : sd->kind == PK_DEFAULTDICT ? (GCObject *)pyl_new_defaultdict(vm)
                                                   : (GCObject *)pyl_new_set(vm, false);
        payload = v_ptrv(c);
    }
    if (cls == bt)
        return payload;
    Root<Value> rpayload(vm, payload);
    Instance *in = (Instance *)gc_alloc(vm, T_INSTANCE, sizeof(Instance));
    in->type = cls;
    gc_barrier(vm, (GCObject *)in, v_ptrv(cls));
    gc_note_instance_finalizable(vm, (GCObject *)in);
    in->attrs_version = 0; // gc_alloc 不清零：字段逐一初始化
    in->attrs = nullptr;
    inst_set_payload(vm, in, rpayload.get()); // 扩展块惰性建（内建载荷）
    return v_ptrv(in);
}

// __init__(self, *args, **kw)
static Value payload_init_fill(VM &vm, const SlotDesc *sd, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (sd->kind == PK_DEFAULTDICT) {
        Value p = payload_self(vm, ARG(0), PK_DEFAULTDICT, "__init__");
        Root<Value> pp(vm, p);
        pyl_defaultdict_init_args(vm, pp.get(), args_base + 1, nargs - 1, kw);
        return VAL_NONE;
    }
    Value p = payload_self(vm, ARG(0), sd->kind, "__init__");
    if (nargs == 1 && !kw)
        return VAL_NONE;
    Root<Value> pp(vm, p);
    Value tmp =
        pyl_call_kw(vm, v_ptrv(vm.prim_types[sd->kind]), vm.co->vs.slots + args_base + 1, (uint32_t)(nargs - 1), kw);
    Root<Value> pt(vm, tmp); // 构造器产物：跨下方原地填装/重入保活（调用后才产生，无需 rebind）
    if (sd->kind == PK_DICT) {
        for (uint32_t i = 0; i < ((Dict *)v_ptr(pt.get()))->esize; i++) { // 源/目标跨键 __hash__ 重入：每轮重取
            Dict *src = (Dict *)v_ptr(pt.get());
            if (src->entries[i].k == VAL_UNDEF)
                continue;
            Value k = src->entries[i].k, v = src->entries[i].v;
            Root<Value> pk(vm, k); // 只作 dict_set 调用窗的存活根：同行实参，调用后不再读
            Root<Value> pv(vm, v);
            dict_set(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(pp.get())), k, v);
        }
    } else if (sd->kind == PK_LIST) {
        for (uint32_t i = 0; i < ((List *)v_ptr(pt.get()))->size;
             i++) { // list_push 不重入；每轮重取仅防缓冲扩容期外部搬迁
            List *src = (List *)v_ptr(pt.get());
            list_push(vm, (List *)v_ptr(pp.get()), src->items[i]);
        }
    } else {
        for (uint32_t i = 0; i < ((Set *)v_ptr(pt.get()))->items->esize;
             i++) { // set_add 可跑键 __hash__：每轮重取源/目标
            Set *src = (Set *)v_ptr(pt.get());
            if (src->items->entries[i].k == VAL_UNDEF)
                continue;
            Value k = src->items->entries[i].k;
            Root<Value> pk(vm, k);
            set_add(vm, ::pyl::root_arg(vm, (Set *)v_ptr(pp.get())), k);
        }
    }
    return VAL_NONE;
}

static Value slot_forward(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    Value cv = vm.co->vs.slots[args_base - 1]; // 被调槽（调用约定）
    if (!v_is_ptr(cv) || v_ptr(cv)->tt != T_NATIVE || ((Native *)v_ptr(cv))->fn != slot_forward)
        pyl_error(vm, EXC_RUNTIME, "internal: slot forwarder called without itself in the callee slot");
    Native *n = (Native *)v_ptr(cv);
    const SlotDesc *sd = (const SlotDesc *)n->user;
    const char *nm = n->name ? n->name->data : "?";
    if (sd->fw == FW_NEW_EMPTY || sd->fw == FW_NEW_TUPLE || sd->fw == FW_NEW_VALUE)
        return payload_new(vm, sd, args_base, nargs);
    auto need = [&](int k) { // 除 self 外的实参个数
        if (nargs != k)
            pyl_error(vm, EXC_TYPE, "descriptor '%s' of '%s' object needs %d argument%s", nm,
                      payload_owner(vm, sd->kind), k - 1, k == 2 ? "" : "s");
    };
    if (nargs < 1) {
        if (sd->fw == FW_GETITEM) // CPython 3.15 的下标 wrapper 缺参按 "unbound method" 报
            pyl_error(vm, EXC_TYPE, "unbound method %s.%s() needs an argument", payload_owner(vm, sd->kind), nm);
        pyl_error(vm, EXC_TYPE, "descriptor '%s' of '%s' object needs an argument", nm, payload_owner(vm, sd->kind));
    }
    Value self = ARG(0);
    if (sd->fw == FW_INIT_FILL)
        return payload_init_fill(vm, sd, args_base, nargs, kw);
    if (sd->fw == FW_INIT_NOOP)
        return VAL_NONE;
    if (sd->kind == PK_DICT && sd->fw == FW_GETITEM) {
        need(2);
        Value selfv = ARG(0);
        if (v_is_ptr(selfv) && v_ptr(selfv)->tt == T_INSTANCE) {
            // dict 子类缺失键：CPython PyDict_GetItem 语义——未命中时若类定义 __missing__ 则调用它
            // （返回值不回填字典；defaultdict 自己的 __missing__ 走 PK_DEFAULTDICT 分支）。
            Root<Value> pself(vm, selfv), pkey(vm, ARG(1));
            Value pl = payload_self(vm, pself.get(), PK_DICT, nm);
            Root<Value> ppl(vm, pl);
            Value out;
            if (dict_get(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(ppl.get())), pkey.get(), &out))
                return out;
            Type *st = ((Instance *)v_ptr(pself.get()))->type;
            if (st && st->payload_kind == PK_DICT && st != vm.prim_types[PK_DICT]) {
                Value mf = type_find_attr(vm, st, pyl_str_c(vm, "__missing__"));
                if (mf != VAL_UNDEF) {
                    if (v_is_ptr(mf) && v_ptr(mf)->tt == T_FUNCTION) {
                        Value args[2] = {pself.get(), pkey.get()};
                        return pyl_call(vm, mf, args, 2);
                    }
                    Value gfn = pyl_getattr(vm, pself.get(), pyl_str_c(vm, "__missing__"));
                    Value args[1] = {pkey.get()};
                    return pyl_call(vm, gfn, args, 1);
                }
            }
            Str *r = pyl_repr(vm, pkey.get());
            pyl_error(vm, EXC_KEY, "%s", r->data);
        }
    }
    if (sd->kind == PK_DEFAULTDICT && sd->fw == FW_GETITEM) {
        need(2);
        return pyl_defaultdict_getitem(vm, self, ARG(1));
    }
    Value p;
    // frozenset 本身的只读方法（__len__/__contains__/…）：self 即载荷（frozen set 不可变、且不可继承）
    if (sd->kind == PK_SET && v_is_ptr(self) && v_ptr(self)->tt == T_SET && ((Set *)v_ptr(self))->frozen)
        p = self;
    else
        p = payload_self(vm, self, sd->kind, nm);
    switch (sd->fw) {
    case FW_LEN:
        return pyl_len_val(vm, pyl_len(vm, p));
    case FW_CONTAINS:
        need(2);
        return pyl_contains(vm, ARG(1), p) ? VAL_TRUE : VAL_FALSE;
    case FW_ITER:
        return pyl_getiter(vm, p);
    case FW_GETITEM:
        need(2);
        return pyl_getitem(vm, p, ARG(1));
    case FW_SETITEM:
        need(3);
        pyl_setitem(vm, p, ARG(1), ARG(2));
        return VAL_NONE;
    case FW_DELITEM:
        need(2);
        pyl_delitem(vm, p, ARG(1));
        return VAL_NONE;
    case FW_REPR:
        return v_ptrv(pyl_repr(vm, p));
    case FW_STR:
        return v_ptrv(pyl_strvalue(vm, p));
    case FW_BOOL:
        return v_truthy_raw(p) ? VAL_TRUE : VAL_FALSE;
    case FW_PAYLOAD:
        return p;
    case FW_REPR_NAMED: {
        // self 可搬：pyl_repr 跑用户 __repr__（搬迁 GC），之后不得再读裸 Value；先取 Type*（不搬）
        bool is_inst = v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE;
        Type *st = is_inst ? ((Instance *)v_ptr(self))->type : nullptr;
        Str *r = pyl_repr(vm, p);
        if (!is_inst)
            return v_ptrv(r);
        return v_ptrv(pyl_str_fmt(vm, "%s(%s)", st->name ? st->name->data : "?", r->data));
    }
    case FW_EQ:
        need(2);
        return pyl_eq(vm, p, payload_peer(vm, ARG(1), sd->kind)) ? VAL_TRUE : VAL_FALSE;
    case FW_LT:
    case FW_LE:
    case FW_GT:
    case FW_GE: {
        need(2);
        Value o = payload_peer(vm, ARG(1), sd->kind);
        if (sd->kind != PK_SET) { // tuple：字典序
            int c = pyl_cmp(vm, p, o);
            return (sd->fw == FW_LT   ? c < 0
                    : sd->fw == FW_LE ? c <= 0
                    : sd->fw == FW_GT ? c > 0
                                      : c >= 0)
                       ? VAL_TRUE
                       : VAL_FALSE;
        }
        if (!(v_is_ptr(o) && v_ptr(o)->tt == T_SET))
            pyl_error(vm, EXC_TYPE, "'%s' not supported between instances of '%s' and '%s'",
                      sd->fw == FW_LT   ? "<"
                      : sd->fw == FW_LE ? "<="
                      : sd->fw == FW_GT ? ">"
                                        : ">=",
                      pyl_type_name(vm, self), pyl_type_name(vm, o));
        Root<Value> lpp(RootLocalTag{}, vm, p), lpo(RootLocalTag{}, vm, o);
        bool sub = pyl_set_subset(vm, p, o), sup = pyl_set_subset(vm, o, p);
        bool r = sd->fw == FW_LT ? sub && !sup : sd->fw == FW_LE ? sub : sd->fw == FW_GT ? sup && !sub : sup;
        return r ? VAL_TRUE : VAL_FALSE;
    }
    case FW_HASH:
        return pyl_int(vm, (int64_t)pyl_hash(vm, p)); // 属性形态；hash 本身见 pyl_hash
    case FW_ARITH:
    case FW_RARITH: {
        need(2);
        Value o = payload_peer(vm, ARG(1), sd->kind);
        return sd->fw == FW_ARITH ? pyl_arith(vm, (Op)sd->aop, p, o) : pyl_arith(vm, (Op)sd->aop, o, p);
    }
    default:
        return VAL_NONE;
    }
}

// 方法表方法的蹦床（类字典里的 append / get / …）：self 换成载荷后转调真身（按名从方法表取）。
static Value method_trampoline(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    Value cv = vm.co->vs.slots[args_base - 1]; // 被调槽（调用约定）
    if (!v_is_ptr(cv) || v_ptr(cv)->tt != T_NATIVE || ((Native *)v_ptr(cv))->fn != method_trampoline)
        pyl_error(vm, EXC_RUNTIME, "internal: method trampoline called without itself in the callee slot");
    Native *n = (Native *)v_ptr(cv);
    uint8_t kind = (uint8_t)((uintptr_t)n->user - 1);
    auto NM = [&]() -> const char * { return n->name ? n->name->data : "?"; };
    if (nargs < 1) // CPython 3.15 同文案（方法描述符）
        pyl_error(vm, EXC_TYPE, "unbound method %s.%s() needs an argument", payload_owner(vm, kind), NM());
    Value self = ARG(0);
    Value p = payload_self(vm, self, kind, NM());
    Value mv = VAL_UNDEF;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.method_tables[kind]), n->name, &mv) || !v_is_ptr(mv) ||
        v_ptr(mv)->tt != T_NATIVE)
        pyl_error(vm, EXC_TYPE, "descriptor '%s' of '%s' object is not bound", NM(), payload_owner(vm, kind));
    Root<Value> pi(vm, self);
    vm.co->vs.slots[args_base] = p;
    return pyl_native_invoke(vm, (Native *)v_ptr(mv), args_base, nargs, kw);
}

// slice.indices(length) → (start, stop, step)：钳位规约复用 object.cpp slice_bounds（Unpack+Adjust 等价）；
// length 须非负 int（None/float/BigInt 拒收——CPython 文案同源，BigInt 为文档化偏差）
Value m_slice_indices(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "slice.indices() takes exactly one argument (%d given)", nargs < 1 ? 0 : nargs - 1);
    if (!(v_is_ptr(MSELF) && v_ptr(MSELF)->tt == T_SLICE))
        pyl_error(vm, EXC_TYPE, "descriptor 'indices' for 'slice' objects doesn't apply to a '%s' object",
                  pyl_type_name(vm, MSELF));
    if (v_is_none(MARG(1)))
        pyl_error(vm, EXC_TYPE, "'NoneType' object cannot be interpreted as an integer");
    int64_t len;
    if (!v_as_int64(vm, MARG(1), &len))
        pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, MARG(1)));
    if (len < 0)
        pyl_error(vm, EXC_VALUE, "length should not be negative");
    return pyl_slice_indices(vm, ::pyl::root_arg(vm, (Slice *)v_ptr(MSELF)), len);
}

// dict.fromkeys(iterable, value=None)：类方法（挂类字典的 classmethod 包装）
static Value m_dict_fromkeys(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "fromkeys expected at least 1 argument, got %d", nargs - 1 < 0 ? 0 : nargs - 1);
    Value fill = nargs >= 3 ? ARG(2) : VAL_NONE;
    Root<Value> pf(vm, fill);
    bool is_base = v_is_ptr(ARG(0)) && v_ptr(ARG(0)) == (GCObject *)vm.prim_types[PK_DICT];
    Value obj = is_base ? v_ptrv(pyl_new_dict(vm)) : pyl_call(vm, ARG(0), nullptr, 0);
    Root<Value> po(RootLocalTag{}, vm, obj); // obj 跨 ig.next/迭代重入需随搬迁更新
    if (is_base && v_is_ptr(ARG(1)) &&
        (v_ptr(ARG(1))->tt == T_LIST || v_ptr(ARG(1))->tt == T_TUPLE) &&
        dict_fill_keys_plain(vm, po.get(), ARG(1), pf.get()))
        return po.get(); // 已知长度 list/tuple：一次预留 + int48/str 键紧凑填充；失败未改表则走通用循环
    IterGuard ig(vm, ARG(1));
    Value k;
    while (true) {
        if (!ig.next(&k))
            break;
        Root<Value> pk(vm, k);
        if (is_base)
            dict_set(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(obj)), pk.get(), pf.get());
        else
            pyl_setitem(vm, obj, pk.get(), pf.get());
    }
    return obj;
}

// 槽位转发器 + 方法蹦床挂进 dict / list / tuple / set 的类字典（一次，随方法表登记）
static void rt_register_payload_types(VM &vm) {
    // 槽位描述符：编译期常量表（Native.user 指向其中一项，进程期只读）
#define SLOT(kind, fw, aop, name)                                                                                      \
    {                                                                                                                  \
        fw, (uint8_t)(kind), (uint8_t)(aop), name                                                                      \
    }
    static const SlotDesc SLOTS[] = {
        SLOT(PK_DICT, FW_NEW_EMPTY, 0, "__new__"), SLOT(PK_DICT, FW_INIT_FILL, 0, "__init__"),
        SLOT(PK_DICT, FW_LEN, 0, "__len__"), SLOT(PK_DICT, FW_CONTAINS, 0, "__contains__"),
        SLOT(PK_DICT, FW_ITER, 0, "__iter__"), SLOT(PK_DICT, FW_GETITEM, 0, "__getitem__"),
        SLOT(PK_DICT, FW_SETITEM, 0, "__setitem__"), SLOT(PK_DICT, FW_DELITEM, 0, "__delitem__"),
        SLOT(PK_DICT, FW_REPR, 0, "__repr__"), SLOT(PK_DICT, FW_EQ, 0, "__eq__"),
        SLOT(PK_DICT, FW_ARITH, OP_BOR, "__or__"), SLOT(PK_DICT, FW_RARITH, OP_BOR, "__ror__"),

        SLOT(PK_DEFAULTDICT, FW_NEW_EMPTY, 0, "__new__"), SLOT(PK_DEFAULTDICT, FW_INIT_FILL, 0, "__init__"),
        SLOT(PK_DEFAULTDICT, FW_LEN, 0, "__len__"), SLOT(PK_DEFAULTDICT, FW_CONTAINS, 0, "__contains__"),
        SLOT(PK_DEFAULTDICT, FW_ITER, 0, "__iter__"), SLOT(PK_DEFAULTDICT, FW_GETITEM, 0, "__getitem__"),
        SLOT(PK_DEFAULTDICT, FW_SETITEM, 0, "__setitem__"), SLOT(PK_DEFAULTDICT, FW_DELITEM, 0, "__delitem__"),
        SLOT(PK_DEFAULTDICT, FW_REPR, 0, "__repr__"), SLOT(PK_DEFAULTDICT, FW_EQ, 0, "__eq__"),

        SLOT(PK_LIST, FW_NEW_EMPTY, 0, "__new__"), SLOT(PK_LIST, FW_INIT_FILL, 0, "__init__"),
        SLOT(PK_LIST, FW_LEN, 0, "__len__"), SLOT(PK_LIST, FW_CONTAINS, 0, "__contains__"),
        SLOT(PK_LIST, FW_ITER, 0, "__iter__"), SLOT(PK_LIST, FW_GETITEM, 0, "__getitem__"),
        SLOT(PK_LIST, FW_SETITEM, 0, "__setitem__"), SLOT(PK_LIST, FW_DELITEM, 0, "__delitem__"),
        SLOT(PK_LIST, FW_REPR, 0, "__repr__"), SLOT(PK_LIST, FW_EQ, 0, "__eq__"),
        SLOT(PK_LIST, FW_ARITH, OP_ADD, "__add__"), SLOT(PK_LIST, FW_RARITH, OP_ADD, "__radd__"),
        SLOT(PK_LIST, FW_ARITH, OP_MUL, "__mul__"), SLOT(PK_LIST, FW_RARITH, OP_MUL, "__rmul__"),

        SLOT(PK_TUPLE, FW_NEW_TUPLE, 0, "__new__"), SLOT(PK_TUPLE, FW_LEN, 0, "__len__"),
        SLOT(PK_TUPLE, FW_CONTAINS, 0, "__contains__"), SLOT(PK_TUPLE, FW_ITER, 0, "__iter__"),
        SLOT(PK_TUPLE, FW_GETITEM, 0, "__getitem__"), SLOT(PK_TUPLE, FW_REPR, 0, "__repr__"),
        SLOT(PK_TUPLE, FW_EQ, 0, "__eq__"), SLOT(PK_TUPLE, FW_LT, 0, "__lt__"), SLOT(PK_TUPLE, FW_LE, 0, "__le__"),
        SLOT(PK_TUPLE, FW_GT, 0, "__gt__"), SLOT(PK_TUPLE, FW_GE, 0, "__ge__"),
        SLOT(PK_TUPLE, FW_ARITH, OP_ADD, "__add__"), SLOT(PK_TUPLE, FW_RARITH, OP_ADD, "__radd__"),
        SLOT(PK_TUPLE, FW_ARITH, OP_MUL, "__mul__"), SLOT(PK_TUPLE, FW_RARITH, OP_MUL, "__rmul__"),
        SLOT(PK_TUPLE, FW_HASH, 0, "__hash__"),

        SLOT(PK_SET, FW_NEW_EMPTY, 0, "__new__"), SLOT(PK_SET, FW_INIT_FILL, 0, "__init__"),
        SLOT(PK_SET, FW_LEN, 0, "__len__"), SLOT(PK_SET, FW_CONTAINS, 0, "__contains__"),
        SLOT(PK_SET, FW_ITER, 0, "__iter__"), SLOT(PK_SET, FW_REPR_NAMED, 0, "__repr__"),
        SLOT(PK_SET, FW_EQ, 0, "__eq__"), SLOT(PK_SET, FW_LT, 0, "__lt__"), SLOT(PK_SET, FW_LE, 0, "__le__"),
        SLOT(PK_SET, FW_GT, 0, "__gt__"), SLOT(PK_SET, FW_GE, 0, "__ge__"), SLOT(PK_SET, FW_ARITH, OP_BAND, "__and__"),
        SLOT(PK_SET, FW_RARITH, OP_BAND, "__rand__"), SLOT(PK_SET, FW_ARITH, OP_BOR, "__or__"),
        SLOT(PK_SET, FW_RARITH, OP_BOR, "__ror__"), SLOT(PK_SET, FW_ARITH, OP_SUB, "__sub__"),
        SLOT(PK_SET, FW_RARITH, OP_SUB, "__rsub__"), SLOT(PK_SET, FW_ARITH, OP_BXOR, "__xor__"),
        SLOT(PK_SET, FW_RARITH, OP_BXOR, "__rxor__"),

        // 标量内建子类：str / bytes / bytearray / int / float
        SLOT(PK_STR, FW_NEW_VALUE, 0, "__new__"), SLOT(PK_STR, FW_INIT_NOOP, 0, "__init__"),
        SLOT(PK_STR, FW_LEN, 0, "__len__"), SLOT(PK_STR, FW_GETITEM, 0, "__getitem__"),
        SLOT(PK_STR, FW_ITER, 0, "__iter__"), SLOT(PK_STR, FW_CONTAINS, 0, "__contains__"),
        SLOT(PK_STR, FW_REPR, 0, "__repr__"), SLOT(PK_STR, FW_STR, 0, "__str__"), SLOT(PK_STR, FW_EQ, 0, "__eq__"),
        SLOT(PK_STR, FW_LT, 0, "__lt__"), SLOT(PK_STR, FW_LE, 0, "__le__"), SLOT(PK_STR, FW_GT, 0, "__gt__"),
        SLOT(PK_STR, FW_GE, 0, "__ge__"), SLOT(PK_STR, FW_ARITH, OP_ADD, "__add__"),
        SLOT(PK_STR, FW_RARITH, OP_ADD, "__radd__"), SLOT(PK_STR, FW_ARITH, OP_MUL, "__mul__"),
        SLOT(PK_STR, FW_RARITH, OP_MUL, "__rmul__"),

        SLOT(PK_BYTES, FW_NEW_VALUE, 0, "__new__"), SLOT(PK_BYTES, FW_INIT_NOOP, 0, "__init__"),
        SLOT(PK_BYTES, FW_LEN, 0, "__len__"), SLOT(PK_BYTES, FW_GETITEM, 0, "__getitem__"),
        SLOT(PK_BYTES, FW_ITER, 0, "__iter__"), SLOT(PK_BYTES, FW_CONTAINS, 0, "__contains__"),
        SLOT(PK_BYTES, FW_REPR, 0, "__repr__"), SLOT(PK_BYTES, FW_STR, 0, "__str__"),
        SLOT(PK_BYTES, FW_EQ, 0, "__eq__"), SLOT(PK_BYTES, FW_LT, 0, "__lt__"), SLOT(PK_BYTES, FW_LE, 0, "__le__"),
        SLOT(PK_BYTES, FW_GT, 0, "__gt__"), SLOT(PK_BYTES, FW_GE, 0, "__ge__"),
        SLOT(PK_BYTES, FW_ARITH, OP_ADD, "__add__"), SLOT(PK_BYTES, FW_RARITH, OP_ADD, "__radd__"),
        SLOT(PK_BYTES, FW_ARITH, OP_MUL, "__mul__"), SLOT(PK_BYTES, FW_RARITH, OP_MUL, "__rmul__"),

        SLOT(PK_BYTEARRAY, FW_NEW_VALUE, 0, "__new__"), SLOT(PK_BYTEARRAY, FW_INIT_NOOP, 0, "__init__"),
        SLOT(PK_BYTEARRAY, FW_LEN, 0, "__len__"), SLOT(PK_BYTEARRAY, FW_GETITEM, 0, "__getitem__"),
        SLOT(PK_BYTEARRAY, FW_SETITEM, 0, "__setitem__"), SLOT(PK_BYTEARRAY, FW_DELITEM, 0, "__delitem__"),
        SLOT(PK_BYTEARRAY, FW_ITER, 0, "__iter__"), SLOT(PK_BYTEARRAY, FW_CONTAINS, 0, "__contains__"),
        SLOT(PK_BYTEARRAY, FW_REPR, 0, "__repr__"), SLOT(PK_BYTEARRAY, FW_STR, 0, "__str__"),
        SLOT(PK_BYTEARRAY, FW_EQ, 0, "__eq__"), SLOT(PK_BYTEARRAY, FW_ARITH, OP_ADD, "__add__"),
        SLOT(PK_BYTEARRAY, FW_RARITH, OP_ADD, "__radd__"), SLOT(PK_BYTEARRAY, FW_ARITH, OP_MUL, "__mul__"),
        SLOT(PK_BYTEARRAY, FW_RARITH, OP_MUL, "__rmul__"),

        SLOT(PK_INT, FW_NEW_VALUE, 0, "__new__"), SLOT(PK_INT, FW_INIT_NOOP, 0, "__init__"),
        SLOT(PK_INT, FW_REPR, 0, "__repr__"), SLOT(PK_INT, FW_STR, 0, "__str__"), SLOT(PK_INT, FW_BOOL, 0, "__bool__"),
        SLOT(PK_INT, FW_EQ, 0, "__eq__"), SLOT(PK_INT, FW_PAYLOAD, 0, "__int__"),
        SLOT(PK_INT, FW_PAYLOAD, 0, "__index__"), SLOT(PK_INT, FW_LT, 0, "__lt__"), SLOT(PK_INT, FW_LE, 0, "__le__"),
        SLOT(PK_INT, FW_GT, 0, "__gt__"), SLOT(PK_INT, FW_GE, 0, "__ge__"), SLOT(PK_INT, FW_ARITH, OP_ADD, "__add__"),
        SLOT(PK_INT, FW_RARITH, OP_ADD, "__radd__"), SLOT(PK_INT, FW_ARITH, OP_SUB, "__sub__"),
        SLOT(PK_INT, FW_RARITH, OP_SUB, "__rsub__"), SLOT(PK_INT, FW_ARITH, OP_MUL, "__mul__"),
        SLOT(PK_INT, FW_RARITH, OP_MUL, "__rmul__"), SLOT(PK_INT, FW_ARITH, OP_DIV, "__truediv__"),
        SLOT(PK_INT, FW_RARITH, OP_DIV, "__rtruediv__"), SLOT(PK_INT, FW_ARITH, OP_IDIV, "__floordiv__"),
        SLOT(PK_INT, FW_RARITH, OP_IDIV, "__rfloordiv__"), SLOT(PK_INT, FW_ARITH, OP_MOD, "__mod__"),
        SLOT(PK_INT, FW_RARITH, OP_MOD, "__rmod__"), SLOT(PK_INT, FW_ARITH, OP_POW, "__pow__"),
        SLOT(PK_INT, FW_RARITH, OP_POW, "__rpow__"),

        SLOT(PK_FLOAT, FW_NEW_VALUE, 0, "__new__"), SLOT(PK_FLOAT, FW_INIT_NOOP, 0, "__init__"),
        SLOT(PK_FLOAT, FW_REPR, 0, "__repr__"), SLOT(PK_FLOAT, FW_STR, 0, "__str__"),
        SLOT(PK_FLOAT, FW_BOOL, 0, "__bool__"), SLOT(PK_FLOAT, FW_EQ, 0, "__eq__"),
        SLOT(PK_FLOAT, FW_PAYLOAD, 0, "__float__"), SLOT(PK_FLOAT, FW_LT, 0, "__lt__"),
        SLOT(PK_FLOAT, FW_LE, 0, "__le__"), SLOT(PK_FLOAT, FW_GT, 0, "__gt__"), SLOT(PK_FLOAT, FW_GE, 0, "__ge__"),
        SLOT(PK_FLOAT, FW_ARITH, OP_ADD, "__add__"), SLOT(PK_FLOAT, FW_RARITH, OP_ADD, "__radd__"),
        SLOT(PK_FLOAT, FW_ARITH, OP_SUB, "__sub__"), SLOT(PK_FLOAT, FW_RARITH, OP_SUB, "__rsub__"),
        SLOT(PK_FLOAT, FW_ARITH, OP_MUL, "__mul__"), SLOT(PK_FLOAT, FW_RARITH, OP_MUL, "__rmul__"),
        SLOT(PK_FLOAT, FW_ARITH, OP_DIV, "__truediv__"), SLOT(PK_FLOAT, FW_RARITH, OP_DIV, "__rtruediv__"),
        SLOT(PK_FLOAT, FW_ARITH, OP_IDIV, "__floordiv__"), SLOT(PK_FLOAT, FW_RARITH, OP_IDIV, "__rfloordiv__"),
        SLOT(PK_FLOAT, FW_ARITH, OP_MOD, "__mod__"), SLOT(PK_FLOAT, FW_RARITH, OP_MOD, "__rmod__"),
        SLOT(PK_FLOAT, FW_ARITH, OP_POW, "__pow__"), SLOT(PK_FLOAT, FW_RARITH, OP_POW, "__rpow__")};
    for (const SlotDesc &sd : SLOTS)
        pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.prim_types[sd.kind]->dict), sd.name, slot_forward, (void *)&sd);
#undef SLOT
    // dict / list / set 不可哈希（CPython：类型上的 __hash__ 是 None）
    static const PrimKind NO_HASH[] = {PK_DICT, PK_LIST, PK_SET};
    for (PrimKind k : NO_HASH)
        dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.prim_types[k]->dict), pyl_str_c(vm, "__hash__"), VAL_NONE);
    // frozenset 的只读方法族 + __hash__（可哈希）——kind 复用 PK_SET（frozenset 与 set 同种类，但不可继承）
    static const SlotDesc FSET[] = {{FW_LEN, PK_SET, 0, "__len__"},         {FW_CONTAINS, PK_SET, 0, "__contains__"},
                                    {FW_ITER, PK_SET, 0, "__iter__"},       {FW_REPR, PK_SET, 0, "__repr__"},
                                    {FW_EQ, PK_SET, 0, "__eq__"},           {FW_LT, PK_SET, 0, "__lt__"},
                                    {FW_LE, PK_SET, 0, "__le__"},           {FW_GT, PK_SET, 0, "__gt__"},
                                    {FW_GE, PK_SET, 0, "__ge__"},           {FW_HASH, PK_SET, 0, "__hash__"},
                                    {FW_ARITH, PK_SET, OP_BAND, "__and__"}, {FW_RARITH, PK_SET, OP_BAND, "__rand__"},
                                    {FW_ARITH, PK_SET, OP_BOR, "__or__"},   {FW_RARITH, PK_SET, OP_BOR, "__ror__"},
                                    {FW_ARITH, PK_SET, OP_SUB, "__sub__"},  {FW_RARITH, PK_SET, OP_SUB, "__rsub__"},
                                    {FW_ARITH, PK_SET, OP_BXOR, "__xor__"}, {FW_RARITH, PK_SET, OP_BXOR, "__rxor__"}};
    for (const SlotDesc &sd : FSET)
        pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.frozenset_type->dict), sd.name, slot_forward, (void *)&sd);
    // 方法表里的每个方法一个蹦床
    static const PrimKind KINDS[] = {PK_DICT,  PK_LIST,      PK_TUPLE, PK_SET,  PK_STR,
                                     PK_BYTES, PK_BYTEARRAY, PK_INT,   PK_FLOAT, PK_DEFAULTDICT};
    for (PrimKind k : KINDS) {
        Dict *mt = vm.method_tables[k];
        for (uint32_t i = 0; i < mt->esize; i++) {
            if (mt->entries[i].k == VAL_UNDEF)
                continue;
            Native *n = (Native *)gc_alloc(vm, T_NATIVE, sizeof(Native));
            n->name = nullptr;
            n->owner = VAL_NONE;
            n->name = (Str *)v_ptr(mt->entries[i].k);
            n->fn = method_trampoline;
            n->user = (void *)(uintptr_t)((uint8_t)k + 1);
            n->user_free = nullptr;
            dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.prim_types[k]->dict), n->name, v_ptrv(n));
        }
    }
    { // dict.fromkeys：类方法
        Native *n = (Native *)gc_alloc(vm, T_NATIVE, sizeof(Native));
        n->name = nullptr;
        n->owner = VAL_NONE;
        n->name = pyl_str_c(vm, "fromkeys");
        n->fn = m_dict_fromkeys;
        n->user = nullptr;
        n->user_free = nullptr;
        Wrapper *w = (Wrapper *)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
        w->kind = W_CLASSMETHOD;
        w->a = v_ptrv(n);
        w->b = VAL_NONE;
        w->c = VAL_NONE; // gc_alloc 不清零：四槽逐一写全（真类型化轮扩槽）
        w->d = VAL_NONE;
        dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.prim_types[PK_DICT]->dict), n->name, v_ptrv(w));
    }
}

// 扩展方法：文本的 UTF-8 字节数（len() 给码点数；str 内部即 UTF-8，故等于 s->len）
Value m_str_byte_len(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    str_noargs(vm, args_base, nargs, kw, "byte_len");
    Str *s = methods_as_str(vm, MSELF, "byte_len");
    return pyl_int(vm, (int64_t)s->len);
}

// 扩展方法：为该字符串启用码点位置侧表（引擎专有，显式 opt-in）
Value m_str_enable_side_table(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "_enable_side_table() takes no arguments (%d given)", nargs - 1);
    Str *s = methods_as_str(vm, MSELF, "_enable_side_table");
    return pyl_str_pos_enable(vm, s) ? VAL_TRUE : VAL_FALSE;
}

// str.maketrans(x[, y[, z]]) / str.translate(table)：与 CPython 同口径的码点转换表。
static uint32_t str_maketrans_key_cp(VM &vm, Value k) {
    if (v_is_ptr(k) && v_ptr(k)->tt == T_STR) {
        Str *s = (Str *)v_ptr(k);
        if (pyl_str_cplen_vm(vm, s) != 1)
            pyl_error(vm, EXC_VALUE, "character mapping key must be a single character");
        const uint8_t *p = (const uint8_t *)s->data;
        uint32_t adv = 1;
        return pyl_utf8_get(p, s->len, &adv);
    }
    int64_t iv = 0;
    if (!v_as_int64(vm, k, &iv) || iv < 0 || iv > 0x10FFFF)
        pyl_error(vm, EXC_TYPE, "character mapping key must be an integer or a single character");
    return (uint32_t)iv;
}

Value m_str_maketrans(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    str_no_kw(vm, kw, "maketrans");
    if (nargs < 1 || nargs > 3)
        pyl_error(vm, EXC_TYPE, "maketrans expected 1 to 3 arguments, got %d", nargs);
    Root<Dict> out(vm, pyl_new_dict(vm));
    if (nargs == 1) {
        Value src = ARG(0);
        if (!(v_is_ptr(src) && v_ptr(src)->tt == T_DICT))
            pyl_error(vm, EXC_TYPE, "maketrans() argument must be a dict");
        Root<Value> psrc(RootLocalTag{}, vm, src);
        Dict *d = (Dict *)v_ptr(psrc.get());
        // Dict::generic 是粘滞标志（曾有非 str 键），不代表当前不可迭代（L14）
        for (uint32_t i = 0; i < d->esize; i++) {
            Entry &e = d->entries[i];
            if (e.k == VAL_UNDEF)
                continue;
            uint32_t cp = str_maketrans_key_cp(vm, e.k);
            Value vv = e.v;
            if (v_is_ptr(vv) && v_ptr(vv)->tt == T_STR) {
                // 字符串值保留（UTF-8 文本）
            } else if (v_is_none(vv)) {
                // 删除映射
            } else if (!v_is_int_kind(vm, vv)) {
                pyl_error(vm, EXC_TYPE, "character mapping must return integer, None or str");
            }
            dict_set(vm, ::pyl::root_arg(vm, out), pyl_int(vm, (int64_t)cp), vv);
        }
        return out.value();
    }
    Value xv = ARG(0), yv = ARG(1);
    Root<Value> px(RootLocalTag{}, vm, xv), py(RootLocalTag{}, vm, yv);
    if (!(v_is_ptr(px.get()) && v_ptr(px.get())->tt == T_STR) || !(v_is_ptr(py.get()) && v_ptr(py.get())->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "maketrans arguments must be str");
    std::vector<uint32_t> xc, yc;
    auto decode_cps = [&](Str *s, std::vector<uint32_t> &out) {
        const uint8_t *p = (const uint8_t *)s->data;
        uint32_t i = 0;
        while (i < s->len) {
            uint32_t adv = 1;
            out.push_back(pyl_utf8_get(p + i, s->len - i, &adv));
            i += adv ? adv : 1;
        }
    };
    decode_cps((Str *)v_ptr(px.get()), xc);
    decode_cps((Str *)v_ptr(py.get()), yc);
    if (xc.size() != yc.size())
        pyl_error(vm, EXC_VALUE, "the first two maketrans arguments must have equal length");
    for (size_t i = 0; i < xc.size(); i++)
        dict_set(vm, ::pyl::root_arg(vm, out), pyl_int(vm, (int64_t)xc[i]), pyl_int(vm, (int64_t)yc[i]));
    if (nargs == 3) {
        Value zv = ARG(2);
        Root<Value> pz(RootLocalTag{}, vm, zv);
        if (!(v_is_ptr(pz.get()) && v_ptr(pz.get())->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "maketrans arguments must be str");
        std::vector<uint32_t> zc;
        decode_cps((Str *)v_ptr(pz.get()), zc);
        for (uint32_t cp : zc)
            dict_set(vm, ::pyl::root_arg(vm, out), pyl_int(vm, (int64_t)cp), VAL_NONE);
    }
    return out.value();
}

Value m_str_translate(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "translate() takes exactly one argument (%d given)", nargs - 1);
    str_no_kw(vm, kw, "translate");
    Value selfv = MSELF, tablev = MARG(1);
    Root<Value> ps(RootLocalTag{}, vm, selfv), pt(RootLocalTag{}, vm, tablev);
    if (!(v_is_ptr(pt.get()) && v_ptr(pt.get())->tt == T_DICT))
        pyl_error(vm, EXC_TYPE, "translate() argument must be a dict");
    Str *s = (Str *)v_ptr(ps.get());
    // ASCII 快路径：源串全 ASCII 且表中"码点 < 128 的项"全是 单 ASCII 字节 / None（其余键在
    // ASCII 源串上不会命中）时，展开成 128 项字节表后按字节映射。通用路径每个码点做一次
    // generic dict 查找，实测 14 ns/字符。任何不能表达的项都整体回落通用路径（含其报错时机）。
    if (s->h.marked & GC_ASCII) {
        Dict *td = (Dict *)v_ptr(pt.get());
        struct TrEnt { uint8_t kind; uint8_t len; uint8_t out[8]; }; // kind: 0 原样, 1 删除, 2 替换
        TrEnt tbl[128];
        memset(tbl, 0, sizeof(tbl));
        bool simple = true;
        for (uint32_t i = 0; i < td->esize && simple; i++) {
            Entry &e = td->entries[i];
            if (e.k == VAL_UNDEF)
                continue;
            int64_t k = 0;
            if (!v_is_int_kind(vm, e.k) || !v_as_int64(vm, e.k, &k)) { // 非 int 键可能经 == 命中：回落
                simple = false;
                break;
            }
            if (k < 0 || k >= 128)
                continue;
            if (v_is_none(e.v)) {
                tbl[k].kind = 1;
            } else if (v_is_int_kind(vm, e.v)) {
                int64_t v = 0;
                if (!v_as_int64(vm, e.v, &v) || v < 0 || v >= 128) {
                    simple = false;
                    break;
                }
                tbl[k].kind = 2;
                tbl[k].len = 1;
                tbl[k].out[0] = (uint8_t)v;
            } else if (v_is_ptr(e.v) && v_ptr(e.v)->tt == T_STR) {
                Str *r = (Str *)v_ptr(e.v);
                if (r->len == 0) {
                    tbl[k].kind = 1;
                } else if (r->len <= 8) {
                    bool ascii = true;
                    for (uint32_t j = 0; j < r->len; j++)
                        if ((uint8_t)r->data[j] >= 128) {
                            ascii = false;
                            break;
                        }
                    if (!ascii) {
                        simple = false;
                        break;
                    }
                    tbl[k].kind = 2;
                    tbl[k].len = (uint8_t)r->len;
                    memcpy(tbl[k].out, r->data, r->len);
                } else {
                    simple = false;
                    break;
                }
            } else {
                simple = false;
                break;
            }
        }
        if (simple) {
            const uint8_t *q = (const uint8_t *)s->data;
            uint64_t outn = 0;
            for (uint32_t i = 0; i < s->len; i++) {
                const TrEnt &te = tbl[q[i]];
                outn += te.kind == 2 ? te.len : (te.kind == 0);
            }
            if (outn <= 0x7FFFFFFFu) {
                Str *out = pyl_str_alloc(vm, (uint32_t)outn, false); // 源与映射都是 ASCII 字节：结果必是 ASCII
                uint8_t *d = (uint8_t *)out->data;
                for (uint32_t i = 0; i < s->len; i++) {
                    const TrEnt &te = tbl[q[i]];
                    if (te.kind == 0) {
                        *d++ = q[i];
                    } else if (te.kind == 2) {
                        memcpy(d, te.out, te.len);
                        d += te.len;
                    }
                }
                return v_ptrv(pyl_str_finalize(vm, out, (uint32_t)outn, true));
            }
        }
    }
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    uint32_t i = 0;
    while (i < s->len) {
        uint32_t adv = 1;
        uint32_t cp = pyl_utf8_get((const uint8_t *)s->data + i, s->len - i, &adv);
        if (!adv)
            adv = 1;
        Dict *td = (Dict *)v_ptr(pt.get());
        Value tv = VAL_UNDEF;
        bool found = dict_get(vm, ::pyl::root_arg(vm, td), pyl_int(vm, (int64_t)cp), &tv); // generic 表也查（L14）
        s = (Str *)v_ptr(ps.get()); // dict_get 经 generic 键可重入搬迁：按根槽重取
        if (!found) {
            sb.put(vm, s->data + i, adv);
            i += adv;
            continue;
        }
        if (v_is_none(tv)) {
            // 删除此字符
        } else if (v_is_ptr(tv) && v_ptr(tv)->tt == T_STR) {
            Str *r = (Str *)v_ptr(tv);
            sb.put(vm, r->data, r->len);
        } else {
            int64_t ocp = 0;
            if (!v_as_int64(vm, tv, &ocp) || ocp < 0 || ocp > 0x10FFFF)
                pyl_error(vm, EXC_VALUE, "character mapping must be in range(0x110000)");
            char ub[4];
            uint32_t n = pyl_utf8_enc(ub, (uint32_t)ocp);
            sb.put(vm, ub, n);
        }
        i += adv;
    }
    return v_ptrv(sb.finish(vm, false));
}

void reg_static_native(VM &vm, Type *t, const char *name, NativeFn fn) {
    Native *n = (Native *)gc_alloc(vm, T_NATIVE, sizeof(Native));
    n->name = nullptr;
    n->owner = VAL_NONE;
    n->name = pyl_str_c(vm, name);
    n->fn = fn;
    n->user = nullptr;
    n->user_free = nullptr;
    Wrapper *w = (Wrapper *)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
    w->kind = W_STATICMETHOD;
    w->a = v_ptrv(n);
    w->b = VAL_NONE;
    w->c = VAL_NONE;
    w->d = VAL_NONE;
    dict_set_str_internal(vm, ::pyl::root_arg(vm, t->dict), n->name, v_ptrv(w));
}

void rt_register_collections_native(VM &vm);
void rt_register_functools_native(VM &vm);
void rt_register_io_native(VM &vm);

void rt_register_methods(VM &vm) {
    methods_reg_str(vm);
    methods_reg_seq(vm);
    methods_reg_map_set(vm);
    methods_reg_bytes_io(vm);
    rt_register_io_native(vm);
    rt_register_collections_native(vm);
    rt_register_functools_native(vm);
    rt_register_datetime_native(vm);
    reg_method(vm, PK_INT, "bit_length", m_int_bit_length);
    reg_method(vm, PK_INT, "to_bytes", m_int_to_bytes);
    reg_method(vm, PK_BOOL, "bit_length", m_int_bit_length);
    reg_method(vm, PK_BOOL, "to_bytes", m_int_to_bytes);
    { // int.from_bytes：类方法（W_CLASSMETHOD → ARG(0)=cls；bool 经 MRO/实例路径同享）
        Native *n = (Native *)gc_alloc(vm, T_NATIVE, sizeof(Native));
        n->name = nullptr;
        n->owner = VAL_NONE;
        n->name = pyl_str_c(vm, "from_bytes");
        n->fn = m_int_from_bytes;
        n->user = nullptr;
        n->user_free = nullptr;
        Wrapper *w = (Wrapper *)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
        w->kind = W_CLASSMETHOD;
        w->a = v_ptrv(n);
        w->b = VAL_NONE;
        w->c = VAL_NONE;
        w->d = VAL_NONE;
        dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.prim_types[PK_INT]->dict), n->name, v_ptrv(w));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.prim_types[PK_BOOL]->dict), n->name, v_ptrv(w));
    }
    // thread_shared Block 方法表（thread_shared.cpp）
    rt_register_thread_shared_methods(vm);
    // 内建继承（含标量 str/bytes/bytearray/int/float）：须在所有方法表登记完之后
    rt_register_payload_types(vm);
}

} // namespace pyl

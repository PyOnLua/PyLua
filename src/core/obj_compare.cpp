// obj_compare.cpp — 对象哈希、相等与有序比较协议
#include "object_internal.h"

namespace pyl {


// ---------------- 精确类型无重入快路径 ----------------
// 运行时守卫：仅精确内建类型（T_* 本身，不是 T_INSTANCE 子类/实例）且满足下述不变量时命中。
// 快路径内不调用用户钩子、不进入 safepoint/GC、不重分配共享容器内部缓冲；未命中一律回退通用路径。
// 前置声明：pyl_hash/pyl_ne 位于本文件前部，辅助实现集中在数值比较工具之后。
static bool exact_hash_fast(VM &vm, Value v, uint64_t *out);
static bool exact_eq_fast(VM &vm, Value a, Value b, bool *out);

// ---------------- hash / eq / cmp ----
// 容器递归深度护栏（异常时经 CxxGuard 自动减回，防自引用或深层嵌套 C 栈溢出）
struct CmpDepthGuard {
    uint32_t *p = nullptr;
    ~CmpDepthGuard() {
        if (p)
            (*p)--;
    }
};
static inline CmpDepthGuard cmp_depth_enter(VM &vm) {
    if (vm.cmp_depth >= 500)
        pyl_error(vm, EXC_RUNTIME, "maximum recursion depth exceeded in comparison");
    vm.cmp_depth++;
    return CmpDepthGuard{&vm.cmp_depth};
}

// 备注键的哈希（实例 / 元组 / frozenset / decimal——可能跑用户代码）
// object.__hash__ 槽入口：身份哈希（CPython PyObject_GenericHash 同型），绝不回派用户 __hash__。
uint64_t pyl_identity_hash(VM &vm, Value v) {
    PYL_APICHECK_VALUE(vm, v, "pyl_identity_hash");
    if (!v_is_ptr(v))
        return hash_plain(vm, v);
    return mix64(gc_obj_uid(vm, v_ptr(v)));
}

uint64_t pyl_hash(VM &vm, Value v) {
    PYL_APICHECK_VALUE(vm, v, "pyl_hash");
    uint64_t hf;
    if (exact_hash_fast(vm, v, &hf))
        return hf;
    if (!v_is_ptr(v))
        return hash_plain(vm, v);
    GCObject *o = v_ptr(v);
    switch (o->tt) {
    case T_TUPLE: {
        Tuple *t = (Tuple *)o;
        if (!t->hash_ok) {
            CmpDepthGuard dg = cmp_depth_enter(vm);
            Root<Value> pt(vm, v); // 嵌套元组元素 __hash__ 可能清空外层容器并 GC（元组也可能被搬迁）
            uint64_t h = 1469598103934665603ull;
            for (uint32_t i = 0;; i++) { // nogc: 逐元素递归求哈希，只产出整数
                t = (Tuple *)v_ptr(pt.get());
                if (i >= t->len)
                    break;
                h ^= pyl_hash(vm, t->items[i]);
                h *= 1099511628211ull;
            }
            t = (Tuple *)v_ptr(pt.get());
            t->hash = (uint32_t)(h ^ (h >> 32));
            t->hash_ok = 1;
        }
        return t->hash;
    }
    case T_INSTANCE: {
        Root<Value> pin(vm, v);
        Instance *in = (Instance *)v_ptr(pin.get());
        uint64_t iuid = gc_obj_uid(vm, o); // 跨 __hash__ 回调搬迁后仍稳定的身份号（先取值再用）
        Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_HASH));
        in = (Instance *)v_ptr(pin.get()); // 类字典查询/分配后按根槽重取
        if (f == VAL_NONE) // __hash__ = None：类不可哈希（CPython 惯用法；先于载荷判定）
            pyl_error(vm, EXC_TYPE, "unhashable type: '%s'", in->type->name ? in->type->name->data : "?");
        // 内建载荷：不可变标量/元组子类取载荷哈希——与等值裸值同哈希（相等比较按载荷）
        Value pl = inst_payload(in);
        if (pl != VAL_UNDEF && !(v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION)) {
            uint8_t pk = in->type->payload_kind;
            if (pk == PK_TUPLE || pk == PK_STR || pk == PK_BYTES || pk == PK_INT || pk == PK_FLOAT)
                return pyl_hash(vm, pl);
            pyl_error(vm, EXC_TYPE, "unhashable type: '%s'", in->type->name ? in->type->name->data : "?");
        }
        if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
            Value self_v = pin.get();
            Value r = pyl_call(vm, f, &self_v, 1);
            int64_t i;
            if (v_as_int64(vm, r, &i))
                return mix64((uint64_t)i);
            if (v_is_bigint(r))
                return mix64(hash_plain(vm, r));
            pyl_error(vm, EXC_TYPE, "__hash__ method should return an integer");
        }
        return mix64(iuid); // 默认 identity hash
    }
    case T_SET: {
        Set *s = (Set *)o;
        if (!s->frozen)
            pyl_error(vm, EXC_TYPE, "unhashable type: 'set'"); // frozenset 可哈希（元素无序和）
        CmpDepthGuard dg = cmp_depth_enter(vm);
        Root<Value> ps(vm, v); // 嵌套 frozenset 元素 __hash__ 可能清空外层容器并 GC（集合也可能被搬迁）
        uint64_t h = 0;
        for (uint32_t i = 0;; i++) { // nogc: 逐元素递归求哈希，只产出整数
            s = (Set *)v_ptr(ps.get());
            if (i >= s->items->esize)
                break;
            if (s->items->entries[i].k == VAL_UNDEF)
                continue;
            h += pyl_hash(vm, s->items->entries[i].k); // 加法交换群：与迭代次序无关
        }
        return mix64(h);
    }
    case T_DECIMAL:
        return dec_hash(vm, (Decimal *)o);
    case T_TIMEDELTA:
    case T_DATETIME:
        return pyl_datetime_hash(vm, v);
    case T_BYTEARRAY:
        pyl_error(vm, EXC_TYPE, "unhashable type: 'bytearray'"); // 可变容器（同 list/set）
    case T_ARRAY:
        pyl_error(vm, EXC_TYPE, "unhashable type: 'array'");
    case T_LIST:
        pyl_error(vm, EXC_TYPE, "unhashable type: 'list'");
    case T_DICT:
        pyl_error(vm, EXC_TYPE, "unhashable type: 'dict'");
    case T_DEQUE:
        pyl_error(vm, EXC_TYPE, "unhashable type: 'deque'");
    case T_DEFAULTDICT:
        pyl_error(vm, EXC_TYPE, "unhashable type: 'defaultdict'");
    case T_DICTVIEW: {
        DictView *dv = (DictView *)o;
        const char *n = dv->kind == 0 ? "dict_keys" : (dv->kind == 1 ? "dict_values" : "dict_items");
        pyl_error(vm, EXC_TYPE, "unhashable type: '%s'", n);
    }
    case T_MAPPINGPROXY:
        pyl_error(vm, EXC_TYPE, "unhashable type: 'mappingproxy'");
    case T_MEMVIEW: { // memoryview（本次轮）：CPython memory_hash 同款
        MemView *m = (MemView *)o;
        if (m->hash_ok)
            return m->hash;
        mv_check_live(vm, m);
        if (!m->readonly)
            pyl_error(vm, EXC_VALUE, "cannot hash writable memoryview object");
        if (m->fmt != 'B' && m->fmt != 'b' && m->fmt != 'c')
            pyl_error(vm, EXC_VALUE, "memoryview: hashing is restricted to formats 'B', 'b' or 'c'");
        m->hash = mv_hash_bytes(m);
        m->hash_ok = 1;
        return m->hash;
    }
    case T_SLICE: { // 三分量哈希（CPython 3.12+ 可哈希；槽位任意值——分量可能跑用户 __hash__）
        CmpDepthGuard dg = cmp_depth_enter(vm);
        Root<Value> ps(RootLocalTag{}, vm, v); // 分量 __hash__ 可能清空持有容器并 GC
        uint64_t h = 1469598103934665603ull;
        for (int i = 0; i < 3; i++) { // nogc: 逐分量递归求哈希，只产出整数（tuple 同型 FNV）
            Slice *s = (Slice *)v_ptr(v);
            Value c = i == 0 ? s->start : (i == 1 ? s->stop : s->step);
            h ^= pyl_hash(vm, c);
            h *= 1099511628211ull;
        }
        return (uint32_t)(h ^ (h >> 32));
    }
    case T_PLUGIN: {
        PluginObj *po = (PluginObj *)o;
        const pyl_obj_hooks *hk = po->hooks;
        if (hk && PYL_OBJ_HAS(hk, hash) && hk->hash) {
            int err = 0;
            uint64_t h = pyl_ext_hook_hash(vm, po, &err);
            if (err)
                pyl_error(vm, EXC_TYPE, "unhashable type: '%s'", pyl_type_name(vm, v));
            return h;
        }
        if (hk && PYL_OBJ_HAS(hk, equal) && hk->equal)
            pyl_error(vm, EXC_TYPE, "unhashable type: '%s'", pyl_type_name(vm, v));
        return hash_plain(vm, v);
    }
    default:
        return hash_plain(vm, v); // str/int64/bigint/range/bytes + identity 族
    }
}

// int64 与 double 的精确比较（x86 下 long double 有 64 位尾数，i64 精确）
static int cmp_i64_dbl(int64_t i, double d) {
    if (d != d)
        return 2; // NaN 无序
    if (d >= 9223372036854775808.0)
        return -1;
    if (d < -9223372036854775808.0)
        return 1;
    long double li = (long double)i, ld = (long double)d;
    if (li < ld)
        return -1;
    if (li > ld)
        return 1;
    return 0;
}

// 视图物化为临时 set（keys/items 的集合运算与相等比较用；挂根由调用方负责）L3 守卫化（余量迁移轮②）
Set *pyl_dictview_as_set(VM &vm, Handle<DictView> hv) {
    Root<DictView> v(vm, hv.value());
    Root<Set> s(vm, pyl_new_set(vm, false));
    Root<DictView> rv(vm, v.value());
    Root<Value> eg(vm, VAL_NONE); // 元组建中临时根（items 路径）
    for (uint32_t i = 0;; i++) {  // nogc: 每轮只调 dict_set，本轮不产出对象
        if (!rv->d || !rv->d->entries || i >= rv->d->esize)
            break;
        if (rv->d->entries[i].k == VAL_UNDEF)
            continue;
        Value elem;
        if (rv->kind == 0) {
            elem = rv->d->entries[i].k;
        } else {
            Value kv[2] = {rv->d->entries[i].k, rv->d->entries[i].v};
            elem = v_ptrv(pyl_new_tuple(vm, kv, 2));
        }
        // keys 分支的 elem 是源 dict 的借用引用：__hash__ 重入删键并 GC 后可能失根。
        // 两分支统一 rebind，保持与仓库其它借用元素路径同纪律。
        eg.rebind(elem);
        dict_set(vm, ::pyl::root_arg(vm, s->items), elem, VAL_NONE);
        eg.rebind(VAL_NONE);
    }
    return (Set *)v_ptr(s.value());
}

static inline bool is_cmpkey_value(Value v) {
    return v_is_ptr(v) && v_ptr(v)->tt == T_BOUND && (v_ptr(v)->flags & mm::OBJ_FLAG_CMPKEY) != 0;
}
// cmp_to_key 键比较：调用 mycmp(a.obj, b.obj) 并归约到 -1/0/1
// maybe-reentrant: pyl_call 调用用户 mycmp；调用前仅字段读取，callee/实参由 pyl_call 入口复制成根（传不钉）。
static int cmpkey_order(VM &vm, Value a, Value b) {
    Bound *ba = (Bound *)v_ptr(a);
    Bound *bb = (Bound *)v_ptr(b);
    Value fn = ba->func, oa = ba->self, ob = bb->self;
    Value args[2] = {oa, ob};
    Value r = pyl_call(vm, fn, args, 2);
    if (v_is_int(r)) {
        int64_t iv = v_int(r);
        return iv < 0 ? -1 : iv > 0 ? 1 : 0;
    }
    int c = pyl_cmp(vm, r, v_int48(0));
    return c == 2 ? 0 : c;
}
// __ne__ 优先（CPython 语义：!= 先查 __ne__，未定义回落 !__eq__；左实例先、右实例反射）
bool pyl_ne(VM &vm, Value a, Value b) {
    PYL_APICHECK_VALUE(vm, a, "pyl_ne.a");
    PYL_APICHECK_VALUE(vm, b, "pyl_ne.b");
    if (is_cmpkey_value(a) && is_cmpkey_value(b))
        return cmpkey_order(vm, a, b) != 0;
    bool eqf;
    if (exact_eq_fast(vm, a, b, &eqf))
        return !eqf;
    Root<Value> pa(RootLocalTag{}, vm, a), pb(RootLocalTag{}, vm, b);
    for (int i = 0; i < 2; i++) { // nogc: 至多 2 轮（两侧操作数），只取布尔结果
        Value lhs = i ? b : a;
        if (v_is_ptr(lhs) && v_ptr(lhs)->tt == T_INSTANCE) {
            Value f = type_find_attr(vm, ((Instance *)v_ptr(lhs))->type, pyl_rstr(vm, RID_NE));
            if (f != VAL_UNDEF) {
                Value args[2] = {lhs, i ? a : b};
                Value r = pyl_call(vm, f, args, 2);
                // NotImplemented：本侧未实现——试对侧 __ne__，再回落 !__eq__（CPython 同）
                if (!v_is_notimpl(vm, r))
                    return pyl_truthy(vm, r);
            }
        }
    }
    return !pyl_eq(vm, a, b);
}

// 相等比较用的操作数：带内建载荷、且类 MRO 上没有脚本 __eq__ 的实例 → 载荷
static inline Value payload_for_eq(VM &vm, Value v) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        Instance *in = (Instance *)v_ptr(v);
        Value pl = inst_payload(in);
        if (pl != VAL_UNDEF) {
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_EQ));
            if (!(v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION))
                return pl;
        }
    }
    return v;
}

// BigInt 与 double 非抛错比较：-1/0/1，NaN 返回 2（精确位展开，避免 >53 位精度丢失）
static int bi_cmp_double_nothrow(BigInt *x, double d) {
    if (d != d)
        return 2;
    if (std::isinf(d))
        return d > 0 ? -1 : 1;
    if (x->len == 0) {
        if (d == 0.0)
            return 0;
        return d > 0.0 ? -1 : 1;
    }
    if (d == 0.0)
        return x->neg ? -1 : 1;
    bool dneg = std::signbit(d);
    if ((x->neg != 0) != dneg)
        return x->neg ? -1 : 1;
    double ad = std::fabs(d);
    uint64_t bits = __builtin_bit_cast(uint64_t, ad);
    int raw_exp = (int)((bits >> 52) & 0x7FFu);
    int mag_cmp = 0;
    if (raw_exp < 1023) {
        mag_cmp = 1; // 0 < |d| < 1 <= |x|
    } else {
        int exp2 = raw_exp - 1023;
        if (exp2 < 52) {
            double ip = std::trunc(ad);
            bool has_frac = (ad > ip);
            uint64_t iv = (uint64_t)ip;
            if (x->len > 2) {
                mag_cmp = 1;
            } else {
                uint64_t xv = (uint64_t)x->limbs[0] + (x->len == 2 ? ((uint64_t)x->limbs[1] << 30) : 0ull);
                if (xv != iv)
                    mag_cmp = (xv < iv) ? -1 : 1;
                else
                    mag_cmp = has_frac ? -1 : 0;
            }
        } else {
            uint64_t mant = (1ull << 52) | (bits & ((1ull << 52) - 1));
            int shift = exp2 - 52;
            uint32_t w = (uint32_t)(shift / 30), b = (uint32_t)(shift % 30);
            uint32_t dlimbs[36] = {};
            __uint128_t v = (__uint128_t)mant << b;
            dlimbs[w] = (uint32_t)(v & 0x3FFFFFFFu);
            dlimbs[w + 1] = (uint32_t)((v >> 30) & 0x3FFFFFFFu);
            dlimbs[w + 2] = (uint32_t)((v >> 60) & 0x3FFFFFFFu);
            uint32_t dlen = w + 3;
            while (dlen > 0 && dlimbs[dlen - 1] == 0)
                dlen--;
            if (x->len != dlen) {
                mag_cmp = (x->len < dlen) ? -1 : 1;
            } else {
                for (uint32_t i = dlen; i-- > 0;) {
                    if (x->limbs[i] != dlimbs[i]) {
                        mag_cmp = (x->limbs[i] < dlimbs[i]) ? -1 : 1;
                        break;
                    }
                }
            }
        }
    }
    return x->neg ? -mag_cmp : mag_cmp;
}

// ---- 精确类型守卫与无重入快路径实现 ----
static inline bool exact_scalar_leaf(Value v) noexcept {
    if (v_is_int(v) || v_is_double(v) || v == VAL_TRUE || v == VAL_FALSE || v == VAL_NONE)
        return true;
    if (!v_is_ptr(v))
        return false;
    uint8_t tt = v_ptr(v)->tt;
    return tt == T_INT64 || tt == T_BIGINT;
}

static inline bool exact_str_bytes_leaf(Value v) noexcept {
    if (!v_is_ptr(v))
        return false;
    uint8_t tt = v_ptr(v)->tt;
    return tt == T_STR || tt == T_BYTES;
}

static inline bool exact_leaf(Value v) noexcept { return exact_scalar_leaf(v) || exact_str_bytes_leaf(v); }

// int48 / bool / Int64 精确整数（不含 float/BigInt/自定义 __index__）；纯位/字段读取。
static inline bool exact_int_index(Value v, int64_t *out) noexcept {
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

// 与 pyl_eq 数值段同口径（Decimal 已在外层排除）：纯标量比较，无用户钩子。
static bool exact_numeric_eq(VM &vm, Value a, Value b) {
    if (a == b) {
        if (v_is_double(a))
            return v_dbl(a) == v_dbl(b); // NaN != NaN；0.0 == -0.0 由数值比较处理
        return true;
    }
    if (!v_is_num(a) || !v_is_num(b))
        return false;
    int64_t ia, ib;
    if (v_is_double(a) && v_is_double(b))
        return v_dbl(a) == v_dbl(b);
    if (v_is_bigint(a) || v_is_bigint(b)) {
        if (v_is_bigint(a) && v_is_bigint(b)) {
            BigInt *x = (BigInt *)v_ptr(a);
            BigInt *y = (BigInt *)v_ptr(b);
            return x->neg == y->neg && x->len == y->len &&
                   memcmp(x->limbs, y->limbs, x->len * sizeof(uint32_t)) == 0;
        }
        if (v_is_bigint(a)) {
            if (v_is_double(b))
                return bi_cmp_double_nothrow((BigInt *)v_ptr(a), v_dbl(b)) == 0;
            return false;
        }
        if (v_is_double(a))
            return bi_cmp_double_nothrow((BigInt *)v_ptr(b), v_dbl(a)) == 0;
        return false;
    }
    if (v_is_double(a)) {
        v_as_int64(vm, b, &ib);
        return cmp_i64_dbl(ib, v_dbl(a)) == 0;
    }
    if (v_is_double(b)) {
        v_as_int64(vm, a, &ia);
        return cmp_i64_dbl(ia, v_dbl(b)) == 0;
    }
    v_as_int64(vm, a, &ia);
    v_as_int64(vm, b, &ib);
    return ia == ib;
}

static bool exact_eq_fast(VM &vm, Value a, Value b, bool *out) {
    NoGCGuard ng(vm);
    // 第一阶段：精确标量 / str / bytes 局部快路径（含跨数值域比较）。
    if (exact_leaf(a) && exact_leaf(b)) {
        if (exact_scalar_leaf(a) && exact_scalar_leaf(b)) {
            *out = exact_numeric_eq(vm, a, b);
            return true;
        }
        if (exact_str_bytes_leaf(a) && exact_str_bytes_leaf(b)) {
            uint8_t ta = v_ptr(a)->tt, tb = v_ptr(b)->tt;
            if (ta == T_STR && tb == T_STR) {
                *out = str_eq((Str *)v_ptr(a), (Str *)v_ptr(b));
                return true;
            }
            if (ta == T_BYTES && tb == T_BYTES) {
                *out = bytes_content_eq(a, b);
                return true;
            }
            *out = false; // str/bytes 跨族
            return true;
        }
        *out = false; // 精确标量与精确字符串/字节串恒不等
        return true;
    }
    // 第二阶段：精确内置容器不变量——仅同标签且可由长度/缓存/纯字段直接判定的情形。
    if (!v_is_ptr(a) || !v_is_ptr(b))
        return false;
    GCObject *oa = v_ptr(a), *ob = v_ptr(b);
    if (oa->tt != ob->tt)
        return false;
    switch (oa->tt) {
    case T_RANGE: {
        Range *x = (Range *)oa, *y = (Range *)ob;
        *out = x->start == y->start && x->stop == y->stop && x->step == y->step;
        return true;
    }
    case T_LIST: {
        uint32_t na = ((List *)oa)->size, nb = ((List *)ob)->size;
        if (na != nb) {
            *out = false;
            return true;
        }
        if (na == 0) {
            *out = true;
            return true;
        }
        return false; // 非空容器逐个元素比较仍走通用路径（元素级可命中本快路径）
    }
    case T_TUPLE: {
        uint32_t na = ((Tuple *)oa)->len, nb = ((Tuple *)ob)->len;
        if (na != nb) {
            *out = false;
            return true;
        }
        if (na == 0) {
            *out = true;
            return true;
        }
        return false;
    }
    case T_DICT: {
        uint32_t na = ((Dict *)oa)->elive, nb = ((Dict *)ob)->elive;
        if (na != nb) {
            *out = false;
            return true;
        }
        if (na == 0) {
            *out = true;
            return true;
        }
        return false;
    }
    case T_SET: {
        uint32_t na = ((Set *)oa)->items->elive, nb = ((Set *)ob)->items->elive;
        if (na != nb) {
            *out = false;
            return true;
        }
        if (na == 0) {
            *out = true;
            return true;
        }
        return false;
    }
    default:
        return false;
    }
}

static bool exact_hash_fast(VM &vm, Value v, uint64_t *out) {
    NoGCGuard ng(vm);
    if (exact_scalar_leaf(v)) {
        *out = hash_plain(vm, v);
        return true;
    }
    if (!v_is_ptr(v))
        return false;
    GCObject *o = v_ptr(v);
    switch (o->tt) {
    case T_STR:
    case T_BYTES:
    case T_RANGE:
        *out = hash_plain(vm, v);
        return true;
    case T_TUPLE:
        if (((Tuple *)o)->hash_ok) { // 已缓存的元组哈希：直接返回，不递归元素/不跑用户 __hash__
            *out = ((Tuple *)o)->hash;
            return true;
        }
        if (((Tuple *)o)->len == 0) { // 空元组：纯 FNV 收尾，无元素回调
            Tuple *t = (Tuple *)o;
            uint64_t h = 1469598103934665603ull;
            t->hash = (uint32_t)(h ^ (h >> 32));
            t->hash_ok = 1;
            *out = t->hash;
            return true;
        }
        return false;
    default:
        return false;
    }
}

bool exact_truthy_fast(VM &vm, Value v, bool *out) {
    NoGCGuard ng(vm);
    if (!v_is_ptr(v)) {
        if (!(v_is_int(v) || v_is_double(v) || v == VAL_TRUE || v == VAL_FALSE || v == VAL_NONE))
            return false;
        *out = v_truthy_raw(v);
        return true;
    }
    GCObject *o = v_ptr(v);
    switch (o->tt) {
    // 第一阶段：精确标量 / str / bytes
    case T_INT64:
        *out = ((Int64 *)o)->v != 0;
        return true;
    case T_BIGINT:
        *out = ((BigInt *)o)->len != 0;
        return true;
    case T_STR:
        *out = ((Str *)o)->len != 0;
        return true;
    case T_BYTES:
        *out = ((Bytes *)o)->len != 0;
        return true;
    // 第二阶段：精确内置容器不变量（标签已排除子类/实例；只读长度字段）
    case T_LIST:
        *out = ((List *)o)->size != 0;
        return true;
    case T_TUPLE:
        *out = ((Tuple *)o)->len != 0;
        return true;
    case T_DICT:
        *out = ((Dict *)o)->elive != 0;
        return true;
    case T_SET:
        *out = ((Set *)o)->items->elive != 0;
        return true;
    case T_RANGE:
        *out = range_count((Range *)o) != 0;
        return true;
    case T_DICTVIEW:
        *out = ((DictView *)o)->d->elive != 0;
        return true;
    case T_MAPPINGPROXY:
        *out = ((MappingProxy *)o)->d->elive != 0;
        return true;
    case T_BYTEARRAY:
        *out = ((ByteArray *)o)->size != 0;
        return true;
    case T_ARRAY:
        *out = ((Array *)o)->size != 0;
        return true;
    case T_DEQUE:
        *out = ((Deque *)o)->size != 0;
        return true;
    case T_DEFAULTDICT:
        *out = ((DefaultDict *)o)->d && ((DefaultDict *)o)->d->elive != 0;
        return true;
    default:
        return false;
    }
}

bool exact_len_fast(VM &vm, Value v, uint64_t *out) {
    NoGCGuard ng(vm);
    if (!v_is_ptr(v))
        return false;
    GCObject *o = v_ptr(v);
    switch (o->tt) {
    // 第一阶段：精确 str / bytes
    case T_STR:
        *out = pyl_str_cplen_vm(vm, (Str *)o);
        return true;
    case T_BYTES:
        *out = ((Bytes *)o)->len;
        return true;
    // 第二阶段：精确内置容器不变量
    case T_LIST:
        *out = ((List *)o)->size;
        return true;
    case T_TUPLE:
        *out = ((Tuple *)o)->len;
        return true;
    case T_DICT:
        *out = ((Dict *)o)->elive;
        return true;
    case T_SET:
        *out = ((Set *)o)->items->elive;
        return true;
    case T_RANGE:
        *out = range_count((Range *)o);
        return true;
    case T_DICTVIEW:
        *out = ((DictView *)o)->d->elive;
        return true;
    case T_MAPPINGPROXY:
        *out = ((MappingProxy *)o)->d->elive;
        return true;
    case T_BYTEARRAY:
        *out = ((ByteArray *)o)->size;
        return true;
    case T_ARRAY:
        *out = ((Array *)o)->size;
        return true;
    case T_DEQUE:
        *out = ((Deque *)o)->size;
        return true;
    case T_DEFAULTDICT:
        *out = ((DefaultDict *)o)->d ? ((DefaultDict *)o)->d->elive : 0;
        return true;
    default:
        return false;
    }
}

// 无异常快路：越界返回 false；调用方（GETTABLE/显式下标）自行抛错或回退通用路径。
bool pyl_str_try_getitem(VM &vm, Str *s, int64_t idx, Value *out) {
    const uint32_t cplen = pyl_str_cplen_vm(vm, s);
    if (idx < 0)
        idx += (int64_t)cplen;
    if (idx < 0 || idx >= (int64_t)cplen)
        return false;
    if (s->h.marked & GC_STR_SIDE) {
        if (const uint32_t *offs = pyl_str_pos_offsets(vm, s)) {
            uint32_t b0 = offs[(uint32_t)idx], b1 = offs[(uint32_t)idx + 1];
            *out = v_ptrv(pyl_str_new_single(vm, s->data + b0, b1 - b0));
            return true;
        }
    }
    if (s->h.marked & GC_ASCII) {
        const char *p = s->data + idx;
        unsigned char c = (unsigned char)*p;
        Str *cs = vm.small_char_strs[c];
        if (!cs)
            cs = pyl_str_new_single(vm, p, 1);
        *out = v_ptrv(cs);
        return true;
    }
    uint32_t b0 = pyl_str_cp_to_byte_vm(vm, s, (uint32_t)idx);
    uint32_t adv = 1;
    utf8_decode(s->data + b0, s->data + s->len, &adv);
    *out = v_ptrv(pyl_str_new_single(vm, s->data + b0, adv));
    return true;
}

// 精确 str 下标字符（无回调；构造结果有一次分配但不进入 GC 安全点）。
Value str_getitem_index(VM &vm, Str *s, int64_t idx) {
    uint32_t cplen = pyl_str_cplen_vm(vm, s);
    if (idx < 0)
        idx += cplen;
    if (idx < 0 || idx >= (int64_t)cplen)
        pyl_error(vm, EXC_INDEX, "string index out of range");
    if (s->h.marked & GC_STR_SIDE) {
        if (const uint32_t *offs = pyl_str_pos_offsets(vm, s)) {
            uint32_t b0 = offs[(uint32_t)idx], b1 = offs[(uint32_t)idx + 1];
            return v_ptrv(pyl_str_new_single(vm, s->data + b0, b1 - b0));
        }
    }
    if (s->h.marked & GC_ASCII)
        return v_ptrv(pyl_str_new_single(vm, s->data + idx, 1));
    uint32_t b0 = pyl_str_cp_to_byte_vm(vm, s, (uint32_t)idx);
    uint32_t adv = 1;
    utf8_decode(s->data + b0, s->data + s->len, &adv);
    return v_ptrv(pyl_str_new_single(vm, s->data + b0, adv));
}

// 精确 int 索引：仅精确内建序列 + 精确 int（int48/bool/Int64），命中即完成或抛出原错误。
bool exact_getitem_fast(VM &vm, Value obj, Value key, Value *out) {
    if (!v_is_ptr(obj))
        return false;
    int64_t idx;
    if (!exact_int_index(key, &idx))
        return false;
    GCObject *o = v_ptr(obj);
    NoGCGuard ng(vm);
    switch (o->tt) {
    case T_LIST: {
        List *l = (List *)o;
        if (idx < 0)
            idx += l->size;
        if (idx < 0 || idx >= (int64_t)l->size)
            pyl_error(vm, EXC_INDEX, "list index out of range");
        *out = l->items[idx];
        return true;
    }
    case T_TUPLE: {
        Tuple *t = (Tuple *)o;
        if (idx < 0)
            idx += t->len;
        if (idx < 0 || idx >= (int64_t)t->len)
            pyl_error(vm, EXC_INDEX, "tuple index out of range");
        *out = t->items[idx];
        return true;
    }
    case T_STR:
        *out = str_getitem_index(vm, (Str *)o, idx);
        return true;
    case T_BYTES:
    case T_BYTEARRAY: {
        uint32_t n = v_bl_len(obj);
        if (idx < 0)
            idx += (int64_t)n;
        if (idx < 0 || idx >= (int64_t)n)
            pyl_error(vm, EXC_INDEX, "index out of range");
        *out = pyl_int(vm, v_bl_data(obj)[idx]);
        return true;
    }
    case T_RANGE: {
        Range *r = (Range *)o;
        uint64_t cnt = range_count(r);
        __int128 pos = idx;
        if (pos < 0)
            pos += (__int128)cnt;
        if (pos < 0 || pos >= (__int128)cnt)
            pyl_error(vm, EXC_INDEX, "range object index out of range");
        *out = pyl_int(vm, (int64_t)((__int128)r->start + pos * (__int128)r->step));
        return true;
    }
    case T_DEQUE: {
        Deque *dq = (Deque *)o;
        if (idx < 0)
            idx += (int64_t)dq->size;
        if (idx < 0 || idx >= (int64_t)dq->size)
            pyl_error(vm, EXC_INDEX, "deque index out of range");
        *out = dq->items[(dq->head + (uint32_t)idx) & (dq->cap - 1)];
        return true;
    }
    default:
        return false;
    }
}

bool exact_setitem_fast(VM &vm, Value obj, Value key, Value v) {
    if (!v_is_ptr(obj))
        return false;
    int64_t idx;
    if (!exact_int_index(key, &idx))
        return false;
    GCObject *o = v_ptr(obj);
    NoGCGuard ng(vm);
    switch (o->tt) {
    case T_LIST: {
        List *l = (List *)o;
        if (idx < 0)
            idx += l->size;
        if (idx < 0 || idx >= (int64_t)l->size)
            pyl_error(vm, EXC_INDEX, "list assignment index out of range");
        list_observe_val(l, v);
        l->items[idx] = v;
        gc_barrier_chunk(vm, (GCObject *)l, (uint32_t)idx >> 6, v);
        return true;
    }
    case T_BYTEARRAY: {
        int64_t val;
        if (!exact_int_index(v, &val))
            return false; // 非精确 int：回退原有类型错误路径
        ByteArray *b = (ByteArray *)o;
        if (idx < 0)
            idx += b->size;
        if (idx < 0 || idx >= (int64_t)b->size)
            pyl_error(vm, EXC_INDEX, "bytearray index out of range");
        if (val < 0 || val > 255)
            pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
        b->data[idx] = (uint8_t)val;
        return true;
    }
    case T_DEQUE: {
        Deque *dq = (Deque *)o;
        if (idx < 0)
            idx += (int64_t)dq->size;
        if (idx < 0 || idx >= (int64_t)dq->size)
            pyl_error(vm, EXC_INDEX, "deque index out of range");
        uint32_t pos = (dq->head + (uint32_t)idx) & (dq->cap - 1);
        dq->items[pos] = v;
        gc_barrier(vm, (GCObject *)dq, v);
        return true;
    }
    default:
        return false;
    }
}

bool exact_delitem_fast(VM &vm, Value obj, Value key) {
    if (!v_is_ptr(obj))
        return false;
    int64_t idx;
    if (!exact_int_index(key, &idx))
        return false;
    GCObject *o = v_ptr(obj);
    NoGCGuard ng(vm);
    switch (o->tt) {
    case T_LIST: {
        List *l = (List *)o;
        if (idx < 0)
            idx += l->size;
        if (idx < 0 || idx >= (int64_t)l->size)
            pyl_error(vm, EXC_INDEX, "list assignment index out of range");
        memmove(l->items + idx, l->items + idx + 1, (l->size - (uint32_t)idx - 1) * sizeof(Value));
        l->size--;
        gc_barrier_holder(vm, (GCObject *)l);
        return true;
    }
    case T_BYTEARRAY: {
        ByteArray *b = (ByteArray *)o;
        if (idx < 0)
            idx += b->size;
        if (idx < 0 || idx >= (int64_t)b->size)
            pyl_error(vm, EXC_INDEX, "bytearray index out of range");
        bytearray_check_resize(vm, b);
        memmove(b->data + idx, b->data + idx + 1, b->size - (uint32_t)idx - 1);
        b->size--;
        return true;
    }
    default:
        return false;
    }
}

bool pyl_eq(VM &vm, Value a, Value b) {
    PYL_APICHECK_VALUE(vm, a, "pyl_eq.a");
    PYL_APICHECK_VALUE(vm, b, "pyl_eq.b");
    if (is_cmpkey_value(a) && is_cmpkey_value(b))
        return cmpkey_order(vm, a, b) == 0;
    bool eqf;
    if (exact_eq_fast(vm, a, b, &eqf))
        return eqf;
    // decimal 数值相等：置于 a==b 捷径之前（NaN 自等亦 False——CPython 语义）
    if (v_is_decimal(a) || v_is_decimal(b)) {
        Value o = v_is_decimal(a) ? b : a;
        if (v_is_decimal(o) || v_is_int_kind(vm, o) || v_is_bigint(o) || v_is_double(o))
            return dec_eq_values(vm, a, b);
        return false;
    }
    // datetime / timedelta 原生值对象：同类型按值比较，与普通标量比较恒 False（脚本 __eq__ 语义）
    if (v_is_ptr(a) && v_ptr(a)->tt == T_DATETIME) {
        if (v_is_ptr(b) && v_ptr(b)->tt == T_DATETIME)
            return pyl_datetime_eq(vm, a, b);
        if (!(v_is_ptr(b) && v_ptr(b)->tt == T_INSTANCE))
            return false;
    } else if (v_is_ptr(b) && v_ptr(b)->tt == T_DATETIME) {
        if (!(v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE))
            return false;
    }
    if (v_is_ptr(a) && v_ptr(a)->tt == T_TIMEDELTA) {
        if (v_is_ptr(b) && v_ptr(b)->tt == T_TIMEDELTA)
            return pyl_datetime_eq(vm, a, b);
        if (!(v_is_ptr(b) && v_ptr(b)->tt == T_INSTANCE))
            return false;
    } else if (v_is_ptr(b) && v_ptr(b)->tt == T_TIMEDELTA) {
        if (!(v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE))
            return false;
    }
    // mappingproxy 按字典内容比较
    if (v_is_mappingproxy(a) || v_is_mappingproxy(b)) {
        a = mp_unwrap(a);
        b = mp_unwrap(b);
    }
    if (a == b) {
        if (v_is_double(a))
            return v_dbl(a) == v_dbl(b); // NaN!=NaN；0.0==-0.0 由位模式不同进入数值比较
        return true;
    }
    // 内建载荷：先换成裸值再做数值/容器快路（脚本 __eq__ 存在时保留实例）
    a = payload_for_eq(vm, a);
    b = payload_for_eq(vm, b);
    bool an = v_is_num(a), bn = v_is_num(b);
    if (an && bn)
        return exact_numeric_eq(vm, a, b);
    // 内建载荷：类 MRO 上没有脚本定义的 __eq__ 时按载荷内容比较——上面的
    // payload_for_eq 已换好载荷，这里直接走同标签容器比较（勿重复调用：MRO 查找有成本）。
    if (!v_is_ptr(a) || !v_is_ptr(b)) {
        // 实例与其他：调用 __eq__（左侧优先，右侧反射兜底）
        auto try_eq = [&](Value &lhs, Value &rhs) -> int {
            if (v_is_ptr(lhs) && v_ptr(lhs)->tt == T_INSTANCE) {
                Root<Value> pl(RootLocalTag{}, vm, lhs), pr(RootLocalTag{}, vm, rhs);
                Instance *in = (Instance *)v_ptr(lhs);
                Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_EQ));
                if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
                    Value args[2] = {lhs, rhs};
                    Value r = pyl_call(vm, f, args, 2);
                    if (v_is_notimpl(vm, r))
                        return -1;
                    return pyl_truthy(vm, r) ? 1 : 0;
                }
            }
            return -1;
        };
        Root<Value> pa(RootLocalTag{}, vm, a), pb(RootLocalTag{}, vm, b);
        int eq = try_eq(a, b);
        if (eq >= 0)
            return eq != 0;
        if (v_is_ptr(b) && v_ptr(b)->tt == T_INSTANCE && (!v_is_ptr(a) || v_ptr(a)->tt != T_INSTANCE))
            return try_eq(b, a) == 1; // 右侧实例反射
        return false;
    }
    GCObject *oa = v_ptr(a), *ob = v_ptr(b);
    auto try_plugin_eq = [&](Value lhs, Value rhs, bool *handled) -> bool {
        *handled = false;
        if (!v_is_ptr(lhs) || v_ptr(lhs)->tt != T_PLUGIN)
            return false;
        PluginObj *po = (PluginObj *)v_ptr(lhs);
        const pyl_obj_hooks *hk = po->hooks;
        if (!hk || !PYL_OBJ_HAS(hk, equal) || !hk->equal)
            return false;
        int err = 0;
        int rc = pyl_ext_hook_equal(vm, po, rhs, &err);
        if (err)
            pyl_error(vm, EXC_TYPE, "equality check failed for '%s'", pyl_type_name(vm, lhs));
        if (rc < 0)
            return false; // NotImplemented → 回落反射/身份比较
        *handled = true;
        return rc != 0;
    };
    if (oa->tt != ob->tt) {
        Root<Value> lpa(RootLocalTag{}, vm, a), lpb(RootLocalTag{}, vm, b);
        if (oa->tt == T_PLUGIN || ob->tt == T_PLUGIN) {
            bool handled = false;
            bool res = try_plugin_eq(a, b, &handled);
            if (handled)
                return res;
            res = try_plugin_eq(lpb.get(), lpa.get(), &handled);
            if (handled)
                return res;
            a = lpa.get();
            b = lpb.get();
            oa = v_ptr(a);
            ob = v_ptr(b);
        }
        // 左侧实例 __eq__ 优先，失败后右侧实例反射（Python 反射协议近似）
        auto try_eq_one = [&](Value &lhs, Value &rhs) -> int {
            if (v_is_ptr(lhs) && v_ptr(lhs)->tt == T_INSTANCE) {
                Root<Value> pl(RootLocalTag{}, vm, lhs), pr(RootLocalTag{}, vm, rhs);
                Instance *in = (Instance *)v_ptr(lhs);
                Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_EQ));
                if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
                    Value args[2] = {lhs, rhs};
                    Value r = pyl_call(vm, f, args, 2);
                    if (v_is_notimpl(vm, r))
                        return -1;
                    return pyl_truthy(vm, r) ? 1 : 0;
                }
            }
            return -1;
        };
        int eq = try_eq_one(a, b);
        if (eq >= 0)
            return eq != 0;
        oa = v_ptr(a);
        ob = v_ptr(b);
        // bytes/bytearray 跨类型按内容相等（CPython：b'a' == bytearray(b'a') 为 True）
        if (v_is_byteslike(a) && v_is_byteslike(b))
            return bytes_content_eq(a, b);
        // dict keys/items 视图与 set/frozenset 跨类型相等（集合语义）
        if (oa->tt == T_DICTVIEW && ((DictView *)oa)->kind != 1 && v_is_ptr(b) && v_ptr(b)->tt == T_SET) {
            Set *sa = pyl_dictview_as_set(vm, ::pyl::root_arg(vm, (DictView *)oa));
            a = v_ptrv(sa);
            return pyl_eq(vm, a, b);
        }
        if (ob->tt == T_DICTVIEW && ((DictView *)ob)->kind != 1 && v_is_ptr(a) && v_ptr(a)->tt == T_SET) {
            Set *sb = pyl_dictview_as_set(vm, ::pyl::root_arg(vm, (DictView *)ob));
            b = v_ptrv(sb);
            return pyl_eq(vm, a, b);
        }
        // defaultdict ↔ dict 跨类型按底层字典内容比较
        if ((oa->tt == T_DEFAULTDICT && ob->tt == T_DICT) || (oa->tt == T_DICT && ob->tt == T_DEFAULTDICT)) {
            Root<Value> pa(vm, a), pb(vm, b);
            GCObject *xa = v_ptr(pa.get()), *xb = v_ptr(pb.get());
            Value da = xa->tt == T_DEFAULTDICT ? v_ptrv(((DefaultDict *)xa)->d) : pa.get();
            Value db = xb->tt == T_DEFAULTDICT ? v_ptrv(((DefaultDict *)xb)->d) : pb.get();
            return pyl_eq(vm, da, db);
        }
        // memoryview ↔ bytes 族 / 视图 ↔ 视图（跨标签时另一侧必为 bytes 族）
        if (oa->tt == T_MEMVIEW || ob->tt == T_MEMVIEW) {
            if (oa->tt == T_MEMVIEW && ob->tt == T_MEMVIEW) {
                MemView *x = (MemView *)oa, *y = (MemView *)ob;
                if (mv_is_released(x) || mv_is_released(y))
                    return a == b; // 恒等（CPython 同）
                return mv_eq_impl(vm, ::pyl::root_arg(vm, x), ::pyl::root_arg(vm, y));
            }
            MemView *x = oa->tt == T_MEMVIEW ? (MemView *)oa : (MemView *)ob;
            Value other = oa->tt == T_MEMVIEW ? b : a;
            if (mv_is_released(x))
                return false;
            // 视图只与 bytes/bytearray 按内容比较；其余类型回落反射（旧版未校验即按 ByteArray 解包 → 越界读/崩溃）
            if (v_is_byteslike(other))
                return mv_eq_buffer(vm, ::pyl::root_arg(vm, x), other);
            return try_eq_one(b, a) == 1;
        }
        return try_eq_one(b, a) == 1;
    }
    switch (oa->tt) {
    case T_STR:
        return str_eq((Str *)oa, (Str *)ob);
    case T_BYTES:
    case T_BYTEARRAY:
        return bytes_content_eq(a, b); // 跨型已在上文 556 行处理，cmp 侧本就覆盖
    case T_MEMVIEW: {                  // 视图×视图（released 恒等——CPython 同）
        MemView *x = (MemView *)oa, *y = (MemView *)ob;
        if (mv_is_released(x) || mv_is_released(y))
            return a == b;
        return mv_eq_impl(vm, ::pyl::root_arg(vm, x), ::pyl::root_arg(vm, y));
    }
    case T_RANGE: {
        Range *x = (Range *)oa, *y = (Range *)ob;
        return x->start == y->start && x->stop == y->stop && x->step == y->step;
    }
    case T_SLICE: { // 三分量逐一 ==（CPython slice_richcompare 打包 (start,stop,step) 元组同型；
                    // 非 slice 恒 False——槽位任意值，分量相等可跑用户 __eq__）
        if (ob->tt != T_SLICE)
            return false;
        CmpDepthGuard dg = cmp_depth_enter(vm);
        Slice *x = (Slice *)oa, *y = (Slice *)ob;
        Root<Value> pa(RootLocalTag{}, vm, a), pb(RootLocalTag{}, vm, b);
        auto SX = [&]() -> Slice * { return (Slice *)v_ptr(pa.get()); };
        auto SY = [&]() -> Slice * { return (Slice *)v_ptr(pb.get()); };
        if (!pyl_eq(vm, x->start, y->start))
            return false;
        x = SX();
        y = SY(); // 分量 __eq__ 可重入 GC：重取两侧 slice
        if (!pyl_eq(vm, x->stop, y->stop))
            return false;
        x = SX();
        y = SY();
        return pyl_eq(vm, x->step, y->step);
    }
    case T_ARRAY: {
        if (ob->tt != T_ARRAY)
            return false;                 // array == 非 array 恒 False（CPython 同）
        Root<Value> pa(vm, a), pb(vm, b); // 元素装箱 arr_get_elem 可递归入 __eq__/GC
        return arr_eq(vm, ::pyl::root_arg<Array>(vm, (Array *)oa), ::pyl::root_arg<Array>(vm, (Array *)ob));
    }
    case T_LIST: {
        List *la = (List *)oa, *lb = (List *)ob;
        if (la->size != lb->size)
            return false;
        CmpDepthGuard dg = cmp_depth_enter(vm);
        Root<Value> pa(vm, a), pb(vm, b);
        Root<Value> pea(vm, VAL_NONE), peb(vm, VAL_NONE);
        for (uint32_t i = 0;; i++) { // nogc: 每轮只产出布尔（pyl_eq），本轮不产根
            // 元素先按位拷出并钉住；每轮从根槽重取两表——pyl_eq 里用户 __eq__ 可能清空外层或本表并 GC/搬迁
            la = (List *)v_ptr(pa.get());
            lb = (List *)v_ptr(pb.get());
            if (i >= lb->size || i >= la->size)
                break;
            Value ea = la->items[i], eb = lb->items[i];
            pea.rebind(ea);
            peb.rebind(eb);
            if (!pyl_eq(vm, ea, eb))
                return false;
        }
        la = (List *)v_ptr(pa.get());
        lb = (List *)v_ptr(pb.get());
        return la->size == lb->size; // 比较期间长度变了 → 不等
    }
    case T_TUPLE: {
        Tuple *ta = (Tuple *)oa, *tb = (Tuple *)ob;
        if (ta->len != tb->len)
            return false;
        CmpDepthGuard dg = cmp_depth_enter(vm);
        Root<Value> pa(vm, a), pb(vm, b);
        for (uint32_t i = 0;; i++) { // nogc: 同上
            ta = (Tuple *)v_ptr(pa.get());
            tb = (Tuple *)v_ptr(pb.get());
            if (i >= ta->len)
                break;
            if (!pyl_eq(vm, ta->items[i], tb->items[i]))
                return false;
        }
        return true;
    }
    case T_DICT: {
        Dict *da = (Dict *)oa, *db = (Dict *)ob;
        if (da->elive != db->elive)
            return false;
        CmpDepthGuard dg = cmp_depth_enter(vm);
        Root<Value> pa(vm, a), pb(vm, b);
        Root<Value> pk(vm, VAL_NONE), pv(vm, VAL_NONE), po(vm, VAL_NONE);
        for (uint32_t i = 0;; i++) {      // nogc: 逐元素比较，只取布尔结果
            da = (Dict *)v_ptr(pa.get()); // __hash__/__eq__ 可能 clear 并搬迁两侧
            db = (Dict *)v_ptr(pb.get());
            if (!da->entries || i >= da->esize)
                break;
            if (da->entries[i].k == VAL_UNDEF)
                continue;
            // 先拷出 k/v 并钉住再调 dict_get：__hash__/__eq__ 可能 clear da 使 da->entries 置空并 GC
            Value k = da->entries[i].k;
            Value v = da->entries[i].v;
            pk.rebind(k);
            pv.rebind(v);
            Value out;
            if (!dict_get(vm, ::pyl::root_arg(vm, db), k, &out))
                return false;
            po.rebind(out);
            if (!pyl_eq(vm, pv.get(), po.get()))
                return false;
        }
        return ((Dict *)v_ptr(pa.get()))->elive == ((Dict *)v_ptr(pb.get()))->elive;
    }
    case T_DEQUE: {
        Deque *da = (Deque *)oa, *db = (Deque *)ob;
        if (da->size != db->size)
            return false;
        CmpDepthGuard dg = cmp_depth_enter(vm);
        Root<Value> pa(vm, a), pb(vm, b);
        Root<Value> pea(vm, VAL_NONE), peb(vm, VAL_NONE);
        for (uint32_t i = 0;; i++) {
            da = (Deque *)v_ptr(pa.get());
            db = (Deque *)v_ptr(pb.get());
            if (i >= da->size || i >= db->size)
                break;
            Value ea = da->items[(da->head + i) & (da->cap - 1)];
            Value eb = db->items[(db->head + i) & (db->cap - 1)];
            pea.rebind(ea);
            peb.rebind(eb);
            if (!pyl_eq(vm, pea.get(), peb.get()))
                return false;
        }
        da = (Deque *)v_ptr(pa.get());
        db = (Deque *)v_ptr(pb.get());
        return da->size == db->size;
    }
    case T_DEFAULTDICT: {
        Root<Value> pa(vm, a), pb(vm, b);
        DefaultDict *da = (DefaultDict *)v_ptr(pa.get());
        DefaultDict *db = (DefaultDict *)v_ptr(pb.get());
        if (!da->d || !db->d)
            return da->d == db->d;
        return pyl_eq(vm, v_ptrv(da->d), v_ptrv(db->d));
    }
    case T_INSTANCE: {
        Root<Value> pa(RootLocalTag{}, vm, a), pb(RootLocalTag{}, vm, b); // 搬迁后 a/b 自动更新，反射调用不再用旧局部
        auto try_eq_inst = [&](Value &lhs, Value &rhs) -> int {
            Root<Value> pl(RootLocalTag{}, vm, lhs), pr(RootLocalTag{}, vm, rhs);
            Instance *in = (Instance *)v_ptr(lhs);
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_EQ));
            if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
                Value args[2] = {lhs, rhs};
                Value r = pyl_call(vm, f, args, 2);
                if (v_is_notimpl(vm, r))
                    return -1;
                return pyl_truthy(vm, r) ? 1 : 0;
            }
            return -1;
        };
        int eq = try_eq_inst(a, b);
        if (eq >= 0)
            return eq != 0;
        return try_eq_inst(b, a) == 1; // 右侧反射（同类不同类均可定义 __eq__）
    }
    case T_SET: { // set/frozenset 混比相等（与 Python 一致，frozen 不参与）
        Set *sa = (Set *)oa, *sb = (Set *)ob;
        if (sa->items->elive != sb->items->elive)
            return false;
        CmpDepthGuard dg = cmp_depth_enter(vm);
        Root<Value> pa(vm, a), pb(vm, b);
        Root<Value> pk(vm, VAL_NONE);
        Value out;
        for (uint32_t i = 0;; i++) {           // nogc: 逐元素比较，只取布尔结果
            Set *sa2 = (Set *)v_ptr(pa.get()); // dict_get 里的 __eq__ 可能搬迁两个集合
            if (i >= sa2->items->esize || !sa2->items->entries)
                break;
            Value k = sa2->items->entries[i].k;
            if (k == VAL_UNDEF)
                continue;
            pk.rebind(k);
            if (!dict_get(vm, ::pyl::root_arg(vm, ((Set *)v_ptr(pb.get()))->items), k, &out))
                return false;
        }
        return ((Set *)v_ptr(pa.get()))->items->elive == ((Set *)v_ptr(pb.get()))->items->elive;
    }
    case T_DICTVIEW: { // keys/items 与集合类比相等；values 按 CPython 恒等（无 __eq__）
        DictView *va = (DictView *)oa;
        if (va->kind == 1)
            return a == b; // CPython：dict_values 不定义 __eq__ → 恒等
        if (!(v_is_ptr(b) && (v_ptr(b)->tt == T_SET || v_ptr(b)->tt == T_DICTVIEW)))
            return false;
        if (v_ptr(b)->tt == T_DICTVIEW && ((DictView *)v_ptr(b))->kind == 1)
            return false; // 右操作数 dict_values：永不与 keys/items 集合相等（M17）
        Root<Value> pa(RootLocalTag{}, vm, a), pb(RootLocalTag{}, vm, b);
        Set *sa = pyl_dictview_as_set(vm, ::pyl::root_arg(vm, va));
        a = v_ptrv(sa);
        Set *sb = nullptr; // R12：规范 §8 创建即 nullptr
        if (v_ptr(b)->tt == T_SET)
            sb = (Set *)v_ptr(b);
        else
            sb = pyl_dictview_as_set(vm, ::pyl::root_arg(vm, (DictView *)v_ptr(b)));
        b = v_ptrv(sb);
        return pyl_eq(vm, a, b);
    }
    case T_PLUGIN: {
        Root<Value> pa(RootLocalTag{}, vm, a), pb(RootLocalTag{}, vm, b);
        bool handled = false;
        bool res = try_plugin_eq(a, b, &handled);
        if (handled)
            return res;
        res = try_plugin_eq(pb.get(), pa.get(), &handled);
        if (handled)
            return res;
        return false; // a == b 已在函数顶部处理
    }
    default:
        return false; // 其余按 identity（a==b 已处理）
    }
}

// 内建载荷：kind 种载荷的子类实例 → 载荷
Value pyl_payload(VM &vm, Value v, uint8_t kind) {
    (void)vm;
    if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        Instance *in = (Instance *)v_ptr(v);
        Value pl = inst_payload(in);
        if (pl != VAL_UNDEF && (kind == 0xFF || in->type->payload_kind == kind))
            return pl;
    }
    return v;
}

// 有序比较用的操作数：内建载荷实例
Value payload_for_order(VM &vm, Value v, bool sets) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        Instance *in = (Instance *)v_ptr(v);
        uint8_t pk = in->type->payload_kind;
        bool want = sets ? pk == PK_SET
                         : (pk == PK_LIST || pk == PK_TUPLE || pk == PK_STR || pk == PK_BYTES || pk == PK_BYTEARRAY ||
                            pk == PK_INT || pk == PK_FLOAT);
        if (want && inst_payload(in) != VAL_UNDEF) {
            for (Rid rid : {RID_LT, RID_LE, RID_GT, RID_GE}) {
                Value f = type_find_attr(vm, in->type, pyl_rstr(vm, rid));
                if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION)
                    return v;
            }
            return inst_payload(in);
        }
    }
    return v;
}

// a ⊆ b（集合偏序；裸集合与 set 子类共用）。
bool pyl_set_subset(VM &vm, Value a, Value b) {
    CmpDepthGuard dg = cmp_depth_enter(vm);
    Root<Value> pa(vm, a), pb(vm, b), pk(vm, VAL_NONE);
    Value vo;
    for (uint32_t i = 0;; i++) {          // nogc: 每轮只调 dict_get，本轮不产出对象
        Set *sa = (Set *)v_ptr(pa.get()); // dict_get 里的 __eq__ 可能搬迁两个集合
        if (i >= sa->items->esize || !sa->items->entries)
            break;
        Value k = sa->items->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        pk.rebind(k);
        if (!dict_get(vm, ::pyl::root_arg(vm, ((Set *)v_ptr(pb.get()))->items), k, &vo))
            return false;
    }
    return true;
}

// 实例富比较链：__lt__ → __gt__ → 反射(__lt__/__gt__) → __le__ → __ge__（__eq__ 收尾判等）→ 无钩子TypeError（CPython
// "'<' not supported between instances of 'A' and 'B'"——原先无钩子恒返回 0（视同全等），enum 成员/dataclass(eq only)
// 的排序被静默放行成"相等"）。钩子返回假期间可能清空外层容器并触发 GC，后续钩子仍解引用 a/b ——
// 入口钉住两者。handled=false = 双方都不是实例（调用方继续走容器/尾路径）
static int instance_cmp_chain(VM &vm, Value a, Value b, uint8_t cmpop, bool *handled) {
    *handled = (v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE) || (v_is_ptr(b) && v_ptr(b)->tt == T_INSTANCE);
    if (!*handled)
        return 0;
    Root<Value> pa(vm, a), pb(vm, b);
    auto A = [&]() { return pa.get(); }; // 钩子回调可能搬迁两侧实例
    auto B = [&]() { return pb.get(); };
    auto try_dunder = [&](Value self, Value other, Rid rid, Value *rv) -> bool {
        if (!(v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE))
            return false; // 反射侧可能是裸值
        Instance *i2 = (Instance *)v_ptr(self);
        Value f = type_find_attr(vm, i2->type, pyl_rstr(vm, rid));
        if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
            Value args[2] = {self, other};
            *rv = pyl_call(vm, f, args, 2);
            return !v_is_notimpl(vm, *rv);
        }
        return false;
    };
    Value r;
    auto op = [&](Value self, Value other, Rid rid) -> int { // 1=真, 0=假, -1=未处理
        if (!try_dunder(self, other, rid, &r))
            return -1;
        return pyl_truthy(vm, r) ? 1 : 0;
    };
    // 仅有 __lt__ 的类也可算 <=/>/>=（本仓既有扩展）：op 专用 dunder 未定义时回落到三值链。
    auto three_way = [&]() -> int {
        Value rr;
        auto t3 = [&](Value x, Value y, Rid rid) -> int {
            if (!try_dunder(x, y, rid, &rr))
                return -1;
            return pyl_truthy(vm, rr) ? 1 : 0;
        };
        bool any_ltgt = false;
        int t = t3(A(), B(), RID_LT);
        if (t >= 0)
            any_ltgt = true;
        if (t == 1)
            return -1;
        t = t3(A(), B(), RID_GT);
        if (t >= 0)
            any_ltgt = true;
        if (t == 1)
            return 1;
        t = t3(B(), A(), RID_LT);
        if (t >= 0)
            any_ltgt = true;
        if (t == 1)
            return 1;
        t = t3(B(), A(), RID_GT);
        if (t >= 0)
            any_ltgt = true;
        if (t == 1)
            return -1;
        // 两个方向都“不小于”且至少一个 < / > 钩子有定义 ⇒ 视作相等（排序稳定）。
        if (any_ltgt)
            return 0;
        t = t3(A(), B(), RID_LE);
        if (t >= 0) {
            if (!t)
                return 1;
            Value ee;
            bool he = try_dunder(A(), B(), RID_EQ, &ee);
            return (he && pyl_truthy(vm, ee)) ? 0 : -1;
        }
        t = t3(A(), B(), RID_GE);
        if (t >= 0) {
            if (!t)
                return -1;
            Value ee;
            bool he = try_dunder(A(), B(), RID_EQ, &ee);
            return (he && pyl_truthy(vm, ee)) ? 0 : 1;
        }
        return -1000000; // 无任何比较钩子
    };
    switch (cmpop) {
    case 0: { // <：排序入口，false 时仍须用反射 < 得到方向
        int t = op(A(), B(), RID_LT);
        if (t == 1)
            return -1;
        t = op(B(), A(), RID_GT); // 反射：a<b ⇔ b>a
        if (t == 1)
            return -1;
        t = three_way();
        if (t != -1000000)
            return t;
        break;
    }
    case 1: { // <=
        int t = op(A(), B(), RID_LE);
        if (t < 0)
            t = op(B(), A(), RID_GE); // 反射：a<=b ⇔ b>=a
        if (t >= 0)
            return t ? 0 : 1;
        t = three_way();
        if (t != -1000000)
            return t;
        break;
    }
    case 2: { // >
        int t = op(A(), B(), RID_GT);
        if (t < 0)
            t = op(B(), A(), RID_LT); // 反射：a>b ⇔ b<a
        if (t >= 0)
            return t ? 1 : 2;
        t = three_way();
        if (t != -1000000)
            return t;
        break;
    }
    case 3: { // >=
        int t = op(A(), B(), RID_GE);
        if (t < 0)
            t = op(B(), A(), RID_LE); // 反射：a>=b ⇔ b<=a
        if (t >= 0)
            return t ? 0 : -1;
        t = three_way();
        if (t != -1000000)
            return t;
        break;
    }
    }
    static const char *CMP_OPS[] = {"<", "<=", ">", ">="};
    pyl_error(vm, EXC_TYPE, "'%s' not supported between instances of '%s' and '%s'", CMP_OPS[cmpop < 4 ? cmpop : 0],
              pyl_type_name(vm, A()), pyl_type_name(vm, B()));
}

int pyl_cmp(VM &vm, Value a, Value b, uint8_t cmpop) {
    // 返回值约定：-1/0/1
    if (is_cmpkey_value(a) && is_cmpkey_value(b))
        return cmpkey_order(vm, a, b);
    if ((v_is_ptr(a) && (v_ptr(a)->tt == T_DATETIME || v_ptr(a)->tt == T_TIMEDELTA)) ||
        (v_is_ptr(b) && (v_ptr(b)->tt == T_DATETIME || v_ptr(b)->tt == T_TIMEDELTA)))
        return pyl_datetime_cmp(vm, a, b);
    if (v_is_decimal(a) || v_is_decimal(b)) {
        Value o = v_is_decimal(a) ? b : a;
        if (v_is_decimal(o) || v_is_int_kind(vm, o) || v_is_bigint(o) || v_is_double(o))
            return dec_cmp_values(vm, a, b);
    }
    // 内建载荷：先换成裸值再做数值/字节/字符串快路（类 MRO 上有脚本比较 dunder 时保留实例）
    a = payload_for_order(vm, a, false);
    b = payload_for_order(vm, b, false);
    // 集合偏序（sort/bisect 走本 4 参入口；运算符路径在 5 参 pyl_cmp 已处理）。
    if (v_is_ptr(a) && v_is_ptr(b) && v_ptr(a)->tt == T_SET && v_ptr(b)->tt == T_SET) {
        Root<Value> lpa(RootLocalTag{}, vm, a), lpb(RootLocalTag{}, vm, b);
        bool sub = pyl_set_subset(vm, a, b), sup = pyl_set_subset(vm, b, a);
        return (sub && !sup) ? -1 : (sup && !sub) ? 1 : 0; // 不可比按等序（稳定排序）
    }
    bool an = v_is_num(a), bn = v_is_num(b);
    if (an && bn) {
        if (v_is_double(a) && v_is_double(b)) {
            double da = v_dbl(a), db = v_dbl(b);
            if (da != da || db != db)
                return 2; // NaN 与任何数无序：</<=/>/>= 均为 False
            return da < db ? -1 : da > db ? 1 : 0;
        }
        if (v_is_bigint(a) || v_is_bigint(b)) {
            if (v_is_bigint(a) && v_is_bigint(b)) {
                BigInt *x = (BigInt *)v_ptr(a);
                BigInt *y = (BigInt *)v_ptr(b);
                if (x->neg != y->neg)
                    return x->neg ? -1 : 1;
                int c = 0;
                if (x->len != y->len)
                    c = x->len < y->len ? -1 : 1;
                else
                    for (uint32_t i = x->len; i-- > 0;)
                        if (x->limbs[i] != y->limbs[i]) {
                            c = x->limbs[i] < y->limbs[i] ? -1 : 1;
                            break;
                        }
                return x->neg ? -c : c;
            }
            if (v_is_bigint(a)) {
                BigInt *x = (BigInt *)v_ptr(a);
                if (v_is_double(b))
                    return bi_cmp_double_nothrow(x, v_dbl(b));
                int64_t ib;
                v_as_int64(vm, b, &ib);
                return bi_cmp_i64(x, ib);
            }
            BigInt *y = (BigInt *)v_ptr(b);
            if (v_is_double(a)) {
                int r = bi_cmp_double_nothrow(y, v_dbl(a));
                return r == 2 ? 2 : -r;
            }
            int64_t ia;
            v_as_int64(vm, a, &ia);
            return -bi_cmp_i64(y, ia);
        }
        double da = 0.0, db = 0.0; // 此支已排除 BigInt/非数值：v_as_double 纯数值判断恒成功
        (void)v_as_double(vm, a, &da);
        (void)v_as_double(vm, b, &db);
        int64_t ia, ib;
        if (v_is_double(a)) { // a=float, b=int：比较 (double)a 与 (int)b
            v_as_int64(vm, b, &ib);
            int r = cmp_i64_dbl(ib, da);
            return r == 2 ? 2 : -r; // cmp_i64_dbl 以 int 为左，方向取反
        }
        if (v_is_double(b)) { // a=int, b=float
            v_as_int64(vm, a, &ia);
            int r = cmp_i64_dbl(ia, db);
            return r == 2 ? 2 : r;
        }
        v_as_int64(vm, a, &ia);
        v_as_int64(vm, b, &ib);
        return ia < ib ? -1 : ia > ib ? 1 : 0;
    }
    // bytes/bytearray 全序（跨类型可比，CPython 一致）；与 str 不可比 → 落到下方 TypeError
    if (v_is_byteslike(a) && v_is_byteslike(b))
        return bytes_content_cmp(a, b);
    if (v_is_ptr(a) && v_is_ptr(b) && v_ptr(a)->tt == v_ptr(b)->tt) {
        switch (v_ptr(a)->tt) {
        case T_STR: {
            Str *sa = (Str *)v_ptr(a), *sb = (Str *)v_ptr(b);
            uint32_t mn = sa->len < sb->len ? sa->len : sb->len;
            int c = memcmp(sa->data, sb->data, mn);
            if (c)
                return c < 0 ? -1 : 1;
            return sa->len < sb->len ? -1 : sa->len > sb->len ? 1 : 0;
        }
        case T_LIST:
        case T_TUPLE: {
            CmpDepthGuard dg = cmp_depth_enter(vm);
            // 按各自的类型取长度与元素（tuple 不可变；list 每轮重取）
            auto len_of = [](Value v) -> uint32_t {
                return v_ptr(v)->tt == T_LIST ? ((List *)v_ptr(v))->size : ((Tuple *)v_ptr(v))->len;
            };
            auto item_of = [](Value v, uint32_t i) -> Value {
                return v_ptr(v)->tt == T_LIST ? ((List *)v_ptr(v))->items[i] : ((Tuple *)v_ptr(v))->items[i];
            };
            Root<Value> pa(vm, a), pb(vm, b);
            Root<Value> pea(vm, VAL_NONE), peb(vm, VAL_NONE);
            uint32_t na = len_of(pa.get()), nb = len_of(pb.get());
            uint32_t mn = na < nb ? na : nb;
            for (uint32_t i = 0; i < mn; i++) { // nogc: 逐元素比较，只取布尔结果
                if (i >= len_of(pa.get()) || i >= len_of(pb.get()))
                    break; // 比较期间被缩短：按当前长度分出结果
                Value ea = item_of(pa.get(), i),
                      eb = item_of(pb.get(), i); // 先按位拷出并钉住，再跨 pyl_eq/pyl_cmp 使用
                pea.rebind(ea);
                peb.rebind(eb);
                if (!pyl_eq(vm, ea, eb))
                    return pyl_cmp(vm, pea.get(), peb.get());
            }
            na = len_of(pa.get());
            nb = len_of(pb.get());
            return na < nb ? -1 : na > nb ? 1 : 0;
        }
        case T_SLICE: { // (start, stop, step) 分量元组字典序（CPython slice_richcompare 打包元组同型；
                        // 分量可跑用户 __eq__/比较 dunder——先拷出钉住）
            CmpDepthGuard dg = cmp_depth_enter(vm);
            Root<Value> pa(RootLocalTag{}, vm, a), pb(RootLocalTag{}, vm, b);
            for (int i = 0; i < 3; i++) { // nogc: 逐分量比较，只取结果
                Slice *sa = (Slice *)v_ptr(a), *sb = (Slice *)v_ptr(b);
                Value ca = i == 0 ? sa->start : (i == 1 ? sa->stop : sa->step);
                Value cb = i == 0 ? sb->start : (i == 1 ? sb->stop : sb->step);
                Root<Value> lca(RootLocalTag{}, vm, ca), lcb(RootLocalTag{}, vm, cb);
                if (!pyl_eq(vm, ca, cb))
                    return pyl_cmp(vm, ca, cb);
            }
            return 0;
        }
        default:
            break;
        }
    }
    {
        bool handled = false;
        int c = instance_cmp_chain(vm, a, b, cmpop, &handled);
        if (handled)
            return c;
    }
    pyl_error(vm, EXC_TYPE, "'<' not supported between instances of '%s' and '%s'", pyl_type_name(vm, a),
              pyl_type_name(vm, b));
}

// ---------------- 切片规约 ----
// 槽位解包（CPython _PyEval_SliceIndex 同口径）：None=方向缺省；其余须 int（v_as_int64——
// int48/bool/T_INT64；float 恒拒——CPython 走 __index__ 亦拒，BigInt 为文档化偏差）；
// step 0 使用期报 ValueError（构造不拦——3.12+ 槽位原样存）。所有切片消费方都经此处解包。

} // namespace pyl

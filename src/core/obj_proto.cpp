// obj_proto.cpp — hash/eq/cmp、切片/下标、truthy/len/contains、迭代协议与 B 轨重载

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
static int cmpkey_order(VM &vm, Value a, Value b) {
    Root<Value> pa(vm, a), pb(vm, b);
    Bound *ba = (Bound *)v_ptr(pa.get());
    Bound *bb = (Bound *)v_ptr(pb.get());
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

static bool exact_truthy_fast(VM &vm, Value v, bool *out) {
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

static bool exact_len_fast(VM &vm, Value v, uint64_t *out) {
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
static Value str_getitem_index(VM &vm, Str *s, int64_t idx) {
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
static bool exact_getitem_fast(VM &vm, Value obj, Value key, Value *out) {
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

static bool exact_setitem_fast(VM &vm, Value obj, Value key, Value v) {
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

static bool exact_delitem_fast(VM &vm, Value obj, Value key) {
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
static inline Value payload_for_order(VM &vm, Value v, bool sets) {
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
        double da = v_as_double(vm, a), db = v_as_double(vm, b);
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
static void slice_bounds(VM &vm, int64_t len, Handle<Slice> hs, int64_t *out_lo, int64_t *out_hi, int64_t *out_st) {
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
static uint32_t slice_count(int64_t lo, int64_t hi, int64_t st) {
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

static Value slice_container(VM &vm, Value obj, Slice *sl) {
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
static void list_assign_slice(VM &vm, List *l, Slice *sl, Value val) {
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

static void list_del_slice(VM &vm, List *l, Slice *sl) {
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
static void bytearray_assign_slice(VM &vm, Value selfv, Handle<Slice> hsl, Value val) {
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

static void bytearray_del_slice(VM &vm, Value selfv, Slice *sl) {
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
Value pyl_getitem(VM &vm, Value obj, Value key) {
    PYL_APICHECK_VALUE(vm, obj, "pyl_getitem.obj");
    PYL_APICHECK_VALUE(vm, key, "pyl_getitem.key");
    {
        Value fast;
        if (exact_getitem_fast(vm, obj, key, &fast))
            return fast;
    }
    int64_t idx;
    if (v_is_ptr(obj)) {
        GCObject *o = v_ptr(obj);
        switch (o->tt) {
        case T_LIST: {
            Root<Value> po(vm, obj);
            List *l = (List *)v_ptr(po.get());
            if (v_as_int64(vm, key, &idx)) {
                l = (List *)v_ptr(po.get()); // __index__ 回调可能搬迁
                if (idx < 0)
                    idx += l->size;
                if (idx < 0 || idx >= (int64_t)l->size)
                    pyl_error(vm, EXC_INDEX, "list index out of range");
                return l->items[idx];
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE)
                return slice_container(vm, po.get(), (Slice *)v_ptr(key));
            pyl_error(vm, EXC_TYPE, "list indices must be integers or slices, not %s", pyl_type_name(vm, key));
        }
        case T_TUPLE: {
            Root<Value> po(vm, obj);
            Tuple *t = (Tuple *)v_ptr(po.get());
            if (v_as_int64(vm, key, &idx)) {
                t = (Tuple *)v_ptr(po.get()); // __index__ 回调可能搬迁
                if (idx < 0)
                    idx += t->len;
                if (idx < 0 || idx >= (int64_t)t->len)
                    pyl_error(vm, EXC_INDEX, "tuple index out of range");
                return t->items[idx];
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE)
                return slice_container(vm, po.get(), (Slice *)v_ptr(key));
            pyl_error(vm, EXC_TYPE, "tuple indices must be integers or slices, not %s", pyl_type_name(vm, key));
        }
        case T_DICT: {
            Root<Value> lpk(RootLocalTag{}, vm, key);
            Value out;
            if (dict_get(vm, ::pyl::root_arg(vm, (Dict *)o), key, &out))
                return out;
            Str *r = pyl_repr(vm, key);
            pyl_error(vm, EXC_KEY, "%s", r->data);
        }
        case T_MAPPINGPROXY: { // 只读视图：下标读转发底层字典（语义同 T_DICT）
            Root<Value> lpk(RootLocalTag{}, vm, key);
            Value out;
            if (dict_get(vm, ::pyl::root_arg(vm, ((MappingProxy *)o)->d), key, &out))
                return out;
            Str *r = pyl_repr(vm, key);
            pyl_error(vm, EXC_KEY, "%s", r->data);
        }
        case T_DEFAULTDICT:
            return pyl_defaultdict_getitem(vm, obj, key);
        case T_DEQUE:
            return pyl_deque_getitem(vm, obj, key);
        case T_STR: {
            if (v_as_int64(vm, key, &idx))
                return str_getitem_index(vm, (Str *)v_ptr(obj), idx);
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE)
                return slice_container(vm, obj, (Slice *)v_ptr(key));
            pyl_error(vm, EXC_TYPE, "string indices must be integers, not %s", pyl_type_name(vm, key));
        }
        case T_RANGE: {
            Range *r = (Range *)o;
            if (v_as_int64(vm, key, &idx)) {
                uint64_t cnt = range_count(r);
                __int128 pos = idx;
                if (pos < 0)
                    pos += (__int128)cnt;
                if (pos < 0 || pos >= (__int128)cnt)
                    pyl_error(vm, EXC_INDEX, "range object index out of range");
                return pyl_int(vm, (int64_t)((__int128)r->start + pos * (__int128)r->step));
            }
            pyl_error(vm, EXC_TYPE, "range indices must be integers, not %s", pyl_type_name(vm, key));
        }
        case T_ARRAY: {
            Array *a = (Array *)o;
            if (v_as_int64(vm, key, &idx)) {
                if (idx < 0)
                    idx += a->size;
                if (idx < 0 || idx >= (int64_t)a->size)
                    pyl_error(vm, EXC_INDEX, "array index out of range");
                return arr_get_elem(vm, a, (uint32_t)idx);
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                int64_t lo, hi, st;
                slice_bounds(vm, (int64_t)a->size, ::pyl::root_arg(vm, (Slice *)v_ptr(key)), &lo, &hi, &st);
                return v_ptrv(arr_slice(vm, a, lo, hi, st));
            }
            pyl_error(vm, EXC_TYPE, "array indices must be integers, not %s", pyl_type_name(vm, key));
        }
        case T_SHARED: {
            SharedObj *s = (SharedObj *)o;
            if (s->kind == SHARED_KIND_MAP)
                return pyl_thread_shared_map_get(vm, obj, key, VAL_NONE, false);
            if (s->kind == SHARED_KIND_QUEUE)
                pyl_error(vm, EXC_TYPE, "thread_shared.Queue block is not subscriptable");
            if (pyl_shared_kind_is_sync(s->kind))
                pyl_error(vm, EXC_TYPE, "thread_shared.%s block is not subscriptable", ::pyl::ts_kind_name(s->kind));
            uint32_t itemsize = 1;
            uint8_t fmt = 'B';
            if (s->kind == SHARED_KIND_ARRAY) {
                itemsize = mv_itemsize_of(s->tc);
                fmt = s->tc;
            }
            if (v_as_int64(vm, key, &idx)) {
                if (idx < 0)
                    idx += s->len;
                if (idx < 0 || idx >= (int64_t)s->len)
                    pyl_error(vm, EXC_INDEX, "shared block index out of range");
                return mv_unpack_one(vm, s->data + (size_t)idx * itemsize, fmt, itemsize);
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                int64_t lo, hi, st;
                slice_bounds(vm, (int64_t)s->len, ::pyl::root_arg(vm, (Slice *)v_ptr(key)), &lo, &hi, &st);
                uint32_t cnt = slice_count(lo, hi, st);
                uint32_t offset = cnt ? (uint32_t)lo : 0;
                return pyl_new_shared_view(vm, obj, offset, cnt, st, 0);
            }
            pyl_error(vm, EXC_TYPE, "Block indices must be integers or slices, not %s", pyl_type_name(vm, key));
        }
        case T_BYTES:
        case T_BYTEARRAY: { // 字节级索引：int → 0..255；slice → 同型
            if (v_as_int64(vm, key, &idx)) {
                uint32_t n = v_bl_len(obj);
                if (idx < 0)
                    idx += (int64_t)n;
                if (idx < 0 || idx >= (int64_t)n)
                    pyl_error(vm, EXC_INDEX, "index out of range");
                return pyl_int(vm, v_bl_data(obj)[idx]);
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE)
                return slice_container(vm, obj, (Slice *)v_ptr(key));
            pyl_error(vm, EXC_TYPE, "%s indices must be integers or slices, not %s", pyl_type_name(vm, obj),
                      pyl_type_name(vm, key));
        }
        case T_MEMVIEW: { // memoryview（本次轮）：CPython memory_item 同型
            MemView *m = mv_of(obj);
            mv_check_live(vm, m);
            if (m->ndim == 0) { // 0 维： → 元素；... → 自身；其余 TypeError
                if (v_is_ptr(key) && v_ptr(key)->tt == T_TUPLE && ((Tuple *)v_ptr(key))->len == 0)
                    return mv_unpack_one(vm, m->data, m->fmt, m->itemsize);
                if (mv_is_ellipsis(vm, key))
                    return obj;
                pyl_error(vm, EXC_TYPE, "invalid indexing of 0-dim memory");
            }
            if (v_as_int64(vm, key, &idx)) {
                if (m->ndim != 1)
                    pyl_error(vm, EXC_NOT_IMPL, "multi-dimensional sub-views are not implemented");
                const uint8_t *p = mv_elem_ptr(vm, m, idx, 0);
                return mv_unpack_one(vm, p, m->fmt, m->itemsize);
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                // dim 0 切片 → 派生视图共享基（offset/stride 调整；ND 只动 dim 0——CPython init_slice 同）
                Slice *sl = (Slice *)v_ptr(key);
                int64_t lo, hi, st;
                slice_bounds(vm, (int64_t)mv_shape(m)[0], ::pyl::root_arg(vm, sl), &lo, &hi, &st);
                int64_t cnt = slice_count(lo, hi, st);
                int64_t shape64[64], strides64[64];
                int64_t rest = 1;
                for (int i = 0; i < m->ndim; i++) {
                    shape64[i] = mv_shape(m)[i];
                    strides64[i] = mv_strides(m)[i];
                    if (i > 0)
                        rest *= mv_shape(m)[i];
                }
                shape64[0] = cnt;
                // L-1：cnt==0（如 memoryview(b'')[::-1] 算出 lo=-1）不得按 lo 偏移——data-1 是越界指针算术 UB
                {
                    int64_t sd = mv_strides(m)[0];
                    __int128 ns = (__int128)sd * (__int128)st;
                    if (ns > INT64_MAX || ns < INT64_MIN)
                        pyl_error(vm, EXC_OVERFLOW, "memoryview slice stride overflow");
                    strides64[0] = (int64_t)ns;
                    const uint8_t *base = m->data;
                    if (cnt != 0) {
                        __int128 off = (__int128)sd * (__int128)lo;
                        if (off > INT64_MAX || off < INT64_MIN)
                            pyl_error(vm, EXC_OVERFLOW, "memoryview slice offset overflow");
                        base += (int64_t)off;
                    }
                    return mv_derive(vm, m, base, (uint32_t)(cnt * rest), m->readonly, shape64, strides64);
                }
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_TUPLE) {
                Tuple *tk = (Tuple *)v_ptr(key);
                bool all_int = true, any_slice = false;
                for (uint32_t i = 0; i < tk->len; i++) {
                    if (v_is_ptr(tk->items[i]) && v_ptr(tk->items[i])->tt == T_SLICE) {
                        any_slice = true;
                        all_int = false;
                    } else if (!v_is_int_kind(vm, tk->items[i])) {
                        all_int = false;
                    }
                }
                if (any_slice)
                    pyl_error(vm, EXC_NOT_IMPL, "multi-dimensional slicing is not implemented");
                if (all_int) {
                    if (tk->len < m->ndim)
                        pyl_error(vm, EXC_NOT_IMPL, "sub-views are not implemented");
                    if (tk->len > m->ndim)
                        pyl_error(vm, EXC_TYPE, "cannot index %d-dimension view with %u-element tuple", (int)m->ndim,
                                  tk->len);
                    const uint8_t *p = m->data;
                    for (uint32_t i = 0; i < tk->len; i++) {
                        int64_t di;
                        if (!v_as_int64(vm, tk->items[i], &di))
                            pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
                        p += mv_dim_offset(vm, m, di, (int)i);
                    }
                    return mv_unpack_one(vm, p, m->fmt, m->itemsize);
                }
                pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
            }
            pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
        }
        case T_PLUGIN: { // v5：插件 getitem 钩子；*err=1 → KeyError（同 dict 文案）
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (!hk || !PYL_OBJ_HAS(hk, getitem) || !hk->getitem)
                pyl_error(vm, EXC_TYPE, "'%s' object is not subscriptable", pyl_type_name(vm, obj));
            Root<Value> lpk(RootLocalTag{}, vm, key);
            int err = 0;
            Value r = pyl_ext_hook_getitem(vm, po, key, &err);
            if (err) {
                Str *kr = pyl_repr(vm, key);
                pyl_error(vm, EXC_KEY, "%s", kr->data);
            }
            return r;
        }
        case T_INSTANCE: {
            Root<Value> po(RootLocalTag{}, vm, obj), pk(RootLocalTag{}, vm, key);
            Instance *in = (Instance *)v_ptr(obj);
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_GETITEM));
            if (f == VAL_UNDEF)
                pyl_error(vm, EXC_TYPE, "'%s' object is not subscriptable", pyl_type_name(vm, obj));
            Value args[2] = {obj, key};
            return pyl_call(vm, f, args, 2);
        }
        case T_TYPE: {
            Root<Value> pk(RootLocalTag{}, vm, key);
            // 元类覆盖了 __getitem__
            {
                Type *mt = ((Type *)o)->meta ? ((Type *)o)->meta : vm.prim_types[PK_TYPE];
                if (mt != vm.prim_types[PK_TYPE]) {
                    Value mf = type_find_attr(vm, mt, pyl_rstr(vm, RID_GETITEM));
                    if (v_is_ptr(mf) && v_ptr(mf)->tt == T_FUNCTION) {
                        Value margs[2] = {obj, key};
                        return pyl_call(vm, mf, margs, 2);
                    }
                }
            }
            // 类下标 C[key]：CPython 的 type.__getitem__ → 查类自身的
            // __class_getitem__（隐式类方法，类体里按普通函数定义、以 cls 为首参）。未定义报 "type 'C' is not
            // subscriptable"（同文案）；内建类型（list[int] 等）的下标在 types 模块落地后由各自的原生 __class_getitem__
            // 接入
            Type *ty = (Type *)o;
            Value f = type_find_attr(vm, ty, pyl_str_c(vm, "__class_getitem__"));
            if (f == VAL_UNDEF)
                pyl_error(vm, EXC_TYPE, "type '%s' is not subscriptable", ty->name ? ty->name->data : "?");
            Value cargs[2] = {obj, key};
            if (v_is_ptr(f) && v_ptr(f)->tt == T_WRAPPER) {
                Wrapper *w = (Wrapper *)v_ptr(f);
                // 建类时普通函数已自动包成 classmethod（CPython 同）；classmethod 显式传 cls，staticmethod 不传
                return pyl_call(vm, w->a, cargs + (w->kind == W_STATICMETHOD ? 1 : 0),
                                w->kind == W_STATICMETHOD ? 1 : 2);
            }
            return pyl_call(vm, f, cargs, 2);
        }
        default:
            pyl_error(vm, EXC_TYPE, "'%s' object is not subscriptable", pyl_type_name(vm, obj));
        }
    }
    pyl_error(vm, EXC_TYPE, "'%s' object is not subscriptable", pyl_type_name(vm, obj));
}

static void arr_assign_slice_impl(VM &vm, Value selfv, Slice *sl, Value val) {
    Root<Value> pa(vm, selfv); // array 可搬：迭代/编码回调里会跑 GC，裸指针每轮重取
    Root<Slice> rsl(vm, sl);
    auto A = [&]() -> Array * { return (Array *)v_ptr(pa.get()); };
    uint8_t isz = arr_itemsize(A());
    if (!(v_is_ptr(val) && v_ptr(val)->tt == T_ARRAY && ((Array *)v_ptr(val))->tc == A()->tc)) {
        // 非 array 源：先物化——迭代器可重入（__iter__/__next__ 清空或改动 a），
        // 边界必须在物化后按当前长度重算，否则 (size - hi) 下溢成巨量 memmove。
        Root<List> src(vm, pyl_new_list(vm));
        IterGuard ig(vm, val);
        Value out;
        while (true) {
            if (!ig.next(&out))
                break;
            list_push(vm, src, out);
        }
        int64_t lo, hi, st;
        slice_bounds(vm, (int64_t)A()->size, ::pyl::root_arg(vm, rsl), &lo, &hi, &st);
        if (st == 1 && hi < lo)
            hi = lo; // 同 list_assign_slice：空正向区间按插入处理
        if (st == 1) {
            int64_t n_old = hi - lo;
            int64_t need = (int64_t)A()->size - n_old + (int64_t)src->size;
            if (need < 0 || need > 0x7FFFFFFF)
                pyl_error(vm, EXC_OVERFLOW, "array size overflow");
            // 导出门禁：变长即拒绝（等长替换可过——与 resize 判定同口径）
            if (A()->exports && need != (int64_t)A()->size)
                pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
            // 先预编码全部元素再扩容/改写 size：若途中 arr_encode_elem 抛 TypeError/OverflowError，
            // Array 保持原状不暴露未初始化堆内存。
            RawBufOwner staged;
            staged.vm = &vm;
            size_t staged_bytes = (size_t)src->size * isz;
            if (staged_bytes > 0) {
                staged.p = (char *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, staged_bytes);
                if (!staged.p)
                    pyl_throw_oom(vm, staged_bytes);
                uint8_t tc = A()->tc;
                for (uint32_t i = 0; i < src->size; i++)
                    arr_encode_elem(vm, tc, (uint8_t *)staged.p + (size_t)i * isz, src->items[i]);
            }
            if (need != (int64_t)A()->size)
                arr_reserve(vm, A(), (uint32_t)need);
            size_t tail_bytes = (size_t)((int64_t)A()->size - hi) * isz;
            if (tail_bytes > 0)
                memmove(A()->data + (size_t)(lo + (int64_t)src->size) * isz, A()->data + (size_t)hi * isz,
                        tail_bytes);
            if (staged_bytes > 0)
                memcpy(A()->data + (size_t)lo * isz, staged.p, staged_bytes);
            A()->size = (uint32_t)need;
            return;
        }
        // 步长切片：等长替换
        int64_t n = (int64_t)slice_count(lo, hi, st);
        if ((int64_t)src->size != n)
            pyl_error(vm, EXC_VALUE, "attempt to assign array of size %d to extended slice of size %d", (int)src->size,
                      (int)n);
        for (int64_t k = 0; k < n; k++) {
            int64_t idx = lo + (int64_t)((__int128)k * (__int128)st);
            arr_set_elem(vm, A(), (uint32_t)idx, src->items[k]);
        }
        return;
    }
    // 同型 array 源：slice_bounds 可触发 __index__ 并导致 moving GC
    Root<Value> psrc(vm, val);
    int64_t lo, hi, st;
    slice_bounds(vm, (int64_t)A()->size, ::pyl::root_arg(vm, rsl), &lo, &hi, &st);
    Array *src = (Array *)v_ptr(psrc.get());
    if (st == 1 && hi < lo)
        hi = lo; // 同 list_assign_slice：空正向区间按插入处理
    if (st == 1) {
        int64_t n_old = hi - lo;
        int64_t need = (int64_t)A()->size - n_old + (int64_t)src->size;
        if (need < 0 || need > 0x7FFFFFFF)
            pyl_error(vm, EXC_OVERFLOW, "array size overflow");
        if (A()->exports && need != (int64_t)A()->size)
            pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
        if (need != (int64_t)A()->size)
            arr_reserve(vm, A(), (uint32_t)need);
        src = (Array *)v_ptr(psrc.get());
        size_t tail_bytes = (size_t)((int64_t)A()->size - hi) * isz;
        if (tail_bytes > 0)
            memmove(A()->data + (size_t)(lo + (int64_t)src->size) * isz, A()->data + (size_t)hi * isz, tail_bytes);
        size_t copy_bytes = (size_t)src->size * isz;
        if (copy_bytes > 0)
            memmove(A()->data + (size_t)lo * isz, src->data, copy_bytes); // memmove：src==a 自赋值重叠安全
        A()->size = (uint32_t)need;
        return;
    }
    // 步长切片：等长替换（src==a 时先物化，否则边写边读会污染尚未读取的源元素）
    int64_t n = (int64_t)slice_count(lo, hi, st);
    if ((int64_t)src->size != n)
        pyl_error(vm, EXC_VALUE, "attempt to assign array of size %d to extended slice of size %d", (int)src->size,
                  (int)n);
    if (src == A()) {
        // 自赋值物化：本作用域无 GC 安全点（arr_get_elem 只装箱数值、list_push 只扩容），无需挂根
        List *tmp = pyl_new_list(vm);
        for (uint32_t i = 0; i < src->size; i++)
            list_push(vm, tmp, arr_get_elem(vm, A(), i));
        for (int64_t k = 0; k < n; k++) {
            int64_t idx = lo + (int64_t)((__int128)k * (__int128)st);
            arr_set_elem(vm, A(), (uint32_t)idx, tmp->items[k]);
        }
        return;
    }
    for (int64_t k = 0; k < n; k++) {
        int64_t idx = lo + (int64_t)((__int128)k * (__int128)st);
        arr_set_elem(vm, A(), (uint32_t)idx, arr_get_elem(vm, src, (uint32_t)k));
    }
}

static void arr_del_slice_impl(VM &vm, Value selfv, Slice *sl) {
    Root<Value> pa(vm, selfv); // array 可搬：slice_bounds 的 __index__ 可搬走接收者
    auto A = [&]() -> Array * { return (Array *)v_ptr(pa.get()); };
    int64_t lo, hi, st;
    slice_bounds(vm, (int64_t)A()->size, ::pyl::root_arg(vm, sl), &lo, &hi, &st);
    if (st == 1 && hi < lo)
        hi = lo; // 空正向区间：无删除（否则 size -= (hi-lo) 反而变大）
    if (A()->exports)
        pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
    uint8_t isz = arr_itemsize(A());
    if (st == 1) {
        size_t tail_bytes = (size_t)((int64_t)A()->size - hi) * isz;
        if (tail_bytes > 0)
            memmove(A()->data + (size_t)lo * isz, A()->data + (size_t)hi * isz, tail_bytes);
        A()->size = (uint32_t)((int64_t)A()->size - (hi - lo));
        return;
    }
    // 步长绝对值取无符号域：st == INT64_MIN 时 -st 是有符号溢出 UB；st > 0 时禁止 st + 1 溢出
    uint64_t ast = (st < 0) ? ((uint64_t)(-(st + 1)) + 1) : (uint64_t)st;
    uint32_t w = 0;
    for (int64_t i = 0; i < (int64_t)A()->size; i++) {
        bool sel =
            (st > 0) ? (i >= lo && i < hi && (i - lo) % st == 0) : (i > hi && i <= lo && (uint64_t)(lo - i) % ast == 0);
        if (!sel) {
            if (w != (uint32_t)i)
                memcpy(A()->data + (size_t)w * isz, A()->data + (size_t)i * isz, isz);
            w++;
        }
    }
    A()->size = w;
}

void pyl_setitem(VM &vm, Value obj, Value key, Value v) {
    PYL_APICHECK_VALUE(vm, obj, "pyl_setitem.obj");
    PYL_APICHECK_VALUE(vm, key, "pyl_setitem.key");
    PYL_APICHECK_VALUE(vm, v, "pyl_setitem.v");
    if (exact_setitem_fast(vm, obj, key, v))
        return;
    if (v_is_mappingproxy(obj))
        pyl_error(vm, EXC_TYPE, "%s", MAPPINGPROXY_RO_MSG); // 只读视图：不解包（解包即变成可写）
    if (v_is_ptr(obj)) {
        GCObject *o = v_ptr(obj);
        int64_t idx;
        if (o->tt == T_LIST) {
            Root<Value> po(vm, obj);
            Root<Value> lpv(RootLocalTag{}, vm, v);
            List *l = (List *)v_ptr(po.get());
            if (v_as_int64(vm, key, &idx)) {
                l = (List *)v_ptr(po.get()); // __index__ 回调可能搬迁
                v = lpv.get();
                if (idx < 0)
                    idx += l->size;
                if (idx < 0 || idx >= (int64_t)l->size)
                    pyl_error(vm, EXC_INDEX, "list assignment index out of range");
                list_observe_val(l, v);
                l->items[idx] = v;
                gc_barrier_chunk(vm, (GCObject *)l, (uint32_t)idx >> 6, v);
                return;
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                list_assign_slice(vm, (List *)v_ptr(po.get()), (Slice *)v_ptr(key), lpv.get());
                return;
            }
            pyl_error(vm, EXC_TYPE, "list indices must be integers, not %s", pyl_type_name(vm, key));
        }
        if (o->tt == T_ARRAY) {
            Root<Value> po(vm, obj);
            Root<Value> lpv(RootLocalTag{}, vm, v);
            auto A = [&]() -> Array * { return (Array *)v_ptr(po.get()); };
            if (v_as_int64(vm, key, &idx)) {
                Array *a = A(); // __index__ 回调可能搬迁
                if (idx < 0)
                    idx += a->size;
                if (idx < 0 || idx >= (int64_t)a->size)
                    pyl_error(vm, EXC_INDEX, "array assignment index out of range");
                arr_set_elem(vm, A(), (uint32_t)idx, lpv.get());
                return;
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                arr_assign_slice_impl(vm, po.get(), (Slice *)v_ptr(key), lpv.get());
                return;
            }
            pyl_error(vm, EXC_TYPE, "array indices must be integers, not %s", pyl_type_name(vm, key));
        }
        if (o->tt == T_SHARED) {
            SharedObj *s = (SharedObj *)o;
            if (s->kind == SHARED_KIND_MAP) {
                pyl_thread_shared_map_set(vm, obj, key, v);
                return;
            }
            if (s->kind == SHARED_KIND_QUEUE)
                pyl_error(vm, EXC_TYPE, "thread_shared.Queue block is not subscriptable");
            if (pyl_shared_kind_is_sync(s->kind))
                pyl_error(vm, EXC_TYPE, "thread_shared.%s block is not subscriptable", ::pyl::ts_kind_name(s->kind));
            Root<Value> lpk(RootLocalTag{}, vm, key), lpv(RootLocalTag{}, vm, v);
            if (v_as_int64(vm, key, &idx)) {
                if (idx < 0)
                    idx += s->len;
                if (idx < 0 || idx >= (int64_t)s->len)
                    pyl_error(vm, EXC_INDEX, "shared block assignment index out of range");
                if (s->kind == SHARED_KIND_BUFFER) {
                    int64_t val;
                    if (!v_as_int64(vm, v, &val))
                        pyl_error(vm, EXC_TYPE, "an integer is required (got %s)", pyl_type_name(vm, v));
                    if (val < 0 || val > 255)
                        pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
                    s->data[idx] = (uint8_t)val;
                    return;
                }
                uint32_t itemsize = mv_itemsize_of(s->tc);
                mv_pack_one(vm, s->data + (size_t)idx * itemsize, s->tc, itemsize, v);
                return;
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE && s->kind == SHARED_KIND_BUFFER) {
                int64_t lo, hi, st;
                slice_bounds(vm, (int64_t)s->len, ::pyl::root_arg(vm, (Slice *)v_ptr(key)), &lo, &hi, &st);
                uint32_t cnt = slice_count(lo, hi, st);
                const uint8_t *rdata = nullptr;
                uint32_t rlen = 0;
                if (!pyl_buffer_view(vm, v, &rdata, &rlen))
                    pyl_error(vm, EXC_TYPE, "a bytes-like object is required, not '%s'", pyl_type_name(vm, v));
                if (rlen != cnt)
                    pyl_error(vm, EXC_VALUE, "shared buffer slice assignment size mismatch");
                if (st == 1)
                    memmove(s->data + lo, rdata, (size_t)cnt);
                else {
                    // 非单位步长时源/目标可重叠（如 buf[::-1] = buf.view()）：先拷快照再写入（M6）
                    std::vector<uint8_t> snap(rdata, rdata + cnt);
                    for (uint32_t i = 0; i < cnt; i++)
                        s->data[lo + (int64_t)i * st] = snap[i];
                }
                return;
            }
            pyl_error(vm, EXC_TYPE, "'%s' object does not support item assignment", pyl_type_name(vm, obj));
        }
        if (o->tt == T_DICT) {
            dict_set(vm, ::pyl::root_arg(vm, (Dict *)o), key, v);
            return;
        }
        if (o->tt == T_DEFAULTDICT) {
            DefaultDict *dd = (DefaultDict *)o;
            dict_set(vm, ::pyl::root_arg(vm, dd->d), key, v);
            return;
        }
        if (o->tt == T_DEQUE) {
            pyl_deque_setitem(vm, obj, key, v);
            return;
        }
        if (o->tt == T_BYTEARRAY) {
            Root<Value> po(vm, obj);
            Root<Value> lpv(RootLocalTag{}, vm, v);
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                bytearray_assign_slice(vm, po.get(), ::pyl::root_arg(vm, (Slice *)v_ptr(key)), lpv.get());
                return;
            }
            int64_t idx, val; // int 下标写：值须 0..255（CPython 语义）
            if (v_as_int64(vm, key, &idx) && v_as_int64(vm, lpv.get(), &val)) {
                ByteArray *bn = (ByteArray *)v_ptr(po.get()); // 两次 __index__ 都可能搬迁
                if (idx < 0)
                    idx += bn->size;
                if (idx < 0 || idx >= (int64_t)bn->size)
                    pyl_error(vm, EXC_INDEX, "bytearray index out of range");
                if (val < 0 || val > 255)
                    pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
                bn->data[idx] = (uint8_t)val;
                return;
            }
            pyl_error(vm, EXC_TYPE, "'%s' object does not support item assignment", pyl_type_name(vm, obj));
        }
        if (o->tt == T_MEMVIEW) {                   // memoryview（本次轮）：CPython memory_ass_sub 同型（检查顺序同）
            Root<Value> lpv(RootLocalTag{}, vm, v); // 值/键的 __index__ 可重入并搬迁被写值
            MemView *m = (MemView *)o;
            mv_check_live(vm, m);
            if (m->readonly) // 先于值检查（CPython 同序）
                pyl_error(vm, EXC_TYPE, "cannot modify read-only memory");
            if (m->ndim == 0) { // 0 维：... 或 → 写单元素
                if (mv_is_ellipsis(vm, key) ||
                    (v_is_ptr(key) && v_ptr(key)->tt == T_TUPLE && ((Tuple *)v_ptr(key))->len == 0)) {
                    mv_setitem_pack(vm, obj, 0, v);
                    return;
                }
                pyl_error(vm, EXC_TYPE, "invalid indexing of 0-dim memory");
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_TUPLE) {
                Tuple *tk = (Tuple *)v_ptr(key);
                bool all_int = true, any_slice = false;
                for (uint32_t i = 0; i < tk->len; i++) {
                    if (v_is_ptr(tk->items[i]) && v_ptr(tk->items[i])->tt == T_SLICE) {
                        any_slice = true;
                        all_int = false;
                    } else if (!v_is_int_kind(vm, tk->items[i])) {
                        all_int = false;
                    }
                }
                if (any_slice)
                    pyl_error(vm, EXC_NOT_IMPL, "memoryview slice assignments are currently restricted to ndim = 1");
                if (all_int) {
                    if (tk->len < m->ndim)
                        pyl_error(vm, EXC_NOT_IMPL, "sub-views are not implemented");
                    if (tk->len > m->ndim)
                        pyl_error(vm, EXC_TYPE, "cannot index %d-dimension view with %u-element tuple", (int)m->ndim,
                                  tk->len);
                    Root<Value> lpm(RootLocalTag{}, vm, obj), lpk(RootLocalTag{}, vm, key);
                    ptrdiff_t off = 0;
                    for (uint32_t i = 0; i < ((Tuple *)v_ptr(key))->len; i++) {
                        int64_t di;
                        if (!v_as_int64(vm, ((Tuple *)v_ptr(key))->items[i], &di))
                            pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
                        off += mv_dim_offset(vm, (MemView *)v_ptr(obj), di, (int)i);
                    }
                    mv_setitem_pack(vm, obj, off, v);
                    return;
                }
                pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
            }
            {
                Root<Value> lpm(RootLocalTag{}, vm, obj); // key 的 __index__ 可搬迁视图
                if (v_as_int64(vm, key, &idx)) {
                    m = (MemView *)v_ptr(obj);
                    mv_check_live(vm, m);
                    if (m->ndim != 1)
                        pyl_error(vm, EXC_NOT_IMPL, "sub-views are not implemented");
                    uint8_t *p = (uint8_t *)mv_elem_ptr(vm, m, idx, 0);
                    mv_setitem_pack(vm, obj, p - m->data, v);
                    return;
                }
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE && m->ndim == 1) {
                // 1 维切片赋值：rvalue 须 buffer 且结构等价（格式/itemsize/ndim/shape[0]）
                Root<Value> lpm(RootLocalTag{}, vm, obj); // slice 分量 __index__ 可搬迁视图
                Slice *sl = (Slice *)v_ptr(key);
                int64_t lo, hi, st;
                slice_bounds(vm, (int64_t)mv_shape(m)[0], ::pyl::root_arg(vm, sl), &lo, &hi, &st);
                m = (MemView *)v_ptr(obj); // slice_bounds 内可搬迁
                mv_check_live(vm, m);
                int64_t cnt = slice_count(lo, hi, st);
                const uint8_t *rdata = nullptr; // R12
                uint32_t rlen;
                int64_t rstride = 1;
                if (v_is_memview(v)) {
                    MemView *rm = mv_of(v);
                    mv_check_live(vm, rm);
                    if (!(rm->contig & 1))
                        pyl_error(vm, EXC_BUFFER, "memoryview: underlying buffer is not C-contiguous");
                    if (rm->fmt != m->fmt || rm->itemsize != m->itemsize || rm->ndim != m->ndim ||
                        mv_shape(rm)[0] != cnt)
                        pyl_error(vm, EXC_VALUE, "memoryview assignment: lvalue and rvalue have different structures");
                    if (v_is_ptr(rm->owner) && rm->owner == m->owner) { // 同基：先物化（防自拷覆盖）。
                        // 物化后到拷贝循环之间无收集点（memcpy/报错异常）——无需 pin（R14 核实）
                        uint64_t total = (uint64_t)rm->len * rm->itemsize;
                        if (total > 0xFFFFFFFFull)
                            pyl_error(vm, EXC_OVERFLOW, "memoryview assignment too large");
                        Bytes *tb = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (size_t)total);
                        for (uint32_t i2 = 0; i2 < rm->len; i2++)
                            memcpy(tb->data + (size_t)i2 * rm->itemsize, mv_elem1(rm, (int64_t)i2), rm->itemsize);
                        tb->len = (uint32_t)total;
                        tb->hash = 0;
                        rdata = (const uint8_t *)tb->data;
                        rstride = rm->itemsize; // 物化区按元素紧排：跨步 = itemsize（旧版恒 1 → 多字节型错位读）
                    } else {
                        rdata = rm->data;
                        rstride = mv_strides(rm)[0];
                    }
                    rlen = rm->len;
                } else if (v_is_byteslike(v)) {
                    rlen = v_bl_len(v);
                    rdata = v_bl_data(v);
                    if (m->fmt != 'B' || m->itemsize != 1 || rlen != (uint32_t)cnt)
                        pyl_error(vm, EXC_VALUE, "memoryview assignment: lvalue and rvalue have different structures");
                    if (v == m->owner &&
                        (st != 1 || mv_strides(m)[0] != 1)) { // 同基 bytearray 跨步/倒序赋值：先物化防自拷覆盖
                        Bytes *tb = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + rlen);
                        memcpy(tb->data, rdata, rlen);
                        tb->len = rlen;
                        tb->hash = 0;
                        rdata = (const uint8_t *)tb->data;
                    }
                } else {
                    pyl_error(vm, EXC_TYPE, "a bytes-like object is required, not '%s'", pyl_type_name(vm, v));
                }
                (void)rlen;
                if (st == 1 && m->itemsize == 1 && rstride == 1 && (m->contig & 1) &&
                    mv_strides(m)[0] == 1) { // 双侧连续且正向：整段 memmove（重叠安全）
                    memmove((uint8_t *)m->data + lo, rdata, (size_t)cnt);
                } else {
                    for (int64_t i = 0; i < cnt; i++)
                        memcpy((uint8_t *)m->data + mv_strides(m)[0] * (lo + i * st), rdata + rstride * i, m->itemsize);
                }
                return;
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE && m->ndim != 1)
                pyl_error(vm, EXC_NOT_IMPL, "memoryview slice assignments are currently restricted to ndim = 1");
            pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
        }
        if (o->tt == T_PLUGIN) {
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (hk && PYL_OBJ_HAS(hk, setitem) && hk->setitem) {
                if (pyl_ext_hook_setitem(vm, po, key, v) != 0)
                    pyl_error(vm, EXC_TYPE, "'%s' object does not support item assignment", pyl_type_name(vm, obj));
                return;
            }
        }
        if (o->tt == T_INSTANCE) {
            Root<Value> po(RootLocalTag{}, vm, obj), pk(RootLocalTag{}, vm, key), pv(RootLocalTag{}, vm, v);
            Instance *in = (Instance *)v_ptr(obj);
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_SETITEM));
            if (f == VAL_UNDEF)
                pyl_error(vm, EXC_TYPE, "'%s' object does not support item assignment", pyl_type_name(vm, obj));
            Value args[3] = {obj, key, v};
            pyl_call(vm, f, args, 3);
            return;
        }
    }
    pyl_error(vm, EXC_TYPE, "'%s' object does not support item assignment", pyl_type_name(vm, obj));
}

void pyl_delitem(VM &vm, Value obj, Value key) {
    if (exact_delitem_fast(vm, obj, key))
        return;
    if (v_is_mappingproxy(obj))
        pyl_error(vm, EXC_TYPE, "%s", "'mappingproxy' object does not support item deletion");
    if (v_is_ptr(obj)) {
        GCObject *o = v_ptr(obj);
        if (o->tt == T_LIST) {
            Root<Value> po(vm, obj);
            List *l = (List *)v_ptr(po.get());
            int64_t idx;
            if (v_as_int64(vm, key, &idx)) {
                l = (List *)v_ptr(po.get()); // __index__ 回调可能搬迁
                if (idx < 0)
                    idx += l->size;
                if (idx < 0 || idx >= (int64_t)l->size)
                    pyl_error(vm, EXC_INDEX, "list assignment index out of range");
                memmove(l->items + idx, l->items + idx + 1, (l->size - (uint32_t)idx - 1) * sizeof(Value));
                l->size--;
                gc_barrier_holder(vm, (GCObject *)l); // 尾段移位：全块标脏
                return;
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                list_del_slice(vm, (List *)v_ptr(po.get()), (Slice *)v_ptr(key));
                return;
            }
            pyl_error(vm, EXC_TYPE, "list indices must be integers, not %s", pyl_type_name(vm, key));
        }
        if (o->tt == T_BYTEARRAY) {
            Root<Value> po(vm, obj); // bytearray 可搬：v_as_int64 可跑 __index__
            ByteArray *b = (ByteArray *)v_ptr(po.get());
            int64_t idx;
            if (v_as_int64(vm, key, &idx)) {
                b = (ByteArray *)v_ptr(po.get()); // __index__ 回调可能搬迁
                if (idx < 0)
                    idx += b->size;
                if (idx < 0 || idx >= (int64_t)b->size)
                    pyl_error(vm, EXC_INDEX, "bytearray index out of range");
                bytearray_check_resize(vm, b); // 本轮：删一字节=变长（导出期禁）
                memmove(b->data + idx, b->data + idx + 1, b->size - (uint32_t)idx - 1);
                b->size--;
                return;
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                bytearray_del_slice(vm, obj, (Slice *)v_ptr(key));
                return;
            }
            pyl_error(vm, EXC_TYPE, "bytearray indices must be integers, not %s", pyl_type_name(vm, key));
        }
        if (o->tt == T_ARRAY) {
            Root<Value> po(vm, obj); // array 可搬：v_as_int64 可跑 __index__
            auto A = [&]() -> Array * { return (Array *)v_ptr(po.get()); };
            int64_t idx;
            if (v_as_int64(vm, key, &idx)) {
                Array *a = A();
                if (idx < 0)
                    idx += a->size;
                if (idx < 0 || idx >= (int64_t)a->size)
                    pyl_error(vm, EXC_INDEX, "array index out of range");
                if (a->exports)
                    pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
                uint8_t isz = arr_itemsize(a);
                memmove(a->data + (size_t)idx * isz, a->data + (size_t)(idx + 1) * isz,
                        (size_t)((int64_t)a->size - idx - 1) * isz);
                a->size--;
                return;
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                arr_del_slice_impl(vm, obj, (Slice *)v_ptr(key));
                return;
            }
            pyl_error(vm, EXC_TYPE, "array indices must be integers, not %s", pyl_type_name(vm, key));
        }
        if (o->tt == T_SHARED) {
            SharedObj *s = (SharedObj *)o;
            if (s->kind == SHARED_KIND_MAP) {
                if (!pyl_thread_shared_map_del(vm, obj, key)) {
                    Str *r = pyl_repr(vm, key);
                    pyl_error(vm, EXC_KEY, "%s", r->data);
                }
                return;
            }
            pyl_error(vm, EXC_TYPE, "cannot delete from a non-map Block");
        }
        if (o->tt == T_MEMVIEW) // 视图不可删元素（CPython memory_ass_sub 同款文案）
            pyl_error(vm, EXC_TYPE, "cannot delete memory");
        if (o->tt == T_DICT) {
            Root<Value> lpk(RootLocalTag{}, vm, key);
            if (dict_del(vm, ::pyl::root_arg(vm, (Dict *)o), key))
                return;
            Str *r = pyl_repr(vm, key);
            pyl_error(vm, EXC_KEY, "%s", r->data);
        }
        if (o->tt == T_DEFAULTDICT) {
            Root<Value> lpk(RootLocalTag{}, vm, key);
            DefaultDict *dd = (DefaultDict *)o;
            if (dict_del(vm, ::pyl::root_arg(vm, dd->d), key))
                return;
            Str *r = pyl_repr(vm, key);
            pyl_error(vm, EXC_KEY, "%s", r->data);
        }
        if (o->tt == T_DEQUE) {
            pyl_deque_delitem(vm, obj, key);
            return;
        }
        if (o->tt == T_PLUGIN) {
            Root<Value> lpk(RootLocalTag{}, vm, key);
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (hk && PYL_OBJ_HAS(hk, delitem) && hk->delitem) {
                if (pyl_ext_hook_delitem(vm, po, lpk.get()) != 0) {
                    Str *r = pyl_repr(vm, lpk.get());
                    pyl_error(vm, EXC_KEY, "%s", r->data);
                }
                return;
            }
        }
        if (o->tt == T_INSTANCE) {
            Root<Value> po(RootLocalTag{}, vm, obj), pk(RootLocalTag{}, vm, key);
            Instance *in = (Instance *)v_ptr(obj);
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_DELITEM));
            if (f != VAL_UNDEF) {
                Value args[2] = {obj, key};
                pyl_call(vm, f, args, 2);
                return;
            }
        }
    }
    pyl_error(vm, EXC_TYPE, "'%s' object doesn't support item deletion", pyl_type_name(vm, obj));
}

// ---------------- truthy / len / contains ----
bool pyl_truthy(VM &vm, Value v) {
    bool fast;
    if (exact_truthy_fast(vm, v, &fast))
        return fast;
    if (!v_is_ptr(v))
        return v_truthy_raw(v);
    GCObject *o = v_ptr(v);
    switch (o->tt) {
    // 其余精确容器/标量已由 exact_truthy_fast 短路；这里只保留可回调/特殊状态路径。
    case T_SHARED: {
        SharedObj *s = (SharedObj *)o;
        if (pyl_shared_kind_is_sync(s->kind))
            return true;
        if (s->kind == SHARED_KIND_MAP)
            return pyl_thread_shared_map_count(s) != 0;
        return s->len != 0;
    }
    case T_MEMVIEW: {
        MemView *m = (MemView *)o;
        mv_check_live(vm, m);
        if (m->ndim == 0)
            pyl_error(vm, EXC_TYPE, "0-dim memory has no length");
        return mv_shape(m)[0] != 0;
    }
    case T_DECIMAL:
        return dec_truthy((Decimal *)o);
    case T_TIMEDELTA:
        return ((TimeDelta *)o)->us != 0;
    case T_PLUGIN: { // v13：bool_val 优先于 len；无钩子 → 恒真（v4 行为）
        PluginObj *po = (PluginObj *)o;
        const pyl_obj_hooks *hk = po->hooks;
        if (hk && PYL_OBJ_HAS(hk, bool_val) && hk->bool_val) {
            int err = 0;
            int b = pyl_ext_hook_bool(vm, po, &err);
            if (err)
                pyl_error(vm, EXC_TYPE, "__bool__() failed for '%s'", pyl_type_name(vm, v));
            return b != 0;
        }
        if (hk && PYL_OBJ_HAS(hk, len) && hk->len) {
            int err = 0;
            int64_t n = pyl_ext_hook_len(vm, po, &err);
            if (err)
                pyl_error(vm, EXC_TYPE, "object of type '%s' has no len()", pyl_type_name(vm, v));
            return n != 0;
        }
        return true;
    }
    case T_INSTANCE: {
        Instance *in = (Instance *)o;
        Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_BOOL));
        if (f != VAL_UNDEF) {
            // 传不钉：v 只作为实参传出，调用后不再解引用——无需 pin
            return v_truthy_raw(pyl_call(vm, f, &v, 1));
        }
        f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_LEN));
        if (f != VAL_UNDEF) {
            Value r = pyl_call(vm, f, &v, 1); // 传不钉：同上
            int64_t n;
            if (v_as_int64(vm, r, &n)) {
                if (n < 0)
                    pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
                return n != 0;
            }
            if (v_is_bigint(r)) {
                if (((BigInt *)v_ptr(r))->neg)
                    pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
                pyl_error(vm, EXC_OVERFLOW, "cannot fit 'int' into an index-sized integer");
            }
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, r));
        }
        return true;
    }
    default:
        return true;
    }
}

uint64_t pyl_len(VM &vm, Value v) {
    uint64_t fast;
    if (exact_len_fast(vm, v, &fast))
        return fast;
    if (v_is_ptr(v)) {
        GCObject *o = v_ptr(v);
        switch (o->tt) {
        // 其余精确 str/bytes/容器已由 exact_len_fast 短路；保留共享块/视图/插件/类/实例。
        case T_SHARED: {
            SharedObj *s = (SharedObj *)o;
            if (pyl_shared_kind_is_sync(s->kind))
                pyl_error(vm, EXC_TYPE, "'Block' object of kind %s has no len()", ::pyl::ts_kind_name(s->kind));
            if (s->kind == SHARED_KIND_MAP)
                return pyl_thread_shared_map_count(s);
            return s->len;
        }
        case T_MEMVIEW: {                         // shape[0]（ND 也不报错——CPython memory_length 同）
            MemView *m = (MemView *)o;
            mv_check_live(vm, m);
            if (m->ndim == 0)
                pyl_error(vm, EXC_TYPE, "0-dim memory has no length");
            return (uint64_t)mv_shape(m)[0];
        }
        case T_PLUGIN: { // v5：len 钩子；无钩子 → 落尾部 TypeError
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (hk && PYL_OBJ_HAS(hk, len) && hk->len) {
                int err = 0;
                int64_t n = pyl_ext_hook_len(vm, po, &err);
                if (!err) {
                    if (n < 0)
                        pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
                    return (uint64_t)n;
                }
            }
            break;
        }
        case T_TYPE: {
            // len(类) 走 type(类).__len__ 同型（EnumMeta.__len__ 计成员数）
            Type *t = (Type *)o;
            if (t->meta && t->meta != t) {
                Value f = type_find_attr(vm, t->meta, pyl_rstr(vm, RID_LEN));
                if (f != VAL_UNDEF) {
                    Value args[1] = {v}; // 传不钉：v 只作实参传出
                    Value r = pyl_call(vm, f, args, 1);
                    int64_t n;
                    if (v_as_int64(vm, r, &n)) {
                        if (n < 0)
                            pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
                        return (uint64_t)n;
                    }
                    if (v_is_bigint(r)) {
                        if (((BigInt *)v_ptr(r))->neg)
                            pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
                        pyl_error(vm, EXC_OVERFLOW, "cannot fit 'int' into an index-sized integer");
                    }
                    pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, r));
                }
            }
            break;
        }
        case T_INSTANCE: {
            Instance *in = (Instance *)o;
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_LEN));
            if (f != VAL_UNDEF) {
                // 传不钉：v 只作为实参传出
                Value r = pyl_call(vm, f, &v, 1);
                int64_t n;
                if (v_as_int64(vm, r, &n)) {
                    if (n < 0)
                        pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
                    return (uint64_t)n;
                }
                if (v_is_bigint(r)) {
                    if (((BigInt *)v_ptr(r))->neg)
                        pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
                    pyl_error(vm, EXC_OVERFLOW, "cannot fit 'int' into an index-sized integer");
                }
                pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, r));
            }
            break;
        }
        default:
            break;
        }
    }
    pyl_error(vm, EXC_TYPE, "object of type '%s' has no len()", pyl_type_name(vm, v));
}

bool pyl_contains(VM &vm, Value item, Value container) {
    PYL_APICHECK_VALUE(vm, item, "pyl_contains.item");
    PYL_APICHECK_VALUE(vm, container, "pyl_contains.container");
    // 集合/字典/同质列表成员快路径：int48/str 键、非 generic 表或 INT48 列表，无分配/无重入 → 免 Root/Handle 包装。
    if (v_is_ptr(container)) {
        GCObject *co = v_ptr(container);
        bool found = false;
        if (co->tt == T_SET) {
            if (dict_try_has_fast(((Set *)co)->items, item, &found))
                return found;
        } else if (co->tt == T_DICT) {
            if (dict_try_has_fast((Dict *)co, item, &found))
                return found;
        } else if (co->tt == T_DEFAULTDICT) {
            if (dict_try_has_fast(((DefaultDict *)co)->d, item, &found))
                return found;
        } else if (co->tt == T_LIST && v_is_int(item) && list_strat((List *)co) == LIST_STRAT_INT48) {
            List *l = (List *)co;
            for (uint32_t i = 0; i < l->size; i++) {
                if (l->items[i] == item)
                    return true;
            }
            return false;
        }
    }
    Root<Value> lp_item(RootLocalTag{}, vm, item), lp_cont(RootLocalTag{}, vm, container);
    if (v_is_ptr(container)) {
        GCObject *o = v_ptr(container);
        switch (o->tt) {
        case T_SHARED: {
            SharedObj *s = (SharedObj *)o;
            if (pyl_shared_kind_is_sync(s->kind))
                pyl_error(vm, EXC_TYPE, "thread_shared.%s block is not a container", ::pyl::ts_kind_name(s->kind));
            if (s->kind == SHARED_KIND_MAP)
                return pyl_thread_shared_map_contains(vm, container, item);
            break;
        }
        case T_DICT: {
            Value out;
            return dict_get(vm, ::pyl::root_arg(vm, (Dict *)o), item, &out);
        }
        case T_DEFAULTDICT: {
            DefaultDict *dd = (DefaultDict *)o;
            Value out;
            return dict_get(vm, ::pyl::root_arg(vm, dd->d), item, &out);
        }
        case T_DEQUE: {
            Root<Value> pc(vm, container), pe(vm, VAL_NONE);
            for (uint32_t i = 0;; i++) {
                Deque *dq = (Deque *)v_ptr(pc.get());
                if (i >= dq->size)
                    break;
                Value e = dq->items[(dq->head + i) & (dq->cap - 1)];
                pe.rebind(e);
                if (pyl_eq(vm, e, item))
                    return true;
            }
            return false;
        }
        case T_SET:
            return set_has(vm, ::pyl::root_arg(vm, (Set *)o), item);
        case T_MAPPINGPROXY: { // 键含：同 T_DICT
            Value out;
            return dict_get(vm, ::pyl::root_arg(vm, ((MappingProxy *)o)->d), item, &out);
        }
        case T_DICTVIEW: {
            // keys: 键含；values/items: 值/对 相等线性扫
            DictView *v = (DictView *)o;
            if (v->kind == 0) {
                Value out;
                return dict_get(vm, ::pyl::root_arg(vm, v->d), item, &out);
            }
            if (v->kind == 1) {
                Root<Value> pe(vm, VAL_NONE);
                for (uint32_t i = 0;; i++) {
                    v = (DictView *)v_ptr(container);
                    if (!v->d->entries || i >= v->d->esize)
                        break;
                    if (v->d->entries[i].k == VAL_UNDEF)
                        continue;
                    Value ev = v->d->entries[i].v;
                    pe.rebind(ev);
                    if (pyl_eq(vm, ev, item))
                        return true;
                }
                return false;
            }
            // items：item 需为 (k, v) 二元组；按键 O(1) 查找后比值（旧版线性扫全表 → O(N)）
            if (!(v_is_ptr(item) && v_ptr(item)->tt == T_TUPLE && ((Tuple *)v_ptr(item))->len == 2))
                return false;
            struct ItemsFindCtx {
                Dict *d = nullptr;
                Value k = VAL_NONE;
                Value out = VAL_NONE;
                bool hit = false;
            } ctx{v->d, ((Tuple *)v_ptr(item))->items[0], VAL_NONE, false};
            Value exc = VAL_NONE;
            int rc = pyl_pcall_native(
                vm,
                [](VM &v2, void *ud) {
                    ItemsFindCtx *c = (ItemsFindCtx *)ud;
                    c->hit = dict_get(v2, ::pyl::root_arg(v2, c->d), c->k, &c->out);
                },
                &ctx, &exc);
            if (rc != 0) {
                if (exc_is(vm, exc, EXC_TYPE))
                    return false;
                pyl_throw(vm, exc);
            }
            if (!ctx.hit)
                return false;
            Root<Value> po(vm, ctx.out);
            Tuple *t = (Tuple *)v_ptr(item);
            return pyl_eq(vm, po.get(), t->items[1]);
        }
        case T_LIST: {
            List *l = (List *)o;
            // int48 列表 + int48 目标：无用户 __eq__/无分配，纯 C 比较（命中/全 int 未命中直接收口）；
            // 遇非 int 元素（bool/float/实例等）立即交回下面的泛型路径，保 Python 相等语义。
            if (v_is_int(item)) {
                const int64_t needle = v_int(item);
                uint32_t i = 0;
                for (; i < l->size; i++) {
                    Value e = l->items[i];
                    if (!v_is_int(e))
                        break;
                    if (v_int(e) == needle)
                        return true;
                }
                if (i >= l->size)
                    return false;
            }
            // pyl_eq 可跑用户 __eq__（可能 clear 本表并触发 GC）：元素先拷出钉住再比较；
            // 容器本身也可能被搬迁，每轮从根槽重取。
            Root<Value> pc(vm, container), pe(vm, VAL_NONE);
            for (uint32_t i = 0;; i++) { // nogc: 每轮只产出布尔（pyl_eq），本轮不产根
                l = (List *)v_ptr(pc.get());
                if (i >= l->size)
                    break;
                Value e = l->items[i];
                pe.rebind(e);
                if (pyl_eq(vm, e, item))
                    return true;
            }
            return false;
        }
        case T_TUPLE: {
            Tuple *tp = (Tuple *)o;
            if (v_is_int(item)) {
                const int64_t needle = v_int(item);
                uint32_t i = 0;
                for (; i < tp->len; i++) {
                    Value e = tp->items[i];
                    if (!v_is_int(e))
                        break;
                    if (v_int(e) == needle)
                        return true;
                }
                if (i >= tp->len)
                    return false;
            }
            Root<Value> pc(vm, container);
            for (uint32_t i = 0;; i++) { // nogc: 同上
                Tuple *t = (Tuple *)v_ptr(pc.get());
                if (i >= t->len)
                    break;
                if (pyl_eq(vm, t->items[i], item))
                    return true;
            }
            return false;
        }
        case T_STR: {
            if (!(v_is_ptr(item) && v_ptr(item)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "'in <string>' requires string as left operand, not %s",
                          pyl_type_name(vm, item));
            Str *hay = (Str *)o, *ne = (Str *)v_ptr(item);
            if (ne->len == 0)
                return true;
            if (ne->len > hay->len)
                return false;
            return strfind::fastsearch(hay->data, (int64_t)hay->len, ne->data, (int64_t)ne->len, INT64_MAX,
                                       strfind::FAST_SEARCH) >= 0;
        }
        case T_BYTES:
        case T_BYTEARRAY: { // bytes 族：int=字节值成员 / bytes 族=子序列
            if (v_is_int_kind(vm, item)) {
                // 范围校验：此前 v_as_int64 的返回值被忽略——item 是BigInt 时 bv 未初始化就被读
                int64_t bv;
                if (!v_as_int64(vm, item, &bv) || bv < 0 || bv > 255)
                    pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
                uint8_t needle = (uint8_t)bv;
                return strfind::find_char((const char *)v_bl_data(container), (int64_t)v_bl_len(container),
                                          (char)needle) >= 0;
            }
            if (!v_is_byteslike(item))
                pyl_error(vm, EXC_TYPE, "'in <bytes>' requires bytes-like object as left operand, not %s",
                          pyl_type_name(vm, item));
            uint32_t hn = v_bl_len(container);
            uint32_t nn = v_bl_len(item);
            if (nn == 0)
                return true;
            if (nn > hn)
                return false;
            return strfind::fastsearch((const char *)v_bl_data(container), (int64_t)hn, (const char *)v_bl_data(item),
                                       (int64_t)nn, INT64_MAX, strfind::FAST_SEARCH) >= 0;
        }
        case T_RANGE: {
            int64_t i;
            if (!v_as_int64(vm, item, &i))
                pyl_error(vm, EXC_TYPE, "'in <range>' requires integer as left operand, not %s",
                          pyl_type_name(vm, item));
            Range *r = (Range *)v_ptr(container); // item 的 __index__ 可搬迁 Range
            if (r->step > 0) {
                if (i < r->start || i >= r->stop)
                    return false;
                return ((__int128)i - (__int128)r->start) % (__int128)r->step == 0;
            }
            if (i > r->start || i <= r->stop)
                return false;
            return ((__int128)r->start - (__int128)i) % (-(__int128)r->step) == 0;
        }
        case T_ARRAY: {
            for (uint32_t i = 0;; i++) {
                Array *a = (Array *)v_ptr(container);
                if (i >= a->size)
                    break;
                if (arr_elem_eq(vm, ::pyl::root_arg<Array>(vm, a), i, item))
                    return true;
            }
            return false;
        }
        case T_TYPE: {
            // CPython (cls, member) 同型；NotImplemented/无钩子回落迭代（经元类 __iter__）
            Type *t = (Type *)o;
            if (t->meta && t->meta != t) {
                Value f = type_find_attr(vm, t->meta, pyl_rstr(vm, RID_CONTAINS));
                if (f != VAL_UNDEF) {
                    Value args[2] = {container, item}; // 传不钉：双侧只作实参传出
                    Value r = pyl_call(vm, f, args, 2);
                    if (!v_is_notimpl(vm, r))
                        return pyl_truthy(vm, r);
                }
            }
            break; // 回落到迭代
        }
        case T_PLUGIN: { // v5：contains 钩子；无钩子回落迭代（同实例语义）
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (hk && PYL_OBJ_HAS(hk, contains) && hk->contains) {
                int err = 0;
                int r = pyl_ext_hook_contains(vm, po, item, &err);
                if (err)
                    pyl_error(vm, EXC_TYPE, "argument of type '%s' is not iterable", pyl_type_name(vm, container));
                return r != 0;
            }
            break; // 回落到迭代
        }
        case T_INSTANCE: {
            Instance *in = (Instance *)o;
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_CONTAINS));
            if (f != VAL_UNDEF) {
                Value args[2] = {container, item};
                // 传不钉：双侧操作数只作为实参传出，调用后不再解引用——无需 pin
                Value r = pyl_call(vm, f, args, 2);
                if (!v_is_notimpl(vm, r))
                    return pyl_truthy(vm, r); // NotImplemented：回落迭代（CPython 同）
            }
            break; // 回退到迭代
        }
        default:
            break;
        }
    }
    // 回退：迭代逐个比较（迭代器与元素跨 pyl_eq/__eq__ 脚本调用，挂根防回收）L3 守卫化（余量迁移轮②）：IterGuard
    // 双根（元素槽逐迭代刷新）
    IterGuard ig(vm, container);
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        if (pyl_eq(vm, out, item))
            return true;
    }
    return false;
}

// ---------------- 迭代协议 ----
Value pyl_getiter(VM &vm, Value v) {
    PYL_APICHECK_VALUE(vm, v, "pyl_getiter");
    // mappingproxy 迭代 = 迭代底层字典的键：迭代器直接持字典（src 是 GC 标记的根，迭代期间字典存活；gen
    // 取字典的，增删失效语义与 dict 一致）
    if (v_is_mappingproxy(v))
        v = mp_unwrap(v);
    if (v_is_ptr(v)) {
        GCObject *o = v_ptr(v);
        switch (o->tt) {
        case T_ITER:
            return v;
        case T_NATITER:
            return v;
        case T_LIST:
        case T_TUPLE:
        case T_DICT:
        case T_STR:
        case T_RANGE:
        case T_BYTES:
        case T_BYTEARRAY: { // bytes 族迭代产 int（0..255，CPython 语义）
            Iter *it = (Iter *)gc_alloc(vm, T_ITER, sizeof(Iter));
            it->src = v;
            it->pos = 0;
            it->gen = (o->tt == T_DICT) ? ((Dict *)o)->gen : 0;
            gc_barrier(vm, (GCObject *)it, it->src); // OLD 迭代器 → 幼年源容器（审计-11 C2）
            return v_ptrv(it);
        }
        case T_ARRAY: {
            Iter *it = (Iter *)gc_alloc(vm, T_ITER, sizeof(Iter));
            it->src = v;
            it->pos = 0;
            it->gen = 0;
            gc_barrier(vm, (GCObject *)it, it->src);
            return v_ptrv(it);
        }
        case T_DEQUE: {
            Iter *it = (Iter *)gc_alloc(vm, T_ITER, sizeof(Iter));
            it->src = v;
            it->pos = 0;
            it->gen = 0;
            gc_barrier(vm, (GCObject *)it, it->src);
            return v_ptrv(it);
        }
        case T_DEFAULTDICT: {
            DefaultDict *dd = (DefaultDict *)o;
            Iter *it = (Iter *)gc_alloc(vm, T_ITER, sizeof(Iter));
            it->src = v_ptrv(dd->d);
            it->pos = 0;
            it->gen = dd->d->gen;
            gc_barrier(vm, (GCObject *)it, it->src);
            return v_ptrv(it);
        }
        case T_SET: { // 直接迭代内部键表：与 dict 迭代失效语义一致（增删即失效）
            Set *s = (Set *)o;
            Iter *it = (Iter *)gc_alloc(vm, T_ITER, sizeof(Iter));
            it->src = v_ptrv(s->items);
            it->pos = 0;
            it->gen = s->items->gen;
            gc_barrier(vm, (GCObject *)it, it->src);
            return v_ptrv(it);
        }
        case T_DICTVIEW: { // 视图迭代：持视图（GC 经视图标记源字典）
            DictView *v = (DictView *)o;
            Iter *it = (Iter *)gc_alloc(vm, T_ITER, sizeof(Iter));
            it->src = v_ptrv(v);
            it->pos = 0;
            it->gen = v->d->gen;
            gc_barrier(vm, (GCObject *)it, it->src);
            return v_ptrv(it);
        }
        case T_FILE: // 文件即自身迭代器（耗尽语义同 Python）
        case T_STRINGIO:
        case T_BYTESIO:
        case T_COROUTINE:
            return v; // 生成器即迭代器
        case T_MEMVIEW: { // 视图迭代（本次轮）：released/0 维/ND/不支持格式 → iter 时报
            MemView *m = (MemView *)v_ptr(v);
            mv_check_live(vm, m);
            if (m->ndim == 0)
                pyl_error(vm, EXC_TYPE, "invalid indexing of 0-dim memory");
            if (m->ndim > 1)
                pyl_error(vm, EXC_NOT_IMPL, "multi-dimensional sub-views are not implemented");
            if (!mv_itemsize_of(m->fmt))
                pyl_error(vm, EXC_NOT_IMPL, "memoryview: unsupported format %c", (char)m->fmt);
            Iter *it = (Iter *)gc_alloc(vm, T_ITER, sizeof(Iter));
            it->src = v; // 持视图值（GC 经 Iter 标记视图 → 视图标记基对象）
            it->pos = 0;
            it->gen = 0;
            gc_barrier(vm, (GCObject *)it, it->src); // OLD 迭代器 → 幼年视图
            return v_ptrv(it);
        }
        case T_INSTANCE: {
            Instance *in = (Instance *)o;
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_ITER));
            if (f != VAL_UNDEF) {
                // 传不钉：v 只作为实参传出，调用后只看返回值 r——无需 pin（v 仅存调用方 C
                // 局部的宿主直调面同样成立；容器支线零开销）
                Value r = pyl_call(vm, f, &v, 1);
                if (v_is_ptr(r)) {
                    uint8_t rt = v_ptr(r)->tt;
                    // 与 T_TYPE 分支统一迭代器判定（M19）：natiter/file/memview 均合法；
                    // T_INSTANCE/T_MEMVIEW 的 __next__ 校验交给 pyl_iternext。
                    if (rt == T_ITER || rt == T_NATITER || rt == T_COROUTINE || rt == T_FILE ||
                        rt == T_INSTANCE || rt == T_MEMVIEW)
                        return r;
                }
                pyl_error(vm, EXC_TYPE, "__iter__ returned non-iterator of type '%s'", pyl_type_name(vm, r));
            }
            // 无 __iter__ 但有 __next__：自身即迭代器（宽松处理）
            Value n = type_find_attr(vm, in->type, pyl_rstr(vm, RID_NEXT));
            if (n != VAL_UNDEF)
                return v;
            break;
        }
        case T_PLUGIN: { // v5：iter 钩子——1/*out 为迭代器值（PYL_UNDEF → 自身即迭代器）；0 → 自身
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (!hk || !PYL_OBJ_HAS(hk, iter) || !hk->iter)
                break; // → 不可迭代
            Value itv = VAL_UNDEF;
            int rc = pyl_ext_hook_iter(vm, po, &itv);
            if (rc == 0 || itv == VAL_UNDEF)
                return v;
            return itv;
        }
        case T_TYPE: {
            // iter(类) 走 type(类).__iter__ 同型
            Type *t = (Type *)o;
            if (t->meta && t->meta != t) {
                Value f = type_find_attr(vm, t->meta, pyl_rstr(vm, RID_ITER));
                if (f != VAL_UNDEF) {
                    Value args[1] = {v};
                    Value r = pyl_call(vm, f, args, 1); // 传不钉：v 只作实参传出
                    bool ok = false;
                    if (v_is_ptr(r)) {
                        uint8_t rt = v_ptr(r)->tt;
                        if (rt == T_ITER || rt == T_NATITER || rt == T_COROUTINE || rt == T_FILE ||
                            rt == T_INSTANCE || rt == T_MEMVIEW)
                            ok = true;
                    }
                    if (ok)
                        return r;
                    pyl_error(vm, EXC_TYPE, "__iter__ returned non-iterator of type '%s'", pyl_type_name(vm, r));
                }
            }
            pyl_error(vm, EXC_TYPE, "'%s' object is not iterable", pyl_type_name(vm, v));
        }
        default:
            break;
        }
    }
    pyl_error(vm, EXC_TYPE, "'%s' object is not iterable", pyl_type_name(vm, v));
}

// 内建迭代器前进（list/tuple/str/dict/range）
static bool iter_builtin_next(VM &vm, Iter *it, Value *out) {
    if (!v_is_ptr(it->src))
        return false;
    GCObject *o = v_ptr(it->src);
    switch (o->tt) {
    case T_LIST: {
        List *l = (List *)o;
        if (it->pos >= (int64_t)l->size)
            return false;
        *out = l->items[it->pos++];
        return true;
    }
    case T_TUPLE: {
        Tuple *t = (Tuple *)o;
        if (it->pos >= (int64_t)t->len)
            return false;
        *out = t->items[it->pos++];
        return true;
    }
    case T_STR: {
        Str *s = (Str *)o;
        if (it->pos >= (int64_t)s->len)
            return false;
        const char *p = s->data + it->pos;
        if (s->h.marked & GC_ASCII) { // ASCII 码点 == 字节：直接常驻单例
            unsigned char c = (unsigned char)*p;
            Str *cs = vm.small_char_strs[c];
            if (!cs)
                cs = pyl_str_new_single(vm, p, 1);
            *out = v_ptrv(cs);
            it->pos++;
            return true;
        }
        const char *e = s->data + s->len;
        uint32_t adv;
        utf8_decode(p, e, &adv);
        *out = v_ptrv(pyl_str_new_single(vm, p, adv));
        it->pos += adv;
        return true;
    }
    case T_BYTES:
    case T_BYTEARRAY: { // 逐字节产 int
        uint32_t n = v_bl_len(it->src);
        if (it->pos >= (int64_t)n)
            return false;
        *out = pyl_int(vm, v_bl_data(it->src)[it->pos++]);
        return true;
    }
    case T_MEMVIEW: { // 视图逐元素（按 fmt 解包；release 后下一轮 ValueError——CPython 同）
        MemView *m = (MemView *)v_ptr(it->src);
        mv_check_live(vm, m);
        if (it->pos >= (int64_t)m->len)
            return false;
        if (m->ndim == 1 && (m->contig & 1) && m->fmt == 'B' && m->itemsize == 1) {
            *out = v_int48(m->data[it->pos++]);
            return true;
        }
        *out = mv_unpack_one(vm, mv_elem1(m, it->pos), m->fmt, m->itemsize);
        it->pos++;
        return true;
    }
    case T_DICT: {
        Dict *d = (Dict *)o;
        if (d->gen != it->gen)
            pyl_error(vm, EXC_RUNTIME, "dictionary changed size during iteration");
        while (it->pos < (int64_t)d->esize) {
            Entry &e = d->entries[it->pos++];
            if (e.k != VAL_UNDEF) {
                *out = e.k;
                return true;
            }
        }
        return false;
    }
    case T_DICTVIEW: { // 视图迭代（keys/values/items）；src 即视图对象
        DictView *v = (DictView *)v_ptr(it->src);
        Dict *d = v->d;
        if (d->gen != it->gen)
            pyl_error(vm, EXC_RUNTIME, "dictionary changed size during iteration");
        while (it->pos < (int64_t)d->esize) {
            Entry e = d->entries[it->pos++];
            if (e.k == VAL_UNDEF)
                continue;
            if (v->kind == 0) {
                *out = e.k;
            } else if (v->kind == 1) {
                *out = e.v;
            } else {
                Tuple *t = pyl_new_tuple_n(vm, 2);
                t->items[0] = e.k;
                t->items[1] = e.v;
                t->len = 2;
                if (gc_fill_barrier_needed(vm, (GCObject *)t)) {
                    gc_barrier_chunk(vm, (GCObject *)t, 0, e.k);
                    gc_barrier_chunk(vm, (GCObject *)t, 0, e.v);
                }
                *out = v_ptrv(t);
            }
            return true;
        }
        return false;
    }
    case T_RANGE: {
        Range *r = (Range *)o;
        uint64_t cnt = range_count(r);
        if ((uint64_t)it->pos >= cnt)
            return false;
        // pos*step 的中间积可越 int64（元素本身仍在 [start, stop) 内）——同 pyl_getitem 的 T_RANGE 走 __int128
        *out = pyl_int(vm, (int64_t)((__int128)r->start + (__int128)it->pos * (__int128)r->step));
        it->pos += 1;
        return true;
    }
    case T_ARRAY: {
        Array *a = (Array *)o;
        if (it->pos >= (int64_t)a->size)
            return false;
        *out = arr_get_elem(vm, a, (uint32_t)it->pos);
        it->pos += 1;
        return true;
    }
    case T_DEQUE: {
        Deque *dq = (Deque *)o;
        if (!dq->items || it->pos >= (int64_t)dq->size)
            return false;
        *out = dq->items[(dq->head + (uint32_t)it->pos) & (dq->cap - 1)];
        it->pos++;
        return true;
    }
    default:
        return false;
    }
}

bool pyl_iter_fast_builtin(Value iter) {
    if (!v_is_ptr(iter) || v_ptr(iter)->tt != T_ITER)
        return false;
    Iter *it = (Iter *)v_ptr(iter);
    if (!v_is_ptr(it->src))
        return false;
    switch (v_ptr(it->src)->tt) {
    case T_LIST:
    case T_TUPLE:
    case T_STR:
    case T_BYTES:
    case T_BYTEARRAY:
    case T_RANGE:
        return true;
    default:
        return false;
    }
}
int pyl_iter_fast_step(VM &vm, Value iter, Value *out) {
    Iter *it = (Iter *)v_ptr(iter);
    return iter_builtin_next(vm, it, out) ? 1 : 0;
}

enum class IterNextStatus : uint8_t { Got, Exhausted, Error };
// 无二次 throw 内核：协程/实例 __next__ 的 Python 异常返回 Error 状态（不在此抛），由公开
// pyl_iternext 边界统一转抛一次；其它分支（原生迭代器/插件钩子等）既有抛出行为原样传播。
static IterNextStatus iternext_status(VM &vm, Value iter, Value *out, Value *exc_out) {
    PYL_APICHECK_VALUE(vm, iter, "pyl_iternext.iter");
    if (!v_is_ptr(iter))
        pyl_error(vm, EXC_TYPE, "'%s' object is not an iterator", pyl_type_name(vm, iter));
    GCObject *o = v_ptr(iter);
    if (o->tt == T_ITER)
        return iter_builtin_next(vm, (Iter *)o, out) ? IterNextStatus::Got : IterNextStatus::Exhausted;
    if (o->tt == T_NATITER) {
        // natiter_next 入口自建 RootScope 钉住 self（本函数返回前不再触碰 iter/本地裸指针）
        return natiter_next(vm, iter, out) ? IterNextStatus::Got : IterNextStatus::Exhausted;
    }
    if (o->tt == T_STRINGIO || o->tt == T_BYTESIO) {
        Value line;
        if (pyl_io_next_line(vm, iter, &line)) {
            *out = line;
            return IterNextStatus::Got;
        }
        return IterNextStatus::Exhausted;
    }
    if (o->tt == T_FILE) {
        Value line = file_readline_value(vm, (File *)o); // 按模式版——binary 产 bytes、enc 解码
        if (line == VAL_UNDEF)
            return IterNextStatus::Exhausted;
        *out = line;
        return IterNextStatus::Got;
    }
    if (o->tt == T_COROUTINE) {
        // 本分支不设 Root<Value>：resume 期间协程即 vm.co——gc_mark_roots 的运行链显式根保活
        Coroutine *co = (Coroutine *)o;
        if (co->status == CO_DEAD)
            return IterNextStatus::Exhausted;
        bool errored = false;
        Value r = pyl_resume(vm, co, VAL_NONE, &errored);
        if (errored) {
            if (exc_is(vm, r, EXC_STOPITER))
                return IterNextStatus::Exhausted; // StopIteration → 耗尽
            *exc_out = r;
            return IterNextStatus::Error;
        }
        if (co->status == CO_DEAD)
            return IterNextStatus::Exhausted; // 正常 return → 耗尽
        *out = r;
        return IterNextStatus::Got;
    }
    if (o->tt == T_PLUGIN) { // v5：next 钩子——1=产出，0=耗尽；错误经 raise_exception 抛出
        PluginObj *po = (PluginObj *)o;
        const pyl_obj_hooks *hk = po->hooks;
        if (!hk || !PYL_OBJ_HAS(hk, next) || !hk->next)
            pyl_error(vm, EXC_TYPE, "'%s' object is not an iterator", pyl_type_name(vm, iter));
        Value outv = VAL_NONE;
        int rc = pyl_ext_hook_next(vm, po, &outv);
        if (rc == 0)
            return IterNextStatus::Exhausted;
        *out = outv;
        return IterNextStatus::Got;
    }
    if (o->tt == T_INSTANCE) {
        Instance *in = (Instance *)o;
        Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_NEXT));
        if (f == VAL_UNDEF)
            pyl_error(vm, EXC_TYPE, "'%s' object is not an iterator", pyl_type_name(vm, iter));
        // 传不钉：iter 只作为实参传给 pyl_pcall（入口先压栈成根），之后不再解引用——iter 仅存调用方 C 局部同样成立
        Value r;
        int rc = pyl_pcall(vm, f, &iter, 1, &r);
        if (rc == 0) {
            *out = r;
            return IterNextStatus::Got;
        }
        if (exc_is(vm, r, EXC_STOPITER))
            return IterNextStatus::Exhausted;
        *exc_out = r;
        return IterNextStatus::Error;
    }
    if (o->tt == T_STR || o->tt == T_LIST || o->tt == T_TUPLE || o->tt == T_DICT || o->tt == T_RANGE) {
        // 可迭代对象本身重复迭代：每次从头（宽松；for 循环已由 GETITER 包裹）
        Iter tmp;
        tmp.h.tt = T_ITER;
        tmp.src = iter;
        tmp.pos = 0;
        tmp.gen = (o->tt == T_DICT) ? ((Dict *)o)->gen : 0;
        return iter_builtin_next(vm, &tmp, out) ? IterNextStatus::Got : IterNextStatus::Exhausted;
    }
    pyl_error(vm, EXC_TYPE, "'%s' object is not an iterator", pyl_type_name(vm, iter));
}

bool pyl_iternext(VM &vm, Value iter, Value *out) {
    Value exc = VAL_NONE;
    IterNextStatus st = iternext_status(vm, iter, out, &exc);
    if (st == IterNextStatus::Got)
        return true;
    if (st == IterNextStatus::Exhausted)
        return false;
    pyl_throw(vm, exc); // 边界仅一次 throw
}

bool exc_is(VM &vm, Value exc, ExcKind kind) {
    Type *t = vm.exc_types[kind];
    if (!t || !v_is_ptr(exc) || v_ptr(exc)->tt != T_INSTANCE)
        return false;
    Instance *in = (Instance *)v_ptr(exc);
    for (uint32_t i = 0; i < in->type->nmro; i++)
        if (in->type->mro[i] == t)
            return true;
    return false;
}

// ============ B 轨 dst 重载：算毕经恒稳 ci 写回 ============
// 核心体（__eq__/__ne__/__lt__/__bool__/__len__/__contains__/property/__getitem__/ __iter__/__next__
// 等用户代码重入可搬栈）零改动；重载体单点写回覆盖一切窗口
bool pyl_eq(VM &vm, Value a, Value b, uint32_t dst) {
    bool r = pyl_eq(vm, a, b);
    PYL_WB(vm, dst, r ? VAL_TRUE : VAL_FALSE);
    return r;
}
bool pyl_ne(VM &vm, Value a, Value b, uint32_t dst) {
    bool r = pyl_ne(vm, a, b);
    PYL_WB(vm, dst, r ? VAL_TRUE : VAL_FALSE);
    return r;
}
int pyl_cmp(VM &vm, Value a, Value b, uint32_t dst, uint8_t cmpop) {
    // 集合偏序（CPython set_richcompare）：< / <= / > / >= = 真子集 / 子集 / 真超集 / 超集。
    {
        Value x = payload_for_order(vm, a, true), y = payload_for_order(vm, b, true);
        if (v_is_ptr(x) && v_is_ptr(y) && v_ptr(x)->tt == T_SET && v_ptr(y)->tt == T_SET) {
            Root<Value> lpx(RootLocalTag{}, vm, x), lpy(RootLocalTag{}, vm, y);
            bool sub = pyl_set_subset(vm, x, y), sup = pyl_set_subset(vm, y, x);
            bool t = cmpop == 0 ? sub && !sup : cmpop == 1 ? sub : cmpop == 2 ? sup && !sub : sup;
            PYL_WB(vm, dst, t ? VAL_TRUE : VAL_FALSE);
            return t ? 1 : 0;
        }
    }
    int c = pyl_cmp(vm, a, b, cmpop); // 不可比较抛错时不写（与 OP 旧行为一致：异常直通）
    bool t = cmpop == 0 ? c < 0 : cmpop == 1 ? (c <= 0 && c != 2) : cmpop == 2 ? (c > 0 && c != 2) : (c >= 0 && c != 2);
    PYL_WB(vm, dst, t ? VAL_TRUE : VAL_FALSE);
    return c;
}
bool pyl_contains(VM &vm, Value item, Value container, uint32_t dst) {
    bool r = pyl_contains(vm, item, container);
    PYL_WB(vm, dst, r ? VAL_TRUE : VAL_FALSE);
    return r;
}
bool pyl_truthy(VM &vm, Value v, uint32_t dst, bool invert) {
    bool t = pyl_truthy(vm, v);
    PYL_WB(vm, dst, (t != invert) ? VAL_TRUE : VAL_FALSE);
    return t;
}
uint64_t pyl_len(VM &vm, Value v, uint32_t dst) {
    uint64_t n = pyl_len(vm, v);
    PYL_WB(vm, dst, pyl_len_val(vm, n)); // len 结果物化后写回（超 i64 域的 range 升 bigint）
    return n;
}
Value pyl_getattr(VM &vm, Value obj, Str *name, uint32_t dst) {
    Value r = pyl_getattr(vm, obj, name);
    PYL_WB(vm, dst, r);
    return r;
}
Value pyl_getitem(VM &vm, Value obj, Value key, uint32_t dst) {
    Value r = pyl_getitem(vm, obj, key);
    PYL_WB(vm, dst, r);
    return r;
}
bool pyl_trygetattr(VM &vm, Value obj, Str *name, Value *out, uint32_t dst) {
    bool ok = pyl_trygetattr(vm, obj, name, out);
    PYL_WB(vm, dst, ok ? *out : VAL_NONE); // 全吞语义：缺失写 None（??. 契约）
    return ok;
}
bool pyl_trygetitem(VM &vm, Value obj, Value key, Value *out, uint32_t dst) {
    bool ok = pyl_trygetitem(vm, obj, key, out);
    PYL_WB(vm, dst, ok ? *out : VAL_NONE);
    return ok;
}
Value pyl_getiter(VM &vm, Value v, uint32_t dst) {
    Value r = pyl_getiter(vm, v);
    PYL_WB(vm, dst, r);
    return r;
}
bool pyl_iternext(VM &vm, Value iter, Value *out, uint32_t dst) {
    bool ok = pyl_iternext(vm, iter, out);
    if (ok)
        PYL_WB(vm, dst, *out); // 耗尽不写（OP 沿用 JMP exit 路径）
    return ok;
}

} // namespace pyl

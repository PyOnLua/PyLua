// rt_builtins.cpp — 核心内置函数、惰性原生迭代器、反射与文件构造

#include "runtime_internal.h"

namespace pyl {

// ---------------- 内置函数 ----
static Value n_print(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    // sep/end 经根槽持有：每轮 __str__ 可重入搬迁，写入前必须按根槽重取
    Root<Str> rsep(vm, pyl_str_new(vm, " ", 1, true));
    Root<Str> rend(vm, pyl_str_new(vm, "\n", 1, true));
    FILE *out = vm.out;
    File *outf = nullptr;
    Root<Value> poutf(vm, VAL_NONE); // 跨 pyl_strvalue(__str__) 保活 outf
    // H-11：多次 kw 查询前钉住字典并在每次查询时从根槽重取（generic 键 __hash__/__eq__ 可重入搬迁）。
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    bool flush = false;
    if (KW()) {
        Value v;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "sep"), &v)) {
            if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
                rsep.rebind((Str *)v_ptr(v));
            } else if (!v_is_none(v)) {
                pyl_error(vm, EXC_TYPE, "sep must be None or a string, not %s", pyl_type_name(vm, v));
            }
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "end"), &v)) {
            if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
                rend.rebind((Str *)v_ptr(v));
            } else if (!v_is_none(v)) {
                pyl_error(vm, EXC_TYPE, "end must be None or a string, not %s", pyl_type_name(vm, v));
            }
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "file"), &v)) {
            if (v_is_ptr(v) && v_ptr(v)->tt == T_FILE) {
                outf = (File *)v_ptr(v);
                poutf.rebind(v);
                if (outf->closed || !(out = file_stream(vm, outf)))
                    pyl_error(vm, EXC_VALUE, "I/O operation on closed file");
                if (!outf->writable)
                    pyl_error(vm, EXC_IO, "not writable");
            } else if (!v_is_none(v))
                pyl_error(vm, EXC_TYPE, "file must be a file object");
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "flush"), &v))
            flush = pyl_truthy(vm, v);
        for (uint32_t i = 0; i < KW()->esize; i++) {
            Value kk;
            {
                NoGCGuard ng(vm);
                Dict *kwc = KW().raw(ng);
                kk = kwc->entries[i].k;
            }
            if (kk == VAL_UNDEF)
                continue;
            if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "keywords must be strings");
            Str *kn = (Str *)v_ptr(kk);
            if (!(str_eq(kn, pyl_str_c(vm, "sep")) || str_eq(kn, pyl_str_c(vm, "end")) ||
                  str_eq(kn, pyl_str_c(vm, "file")) || str_eq(kn, pyl_str_c(vm, "flush"))))
                pyl_error(vm, EXC_TYPE, "print() got an unexpected keyword argument '%s'", kn->data);
        }
    }
    auto put = [&](Str *s) { // enc==null（含 sys 流）快路径与旧行为逐字节一致
        if (v_is_ptr(poutf.get())) { // __str__ 可搬迁/关闭文件：按根槽重取当前 outf
            outf = (File *)v_ptr(poutf.get());
            // 下面的 pyl_strvalue 会跑用户 __str__：其间文件可能被 close——缓存的 out 已被 fclose 释放，继续写就是 UAF。
            if (outf->closed || !(out = file_stream(vm, outf)))
                pyl_error(vm, EXC_VALUE, "I/O operation on closed file");
        }
        Str *enc = outf ? file_text_encoding(vm, outf, out) : nullptr;
        if (!enc) { // 默认 stdout（未显式传 file=）也按 Win 控制台代码页编码
            const char *cn = pyl_console_stream_encoding(out);
            if (cn)
                enc = pyl_str_c(vm, cn);
        }
        if (enc) {
            Bytes *b = pyl_codec_encode(vm, s, enc, outf ? outf->errs : nullptr);
            fwrite(b->data, 1, b->len, out);
        } else {
            fwrite(s->data, 1, s->len, out);
        }
    };
    for (int i = 0; i < nargs; i++) { // nogc: 每轮一个实参（个数为界），strvalue 产物随即写入缓冲
        if (i)
            put((Str *)v_ptr(rsep.value())); // 上一轮 __str__ 可重入搬迁：按根槽重取
        Str *s = pyl_strvalue(vm, ARG(i));
        put(s);
    }
    put((Str *)v_ptr(rend.value()));
    if (flush)
        fflush(out);
    return VAL_NONE;
}

static Value n_len(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    // 长度是 uint64（range 可到 2^64）：超过 i64 域升 bigint，不再强转成负数
    return pyl_len_val(vm, pyl_len(vm, ARG(0)));
}

// 元类判定（声明见 pyl.h）：MRO 里含 type 即是。type 自身除外——调用它走内建构造入口
bool type_is_meta(VM &vm, Type *t) {
    Type *tp = vm.prim_types[PK_TYPE];
    if (!tp || !t || t == tp)
        return false;
    for (uint32_t i = 0; i < t->nmro; i++)
        if (t->mro[i] == tp)
            return true;
    return false;
}

// 类作为基类时带来的内建布局：已带载荷的脚本类照搬；内建类型取其种类；其余 0xFF（布局冲突判定用）
uint8_t type_layout_base(VM &vm, Type *t) {
    (void)vm;
    if (!t)
        return 0xFF;
    if (t->payload_kind != 0xFF)
        return t->payload_kind;
    return t->prim_kind != 0xFF ? t->prim_kind : 0xFF;
}

// 类作为基类时贡献的内建载荷种类：已带载荷的脚本类照搬
uint8_t type_payload_base(VM &vm, Type *t) {
    if (!t)
        return 0xFF;
    if (t->payload_kind != 0xFF)
        return t->payload_kind;
    switch (t->prim_kind) {
    case PK_DICT:
    case PK_LIST:
    case PK_TUPLE:
    case PK_DEFAULTDICT:
        return t->prim_kind;
    case PK_SET:
        return t == vm.frozenset_type ? 0xFF : PK_SET;
    case PK_STR:
    case PK_BYTES:
    case PK_BYTEARRAY:
    case PK_INT:
    case PK_FLOAT:
        // 标量内建子类：实例 = T_INSTANCE + 载荷（base 值），与容器子类同路线
        return t->prim_kind;
    case PK_PROPERTY:
    case PK_CLASSMETHOD:
    case PK_STATICMETHOD:
        // 描述符三件套：子类实例载荷 Wrapper（真类型化轮——分派点经 pyl_is_descr_obj 归一）
        return t->prim_kind;
    default:
        return 0xFF;
    }
}

Value pyl_type_of(VM &vm, Value v) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_TYPE) {
        Type *t = (Type *)v_ptr(v);
        return v_ptrv(t->meta ? t->meta : vm.prim_types[PK_TYPE]); // 类的类型 = 它的元类
    }
    if (v_is_ptr(v) && v_ptr(v)->tt == T_SET && ((Set *)v_ptr(v))->frozen)
        return v_ptrv(vm.frozenset_type);
    if (v_is_ptr(v) && v_ptr(v)->tt == T_PLUGIN) { // v5：插件对象 = 其 hooks 对应的类型
        PluginObj *po = (PluginObj *)v_ptr(v);
        if (po->type)
            return v_ptrv(po->type);
    }
    PrimKind k = pyl_prim_kind(vm, v);
    if (k == PK_NONE && v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE)
        return v_ptrv(((Instance *)v_ptr(v))->type);
    return v_ptrv(vm.prim_types[k]);
}
// type(name, bases, dict) 三参动态建类（CPython metaclass 通路）
// n_create_class declared via rt_reg_class
Value pyl_create_class_call(VM &vm, uint32_t args_base, int nargs,
                            Handle<Dict> kw) { // 可重入（__mro_entries__/__init_subclass__ 跑脚本）
    return n_create_class(vm, args_base, nargs, kw);
}
Value pyl_create_class_as(VM &vm, Value meta, uint32_t args_base, int nargs, Handle<Dict> kw); // 定义在下方

static Value n_repr(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    return v_ptrv(pyl_repr(vm, ARG(0)));
}
// "str" 不再注册 native

static bool is_subtype_of(VM &vm, Type *t, Type *base) {
    for (uint32_t i = 0; i < t->nmro; i++)
        if (t->mro[i] == base)
            return true;
    return false;
}

bool isinstance_impl(VM &vm, Value obj, Value cls) {
    Type *t = nullptr;
    // 类对象：它是其元类的实例——按**元类的** MRO 判定（isinstance(C, M)、isinstance(C, type) 为真；与 issubclass
    // 不对称：issubclass(C, M) 为假，那里沿 C 自己的 MRO）
    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_TYPE) {
        Type *c = (Type *)v_ptr(obj);
        t = c->meta ? c->meta : vm.prim_types[PK_TYPE];
    } else if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE)
        t = ((Instance *)v_ptr(obj))->type;
    else if (v_is_ptr(obj) && v_ptr(obj)->tt == T_PLUGIN && ((PluginObj *)v_ptr(obj))->type)
        t = ((PluginObj *)v_ptr(obj))->type; // v5：插件对象按其 hooks 类型判定
    else if (v_is_ptr(obj) && v_ptr(obj)->tt == T_SET && ((Set *)v_ptr(obj))->frozen)
        t = vm.frozenset_type; // frozenset 不是 set 的实例（与 CPython 一致）
    else
        t = vm.prim_types[pyl_prim_kind(vm, obj)];
    if (!t)
        return false;
    if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE)
        return is_subtype_of(vm, t, (Type *)v_ptr(cls));
    return false;
}

// 元类的 __instancecheck__ / __subclasscheck__（CPython 同型：钩子定义在"第二个实参的元类"上，以 (cls, x) 调用——cls
// 是被检查的类）。只在 isinstance/issubclass 内建入口触发；isinstance_impl 的内部调用者（except
// 匹配等）不走钩子——那里跑用户代码会破坏异常处理语义。返回 VAL_UNDEF =
// 元类未覆盖该钩子，调用方回落到默认判定。实参在调用帧的栈上（已是根）；钩子函数取自类字典、到手即作被调者压栈，其间无
// GC 点
static Value meta_check_hook(VM &vm, Type *cls, const char *hook, Value x) {
    Type *meta = cls->meta ? cls->meta : vm.prim_types[PK_TYPE];
    if (meta == vm.prim_types[PK_TYPE])
        return VAL_UNDEF; // 最常见：元类就是 type，没有覆盖
    // 沿元类 MRO 取第一个定义。type 自己的默认实现是原生函数——命中脚本函数才算元类覆盖了钩子
    Value f = type_find_attr(vm, meta, pyl_str_c(vm, hook));
    if (!(v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION))
        return VAL_UNDEF;
    Value hargs[2] = {v_ptrv(cls), x};
    Value r = pyl_call(vm, f, hargs, 2);
    // CPython：钩子返回 NotImplemented 不回落默认判定，而是报这个错（两个钩子都是）
    if (v_is_notimpl(vm, r))
        pyl_error(vm, EXC_TYPE, "NotImplemented should not be used in a boolean context");
    return r;
}

// 第二实参是否并集实例（types.UnionType 的实例——只能经 `|` 产生，存在即意味着 types 模块已加载；只查
// sys.modules，不做导入副作用）
static bool is_union_value(VM &vm, Value v) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE))
        return false;
    if (!vm.modules)
        return false;
    Value tmv;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "types"), &tmv) ||
        !(v_is_ptr(tmv) && v_ptr(tmv)->tt == T_MODULE) || !((Module *)v_ptr(tmv))->globals)
        return false;
    Value ut;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, ((Module *)v_ptr(tmv))->globals), pyl_str_c(vm, "UnionType"), &ut))
        return false;
    return v_is_ptr(ut) && v_ptr(ut) == (GCObject *)((Instance *)v_ptr(v))->type;
}

// isinstance/issubclass 统一递归判定（CPython type_isinstance_base / type_issubclass_base 同型）
bool cls_check_rec(VM &vm, Value x, Value cls, bool sub_mode, int depth) {
    if (depth > 20) // CPython 深层嵌套元组走 RecursionError；20 层远超真实用法
        pyl_error(vm, EXC_RUNTIME, "maximum recursion depth exceeded");
    // 快路径：第二参是类且元类就是 type（无自定义 __instancecheck__/__subclasscheck__ 钩子）。
    // 纯 MRO/类型判定不触发 GC/用户代码，无需挂根（避免每次 isinstance 的 Root push/pop）。
    if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE) {
        Type *c = (Type *)v_ptr(cls);
        Type *meta = c->meta ? c->meta : vm.prim_types[PK_TYPE];
        if (meta == vm.prim_types[PK_TYPE]) {
            if (sub_mode)
                return v_is_ptr(x) && v_ptr(x)->tt == T_TYPE && is_subtype_of(vm, (Type *)v_ptr(x), c);
            // 常见内建精确类型快判（子类实例是 T_INSTANCE/T_PLUGIN 等，不会误命中；bool→int 走 MRO 慢路仍为真）
            uint8_t cpk = c->prim_kind;
            if (cpk != 0xFF) {
                if (!v_is_ptr(x)) {
                    if ((cpk == PK_INT && v_is_int(x)) || (cpk == PK_FLOAT && v_is_double(x)) ||
                        (cpk == PK_NONE && v_is_none(x)) || (cpk == PK_BOOL && v_is_bool(x)))
                        return true;
                } else {
                    switch (v_ptr(x)->tt) {
                    case T_STR:
                        if (cpk == PK_STR)
                            return true;
                        break;
                    case T_LIST:
                        if (cpk == PK_LIST)
                            return true;
                        break;
                    case T_DICT:
                        if (cpk == PK_DICT)
                            return true;
                        break;
                    case T_TUPLE:
                        if (cpk == PK_TUPLE)
                            return true;
                        break;
                    case T_RANGE:
                        if (cpk == PK_RANGE)
                            return true;
                        break;
                    case T_BYTES:
                        if (cpk == PK_BYTES)
                            return true;
                        break;
                    case T_BYTEARRAY:
                        if (cpk == PK_BYTEARRAY)
                            return true;
                        break;
                    case T_INT64:
                    case T_BIGINT:
                        if (cpk == PK_INT)
                            return true;
                        break;
                    case T_TYPE:
                        if (cpk == PK_TYPE)
                            return true;
                        break;
                    default:
                        break;
                    }
                }
            }
            return isinstance_impl(vm, x, cls);
        }
    }
    Root<Value> lpx(RootLocalTag{}, vm, x);
    if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TUPLE) {
        Root<Value> pg(vm, cls);
        for (uint32_t i = 0;; i++) {
            Tuple *tp = (Tuple *)v_ptr(pg.get());
            if (i >= tp->len)
                break;
            if (cls_check_rec(vm, x, tp->items[i], sub_mode, depth + 1))
                return true;
        }
        return false;
    }
    if (is_union_value(vm, cls)) {
        Root<Value> pg(vm, cls);
        Value av;
        if (pyl_trygetattr(vm, cls, pyl_str_c(vm, "__args__"), &av) && v_is_ptr(av) && v_ptr(av)->tt == T_TUPLE) {
            Root<Value> pa(vm, av);
            for (uint32_t i = 0;; i++) {
                Tuple *tp = (Tuple *)v_ptr(pa.get());
                if (i >= tp->len)
                    break;
                if (cls_check_rec(vm, x, tp->items[i], sub_mode, depth + 1))
                    return true;
            }
        }
        return false;
    }
    if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE) {
        if (Value h = meta_check_hook(vm, (Type *)v_ptr(cls), sub_mode ? "__subclasscheck__" : "__instancecheck__", x);
            h != VAL_UNDEF)
            return pyl_truthy(vm, h);
        return sub_mode ? is_subtype_of(vm, (Type *)v_ptr(x), (Type *)v_ptr(cls)) : isinstance_impl(vm, x, cls);
    }
    // 非类实参：其类上的钩子（CPython 对非类第二参查 type(cls).__instancecheck__）
    Value f = type_find_attr(vm, (Type *)v_ptr(pyl_type_of(vm, cls)),
                             pyl_str_c(vm, sub_mode ? "__subclasscheck__" : "__instancecheck__"));
    if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
        Value hargs[2] = {cls, x};
        Value r = pyl_call(vm, f, hargs, 2);
        if (v_is_notimpl(vm, r))
            pyl_error(vm, EXC_TYPE, "NotImplemented should not be used in a boolean context");
        return pyl_truthy(vm, r);
    }
    pyl_error(vm, EXC_TYPE,
              sub_mode ? "issubclass() arg 2 must be a class, a tuple of classes, or a union"
                       : "isinstance() arg 2 must be a type, a tuple of types, or a union");
}

// 内部调用者（except 匹配等）直接用 isinstance_impl，保持"第二参不是类 → false"的宽松语义
static Value n_isinstance(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    return cls_check_rec(vm, ARG(0), ARG(1), false, 0) ? VAL_TRUE : VAL_FALSE;
}

// ---- A2 六内建：map/filter（急切列表口径，与 zip/enumerate 一致）、pow（三参模幂）、hex/oct/bin（i64 与 bigint 统一经
// bi_to_base_str）

// ScratchMem & SCRATCH_MAX_N defined in runtime_internal.h

Value nat_make(VM &vm, uint8_t kind, uint8_t strict, Value fn, Value sentinel, int32_t n, const Value *its,
               int64_t aux = 0); // 定义在 rt_iter_builtins.cpp

static Value n_map(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "map() must have at least two arguments.");
    int nits = nargs - 1;
    if (nits > SCRATCH_MAX_N)
        pyl_error(vm, EXC_TYPE, "map() too many iterables");
    ScratchMem isc;
    // 迭代器数组 + 对应根槽并存：后位 __iter__ 可能搬迁已建迭代器（T_ITER 可搬），
    // 裸 Value 数组不会被 GC 写回，必须在 nat_make 前按根槽重取。
    const size_t nit = (size_t)nits;
    void *mem = isc.get(vm, nit * sizeof(Value) + nit * sizeof(uint32_t));
    Value *iters = (Value *)mem;
    uint32_t *slots = (uint32_t *)((char *)mem + nit * sizeof(Value));
    RootScope s(vm); // 迭代器（变长）由作用域回收；构造 NatIter 前最后一个分配是 gc_alloc
    // 逐个入作用域：getiter 可跑用户 __iter__——后位迭代器创建窗会收走前位 fresh 迭代器
    for (int i = 0; i < nits; i++) {
        iters[i] = pyl_getiter(vm, ARG(i + 1));
        slots[i] = s.slot(iters[i]).idx;
    }
    for (int i = 0; i < nits; i++)
        iters[i] = s.get(RootScope::Slot{slots[i]}); // 重取搬迁后地址
    Value r = nat_make(vm, 1, 0, ARG(0), VAL_NONE, nits, iters);
    isc.release(vm);
    return r;
}

static Value n_filter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "filter expected 2 arguments, got %d", nargs);
    RootScope s(vm);
    Value it = pyl_getiter(vm, ARG(1));
    s.pin(it); // getiter 可跑用户 __iter__——建 NatIter 前先挂根
    // pred 在 getiter 之后重取（同 n_sum）：__iter__ 可搬迁 ARG(0) 的旧拷贝。
    return nat_make(vm, 2, 0, ARG(0), VAL_NONE, 1, &it);
}

static Value n_pow(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    if (nargs < 3)
        return pyl_arith(vm, OP_POW, ARG(0), ARG(1));
    // 三参模幂 pow(x, y, mod)：CPython 语义（y ≥ 0；结果符号随 mod，Python % 约定）
    int64_t xi, yi, mi;
    bool all_i64 = v_as_int64(vm, ARG(0), &xi) && v_as_int64(vm, ARG(1), &yi) && v_as_int64(vm, ARG(2), &mi);
    if (all_i64 && xi >= 0) {
        if (mi == 0)
            pyl_error(vm, EXC_VALUE, "pow() 3rd argument cannot be 0");
        if (yi < 0)
            pyl_error(vm, EXC_VALUE, "pow() 2nd argument cannot be negative when 3rd argument specified");
        uint64_t m = mi < 0 ? (uint64_t)(-(mi + 1)) + 1 : (uint64_t)mi; // |mi| 防溢出取法
        uint64_t b = (uint64_t)xi % m;
        uint64_t r = 1 % m; // m==1 → 0
        while (yi > 0) {
            if (yi & 1)
                r = (uint64_t)((unsigned __int128)r * b % m);
            b = (uint64_t)((unsigned __int128)b * b % m);
            yi >>= 1;
        }
        if (mi < 0 && r != 0)
            return pyl_int(vm, (int64_t)r + mi); // 结果落
        return pyl_int(vm, (int64_t)r);
    }
    // bigint 路径：平方-取模循环（x/mod 任意大；指数须可落非负 i64）。负底数的小整数也走这里
    if (!v_is_bigint(ARG(0)) && !v_is_bigint(ARG(2)) && !(all_i64 && xi < 0))
        pyl_error(vm, EXC_TYPE, "pow() arguments must be integers");
    int64_t yb;
    if (!v_as_int64(vm, ARG(1), &yb) || yb < 0)
        pyl_error(vm, EXC_VALUE, "pow() 2nd argument must be a non-negative int (bigint exponent unsupported)");
    BigInt *mod = bi_of_value(vm, ARG(2)); // 借用指针（ARG 栈上生根）
    if (mod->len == 0)
        pyl_error(vm, EXC_VALUE, "pow() 3rd argument cannot be 0"); // len==0 即零值
    BigInt *r = bi_from_i64(vm, 1);
    BigInt *bv = bi_of_value(vm, ARG(0));
    // 循环体内只有 big_arith/bi_of_value（不重入）——没有 GC 点，中间值无需 pin
    while (yb > 0) { // nogc: 纯 BigInt 算术无重入 GC 点
        if (yb & 1) {
            BigInt *prod = bi_of_value(vm, big_arith(vm, OP_MUL, r, bv));
            r = bi_of_value(vm, big_arith(vm, OP_MOD, prod, mod));
        }
        if (yb > 1) {
            BigInt *sq = bi_of_value(vm, big_arith(vm, OP_MUL, bv, bv));
            bv = bi_of_value(vm, big_arith(vm, OP_MOD, sq, mod));
        }
        yb >>= 1;
    }
    // 出口统一取模并规范化：指数为 0 时循环不执行
    BigInt *res = bi_of_value(vm, big_arith(vm, OP_MOD, r, mod));
    return bi_canonical(vm, res);
}

// hex/oct/bin：数字串经 bi_to_base_str（含负号），前插 0x/0o/0b（CPython 同形）
static Str *base_prefixed(VM &vm, Str *digits, const char *pfx) {
    bool neg = digits->len > 0 && digits->data[0] == '-';
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb); // 异常长跳自动反注册并释放缓冲（M14）
    if (neg)
        sb.putc1(vm, '-');
    sb.put(vm, pfx, 2);
    sb.put(vm, digits->data + (neg ? 1 : 0), digits->len - (neg ? 1 : 0));
    return sb.finish(vm, false);
}
static Value n_base_conv(VM &vm, Value v, int base, const char *pfx) {
    int64_t i;
    if (!v_is_bigint(v) && !v_as_int64(vm, v, &i)) { // __index__ 钩子（CPython 同：hex/bin/oct 收 __index__）
        if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
            Instance *in = (Instance *)v_ptr(v);
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_INDEX));
            if (f != VAL_UNDEF) {
                Value self = v;
                v = pyl_call(vm, f, &self, 1);
            }
        }
        if (!v_is_bigint(v) && !v_as_int64(vm, v, &i))
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, v));
    }
    return v_ptrv(base_prefixed(vm, bi_to_base_str(vm, bi_of_value(vm, v), base), pfx));
}
static Value n_hex(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    return n_base_conv(vm, ARG(0), 16, "0x");
}
static Value n_oct(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    return n_base_conv(vm, ARG(0), 8, "0o");
}
static Value n_bin(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    return n_base_conv(vm, ARG(0), 2, "0b");
}

static Value n_hash(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    return pyl_int(vm, (int64_t)pyl_hash(vm, ARG(0)));
}
static Value n_id(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    if (v_is_ptr(ARG(0)))
        return pyl_int(vm, (int64_t)gc_obj_uid(vm, v_ptr(ARG(0)))); // 惰性稳定身份号（跨搬迁不变）
    return pyl_int(vm, (int64_t)ARG(0));
}
static Value n_format(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "format() takes at most 2 arguments (%d given)", nargs);
    Str *spec = nullptr;
    if (nargs >= 2) {
        if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "format() argument 2 must be str, not %s", pyl_type_name(vm, ARG(1)));
        spec = (Str *)v_ptr(ARG(1));
    } else {
        spec = pyl_str_new(vm, "", 0, false);
    }
    return v_ptrv(format_value(vm, ARG(0), spec));
}
// slice 不再注册 native：类型对象暴露到 builtins，构造移 prim_type_call PK_SLICE（range/type 同病理同修）


Value n_iter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value n_next(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value n_callable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value n_sorted(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_reversed(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value n_enumerate(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_min(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_max(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_sum(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_any(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value n_all(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value n_zip(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_super(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);

Value n_globals(VM &vm, uint32_t, int nargs, Handle<Dict>);
Value n_locals(VM &vm, uint32_t, int nargs, Handle<Dict>);
Value n_vars(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value n_dir(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value n_ascii(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value n_assert(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value n_compile(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value n_eval(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value n_exec(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value n_breakpoint(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);

// ---------------- open / 文件构造 ----
// open(path, mode='r')：mode 支持 r/w/a + 可选 b/+（'x' 暂不支持）
static Value n_open(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    NARGC(nargs, 1);
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "open() expects file path str");
    Str *path = (Str *)v_ptr(ARG(0));
    // 内嵌 NUL 会被宽/narrow 路径静默截断（打开的是前缀文件）——拒绝（审计-11 H15）
    if (memchr(path->data, '\0', path->len))
        pyl_error(vm, EXC_VALUE, "open(): embedded null character in path");
    char mode_c[8] = "r";
    Value enc_v = VAL_NONE, errs_v = VAL_NONE;
    Root<Value> lpe(RootLocalTag{}, vm, enc_v), lpr(RootLocalTag{}, vm, errs_v); // kw 重入期间保活编码/错误名串
    Value mode_v = v_ptrv(pyl_str_c(vm, "r"));
    Root<Value> lpm(RootLocalTag{}, vm, mode_v);
    bool have_mode = nargs >= 2;
    Value modev = nargs >= 2 ? ARG(1) : VAL_NONE;
    Root<Value> lpmodev(RootLocalTag{}, vm, modev); // kw 查询可重入搬迁：位置/关键字 mode 随 Root<Value> 更新（H24）
    if (KW()) {
        Value mkv = VAL_UNDEF;
        Root<Value> lpmkv(RootLocalTag{}, vm, mkv);
        Str *mkey = pyl_str_c(vm, "mode");
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), mkey, &mkv)) {
            if (have_mode)
                pyl_error(vm, EXC_TYPE, "open() got multiple values for argument 'mode'");
            modev = mkv;
            have_mode = true;
        }
    }
    if (have_mode) {
        if (!(v_is_ptr(modev) && v_ptr(modev)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "open() mode must be str");
        Str *m = (Str *)v_ptr(modev);
        mode_v = modev;
        int has_r = 0, has_w = 0, has_a = 0, has_x = 0, has_plus = 0, has_b = 0, has_t = 0;
        unsigned seen = 0;
        for (uint32_t i = 0; i < m->len; i++) {
            unsigned bit = 0;
            switch (m->data[i]) {
            case 'r':
                has_r = 1;
                bit = 1u << 0;
                break;
            case 'w':
                has_w = 1;
                bit = 1u << 1;
                break;
            case 'a':
                has_a = 1;
                bit = 1u << 2;
                break;
            case 'x':
                has_x = 1;
                bit = 1u << 3;
                break;
            case '+':
                has_plus = 1;
                bit = 1u << 4;
                break;
            case 'b':
                has_b = 1;
                bit = 1u << 5;
                break;
            case 't':
                has_t = 1;
                bit = 1u << 6;
                break;
            default:
                pyl_error(vm, EXC_VALUE, "invalid mode: '%c'", m->data[i]);
            }
            if (seen & bit)
                pyl_error(vm, EXC_VALUE, "invalid mode: '%.*s'", (int)m->len, m->data); // 重复字符（审计-11 M12）
            seen |= bit;
        }
        if (has_b && has_t)
            pyl_error(vm, EXC_VALUE, "can't have text and binary mode at once");
        if (has_r + has_w + has_a + has_x != 1)
            pyl_error(vm, EXC_VALUE, "must have exactly one of create/read/write/append mode");
        char *p = mode_c;
        *p++ = has_r ? 'r' : (has_w || has_x) ? 'w' : 'a';
        if (has_b)
            *p++ = 'b';
        if (has_plus)
            *p++ = '+';
        if (has_x)
            *p++ = 'x'; // C11 fopen 扩展：独占创建（MSVC/glibc 均支持）
        *p = 0;
    }
    bool nl_empty = false;
    if (KW()) {
        Value enc;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "encoding"), &enc)) {
            if (v_is_ptr(enc) && v_ptr(enc)->tt == T_STR) {
                Str *e = (Str *)v_ptr(enc);
                // 先查二进制模式：utf-8 快路径也不能绕过（CPython 对任何 encoding=str 都报）
                if (strchr(mode_c, 'b'))
                    pyl_error(vm, EXC_VALUE, "binary mode doesn't take an 'encoding' argument");
                if (str_eq(e, pyl_str_c(vm, "utf-8")) || str_eq(e, pyl_str_c(vm, "utf8"))) {
                    enc_v = VAL_NONE;
                } else {
                    enc_v = enc;
                }
            } else if (!v_is_none(enc)) {
                pyl_error(vm, EXC_TYPE, "open() encoding must be str or None");
            }
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "errors"), &enc)) {
            if (v_is_ptr(enc) && v_ptr(enc)->tt == T_STR)
                errs_v = enc;
            else if (!v_is_none(enc))
                pyl_error(vm, EXC_TYPE, "open() errors must be str or None");
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "buffering"), &enc)) {
            int64_t bval = 0;
            // L17：buffering 必须是整数（含 bool/Int64）；拒绝任意堆对象/None
            if (!v_as_int64(vm, enc, &bval))
                pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, enc));
            if (bval < -1)
                pyl_error(vm, EXC_VALUE, "invalid buffering size");
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "newline"), &enc)) {
            if (!(v_is_none(enc) || (v_is_ptr(enc) && v_ptr(enc)->tt == T_STR)))
                pyl_error(vm, EXC_TYPE, "newline must be str or None");
            else if (v_is_ptr(enc) && v_ptr(enc)->tt == T_STR) {
                Str *nl = (Str *)v_ptr(enc);
                if (!(str_eq(nl, pyl_str_c(vm, "")) || str_eq(nl, pyl_str_c(vm, "\n")) ||
                      str_eq(nl, pyl_str_c(vm, "\r")) || str_eq(nl, pyl_str_c(vm, "\r\n"))))
                    pyl_error(vm, EXC_VALUE, "illegal newline value: %.*s", (int)nl->len, nl->data);
                nl_empty = nl->len == 0;
            }
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "closefd"), &enc)) {
            if (enc == VAL_FALSE)
                pyl_error(vm, EXC_VALUE, "can't use a file path and closefd=False");
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "opener"), &enc) && !v_is_none(enc))
            pyl_error(vm, EXC_TYPE, "opener is not supported");
        // 未知关键字不得静默：CPython 对拼写错误报 TypeError。
        for (uint32_t i = 0; i < KW()->esize; i++) {
            Value kk;
            {
                NoGCGuard ng(vm);
                Dict *kwc = KW().raw(ng);
                kk = kwc->entries[i].k;
            }
            if (kk == VAL_UNDEF)
                continue;
            if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "keywords must be strings");
            Str *kn = (Str *)v_ptr(kk);
            if (!(str_eq(kn, pyl_str_c(vm, "mode")) || str_eq(kn, pyl_str_c(vm, "buffering")) ||
                  str_eq(kn, pyl_str_c(vm, "encoding")) || str_eq(kn, pyl_str_c(vm, "errors")) ||
                  str_eq(kn, pyl_str_c(vm, "newline")) || str_eq(kn, pyl_str_c(vm, "closefd")) ||
                  str_eq(kn, pyl_str_c(vm, "opener"))))
                pyl_error(vm, EXC_TYPE, "open() got an unexpected keyword argument '%s'", kn->data);
        }
    }
    path = (Str *)v_ptr(ARG(0));
    bool binary = strchr(mode_c, 'b') != nullptr;
    bool writable = strchr(mode_c, 'w') != nullptr || strchr(mode_c, 'a') != nullptr || strchr(mode_c, '+') != nullptr;
    if (nl_empty && !binary) {
        size_t ml = strlen(mode_c);
        if (ml < sizeof(mode_c) - 1) {
            mode_c[ml] = 'b';
            mode_c[ml + 1] = 0;
        }
    }
    FILE *fp = nullptr; // R12：规范 §8 创建即 nullptr
#ifdef _WIN32
    std::wstring wpath;
    if (wchar_t *wt = pyl_u8_to_wide(path->data, path->len)) {
        wpath.assign(wt, wcslen(wt));
        free(wt);
    } else {
        wpath.assign(path->data, path->data + path->len); // 防御回退（仅 OOM/超长场景）
    }
    wchar_t wmode[8] = L"";
    for (size_t i = 0; i < strlen(mode_c) && i < 7; i++)
        wmode[i] = (wchar_t)mode_c[i];
    if (strchr(mode_c, 'x')) {
        // 位置敏感不可靠
        bool xplus = strchr(mode_c, '+') != nullptr;
        bool xbin = strchr(mode_c, 'b') != nullptr;
        int ofl = _O_CREAT | _O_EXCL | (xplus ? _O_RDWR : _O_WRONLY) | (xbin ? _O_BINARY : _O_TEXT);
        int fd = _wopen(wpath.c_str(), ofl, _S_IREAD | _S_IWRITE);
        if (fd < 0)
            pyl_os_error(vm, errno, path);
        fp = _wfdopen(fd, xbin ? (xplus ? L"w+b" : L"wb") : (xplus ? L"w+" : L"w"));
        if (!fp) {
            _close(fd);
            pyl_os_error(vm, errno, path);
        }
    } else {
        fp = _wfopen(wpath.c_str(), wmode);
    }
#else
    if (strchr(mode_c, 'x')) {
        // 位置敏感不可靠
        bool xplus = strchr(mode_c, '+') != nullptr;
        bool xbin = strchr(mode_c, 'b') != nullptr;
        int ofl = _O_CREAT | _O_EXCL | (xplus ? _O_RDWR : _O_WRONLY) | (xbin ? _O_BINARY : _O_TEXT);
        int fd = open(path->data, ofl, _S_IREAD | _S_IWRITE);
        if (fd < 0)
            pyl_os_error(vm, errno, path);
        fp = fdopen(fd, xbin ? (xplus ? "w+b" : "wb") : (xplus ? "w+" : "w"));
        if (!fp) {
            close(fd);
            pyl_os_error(vm, errno, path);
        }
    } else {
        fp = fopen(path->data, mode_c);
    }
#endif
    if (!fp)
        pyl_os_error(vm, errno, path);
    // pyl_new_file 内部的 gc_alloc 可 OOM 长跳：文件句柄须有属主兜底（长跳时 fclose）
    struct FileHold {
        FILE *f = nullptr;
        ~FileHold() {
            if (f)
                fclose(f);
        }
    } fhold;
    fhold.f = fp;
    File *fr = pyl_new_file(vm, fp, writable, binary, v_is_ptr(enc_v) ? (Str *)v_ptr(enc_v) : nullptr,
                            v_is_ptr(errs_v) ? (Str *)v_ptr(errs_v) : nullptr, path, (Str *)v_ptr(mode_v));
    fhold.f = nullptr; // 所有权移交 File（GC 回收时 fclose）
    return v_ptrv(fr);
}

void rt_reg_builtins(VM &vm) {
    rt_reg_native(vm, "print", n_print);
    rt_reg_native(vm, "len", n_len)->fast_id = NAT_FAST_LEN;
    rt_reg_native(vm, "repr", n_repr);
    rt_reg_native(vm, "isinstance", n_isinstance)->fast_id = NAT_FAST_ISINSTANCE;
    rt_reg_native(vm, "iter", n_iter);
    rt_reg_native(vm, "next", n_next);
    rt_reg_native(vm, "callable", n_callable);
    rt_reg_native(vm, "hash", n_hash);
    rt_reg_native(vm, "id", n_id)->fast_id = NAT_FAST_ID;
    rt_reg_native(vm, "format", n_format)->fast_id = NAT_FAST_FORMAT;
    rt_reg_native(vm, "super", n_super);
    rt_reg_native(vm, "open", n_open);
    rt_reg_native(vm, "sorted", n_sorted);
    rt_reg_native(vm, "reversed", n_reversed);
    rt_reg_native(vm, "enumerate", n_enumerate);
    rt_reg_native(vm, "min", n_min);
    rt_reg_native(vm, "max", n_max);
    rt_reg_native(vm, "sum", n_sum);
    rt_reg_native(vm, "any", n_any);
    rt_reg_native(vm, "all", n_all);
    rt_reg_native(vm, "zip", n_zip);
    rt_reg_native(vm, "map", n_map);
    rt_reg_native(vm, "filter", n_filter);
    rt_reg_native(vm, "pow", n_pow);
    rt_reg_native(vm, "hex", n_hex);
    rt_reg_native(vm, "oct", n_oct);
    rt_reg_native(vm, "bin", n_bin);
    rt_reg_native(vm, "dir", n_dir);
    rt_reg_native(vm, "globals", n_globals);
    rt_reg_native(vm, "locals", n_locals);
    rt_reg_native(vm, "vars", n_vars);
    rt_reg_native(vm, "ascii", n_ascii);
    rt_reg_native(vm, "assert_", n_assert);
    rt_reg_native(vm, "compile", n_compile);
    rt_reg_native(vm, "eval", n_eval);
    rt_reg_native(vm, "exec", n_exec);
    rt_reg_native(vm, "breakpoint", n_breakpoint);
}

} // namespace pyl

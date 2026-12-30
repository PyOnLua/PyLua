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
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "sep"), &v)) {
            if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
                rsep.rebind((Str *)v_ptr(v));
            } else if (!v_is_none(v)) {
                pyl_error(vm, EXC_TYPE, "sep must be None or a string, not %s", pyl_type_name(vm, v));
            }
        }
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "end"), &v)) {
            if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
                rend.rebind((Str *)v_ptr(v));
            } else if (!v_is_none(v)) {
                pyl_error(vm, EXC_TYPE, "end must be None or a string, not %s", pyl_type_name(vm, v));
            }
        }
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "file"), &v)) {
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
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "flush"), &v))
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
    if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "types"), &tmv) ||
        !(v_is_ptr(tmv) && v_ptr(tmv)->tt == T_MODULE) || !((Module *)v_ptr(tmv))->globals)
        return false;
    Value ut;
    if (!dict_get_str(vm, ::pyl::root_arg(vm, ((Module *)v_ptr(tmv))->globals), pyl_str_c(vm, "UnionType"), &ut))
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

static Value nat_make(VM &vm, uint8_t kind, uint8_t strict, Value fn, Value sentinel, int32_t n, const Value *its,
                      int64_t aux = 0); // 定义在 n_iter 前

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

// ---------------- 惰性原生迭代器 ----
// map/filter/zip/iter(callable, sentinel) 共用 T_NATITER 载体（结构注见 pyl.h）。
static Value nat_make(VM &vm, uint8_t kind, uint8_t strict, Value fn, Value sentinel, int32_t n, const Value *its,
                      int64_t aux) {
    size_t total = sizeof(NatIter) + sizeof(Value) * (size_t)(n > 0 ? n : 0);
    NatIter *it = (NatIter *)gc_alloc(vm, T_NATITER, total);
    // 半建窗防御（pyl_new_coroutine_tmp 同范式）：gc_alloc 不清零且对象已上 GC 链，字段写全之前若被 trav 扫到，n/its
    // 是垃圾会越界。
    memset((char *)it + sizeof(GCObject), 0, total - sizeof(GCObject));
    it->kind = kind;
    it->strict = strict;
    it->fn = fn;
    it->sentinel = sentinel;
    it->aux = aux;
    it->aux2 = 0;
    it->aux3 = 0;
    it->aux4 = 0;
    it->extra = VAL_NONE;
    it->state = nullptr;
    it->n = n;
    Value *p = ni_its(it);
    for (int32_t i = 0; i < n; i++)
        p[i] = its[i];
    // NatIter 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：fn/sentinel/extra/its 可为幼年引用（审计-11 C2）
    if (gc_fill_barrier_needed(vm, (GCObject *)it)) {
        gc_barrier(vm, (GCObject *)it, it->fn);
        gc_barrier(vm, (GCObject *)it, it->sentinel);
        gc_barrier(vm, (GCObject *)it, it->extra);
        for (int32_t i = 0; i < n; i++)
            gc_barrier(vm, (GCObject *)it, p[i]);
    }
    return v_ptrv(it);
}

Value pyl_natiter_new(VM &vm, uint8_t kind, uint8_t strict, Value fn, Value sentinel, int32_t n, const Value *its,
                      int64_t aux) {
    return nat_make(vm, kind, strict, fn, sentinel, n, its, aux);
}

// 单步推进。self 由调用方（pyl_iternext）Root<Value> 钉住
bool natiter_next(VM &vm, Value self, Value *out) {
    // 零开销 kind 快路（无分配/无用户代码，免 RootScope + 根槽）：
    //   kind>=8 → 交 itertools 原生步进（其内部按需建根，避免本层再包一层）
    //   kind 6 反向迭代器 → list/tuple/bytes/bytearray 直接取下标
    if (v_is_ptr(self) && v_ptr(self)->tt == T_NATITER) {
        NatIter *it0 = (NatIter *)v_ptr(self);
        if (it0->kind >= 8)
            return itertools_natiter_next(vm, self, out);
        if (it0->kind == 6) {
            int64_t idx = it0->aux;
            if (idx < 0)
                return false;
            Value seq = ni_its(it0)[0];
            if (v_is_ptr(seq)) {
                GCObject *so = v_ptr(seq);
                if (so->tt == T_LIST || so->tt == T_TUPLE || so->tt == T_BYTES || so->tt == T_BYTEARRAY) {
                    it0->aux = idx - 1;
                    if (so->tt == T_LIST) {
                        List *L = (List *)so;
                        if ((uint64_t)idx < L->size)
                            *out = L->items[idx];
                        else
                            return false;
                    } else if (so->tt == T_TUPLE) {
                        Tuple *T = (Tuple *)so;
                        if ((uint64_t)idx < T->len)
                            *out = T->items[idx];
                        else
                            return false;
                    } else if (so->tt == T_BYTES) {
                        Bytes *B = (Bytes *)so;
                        if ((uint64_t)idx < B->len)
                            *out = v_int48(B->data[idx]);
                        else
                            return false;
                    } else {
                        ByteArray *A = (ByteArray *)so;
                        if ((uint64_t)idx < A->size)
                            *out = v_int48(A->data[idx]);
                        else
                            return false;
                    }
                    return true;
                }
            }
        }
    }
    // ---- 内建容器源快路（map/filter/zip/enumerate）：源是 T_ITER(list/tuple/str/bytes/range)
    // 时直接下标步进，去 RootScope/ScratchMem/通用 pyl_iternext 分派。map/filter 仍需用户函数
    // 调用，用 Root<Value> 钉 self/元素；zip/enumerate 无用户代码/无 GC 点，零根槽。----
    if (v_is_ptr(self) && v_ptr(self)->tt == T_NATITER) {
        NatIter *it0 = (NatIter *)v_ptr(self);
        if (it0->kind == 1 && it0->n == 1 && pyl_is_builtin_ord(it0->fn) && pyl_iter_fast_builtin(ni_its(it0)[0])) {
            Value sv = ni_its(it0)[0];
            if (v_is_ptr(sv) && v_ptr(sv)->tt == T_ITER) {
                Iter *si = (Iter *)v_ptr(sv);
                if (v_is_ptr(si->src) && v_ptr(si->src)->tt == T_STR) {
                    Str *s = (Str *)v_ptr(si->src);
                    if (si->pos >= (int64_t)s->len)
                        return false;
                    const char *p = s->data + si->pos;
                    uint32_t cp, adv;
                    if (s->h.marked & GC_ASCII) {
                        cp = (uint8_t)*p;
                        adv = 1;
                    } else {
                        cp = pyl_utf8_decode_tolerant(p, s->data + s->len, &adv);
                        if (adv == 0)
                            adv = 1;
                    }
                    si->pos += adv;
                    *out = pyl_int(vm, (int64_t)cp);
                    return true;
                }
            }
        }
        if (it0->kind == 1 && it0->n == 1 && pyl_iter_fast_builtin(ni_its(it0)[0])) {
            Value sv = ni_its(it0)[0];
            Value a;
            if (pyl_iter_fast_step(vm, sv, &a) != 1)
                return false;
            Root<Value> ps(vm, self);
            Root<Value> pa(vm, a);
            NatIter *it = (NatIter *)v_ptr(ps.get());
            Value fn = it->fn;
            Value av = pa.get();
            Value r;
            int rc = pyl_pcall(vm, fn, &av, 1, &r);
            if (rc) {
                if (exc_is(vm, r, EXC_STOPITER))
                    return false;
                pyl_throw(vm, r);
            }
            *out = r;
            return true;
        }
        if (it0->kind == 2 && it0->n == 1 && pyl_iter_fast_builtin(ni_its(it0)[0])) {
            Root<Value> ps(vm, self);
            for (;;) {
                NatIter *it = (NatIter *)v_ptr(ps.get());
                Value sv = ni_its(it)[0];
                Value a;
                if (pyl_iter_fast_step(vm, sv, &a) != 1)
                    return false;
                Root<Value> pa(vm, a);
                it = (NatIter *)v_ptr(ps.get());
                Value fn = it->fn;
                bool keep;
                if (fn == VAL_NONE) {
                    keep = pyl_truthy(vm, pa.get());
                } else {
                    Value av = pa.get();
                    Value r;
                    int rc = pyl_pcall(vm, fn, &av, 1, &r);
                    if (rc) {
                        if (exc_is(vm, r, EXC_STOPITER))
                            return false;
                        pyl_throw(vm, r);
                    }
                    Root<Value> pr(vm, r);
                    keep = pyl_truthy(vm, pr.get());
                }
                if (keep) {
                    *out = pa.get();
                    return true;
                }
            }
        }
        if (it0->kind == 3 && it0->strict == 0 && it0->n >= 1 && it0->n <= 8) {
            bool all_fast = true;
            for (int32_t i = 0; i < it0->n; i++) {
                if (!pyl_iter_fast_builtin(ni_its(it0)[i])) {
                    all_fast = false;
                    break;
                }
            }
            if (all_fast) {
                Value args[8];
                for (int32_t i = 0; i < it0->n; i++) {
                    if (pyl_iter_fast_step(vm, ni_its(it0)[i], &args[i]) != 1)
                        return false;
                }
                *out = v_ptrv(pyl_new_tuple(vm, args, (uint32_t)it0->n));
                return true;
            }
        }
        if (it0->kind == 5 && pyl_iter_fast_builtin(ni_its(it0)[0])) {
            Value a;
            if (pyl_iter_fast_step(vm, ni_its(it0)[0], &a) != 1)
                return false;
            int64_t idx = it0->aux;
            if (idx == INT64_MAX)
                pyl_error(vm, EXC_OVERFLOW, "enumerate counter overflow");
            it0->aux = idx + 1;
            Value kv[2] = {pyl_int(vm, idx), a};
            *out = v_ptrv(pyl_new_tuple(vm, kv, 2));
            return true;
        }
    }
    // 搬迁：self 本体可搬。it/its 是 C++ 裸指针，pyl_iternext/pyl_pcall/pyl_truthy/pyl_eq
    // 都是 GC 点——每轮回根槽重取（its 是变长内联数组，偏移随对象地址走，必须 ni_its(活体)）。
    RootScope s(vm);
    auto pit = s.slot(self);
    auto IT = [&]() -> NatIter * { return (NatIter *)v_ptr(s.get(pit)); };
    auto ITS = [&]() -> Value * { return ni_its(IT()); };
    switch (IT()->kind) {
    case 1: {                // map
        int32_t n = IT()->n; // 构造后不变
        if (n == 1) {
            Value a;
            if (!pyl_iternext(vm, ITS()[0], &a))
                return false;
            s.pin(a);
            Value r;
            int rc = pyl_pcall(vm, IT()->fn, &a, 1, &r);
            if (rc) {
                if (exc_is(vm, r, EXC_STOPITER))
                    return false; // 函数抛 StopIteration = 耗尽
                pyl_throw(vm, r);
            }
            *out = r;
            return true;
        }
        ScratchMem sc;
        Value *args = (Value *)sc.get(vm, (size_t)n * sizeof(Value));
        uint32_t rbase = s.co->roots_n;   // s.keep 的顺序即 args 下标
        for (int32_t i = 0; i < n; i++) { // nogc: 取出值逐个 s.keep 挂根（RootScope s 本函数级回收）
            if (!pyl_iternext(vm, ITS()[i], &args[i])) {
                sc.release(vm);
                return false;
            }
            s.pin(args[i]); // 先保活再拉下一个（拉取可跑用户 __next__）
        }
        for (int32_t i = 0; i < n; i++)
            args[i] = s.co->roots[rbase + (uint32_t)i]; // 后续拉取可能搬迁前面的值
        Value r;
        int rc = pyl_pcall(vm, IT()->fn, args, (uint32_t)n, &r);
        sc.release(vm);
        if (rc) {
            if (exc_is(vm, r, EXC_STOPITER))
                return false;
            pyl_throw(vm, r);
        }
        *out = r;
        return true;
    }
    case 2: { // filter
        auto sa = s.slot(VAL_NONE);
        auto sr = s.slot(VAL_NONE);
        while (true) {
            Value a;
            if (!pyl_iternext(vm, ITS()[0], &a))
                return false;
            s.set(sa, a);
            Value fn = IT()->fn; // 拉取是 GC 点：重取
            bool keep;
            if (fn == VAL_NONE) {
                keep = pyl_truthy(vm, s.get(sa)); // None = 完整真值过滤（CPython 同）
            } else {
                Value av = s.get(sa);
                Value r;
                int rc = pyl_pcall(vm, fn, &av, 1, &r);
                if (rc) {
                    if (exc_is(vm, r, EXC_STOPITER))
                        return false;
                    pyl_throw(vm, r);
                }
                s.set(sr, r);
                keep = pyl_truthy(vm, s.get(sr));
            }
            if (keep) {
                *out = s.get(sa);
                return true;
            }
        }
    }
    case 3: {                // zip
        int32_t n = IT()->n; // 构造后不变
        if (n == 0)
            return false; // zip：零源恒空迭代器（CPython 同）
        ScratchMem sc;
        Value *args = (Value *)sc.get(vm, (size_t)n * sizeof(Value));
        uint32_t rbase = s.co->roots_n; // s.keep 的顺序即 args 下标
        int32_t failed = -1;
        for (int32_t i = 0; i < n; i++) { // nogc: 取出值逐个 s.keep 挂根（RootScope s 本函数级回收）
            if (!pyl_iternext(vm, ITS()[i], &args[i])) {
                failed = i;
                break;
            }
            s.pin(args[i]);
        }
        if (failed < 0) // 后续拉取可能搬迁前面的值：建元组前从根槽刷新
            for (int32_t i = 0; i < n; i++)
                args[i] = s.co->roots[rbase + (uint32_t)i];
        if (failed >= 0) {
            sc.release(vm);
            bool strict = IT()->strict != 0; // 重取（上面的拉取是 GC 点）
            if (!strict)
                return false;
            if (failed > 0) { // 短侧：CPython 立即报错、不扫其余（3.12 bltinmodule.c 同型）
                if (failed == 1)
                    pyl_error(vm, EXC_VALUE, "zip() argument %d is shorter than argument %d", failed + 1, failed);
                pyl_error(vm, EXC_VALUE, "zip() argument %d is shorter than arguments 1-%d", failed + 1, failed);
            }
            for (int32_t j = 1; j < n; j++) { // 长侧：按序扫，首个仍产出者即报
                Value extra;
                // nogc: extra 只判"是否仍有产出"即弃（布尔用途，产出值不入任何容器）
                if (pyl_iternext(vm, ITS()[j], &extra)) {
                    if (j == 1)
                        pyl_error(vm, EXC_VALUE, "zip() argument %d is longer than argument %d", j + 1, j);
                    pyl_error(vm, EXC_VALUE, "zip() argument %d is longer than arguments 1-%d", j + 1, j);
                }
            }
            return false; // 其余全耗尽 → 正常结束（CPython 同）
        }
        *out = v_ptrv(pyl_new_tuple(vm, args, (uint32_t)n));
        sc.release(vm);
        return true;
    }
    case 5: {
        Value a;
        if (!pyl_iternext(vm, ITS()[0], &a))
            return false;
        s.pin(a);
        int64_t idx = IT()->aux; // 拉取是 GC 点：重取计数
        if (idx == INT64_MAX)    // CPython：序号越过 int64 报错
            pyl_error(vm, EXC_OVERFLOW, "enumerate counter overflow");
        IT()->aux = idx + 1;
        Value kv[2] = {pyl_int(vm, idx), a};
        s.pin(kv[0]); // pyl_int 超 int48 会分配——建 tuple 前挂根
        *out = v_ptrv(pyl_new_tuple(vm, kv, 2));
        return true;
    }
    case 6: {
        int64_t idx = IT()->aux;
        if (idx < 0)
            return false;
        IT()->aux = idx - 1;
        Value seq = ITS()[0];
        GCObject *o = v_ptr(seq);
        // 每次取都按当前长度校验（CPython list_reverseiterator 同）
        switch (o->tt) {
        case T_LIST: {
            List *L = (List *)o;
            if (idx >= (int64_t)L->size)
                return false;
            *out = L->items[idx];
            return true;
        }
        case T_TUPLE: {
            Tuple *T = (Tuple *)o;
            if (idx >= (int64_t)T->len)
                return false;
            *out = T->items[idx];
            return true;
        }
        case T_BYTES: {
            Bytes *B = (Bytes *)o;
            if (idx >= (int64_t)B->len)
                return false;
            *out = v_int48(B->data[idx]);
            return true;
        }
        case T_BYTEARRAY: {
            ByteArray *A = (ByteArray *)o;
            if (idx >= (int64_t)A->size)
                return false;
            *out = v_int48(A->data[idx]);
            return true;
        }
        case T_RANGE: {
            Range *R = (Range *)o;
            *out = pyl_int(vm, (int64_t)((__int128)R->start + (__int128)R->step * idx));
            return true;
        }
        default:
            return false; // 构造时只放行上述类型（见 n_reversed）
        }
    }
    case 7: { // reversed(range) 惰性（元素数 > int64）：aux=当前值，strict=done
        if (IT()->strict)
            return false;
        Range *R = (Range *)v_ptr(ITS()[0]);
        int64_t cur = IT()->aux;
        __int128 nxt = (__int128)cur - (__int128)R->step;
      if (R->step > 0 ? nxt < (__int128)R->start : nxt > (__int128)R->start)
          IT()->strict = 1;
      else
          IT()->aux = (int64_t)nxt;
      *out = pyl_int(vm, cur);
      return true;
    }
    case 8: case 9: case 10: case 11: case 12: case 13: case 14: case 15: case 16: case 17:
        return itertools_natiter_next(vm, self, out);
    default: { // callable iterator：fn == sentinel 即停（== 走 pyl_eq 全语义）
        Value d0 = VAL_NONE;
        Value r;
        int rc = pyl_pcall(vm, IT()->fn, &d0, 0, &r);
        if (rc) {
            if (exc_is(vm, r, EXC_STOPITER))
                return false;
            pyl_throw(vm, r);
        }
        auto sr = s.slot(r); // pyl_eq 可跑 __eq__：r 也要按槽重取
        if (pyl_eq(vm, s.get(sr), IT()->sentinel))
            return false;
        *out = s.get(sr);
        return true;
    }
    }
}

static Value n_callable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);

static Value n_iter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs == 1)
        return pyl_getiter(vm, ARG(0));
    if (nargs == 2) {
        if (n_callable(vm, args_base, 1, Handle<Dict>()) != VAL_TRUE)
            pyl_error(vm, EXC_TYPE, "iter(object, sentinel): object must be callable");
        return nat_make(vm, 4, 0, ARG(0), ARG(1), 0, nullptr);
    }
    pyl_error(vm, EXC_TYPE, "iter expected at most 2 arguments, got %d", nargs);
}

static Value n_next(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value out;
    if (pyl_iternext(vm, ARG(0), &out))
        return out;
    if (nargs >= 2)
        return ARG(1); // next(it, default)
    pyl_throw(vm, pyl_make_exc(vm, EXC_STOPITER, ""));
}
PyResumeKind pyl_resume_native_kind(NativeFn fn) {
    if (!fn)
        return PY_RESUME_NONE;
    if (fn == &n_next)
        return PY_RESUME_NEXT;
    if (fn == pyl_gen_send_fn())
        return PY_RESUME_SEND;
    if (fn == pyl_gen_throw_fn())
        return PY_RESUME_THROW;
    if (fn == pyl_gen_close_fn())
        return PY_RESUME_CLOSE;
    return PY_RESUME_NONE;
}

static Value n_callable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value v = ARG(0);
    if (!v_is_ptr(v))
        return VAL_FALSE;
    switch (v_ptr(v)->tt) {
    case T_NATIVE:
    case T_FUNCTION:
    case T_BOUND:
    case T_TYPE:
    case T_WRAPPER:
    case T_LRU:
    case T_PARTIAL:
        // property 对象不可调用（precall 同判）；classmethod 对象不可自调（CPython 同——须经属性
        // 访问绑定）；staticmethod 可调（3.10+）
        if (v_ptr(v)->tt == T_WRAPPER && ((Wrapper *)v_ptr(v))->kind != W_STATICMETHOD)
            return VAL_FALSE;
        return VAL_TRUE;
    case T_INSTANCE: {
        Instance *in = (Instance *)v_ptr(v);
        return type_find_attr(vm, in->type, pyl_str_c(vm, "__call__")) != VAL_UNDEF ? VAL_TRUE : VAL_FALSE;
    }
    case T_PLUGIN: {
        PluginObj *po = (PluginObj *)v_ptr(v);
        const pyl_obj_hooks *hk = po->hooks;
        return (hk && PYL_OBJ_HAS(hk, call) && hk->call) ? VAL_TRUE : VAL_FALSE;
    }
    default:
        return VAL_FALSE;
    }
}

// ---------------- 迭代类内置 ----
static Value n_sorted(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    NARGC(nargs, 1);
    Root<List> l(vm, pyl_new_list(vm)); // 迭代源可为生成器：跨 resume 挂根
    // kw 由调用方（precall/TAILCALL 的 Root<Value>）保活，但本函数内是裸 Dict*：迭代源可跑用户
    // __iter__/__next__ 触发 minor，dict 被复制后旧地址即悬垂。跨迭代一律从根槽重取。
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    // 迭代器+当前元素双根：迭代器（容器源会现造 T_ITER / 脚本 __iter__ 亦现造）与当前元素在 next 之后可能仅存 C 局部
    IterGuard ig(vm, ARG(0));
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        list_push(vm, l, out);
    }
    // l 仍钉着跨 sort 方法查找与调用（pyl_getattr 可分配、pyl_call_kw 跑用户代码）
    Value sortm = pyl_getattr(vm, v_ptrv(l), pyl_str_c(vm, "sort"));
    pyl_call_kw(vm, sortm, nullptr, 0, KW());
    return v_ptrv(l);
}
// _count_elements(mapping, iterable)：脚本层逐元素 `d[x] = d.get(x,0)+1`是 1 次方法解析 + 2 次哈希查找
Value n_count_elements(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) { // 非 static：stdlib.cpp 挂 _collections
    NARGC(nargs, 2);
    Value mv = ARG(0);
    if (!v_is_ptr(mv) || v_ptr(mv)->tt != T_DICT)
        pyl_error(vm, EXC_TYPE, "_count_elements: mapping must be a dict");
    Dict *mp = (Dict *)v_ptr(mv);
    Root<Dict> pm(vm, mp); // dict 跨迭代（元素 __hash__/__eq__ 可重入）挂根
    RootScope scope(vm);
    RootScope::Slot pin = scope.slot(VAL_NONE); // 累加产物槽（pyl_arith 可分配）
    Root<Value> pit(vm, pyl_getiter(vm, ARG(1))); // 仅迭代器挂根；当前元素仅慢路径才挂根
    Value k;
    while (pyl_iternext(vm, pit.get(), &k)) {
        bool simple_key = !((Dict *)v_ptr(pm.value()))->generic &&
                          (v_is_int(k) || (v_is_ptr(k) && v_ptr(k)->tt == T_STR));
        if (simple_key) {
            // 简单键无用户 hash/__eq__：单次 find 探询直接命中（免 dict_get+find 双查 & 逐元素挂根）
            int32_t ei = dict_find_index(vm, ::pyl::root_arg(vm, pm), k);
            if (ei >= 0) {
                Dict *d = (Dict *)v_ptr(pm.value());
                Value cur = d->entries[ei].v;
                if (v_is_int(cur) && v_int(cur) < ((1ll << 47) - 1)) {
                    d->entries[ei].v = v_int48(v_int(cur) + 1);
                    d->version++; // 内容变更：IC 失效
                    gc_barrier_chunk(vm, (GCObject *)d, (uint32_t)ei >> 6, d->entries[ei].v);
                    continue;
                }
                Root<Value> lpk(vm, k);
                Root<Value> pcur(RootLocalTag{}, vm, cur);
                scope.set(pin, pyl_arith(vm, OP_ADD, pcur.get(), v_int48(1)));
                dict_set(vm, ::pyl::root_arg(vm, pm), lpk.get(), scope.get(pin));
                continue;
            }
            Root<Value> lpk(vm, k);
            dict_set(vm, ::pyl::root_arg(vm, pm), lpk.get(), v_int48(1));
            continue;
        }
        Root<Value> lpk(RootLocalTag{}, vm, k); // dict_get 的用户 __hash__/__eq__ 可搬迁键：后续从槽重取
        Value cur;
        if (dict_get(vm, ::pyl::root_arg(vm, pm), lpk.get(), &cur)) {
            Root<Value> pcur(vm, cur);
            scope.set(pin, pyl_arith(vm, OP_ADD, pcur.get(), v_int48(1))); // 值可能是任何数（mapping 累计形态）
            dict_set(vm, ::pyl::root_arg(vm, pm), lpk.get(), scope.get(pin));
        } else {
            dict_set(vm, ::pyl::root_arg(vm, pm), lpk.get(),
                     v_int48(1)); // 缺失直接放 1（CPython 缓存 fast_int 1 同义）
        }
    }
    return pm.value(); // 返回根槽真相：迭代中键的 __hash__/__eq__ 可搬迁该 dict
}
// reversed：定宽内建序列（list/tuple/bytes/bytearray）返回**惰性**反向迭代器（下标从 len-1 递减，每次 O(1)）
static Value n_reversed(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value src = ARG(0);
    int64_t len = -1;
    if (v_is_ptr(src)) {
        GCObject *o = v_ptr(src);
        switch (o->tt) {
        case T_LIST:
            len = (int64_t)((List *)o)->size;
            break;
        case T_TUPLE:
            len = (int64_t)((Tuple *)o)->len;
            break;
        case T_BYTES:
            len = (int64_t)((Bytes *)o)->len;
            break;
        case T_BYTEARRAY:
            len = (int64_t)((ByteArray *)o)->size;
            break;
        case T_RANGE: { // 惰性：不物化（range 元素数可到 2^64；超 int64 用 kind7 惰性倒数）
            Range *r = (Range *)o;
            __int128 span = r->step > 0 ? (__int128)r->stop - r->start : (__int128)r->start - r->stop;
            if (span <= 0) {
                len = 0;
            } else {
                __int128 d = r->step > 0 ? (__int128)r->step : -(__int128)r->step;
                __int128 cnt = (span + d - 1) / d;
                if (cnt <= (__int128)INT64_MAX) {
                    len = (int64_t)cnt;
                } else {
                    __int128 last = (__int128)r->start + (__int128)r->step * (cnt - 1);
                    RootScope s(vm);
                    s.pin(src);
                    return nat_make(vm, 7, 0, VAL_NONE, VAL_NONE, 1, &src, (int64_t)last);
                }
            }
            break;
        }
        default:
            break;
        }
    }
    if (len >= 0) {
        RootScope s(vm); // keepin: nat_make 内的 gc_alloc 可触发 GC（分配补救/周期性），
                         // 分类器视 gc_alloc 为不重入故判"无 GC 点"，但 src 是栈上实参之外唯一的活引用——保住才能跨分配
        s.pin(src);      // 序列跨 gc_alloc 挂根
        return nat_make(vm, 6, 0, VAL_NONE, VAL_NONE, 1, &src, len - 1);
    }
    Root<List> l(vm, pyl_new_list(vm)); // 迭代源可为生成器：跨 resume 挂根
    IterGuard ig(vm, src);              // 同 n_sorted：迭代器+当前元素双根
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        list_push(vm, l, out);
    }
    if (l->size > 1) { // 空表 j=size-1 会无符号下溢
        for (uint32_t i = 0, j = l->size - 1; i < j; i++, j--) {
            Value t = l->items[i];
            l->items[i] = l->items[j];
            l->items[j] = t;
        }
        gc_barrier_holder(vm, (GCObject *)v_ptr(l.value())); // 元素重排：全块标脏
    }
    return v_ptrv(l);
}
// enumerate：返回**惰性**迭代器，产出与 CPython 同型（(index, value) 元组）。
static Value n_enumerate(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    NARGC(nargs, 1);
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "enumerate() takes at most 2 arguments (%d given)", nargs);
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    int64_t start = 0;
    bool have_sv = nargs >= 2;
    Value sv = nargs >= 2 ? ARG(1) : VAL_NONE;
    Root<Value> lpsv(RootLocalTag{}, vm, sv); // kw 查询可重入搬迁：位置实参随 Root<Value> 更新（H24）
    if (KW()) {
        Value kv = VAL_UNDEF;
        Root<Value> lpkv(RootLocalTag{}, vm, kv);
        Str *skey = pyl_str_c(vm, "start");
        bool kw_start = dict_get_str(vm, ::pyl::root_arg(vm, KW()), skey, &kv);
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
            if (!str_eq((Str *)v_ptr(kk), pyl_str_c(vm, "start")))
                pyl_error(vm, EXC_TYPE, "enumerate() got an unexpected keyword argument '%s'",
                          ((Str *)v_ptr(kk))->data);
        }
        if (kw_start) {
            if (have_sv)
                pyl_error(vm, EXC_TYPE, "enumerate() got multiple values for argument 'start'");
            sv = kv;
            have_sv = true;
        }
    }
    if (have_sv && !v_as_int64(vm, sv, &start))
        pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, sv));
    RootScope s(vm);
    Value it = pyl_getiter(vm, ARG(0));
    s.pin(it); // getiter 可跑用户 __iter__——建 NatIter 前先挂根
    return nat_make(vm, 5, 0, VAL_NONE, VAL_NONE, 1, &it, start);
}
// list/tuple 同质 int48/double/str 且无 key/default：直接数组扫描（无 getiter/iternext/pyl_cmp/RootScope）。
static bool minmax_fast_seq(Value src, bool is_max, Value *out) {
    if (!v_is_ptr(src))
        return false;
    const Value *items = nullptr;
    uint32_t n = 0;
    if (v_ptr(src)->tt == T_LIST) {
        List *l = (List *)v_ptr(src);
        items = l->items;
        n = l->size;
    } else if (v_ptr(src)->tt == T_TUPLE) {
        Tuple *tp = (Tuple *)v_ptr(src);
        items = tp->items;
        n = tp->len;
    } else {
        return false;
    }
    if (n == 0)
        return false; // 空序列错误/default 语义由通用路径处理
    int kind = v_is_int(items[0]) ? 1 : (v_is_double(items[0]) ? 2
                                         : (v_is_ptr(items[0]) && v_ptr(items[0])->tt == T_STR ? 3 : 0));
    if (!kind)
        return false;
    for (uint32_t i = 1; i < n; i++) {
        if (kind == 1 && !v_is_int(items[i]))
            return false;
        if (kind == 2 && !v_is_double(items[i]))
            return false;
        if (kind == 3 && !(v_is_ptr(items[i]) && v_ptr(items[i])->tt == T_STR))
            return false;
    }
    uint32_t bi = 0;
    if (kind == 1) {
        int64_t best = v_int(items[0]);
        for (uint32_t i = 1; i < n; i++) {
            int64_t v = v_int(items[i]);
            if (is_max ? v > best : v < best) {
                best = v;
                bi = i;
            }
        }
    } else if (kind == 2) {
        double best = v_dbl(items[0]);
        for (uint32_t i = 1; i < n; i++) {
            double v = v_dbl(items[i]);
            if (is_max ? v > best : v < best) {
                best = v;
                bi = i;
            }
        }
    } else {
        Str *best = (Str *)v_ptr(items[0]);
        for (uint32_t i = 1; i < n; i++) {
            Str *v = (Str *)v_ptr(items[i]);
            uint32_t mn = best->len < v->len ? best->len : v->len;
            int c = mn ? memcmp(v->data, best->data, mn) : 0;
            bool less = c < 0 || (c == 0 && v->len < best->len);
            bool greater = c > 0 || (c == 0 && v->len > best->len);
            if (is_max ? greater : less) {
                best = v;
                bi = i;
            }
        }
    }
    *out = items[bi];
    return true;
}
// min/max 共体：补 key=（按键比较、返回原值）与 default=（仅单可迭代形参——空序列返回之；多参形参给了报 TypeError）。
static Value minmax_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, bool is_max) {
    const char *fname = is_max ? "max" : "min";
    if (nargs == 0)
        pyl_error(vm, EXC_TYPE, "%s expected at least 1 argument", fname);
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    RootScope scope(vm);
    Value keyf = VAL_NONE;
    Root<Value> lpkeyf(RootLocalTag{}, vm, keyf);   // key 回调/迭代搬迁后自动更新（kw 查询前就建根）
    RootScope::Slot pin_def = scope.slot(VAL_NONE); // default：getiter/iternext 后仍要返回
    bool has_def = false;
    if (KW()) {
        Value v;
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "key"), &v))
            keyf = v;
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "default"), &v)) {
            scope.set(pin_def, v);
            has_def = true;
        }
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
            if (!(str_eq(kn, pyl_str_c(vm, "key")) || str_eq(kn, pyl_str_c(vm, "default"))))
                pyl_error(vm, EXC_TYPE, "%s() got an unexpected keyword argument '%s'", fname, kn->data);
        }
    }
    bool has_key = keyf != VAL_NONE;
    if (nargs == 1 && !has_key && !has_def) {
        Value fast_out;
        if (minmax_fast_seq(ARG(0), is_max, &fast_out))
            return fast_out;
    }
    RootScope::Slot pin_best = scope.slot(VAL_NONE);  // 当前最优槽：换值不换槽
    RootScope::Slot pin_kbest = scope.slot(VAL_NONE); // 最优的键（无 key 时即 best）
    RootScope::Slot pin_v = scope.slot(VAL_NONE);     // 当前元素槽：跨 pyl_cmp / key 调用重入保活
    RootScope::Slot pin_kv = scope.slot(VAL_NONE);    // 当前元素的键（key 调用的产物）
    Value best, v, kv;
    if (nargs == 1) { // 单可迭代参数
        Value it = pyl_getiter(vm, ARG(0));
        Root<Value> lpit(RootLocalTag{}, vm, it); // 迭代器跨 __lt__/key 重入自动更新
        if (!pyl_iternext(vm, it, &best)) {
            if (has_def)
                return scope.get(pin_def); // getiter 可能已搬走 default
            pyl_error(vm, EXC_VALUE, "%s() arg is an empty sequence", fname);
        }
        scope.set(pin_best, best);
        scope.set(pin_kbest, has_key ? pyl_call(vm, keyf, &best, 1) : best);
        while (true) {
            if (!pyl_iternext(vm, it, &v))
                break;
            scope.set(pin_v, v);
            kv = has_key ? pyl_call(vm, keyf, &v, 1) : v;
            scope.set(pin_kv, kv);
            // 严格比较：pyl_cmp 对 NaN 返回 2（无序）
            int c = pyl_cmp(vm, kv, scope.get(pin_kbest));
            if (is_max ? c == 1 : c == -1) {
                // pyl_cmp（用户 __lt__）可能触发搬迁：最优元素/键从根槽重取
                scope.set(pin_best, scope.get(pin_v));
                scope.set(pin_kbest, scope.get(pin_kv));
            }
        }
        return scope.get(pin_best);
    }
    if (has_def)
        pyl_error(vm, EXC_TYPE, "Cannot specify a default for %s() with multiple positional arguments", fname);
    best = ARG(0);
    scope.set(pin_best, best);
    scope.set(pin_kbest, has_key ? pyl_call(vm, keyf, &best, 1) : best);
    for (int i = 1; i < nargs; i++) {
        v = ARG(i);
        scope.set(pin_v, v);
        kv = has_key ? pyl_call(vm, keyf, &v, 1) : v;
        scope.set(pin_kv, kv);
        int c = pyl_cmp(vm, kv, scope.get(pin_kbest)); // nogc: 每轮只产出比较结果，跨轮值在槽里
        if (is_max ? c == 1 : c == -1) {
            scope.set(pin_best, scope.get(pin_v));
            scope.set(pin_kbest, scope.get(pin_kv));
        }
    }
    return scope.get(pin_best);
}
static Value n_min(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return minmax_impl(vm, args_base, nargs, kw, false);
}
static Value n_max(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return minmax_impl(vm, args_base, nargs, kw, true);
}

static Value n_sum(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    NARGC(nargs, 1);
    if (!kw && nargs <= 2 && v_is_ptr(ARG(0))) {
        Value acc0 = nargs >= 2 ? ARG(1) : v_int48(0);
        if (v_is_int(acc0)) {
            int64_t init = v_int(acc0);
            GCObject *seq = v_ptr(ARG(0));
            if (seq->tt == T_LIST) {
                List *l = (List *)seq;
                if (l->size >= 32) {
                    int64_t sum_out = 0;
                    if (::pyl::simd::sum_int48_values(l->items, l->size, init, &sum_out))
                        return v_int48(sum_out);
                } else {
                    int64_t s = init;
                    bool ok = true;
                    for (uint32_t i = 0; i < l->size; i++) {
                        Value e = l->items[i];
                        if (!v_is_int(e)) {
                            ok = false;
                            break;
                        }
                        s += v_int(e);
                        if (!i_fits48(s)) {
                            ok = false;
                            break;
                        }
                    }
                    if (ok)
                        return v_int48(s);
                }
            } else if (seq->tt == T_TUPLE) {
                Tuple *t = (Tuple *)seq;
                if (t->len >= 32) {
                    int64_t sum_out = 0;
                    if (::pyl::simd::sum_int48_values(t->items, t->len, init, &sum_out))
                        return v_int48(sum_out);
                } else {
                    int64_t s = init;
                    bool ok = true;
                    for (uint32_t i = 0; i < t->len; i++) {
                        Value e = t->items[i];
                        if (!v_is_int(e)) {
                            ok = false;
                            break;
                        }
                        s += v_int(e);
                        if (!i_fits48(s)) {
                            ok = false;
                            break;
                        }
                    }
                    if (ok)
                        return v_int48(s);
                }
            } else if (seq->tt == T_RANGE) {
                Range *r = (Range *)seq;
                uint64_t cnt = range_count(r);
                if (cnt <= (1ull << 32)) {
                    __int128 c = (__int128)cnt;
                    __int128 sum = c * (2 * (__int128)r->start + (c - 1) * (__int128)r->step) / 2;
                    __int128 tot = (__int128)init + sum;
                    if (tot >= (__int128)INT64_MIN && tot <= (__int128)INT64_MAX)
                        return pyl_int(vm, (int64_t)tot);
                }
            }
        }
    }
    RootScope scope(vm);
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    Value acc = nargs >= 2 ? ARG(1) : v_int48(0);
    Root<Value> lpacc(RootLocalTag{}, vm, acc); // kw 查询与 getiter 可重入搬迁：累加器随 Root<Value> 更新（H24）
    if (KW()) {
        Value kv = VAL_UNDEF;
        Root<Value> lpkv(RootLocalTag{}, vm, kv);
        Str *skey = pyl_str_c(vm, "start");
        bool kw_start = dict_get_str(vm, ::pyl::root_arg(vm, KW()), skey, &kv);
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
            if (!str_eq((Str *)v_ptr(kk), pyl_str_c(vm, "start")))
                pyl_error(vm, EXC_TYPE, "sum() got an unexpected keyword argument '%s'", ((Str *)v_ptr(kk))->data);
        }
        if (kw_start) {
            if (nargs >= 2)
                pyl_error(vm, EXC_TYPE, "sum() got multiple values for argument 'start'");
            acc = kv;
        }
    }
    int mode = v_is_int(acc) ? 1 : (v_is_double(acc) ? 2 : 0);
    __int128 is = mode == 1 ? v_int(acc) : 0;
    double hi = mode == 2 ? v_dbl(acc) : 0.0, lo = 0.0; // CompensatedSum：hi 累加值、lo 丢失低位补偿
    if (mode == 1 && v_is_ptr(ARG(0))) {
        GCObject *seq = v_ptr(ARG(0));
        if (seq->tt == T_LIST && ((List *)seq)->size >= 32) {
            int64_t sum_out = 0;
            if (::pyl::simd::sum_int48_values(((List *)seq)->items, ((List *)seq)->size, (int64_t)is, &sum_out))
                return v_int48(sum_out);
        } else if (seq->tt == T_TUPLE && ((Tuple *)seq)->len >= 32) {
            int64_t sum_out = 0;
            if (::pyl::simd::sum_int48_values(((Tuple *)seq)->items, ((Tuple *)seq)->len, (int64_t)is, &sum_out))
                return v_int48(sum_out);
        } else if (seq->tt == T_RANGE) {
            Range *r = (Range *)seq;
            uint64_t cnt = range_count(r);
            // 等差求和闭式：cnt*(2*start+(cnt-1)*step)/2；仅 cnt<=2^32 防 __int128 溢出，越界/超 i64 回退通用循环
            if (cnt <= (1ull << 32)) {
                __int128 c = (__int128)cnt;
                __int128 sum = c * (2 * (__int128)r->start + (c - 1) * (__int128)r->step) / 2;
                __int128 tot = is + sum;
                if (tot >= (__int128)INT64_MIN && tot <= (__int128)INT64_MAX)
                    return pyl_int(vm, (int64_t)tot);
            }
        } else if (seq->tt == T_BYTES || seq->tt == T_BYTEARRAY) {
            const uint8_t *p = v_bl_data(ARG(0));
            uint32_t n = v_bl_len(ARG(0));
            int64_t s = 0;
            for (uint32_t i = 0; i < n; i++)
                s += p[i];
            __int128 tot = is + (__int128)s;
            if (tot >= -((__int128)1 << 47) && tot <= ((__int128)1 << 47) - 1)
                return v_int48((int64_t)tot);
        }
    }
    Value it = pyl_getiter(vm, ARG(0)), v;
    Root<Value> lpit(RootLocalTag{}, vm, it); // 迭代器跨元素运算重入自动更新
    RootScope::Slot pin_acc = scope.slot(acc); // 累加器槽：换值不换槽
    const bool sum_nat = v_is_ptr(it) && v_ptr(it)->tt == T_NATITER;
    while (true) {
        if (sum_nat) {
            if (!natiter_next(vm, it, &v))
                break;
        } else if (!pyl_iternext(vm, it, &v)) {
            break;
        }
        bool from_int = false; // 本轮由整数快路径回落（CPython：其后结果若已是 float，接续浮点补偿路径）
        if (mode == 1) {
            __int128 b;
            if (v_is_int(v))
                b = v_int(v);
            else if (v == VAL_TRUE)
                b = 1;
            else if (v == VAL_FALSE)
                b = 0;
            else
                b = 0, mode = 0; // 异类元素
            __int128 ns = is + b;
            if (mode == 1 && !i_fits48((int64_t)ns))
                mode = 0; // 越界：is 仍是 int48，交 pyl_arith 晋升
            else if (mode == 1) {
                is = ns;
                continue;
            }
            acc = v_int48((int64_t)is);
            scope.set(pin_acc, acc);
            from_int = true;
        } else if (mode == 2) {
            double x;
            if (v_is_double(v))
                x = v_dbl(v);
            else if (v_is_int(v))
                x = (double)v_int(v);
            else if (v == VAL_TRUE)
                x = 1.0;
            else if (v == VAL_FALSE)
                x = 0.0;
            else if (v_is_bigint(v) || (v_is_ptr(v) && v_ptr(v)->tt == T_INT64))
                x = v_as_double(vm, v); // CPython PyLong_Check：整数一律转 double 入补偿累加（超界抛 OverflowError）
            else
                x = 0.0, mode = 0; // 其它类型：回落通用（pyl_arith 做运算符分派）
            if (mode == 2) {
                double t = hi + x; // cs_add（Neumaier）：大者减和加小者，得丢失的低位
                lo += (fabs(hi) >= fabs(x)) ? (hi - t) + x : (x - t) + hi;
                hi = t;
                continue;
            }
            // cs_to_double：补偿非零且有限才并回（NaN/inf 不污染结果）
            acc = v_dblv((lo != 0.0 && std::isfinite(lo)) ? hi + lo : hi);
            scope.set(pin_acc, acc);
        }
        acc = pyl_arith(vm, OP_ADD, scope.get(pin_acc), v); // iternext 可能搬迁累加器
        scope.set(pin_acc, acc);
        // CPython builtin_sum 的两个快路径是顺序的两段
        if (from_int && v_is_double(acc)) {
            mode = 2;
            hi = v_dbl(acc);
            lo = 0.0;
        }
    }
    if (mode == 1)
        return v_int48((int64_t)is); // 恒在 int48 域内
    if (mode == 2)
        return v_dblv((lo != 0.0 && std::isfinite(lo)) ? hi + lo : hi);
    // 通用路径：收尾那次 pyl_iternext 抛 StopIteration 前会跑 GC，acc 局部可能已陈旧
    return scope.get(pin_acc);
}
static inline bool fast_truthy(VM &vm, Value v) {
    if (v == VAL_TRUE)
        return true;
    if (v == VAL_FALSE || v == VAL_NONE)
        return false;
    if (v_is_int(v))
        return v_int(v) != 0;
    if (v_is_double(v))
        return v_dbl(v) != 0.0;
    return pyl_truthy(vm, v);
}
static Value n_any(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value seq = ARG(0);
    if (v_is_ptr(seq)) {
        uint8_t tt = v_ptr(seq)->tt;
        if (tt == T_LIST) {
            Root<Value> lp(RootLocalTag{}, vm, seq);
            for (uint32_t i = 0;; i++) {
                List *l = (List *)v_ptr(seq);
                if (i >= l->size)
                    return VAL_FALSE;
                if (fast_truthy(vm, l->items[i]))
                    return VAL_TRUE;
            }
        }
        if (tt == T_TUPLE) {
            Root<Value> lp(RootLocalTag{}, vm, seq);
            uint32_t n = ((Tuple *)v_ptr(seq))->len;
            for (uint32_t i = 0; i < n; i++) {
                if (fast_truthy(vm, ((Tuple *)v_ptr(seq))->items[i]))
                    return VAL_TRUE;
            }
            return VAL_FALSE;
        }
    }
    RootScope scope(vm);
    Value it = pyl_getiter(vm, seq), v;
    Root<Value> lpit(RootLocalTag{}, vm, it);
    while (true) {
        if (!pyl_iternext(vm, it, &v))
            break;
        if (fast_truthy(vm, v))
            return VAL_TRUE;
    }
    return VAL_FALSE;
}
static Value n_all(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value seq = ARG(0);
    if (v_is_ptr(seq)) {
        uint8_t tt = v_ptr(seq)->tt;
        if (tt == T_LIST) {
            Root<Value> lp(RootLocalTag{}, vm, seq);
            for (uint32_t i = 0;; i++) {
                List *l = (List *)v_ptr(seq);
                if (i >= l->size)
                    return VAL_TRUE;
                if (!fast_truthy(vm, l->items[i]))
                    return VAL_FALSE;
            }
        }
        if (tt == T_TUPLE) {
            Root<Value> lp(RootLocalTag{}, vm, seq);
            uint32_t n = ((Tuple *)v_ptr(seq))->len;
            for (uint32_t i = 0; i < n; i++) {
                if (!fast_truthy(vm, ((Tuple *)v_ptr(seq))->items[i]))
                    return VAL_FALSE;
            }
            return VAL_TRUE;
        }
    }
    RootScope scope(vm);
    Value it = pyl_getiter(vm, seq), v;
    Root<Value> lpit(RootLocalTag{}, vm, it);
    while (true) {
        if (!pyl_iternext(vm, it, &v))
            break;
        if (!fast_truthy(vm, v))
            return VAL_FALSE;
    }
    return VAL_TRUE;
}
static Value n_zip(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    bool strict = false;
    // kw 由调用方保活但本函数持裸 Dict*：strict 的真值判定可跑 __bool__（搬迁 GC），
    // 之后继续按旧 kw->entries 遍历即悬垂。跨判定从根槽重取。
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    if (KW() && KW()->esize) {
        for (uint32_t i = 0; i < KW()->esize; i++) { // nogc: 键/值只读名与真值，不入新容器
            Value k, kv;
            {
                NoGCGuard ng(vm);
                Dict *kwc = KW().raw(ng);
                k = kwc->entries[i].k;
                kv = kwc->entries[i].v;
            }
            if (k == VAL_UNDEF)
                continue;
            if (v_is_ptr(k) && v_ptr(k)->tt == T_STR && str_eq((Str *)v_ptr(k), pyl_str_c(vm, "strict"))) {
                strict = pyl_truthy(vm, kv); // 非常规真值对象走 __bool__（CPython PyObject_IsTrue 同型）
            } else {
                Str *sn = v_is_ptr(k) && v_ptr(k)->tt == T_STR ? (Str *)v_ptr(k) : nullptr;
                pyl_error(vm, EXC_TYPE, "zip() got an unexpected keyword argument '%.*s'", sn ? (int)sn->len : 1,
                          sn ? sn->data : "?");
            }
        }
    }
    if (nargs > SCRATCH_MAX_N)
        pyl_error(vm, EXC_TYPE, "zip() too many iterables");
    ScratchMem isc;
    const size_t nit = (size_t)nargs;
    void *zmem = nit ? isc.get(vm, nit * sizeof(Value) + nit * sizeof(uint32_t)) : nullptr;
    Value *iters = (Value *)zmem;
    uint32_t *zslots = (uint32_t *)((char *)zmem + nit * sizeof(Value));
    RootScope s(vm);
    for (int i = 0; i < nargs; i++) { // 后位 __iter__ 可搬迁先建迭代器：根槽存真相
        iters[i] = pyl_getiter(vm, ARG(i));
        zslots[i] = s.slot(iters[i]).idx;
    }
    for (int i = 0; i < nargs; i++)
        iters[i] = s.get(RootScope::Slot{zslots[i]}); // 重取
    Value r = nat_make(vm, 3, strict ? 1 : 0, VAL_NONE, VAL_NONE, nargs, iters);
    isc.release(vm);
    return r;
}

// super([cls[, obj]])：零参/单参/两参
static Value n_super(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Type *cls = nullptr;
    Value obj = VAL_NONE;
    Value bind = VAL_UNDEF; // 经本代理取到的方法绑定到谁；VAL_UNDEF = 绑定到 obj（常规）
    if (nargs >= 2) {
        if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_TYPE))
            pyl_error(vm, EXC_TYPE, "super() argument 1 must be a class");
        cls = (Type *)v_ptr(ARG(0));
        obj = ARG(1);
    } else {
        bool explicit_cls = false;
        if (nargs == 1) {
            if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_TYPE))
                pyl_error(vm, EXC_TYPE, "super() argument 1 must be a class");
            cls = (Type *)v_ptr(ARG(0));
            explicit_cls = true;
        }
        // 零参/单参：当前帧首参 self（实例）或 cls（类）；零参时起点类 = 持有当前执行函数的类
        Frame *ci = vm.co->ci;
        Value self = ci->base ? ci->base[0] : VAL_NONE;
        Type *t = nullptr;  // 第一搜索范围：首参的类型（实例的类型 / 首参类自己）
        Type *t2 = nullptr; // 第二搜索范围：首参的元类（仅首参是类时有）
        if (v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE)
            t = ((Instance *)v_ptr(self))->type;
        else if (v_is_ptr(self) && v_ptr(self)->tt == T_TYPE) {
            t = (Type *)v_ptr(self);
            t2 = t->meta ? t->meta : vm.prim_types[PK_TYPE];
        } else if (!explicit_cls) {
            pyl_error(vm, EXC_RUNTIME, "super(): no self in current frame (use super(Cls, obj))");
        }
        Str *mname = (ci->proto && ci->proto->name) ? ci->proto->name : nullptr;
        if (t) {
            obj = self;
            if (explicit_cls) {
                auto in_mro = [](Type *scope, Type *target) -> bool {
                    for (uint32_t i = 0; i < scope->nmro; i++)
                        if (scope->mro[i] == target)
                            return true;
                    return false;
                };
                if (!in_mro(t, cls) && t2 && in_mro(t2, cls)) {
                    obj = v_ptrv(t2);
                    if (mname && !str_eq(mname, pyl_str_c(vm, "__new__")))
                        bind = self;
                }
            } else {
                Value curfn = ci->func ? *ci->func : VAL_NONE; // 当前执行 Function
                cls = t;                                       // 回退
                // 在 scope 的 MRO 上找"字典里以 mname 存着 curfn"的类。
                auto holder = [&](Type *scope) -> Type * {
                    if (!(mname && v_is_ptr(curfn) && v_ptr(curfn)->tt == T_FUNCTION))
                        return nullptr;
                    for (uint32_t i = 0; i < scope->nmro; i++) {
                        Dict *d = scope->mro[i]->dict;
                        Value v;
                        if (d && dict_get_str(vm, ::pyl::root_arg(vm, d), mname, &v)) {
                            bool same = v == curfn;
                            if (!same && v_is_ptr(v) && v_ptr(v)->tt == T_WRAPPER)
                                same = ((Wrapper *)v_ptr(v))->a == curfn;
                            if (same)
                                return scope->mro[i];
                        }
                    }
                    return nullptr;
                };
                Type *h = holder(t);
                if (h) {
                    cls = h; // 定义在首参类（或其基类）里：obj = 首参（__new__(cls) / classmethod）
                } else if (t2 && (h = holder(t2))) {
                    // 定义在首参的元类 M 里：obj = M 本身
                    cls = h;
                    obj = v_ptrv(t2);
                    if (mname && !str_eq(mname, pyl_str_c(vm, "__new__")))
                        bind = self;
                }
            }
        }
    }
    Super *sp = (Super *)gc_alloc(vm, T_SUPER, sizeof(Super)); // gc_alloc 不清零：字段逐一初始化
    sp->cls = cls;
    sp->obj = obj;
    sp->bind = bind;
    // Super 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：cls/obj/bind 可为幼年引用（审计-11 C2）
    gc_barrier(vm, (GCObject *)sp, v_ptrv(sp->cls));
    gc_barrier(vm, (GCObject *)sp, sp->obj);
    gc_barrier(vm, (GCObject *)sp, sp->bind);
    return v_ptrv(sp);
}

// ---------------- 反射与动态执行内建 ----
// dir / globals / vars / ascii / assert_ / compile / eval / exec。

// 当前脚本调用方的模块 env dict。
Dict *caller_env(VM &vm) {
    for (Frame *ci = vm.co->ci; ci; ci = ci->prev) {
        if (!ci->func || !v_is_ptr(*ci->func) || v_ptr(*ci->func)->tt != T_FUNCTION)
            continue;
        Function *fn = (Function *)v_ptr(*ci->func);
        if (fn->nupvals < 1 || !fn->upvals[0])
            continue;
        Value ev = *fn->upvals[0]->slot;
        if (v_is_ptr(ev) && v_ptr(ev)->tt == T_DICT)
            return (Dict *)v_ptr(ev);
    }
    return nullptr;
}

static Value n_globals(VM &vm, uint32_t, int nargs, Handle<Dict>) {
    NARGC(nargs, 0);
    Dict *env = caller_env(vm);
    if (!env)
        pyl_error(vm, EXC_RUNTIME, "globals(): no module environment in scope");
    return v_ptrv(env);
}

static Value n_locals(VM &vm, uint32_t, int nargs, Handle<Dict>) {
    NARGC(nargs, 0);
    Frame *ci = nullptr;
    for (Frame *f = vm.co->ci; f; f = f->prev) {
        if (f->func && v_is_ptr(*f->func) && v_ptr(*f->func)->tt == T_FUNCTION && f->proto) {
            ci = f;
            break;
        }
    }
    if (!ci || (ci->proto->name && ci->proto->name->len == 8 && memcmp(ci->proto->name->data, "<module>", 8) == 0)) {
        Dict *env = caller_env(vm);
        if (!env)
            pyl_error(vm, EXC_RUNTIME, "locals(): no module environment in scope");
        return v_ptrv(pyl_new_mappingproxy(vm, env));
    }
    Proto *p = ci->proto;
    uint32_t off = 0;
    if (ci->saved_pc && p->code && ci->saved_pc >= p->code) {
        uint32_t raw = (uint32_t)(ci->saved_pc - p->code);
        off = raw > 0 ? raw - 1 : 0;
    }
    Dict *d = pyl_new_dict(vm);
    if (!p->varnames || !p->localvars) {
        for (uint32_t i = 0; i < p->nparam_names && i < p->maxstack; i++) {
            Value v = ci->base[i];
            if (v != VAL_UNDEF)
                dict_set_str(vm, ::pyl::root_arg(vm, d), p->param_names[i], v);
        }
    } else {
        for (uint32_t i = 0; i < p->nlocalvars; i++) {
            const ProtoLocalVar &lv = p->localvars[i];
            if (lv.name >= p->nvarnames)
                continue;
            if (off < lv.start || off >= lv.end)
                continue;
            if (lv.reg >= p->maxstack)
                continue;
            Value v = ci->base[lv.reg];
            if (v == VAL_UNDEF)
                continue;
            dict_set_str(vm, ::pyl::root_arg(vm, d), p->varnames[lv.name], v);
        }
    }
    return v_ptrv(pyl_new_mappingproxy(vm, d));
}

// vars([obj])：无参≡globals
static Value n_vars(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs == 0) {
        Dict *env = caller_env(vm);
        if (!env)
            pyl_error(vm, EXC_RUNTIME, "vars(): no module environment in scope");
        return v_ptrv(env);
    }
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "vars() takes at most 1 argument");
    Value v = ARG(0);
    if (v_is_ptr(v)) {
        GCObject *o = v_ptr(v);
        if (o->tt == T_INSTANCE) {
            // 经正常属性协议取 __dict__：尊重实例/类的 __getattribute__ 与 __dict__ 覆盖
            Value dv = pyl_getattr(vm, v, pyl_str_c(vm, "__dict__"));
            if (!(v_is_ptr(dv) && v_ptr(dv)->tt == T_DICT))
                pyl_error(vm, EXC_TYPE, "vars() argument must have __dict__");
            return dv;
        }
        if (o->tt == T_MODULE)
            return v_ptrv(((Module *)o)->globals);
        if (o->tt == T_TYPE) {
            Type *t = (Type *)o;
            if (!t->dict) {
                t->dict = pyl_new_dict(vm);
                gc_barrier(vm, o, v_ptrv(t->dict)); // 首建边屏障（同上）
            }
            // vars(cls) 与 cls.__dict__ 同型：只读视图（CPython mappingproxy），每次返回新对象
            return v_ptrv(pyl_new_mappingproxy(vm, t->dict));
        }
    }
    pyl_error(vm, EXC_TYPE, "vars() argument must have __dict__");
}

// dir(obj)：聚合各命名面键为排序去重 List。
static void dir_collect(std::vector<Value> &out, Dict *d) {
    if (!d)
        return;
    for (uint32_t i = 0; i < d->esize; i++) {
        Value k = d->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        if (!(v_is_ptr(k) && v_ptr(k)->tt == T_STR))
            continue;
        out.push_back(k);
    }
}
static bool dir_str_lt(Value a, Value b) {
    Str *x = (Str *)v_ptr(a);
    Str *y = (Str *)v_ptr(b);
    uint32_t n = x->len < y->len ? x->len : y->len;
    int c = memcmp(x->data, y->data, n);
    return c ? c < 0 : x->len < y->len;
}
static Value n_dir(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE,
                  "dir() takes exactly 1 argument (no-argument form unsupported: no locals to enumerate)");
    Value v = ARG(0);
    std::vector<Value> ks;
    if (v_is_ptr(v)) {
        GCObject *o = v_ptr(v);
        if (o->tt == T_INSTANCE) {
            pyl_materialize_lazy_traceback(vm, v);
            pyl_inst_materialize(vm, ARG(0)); // dir() 需要合并实例属性：先物化（幂等）
            Instance *in = (Instance *)v_ptr(ARG(0));
            dir_collect(ks, in->attrs);
            for (uint32_t i = 0; i < in->type->nmro; i++)
                dir_collect(ks, in->type->mro[i]->dict);
        } else if (o->tt == T_TYPE) {
            Type *t = (Type *)o;
            for (uint32_t i = 0; i < t->nmro; i++)
                dir_collect(ks, t->mro[i]->dict);
            if (t->prim_kind != 0xFF) { // prim 类型对象：实例方法表 + 类方法 dict
                dir_collect(ks, vm.method_tables[t->prim_kind]);
                if (vm.prim_types[t->prim_kind])
                    dir_collect(ks, vm.prim_types[t->prim_kind]->dict);
            }
        } else if (o->tt == T_MODULE) {
            dir_collect(ks, ((Module *)o)->globals);
        } else if (o->tt == T_FUNCTION) {
            dir_collect(ks, ((Function *)o)->attrs); // 函数属性字典（方法表由下方内建值分支收）
        }
    }
    { // 内建值：方法表 + prim 类型类方法（int/float 无方法表则空——注册面子集）
        PrimKind k = pyl_prim_kind(vm, v);
        if (k != PK_NONE &&
            !(v_is_ptr(v) && (v_ptr(v)->tt == T_INSTANCE || v_ptr(v)->tt == T_TYPE || v_ptr(v)->tt == T_MODULE))) {
            dir_collect(ks, vm.method_tables[k]);
            if (vm.prim_types[k])
                dir_collect(ks, vm.prim_types[k]->dict);
        }
    }
    std::sort(ks.begin(), ks.end(), dir_str_lt);
    List *out = pyl_new_list(vm);
    for (size_t i = 0; i < ks.size(); i++) {
        if (i && dir_str_lt(ks[i - 1], ks[i]) == false && dir_str_lt(ks[i], ks[i - 1]) == false)
            continue;
        list_push(vm, out, ks[i]);
    }
    return v_ptrv(out);
}

// ascii(obj)：repr 后非 ASCII 码点转义（\xXX / \uXXXX / \UXXXXXXXX 小写十六进制，CPython 同形）
static Value n_ascii(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Str *r = pyl_repr(vm, ARG(0));
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb); // 异常长跳自动反注册并释放缓冲（M14）
    uint32_t i = 0;
    while (i < r->len) {
        uint32_t adv;
        uint32_t cp = pyl_utf8_get((const uint8_t *)r->data + i, r->len - i, &adv);
        if (cp < 0x80) {
            sb.putc1(vm, r->data[i]);
        } else if (cp < 0x100) {
            sb.printfmt(vm, "\\x%02x", cp);
        } else if (cp < 0x10000) {
            sb.printfmt(vm, "\\u%04x", cp);
        } else {
            sb.printfmt(vm, "\\U%08x", cp);
        }
        i += adv;
    }
    Value _sb_r = v_ptrv(sb.finish(vm, false));
    return _sb_r;
}

// assert_(v[, msg])——Lua assert 函数语义（Python 生态口径）。
static Value n_assert(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    if (pyl_truthy(vm, ARG(0)))
        return ARG(0);
    if (nargs >= 2 && !v_is_none(ARG(1))) {
        Value m = ARG(1);
        Value base;
        if (v_is_ptr(m) && v_ptr(m)->tt == T_INSTANCE &&
            dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "BaseException"), &base) &&
            isinstance_impl(vm, m, base)) {
            pyl_throw(vm, m); // Lua：错误值原样上抛（m 驻调用方实参区=已生根）
        }
        Str *s = pyl_strvalue(vm, m);
        pyl_error(vm, EXC_ASSERT, "%s", s->data);
    }
    pyl_error(vm, EXC_ASSERT, "assertion failed!");
}

// 编译失败 → 脚本层 SyntaxError（_prelude 类；pyl_compile 已打 stderr 诊断，异常只携粗粒度消息）。
static void raise_syntax(VM &vm, const char *chunk) {
    Value cls;
    if (dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "SyntaxError"), &cls) && v_is_ptr(cls) &&
        v_ptr(cls)->tt == T_TYPE) {
        char msg[96];
        snprintf(msg, sizeof msg, "invalid syntax (%s)", chunk);
        Value arg = v_ptrv(pyl_str_c(vm, msg));
        Value exc = pyl_call(vm, cls, &arg, 1);
        pyl_throw(vm, exc);
    }
    pyl_error(vm, EXC_VALUE, "SyntaxError: compilation failed (%s)", chunk);
}

// eval/exec 公共段：源（str 按 mode 即时编译 / 编译产物函数校验）+ env 解析（globals 须 dict，缺省=调用方模块 env；无
// locals 参数——Proto 无局部名表，公开差异记档）。GC：gc_alloc 不触发回收（回收仅在显式 gc_check 点）——proto/fn/env 间的
// C 局部窗口安全；pyl_call 压参后 fn 及其引用链驻栈生根
static Proto *eval_src_or_fn(VM &vm, Value srcv, bool eval_mode, const char *chunk) {
    if (v_is_ptr(srcv) && v_ptr(srcv)->tt == T_STR) {
        Str *src = (Str *)v_ptr(srcv);
        std::string source(src->data, src->len);
        if (eval_mode) {
            // 行尾注释需要换行才能不吞右括号；无注释时保持原单行包裹（错误行号/文案与旧golden一致）。
            const bool tail_comment = !source.empty() && source.back() != '\n' && source.find('#') != std::string::npos;
            source = "return (" + source + (tail_comment ? "\n)" : ")");
        }
        return pyl_compile(vm, source.data(), (uint32_t)source.size(), chunk, "__main__", eval_mode);
    }
    if (v_is_ptr(srcv) && v_ptr(srcv)->tt == T_FUNCTION) {
        Function *fn = (Function *)v_ptr(srcv);
        // 仅收编译产物（模块顶层闭包 nupvals==1）：普通用户函数 proto 可有额外捕获 upval，pyl_make_module_fn 造 1-upval
        // 壳执行会 OOB 读
        if (fn->nupvals != 1 || !fn->p || fn->p->nupvals != 1)
            pyl_error(vm, EXC_TYPE, "argument must be a compiled chunk or str");
        return fn->p;
    }
    pyl_error(vm, EXC_TYPE, "argument must be a str or compiled chunk");
}
static Dict *eval_env(VM &vm, Value gv) {
    if (v_is_none(gv)) {
        Dict *env = caller_env(vm);
        if (!env)
            pyl_error(vm, EXC_RUNTIME, "no module environment in scope");
        return env;
    }
    if (!(v_is_ptr(gv) && v_ptr(gv)->tt == T_DICT))
        pyl_error(vm, EXC_TYPE, "globals must be a dict");
    return (Dict *)v_ptr(gv);
}

// compile(source, filename, mode) → 零参模块函数（env=新空 dict；eval/exec 以"同一 Proto 换 env 重建"复执行——code 对象
// env 无关性）。三参必填（CPython 同型签名）。mode：'exec' / 'eval'（单表达式）/ 'single'（≡exec，REPL 交互语义不提供）
static Value n_compile(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 3);
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "compile() filename must be a str");
    if (!(v_is_ptr(ARG(2)) && v_ptr(ARG(2))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "compile() mode must be a str");
    const char *chunk = ((Str *)v_ptr(ARG(1)))->data;
    const char *mode = ((Str *)v_ptr(ARG(2)))->data;
    bool is_eval = !strcmp(mode, "eval");
    if (!is_eval && strcmp(mode, "exec") && strcmp(mode, "single"))
        pyl_error(vm, EXC_VALUE, "compile() mode must be 'exec', 'eval' or 'single'");
    Proto *p = eval_src_or_fn(vm, ARG(0), is_eval, chunk);
    if (!p)
        raise_syntax(vm, chunk);
    // p 与 env 到入闭包（pyl_make_module_fn）之间只有分配——不是 GC 点，无需 pin
    Dict *env = pyl_new_dict(vm);
    Value r = pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env));
    return r;
}

// eval(src|fn[, globals])——单表达式求值，返回表达式值
static Value n_eval(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "eval() takes at most 2 arguments (locals not supported)");
    Proto *p = eval_src_or_fn(vm, ARG(0), true, "<string>");
    if (!p)
        raise_syntax(vm, "<string>");
    RootScope scope(vm);
    // p 跨 eval_env（实参映射的拷贝可重入）；env 跨下面的脚本调用
    scope.pin(v_ptrv(p));
    Dict *env = eval_env(vm, nargs >= 2 ? ARG(1) : VAL_NONE);
    scope.pin(v_ptrv(env));
    Value r = pyl_call(vm, pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env)), nullptr, 0);
    return r;
}

// exec(src|fn[, globals])——语句执行，弃返回值（CPython 同返 None）
static Value n_exec(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "exec() takes at most 2 arguments (locals not supported)");
    Proto *p = eval_src_or_fn(vm, ARG(0), false, "<string>");
    if (!p)
        raise_syntax(vm, "<string>");
    RootScope scope(vm);
    // p 跨 eval_env（实参映射的拷贝可重入）；env 跨下面的脚本调用
    scope.pin(v_ptrv(p));
    Dict *env = eval_env(vm, nargs >= 2 ? ARG(1) : VAL_NONE);
    scope.pin(v_ptrv(env));
    pyl_call(vm, pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env)), nullptr, 0);
    return VAL_NONE;
}

// breakpoint() / sys.breakpointhook：PYTHONBREAKPOINT=0 关闭；否则调用 breakpointhook(*args, **kwds)
static Value n_breakpoint(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    const char *bp = getenv("PYTHONBREAKPOINT");
    if (bp && strcmp(bp, "0") == 0)
        return VAL_NONE;
    Value sv;
    if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "sys"), &sv) || !v_is_ptr(sv) ||
        v_ptr(sv)->tt != T_MODULE)
        return VAL_NONE;
    Value hook;
    if (!dict_get_str(vm, ::pyl::root_arg(vm, ((Module *)v_ptr(sv))->globals), pyl_str_c(vm, "breakpointhook"), &hook))
        return VAL_NONE;
    Value *args = nargs > 0 ? &vm.co->vs.slots[args_base] : nullptr;
    return pyl_call_kw(vm, hook, args, (uint32_t)nargs, kw);
}
Value sy_breakpointhook(VM &vm, uint32_t, int, Handle<Dict>) {
    Str *modname = pyl_str_c(vm, "pdb");
    Root<Value> pmod(vm, v_ptrv(modname)); // import 全程可能跑脚本/GC
    Module *m = pyl_import_module(vm, modname);
    Value f;
    if (!m || !dict_get_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "set_trace"), &f))
        return VAL_NONE;
    return pyl_call(vm, f, nullptr, 0);
}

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
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), mkey, &mkv)) {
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
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "encoding"), &enc)) {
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
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "errors"), &enc)) {
            if (v_is_ptr(enc) && v_ptr(enc)->tt == T_STR)
                errs_v = enc;
            else if (!v_is_none(enc))
                pyl_error(vm, EXC_TYPE, "open() errors must be str or None");
        }
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "buffering"), &enc)) {
            int64_t bval = 0;
            // L17：buffering 必须是整数（含 bool/Int64）；拒绝任意堆对象/None
            if (!v_as_int64(vm, enc, &bval))
                pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, enc));
            if (bval < -1)
                pyl_error(vm, EXC_VALUE, "invalid buffering size");
        }
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "newline"), &enc)) {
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
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "closefd"), &enc)) {
            if (enc == VAL_FALSE)
                pyl_error(vm, EXC_VALUE, "can't use a file path and closefd=False");
        }
        if (dict_get_str(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "opener"), &enc) && !v_is_none(enc))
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

// rt_class.cpp — 描述符三件套、type 原生默认实现、C3 MRO 与 __create_class__

#include "runtime_internal.h"

namespace pyl {

// ---------------- 描述符三件套（property/classmethod/staticmethod 真类型化轮） ----
// 构造：prim_type_call PK_* 承接（slice/range/type 同病理同修）。property([fget[, fset[, fdel[, doc]]]])
// 位置或 fget/fset/fdel/doc 关键字（不做可调用校验——CPython 同）；classmethod/staticmethod(func) 恰 1 参。
static uint8_t wkind_of_pk(uint8_t pk) {
    return pk == PK_PROPERTY      ? (uint8_t)W_PROPERTY
           : pk == PK_CLASSMETHOD ? (uint8_t)W_CLASSMETHOD
                                  : (uint8_t)W_STATICMETHOD;
}
// 载荷填充（构造与子类 __init__ 共用）：gc_alloc 不清零——四槽逐一写全。
// wv 是 Wrapper 的 Value 槽：Root<Value> 跟随搬迁，裸 Wrapper* w 在重入点（pyl_str_c 可分配、
// pyl_trygetattr 跑描述符/用户代码）之后一律是 from-space 旧地址，必须从 wv 重取。
static void descr_fill(VM &vm, Value &wv, uint32_t args_base, int nargs, Handle<Dict> kw, uint8_t pk) {
    Root<Value> pw(RootLocalTag{}, vm, wv);
    Wrapper *w = (Wrapper *)v_ptr(wv);
    w->a = VAL_NONE;
    w->b = VAL_NONE;
    w->c = VAL_NONE;
    w->d = VAL_NONE;
    if (pk == PK_PROPERTY) {
        if (nargs > 4)
            pyl_error(vm, EXC_TYPE, "property expected at most 4 arguments, got %d", nargs);
        if (nargs >= 1)
            w->a = ARG(0);
        if (nargs >= 2)
            w->b = ARG(1);
        if (nargs >= 3)
            w->c = ARG(2);
        if (nargs >= 4)
            w->d = ARG(3);
        if (kw && kw->elive) {
            // 🔴不得 static：KS 只留名/位置，槽指针按当前 w 现算（GC 搬迁后旧 &w->a 全部失效）
            const struct {
                const char *name = nullptr;
                int pos;
            } KS[] = {{"fget", 0}, {"fset", 1}, {"fdel", 2}, {"doc", 3}};
            for (uint32_t i = 0;; i++) { // 每轮按现态取（上一轮 pyl_str_c 可能已搬迁）
                Value k = VAL_UNDEF;
                {
                    NoGCGuard ng(vm);
                    Dict *kwc = kw.raw(ng);
                    if (!kwc || i >= kwc->esize)
                        break;
                    k = kwc->entries[i].k;
                }
                if (k == VAL_UNDEF)
                    continue;
                if (!(v_is_ptr(k) && v_ptr(k)->tt == T_STR))
                    pyl_error(vm, EXC_TYPE, "keywords must be strings");
                bool hit = false;
                for (auto &e : KS) {
                    if (!str_eq((Str *)v_ptr(k), pyl_str_c(vm, e.name)))
                        continue;
                    if (e.pos < nargs) // 位置+关键字同槽：CPython multiple-values 同型
                        pyl_error(vm, EXC_TYPE, "property() got multiple values for argument '%s'", e.name);
                    Value v;
                    {
                        NoGCGuard ng(vm);
                        Dict *kwc = kw.raw(ng);
                        v = kwc->entries[i].v; // pyl_str_c 之后取现态（旧拷贝可能指向 from-space）
                    }
                    w = (Wrapper *)v_ptr(wv);
                    Value *slot = e.pos == 0 ? &w->a : e.pos == 1 ? &w->b : e.pos == 2 ? &w->c : &w->d;
                    *slot = v;
                    hit = true;
                    break;
                }
                if (!hit)
                    pyl_error(vm, EXC_TYPE, "'%s' is an invalid keyword argument for property()",
                              ((Str *)v_ptr(k))->data);
            }
        }
        w = (Wrapper *)v_ptr(wv);
        if (w->d == VAL_NONE && w->a != VAL_NONE) {
            Str *doc_name = pyl_str_c(vm, "__doc__"); // 可分配：取名后再从 wv 重取 w/fget
            w = (Wrapper *)v_ptr(wv);
            Value fget = w->a;
            Value docv;
            if (pyl_trygetattr(vm, fget, doc_name, &docv)) {
                w = (Wrapper *)v_ptr(wv);
                w->d = docv;
            }
        }
        w = (Wrapper *)v_ptr(wv);
        gc_barrier(vm, (GCObject *)w, w->a);
        gc_barrier(vm, (GCObject *)w, w->b);
        gc_barrier(vm, (GCObject *)w, w->c);
        gc_barrier(vm, (GCObject *)w, w->d);
        return;
    }
    const char *nm = pk == PK_CLASSMETHOD ? "classmethod" : "staticmethod";
    if (nargs == 0)
        pyl_error(vm, EXC_TYPE, "%s expected 1 argument, got 0", nm);
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "%s expected 1 argument, got %d", nm, nargs);
    if (kw && kw->elive)
        pyl_error(vm, EXC_TYPE, "%s() takes no keyword arguments", nm);
    w = (Wrapper *)v_ptr(wv);
    w->a = ARG(0);
    gc_barrier(vm, (GCObject *)w, w->a);
}
Value pyl_descr_construct(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint8_t pk) {
    Value wv = v_ptrv(gc_alloc(vm, T_WRAPPER, sizeof(Wrapper)));
    ((Wrapper *)v_ptr(wv))->kind = wkind_of_pk(pk);
    descr_fill(vm, wv, args_base, nargs, kw, pk);
    return wv;
}
// 描述符三类型方法面的 self 归一：子类实例 → 载荷 Wrapper；裸 Wrapper → 原值；其余报错
static Value descr_self(VM &vm, Value self, uint8_t pk, const char *mname) {
    if (v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE) {
        Instance *in = (Instance *)v_ptr(self);
        Value pl = inst_payload(in);
        if (in->type->payload_kind == pk && pl != VAL_UNDEF && v_is_ptr(pl) && v_ptr(pl)->tt == T_WRAPPER)
            return pl;
    } else if (v_is_ptr(self) && v_ptr(self)->tt == T_WRAPPER && ((Wrapper *)v_ptr(self))->kind == wkind_of_pk(pk)) {
        return self;
    }
    const char *tn = pk == PK_PROPERTY ? "property" : pk == PK_CLASSMETHOD ? "classmethod" : "staticmethod";
    pyl_error(vm, EXC_TYPE, "descriptor '%s' for '%s' objects doesn't apply to a '%s' object", mname, tn,
              pyl_type_name(vm, self));
    return VAL_NONE;
}
// 绑定方法（object.cpp bind_method 同构的本地形态——跨 TU 不导出）
static Value rt_bind_method(VM &vm, Value self, Value func) {
    Bound *b = (Bound *)gc_alloc(vm, T_BOUND, sizeof(Bound));
    b->self = self;
    b->func = func;
    gc_barrier(vm, (GCObject *)b, self); // OLD Bound → 幼年 self/func（审计-11 C2）
    gc_barrier(vm, (GCObject *)b, func);
    return v_ptrv(b);
}
static Value descr_field_user(VM &vm, uint32_t args_base) {
    Value cv = vm.co->vs.slots[args_base - 1]; // 被调槽（调用约定）——Native.user 携带槽位号/pk
    if (!v_is_ptr(cv) || v_ptr(cv)->tt != T_NATIVE)
        pyl_error(vm, EXC_RUNTIME, "internal: descriptor method without callee slot");
    return cv;
}
// property 字段读取（user 0/1/2/3 → fget/fset/fdel/__doc__）
static Value m_prop_field(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "unbound method property.fget() needs an argument");
    Value cv = descr_field_user(vm, args_base);
    int idx = (int)(uintptr_t)((Native *)v_ptr(cv))->user;
    Value self = descr_self(vm, ARG(0), PK_PROPERTY,
                            idx == 0   ? "fget"
                            : idx == 1 ? "fset"
                            : idx == 2 ? "fdel"
                                       : "__doc__");
    Wrapper *w = (Wrapper *)v_ptr(self);
    return idx == 0 ? w->a : idx == 1 ? w->b : idx == 2 ? w->c : w->d;
}
// @p.getter(f) / @p.setter(f) / @p.deleter(f)：返回新 property（子类保持同型——CPython property_copy 同）
static Value prop_copy(VM &vm, Value recv, Value fget, Value fset, Value fdel, Value doc) {
    if (v_is_ptr(recv) && v_ptr(recv)->tt == T_INSTANCE) {
        Value args[4] = {fget, fset, fdel, doc};
        return pyl_call(vm, v_ptrv(((Instance *)v_ptr(recv))->type), args, 4);
    }
    Wrapper *nw = (Wrapper *)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
    nw->kind = W_PROPERTY;
    nw->a = fget;
    nw->b = fset;
    nw->c = fdel;
    nw->d = doc;
    // Wrapper 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：四字段可为幼年引用（审计-11 C2）
    gc_barrier(vm, (GCObject *)nw, nw->a);
    gc_barrier(vm, (GCObject *)nw, nw->b);
    gc_barrier(vm, (GCObject *)nw, nw->c);
    gc_barrier(vm, (GCObject *)nw, nw->d);
    return v_ptrv(nw);
}
static Value m_prop_getter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "getter expected 1 argument, got %d", nargs < 1 ? 0 : nargs - 1);
    Value self = descr_self(vm, ARG(0), PK_PROPERTY, "getter");
    Wrapper *w = (Wrapper *)v_ptr(self);
    return prop_copy(vm, ARG(0), ARG(1), w->b, w->c, w->d);
}
static Value m_prop_setter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "setter expected 1 argument, got %d", nargs < 1 ? 0 : nargs - 1);
    Value self = descr_self(vm, ARG(0), PK_PROPERTY, "setter");
    Wrapper *w = (Wrapper *)v_ptr(self);
    return prop_copy(vm, ARG(0), w->a, ARG(1), w->c, w->d);
}
static Value m_prop_deleter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "deleter expected 1 argument, got %d", nargs < 1 ? 0 : nargs - 1);
    Value self = descr_self(vm, ARG(0), PK_PROPERTY, "deleter");
    Wrapper *w = (Wrapper *)v_ptr(self);
    return prop_copy(vm, ARG(0), w->a, w->b, ARG(1), w->d);
}
// __get__/__set__/__delete__ 直调（CPython slot wrapper 同型；缺访问器的文案名取 fget.__name__）
static const char *descr_fget_name(VM &vm, Wrapper *w) {
    if (v_is_ptr(w->a) && v_ptr(w->a)->tt == T_FUNCTION && ((Function *)v_ptr(w->a))->p->name)
        return ((Function *)v_ptr(w->a))->p->name->data;
    if (v_is_ptr(w->a) && v_ptr(w->a)->tt == T_NATIVE && ((Native *)v_ptr(w->a))->name)
        return ((Native *)v_ptr(w->a))->name->data;
    return nullptr;
}
static Value m_prop_du_get(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2 || nargs > 3)
        pyl_error(vm, EXC_TYPE, "__get__ expected 1 or 2 arguments, got %d", nargs < 1 ? 0 : nargs - 1);
    Value recv = ARG(0); // 子类实例：经类取值返回实例本身（CPython property.__get__(None, owner) 同型）
    Value self = descr_self(vm, ARG(0), PK_PROPERTY, "__get__");
    Wrapper *w = (Wrapper *)v_ptr(self);
    if (v_is_none(ARG(1)))
        return recv;
    if (w->a == VAL_NONE)
        pyl_error(vm, EXC_ATTRIBUTE, "property of '%s' object has no getter", pyl_type_name(vm, ARG(1)));
    Value args[1] = {ARG(1)};
    return pyl_call(vm, w->a, args, 1); // pyl_call 入口即挂根，nopin
}
static Value m_prop_du_set(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 3)
        pyl_error(vm, EXC_TYPE, "__set__ expected 2 arguments, got %d", nargs < 1 ? 0 : nargs - 1);
    Value self = descr_self(vm, ARG(0), PK_PROPERTY, "__set__");
    Wrapper *w = (Wrapper *)v_ptr(self);
    if (w->b == VAL_NONE) {
        const char *fn = descr_fget_name(vm, w);
        if (fn)
            pyl_error(vm, EXC_ATTRIBUTE, "property '%s' of '%s' object has no setter", fn, pyl_type_name(vm, ARG(1)));
        pyl_error(vm, EXC_ATTRIBUTE, "property of '%s' object has no setter", pyl_type_name(vm, ARG(1)));
    }
    Value args[2] = {ARG(1), ARG(2)};
    pyl_call(vm, w->b, args, 2);
    return VAL_NONE;
}
static Value m_prop_du_del(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "__delete__ expected 1 argument, got %d", nargs < 1 ? 0 : nargs - 1);
    Value self = descr_self(vm, ARG(0), PK_PROPERTY, "__delete__");
    Wrapper *w = (Wrapper *)v_ptr(self);
    if (w->c == VAL_NONE) {
        const char *fn = descr_fget_name(vm, w);
        if (fn)
            pyl_error(vm, EXC_ATTRIBUTE, "property '%s' of '%s' object has no deleter", fn, pyl_type_name(vm, ARG(1)));
        pyl_error(vm, EXC_ATTRIBUTE, "property of '%s' object has no deleter", pyl_type_name(vm, ARG(1)));
    }
    Value args[1] = {ARG(1)};
    pyl_call(vm, w->c, args, 1);
    return VAL_NONE;
}
// __isabstractmethod__：property 视 fget/fset/fdel 任一；classmethod/staticmethod 视 __func__（CPython getset 同型）
static Value m_descr_isabstract(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "unbound method __isabstractmethod__() needs an argument");
    Value cv = descr_field_user(vm, args_base);
    uint8_t pk = (uint8_t)(uintptr_t)((Native *)v_ptr(cv))->user;
    Value self = descr_self(vm, ARG(0), pk, "__isabstractmethod__");
    Wrapper *w = (Wrapper *)v_ptr(self);
    int ncheck = pk == PK_PROPERTY ? 3 : 1;
    for (int i = 0; i < ncheck; i++) {
        Value f = i == 0 ? w->a : i == 1 ? w->b : w->c;
        if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION && ((Function *)v_ptr(f))->attrs) {
            Value av;
            if (dict_get_str_internal(vm, ::pyl::root_arg(vm, ((Function *)v_ptr(f))->attrs),
                             pyl_str_c(vm, "__isabstractmethod__"), &av) &&
                v_truthy_raw(av))
                return VAL_TRUE;
        }
    }
    return VAL_FALSE;
}
// classmethod/staticmethod 字段与 __get__（user=pk）
static Value m_descr_func(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "unbound method __func__() needs an argument");
    Value cv = descr_field_user(vm, args_base);
    uint8_t pk = (uint8_t)(uintptr_t)((Native *)v_ptr(cv))->user;
    Value self = descr_self(vm, ARG(0), pk, "__func__");
    return ((Wrapper *)v_ptr(self))->a;
}
static Value m_descr_du_get(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Value cv = descr_field_user(vm, args_base);
    uint8_t pk = (uint8_t)(uintptr_t)((Native *)v_ptr(cv))->user;
    if (nargs < 2 || nargs > 3)
        pyl_error(vm, EXC_TYPE, "__get__ expected 1 or 2 arguments, got %d", nargs < 1 ? 0 : nargs - 1);
    Value self = descr_self(vm, ARG(0), pk, "__get__");
    Wrapper *w = (Wrapper *)v_ptr(self);
    if (wkind_of_pk(pk) == W_STATICMETHOD)
        return w->a; // staticmethod：原函数（CPython 同）
    // classmethod：绑定到 owner（owner 为空/None 时取 type(obj)——(None, None) 报 TypeError）
    Value obj = ARG(1);
    Value owner = nargs >= 3 ? ARG(2) : VAL_NONE;
    if (v_is_none(owner)) {
        if (v_is_none(obj))
            pyl_error(vm, EXC_TYPE, "__get__(None, None) is invalid");
        owner = pyl_type_of(vm, obj);
    }
    return rt_bind_method(vm, owner, w->a);
}
// 子类构造（挂三类型类字典）：__new__(cls, ...) 建空载荷实例（cls 即内建类型时就地填并返回裸 Wrapper）；
// __init__(self, ...) 填载荷字段。TF_HAS_NEW 路径由建类期扫描 MRO 自动启用（payload_kind 经 type_payload_base）
static Value n_descr_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    Type *cls = nargs > 0 && v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_TYPE ? (Type *)v_ptr(ARG(0)) : nullptr;
    uint8_t pk = cls ? type_payload_base(vm, cls) : (uint8_t)0xFF;
    const char *tn = pk == PK_PROPERTY       ? "property"
                     : pk == PK_CLASSMETHOD  ? "classmethod"
                     : pk == PK_STATICMETHOD ? "staticmethod"
                                             : "property";
    if (pk != PK_PROPERTY && pk != PK_CLASSMETHOD && pk != PK_STATICMETHOD)
        pyl_error(vm, EXC_TYPE, "%s.__new__(%s): %s is not a subtype of %s", tn,
                  cls && cls->name ? cls->name->data : "?", cls && cls->name ? cls->name->data : "?", tn);
    Value wv = v_ptrv(gc_alloc(vm, T_WRAPPER, sizeof(Wrapper)));
    Wrapper *w = (Wrapper *)v_ptr(wv);
    w->kind = wkind_of_pk(pk);
    if (cls == vm.prim_types[pk]) { // 裸内建形态直调：就地填、返回裸 Wrapper（实参本应给 __init__ 的在此消费）
        descr_fill(vm, wv, args_base + 1, nargs - 1, kw, pk);
        return wv;
    }
    Instance *in = (Instance *)gc_alloc(vm, T_INSTANCE, sizeof(Instance));
    in->type = cls;
    gc_note_instance_finalizable(vm, (GCObject *)in);
    gc_barrier(vm, (GCObject *)in, v_ptrv(cls)); // OLD 实例（PROPAGATE 窗）→ 幼年 Type
    in->attrs_version = 0;                       // gc_alloc 不清零：字段逐一初始化
    in->attrs = nullptr;
    w = (Wrapper *)v_ptr(wv); // gc_alloc 可回收（搬迁）：Wrapper 槽是真相
    w->a = VAL_NONE;
    w->b = VAL_NONE;
    w->c = VAL_NONE;
    w->d = VAL_NONE;
    inst_set_payload(vm, in, wv); // 扩展块惰性建（描述符载荷）
    return v_ptrv(in);
}
static Value n_descr_init(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "descriptor '__init__' of 'property' object needs an argument");
    uint8_t pk = 0xFF;
    if (v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_INSTANCE)
        pk = ((Instance *)v_ptr(ARG(0)))->type->payload_kind;
    if (pk != PK_PROPERTY && pk != PK_CLASSMETHOD && pk != PK_STATICMETHOD)
        pyl_error(vm, EXC_TYPE, "descriptor '__init__' for 'property' objects doesn't apply to a '%s' object",
                  pyl_type_name(vm, ARG(0)));
    Value self = descr_self(vm, ARG(0), pk, "__init__");
    descr_fill(vm, self, args_base + 1, nargs - 1, kw, pk);
    return VAL_NONE;
}
// object.__new__(cls)：建 cls 的空实例（attrs 惰性、无内建载荷）——用户 __new__ 里super.__new__(cls) 的落点。
Value n_object_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    int cidx = 0;
    if (nargs > 0 && v_is_ptr(ARG(0)) && (v_ptr(ARG(0))->tt == T_INSTANCE || v_ptr(ARG(0))->tt == T_SUPER))
        cidx = 1;
    else if (nargs >= 2 && v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_TYPE && v_is_ptr(ARG(1)) &&
             v_ptr(ARG(1))->tt == T_TYPE && v_ptr(ARG(0)) == v_ptr(ARG(1)))
        cidx = 1;
    Type *t = nullptr;
    if (nargs > cidx && v_is_ptr(ARG(cidx)) && v_ptr(ARG(cidx))->tt == T_TYPE)
        t = (Type *)v_ptr(ARG(cidx));
    int extra = nargs - (cidx + 1); // cls 之外的实参
    if (!t) {
        if (nargs <= cidx)
            pyl_error(vm, EXC_TYPE, "object.__new__(): not enough arguments");
        // CPython 怪文案：占位名 X
        pyl_error(vm, EXC_TYPE, "object.__new__(X): X is not a type object (%s)", pyl_type_name(vm, ARG(cidx)));
    }
    if (extra) {
        // 多余实参的取舍：覆盖了 __new__ → 直调object.__new__ 报错（实参本应给覆盖版）
        bool has_new = false, has_init = false;
        for (uint32_t i = 0; i < t->nmro && !(has_new && has_init); i++) {
            Value v;
            if (!t->mro[i]->dict)
                continue;
            if (!has_new && dict_get_str_internal(vm, ::pyl::root_arg(vm, t->mro[i]->dict), pyl_str_c(vm, "__new__"), &v))
                has_new = t->mro[i] != vm.object_type;
            if (!has_init && dict_get_str_internal(vm, ::pyl::root_arg(vm, t->mro[i]->dict), pyl_str_c(vm, "__init__"), &v))
                has_init = t->mro[i] != vm.object_type;
        }
        if (has_new)
            pyl_error(vm, EXC_TYPE, "object.__new__() takes exactly one argument (the type to instantiate)");
        if (!has_init)
            pyl_error(vm, EXC_TYPE, "%s() takes no arguments", t->name ? t->name->data : "object");
    }
    if (t->prim_kind != 0xFF || t->payload_kind != 0xFF) // 内建类型及其带载荷的子类都不能经 object 建实例
        pyl_error(vm, EXC_TYPE, "object.__new__(%s) is not safe, use %s.__new__()", t->name ? t->name->data : "?",
                  t->name ? t->name->data : "?");
    Instance *in = (Instance *)gc_alloc(vm, T_INSTANCE, sizeof(Instance));
    in->type = t;
    gc_note_instance_finalizable(vm, (GCObject *)in); // 自定义 __new__ + __del__ 的类须登记终结器
    gc_barrier(vm, (GCObject *)in, v_ptrv(t));        // 同 n_descr_new：OLD→幼年 Type 须登记
    in->attrs_version = 0;                            // gc_alloc 不清零：字段逐一初始化
    in->attrs = nullptr;
    return v_ptrv(in);
}

// ---- type 的原生默认实现（挂在 type 的类字典；元类方法里 super.__new__/__init__/__call__ 的落点） ----
// 调用约定同 CPython：__new__(mcls, name, bases, ns, **kwds) → 类
// n_create_class declared in runtime_internal.h

static Value create_class_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, Value called_as, bool dispatch);
// type.__new__(mcls, name, bases, ns, **kwds)
static Value n_type_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs == 0)
        pyl_error(vm, EXC_TYPE, "type.__new__(): not enough arguments");
    uint32_t off = 0; // (mcls, name, bases, ns) 的起始下标
    if (nargs == 5)
        off = 1; // 绑定形态：跳过 self
    else if (nargs != 4)
        pyl_error(vm, EXC_TYPE, "type.__new__() takes exactly 3 arguments (%d given)", nargs - 1);
    Value mcls = ARG(off);
    if (!(v_is_ptr(mcls) && v_ptr(mcls)->tt == T_TYPE))
        pyl_error(vm, EXC_TYPE, "type.__new__(X): X is not a type object (%s)", pyl_type_name(vm, mcls));
    {
        Type *tp = vm.prim_types[PK_TYPE];
        Type *m = (Type *)v_ptr(mcls);
        bool sub = false;
        for (uint32_t i = 0; i < m->nmro && !sub; i++)
            sub = m->mro[i] == tp;
        if (!sub)
            pyl_error(vm, EXC_TYPE, "type.__new__(%s): %s is not a subtype of type", m->name ? m->name->data : "?",
                      m->name ? m->name->data : "?");
    }
    return create_class_impl(vm, args_base + off + 1, nargs - off - 1, kw, mcls, false);
}

// type.__init__(cls, name, bases, ns, **kwds)：默认实现什么都不做。
static Value n_type_init(VM &vm, uint32_t, int nargs, Handle<Dict>) {
    if (nargs == 0)
        pyl_error(vm, EXC_TYPE, "descriptor '__init__' of 'type' object needs an argument");
    if (nargs != 3 && nargs != 4 && nargs != 5)
        pyl_error(vm, EXC_TYPE, "type.__init__() takes 1 or 3 arguments");
    return VAL_NONE;
}

// type.__call__(cls, *args, **kwds)：实例化 cls。
static Value n_type_call(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "descriptor '__call__' of 'type' object needs an argument");
    Value cls = ARG(0); // 经 super 调用时绑定的 self 就是 cls（CPython: f.__self__ is cls）
    // 首参必须是类：type.__call__(非类) 此前会把 cls 槽直接换成该值再调用
    if (!(v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE))
        pyl_error(vm, EXC_TYPE, "descriptor '__call__' requires a 'type' object but received a '%s'",
                  pyl_type_name(vm, cls));
    for (int i = 1; i < nargs; i++)
        vm.co->vs.slots[args_base + i - 1] = ARG(i);
    // 这一跳是分派的终点：标记"对 cls 的下一次调用不再分派给元类 __call__"，precall 读到即清空。
    // 兜底：pyl_call_kw 在消费标记前抛异常（深度/重入/OOM）时不得把标记残留到下一次调用（M15）。
    vm.meta_call_skip = cls;
    Value call_out;
    try {
        call_out = pyl_call_kw(vm, cls, vm.co->vs.slots + args_base, (uint32_t)(nargs - 1), kw);
    } catch (...) {
        vm.meta_call_skip = VAL_UNDEF;
        throw;
    }
    vm.meta_call_skip = VAL_UNDEF;
    return call_out;
}

// type.__getattribute__(cls, name) / type.__setattr__(cls, name, value) 的默认实现
static Value n_type_getattribute(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "type.__getattribute__() takes exactly 2 arguments (%d given)", nargs);
    Value cls = ARG(0);
    if (!(v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE))
        pyl_error(vm, EXC_TYPE, "descriptor '__getattribute__' requires a 'type' object but received '%s'",
                  pyl_type_name(vm, cls));
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "attribute name must be string, not '%s'", pyl_type_name(vm, ARG(1)));
    return type_getattr_default(vm, cls, (Str *)v_ptr(ARG(1)));
}
static Value n_type_setattr(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 3)
        pyl_error(vm, EXC_TYPE, "type.__setattr__() takes exactly 3 arguments (%d given)", nargs);
    Value cls = ARG(0);
    if (!(v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE))
        pyl_error(vm, EXC_TYPE, "descriptor '__setattr__' requires a 'type' object but received '%s'",
                  pyl_type_name(vm, cls));
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "attribute name must be string, not '%s'", pyl_type_name(vm, ARG(1)));
    type_setattr_default(vm, cls, (Str *)v_ptr(ARG(1)), ARG(2));
    return VAL_NONE;
}
// type.__delattr__(cls, name) 的默认实现（同上，不分派给元类）
static Value n_type_delattr(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "type.__delattr__() takes exactly 2 arguments (%d given)", nargs);
    Value cls = ARG(0);
    if (!(v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE))
        pyl_error(vm, EXC_TYPE, "descriptor '__delattr__' requires a 'type' object but received '%s'",
                  pyl_type_name(vm, cls));
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "attribute name must be string, not '%s'", pyl_type_name(vm, ARG(1)));
    type_delattr_default(vm, cls, (Str *)v_ptr(ARG(1)));
    return VAL_NONE;
}
// prop.setter/getter 旧实现已由类型字典原生（m_prop_getter/m_prop_setter/m_prop_deleter）替代——
// builtins 间接层（__prop_setter__/__prop_getter__）随之撤销

static Value n_input(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs >= 1) {
        Str *s = pyl_strvalue(vm, ARG(0));
        const char *out_cn = pyl_console_stream_encoding(vm.out);
        if (out_cn) { // 控制台标准流：按控制台代码页编码提示串
            Str *enc = pyl_str_c(vm, out_cn);
            Bytes *b = pyl_codec_encode(vm, s, enc, nullptr);
            fwrite(b->data, 1, b->len, vm.out);
        } else {
            fwrite(s->data, 1, s->len, vm.out);
        }
        fflush(vm.out);
    }
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb); // 异常长跳自动反注册并释放缓冲（M14）
    FILE *in = vm.in ? vm.in : stdin;
    int c = EOF;
    bool any = false;
    while ((c = fgetc(in)) != EOF && c != '\n') {
        sb.putc1(vm, (char)c);
        any = true;
    }
    if (c == EOF && !any) // CPython：半个字符都没读到即 EOF 才抛；读到部分行照常返回
        pyl_error(vm, EXC_EOF, "EOF when reading a line");
    if (sb.len > 0 && sb.p[sb.len - 1] == '\r')
        sb.len--;
    const char *in_cn = pyl_console_stream_encoding(in);
    if (in_cn) { // 控制台标准流：按控制台代码页解码输入字节
        Str *enc = pyl_str_c(vm, in_cn);
        Str *r = pyl_codec_decode(vm, (const uint8_t *)sb.p, sb.len, enc, nullptr);
        sb.free_buf(vm);
        return v_ptrv(r);
    }
    Value _sb_r = v_ptrv(sb.finish(vm, false));
    return _sb_r;
}

// quit/exit：与 sys.exit 同型——抛出可捕获的 SystemExit（顶层转退出码）；REPL 主要消费位
static Value n_quit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Value *ap = nargs >= 1 ? &vm.co->vs.slots[args_base] : nullptr;
    pyl_throw_system_exit(vm, ap, nargs >= 1 ? 1u : 0u);
}

// __exc_match__(cls_or_tuple, exc)：except 子句匹配
static Value n_exc_match(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    Value cls = ARG(0), exc = ARG(1);
    if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TUPLE) {
        Tuple *tp = (Tuple *)v_ptr(cls);
        for (uint32_t i = 0; i < tp->len; i++)
            if (isinstance_impl(vm, exc, tp->items[i]))
                return VAL_TRUE;
        return VAL_FALSE;
    }
    return isinstance_impl(vm, exc, cls) ? VAL_TRUE : VAL_FALSE;
}

// ---------------- C3 MRO 与 __create_class__ ----
static bool list_contains(Type **list, uint32_t n, Type *t) {
    for (uint32_t i = 0; i < n; i++)
        if (list[i] == t)
            return true;
    return false;
}

// C3 线性化：merge(seq_of_mros, bases)
static Type **c3_merge(VM &vm, Type ***mros, uint32_t *mro_lens, uint32_t nmros, Type **bases, uint32_t nbases,
                       uint32_t *out_n) {
    uint64_t total64 = nbases;
    for (uint32_t i = 0; i < nmros; i++)
        total64 += mro_lens[i];
    // 结果只收去重后的类型且 Type::nmro 为 uint16_t（含自身 <= 65535），按上界 65535 截断分配并防 uint32 溢出
    uint32_t cap = total64 > 65535 ? 65535u : (uint32_t)total64;
    Type **result = (Type **)vm.alloc_fn(vm.alloc_ud, nullptr, 0,
                                         (size_t)(cap + 1) * sizeof(Type *) + (size_t)(nmros + 1) * sizeof(uint32_t));
    if (!result)
        pyl_error(vm, EXC_MEMORY, "out of memory (C3 MRO merge)");
    uint32_t rn = 0;
    uint32_t *heads = (uint32_t *)(result + cap + 1);
    memset(heads, 0, sizeof(uint32_t) * (nmros + 1));
    uint32_t done = 0;
    while (done == 0) {
        done = 1;
        for (uint32_t i = 0; i <= nmros; i++) {
            uint32_t len = i == nmros ? nbases : mro_lens[i];
            Type **arr = i == nmros ? bases : mros[i];
            uint32_t h = heads[i];
            while (h < len && list_contains(result, rn, arr[h]))
                h++;
            heads[i] = h;
            if (h >= len)
                continue;
            Type *cand = arr[h];
            // 候选不得出现在其他列表的尾部
            bool in_tail = false;
            for (uint32_t j = 0; j <= nmros && !in_tail; j++) {
                uint32_t l2 = j == nmros ? nbases : mro_lens[j];
                Type **a2 = j == nmros ? bases : mros[j];
                for (uint32_t k = heads[j]; k < l2; k++)
                    if (a2[k] == cand) {
                        if (k > heads[j])
                            in_tail = true;
                        break;
                    }
            }
            if (in_tail)
                continue;
            if (rn >= 65534) {
                vm.alloc_fn(vm.alloc_ud, result, 0, 0);
                pyl_error(vm, EXC_TYPE, "MRO too large");
            }
            result[rn++] = cand;
            done = 0;
            break;
        }
        if (done) { // 一轮无进展：要么全部并入，要么剩余候选互相阻塞（MRO 不一致）
            bool leftover = false;
            for (uint32_t i = 0; i <= nmros && !leftover; i++) {
                uint32_t len = i == nmros ? nbases : mro_lens[i];
                if (heads[i] < len)
                    leftover = true;
            }
            if (leftover || rn == 0) { // 部分/完全失败都不允许静默截断 MRO
                vm.alloc_fn(vm.alloc_ud, result, 0, 0);
                *out_n = 0;
                return nullptr;
            }
        }
    }
    *out_n = rn;
    return result;
}

// __create_class__(name, bases_tuple, dict[, qualname]) → Type
// caller_env declared in runtime_internal.h

// __param_names__(fn) → tuple[str]
static Value n_param_names(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value f = ARG(0);
    if (!(v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION))
        return v_ptrv(pyl_new_tuple(vm, nullptr, 0));
    Function *fn = (Function *)v_ptr(f);
    Value elems[256]; // numparams 是 uint8；填值到建元组之间无 GC 点
    uint32_t n = fn->p->nparam_names;
    if (n > 256)
        n = 256;
    for (uint32_t i = 0; i < n; i++)
        elems[i] = v_ptrv(fn->p->param_names[i]);
    return v_ptrv(pyl_new_tuple(vm, elems, n));
}

// 基类的 __mro_entries__（CPython type.__new__ 同型）
static Value base_mro_entries(VM &vm, Value b) { // 可重入：属性查找可触发脚本 __getattr__
    if (v_is_ptr(b) && v_ptr(b)->tt == T_TYPE)
        return VAL_UNDEF;
    Value me;
    if (!pyl_trygetattr(vm, b, pyl_str_c(vm, "__mro_entries__"), &me))
        return VAL_UNDEF;
    return me;
}

// 本函数会跑用户脚本——基类的 __mro_entries__、基类的 __init_subclass__
static Value create_class_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, Value called_as, bool dispatch);
Value n_create_class(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return create_class_impl(vm, args_base, nargs, kw, VAL_UNDEF, true);
}
// 调用元类 = 建类（precall 的元类分支）：元类身份来自"谁被调用"
Value pyl_create_class_as(VM &vm, Value meta, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return create_class_impl(vm, args_base, nargs, kw, meta, true);
}
static Value create_class_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, Value called_as, bool dispatch) {
    NARGC(nargs, 3);
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "class name must be str");
    if (!(v_is_ptr(ARG(1)) && v_ptr(ARG(1))->tt == T_TUPLE))
        pyl_error(vm, EXC_TYPE, "bases must be tuple");
    if (!(v_is_ptr(ARG(2)) && v_ptr(ARG(2))->tt == T_DICT))
        pyl_error(vm, EXC_TYPE, "class body must be dict");
    RootScope scope(vm);
    // 入口值统一用地址锚根：后面的 __mro_entries__/元类钩子/__init_subclass__ 都可重入并搬迁，
    // 裸指针 name/bases/dict 与 called_as 不能跨调用沿用；NAME()/B()/D() 每轮从更新后的 Value 重取。
    Value name_v = ARG(0);
    Value bases_v = ARG(1);
    Value dict_v = ARG(2);
    Root<Value> lp_name(RootLocalTag{}, vm, name_v), lp_bases(RootLocalTag{}, vm, bases_v),
        lp_dict(RootLocalTag{}, vm, dict_v);
    Root<Value> lp_called(RootLocalTag{}, vm, called_as);
    // 第 3/4 个实参（__qualname__ / 类关键字 dict）也入口捕获：后续钩子可重入，不再读栈槽
    Value arg3_v = nargs >= 4 ? ARG(3) : VAL_NONE;
    Value arg4_v = nargs >= 5 ? ARG(4) : VAL_NONE;
    Root<Value> lp_arg3(RootLocalTag{}, vm, arg3_v), lp_arg4(RootLocalTag{}, vm, arg4_v);
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(name_v); };
    auto B = [&]() -> Tuple * { return (Tuple *)v_ptr(bases_v); };
    auto D = [&]() -> Dict * { return (Dict *)v_ptr(dict_v); };
    Value kw_v = kw.value(); // 入口捕获：后续基类钩子可重入搬迁，Root<Value> 自动更新
    Root<Value> lpk_kw(RootLocalTag{}, vm, kw_v);
    // Type::dict 硬不变式：类字典必须是非 generic（纯 str 键）。type(name, bases, ns) 的 ns 可含
    // 非 str 键 / 需备注哈希的键 → generic；类字典 MRO 遍历（type_find_attr）里的键 __eq__ 因此可
    // 回跑脚本、触发搬迁 GC，而全 VM 的属性查找/IC 回填都按"类字典查找不重入"设计。入口一次性
    // 拷出 str 键（非 str 键对属性查找不可见，CPython 也只把它们留在 __dict__ 侧）。
    if (D()->generic) {
        Dict *src = D();
        Value clean_v = v_ptrv(pyl_new_dict(vm));
        Root<Value> lp_clean(RootLocalTag{}, vm, clean_v);
        for (uint32_t i = src->head; i < src->esize; i++) {
            Entry &e = src->entries[i];
            if (!v_is_ptr(e.k) || v_ptr(e.k)->tt != T_STR)
                continue;
            dict_set_str_internal(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(clean_v)), (Str *)v_ptr(e.k), e.v);
        }
        dict_v = clean_v; // lp_dict 地址锚根跟踪：后续 D() 全部走净化后的字典
    }
    // ① __mro_entries__
    Value orig_bases_v = VAL_NONE;
    Root<Value> lp_orig(RootLocalTag{}, vm, orig_bases_v);
    {
        Value bv = bases_v; // 原始 bases 独立根：每次 hook 调用后由 Root<Value> 更新
        Root<Value> lpbv(RootLocalTag{}, vm, bv);
        bool needed = false;
        for (uint32_t i = 0; i < B()->len && !needed; i++) {
            needed = base_mro_entries(vm, B()->items[i]) != VAL_UNDEF;
        }
        if (needed) {
            if (B()->len > (uint32_t)SCRATCH_MAX_N)
                pyl_error(vm, EXC_TYPE, "too many base classes");
            // 两趟法：hook 返回的替换元组是 fresh 对象，只存 C 数组会被下一次 hook 搬迁——逐项进根槽。
            ScratchMem repsm;
            RootScope::Slot *repslots = (RootScope::Slot *)repsm.get(vm, (size_t)B()->len * sizeof(RootScope::Slot));
            for (uint32_t i = 0; i < B()->len; i++)
                repslots[i] = scope.slot(VAL_NONE);
            for (uint32_t i = 0; i < B()->len; i++) {
                Value me = base_mro_entries(vm, B()->items[i]);
                if (me == VAL_UNDEF)
                    continue;
                Value r = pyl_call(vm, me, &bv, 1);
                if (!(v_is_ptr(r) && v_ptr(r)->tt == T_TUPLE))
                    pyl_error(vm, EXC_TYPE, "type() doesn't support MRO entry resolution; use types.new_class()");
                scope.set(repslots[i], r);
            }
            uint64_t total = 0; // 替换后的基类总数（钩子返回的元组可膨胀）
            for (uint32_t i = 0; i < B()->len; i++) {
                Value ri = scope.get(repslots[i]);
                total += !v_is_ptr(ri) ? 1 : ((Tuple *)v_ptr(ri))->len;
            }
            if (total > (uint64_t)SCRATCH_MAX_N)
                pyl_error(vm, EXC_TYPE, "too many base classes");
            ScratchMem osm;
            Value *items = (Value *)osm.get(vm, (size_t)total * sizeof(Value));
            uint32_t n = 0;
            for (uint32_t i = 0; i < B()->len; i++) {
                Value ri = scope.get(repslots[i]);
                if (!v_is_ptr(ri))
                    items[n++] = B()->items[i];
                else {
                    Tuple *nt = (Tuple *)v_ptr(ri);
                    for (uint32_t j = 0; j < nt->len; j++)
                        items[n++] = nt->items[j];
                }
            }
            Tuple *eff = pyl_new_tuple(vm, items, n); // 填表到此处无 GC 点，items 项仍为当前地址
            bases_v = v_ptrv(eff);                    // lp_bases 跟踪；后续 B() 重取
            orig_bases_v = bv;                        // lp_orig 跟踪；__orig_bases__ 用
        }
    }
    {
        // 类体含注解语句时解析器在类体开头置 __annotate__ = None（PEP 649）
        Value av;
        Str *kann = pyl_str_c(vm, "__annotate__");
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, D()), kann, &av) && av == VAL_NONE)
            dict_del_str_internal(vm, ::pyl::root_arg(vm, D()), kann);
    }
    // 基类校验 + 元类推导（CPython _calculate_meta 同型）：· 每个基类贡献一个"元类候选"——类基类取其元类
    Type *meta = nullptr;
    // 转交给元类钩子与 __init_subclass__ 的类关键字参数（去掉 metaclass=）：槽即真相，跨钩子调用重取
    RootScope::Slot hook_slot = scope.slot(VAL_NONE);
    auto hook_kwds_now = [&]() -> Dict * {
        Value hv = scope.get(hook_slot);
        return v_is_ptr(hv) ? (Dict *)v_ptr(hv) : nullptr;
    };
    Value meta_factory = VAL_UNDEF;                      // 显式 metaclass= 不是类对象（类工厂）：建类 = 调用它
    Root<Value> lp_mf(RootLocalTag{}, vm, meta_factory); // 工厂对象可能只存 C 局部（kwds 被用户键改写后失去引用）
    Value pending_initf = VAL_UNDEF;                     // 元类只覆盖 __init__：默认造类路径末尾补调（见分派块）
    Root<Value> lp_pending(RootLocalTag{}, vm, pending_initf);
    {
        // 元类候选表：原 std::vector<Value> cands 跨 8 处 pyl_error（class C(1): pass 每次必泄）
        ScratchMem candm;
        Value *cands = (Value *)candm.get(vm, ((size_t)B()->len + 3) * sizeof(Value));
        uint32_t ncands = 0;
        Value nonclass = VAL_UNDEF;
        Root<Value> lp_nonclass(RootLocalTag{}, vm, nonclass); // 错误文案用；基类检查全程持根（防御）
        bool any_conflict = false;
        uint8_t layout = 0xFF; // 类基类带来的内建布局（已带载荷的脚本类照搬；内建类型取其种类）
        for (uint32_t i = 0; i < B()->len; i++) {
            Value bi = B()->items[i];
            Root<Value> lp_bi(RootLocalTag{}, vm,
                              bi); // 后续 pyl_type_of/error 一律用根槽当前地址（防御）
            bool is_cls = v_is_ptr(bi) && v_ptr(bi)->tt == T_TYPE;
            if (is_cls) {
                Type *b = (Type *)v_ptr(bi);
                // ① BASETYPE 位未置的基类（内建：bool/range/slice/memoryview/re.Pattern/Match/ mappingproxy/dict
                // 视图/generator/NoneType；脚本类：ellipsis——prelude 特例 4354）→ CPython
                // 同文案；先于布局冲突。正常脚本类（22044/1073763848）恒带 BASETYPE 位，不受影响
                if (b != vm.prim_types[PK_TYPE] && b != vm.object_type && !(b->tp_flags & TFC_BASETYPE)) {
                    // 全名（带所属模块）：CPython tp_name 含点（re.Pattern）
                    Str *mod = nullptr;
                    Value mv2;
                    if (b->dict && dict_get_str_internal(vm, ::pyl::root_arg(vm, b->dict), pyl_str_c(vm, "__module__"), &mv2) &&
                        v_is_ptr(mv2) && v_ptr(mv2)->tt == T_STR &&
                        !str_eq((Str *)v_ptr(mv2), pyl_str_c(vm, "builtins")))
                        mod = (Str *)v_ptr(mv2); // builtins 模块的类型 CPython tp_name 无点 → 报裸名
                    if (mod)
                        pyl_error(vm, EXC_TYPE, "type '%.*s.%s' is not an acceptable base type", (int)mod->len,
                                  mod->data, b->name ? b->name->data : "?");
                    pyl_error(vm, EXC_TYPE, "type '%s' is not an acceptable base type", b->name ? b->name->data : "?");
                }
                // ② 布局冲突：类基类带来的内建布局出现两种 → "multiple bases have instance lay-out
                // conflict"（(dict,str) 双 acceptable 基类即报本错——CPython 同）
                uint8_t lay = (b == vm.prim_types[PK_TYPE] || b == vm.object_type) ? 0xFF : type_layout_base(vm, b);
                if (lay != 0xFF) {
                    if (layout != 0xFF && layout != lay)
                        pyl_error(vm, EXC_TYPE, "multiple bases have instance lay-out conflict");
                    layout = lay;
                }
                // ③ BASETYPE 已置、布局无冲突。PK_PLUGIN 豁免：插件类型可继承，子类实例是普通
                //    T_INSTANCE（payload_kind=0xFF，不代理原生句柄）——见 ABI v5 计划 §3.4
                if (b->prim_kind != 0xFF && b->prim_kind != PK_PLUGIN && b != vm.prim_types[PK_TYPE] &&
                    type_payload_base(vm, b) == 0xFF)
                    pyl_error(vm, EXC_TYPE, "cannot inherit from builtin type '%s'", b->name ? b->name->data : "?");
            } else if (v_is_ptr(orig_bases_v)) {
                pyl_error(vm, EXC_TYPE, "type() doesn't support MRO entry resolution; use types.new_class()");
            }
            Value mv = pyl_type_of(vm, bi); // 候选：类基类的元类 / 非类基类的类型
            if (!is_cls) {
                // 非类基类：类型是 object → 记下（全是这类则报 "bases must be types"）；否则元类冲突
                if (v_is_ptr(mv) && v_ptr(mv) == (GCObject *)vm.object_type) {
                    if (nonclass == VAL_UNDEF)
                        nonclass = bi;
                } else {
                    any_conflict = true;
                }
            }
            if (v_is_ptr(mv) && v_ptr(mv)->tt == T_TYPE)
                cands[ncands++] = mv;
        }
        if (any_conflict)
            pyl_error(vm, EXC_TYPE,
                      "metaclass conflict: the metaclass of a derived class must be a "
                      "(non-strict) subclass of the metaclasses of all its bases");
        if (nonclass != VAL_UNDEF)
            pyl_error(vm, EXC_TYPE, "bases must be types; got '%s'", pyl_type_name(vm, nonclass));
        // 显式
        // metaclass=：从类关键字参数里读出，作为候选参与判定。它是类对象才进候选表；不是类（可调用对象=类工厂）留给元类调用阶段
        Value kwds0_v = kw_v;
        if (!v_is_ptr(kwds0_v) && v_is_ptr(arg4_v) && v_ptr(arg4_v)->tt == T_DICT)
            kwds0_v = arg4_v;
        Root<Value> lpk0(RootLocalTag{}, vm, kwds0_v); // 源字典跨键 __hash__/__eq__ 重入：每轮重取
        Value mk = VAL_UNDEF;
        Root<Value> lp_mk(RootLocalTag{}, vm, mk); // 元类候选跨 kwds 副本的键 __hash__/__eq__ 重入
        bool has_meta_kw = v_is_ptr(kwds0_v) && dict_get_str_internal(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(kwds0_v)),
                                                             pyl_str_c(vm, "metaclass"), &mk);
        if (has_meta_kw) {
            if (v_is_ptr(mk) && v_ptr(mk)->tt == T_TYPE)
                cands[ncands++] = mk;
            else
                meta_factory = mk;
        }
        // hook_kwds：转交给钩子的类关键字参数 = 原字典去掉 metaclass=（CPython：元类的 __new__/__init__与
        // __init_subclass__ 都收不到 metaclass
        // 本身）。原字典是用户可见的实参对象，不就地改——建副本。副本挂槽（跨钩子调用重取）；没有 metaclass=
        // 时直接用原字典
        scope.set(hook_slot, kwds0_v);
        if (has_meta_kw) {
            Root<Dict> rcopy(vm, pyl_new_dict(vm));
            for (uint32_t i = 0; i < ((Dict *)v_ptr(kwds0_v))->esize; i++) {
                Dict *src = (Dict *)v_ptr(kwds0_v); // 每轮重取：自定义键的 __hash__/__eq__ 可清空/改写源字典
                // 经 __create_class__ 第 5 参传入的字典可带自定义键
                if (!src->entries)
                    break;
                if (src->entries[i].k == VAL_UNDEF)
                    continue;
                Value k = src->entries[i].k, vv = src->entries[i].v;
                Root<Value> pk(vm, k);
                Root<Value> pv(vm, vv);
                dict_set(vm, ::pyl::root_arg(vm, rcopy), k, vv);
            }
            dict_del_str_internal(vm, ::pyl::root_arg(vm, rcopy), pyl_str_c(vm, "metaclass"));
            scope.set(hook_slot, rcopy.value());
        }
        {
            Dict *hk = hook_kwds_now();
            if (hk && !hk->elive)
                scope.set(hook_slot, VAL_NONE); // 空字典视同无关键字参数
        }
        // 被直接调用的元类也是候选（M('C',, {})）：与 metaclass= 同台判定
        if (v_is_ptr(called_as) && v_ptr(called_as)->tt == T_TYPE)
            cands[ncands++] = called_as;
        // 选元类：是其它所有候选的非严格子类
        for (uint32_t i = 0; i < ncands && !meta; i++) {
            Type *c = (Type *)v_ptr(cands[i]);
            bool ok = true;
            for (uint32_t j = 0; j < ncands && ok; j++) {
                if (i == j)
                    continue;
                Type *o = (Type *)v_ptr(cands[j]);
                bool sub = false;
                for (uint32_t k = 0; k < c->nmro; k++)
                    if (c->mro[k] == o) {
                        sub = true;
                        break;
                    }
                if (!sub)
                    ok = false;
            }
            if (ok)
                meta = c;
        }
        if (!meta) {
            if (meta_factory == VAL_UNDEF && ncands > 0)
                pyl_error(vm, EXC_TYPE,
                          "metaclass conflict: the metaclass of a derived class must be a "
                          "(non-strict) subclass of the metaclasses of all its bases");
            // metaclass= 是可调用对象而非类（类工厂）：建类 = 调用 factory(name, bases, ns,
            // **kwds)，返回什么类语句的结果就是什么
            if (dispatch && meta_factory != VAL_UNDEF) {
                Value fargs[3] = {v_ptrv(NAME()), bases_v, dict_v};
                return pyl_call_kw(vm, meta_factory, fargs, 3, ::pyl::root_arg(vm, hook_kwds_now()));
            }
            meta = vm.prim_types[PK_TYPE]; // 无候选
        }
    }
    // 分派给元类（CPython type.__call__ 建类部分同型）
    if (dispatch && meta && meta != vm.prim_types[PK_TYPE]) {
        Type *tp = vm.prim_types[PK_TYPE];
        Value newf = VAL_UNDEF, initf = VAL_UNDEF;
        Root<Value> lp_newf(RootLocalTag{}, vm, newf), lp_initf(RootLocalTag{}, vm, initf); // 首个钩子调用后仍要用/补调
        for (const char *dn : {"__new__", "__init__"}) {
            Str *kd = pyl_str_c(vm, dn);
            for (uint32_t i = 0; i < meta->nmro; i++) {
                Value v;
                if (meta->mro[i]->dict && dict_get_str_internal(vm, ::pyl::root_arg(vm, meta->mro[i]->dict), kd, &v)) {
                    if (meta->mro[i] != tp) { // 覆盖了：取未绑定的原函数（__new__ 隐式静态、__init__ 绑定 cls）
                        if (v_is_ptr(v) && v_ptr(v)->tt == T_WRAPPER)
                            v = ((Wrapper *)v_ptr(v))->a;
                        if (dn[3] == 'e')
                            newf = v;
                        else
                            initf = v; // "__new__" / "__init__"：第 4 个字符 n / i
                    }
                    break; // 只看 MRO 上第一个定义者
                }
            }
        }
        if (v_is_ptr(orig_bases_v)) {
            // H-46：自定义元类收到的是已解析 bases；把原始基类 (Generic[T] 等别名) 注入命名空间，
            // 让 type.__new__ 生成 __orig_bases__，typing 的 _generic_init_subclass 才能收集参数。
            Value have;
            if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, D()), pyl_str_c(vm, "__orig_bases__"), &have))
                dict_set_str_internal(vm, ::pyl::root_arg(vm, D()), pyl_str_c(vm, "__orig_bases__"), orig_bases_v);
        }
        if (newf != VAL_UNDEF) {
            // 实参 (meta, name, bases, ns) 压在 VM 栈上——跨钩子调用期间栈槽即根
            Value cargs[4] = {v_ptrv(meta), v_ptrv(NAME()), bases_v, dict_v};
            Value cls = pyl_call_kw(vm, newf, cargs, 4, ::pyl::root_arg(vm, hook_kwds_now()));
            Root<Value> lp_cls(RootLocalTag{}, vm, cls); // __init__ 调用后返回值仍要交给调用方
            scope.pin(cls);                              // __init__ 调用期间保活
            if (initf != VAL_UNDEF) {
                Value iargs[4] = {cls, v_ptrv(NAME()), bases_v, dict_v};
                pyl_call_kw(vm, initf, iargs, 4, ::pyl::root_arg(vm, hook_kwds_now()));
            }
            return cls;
        }
        // 只覆盖 __init__：🔴不得重入 pyl_create_class_call
        scope.pin(initf);
        pending_initf = initf;
    }
    // H-47：CPython 建类规则——本类字典定义 __eq__ 但未定义 __hash__ ⇒ 自动置 __hash__=None。
    {
        Value hv;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, D()), pyl_str_c(vm, "__eq__"), &hv) &&
            !dict_get_str_internal(vm, ::pyl::root_arg(vm, D()), pyl_str_c(vm, "__hash__"), &hv))
            dict_set_str_internal(vm, ::pyl::root_arg(vm, D()), pyl_str_c(vm, "__hash__"), VAL_NONE);
    }
    uint32_t nmros = B()->len;
    // object 根类注入：零基类视作继承 object——自定义类 MRO 尾恒 object（与 prim 类型 mro 尾接配套；显式 class A(object)
    // 走同一通路）
    bool inject_object = (B()->len == 0) && vm.object_type != nullptr;
    if (inject_object)
        nmros = 1;
    ScratchMem scratch;
    if (nmros > (uint32_t)SCRATCH_MAX_N)
        pyl_error(vm, EXC_TYPE, "too many base classes");
    // 布局按对齐排序：mros（8）、base_arr（8）、mro_lens（4）
    char *raw = (char *)scratch.get(vm, (size_t)nmros * (2 * sizeof(Type *) + sizeof(uint32_t)));
    Type ***mros = nmros ? (Type ***)raw : nullptr;
    Type **base_arr = nmros ? (Type **)(raw + (size_t)nmros * sizeof(Type **)) : nullptr;
    uint32_t *mro_lens = nmros ? (uint32_t *)(raw + (size_t)nmros * 2 * sizeof(Type *)) : nullptr;
    for (uint32_t i = 0; i < B()->len; i++) {
        Type *b = (Type *)v_ptr(B()->items[i]);
        mros[i] = b->mro;
        mro_lens[i] = b->nmro;
        base_arr[i] = b; // 基类 Value 需解包后再入 C3
    }
    if (inject_object) {
        mros[0] = vm.object_type->mro;
        mro_lens[0] = vm.object_type->nmro;
        base_arr[0] = vm.object_type;
    }
    uint32_t merged_n = 0;
    Type **merged = c3_merge(vm, mros, mro_lens, nmros, base_arr, nmros, &merged_n);
    // merged 由 alloc_fn 分配，下面 gc_alloc 可能 OOM 异常——普通析构器不会执行，
    // 必须经 CxxGuard 登记到异常清理链。
    struct MergedBuf {
        VM *vm = nullptr;
        Type **p;
        ~MergedBuf() {
            if (p)
                vm->alloc_fn(vm->alloc_ud, p, 0, 0);
        }
    } mb{&vm, merged};
    scratch.release(vm); // 三张表已消费完
    if (!merged && nmros > 0)
        pyl_error(vm, EXC_TYPE, "Cannot create a consistent method resolution order (MRO) for class '%s'", NAME()->data);
    // 内建载荷种类：MRO 里的可继承内建类型（dict / list / tuple / set）或已带载荷的脚本基类——实例携带该种内建值。
    uint8_t pk = 0xFF;
    for (uint32_t i = 0; i < merged_n && pk == 0xFF; i++)
        pk = type_payload_base(vm, merged[i]);
    // 直接基类数组（__bases__）内联在 mro 容量之后；零基类的脚本类记注入的 object（CPython 同）
    uint32_t nb = B()->len ? B()->len : (inject_object ? 1u : 0u);
    Type *t = (Type *)gc_alloc(vm, T_TYPE, sizeof(Type) + ((size_t)merged_n + 1 + nb) * sizeof(Type *));
    type_attr_cache_init(t);
    t->name = NAME();
    t->dict = D();
    gc_barrier(vm, (GCObject *)t, v_ptrv(t->name)); // 清扫窗口内 Type 为 OLD、name 可为幼年 Str
    gc_barrier(vm, (GCObject *)t, v_ptrv(t->dict)); // 同上：清扫窗口内 Type 为 OLD、dict 可为幼年
    t->prim_kind = 0xFF;
    t->meta = meta;                              // 元类推导的结果（上面的候选判定）
    gc_barrier(vm, (GCObject *)t, v_ptrv(meta)); // 清扫窗口内 Type 为 OLD、meta 可为幼年非搬 Type
    t->qualname = nullptr;                       // 下方确定后再写
    t->bases = nullptr;                          // 先空后填（计数最后写——半建窗内 trav 判空化）
    t->nbases = 0;
    t->subclasses_wrefs = nullptr;
    t->tp_flags = 22044;
    t->mro_stamp = 0;
    t->mro_epoch = 0;
    t->hook_epoch = 0;
    t->vm_flags = 0;
    t->payload_kind = pk; // 0xFF = 无内建载荷
    t->mro = (Type **)((char *)t + sizeof(Type));
    t->mro[0] = t;
    t->nmro = 1;
    for (uint32_t i = 0; i < merged_n; i++) {
        if (merged[i] == t)
            continue; // 防重复
        t->mro[t->nmro++] = merged[i];
    }
    // 清扫窗口内 Type 为 OLD：mro 内的幼年非搬 Type 须入记忆集（审计-11 C2）
    if (gc_fill_barrier_needed(vm, (GCObject *)t))
        for (uint32_t i = 0; i < t->nmro; i++)
            gc_barrier(vm, (GCObject *)t, v_ptrv(t->mro[i]));
    if (merged)
        vm.alloc_fn(vm.alloc_ud, merged, 0, 0);
    merged = nullptr; // R12：释放后置空（下方还有填充代码，不再是函数尾）
    mb.p = nullptr;   // 清理链属主同步置空，防二次释放
    t->bases = t->mro + (merged_n + 1);
    for (uint32_t i = 0; i < B()->len; i++)
        t->bases[i] = (Type *)v_ptr(B()->items[i]);
    if (B()->len == 0 && inject_object)
        t->bases[0] = vm.object_type;
    t->nbases = nb;
    // 同 mro：OLD Type 的直接基类数组（__bases__）持幼年 Type 时须登记
    if (gc_fill_barrier_needed(vm, (GCObject *)t))
        for (uint32_t i = 0; i < t->nbases; i++)
            gc_barrier(vm, (GCObject *)t, v_ptrv(t->bases[i]));
    // 类型标志轮：异常族的用户子类带 BASE_EXC_SUBCLASS 位。
    for (uint32_t i = 0; i < t->nmro; i++) {
        if (t->mro[i]->tp_flags & (1UL << 30)) { // Py_TPFLAGS_BASE_EXC_SUBCLASS
            t->tp_flags = 1073763848;
            break;
        }
    }
    scope.pin(v_ptrv(t)); // 新类挂根——下方可能跑用户脚本（__init_subclass__、元类钩子）
    // TF_MODEL_LIKE（设计稿 §5.2）：声明式模型类实例直接字典模式（不建 shape）。
    // 判定：基类带位 / 定义了 __getattr__。数据描述符（含 property）不再强制字典：
    // 读写分派先走数据描述符（shape 不写其同名槽），IC 以 mro_stamp/epoch 失效；
    // 实例首次物化（__dict__/动态名）时仍由 pyl_inst_materialize 升级。
    {
        bool model_like = false;
        for (uint32_t i = 1; i < t->nmro && !model_like; i++)
            if (t->mro[i]->vm_flags & TF_MODEL_LIKE)
                model_like = true;
        if (!model_like && type_find_attr(vm, t, pyl_rstr(vm, RID_GETATTR)) != VAL_UNDEF)
            model_like = true;
        if (model_like)
            t->vm_flags |= TF_MODEL_LIKE;
    }
    { // 类体带 __annotate__（PEP 649）：所属对象 = 这个类
        Value af;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, D()), pyl_str_c(vm, "__annotate__"), &af) && v_is_ptr(af) &&
            v_ptr(af)->tt == T_FUNCTION)
            pyl_setattr(vm, af, pyl_str_c(vm, "__ann_owner__"), v_ptrv(t));
    }
    if (v_is_ptr(orig_bases_v)) // 替换过基类：原始基类表落类字典（CPython 同；未替换则不设该属性）
        dict_set_str_internal(vm, ::pyl::root_arg(vm, D()), pyl_str_c(vm, "__orig_bases__"), orig_bases_v);
    // __class_getitem__ / __init_subclass__
    for (const char *dn : {"__class_getitem__", "__init_subclass__"}) {
        Str *kd = pyl_str_c(vm, dn);
        Value fv;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, D()), kd, &fv) && v_is_ptr(fv) && v_ptr(fv)->tt == T_FUNCTION) {
            Wrapper *w = (Wrapper *)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
            w->kind = W_CLASSMETHOD;
            w->a = fv;
            w->b = VAL_NONE;
            w->c = VAL_NONE; // gc_alloc 不清零：四槽逐一写全（真类型化轮扩槽）
            w->d = VAL_NONE;
            gc_barrier(vm, (GCObject *)w, w->a);                       // 清扫窗口内 Wrapper 为 OLD、fv 可为幼年
            dict_set_str_internal(vm, ::pyl::root_arg(vm, D()), kd, v_ptrv(w)); // 新包装对象到手即写入已挂根的字典，其间无 GC 点
        }
    }
    // __new__：类体里按普通函数定义的，CPython 在建类时自动包成 staticmethod（隐式静态方法：以
    // cls为首参、访问时不绑定）。
    {
        Str *kn = pyl_str_c(vm, "__new__");
        Value fv;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, D()), kn, &fv) && v_is_ptr(fv) && v_ptr(fv)->tt == T_FUNCTION) {
            Wrapper *w = (Wrapper *)gc_alloc(vm, T_WRAPPER, sizeof(Wrapper));
            w->kind = W_STATICMETHOD;
            w->a = fv;
            w->b = VAL_NONE;
            w->c = VAL_NONE; // 同上
            w->d = VAL_NONE;
            gc_barrier(vm, (GCObject *)w, w->a); // 清扫窗口内 Wrapper 为 OLD、fv 可为幼年
            dict_set_str_internal(vm, ::pyl::root_arg(vm, D()), kn, v_ptrv(w));
        }
        for (uint32_t i = 0; i < t->nmro; i++) {
            Type *b = t->mro[i];
            Value v;
            if (b->dict && dict_get_str_internal(vm, ::pyl::root_arg(vm, b->dict), kn, &v)) {
                if (b != vm.object_type)
                    t->vm_flags |= TF_HAS_NEW;
                break;
            }
        }
    }
    // 限定名槽位（__qualname__）：class 语句经第 4 参传入（编译期算出的 Outer.<locals>.C）
    {
        Value q = arg3_v;
        Root<Value> lpq(RootLocalTag{}, vm, q); // __qualname__ 从字典取走后只存 C 局部，跨 dict_del 重入须保活
        if (!(v_is_ptr(q) && v_ptr(q)->tt == T_STR)) {
            q = VAL_UNDEF;
            Value qd;
            Str *kqual = pyl_str_c(vm, "__qualname__");
            if (dict_get_str_internal(vm, ::pyl::root_arg(vm, D()), kqual, &qd) && v_is_ptr(qd) && v_ptr(qd)->tt == T_STR) {
                q = qd;
                dict_del_str_internal(vm, ::pyl::root_arg(vm, D()),
                             kqual); // CPython type.__new__ 同型：取走作槽位，不留在类字典
            }
        }
        t->qualname = (v_is_ptr(q) && v_ptr(q)->tt == T_STR) ? (Str *)v_ptr(q) : NAME();
        gc_barrier(vm, (GCObject *)t, v_ptrv(t->qualname)); // 清扫窗口内 Type 为 OLD、qualname 可为幼年 Str
        // 类字典缺 __module__ 时补调用方模块名（class 语句的类体首部已带 __module__ = __name__；这里兜住动态建类）。
        Value have;
        Str *kmod = pyl_str_c(vm, "__module__");
        if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, D()), kmod, &have)) {
            Dict *cenv = caller_env(vm);
            Value mn;
            if (cenv && dict_get_str_internal(vm, ::pyl::root_arg(vm, cenv), pyl_str_c(vm, "__name__"), &mn))
                dict_set_str_internal(vm, ::pyl::root_arg(vm, D()), kmod, mn);
        }
    }
    // ③ __set_name__：本类字典中定义了 __set_name__ 的值按字典序回调（CPython type_new_set_names 同型）。
    //    只扫本类字典（继承来的不补调）；回调可任意分配/改类字典——先快照名字并把值挂根。
    {
        Root<Str> rksn(vm, pyl_str_c(vm, "__set_name__"));
        Root<Value> pcd(vm, v_ptrv(D())); // 类字典可搬：快照期间每次按根槽重取
        // H-40：名字（类字典键）也在回调可删键后被 GC 回收/复用，必须与值一样挂根槽。
        std::vector<RootScope::Slot> nslots;
        std::vector<RootScope::Slot> vslots;
        for (uint32_t i = 0;; i++) {
            Dict *cd = (Dict *)v_ptr(pcd.get());
            if (!cd->entries || i >= cd->esize)
                break;
            Entry &e = cd->entries[i];
            if (e.k == VAL_UNDEF || !v_is_ptr(e.v))
                continue;
            Value tv = pyl_type_of(vm, e.v);
            if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_TYPE))
                continue;
            if (type_find_attr(vm, (Type *)v_ptr(tv), (Str *)v_ptr(rksn.value())) == VAL_UNDEF)
                continue;                      // 类字典非 generic：无重入
            nslots.push_back(scope.slot(e.k)); // 名字挂根：回调删键后仍保活/更新
            vslots.push_back(scope.slot(e.v)); // 值可搬：回调前按根槽取现地址
        }
        for (size_t i = 0; i < nslots.size(); i++) {
            Value val = scope.get(vslots[i]); // 值可搬：按根槽取现地址
            Value fn = pyl_lookup_special(vm, val, (Str *)v_ptr(rksn.value()));
            if (fn == VAL_UNDEF)
                continue; // 快照后被改掉（防御）
            Root<Value> pf(vm, fn);
            Value nm = scope.get(nslots[i]);
            Value args[2] = {v_ptrv(t), nm}; // __set_name__(owner, name)；self 已由 special lookup 绑定
            pyl_call(vm, pf.get(), args, 2); // 异常原样上抛（CPython 3.12 前口径）
        }
    }
    // ② __init_subclass__：沿新类的 MRO（跳过自身）取第一个自带者——隐式类方法，以 (cls, **kwds)调用
    {
        // 类语句经第 5 参传 kwds 字典
        Value kwds_v = kw_v;
        bool from_stmt = false;
        if (!v_is_ptr(kwds_v) && v_is_ptr(arg4_v) && v_ptr(arg4_v)->tt == T_DICT) {
            kwds_v = arg4_v;
            from_stmt = true;
        }
        Root<Value> lpk(RootLocalTag{}, vm, kwds_v); // 源字典跨键 __hash__/__eq__ 重入：每轮重取
        if (v_is_ptr(kwds_v) && from_stmt) {
            // 类语句形态：建一份不含 metaclass 的副本（原字典是用户可见的实参对象，不就地改）
            Value mk;
            if (dict_get_str_internal(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(kwds_v)), pyl_str_c(vm, "metaclass"), &mk)) {
                Root<Dict> rcopy(vm, pyl_new_dict(vm));
                for (uint32_t i = 0; i < ((Dict *)v_ptr(kwds_v))->esize; i++) {
                    Dict *src =
                        (Dict *)v_ptr(kwds_v); // 同 hook_kwds 拷贝：自定义键的 __hash__/__eq__ 可清空/改写源字典
                    if (!src->entries)
                        break;
                    if (src->entries[i].k == VAL_UNDEF)
                        continue;
                    Value k = src->entries[i].k, vv = src->entries[i].v;
                    Root<Value> pk(vm, k);
                    Root<Value> pv(vm, vv);
                    dict_set(vm, ::pyl::root_arg(vm, rcopy), k, vv);
                }
                dict_del_str_internal(vm, ::pyl::root_arg(vm, rcopy), pyl_str_c(vm, "metaclass"));
                kwds_v = rcopy->elive ? rcopy.value() : VAL_NONE;
            }
        }
        if (v_is_ptr(kwds_v) && !((Dict *)v_ptr(kwds_v))->elive)
            kwds_v = VAL_NONE; // 空字典视同无关键字参数
        Str *kisc = pyl_str_c(vm, "__init_subclass__");
        Value fn = VAL_UNDEF;
        for (uint32_t i = 1; i < t->nmro && fn == VAL_UNDEF; i++) {
            Type *b = t->mro[i];
            Value v;
            if (b->dict && dict_get_str_internal(vm, ::pyl::root_arg(vm, b->dict), kisc, &v))
                fn = v;
        }
        if (fn == VAL_UNDEF) {
            if (v_is_ptr(kwds_v)) // 文案里的类名用限定名（CPython 同）
                pyl_error(vm, EXC_TYPE, "%s.__init_subclass__() takes no keyword arguments",
                          t->qualname ? t->qualname->data : NAME()->data);
        } else {
            if (v_is_ptr(fn) && v_ptr(fn)->tt == T_WRAPPER)
                fn = ((Wrapper *)v_ptr(fn))->a; // classmethod：显式传 cls
            Value cv = v_ptrv(t);               // t 已在 scope 里挂根；钩子返回值到手即弃，其间无 GC 点
            pyl_call_kw(vm, fn, &cv, 1,
                        ::pyl::root_arg(vm, v_is_ptr(kwds_v) ? (Dict *)v_ptr(kwds_v) : (Dict *)nullptr));
        }
    }
    if (pending_initf != VAL_UNDEF) {
        Value iargs[4] = {v_ptrv(t), v_ptrv(NAME()), bases_v, dict_v};
        pyl_call_kw(vm, pending_initf, iargs, 4, ::pyl::root_arg(vm, hook_kwds_now()));
    }
    // 子类登记：钩子全部成功后写入各直接基类的弱引用表——半成品废类（__init_subclass__/元类 __init__ 抛错）不进表
    for (uint32_t i = 0; i < t->nbases; i++)
        register_subclass(vm, t->bases[i], t);
    vm.type_dict_epoch++;
    // 回收交给 CALL handler 的 gc_check（t 自 scope.keep 起已挂根，上面的脚本调用期间不会被回收）
    return v_ptrv(t);
}

// 编译器辅助 natives：__extend(list, iter) / __merge(dict, dict) / __unpack(iter, n) → tuple
static Value n_extend(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_LIST))
        pyl_error(vm, EXC_TYPE, "__extend expects list");
    List *l = (List *)v_ptr(ARG(0));
    if (v_is_ptr(ARG(1)) && (v_ptr(ARG(1))->tt == T_LIST || v_ptr(ARG(1))->tt == T_TUPLE)) {
        list_extend_bulk(vm, l, ARG(1));
        return VAL_NONE;
    }
    // it/out 仅 C 局部持有，跨 pyl_iternext 重入（__next__ 内的 gc_check）——IterGuard双根（next 刷新元素槽）。
    Value lv = ARG(0);
    Root<Value> lpl(RootLocalTag{}, vm, lv);
    IterGuard ig(vm, ARG(1));
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        list_push(vm, (List *)v_ptr(lv), out);
    }
    return VAL_NONE;
}
static Value n_merge(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    // mappingproxy（类 __dict__ 视图）可作 ** 展开源：按底层字典（CPython 的 ** 收任意映射）
    Value dst_v = ARG(0);
    Root<Value> lpd(RootLocalTag{}, vm, dst_v); // 目标/源都可能被键 __hash__ 重入搬迁：每轮重取
    Value src_v = ARG(1);
    if (v_is_ptr(src_v) && v_ptr(src_v)->tt == T_MAPPINGPROXY)
        src_v = v_ptrv(((MappingProxy *)v_ptr(src_v))->d);
    src_v = pyl_payload(vm, src_v, PK_DICT); // dict 子类实例：按载荷（实例留在实参槽上保活）
    if (!(v_is_ptr(dst_v) && v_ptr(dst_v)->tt == T_DICT) || !(v_is_ptr(src_v) && v_ptr(src_v)->tt == T_DICT))
        pyl_error(vm, EXC_TYPE, "__merge expects dicts");
    Root<Value> lps(RootLocalTag{}, vm, src_v);
    if (dict_merge_plain(vm, dst_v, src_v))
        return VAL_NONE;
    for (uint32_t i = 0; i < ((Dict *)v_ptr(src_v))->esize; i++) {
        Dict *src = (Dict *)v_ptr(src_v);
        if (src->entries[i].k == VAL_UNDEF)
            continue;
        // 键、值先按位拷出并钉住：dict_set 跑键的 __hash__ / __eq__ 期间，源字典里的这个条目可能被用户代码删掉（同
        // m_dict_update）
        Value k = src->entries[i].k, v = src->entries[i].v;
        Root<Value> pk(vm, k);
        Root<Value> pv(vm, v);
        dict_set(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(dst_v)), k, v);
    }
    return VAL_NONE;
}
static Value n_unpack(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    int64_t n;
    if (!v_as_int64(vm, ARG(1), &n) || n < 0 || n > 255)
        pyl_error(vm, EXC_TYPE, "invalid unpack count");
    Root<List> l(vm, pyl_new_list(vm)); // 构造窗：迭代源可为生成器/实例
    IterGuard ig(vm, ARG(0));
    Value out;
    while (true) {
        if (!ig.next(&out) || l->size > (uint32_t)n + 1)
            break;
        list_push(vm, l, out);
    }
    if ((int64_t)l->size != n) {
        if ((int64_t)l->size > n)
            pyl_error(vm, EXC_VALUE, "too many values to unpack (expected %lld)", (long long)n);
        pyl_error(vm, EXC_VALUE, "not enough values to unpack (expected %lld, got %u)", (long long)n, l->size);
    }
    Value tv = v_ptrv(pyl_new_tuple(vm, l->items, l->size));
    return tv;
}

// __unpack_ex__(src, before, after) → (head_tuple, mid_list, tail_tuple)：a, *b, c = ...
static Value n_unpack_ex(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 3);
    int64_t before, after;
    if (!v_as_int64(vm, ARG(1), &before) || !v_as_int64(vm, ARG(2), &after) || before < 0 || after < 0 ||
        before > 255 || after > 255 || before + after > 255)
        pyl_error(vm, EXC_TYPE, "invalid unpack counts");
    Root<List> l(vm, pyl_new_list(vm)); // 构造窗：迭代源可为生成器/实例
    IterGuard ig(vm, ARG(0));
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        list_push(vm, l, out);
    }
    // unpin 后移：head/tail 建 tuple 前l->items 仍被读——撤钉过早
    if ((int64_t)l->size < before + after)
        pyl_error(vm, EXC_VALUE, "not enough values to unpack (expected at least %lld, got %u)",
                  (long long)(before + after), l->size);
    List *mid = pyl_new_list(vm);
    for (int64_t i = before; i < (int64_t)l->size - after; i++)
        list_push(vm, mid, l->items[i]);
    Tuple *head = pyl_new_tuple(vm, l->items, (uint32_t)before);
    Tuple *tail = pyl_new_tuple(vm, l->items + l->size - after, (uint32_t)after); // ctor 窗会收走 head
    Value parts[3] = {v_ptrv(head), v_ptrv(mid), v_ptrv(tail)};
    Value r = v_ptrv(pyl_new_tuple(vm, parts, 3));
    return r;
}

// __import_star__(name)：from x import * —— 模块 globals 并入调用方 env（跳过 '_' 前缀）
static Value n_import_star(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "__import_star__ expects module name");
    RootScope scope(vm);
    // 相对名新建产物无根——跨 pyl_import_module 的脚本执行保活
    Value rnamev = v_ptrv(pyl_resolve_import(vm, (Str *)v_ptr(ARG(0))));
    Root<Value> lp_rname(RootLocalTag{}, vm, rnamev);
    Module *m = pyl_import_module(vm, (Str *)v_ptr(rnamev));
    Frame *ci = vm.co->ci;
    if (!ci || !ci->func || !v_is_ptr(*ci->func) || v_ptr(*ci->func)->tt != T_FUNCTION)
        return VAL_NONE;
    Function *fn = (Function *)v_ptr(*ci->func);
    if (fn->nupvals < 1)
        return VAL_NONE;
    Value envv = *fn->upvals[0]->slot;
    if (!(v_is_ptr(envv) && v_ptr(envv)->tt == T_DICT))
        return VAL_NONE;
    Root<Value> lpenv(RootLocalTag{}, vm, envv); // __all__ 迭代/pyl_getattr/dict_set 可重入搬迁：env 随槽更新
    Dict *src = m->globals;
    scope.pin(v_ptrv(m));
    Value allv;
    // pyl_str_c 可分配搬迁：字典指针在取名之后再取（Module 非移动，m->globals 恒为现态）
    Str *all_name = pyl_str_c(vm, "__all__");
    src = m->globals;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, src), all_name, &allv)) {
        IterGuard ig(vm, allv);
        Value item;
        while (true) {
            if (!ig.next(&item))
                break;
            if (!(v_is_ptr(item) && v_ptr(item)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "Item in %s.__all__ must be str, not %s", m->name ? m->name->data : "module",
                          pyl_type_name(vm, item));
            Str *k = (Str *)v_ptr(item);
            Root<Value> pk(vm, item);
            Value vv = pyl_getattr(vm, v_ptrv(m), k);
            k = (Str *)v_ptr(pk.get()); // __getattr__ 可重入搬迁：按根槽重取
            dict_set_str_internal(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(envv)), k, vv); // 迭代/getattr 后 env 必须重取
        }
        return VAL_NONE;
    }
    for (uint32_t i = 0;; i++) { // nogc: 每轮只调 dict_set（键恒为 str，不跑用户代码），本轮不产出对象
        src = m->globals;        // 每轮从 m 重取（防御；dict_set 对 str 键不跑用户代码）
        if (i >= src->esize)
            break;
        Value kv = src->entries[i].k, vv = src->entries[i].v; // 先按位拷出，再判型
        if (kv == VAL_UNDEF)
            continue;
        // 键必须是字符串：模块字典可被 vars(m)[1] = 2 改出非 str 键，此前直接强转 Str* 再读 k->len——把 int 1
        // 的位型当指针解引用，段错误。
        if (!(v_is_ptr(kv) && v_ptr(kv)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "Key in %s.__dict__ must be str, not %s", m->name ? m->name->data : "module",
                      pyl_type_name(vm, kv));
        Str *k = (Str *)v_ptr(kv);
        if (k->len == 0 || k->data[0] == '_')
            continue;
        dict_set_str_internal(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(envv)), k, vv);
    }
    return VAL_NONE;
}

// functools.reduce：f, iterable[, initializer]
Value n_reduce(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    RootScope scope(vm);
    Value f = ARG(0);
    Value acc = VAL_NONE;
    bool has_acc = false;
    if (nargs >= 3) {
        acc = ARG(2);
        has_acc = true;
    }
    RootScope::Slot sf = scope.slot(f);                             // f 也可搬（函数/可调用对象）；迭代后从槽重取
    RootScope::Slot pin_acc = scope.slot(has_acc ? acc : VAL_NONE); // 累加器槽：换值不换槽
    Value iter_v = ARG(1);
    if (v_is_ptr(iter_v) && (v_ptr(iter_v)->tt == T_LIST || v_ptr(iter_v)->tt == T_TUPLE)) {
        // 精确 list/tuple 直接按下标遍历：免通用迭代器对象与每次 iternext 分派
        RootScope::Slot sit = scope.slot(iter_v);
        uint32_t idx = 0;
        while (true) {
            Value itv = scope.get(sit);
            GCObject *o = v_ptr(itv);
            uint32_t n = o->tt == T_LIST ? ((List *)o)->size : ((Tuple *)o)->len;
            if (idx >= n)
                break;
            Value v = o->tt == T_LIST ? ((List *)o)->items[idx] : ((Tuple *)o)->items[idx];
            idx++;
            if (!has_acc) {
                has_acc = true;
                scope.set(pin_acc, v);
                continue;
            }
            Value cur = scope.get(pin_acc);
            Value args2[2] = {cur, v};
            acc = pyl_call(vm, scope.get(sf), args2, 2);
            scope.set(pin_acc, acc);
        }
        if (!has_acc)
            pyl_error(vm, EXC_TYPE, "reduce() of empty iterable with no initial value");
        return scope.get(pin_acc);
    }
    // 先建迭代器（可跑 __iter__/搬迁 GC），再从实参槽取 f/initializer——提前缓存的裸 Value
    // 会指向 from-space 旧地址。
    RootScope::Slot sit = scope.slot(pyl_getiter(vm, ARG(1)));
    while (true) {
        Value v;
        if (!pyl_iternext(vm, scope.get(sit), &v))
            break;
        if (!has_acc) {
            acc = v;
            has_acc = true;
            scope.set(pin_acc, acc);
            continue;
        }
        Value cur = scope.get(pin_acc); // iternext 可能搬迁累加器
        Value args2[2] = {cur, v};
        acc = pyl_call(vm, scope.get(sf), args2, 2);
        scope.set(pin_acc, acc);
    }
    if (!has_acc)
        pyl_error(vm, EXC_TYPE, "reduce() of empty iterable with no initial value");
    return scope.get(pin_acc);
}

static Value n_delitem(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 2);
    pyl_delitem(vm, ARG(0), ARG(1));
    return VAL_NONE;
}

// __delglobal__(name)
static Value n_delglobal(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "__delglobal__ expects str");
    Frame *ci = vm.co->ci;
    if (!ci || !ci->func || !v_is_ptr(*ci->func) || v_ptr(*ci->func)->tt != T_FUNCTION)
        return VAL_NONE;
    Function *fn = (Function *)v_ptr(*ci->func);
    if (fn->nupvals < 1)
        return VAL_NONE;
    Value envv = *fn->upvals[0]->slot;
    if (v_is_ptr(envv) && v_ptr(envv)->tt == T_DICT) {
        Value nm_v = ARG(0);
        Root<Value> pnm(RootLocalTag{}, vm, nm_v);
        auto NM = [&]() -> Str * { return (Str *)v_ptr(nm_v); };
        if (!dict_del_str_internal(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(envv)), NM()))
            pyl_error(vm, EXC_NAME, "name '%s' is not defined", NM()->data); // CPython del 缺失即 NameError
    }
    return VAL_NONE;
}

void rt_init_type_methods(VM &vm, Type *tp) {
    {
        static const struct {
            const char *name = nullptr;
            NativeFn fn;
        } TN[] = {{"__new__", n_type_new},         {"__init__", n_type_init},
                  {"__call__", n_type_call},       {"__getattribute__", n_type_getattribute},
                  {"__setattr__", n_type_setattr}, {"__delattr__", n_type_delattr}};
        for (auto &e : TN) {
            Native *tn = (Native *)gc_alloc(vm, T_NATIVE, sizeof(Native));
            tn->name = nullptr;
            tn->fn = nullptr;
            tn->user = nullptr;
            tn->user_free = nullptr;
            tn->owner = VAL_NONE;
            tn->name = pyl_str_c(vm, e.name);
            tn->fn = e.fn;
            dict_set_str_internal(vm, ::pyl::root_arg(vm, tp->dict), tn->name, v_ptrv(tn));
        }
    }
    {
        auto hang_pk = [&](uint8_t pk, const char *nm, NativeFn fn, void *user) {
            Native *n = (Native *)gc_alloc(vm, T_NATIVE, sizeof(Native));
            n->name = nullptr;
            n->fn = nullptr;
            n->user = nullptr;
            n->user_free = nullptr;
            n->owner = VAL_NONE;
            n->name = pyl_str_c(vm, nm);
            n->fn = fn;
            n->user = user;
            dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.prim_types[pk]->dict), n->name, v_ptrv(n));
        };
        hang_pk(PK_PROPERTY, "fget", m_prop_field, (void *)(uintptr_t)0);
        hang_pk(PK_PROPERTY, "fset", m_prop_field, (void *)(uintptr_t)1);
        hang_pk(PK_PROPERTY, "fdel", m_prop_field, (void *)(uintptr_t)2);
        hang_pk(PK_PROPERTY, "__doc__", m_prop_field, (void *)(uintptr_t)3);
        hang_pk(PK_PROPERTY, "getter", m_prop_getter, nullptr);
        hang_pk(PK_PROPERTY, "setter", m_prop_setter, nullptr);
        hang_pk(PK_PROPERTY, "deleter", m_prop_deleter, nullptr);
        hang_pk(PK_PROPERTY, "__get__", m_prop_du_get, nullptr);
        hang_pk(PK_PROPERTY, "__set__", m_prop_du_set, nullptr);
        hang_pk(PK_PROPERTY, "__delete__", m_prop_du_del, nullptr);
        hang_pk(PK_PROPERTY, "__isabstractmethod__", m_descr_isabstract, (void *)(uintptr_t)PK_PROPERTY);
        hang_pk(PK_PROPERTY, "__new__", n_descr_new, nullptr);
        hang_pk(PK_PROPERTY, "__init__", n_descr_init, nullptr);
        hang_pk(PK_CLASSMETHOD, "__func__", m_descr_func, (void *)(uintptr_t)PK_CLASSMETHOD);
        hang_pk(PK_CLASSMETHOD, "__get__", m_descr_du_get, (void *)(uintptr_t)PK_CLASSMETHOD);
        hang_pk(PK_CLASSMETHOD, "__isabstractmethod__", m_descr_isabstract, (void *)(uintptr_t)PK_CLASSMETHOD);
        hang_pk(PK_CLASSMETHOD, "__new__", n_descr_new, nullptr);
        hang_pk(PK_CLASSMETHOD, "__init__", n_descr_init, nullptr);
        hang_pk(PK_STATICMETHOD, "__func__", m_descr_func, (void *)(uintptr_t)PK_STATICMETHOD);
        hang_pk(PK_STATICMETHOD, "__get__", m_descr_du_get, (void *)(uintptr_t)PK_STATICMETHOD);
        hang_pk(PK_STATICMETHOD, "__isabstractmethod__", m_descr_isabstract, (void *)(uintptr_t)PK_STATICMETHOD);
        hang_pk(PK_STATICMETHOD, "__new__", n_descr_new, nullptr);
        hang_pk(PK_STATICMETHOD, "__init__", n_descr_init, nullptr);
    }
}

// __pyl_nt_new(cls, *field_values)：namedtuple 原生构造快路——一次 C 调用建载荷 tuple、
// 建实例并逐字段写属性（等价原 tuple.__new__ + 逐字段 object.__setattr__）。
static Value n_pyl_nt_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "__pyl_nt_new() missing cls");
    Value clsv = ARG(0);
    if (!(v_is_ptr(clsv) && v_ptr(clsv)->tt == T_TYPE))
        pyl_error(vm, EXC_TYPE, "__pyl_nt_new() argument 1 must be a class");
    Type *t = (Type *)v_ptr(clsv);
    Value names_v = VAL_UNDEF;
    for (uint32_t mi = 0; mi < t->nmro && names_v == VAL_UNDEF; mi++) {
        Dict *d = t->mro[mi]->dict;
        if (d)
            dict_get_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "_fields"), &names_v);
    }
    if (!v_is_ptr(names_v) || v_ptr(names_v)->tt != T_TUPLE)
        pyl_error(vm, EXC_TYPE, "__pyl_nt_new(): class has no _fields tuple");
    RootScope scope(vm);
    RootScope::Slot snames = scope.slot(names_v);
    Tuple *names = (Tuple *)v_ptr(scope.get(snames));
    uint32_t nf = names->len;
    if ((uint32_t)(nargs - 1) != nf)
        pyl_error(vm, EXC_TYPE, "__pyl_nt_new() expects %u field values, got %d", nf, nargs - 1);
    Tuple *payload = pyl_new_tuple(vm, vm.co->vs.slots + args_base + 1, nf);
    RootScope::Slot spayload = scope.slot(v_ptrv(payload));
    Instance *in = (Instance *)gc_alloc(vm, T_INSTANCE, sizeof(Instance));
    in->type = t;
    gc_note_instance_finalizable(vm, (GCObject *)in);
    gc_barrier(vm, (GCObject *)in, v_ptrv(t));
    in->attrs_version = 0;
    in->attrs = nullptr;
    inst_set_payload(vm, in, scope.get(spayload));
    RootScope::Slot pobj = scope.slot(v_ptrv(in));
    for (uint32_t i = 0; i < nf; i++) {
        Tuple *nm = (Tuple *)v_ptr(scope.get(snames));
        if (!v_is_ptr(nm->items[i]) || v_ptr(nm->items[i])->tt != T_STR)
            pyl_error(vm, EXC_TYPE, "__pyl_nt_new(): invalid field name");
        Str *fname = (Str *)v_ptr(nm->items[i]);
        Tuple *pl = (Tuple *)v_ptr(scope.get(spayload));
        Value v = pl->items[i];
        pyl_inst_setattr_generic(vm, scope.get(pobj), fname, v);
    }
    return scope.get(pobj);
}

void rt_reg_class(VM &vm) {
    rt_reg_native(vm, "__create_class__", n_create_class);
    rt_reg_native(vm, "__pyl_nt_new", n_pyl_nt_new);
    rt_reg_native(vm, "__param_names__", n_param_names);
    rt_reg_native(vm, "__exc_match__", n_exc_match);
    rt_reg_native(vm, "__extend", n_extend);
    rt_reg_native(vm, "__merge", n_merge);
    rt_reg_native(vm, "__unpack", n_unpack);
    rt_reg_native(vm, "__unpack_ex", n_unpack_ex);
    rt_reg_native(vm, "__import_star__", n_import_star);
    rt_reg_native(vm, "__delitem__", n_delitem)->fast_id = NAT_FAST_DELITEM;
    rt_reg_native(vm, "__delglobal__", n_delglobal);
    rt_reg_native(vm, "input", n_input);
    rt_reg_native(vm, "quit", n_quit);
    rt_reg_native(vm, "exit", n_quit);
}

} // namespace pyl

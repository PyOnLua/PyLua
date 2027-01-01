// obj_attr_get.cpp — pyl_trygetattr / pyl_getattr 与注解访问
#include "object_internal.h"

namespace pyl {

bool pyl_trygetattr(VM &vm, Value obj, Str *name, Value *out) {
    Root<Value> pname(vm, v_ptrv(name)); // 慢路径跨回调未挂根 name 可被 Major GC 回收（L3）
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_FRAME) {
        if (mon_frame_getattr(vm, (FrameObj *)v_ptr(obj), name, out))
            return true;
        return false;
    }
    static const ExcKind ATTR[] = {EXC_ATTRIBUTE};
    if (v_is_ptr(obj)) {
        GCObject *o = v_ptr(obj);
        if (o->tt == T_SUPER) { // 罕见路径：pcall 包 getattr 精确捕获
            Value getattr_fn;
            if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "getattr"), &getattr_fn))
                return false;
            Value gargs[2] = {obj, pname.get()};
            return try_call_swallows(vm, getattr_fn, gargs, 2, 1, ATTR, out);
        }
        if (o->tt == T_INSTANCE) {
            // 实例可搬 + attrs 字典的键 __eq__ 可重入（generic 实例字典）：typed 根，
            // obj/in 都在每次潜在重入后从根槽重取。
            Root<Instance> robj(vm, (Instance *)o);
            auto IN = [&]() -> Instance * {
                NoGCGuard nogc(vm);
                return robj.raw(nogc);
            };
            Instance *in = IN();
            // 实例级 __getattribute__：hasattr/三参 getattr 同走用户钩子；AttributeError 视同未命中。
            if (pyl_type_has_custom_getattribute(vm, in->type)) {
                Type *owner = nullptr;
                Value hook = type_find_attr_owner(vm, in->type, pyl_str_c(vm, "__getattribute__"), &owner);
                if (hook != VAL_UNDEF && owner && owner != vm.object_type) {
                    Value r;
                    Value hargs[2] = {robj.value(), pname.get()};
                    if (pyl_pcall(vm, hook, hargs, 2, &r) == 0) {
                        *out = r;
                        return true;
                    }
                    if (!exc_is(vm, r, EXC_ATTRIBUTE))
                        pyl_throw(vm, r);
                    Value ga = type_find_attr(vm, IN()->type, pyl_rstr(vm, RID_GETATTR));
                    if (ga != VAL_UNDEF) {
                        name = NAME();
                        Value gargs[2] = {robj.value(), pname.get()};
                        return try_call_swallows(vm, ga, gargs, 2, 1, ATTR, out);
                    }
                    return false;
                }
            }
            in = IN(); // 钩子判定可搬迁
            name = NAME();
            if (dunder_name(name, 9) && str_eq(name, pyl_rstr(vm, RID_CLASS))) {
                *out = v_ptrv(in->type);
                return true;
            }
            if (dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) { // 实例属性字典（同 pyl_getattr）
                pyl_materialize_lazy_traceback(vm, robj.value());
                pyl_inst_materialize(vm, robj.value()); // shape 快速模式 → 字典模式（幂等）
                *out = v_ptrv(IN()->attrs);
                return true;
            }
            { // getset 字段（p.fget / cm.__func__ 等）：原生载荷直读，先于实例字典
                Value fv;
                if (descr_field_get(vm, robj.value(), name, &fv)) {
                    *out = fv;
                    return true;
                }
                in = IN();
                name = NAME();
            }
            if (in->type->payload_kind == PK_DEFAULTDICT && str_eq(name, pyl_str_c(vm, "default_factory"))) {
                in = IN();
                Value pl = inst_payload(in);
                if (v_is_ptr(pl) && v_ptr(pl)->tt == T_DEFAULTDICT) {
                    Value f = ((DefaultDict *)v_ptr(pl))->default_factory;
                    *out = (f == VAL_UNDEF ? VAL_NONE : f);
                    return true;
                }
                *out = VAL_NONE;
                return true;
            }
            Value av;
            Value cv = type_find_attr(vm, in->type, name);
            in = IN(); // 防御：类字典遍历期间的分配/搬迁
            name = NAME();
            if (cv != VAL_UNDEF) {
                Root<Value> lpcv(RootLocalTag{}, vm, cv); // inst_attr_get 可重入：cv 随根槽更新
                // 通用描述符：__get__ 抛 AttributeError 视同未命中（三参 getattr/hasattr 语义）
                Value gv;
                int gst = descr_instance_get(vm, robj.value(), name, cv, &gv, true, true);
                if (gst > 0) {
                    *out = gv;
                    return true;
                }
                if (gst < 0)
                    return false;
                cv = lpcv.get();
                name = NAME();
                if (inst_attr_get(vm, ::pyl::root_arg(vm, in), name, &av)) {
                    *out = av;
                    return true;
                }
                cv = lpcv.get();
                if (v_is_ptr(cv) && (v_ptr(cv)->tt == T_FUNCTION || v_ptr(cv)->tt == T_NATIVE)) {
                    *out = bind_method(vm, robj.value(), cv);
                    return true;
                }
                *out = cv;
                return true;
            }
            if (inst_attr_get(vm, ::pyl::root_arg(vm, in), name, &av)) {
                *out = av;
                return true;
            }
            in = IN();
            name = NAME();
            Value ga = type_find_attr(vm, in->type, pyl_rstr(vm, RID_GETATTR));
            if (ga != VAL_UNDEF) {
                name = NAME();
                Value gargs[2] = {robj.value(), pname.get()}; // 未绑定函数：显式传 self
                return try_call_swallows(vm, ga, gargs, 2, 1, ATTR, out);
            }
            return false;
        }
        if (o->tt == T_PLUGIN) { // v5：与 pyl_getattr 的 T_PLUGIN 分支同序（hasattr/三参 getattr 可探）
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (dunder_name(name, 9) && str_eq(name, pyl_rstr(vm, RID_CLASS)) && po->type) {
                *out = v_ptrv(po->type);
                return true;
            }
            if (plugin_allows_attrs(hk) && dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) {
                if (!po->attrs) {
                    po->attrs = pyl_new_dict(vm);
                    gc_barrier(vm, o, v_ptrv(po->attrs));
                }
                *out = v_ptrv(po->attrs);
                return true;
            }
            if (po->type) { // ① 类型字典
                Value cv = type_find_attr(vm, po->type, name);
                name = NAME();
                if (cv != VAL_UNDEF) {
                    Root<Value> lpcv(RootLocalTag{}, vm, cv);
                    uint32_t dk = pyl_descr_kind(vm, cv);
                    if (dk) {
                        Value outv, exc;
                        int rc = descr_get_call(vm, cv, obj, v_ptrv(po->type), &outv, &exc);
                        if (rc > 0) {
                            *out = outv;
                            return true;
                        }
                        if (rc < 0)
                            return false; // AttributeError 视同未命中（与实例路径同律）
                        *out = cv;        // 无 __get__ 的数据描述符：对象本身
                        return true;
                    }
                    cv = lpcv.get();
                    if (v_is_ptr(cv) && (v_ptr(cv)->tt == T_FUNCTION || v_ptr(cv)->tt == T_NATIVE)) {
                        *out = bind_method(vm, obj, cv);
                        return true;
                    }
                    *out = cv;
                    return true;
                }
            }
            if (hk && hk->getattr) { // ② 钩子（err=1 视同未命中）
                int err = 0;
                Value r = pyl_ext_hook_getattr(vm, po, name, &err);
                name = NAME();
                if (!err) {
                    *out = r;
                    return true;
                }
            }
            if (po->attrs) { // ③ 脚本属性字典
                Value av;
                if (dict_get_str_internal(vm, ::pyl::root_arg(vm, po->attrs), name, &av)) {
                    *out = av;
                    return true;
                }
                name = NAME();
            }
            if (hk && PYL_OBJ_HAS(hk, enter) && hk->enter && dunder_name(name, 9) &&
                strcmp(name->data, "__enter__") == 0) {
                *out = pyl_ext_make_ctx_method(vm, po, false);
                return true;
            }
            if (hk && PYL_OBJ_HAS(hk, exit) && hk->exit && dunder_name(name, 8) &&
                strcmp(name->data, "__exit__") == 0) {
                *out = pyl_ext_make_ctx_method(vm, po, true);
                return true;
            }
            return false;
        }
        if (o->tt == T_FUNCTION) { // 函数属性（与 pyl_getattr 的 T_FUNCTION 分支同序；未命中落方法表）
            // 函数 attrs（= __dict__）可被用户写入非 str 键而变 generic；dict_get_str_internal 只按
            // str 键探测、不跑用户代码。仍钉住 fn（槽随 GC 更新，防御性）。
            Root<Value> pfn(vm, obj);
            Function *fn = (Function *)v_ptr(pfn.get());
            Value fav;
            if (fn->slots && dict_get_str_internal(vm, ::pyl::root_arg(vm, fn->slots), name, &fav)) {
                *out = fav;
                return true;
            }
            fn = (Function *)v_ptr(pfn.get()); // 防御性重取（查找不重入）
            name = NAME();
            if (dunder_name(name, 7) &&
                (str_eq(name, pyl_str_c(vm, "__globals__")) || str_eq(name, pyl_rstr(vm, RID_MODULE)) ||
                 str_eq(name, pyl_str_c(vm, "__code__")))) {
                *out = pyl_getattr(vm, pfn.get(), name); // 数据描述符：先于 __dict__（同 pyl_getattr）
                return true;
            }
            if (fn->attrs && dict_get_str_internal(vm, ::pyl::root_arg(vm, fn->attrs), name, &fav)) {
                *out = fav;
                return true;
            }
            fn = (Function *)v_ptr(pfn.get()); // 同上：防御性重取
            name = NAME();
            if (fn->p->name && str_eq(name, pyl_rstr(vm, RID_NAME))) {
                *out = v_ptrv(fn->p->name);
                return true;
            }
            if (str_eq(name, pyl_str_c(vm, "__annotations__")) || str_eq(name, pyl_str_c(vm, "__annotate__")) ||
                str_eq(name, pyl_str_c(vm, "__type_params__")) || str_eq(name, pyl_str_c(vm, "__defaults__")) ||
                str_eq(name, pyl_str_c(vm, "__kwdefaults__")) || str_eq(name, pyl_rstr(vm, RID_DICT)) ||
                str_eq(name, pyl_str_c(vm, "__doc__")) || str_eq(name, pyl_str_c(vm, "__qualname__"))) {
                *out = pyl_getattr(vm, pfn.get(), name); // 前面的 dict_get 可重入搬迁：用根槽真相
                return true;
            }
            // 未命中继续落方法表/prim_kind：同步根槽真相，避免后续使用已搬迁的旧 obj/o。
            o = v_ptr(obj = pfn.get()); // pinlocal: 赋值同步根槽（非重入后读取旧 obj）
        }
        if (o->tt == T_TYPE) {
            Type *t = (Type *)o;
            auto meta_getattr_swallow = [&](Value *res) -> bool {
                Type *mt = t->meta ? t->meta : vm.prim_types[PK_TYPE];
                if (mt == vm.prim_types[PK_TYPE])
                    return false;
                Value hf = type_find_attr(vm, mt, pyl_rstr(vm, RID_GETATTR));
                if (v_is_ptr(hf) && (v_ptr(hf)->tt == T_FUNCTION || v_ptr(hf)->tt == T_NATIVE)) {
                    Value hargs[2] = {obj, pname.get()};
                    return try_call_swallows(vm, hf, hargs, 2, 1, ATTR, res);
                }
                return false;
            };
            // 元类覆盖 __getattribute__：与 pyl_getattr 同口径（先于默认类字典查找）。
            // AttributeError 回落元类 __getattr__（CPython slot_tp_getattro_hook）。
            Type *mt0 = t->meta ? t->meta : vm.prim_types[PK_TYPE];
            if (mt0 != vm.prim_types[PK_TYPE]) {
                Value gf = type_find_attr(vm, mt0, pyl_str_c(vm, "__getattribute__"));
                if (v_is_ptr(gf) && v_ptr(gf)->tt == T_FUNCTION) {
                    Value gargs[2] = {obj, pname.get()};
                    Value r;
                    if (pyl_pcall(vm, gf, gargs, 2, &r) == 0) {
                        *out = r;
                        return true;
                    }
                    if (!exc_is(vm, r, EXC_ATTRIBUTE))
                        pyl_throw(vm, r);
                    return meta_getattr_swallow(out);
                }
            }
            name = NAME();
            if (t->name && str_eq(name, pyl_rstr(vm, RID_NAME))) {
                *out = v_ptrv(t->name);
                return true;
            }
            {
                Value sv;
                if (type_getset_attr(vm, t, name, &sv)) {
                    *out = sv;
                    return true;
                }
            }
            // 元类数据描述符优先于类自身字典（CPython type_getattro）
            {
                Value mout, mex;
                int mrc = meta_data_descr_get(vm, t, obj, name, &mout, &mex);
                if (mrc > 0) {
                    *out = mout;
                    return true;
                }
                if (mrc < 0)
                    return meta_getattr_swallow(out);
            }
            name = NAME();
            Value cv = type_find_attr(vm, t, name);
            name = NAME();
            if (cv == VAL_UNDEF && t->meta && t->meta != t) {
                // 类自身 MRO 未命中：回落到元类的 MRO（同 pyl_getattr——普通方法绑定到类，元类上的 classmethod
                // 绑定到元类自己）
                Value mv = type_find_attr(vm, t->meta, name);
                if (mv != VAL_UNDEF) {
                    // 通用描述符：元类属性以 (C, meta) 调 __get__；AttributeError 回落元类 __getattr__
                    if (v_is_ptr(mv)) {
                        Root<Value> lpmv(RootLocalTag{}, vm, mv);
                        uint32_t dk = pyl_descr_kind(vm, lpmv.get());
                        if (dk != 0) {
                            if (dk & TF_HAS_GET) {
                                Value exc;
                                int rc = descr_get_call(vm, lpmv.get(), obj, v_ptrv(t->meta), out, &exc);
                                if (rc > 0)
                                    return true;
                                if (rc < 0)
                                    return meta_getattr_swallow(out);
                            }
                            *out = lpmv.get();
                            return true;
                        }
                        mv = lpmv.get();
                    }
                    if (v_is_ptr(mv) && (v_ptr(mv)->tt == T_FUNCTION || v_ptr(mv)->tt == T_NATIVE)) {
                        *out = bind_method(vm, obj, mv);
                        return true;
                    }
                    *out = mv;
                    return true;
                }
            }
            name = NAME();
            if (cv == VAL_UNDEF) { // 合成槽位（同 pyl_getattr）
                if (str_eq(name, pyl_str_c(vm, "__qualname__"))) {
                    *out = t->qualname ? v_ptrv(t->qualname) : (t->name ? v_ptrv(t->name) : VAL_NONE);
                    return true;
                }
                if (str_eq(name, pyl_rstr(vm, RID_MODULE)) && type_is_static(vm, t)) {
                    *out = v_ptrv(pyl_str_c(vm, "builtins"));
                    return true;
                }
                // 元类 __getattr__：默认查找未命中时调用（与 pyl_getattr 同口径）
                return meta_getattr_swallow(out);
            }
            // 通用描述符：C.x 以 (None, C) 调 __get__；AttributeError 回落元类 __getattr__（三参 getattr 语义）
            if (v_is_ptr(cv)) {
                Root<Value> pcv(RootLocalTag{}, vm, cv);
                uint32_t dk = pyl_descr_kind(vm, pcv.get());
                if (dk != 0) {
                    if (dk & TF_HAS_GET) {
                        Value exc;
                        int rc = descr_get_call(vm, pcv.get(), VAL_NONE, obj, out, &exc);
                        if (rc > 0)
                            return true;
                        if (rc < 0)
                            return meta_getattr_swallow(out);
                    }
                    *out = pcv.get();
                    return true;
                }
                cv = pcv.get();
            }
            *out = cv;
            return true;
        }
        if (o->tt == T_MODULE) {
            Module *m = (Module *)o;
            if (dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) { // 模块命名空间（CPython 同）
                *out = v_ptrv(m->globals);
                return true;
            }
            if (dunder_name(name, 7) && str_eq(name, pyl_str_c(vm, "__annotations__"))) { // PEP 649：惰性
                *out = module_annotations(vm, m);
                return true;
            }
            Value mv;
            if (m->globals && dict_get_str_internal(vm, ::pyl::root_arg(vm, m->globals), name, &mv)) {
                *out = mv;
                return true;
            }
            name = NAME();
            // PEP 562 模块级 __getattr__：未命中时以 (name,) 调用；AttributeError 吞成 false
            Value mg;
            if (m->globals && dict_get_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_rstr(vm, RID_GETATTR), &mg)) {
                name = NAME();
                Value gargs[1] = {pname.get()};
                return try_call_swallows(vm, mg, gargs, 1, 1, ATTR, out);
            }
            return false;
        }
        if (o->tt == T_MEMVIEW) { // 数据 getset（本次轮；未命中落方法表）
            if (mv_getset(vm, (MemView *)o, name, out))
                return true;
        }
        if (o->tt == T_SHARED) {
            if (pyl_thread_shared_getattr(vm, (SharedObj *)o, name, out))
                return true;
        }
        if (o->tt == T_SLICE) { // start / stop / step（槽位原样存）；其余名落方法表
            Slice *s = (Slice *)o;
            if (str_eq(name, pyl_str_c(vm, "start"))) {
                *out = s->start;
                return true;
            }
            if (str_eq(name, pyl_str_c(vm, "stop"))) {
                *out = s->stop;
                return true;
            }
            if (str_eq(name, pyl_str_c(vm, "step"))) {
                *out = s->step;
                return true;
            }
        }
        // T_WRAPPER：getset 字段直读；方法名落类型字典（尾部 builtin_clsdict_lookup 绑定）
        if (o->tt == T_WRAPPER) {
            Value fv;
            if (descr_field_get(vm, obj, name, &fv)) {
                *out = fv;
                return true;
            }
        }
        if (o->tt == T_NATIVE || o->tt == T_BOUND) { // 内建函数 / 绑定方法的名字（与 pyl_getattr 同序）
            if (dunder_name(name, 7) &&
                (str_eq(name, pyl_rstr(vm, RID_NAME)) || str_eq(name, pyl_str_c(vm, "__qualname__")))) {
                Value fn = o->tt == T_NATIVE ? obj : ((Bound *)o)->func;
                if (v_is_ptr(fn) && v_ptr(fn)->tt == T_NATIVE && ((Native *)v_ptr(fn))->name) {
                    *out = v_ptrv(((Native *)v_ptr(fn))->name);
                    return true;
                }
            }
            if (o->tt == T_BOUND) { // 绑定方法 / 绑定内建函数的内省属性
                if (str_eq(name, pyl_rstr(vm, RID_CLASS))) {
                    *out = pyl_type_of(vm, obj);
                    return true;
                }
                if (str_eq(name, pyl_str_c(vm, "__self__"))) {
                    *out = ((Bound *)o)->self;
                    return true;
                }
                // __func__ 仅脚本方法（method）有
                if (str_eq(name, pyl_str_c(vm, "__func__")) && v_is_ptr(((Bound *)o)->func) &&
                    v_ptr(((Bound *)o)->func)->tt == T_FUNCTION) {
                    *out = ((Bound *)o)->func;
                    return true;
                }
                // 其余属性转发到被绑定的脚本函数（同 pyl_getattr；__class__/__dict__ 除外）
                Value fn = ((Bound *)o)->func;
                if (v_is_ptr(fn) && v_ptr(fn)->tt == T_FUNCTION && !str_eq(name, pyl_str_c(vm, "__class__")) &&
                    !str_eq(name, pyl_str_c(vm, "__dict__"))) {
                    // P0/H-41：内层 pyl_trygetattr 可经函数 attrs 的 generic __eq__ 重入并搬迁 Bound；
                    // obj 挂 Root<Value> 随 GC 更新，返回后重取 o，禁止继续使用入口裸指针。
                    Root<Value> pobj(RootLocalTag{}, vm, obj);
                    bool ok = pyl_trygetattr(vm, fn, name, out);
                    obj = pobj.get();
                    o = v_ptr(obj);
                    if (ok)
                        return true;
                }
            }
        }
        // 原生数据属性：与 pyl_getattr 同表（hasattr/3 参 getattr/??. 不得漏）
        if (o->tt == T_FILE) {
            File *f = (File *)o;
            if (str_eq(name, pyl_str_c(vm, "closed"))) {
                *out = f->closed ? VAL_TRUE : VAL_FALSE;
                return true;
            }
            if (str_eq(name, pyl_str_c(vm, "name"))) {
                *out = f->name ? v_ptrv(f->name) : VAL_NONE;
                return true;
            }
            if (str_eq(name, pyl_str_c(vm, "mode"))) {
                *out = f->mode_s ? v_ptrv(f->mode_s) : VAL_NONE;
                return true;
            }
            if (str_eq(name, pyl_str_c(vm, "encoding"))) {
                Str *e = file_text_encoding(vm, f, file_stream(vm, f));
                if (e)
                    *out = v_ptrv(e);
                else
                    *out = f->binary ? VAL_NONE : v_ptrv(pyl_str_c(vm, "utf-8"));
                return true;
            }
            if (str_eq(name, pyl_str_c(vm, "errors"))) {
                *out = f->errs ? v_ptrv(f->errs) : (f->binary ? VAL_NONE : v_ptrv(pyl_str_c(vm, "strict")));
                return true;
            }
        }
        if (o->tt == T_RANGE) {
            Range *r = (Range *)o;
            if (str_eq(name, pyl_str_c(vm, "start"))) {
                *out = pyl_int(vm, r->start);
                return true;
            }
            if (str_eq(name, pyl_str_c(vm, "stop"))) {
                *out = pyl_int(vm, r->stop);
                return true;
            }
            if (str_eq(name, pyl_str_c(vm, "step"))) {
                *out = pyl_int(vm, r->step);
                return true;
            }
        }
        if (o->tt == T_LRU) {
            if (str_eq(name, pyl_str_c(vm, "__wrapped__"))) {
                *out = ((LruCache *)o)->fn;
                return true;
            }
        }
        if (o->tt == T_DEQUE) {
            if (str_eq(name, pyl_str_c(vm, "maxlen"))) {
                Deque *dq = (Deque *)o;
                *out = dq->maxlen < 0 ? VAL_NONE : pyl_int(vm, dq->maxlen);
                return true;
            }
        }
        if (o->tt == T_DEFAULTDICT) {
            if (str_eq(name, pyl_str_c(vm, "default_factory"))) {
                DefaultDict *dd = (DefaultDict *)o;
                *out = dd->default_factory == VAL_UNDEF ? VAL_NONE : dd->default_factory;
                return true;
            }
        }
        if (o->tt == T_PARTIAL) {
            Partial *pt = (Partial *)o;
            if (str_eq(name, pyl_str_c(vm, "func"))) {
                *out = pt->fn;
                return true;
            }
            if (str_eq(name, pyl_str_c(vm, "args"))) {
                *out = pt->args;
                return true;
            }
            if (str_eq(name, pyl_str_c(vm, "keywords"))) {
                if (v_is_ptr(pt->kw) && v_ptr(pt->kw)->tt == T_DICT)
                    *out = pt->kw;
                else
                    *out = v_ptrv(pyl_new_dict(vm));
                return true;
            }
        }
        if (o->tt == T_ARRAY) {
            Array *a = (Array *)o;
            if (str_eq(name, pyl_str_c(vm, "typecode"))) {
                char c = arr_typecode_char(a);
                *out = v_ptrv(pyl_str_new(vm, &c, 1, true));
                return true;
            }
            if (str_eq(name, pyl_str_c(vm, "itemsize"))) {
                *out = pyl_int(vm, arr_itemsize(a));
                return true;
            }
        }
        if (o->tt == T_DICTVIEW) {
            if (str_eq(name, pyl_str_c(vm, "mapping"))) {
                *out = v_ptrv(pyl_new_mappingproxy(vm, ((DictView *)o)->d));
                return true;
            }
        }
        if (o->tt == T_DECIMAL) {
            if (str_eq(name, pyl_str_c(vm, "real"))) {
                *out = obj;
                return true;
            }
            if (str_eq(name, pyl_str_c(vm, "imag"))) {
                *out = pyl_int(vm, 0);
                return true;
            }
        }
        if (o->tt == T_DECCTX && dec_ctx_getattr(vm, (DecCtx *)o, name, out))
            return true;
        if (o->tt == T_TIMEDELTA || o->tt == T_DATETIME) {
            Value dv;
            if (pyl_dt_getattr(vm, obj, name, &dv)) {
                *out = dv;
                return true;
            }
            name = NAME();
        }
    }
    // 原生方法表（含非对象接收者：int/str/list... 的方法）
    PrimKind k = prim_kind(vm, obj);
    if (vm.method_tables[k]) {
        Value mv;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.method_tables[k]), name, &mv)) {
            *out = bind_method(vm, obj, mv);
            return true;
        }
        name = NAME();
    }
    {
        Value cv;
        if (builtin_clsdict_lookup(vm, k, name, &cv)) {
            *out = builtin_clsdict_resolve(vm, k, obj, cv);
            return true;
        }
    }
    return false;
}

bool pyl_trygetitem(VM &vm, Value obj, Value key, Value *out) {
    if (!v_is_ptr(obj))
        return false;
    GCObject *o = v_ptr(obj);
    int64_t idx;
    switch (o->tt) {
    case T_DICT:
        return dict_get(vm, ::pyl::root_arg(vm, (Dict *)o), key, out);
    case T_DEFAULTDICT:
        return dict_get(vm, ::pyl::root_arg(vm, ((DefaultDict *)o)->d), key, out);
    case T_DEQUE: {
        Root<Value> po(vm, obj);
        Deque *dq = (Deque *)v_ptr(po.get());
        if (!v_as_int64(vm, key, &idx))
            return false;
        dq = (Deque *)v_ptr(po.get());
        if (idx < 0)
            idx += (int64_t)dq->size;
        if (idx < 0 || idx >= (int64_t)dq->size)
            return false;
        *out = dq->items[(dq->head + (uint32_t)idx) & (dq->cap - 1)];
        return true;
    }
    case T_MAPPINGPROXY: // 只读视图：转发底层字典
        return dict_get(vm, ::pyl::root_arg(vm, ((MappingProxy *)o)->d), key, out);
    case T_LIST: {
        Root<Value> po(vm, obj);
        List *l = (List *)v_ptr(po.get());
        if (!v_as_int64(vm, key, &idx))
            return false;
        l = (List *)v_ptr(po.get()); // __index__ 回调可能搬迁
        if (idx < 0)
            idx += l->size;
        if (idx < 0 || idx >= (int64_t)l->size)
            return false;
        *out = l->items[idx];
        return true;
    }
    case T_TUPLE: {
        Root<Value> po(vm, obj);
        Tuple *t = (Tuple *)v_ptr(po.get());
        if (!v_as_int64(vm, key, &idx))
            return false;
        t = (Tuple *)v_ptr(po.get()); // __index__ 回调可能搬迁
        if (idx < 0)
            idx += t->len;
        if (idx < 0 || idx >= (int64_t)t->len)
            return false;
        *out = t->items[idx];
        return true;
    }
    case T_STR: { // 码点索引
        Str *s = (Str *)o;
        if (!v_as_int64(vm, key, &idx))
            return false;
        uint32_t cplen = pyl_str_cplen_vm(vm, s);
        if (idx < 0)
            idx += cplen;
        if (idx < 0 || idx >= (int64_t)cplen)
            return false;
        if (s->h.marked & GC_STR_SIDE) {
            if (const uint32_t *offs = pyl_str_pos_offsets(vm, s)) {
                uint32_t b0 = offs[(uint32_t)idx], b1 = offs[(uint32_t)idx + 1];
                *out = v_ptrv(pyl_str_new(vm, s->data + b0, b1 - b0, false));
                return true;
            }
        }
        if (s->h.marked & GC_ASCII) { // 码点下标==字节偏移：免整串 UTF-8 扫描
            *out = v_ptrv(pyl_str_new(vm, s->data + idx, 1, false));
            return true;
        }
        const char *p = s->data, *e = s->data + s->len;
        int64_t i = 0;
        while (p < e) {
            uint32_t adv;
            utf8_decode(p, e, &adv);
            if (i == idx) {
                *out = v_ptrv(pyl_str_new(vm, p, adv, false));
                return true;
            }
            p += adv;
            i++;
        }
        return false;
    }
    case T_BYTES:
    case T_BYTEARRAY: { // 字节索引（全吞：非整/越界 → false）
        uint32_t n = v_bl_len(obj);
        if (!v_as_int64(vm, key, &idx))
            return false;
        if (idx < 0)
            idx += (int64_t)n;
        if (idx < 0 || idx >= (int64_t)n)
            return false;
        *out = pyl_int(vm, v_bl_data(obj)[idx]);
        return true;
    }
    case T_MEMVIEW: {
        MemView *m = (MemView *)o;
        if (mv_is_released(m) || m->ndim != 1)
            return false;
        if (!v_as_int64(vm, key, &idx))
            return false;
        int64_t n = mv_shape(m)[0];
        if (idx < 0)
            idx += n;
        if (idx < 0 || idx >= n)
            return false;
        *out = mv_unpack_one(vm, mv_elem1(m, idx), m->fmt, m->itemsize);
        return true;
    }
    case T_RANGE: {
        Range *r = (Range *)o;
        if (!v_as_int64(vm, key, &idx))
            return false;
        uint64_t cnt = range_count(r);
        __int128 pos = idx;
        if (pos < 0)
            pos += (__int128)cnt;
        if (pos < 0 || pos >= (__int128)cnt)
            return false;
        *out = pyl_int(vm, (int64_t)((__int128)r->start + pos * (__int128)r->step));
        return true;
    }
    case T_PLUGIN: { // v5：插件 getitem 钩子；err=1 → 未命中（全吞语义）
        PluginObj *po = (PluginObj *)o;
        const pyl_obj_hooks *hk = po->hooks;
        if (!hk || !PYL_OBJ_HAS(hk, getitem) || !hk->getitem)
            return false;
        int err = 0;
        Value r = pyl_ext_hook_getitem(vm, po, key, &err);
        if (err)
            return false;
        *out = r;
        return true;
    }
    case T_INSTANCE: {
        Instance *in = (Instance *)o;
        Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_GETITEM));
        if (f == VAL_UNDEF)
            return false;
        static const ExcKind IDX[] = {EXC_KEY, EXC_INDEX};
        Value gargs[2] = {obj, key};
        return try_call_swallows(vm, f, gargs, 2, 2, IDX, out);
    }
    case T_TYPE: { // 类下标（同 pyl_getitem 的 T_TYPE 分支；未定义 __class_getitem__ → 按缺失处理）
        Type *t = (Type *)o;
        Value f = type_find_attr(vm, t, pyl_str_c(vm, "__class_getitem__"));
        if (f == VAL_UNDEF)
            return false;
        static const ExcKind IDX[] = {EXC_KEY, EXC_INDEX};
        Value gargs[2] = {obj, key};
        if (v_is_ptr(f) && v_ptr(f)->tt == T_WRAPPER) {
            Wrapper *w = (Wrapper *)v_ptr(f);
            bool sm = w->kind == W_STATICMETHOD;
            return try_call_swallows(vm, w->a, gargs + (sm ? 1 : 0), sm ? 1 : 2, 2, IDX, out);
        }
        return try_call_swallows(vm, f, gargs, 2, 2, IDX, out);
    }
    default:
        return false; // 不可下标（全吞语义：深链中的类型意外按缺失处理）
    }
}

// 函数的槽位属性：CPython 里是函数对象上的 getset 槽位（__name__/__qualname__/__doc__/ __module__/__code__），写入不进
// __dict__——本 VM 存进 Function.slots
bool func_slot_attr(VM &vm, Str *name) {
    return str_eq(name, pyl_rstr(vm, RID_NAME)) || str_eq(name, pyl_str_c(vm, "__qualname__")) ||
           str_eq(name, pyl_str_c(vm, "__doc__")) || str_eq(name, pyl_rstr(vm, RID_MODULE)) ||
           str_eq(name, pyl_str_c(vm, "__code__")) || str_eq(name, pyl_str_c(vm, "__annotate__")) ||
           str_eq(name, pyl_str_c(vm, "__annotations__")) || str_eq(name, pyl_str_c(vm, "__type_params__"));
}

// ---- 注解模型 ----
// 编译器给每条注解生成 thunk 并登记进所属作用域的 __annotate__(format)（见 _prelude.pyl 的 __ann_add__）

// 函数槽位表取值：无表 / 无此条目 → dflt
static Value func_slot_value(VM &vm, Handle<Function> hf, const char *name, Value dflt) {
    Root<Function> f(vm, hf.value());
    Value v = VAL_UNDEF;
    if (f->slots)
        dict_get_str_internal(vm, ::pyl::root_arg(vm, f->slots), pyl_str_c(vm, name), &v);
    return v == VAL_UNDEF ? dflt : v;
}

// __annotate__(Format.VALUE) → 注解字典。
static Value call_annotate(VM &vm, Value ann) {
    if (!v_is_ptr(ann))
        return v_ptrv(pyl_new_dict(vm));
    Value fmt = pyl_int(vm, 1);
    Value d = pyl_call(vm, ann, &fmt, 1);
    if (!(v_is_ptr(d) && v_ptr(d)->tt == T_DICT))
        pyl_error(vm, EXC_TYPE, "__annotate__ must return a dict, not %s", pyl_type_name(vm, d));
    return d;
}

// 函数的 __annotations__：槽位表里有（算过或被赋值）就返回它
static Value func_annotations(VM &vm, GCObject *o, Handle<Function> hf, bool create) {
    Root<Function> f(vm, hf.value());
    Root<Value> po(vm, v_ptrv(o)); // call_annotate 可重入（用户 __annotate__）→ f->slots 重取前须保活宿主
    Value d = func_slot_value(vm, ::pyl::root_arg(vm, f), "__annotations__", VAL_UNDEF);
    if (d != VAL_UNDEF || !create)
        return d;
    d = call_annotate(vm, func_slot_value(vm, ::pyl::root_arg(vm, f), "__annotate__", VAL_NONE));
    Root<Value> pd(RootLocalTag{}, vm, d); // 跨建槽表/dict_set 的键 __eq__ 重入（审计-11 H9）

    if (!f->slots) { // 槽位表先建后写：新字典到手即进已挂根的容器；首建边屏障（同 B2）
        f->slots = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)v_ptr(f.value()), v_ptrv(f->slots));
    }
    dict_set_str_internal(vm, ::pyl::root_arg(vm, f->slots), pyl_str_c(vm, "__annotations__"), pd.get());
    return pd.get();
}

// 类的 __annotations__：类字典里有（算过或被赋值）就返回它
static Value type_annotations(VM &vm, Type *t) {
    Root<Value> pt(vm, v_ptrv(t)); // call_annotate 可重入 → t->dict 重取前须保活类对象
    Str *kann = pyl_str_c(vm, "__annotations__");
    Value d = VAL_UNDEF;
    if (t->dict)
        dict_get_str_internal(vm, ::pyl::root_arg(vm, t->dict), kann, &d);
    if (d != VAL_UNDEF)
        return d;
    Value ann = VAL_NONE;
    if (t->dict)
        dict_get_str_internal(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "__annotate__"), &ann);
    d = call_annotate(vm, ann);
    Root<Value> pd(RootLocalTag{}, vm, d); // 跨建类字典/dict_set 的键 __eq__ 重入（审计-11 H9）
    t = (Type *)v_ptr(pt.get());
    if (!t->dict) {
        t->dict = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)t, v_ptrv(t->dict));
    }
    dict_set_str_internal(vm, ::pyl::root_arg(vm, t->dict), kann, pd.get());
    vm.type_dict_epoch++; // 类字典新增 __annotations__：令子类实例属性 IC 失效
    return pd.get();
}

// 模块的 __annotations__：模块全局表里有（算过或被赋值）就返回它
Value module_annotations(VM &vm, Module *m) {
    Root<Value> pm(vm, v_ptrv(m)); // call_annotate 可重入 → m->globals 重取前须保活模块
    Str *kann = pyl_str_c(vm, "__annotations__");
    if (!m->globals)
        return v_ptrv(pyl_new_dict(vm));
    Value d = VAL_UNDEF;
    dict_get_str_internal(vm, ::pyl::root_arg(vm, m->globals), kann, &d);
    if (d != VAL_UNDEF)
        return d;
    Value ann = VAL_NONE;
    dict_get_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__annotate__"), &ann);
    Root<Value> pann(RootLocalTag{}, vm, ann);         // pyl_setattr 可重入（用户 __setattr__/GC 搬迁；审计-11 H9）
    if (v_is_ptr(ann) && v_ptr(ann)->tt == T_FUNCTION) // 所属对象 = 这个模块（随 ForwardRef 走）
        pyl_setattr(vm, ann, pyl_str_c(vm, "__ann_owner__"), v_ptrv(m));
    d = call_annotate(vm, pann.get());
    Root<Value> pd(RootLocalTag{}, vm, d); // 跨 dict_set 的键 __eq__ 重入
    m = (Module *)v_ptr(pm.get());
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), kann, pd.get());
    return pd.get();
}

// 类对象上的 getset 属性（CPython：type 上的数据描述符，先于类字典）：__mro__/__bases__/ __base__/__dict__。
bool type_getset_attr(VM &vm, Type *t, Str *name, Value *out) {
    if (!dunder_name(name, 7))
        return false;                                  // 普通属性名：免掉下面几次名字比较
    if (str_eq(name, pyl_str_c(vm, "__annotate__"))) { // 只看类自己的字典（不继承：子类得 None，CPython 同）
        Value av = VAL_NONE;
        if (t->dict)
            dict_get_str_internal(vm, ::pyl::root_arg(vm, t->dict), name, &av);
        *out = av;
        return true;
    }
    if (str_eq(name, pyl_str_c(vm, "__annotations__"))) { // PEP 649：惰性求值、缓存进类字典
        *out = type_annotations(vm, t);
        return true;
    }
    if (str_eq(name, pyl_str_c(vm, "__type_params__"))) { // PEP 695：只看类自己的字典（不继承）；没有 → 空元组
        Value tv = VAL_UNDEF;
        if (t->dict)
            dict_get_str_internal(vm, ::pyl::root_arg(vm, t->dict), name, &tv);
        if (tv == VAL_UNDEF)
            tv = v_ptrv(pyl_new_tuple(vm, nullptr, 0));
        *out = tv;
        return true;
    }
    if (str_eq(name, pyl_rstr(vm, RID_CLASS))) { // 类的类型 = 它的元类
        *out = v_ptrv(t->meta ? t->meta : vm.prim_types[PK_TYPE]);
        return true;
    }
    if (str_eq(name, pyl_str_c(vm, "__flags__"))) { // Py_TPFLAGS 位集（类型标志轮；CPython 逐位同值）
        *out = pyl_int(vm, (int64_t)t->tp_flags);
        return true;
    }
    if (str_eq(name, pyl_rstr(vm, RID_DICT))) {
        // 类 __dict__ 是只读视图（CPython mappingproxy）
        if (!t->dict) {
            t->dict = pyl_new_dict(vm);
            gc_barrier(vm, (GCObject *)t, v_ptrv(t->dict));
        }
        *out = v_ptrv(pyl_new_mappingproxy(vm, t->dict));
        return true;
    }
    bool is_mro = str_eq(name, pyl_str_c(vm, "__mro__"));
    bool is_bases = str_eq(name, pyl_str_c(vm, "__bases__"));
    bool is_base = str_eq(name, pyl_str_c(vm, "__base__"));
    if (!is_mro && !is_bases && !is_base)
        return false;
    std::vector<Value> vs;
    if (is_mro) {
        for (uint32_t i = 0; i < t->nmro; i++)
            vs.push_back(v_ptrv(t->mro[i]));
    } else if (t->bases && t->nbases) {
        for (uint32_t i = 0; i < t->nbases; i++)
            vs.push_back(v_ptrv(t->bases[i]));
    } else {
        uint32_t end = t->nmro;
        if (t->nmro > 2 && t->mro[t->nmro - 1] == vm.object_type)
            end--; // 尾部的 object 不算直接基类
        for (uint32_t i = 1; i < end; i++)
            vs.push_back(v_ptrv(t->mro[i]));
    }
    if (is_base) {
        *out = vs.empty() ? VAL_NONE : vs[0];
        return true;
    }
    *out = v_ptrv(pyl_new_tuple(vm, vs.data(), (uint32_t)vs.size()));
    return true;
}

// 静态（内建）类型：CPython 里不是堆类型——repr 只印类名、__module__ 恒 'builtins'
bool type_is_static(VM &vm, Type *t) { return t->prim_kind != 0xFF || t == vm.object_type; }

// 类对象上由 getset 承载的名字（CPython 里是 type 上的数据描述符）：写的拒绝规则，文案同 CPython 3.15。
static bool type_slot_write(VM &vm, Value obj, Str *name, Value v) {
    if (!dunder_name(name, 7))
        return false;
    Type *t = (Type *)v_ptr(obj);
    const char *tname = t->name ? t->name->data : "?";
    if (str_eq(name, pyl_rstr(vm, RID_DICT)) || str_eq(name, pyl_str_c(vm, "__mro__")))
        pyl_error(vm, EXC_ATTRIBUTE, "attribute '%s' of 'type' objects is not writable", name->data);
    if (str_eq(name, pyl_str_c(vm, "__base__")))
        pyl_error(vm, EXC_ATTRIBUTE, "readonly attribute");
    if (str_eq(name, pyl_str_c(vm, "__bases__"))) {
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TUPLE))
            pyl_error(vm, EXC_TYPE, "can only assign tuple to %s.__bases__, not %s", tname, pyl_type_name(vm, v));
        Tuple *nt = (Tuple *)v_ptr(v);
        if (nt->len == 0)
            pyl_error(vm, EXC_TYPE, "can only assign non-empty tuple to %s.__bases__, not ()", tname);
        uint32_t nb;
        if (t->bases && t->nbases) {
            nb = t->nbases;
        } else {
            nb = t->nmro;
            if (t->nmro > 2 && t->mro[t->nmro - 1] == vm.object_type)
                nb--; // 尾部的 object 不算直接基类
            nb -= 1;  // mro[0] 是自身
        }
        bool same = nt->len == nb;
        for (uint32_t i = 0; same && i < nb; i++) {
            Type *b = (t->bases && t->nbases) ? t->bases[i] : t->mro[1 + i];
            if (!(v_is_ptr(nt->items[i]) && v_ptr(nt->items[i])->tt == T_TYPE && (Type *)v_ptr(nt->items[i]) == b))
                same = false;
        }
        if (same)
            return true;
        pyl_error(vm, EXC_TYPE, "assignment to %s.__bases__ is not supported", tname);
    }
    if (str_eq(name, pyl_rstr(vm, RID_CLASS))) {
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TYPE))
            pyl_error(vm, EXC_TYPE, "__class__ must be set to a class, not '%s' object", pyl_type_name(vm, v));
        pyl_error(vm, EXC_TYPE, "__class__ assignment to a class object is not supported");
    }
    return false;
}

// type.__delattr__(cls, name) 的默认实现：类字典里有就删，没有报 AttributeError。
void type_delattr_default(VM &vm, Value obj, Str *name) {
    vm.type_dict_epoch++;
    Value name_v = v_ptrv(name);
    Root<Value> pname(RootLocalTag{}, vm, name_v);
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(name_v); };
    Type *t = (Type *)v_ptr(obj);
    // IMMUTABLETYPE（类型标志轮）：静态内建类型不可删属性。CPython 文案恒用 "cannot set"
    if ((t->tp_flags & TFC_IMMUTABLETYPE) && !(t->tp_flags & TFC_HEAPTYPE))
        pyl_error(vm, EXC_TYPE, "cannot set '%s' attribute of immutable type '%s'", name->data,
                  t->name ? t->name->data : "?");
    if (dunder_name(name, 7)) {
        if (str_eq(name, pyl_rstr(vm, RID_DICT)) || str_eq(name, pyl_str_c(vm, "__mro__")))
            pyl_error(vm, EXC_ATTRIBUTE, "attribute '%s' of 'type' objects is not writable", name->data);
        if (str_eq(name, pyl_str_c(vm, "__base__")))
            pyl_error(vm, EXC_ATTRIBUTE, "readonly attribute");
        if (str_eq(name, pyl_rstr(vm, RID_CLASS)))
            pyl_error(vm, EXC_TYPE, "can't delete __class__ attribute");
        if (str_eq(name, pyl_str_c(vm, "__annotations__"))) { // PEP 649：删缓存，同时摘掉 __annotate__
            // （此后得空字典）。还没缓存过 → 没东西可删（CPython 同：AttributeError: __annotations__）
            if (!(t->dict && dict_del_str_internal(vm, ::pyl::root_arg(vm, t->dict), name)))
                pyl_error(vm, EXC_ATTRIBUTE, "__annotations__");
            dict_del_str_internal(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "__annotate__"));
            return;
        }
        static const char *const NODEL[] = {"__name__",   "__qualname__", "__bases__",
                                            "__module__", "__doc__",      "__type_params__"};
        for (const char *dn : NODEL)
            if (str_eq(name, pyl_str_c(vm, dn)))
                pyl_error(vm, EXC_TYPE, "cannot delete '%s' attribute of type '%s'", name->data,
                          t->name ? t->name->data : "?");
    }
    if (t->dict && dict_del_str_internal(vm, ::pyl::root_arg(vm, t->dict), NAME()))
        return;
    pyl_error(vm, EXC_ATTRIBUTE, "type object '%s' has no attribute '%s'", t->name ? t->name->data : "?", NAME()->data);
}

// type.__setattr__(cls, name, value) 的默认实现：直写类字典。
void type_setattr_default(VM &vm, Value obj, Str *name, Value v) {
    vm.type_dict_epoch++;
    Type *t = (Type *)v_ptr(obj);
    Root<Value> pname(vm, v_ptrv(name)); // type_slot_write 可跑描述符/property setter；名字跨调用
    Root<Value> pv(vm, v);
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    // IMMUTABLETYPE（类型标志轮）
    if ((t->tp_flags & TFC_IMMUTABLETYPE) && !(t->tp_flags & TFC_HEAPTYPE))
        pyl_error(vm, EXC_TYPE, "cannot set '%s' attribute of immutable type '%s'", name->data,
                  t->name ? t->name->data : "?");
    bool is_name = str_eq(name, pyl_rstr(vm, RID_NAME));
    bool is_qual = !is_name && str_eq(name, pyl_str_c(vm, "__qualname__"));
    if (is_name || is_qual) {
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "can only assign string to %s.%s, not '%s'", t->name ? t->name->data : "?",
                      is_name ? "__name__" : "__qualname__", pyl_type_name(vm, v));
        Str *s = (Str *)v_ptr(v);
        if (is_name)
            t->name = s;
        else
            t->qualname = s;
        gc_barrier(vm, (GCObject *)t, v); // 老年代类挂幼年串：无屏障则下次小回收收走、槽位悬空
        return;
    }
    if (str_eq(name, pyl_str_c(vm, "__annotations__"))) { // 赋值即缓存；__annotate__ 置 None（CPython 同）
        if (!t->dict) {
            t->dict = pyl_new_dict(vm);
            gc_barrier(vm, (GCObject *)t, v_ptrv(t->dict));
        }
        dict_set_str_internal(vm, ::pyl::root_arg(vm, t->dict), name, v);
        dict_set_str_internal(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "__annotate__"), VAL_NONE);
        return;
    }
    if (type_slot_write(vm, obj, NAME(), pv.get()))
        return;
    name = NAME();
    v = pv.get();
    // 后挂数据描述符不再强制升级 TF_MODEL_LIKE：mro_stamp/type_dict_epoch 使旧 shape IC 失效，
    // 读写仍先走数据描述符（与建类判定同理）；实例访问 __dict__ 时才物化升级。
    if (!t->dict) {
        t->dict = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)t, v_ptrv(t->dict));
    }
    dict_set_str_internal(vm, ::pyl::root_arg(vm, t->dict), NAME(), v);
    // 运行期新增/替换 __del__：既存实例可能未带 OBJ_FINALIZABLE，补登记老年代候选。
    if (vm.gc.heap && NAME()->len == 7 && memcmp(NAME()->data, "__del__", 7) == 0)
        vm.gc.heap->scan_old_finalizable_candidates();
}

// type.__getattribute__ 的默认实现
Value type_getattr_default(VM &vm, Value obj, Str *name) {
    Root<Value> pname(vm, v_ptrv(name));
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    Type *t = (Type *)v_ptr(obj);
    if (name == pyl_rstr(vm, RID_NAME) || str_eq(name, pyl_rstr(vm, RID_NAME))) {
        if (t->name)
            return v_ptrv(t->name);
    }
    { // __mro__/__bases__/__base__/__dict__：type 上的 getset（先于类字典）
        Value sv;
        if (type_getset_attr(vm, t, name, &sv))
            return sv;
    }
    name = NAME();
    { // 元类数据描述符优先于类自身字典（CPython type_getattro）
        Value mv, mex;
        int mrc = meta_data_descr_get(vm, t, obj, name, &mv, &mex);
        if (mrc > 0)
            return mv;
        if (mrc < 0)
            pyl_throw(vm, mex);
    }
    name = NAME();
    Value cv = type_find_attr(vm, t, name);
    name = NAME();
    if (cv != VAL_UNDEF) {
        Root<Value> lpcv(RootLocalTag{}, vm, cv); // 描述符 __get__ 可重入搬迁
        // 通用脚本描述符（ORM 兼容轮）：C.x 以 (None, C) 调 __get__（CPython type_getattro 类字典分支）
        Value gv;
        if (descr_class_get(vm, lpcv.get(), VAL_NONE, obj, &gv))
            return gv;
        return lpcv.get(); // 非描述符：类字典值原样
    }
    // 合成槽位：__qualname__（CPython 3.13+ 类对象槽位，不在类字典；类字典里若有同名条目上面已返回——赋值 C.__qualname__
    // = ... 现落在类字典，读取仍动态生效）；内建类型的 __module__ 恒 'builtins'
    if (str_eq(name, pyl_str_c(vm, "__qualname__")))
        return t->qualname ? v_ptrv(t->qualname) : (t->name ? v_ptrv(t->name) : VAL_NONE);
    if (str_eq(name, pyl_rstr(vm, RID_MODULE)) && type_is_static(vm, t))
        return v_ptrv(pyl_str_c(vm, "builtins"));
    // __doc__ 也是 type 上的 getset
    if (str_eq(name, pyl_str_c(vm, "__doc__")))
        return VAL_NONE;
    // 类自身 MRO 未命中：回落到元类的 MRO（CPython 同型——类是元类的实例，元类属性经类可见；类自己的属性优先）。
    if (t->meta && t->meta != t) {
        Value mv = type_find_attr(vm, t->meta, name);
        if (mv != VAL_UNDEF) {
            Root<Value> lpmv(RootLocalTag{}, vm, mv);
            // 通用脚本描述符：元类属性以 (C, meta) 调 __get__（CPython type_getattro 元类分支）
            Value gv;
            if (descr_class_get(vm, lpmv.get(), obj, v_ptrv(t->meta), &gv))
                return gv;
            mv = lpmv.get();
            if (v_is_ptr(mv) && (v_ptr(mv)->tt == T_FUNCTION || v_ptr(mv)->tt == T_NATIVE))
                return bind_method(vm, obj, mv);
            return mv;
        }
    }
    pyl_error(vm, EXC_ATTRIBUTE, "type object '%s' has no attribute '%s'", t->name ? t->name->data : "?", NAME()->data);
}

// type_getattr_default 的回调形态
struct TypeDefaultArgs {
    Value cls;
    Str *name;
    Value out;
};
static void type_getattr_default_cb(VM &vm, void *ud) {
    TypeDefaultArgs *a = (TypeDefaultArgs *)ud;
    a->out = type_getattr_default(vm, a->cls, a->name);
}
// pyl_pcall_native 的回调不直接返回值：成功结果在 ud->out，这里把它搬到调用的出口
static Value type_getattr_default_protected(VM &vm, Value cls, Str *name, int *rc) {
    TypeDefaultArgs da{cls, name, VAL_UNDEF};
    Value out = VAL_UNDEF;
    *rc = pyl_pcall_native(vm, type_getattr_default_cb, &da, &out);
    return *rc == 0 ? da.out : out; // 成功取 da.out；失败 out 是异常对象
}

// 代码对象构造（函数 __code__ 与监控事件共用）：code 类来自 prelude 的 __code_type__，
// payload 指向 Proto（GC 已遍历 Instance payload）——监控 set_local_events 据此反解。
Value pyl_code_from_proto(VM &vm, Proto *p) {
    if (!p)
        return VAL_NONE;
    Value cv;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__code_type__"), &cv))
        return VAL_NONE;
    RootScope scope(vm); // 以下临时 tuple 全部挂根，防 pyl_call 期间被回收
    Root<Value> pp(vm, v_ptrv(p));
    // co_varnames：形参 → 仅关键字 → *args → **kwargs → 其余局部（CPython 顺序）
    std::vector<Value> names;
    std::vector<Value> runs;
    if (p->varnames && p->nvarnames) {
        uint32_t i = 0;
        for (; i < p->nparam_names && i < p->nvarnames; i++)
            names.push_back(v_ptrv(p->varnames[i]));
        uint32_t va = p->nparam_names;
        uint32_t kw = va + (p->is_vararg ? 1 : 0);
        uint32_t ko = kw + (p->has_kwargs ? 1 : 0);
        for (uint32_t j = 0; j < p->nkwonly && ko + j < p->nvarnames; j++)
            names.push_back(v_ptrv(p->varnames[ko + j]));
        if (p->is_vararg && va < p->nvarnames)
            names.push_back(v_ptrv(p->varnames[va]));
        if (p->has_kwargs && kw < p->nvarnames)
            names.push_back(v_ptrv(p->varnames[kw]));
        uint32_t rest = ko + p->nkwonly;
        for (; rest < p->nvarnames; rest++)
            names.push_back(v_ptrv(p->varnames[rest]));
    } else {
        for (uint32_t i = 0; i < p->nparam_names; i++)
            names.push_back(v_ptrv(p->param_names[i]));
        for (uint32_t i = 0; i < p->nkwonly; i++)
            names.push_back(v_ptrv(p->kwonly_names[i]));
        if (p->is_vararg)
            names.push_back(v_ptrv(pyl_str_c(vm, "args")));
        if (p->has_kwargs)
            names.push_back(v_ptrv(pyl_str_c(vm, "kwargs")));
    }
    Value vtuple = v_ptrv(pyl_new_tuple(vm, names.data(), (uint32_t)names.size()));
    scope.pin(vtuple);
    // co_lines()：按行号变化压缩成 (start, end, line) 三元组序列
    if (p->lines) {
        for (uint32_t i = 0; i < p->ncode;) {
            uint32_t ln = p->lines[i], j = i + 1;
            while (j < p->ncode && p->lines[j] == ln)
                j++;
            Value t3[3] = {pyl_int(vm, (int64_t)i), pyl_int(vm, (int64_t)j), pyl_int(vm, (int64_t)ln)};
            Value tv = v_ptrv(pyl_new_tuple(vm, t3, 3));
            scope.pin(tv);
            runs.push_back(tv);
            i = j;
        }
    }
    Value ltuple = v_ptrv(pyl_new_tuple(vm, runs.data(), (uint32_t)runs.size()));
    scope.pin(ltuple);
    Value cargs[11];
    cargs[0] = p->name ? v_ptrv(p->name) : VAL_NONE;
    cargs[1] = p->qualname ? v_ptrv(p->qualname) : cargs[0];
    cargs[2] = p->source ? v_ptrv(p->source) : VAL_NONE; // Proto.source 存的是文件名（回溯同源）
    cargs[3] = pyl_int(vm, (int64_t)p->first_line);
    cargs[4] = pyl_int(vm, (int64_t)p->numparams);
    cargs[5] = vtuple;
    cargs[6] = pyl_int(vm, (int64_t)p->nposonly);
    cargs[7] = pyl_int(vm, (int64_t)p->nkwonly);
    uint32_t co_flags = 0;
    if (p->is_vararg)
        co_flags |= 0x04; // CO_VARARGS
    if (p->has_kwargs)
        co_flags |= 0x08; // CO_VARKEYWORDS
    if (p->flags & PF_GENERATOR)
        co_flags |= 0x20; // CO_GENERATOR
    if (p->flags & PF_ASYNC) {
        if (p->flags & PF_ASYNCGEN)
            co_flags |= 0x200; // CO_ASYNC_GENERATOR
        else
            co_flags |= 0x080; // CO_COROUTINE
    }
    cargs[8] = pyl_int(vm, (int64_t)co_flags);
    cargs[9] = pyl_int(vm, (int64_t)names.size());
    cargs[10] = ltuple;
    Value code = pyl_call(vm, cv, cargs, 11);
    if (v_is_ptr(code) && v_ptr(code)->tt == T_INSTANCE) {
        inst_set_payload(vm, (Instance *)v_ptr(code), v_ptrv(p)); // 扩展块惰性建 + 写屏障
    }
    return code;
}

// pyl_getattr 的实现体：use_getattr=false 时不回落 __getattr__（object.__getattribute__ 默认语义，
// CPython PyObject_GenericGetAttr 同型；描述符/property 的 AttributeError 原样上抛）。
static Value pyl_getattr_impl(VM &vm, Value obj, Str *name, bool use_getattr, bool use_getattribute) {
    PYL_APICHECK_VALUE(vm, obj, "pyl_getattr.obj");
    // datetime/timedelta 原生字段直读（year/month/day/days/...）：无自定义属性钩子，免挂根/类型查找
    if (v_is_ptr(obj)) {
        uint8_t ott = v_ptr(obj)->tt;
        if (ott == T_DATETIME || ott == T_TIMEDELTA) {
            Value dv;
            if (pyl_dt_getattr(vm, obj, name, &dv))
                return dv;
        }
    }
    Root<Value> pname(vm, v_ptrv(name)); // 慢路径跨回调未挂根 name 可被 Major/Minor GC 回收或搬迁（L3/W6b）
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    // super 代理
    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_SUPER)
        return super_getattr(vm, ::pyl::root_arg(vm, (Super *)v_ptr(obj)), name);
    if (v_is_ptr(obj)) {
        GCObject *o = v_ptr(obj);
        if (o->tt == T_INSTANCE) {
            Instance *in = (Instance *)o;
            Root<Value> po(vm, obj); // 实例可搬：每次回调后从根槽重取
            auto IN = [&]() -> Instance * { return (Instance *)v_ptr(po.get()); };
            // 实例级 __getattribute__（CPython slot_tp_getattro）：先于 __class__/__dict__ 与默认状态机；
            // object.__getattribute__ 显式调用走 use_getattribute=false，不会再次进入钩子。
            if (use_getattribute && pyl_type_has_custom_getattribute(vm, in->type)) {
                Type *owner = nullptr;
                Value hook = type_find_attr_owner(vm, in->type, pyl_str_c(vm, "__getattribute__"), &owner);
                if (hook != VAL_UNDEF && owner && owner != vm.object_type) {
                    Value r;
                    Value hargs[2] = {po.get(), pname.get()};
                    if (pyl_pcall(vm, hook, hargs, 2, &r) == 0)
                        return r;
                    Root<Value> pr(vm, r);
                    name = NAME();
                    if (!exc_is(vm, pr.get(), EXC_ATTRIBUTE))
                        pyl_throw(vm, pr.get());
                    // 钩子抛 AttributeError：有 __getattr__ 则回落（与默认查找同律）
                    if (use_getattr) {
                        Value ga = type_find_attr(vm, IN()->type, pyl_rstr(vm, RID_GETATTR));
                        if (ga != VAL_UNDEF) {
                            Value gargs[2] = {po.get(), pname.get()};
                            return pyl_call(vm, ga, gargs, 2);
                        }
                    }
                    pyl_throw(vm, pr.get());
                }
            }
            in = IN(); // 钩子判定/调用可搬迁
            name = NAME();
            // __class__：类型上的 getset 描述符（CPython 里优先于实例字典）——实例的类型。
            if (dunder_name(name, 9) && str_eq(name, pyl_rstr(vm, RID_CLASS)))
                return v_ptrv(in->type);
            // __dict__：实例属性字典（CPython 同：恒直返 attrs 字典，不经 __getattr__——typing
            // 的_BaseGenericAlias.__getattr__ 用 `'__origin__' in self.__dict__`，落到 __getattr__ 即无限递归）
            if (dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) {
                pyl_materialize_lazy_traceback(vm, po.get());
                pyl_inst_materialize(vm, po.get()); // shape 快速模式 → 字典模式（幂等）
                return v_ptrv(IN()->attrs);
            }
            { // getset 字段（p.fget / cm.__func__ 等）：原生载荷直读，先于实例字典
                Value fv;
                if (descr_field_get(vm, po.get(), name, &fv))
                    return fv;
                in = IN();
                name = NAME();
            }
            // defaultdict 子类：default_factory 原生载荷直读（先于实例字典）
            if (in->type->payload_kind == PK_DEFAULTDICT && str_eq(name, pyl_str_c(vm, "default_factory"))) {
                in = IN();
                Value pl = inst_payload(in);
                if (v_is_ptr(pl) && v_ptr(pl)->tt == T_DEFAULTDICT) {
                    Value f = ((DefaultDict *)v_ptr(pl))->default_factory;
                    return f == VAL_UNDEF ? VAL_NONE : f;
                }
                return VAL_NONE;
            }
            Value out;
            Value cv = type_find_attr(vm, in->type, name);
            in = IN();
            name = NAME();
            bool class_attr_lost = false;
            if (cv != VAL_UNDEF) {
                Root<Value> lpcv(RootLocalTag{}, vm, cv); // inst_attr_get 可重入搬迁：类属性值/描述符随根槽更新
                // 通用脚本描述符（ORM 兼容轮）：数据描述符先于实例字典、非数据描述符在后；
                // __get__ 抛 AttributeError 视同未命中回落 __getattr__（同 property 分支）。
                Value gv;
                if (descr_instance_get(vm, po.get(), name, cv, &gv, false, use_getattr) > 0)
                    return gv;
                cv = lpcv.get();
                name = NAME();
                // 实例 attrs 先于类方法 bind
                if (inst_attr_get(vm, ::pyl::root_arg(vm, IN()), name, &out))
                    return out;
                name = NAME();
                Value cv2 = type_find_attr(vm, IN()->type, name);
                name = NAME();
                if (cv2 != VAL_UNDEF) {
                    if (v_is_ptr(cv2) && (v_ptr(cv2)->tt == T_FUNCTION || v_ptr(cv2)->tt == T_NATIVE))
                        return bind_method(vm, po.get(), cv2);
                    return cv2;
                }
                // 重入删除类属性（__eq__/__hash__ 中 del C.x）：不得把 VAL_UNDEF 当属性值返回，
                // 按未命中继续回落 __getattr__ / AttributeError（H17）。
                class_attr_lost = true;
            }
            if (!class_attr_lost && inst_attr_get(vm, ::pyl::root_arg(vm, IN()), name, &out))
                return out;
            name = NAME();
            if (use_getattr) {
                Value ga = type_find_attr(vm, IN()->type, pyl_rstr(vm, RID_GETATTR));
                if (ga != VAL_UNDEF) {
                    Value gargs[2] = {po.get(), pname.get()}; // 未绑定函数：显式传 self
                    return pyl_call(vm, ga, gargs, 2);
                }
            }
#ifdef PYL_VM_TRACE
            in = IN();
            {
                char tb[160];
                int tn = snprintf(tb, sizeof(tb), "[attr] miss: gc#%u inst=%p type=%p(%s) dict=%p elive=%u name=%s\n",
                                  vm.gc.heap ? vm.gc.heap->stats().minor_count : 0u, (void *)in, (void *)in->type,
                                  in->type && in->type->name ? in->type->name->data : "?", (void *)in->type->dict,
                                  in->type->dict ? in->type->dict->elive : 0u, name->data);
                if (tn > 0)
                    _write(2, tb, (unsigned)tn);
            }
#endif
            pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'", pyl_type_name(vm, po.get()), name->data);
        }
        if (o->tt == T_FUNCTION) {
            // 同 pyl_trygetattr：函数 __dict__ 可成 generic，查找键 __eq__ 可重入搬迁。
            Root<Value> pfn(vm, obj);
            Function *f = (Function *)v_ptr(pfn.get());
            Value fav;
            if (f->slots && dict_get_str_internal(vm, ::pyl::root_arg(vm, f->slots), name, &fav))
                return fav;
            f = (Function *)v_ptr(pfn.get()); // 查找可重入（generic 字典键 __eq__/__hash__）→ 重取
            name = NAME();
            // 合成属性全是 dunder 名：非 dunder 名直接落到 attrs → 方法表，不做名字比较
            if (dunder_name(name, 7) &&
                (str_eq(name, pyl_str_c(vm, "__globals__")) || str_eq(name, pyl_rstr(vm, RID_MODULE)))) {
                Value ev = f->nupvals > 0 && f->upvals[0] ? *f->upvals[0]->slot : VAL_NONE;
                if (str_eq(name, pyl_str_c(vm, "__globals__")))
                    return v_is_ptr(ev) ? ev : VAL_NONE;
                if (v_is_ptr(ev) && v_ptr(ev)->tt == T_DICT) {
                    Value mn;
                    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(ev)), pyl_rstr(vm, RID_NAME), &mn))
                        return mn;
                }
                return VAL_NONE;
            }
            if (dunder_name(name, 7) && str_eq(name, pyl_str_c(vm, "__code__"))) {
                Root<Value> pf(vm, v_ptrv(f));       // 构造 code 对象的 pyl_call 可重入 → f->slots 重取前须保活
                Root<Value> pname(vm, v_ptrv(name)); // code 构造可跑 prelude 脚本/GC：名字跨调用
                Value code = pyl_code_from_proto(vm, f->p);
                if (!v_is_ptr(code))
                    pyl_error(vm, EXC_ATTRIBUTE, "'function' object has no attribute '__code__'");
                Root<Value> pcode(vm, code);
                f = (Function *)v_ptr(pf.get());
                if (!f->slots) {
                    f->slots = pyl_new_dict(vm);
                    gc_barrier(vm, (GCObject *)f, v_ptrv(f->slots)); // 首建边屏障（同实例 attrs 的 B2）
                }
                dict_set_str_internal(vm, ::pyl::root_arg(vm, f->slots), (Str *)v_ptr(pname.get()), pcode.get());
                return pcode.get();
            }
            if (f->attrs && dict_get_str_internal(vm, ::pyl::root_arg(vm, f->attrs), name, &fav))
                return fav;
            f = (Function *)v_ptr(pfn.get()); // attrs 查找可重入（generic 键哈希）→ 重取
            name = NAME();
            if (dunder_name(name, 7)) {
                if (str_eq(name, pyl_rstr(vm, RID_DICT))) {
                    if (!f->attrs) {
                        f->attrs = pyl_new_dict(vm);
                        gc_barrier(vm, (GCObject *)f, v_ptrv(f->attrs)); // 首建边屏障（同实例 attrs 的 B2）
                    }
                    return v_ptrv(f->attrs);
                }
                if (f->p->name && str_eq(name, pyl_rstr(vm, RID_NAME)))
                    return v_ptrv(f->p->name);
                if (str_eq(name, pyl_str_c(vm, "__doc__")))
                    return f->p->doc ? v_ptrv(f->p->doc) : VAL_NONE; // 无文档串=None（CPython 同）
                if (str_eq(name, pyl_str_c(vm, "__qualname__")))
                    return f->p->qualname ? v_ptrv(f->p->qualname) : (f->p->name ? v_ptrv(f->p->name) : VAL_NONE);
                if (str_eq(name, pyl_str_c(vm, "__annotate__"))) // 槽位表里的值（没挂 → None，CPython 同）
                    return func_slot_value(vm, ::pyl::root_arg(vm, f), "__annotate__", VAL_NONE);
                if (str_eq(name, pyl_str_c(vm, "__type_params__"))) // PEP 695：带类型参数的 def 才有；其余空元组
                    return func_slot_value(vm, ::pyl::root_arg(vm, f), "__type_params__",
                                           v_ptrv(pyl_new_tuple(vm, nullptr, 0)));
                if (str_eq(name, pyl_str_c(vm, "__annotations__"))) {
                    f = (Function *)v_ptr(pfn.get()); // 前面的 slot/str 查找亦可能重入
                    return func_annotations(vm, (GCObject *)f, ::pyl::root_arg(vm, f), true);
                }
                if (str_eq(name, pyl_str_c(vm, "__defaults__"))) { // Phase C：位置形参默认值
                    if (!f->defaults || f->defaults->size == 0)
                        return VAL_NONE;
                    return v_ptrv(pyl_new_tuple(vm, f->defaults->items, f->defaults->size));
                }
                if (str_eq(name, pyl_str_c(vm, "__kwdefaults__"))) { // Phase C：仅关键字默认值
                    if (!f->kw_defaults || f->p->nkwonly == 0)
                        return VAL_NONE;
                    // 布局与 bind_args 同：items[0]=位掩码(int 或 bytes 位图)，其后仅存"有默认值"的 kwonly 值
                    if (f->kw_defaults->size == 0)
                        return VAL_NONE;
                    Value mask_val = f->kw_defaults->items[0];
                    auto has_kwdef = [&](uint32_t j) -> bool {
                        int64_t m = 0;
                        if (v_as_int64(vm, mask_val, &m))
                            return j < 32 && ((((uint32_t)m) >> j) & 1u) != 0;
                        if (v_is_ptr(mask_val) && v_ptr(mask_val)->tt == T_BYTES) {
                            Bytes *b = (Bytes *)v_ptr(mask_val);
                            return (j >> 3) < b->len && ((((uint8_t)b->data[j >> 3]) >> (j & 7)) & 1u) != 0;
                        }
                        return false;
                    };
                    Dict *kd = pyl_new_dict(vm);
                    uint32_t dpos = 1;
                    bool any = false;
                    for (uint32_t j = 0; j < f->p->nkwonly; j++) {
                        if (!has_kwdef(j))
                            continue;
                        Value dv = dpos < f->kw_defaults->size ? f->kw_defaults->items[dpos] : VAL_NONE;
                        dpos++;
                        // 默认值为 None 也必须出现在 __kwdefaults__（掩码位才是"是否有默认"的唯一判据）
                        dict_set_str_internal(vm, ::pyl::root_arg(vm, kd), f->p->kwonly_names[j], dv);
                        any = true;
                    }
                    return any ? v_ptrv(kd) : VAL_NONE;
                }
            }
            // 未命中继续落方法表/prim_kind：同步根槽真相，避免后续使用已搬迁的旧 obj/o。
            o = v_ptr(obj = pfn.get()); // pinlocal: 赋值同步根槽（非重入后读取旧 obj）
        }
        if (o->tt == T_FILE) {
            File *f = (File *)o;
            if (str_eq(name, pyl_str_c(vm, "closed")))
                return f->closed ? VAL_TRUE : VAL_FALSE;
            if (str_eq(name, pyl_str_c(vm, "name")))
                return f->name ? v_ptrv(f->name) : VAL_NONE;
            if (str_eq(name, pyl_str_c(vm, "mode")))
                return f->mode_s ? v_ptrv(f->mode_s) : VAL_NONE;
            if (str_eq(name, pyl_str_c(vm, "encoding"))) { // 显式 enc 优先；标准流 Win 控制台按控制台 CP，其余文本=utf-8
                Str *e = file_text_encoding(vm, f, file_stream(vm, f));
                if (e)
                    return v_ptrv(e);
                return f->binary ? VAL_NONE : v_ptrv(pyl_str_c(vm, "utf-8"));
            }
            if (str_eq(name, pyl_str_c(vm, "errors")))
                return f->errs ? v_ptrv(f->errs) : (f->binary ? VAL_NONE : v_ptrv(pyl_str_c(vm, "strict")));
        }
        if (o->tt == T_RANGE) {
            Range *r = (Range *)o;
            if (str_eq(name, pyl_str_c(vm, "start")))
                return pyl_int(vm, r->start);
            if (str_eq(name, pyl_str_c(vm, "stop")))
                return pyl_int(vm, r->stop);
            if (str_eq(name, pyl_str_c(vm, "step")))
                return pyl_int(vm, r->step);
            pyl_error(vm, EXC_ATTRIBUTE, "'range' object has no attribute '%s'", name->data);
        }
        if (o->tt == T_LRU) {
            if (str_eq(name, pyl_str_c(vm, "__wrapped__")))
                return ((LruCache *)o)->fn;
        }
        if (o->tt == T_DEQUE) {
            if (str_eq(name, pyl_str_c(vm, "maxlen"))) {
                Deque *dq = (Deque *)o;
                return dq->maxlen < 0 ? VAL_NONE : pyl_int(vm, dq->maxlen);
            }
        }
        if (o->tt == T_DEFAULTDICT) {
            if (str_eq(name, pyl_str_c(vm, "default_factory"))) {
                DefaultDict *dd = (DefaultDict *)o;
                return dd->default_factory == VAL_UNDEF ? VAL_NONE : dd->default_factory;
            }
        }
        if (o->tt == T_PARTIAL) {
            if (str_eq(name, pyl_str_c(vm, "func")))
                return ((Partial *)o)->fn;
            if (str_eq(name, pyl_str_c(vm, "args")))
                return ((Partial *)o)->args;
            if (str_eq(name, pyl_str_c(vm, "keywords"))) {
                Partial *pt = (Partial *)o;
                if (v_is_ptr(pt->kw) && v_ptr(pt->kw)->tt == T_DICT)
                    return pt->kw;
                return v_ptrv(pyl_new_dict(vm));
            }
        }
        if (o->tt == T_ARRAY) {
            Array *a = (Array *)o;
            if (str_eq(name, pyl_str_c(vm, "typecode"))) {
                char c = arr_typecode_char(a);
                return v_ptrv(pyl_str_new(vm, &c, 1, true));
            }
            if (str_eq(name, pyl_str_c(vm, "itemsize")))
                return pyl_int(vm, arr_itemsize(a));
        }
        if (o->tt == T_TYPE) {
            // 元类覆盖了 __getattribute__：以它为准（CPython：C.x 调 type(C).__getattribute__(C, x)）。
            // object.__getattribute__(C, x) 是默认查找语义（use_getattribute=false），必须绕过元类钩子；
            // 否则元类钩子内调 object.__getattribute__ 会再次进入钩子形成无限递归（F-06）。
            Type *t = (Type *)o;
            Type *mt = t->meta ? t->meta : vm.prim_types[PK_TYPE];
            if (use_getattribute && mt != vm.prim_types[PK_TYPE]) {
                Value gf = type_find_attr(vm, mt, pyl_str_c(vm, "__getattribute__"));
                name = NAME();
                if (v_is_ptr(gf) && v_ptr(gf)->tt == T_FUNCTION) {
                    Value gargs[2] = {obj, pname.get()};
                    Value r;
                    if (pyl_pcall(vm, gf, gargs, 2, &r) == 0)
                        return r;
                    name = NAME();
                    if (!exc_is(vm, r, EXC_ATTRIBUTE))
                        pyl_throw(vm, r);
                    // 元类 __getattribute__ 抛 AttributeError：回落元类 __getattr__（CPython slot_tp_getattro_hook）
                    Value hf = use_getattr ? type_find_attr(vm, mt, pyl_rstr(vm, RID_GETATTR)) : VAL_UNDEF;
                    if (v_is_ptr(hf) && (v_ptr(hf)->tt == T_FUNCTION || v_ptr(hf)->tt == T_NATIVE)) {
                        Value hargs[2] = {obj, pname.get()};
                        return pyl_call(vm, hf, hargs, 2);
                    }
                    pyl_throw(vm, r);
                }
                // 元类覆盖了 __getattr__：默认查找未命中（AttributeError）时才调它——同实例的 __getattr__。
                // object.__getattribute__ 默认语义不回落 __getattr__。
                Value hf = use_getattr ? type_find_attr(vm, mt, pyl_rstr(vm, RID_GETATTR)) : VAL_UNDEF;
                name = NAME();
                if (v_is_ptr(hf) && v_ptr(hf)->tt == T_FUNCTION) {
                    // T_FUNCTION 已可搬：默认查找（可跑描述符 __get__）之后从根槽重取
                    RootScope scope(vm);
                    RootScope::Slot pin_hf = scope.slot(hf);
                    int rc;
                    Value dv = type_getattr_default_protected(vm, obj, NAME(), &rc);
                    name = NAME();
                    if (rc == 0)
                        return dv;
                    if (!exc_is(vm, dv, EXC_ATTRIBUTE))
                        pyl_throw(vm, dv);
                    Value hargs[2] = {obj, pname.get()};
                    return pyl_call(vm, scope.get(pin_hf), hargs, 2);
                }
            }
            name = NAME();
            return type_getattr_default(vm, obj, name); // 默认实现（未命中抛 AttributeError）
        }
        if (o->tt == T_MODULE) {
            Module *m = (Module *)o;
            if (dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) // 模块命名空间（CPython 同）
                return v_ptrv(m->globals);
            if (dunder_name(name, 7) && str_eq(name, pyl_str_c(vm, "__annotations__"))) // PEP 649：惰性
                return module_annotations(vm, m);
            Value out;
            if (m->globals && dict_get_str_internal(vm, ::pyl::root_arg(vm, m->globals), name, &out))
                return out;
            name = NAME();
            // PEP 562 模块级 __getattr__：未命中时以 (name,) 调用（CPython module_getattro 同型；
            // object.__getattribute__ 默认语义不回落）
            Value mg = VAL_UNDEF;
            if (use_getattr && m->globals)
                dict_get_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_rstr(vm, RID_GETATTR), &mg);
            name = NAME();
            if (mg != VAL_UNDEF) {
                Value gargs[1] = {pname.get()};
                return pyl_call(vm, mg, gargs, 1);
            }
            pyl_error(vm, EXC_ATTRIBUTE, "module '%s' has no attribute '%s'", m->name ? m->name->data : "?",
                      name->data);
        }
        if (o->tt == T_DICTVIEW) {
            if (str_eq(name, pyl_str_c(vm, "mapping"))) // 是源字典的只读视图，不是字典本身（CPython 同）
                return v_ptrv(pyl_new_mappingproxy(vm, ((DictView *)o)->d));
        }
        if (o->tt == T_MEMVIEW) { // 数据 getset（本次轮；未命中落方法表——tobytes 等）
            Value gv;
            if (mv_getset(vm, (MemView *)o, name, &gv))
                return gv;
        }
        if (o->tt == T_SHARED) {
            Value gv;
            if (pyl_thread_shared_getattr(vm, (SharedObj *)o, name, &gv))
                return gv;
        }
        if (o->tt == T_PLUGIN) {
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            const char *tn =
                hk && hk->type_name ? hk->type_name : (po->type && po->type->name ? po->type->name->data : "plugin");
            // __class__ / __dict__（v5；__dict__ 仅 ALLOW_ATTRS 时可用）
            if (dunder_name(name, 9) && str_eq(name, pyl_rstr(vm, RID_CLASS)) && po->type)
                return v_ptrv(po->type);
            if (plugin_allows_attrs(hk) && dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) {
                if (!po->attrs) {
                    po->attrs = pyl_new_dict(vm);
                    gc_barrier(vm, o, v_ptrv(po->attrs)); // 首建边屏障
                }
                return v_ptrv(po->attrs);
            }
            // ① 插件类型字典（类属性 / 脚本挂到类型上的方法）
            if (po->type) {
                Value cv = type_find_attr(vm, po->type, name);
                name = NAME();
                if (cv != VAL_UNDEF) {
                    Root<Value> lpcv(RootLocalTag{}, vm, cv);
                    uint32_t dk = pyl_descr_kind(vm, cv);
                    if (dk != 0) {
                        Value outv, exc;
                        int rc = descr_get_call(vm, cv, obj, v_ptrv(po->type), &outv, &exc);
                        if (rc > 0)
                            return outv;
                        if (rc < 0)
                            pyl_throw(vm, exc);
                        return cv; // 无 __get__ 的数据描述符：对象本身
                    }
                    cv = lpcv.get();
                    if (v_is_ptr(cv) && (v_ptr(cv)->tt == T_FUNCTION || v_ptr(cv)->tt == T_NATIVE))
                        return bind_method(vm, obj, cv);
                    return cv;
                }
            }
            // ② 插件 getattr 钩子
            if (hk && hk->getattr) {
                int err = 0;
                Value r = pyl_ext_hook_getattr(vm, po, name, &err);
                name = NAME();
                if (!err)
                    return r; // err=1 统一按"无此属性"（钩子内其它报错亦然——契约）
            }
            // ③ 脚本属性字典（仅 ALLOW_ATTRS 可达）
            if (po->attrs) {
                Value out;
                if (dict_get_str_internal(vm, ::pyl::root_arg(vm, po->attrs), name, &out))
                    return out;
                name = NAME();
            }
            // ④ v13 上下文管理器协议（__enter__ / __exit__）
            if (hk && PYL_OBJ_HAS(hk, enter) && hk->enter && dunder_name(name, 9) &&
                strcmp(name->data, "__enter__") == 0)
                return pyl_ext_make_ctx_method(vm, po, false);
            if (hk && PYL_OBJ_HAS(hk, exit) && hk->exit && dunder_name(name, 8) &&
                strcmp(name->data, "__exit__") == 0)
                return pyl_ext_make_ctx_method(vm, po, true);
            pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'", tn, name->data);
        }
        if (o->tt == T_SLICE) { // slice 的 start / stop / step（槽位原样存——3.12+ 不收窄）；
                                // 其余名不在此报错，落方法表（indices 等）/ 尾部 AttributeError
            Slice *s = (Slice *)o;
            if (str_eq(name, pyl_str_c(vm, "start")))
                return s->start;
            if (str_eq(name, pyl_str_c(vm, "stop")))
                return s->stop;
            if (str_eq(name, pyl_str_c(vm, "step")))
                return s->step;
        }
        // T_WRAPPER：getset 字段直读；方法名落类型字典（尾部 builtin_clsdict_lookup 绑定）
        if (o->tt == T_WRAPPER) {
            Value fv;
            if (descr_field_get(vm, obj, name, &fv))
                return fv;
        }
        if (o->tt == T_NATIVE || o->tt == T_BOUND) {
            // __name__ / __qualname__：内建函数的名字（绑定方法取被绑定函数的；无名 native 不提供）
            if (dunder_name(name, 7) &&
                (str_eq(name, pyl_rstr(vm, RID_NAME)) || str_eq(name, pyl_str_c(vm, "__qualname__")))) {
                Value fn = o->tt == T_NATIVE ? obj : ((Bound *)o)->func;
                if (v_is_ptr(fn) && v_ptr(fn)->tt == T_NATIVE && ((Native *)v_ptr(fn))->name)
                    return v_ptrv(((Native *)v_ptr(fn))->name);
            }
            if (str_eq(name, pyl_str_c(vm, "__doc__"))) {
                Value fn = o->tt == T_NATIVE ? obj : ((Bound *)o)->func;
                Value slf = o->tt == T_NATIVE ? VAL_UNDEF : ((Bound *)o)->self;
                if (v_is_ptr(fn) && v_ptr(fn)->tt == T_NATIVE) {
                    Str *fname = ((Native *)v_ptr(fn))->name;
                    const char *owner = nullptr;
                    if (slf != VAL_UNDEF && !v_is_none(slf))
                        owner = pyl_type_name(vm, slf);
                    if (const char *d = pyl_native_doc(owner, fname ? fname->data : ""))
                        return v_ptrv(pyl_str_c(vm, d));
                }
            }
            // 绑定方法的内省属性（typing 轮 3c-2）：__self__ = 绑定的对象（实例 / 类——类方法与元类方法绑定到类）
            if (o->tt == T_BOUND) {
                if (str_eq(name, pyl_rstr(vm, RID_CLASS)))
                    return pyl_type_of(vm, obj);
                if (str_eq(name, pyl_str_c(vm, "__self__")))
                    return ((Bound *)o)->self;
                // __func__ 仅脚本方法有（builtin_function_or_method 无——CPython 同；裸
                // T_NATIVE绕过分发器类型保证会段错误；getattr 与 trygetattr 两路同改）
                if (str_eq(name, pyl_str_c(vm, "__func__")) && v_is_ptr(((Bound *)o)->func) &&
                    v_ptr(((Bound *)o)->func)->tt == T_FUNCTION)
                    return ((Bound *)o)->func;
                // 其余属性转发到被绑定的脚本函数（CPython method 对象同型：m.__doc__/__name__/自定义属性）；
                // __class__/__dict__ 是对象自身机制，不能转发到函数。
                Value fn = ((Bound *)o)->func;
                if (v_is_ptr(fn) && v_ptr(fn)->tt == T_FUNCTION && !str_eq(name, pyl_str_c(vm, "__class__")) &&
                    !str_eq(name, pyl_str_c(vm, "__dict__")))
                    return pyl_getattr(vm, fn, name);
            }
        }
    }
    // decimal Context 属性
    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_DECCTX) {
        Value av;
        if (dec_ctx_getattr(vm, (DecCtx *)v_ptr(obj), name, &av))
            return av;
    }
    // decimal 值 real/imag 属性
    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_DECIMAL) {
        if (str_eq(name, pyl_str_c(vm, "real")))
            return obj;
        if (str_eq(name, pyl_str_c(vm, "imag")))
            return pyl_int(vm, 0);
    }
    // 调试帧对象属性（f_back/f_code/f_globals/f_locals/f_lineno/…）
    if (v_is_ptr(obj) && v_ptr(obj)->tt == T_FRAME) {
        Value out;
        if (mon_frame_getattr(vm, (FrameObj *)v_ptr(obj), name, &out))
            return out;
    }
    // datetime / timedelta 原生值对象字段（year/month/...、days/seconds/microseconds/_us/_t）
    if (v_is_ptr(obj) && (v_ptr(obj)->tt == T_TIMEDELTA || v_ptr(obj)->tt == T_DATETIME)) {
        Value dv;
        if (pyl_dt_getattr(vm, obj, name, &dv))
            return dv;
        name = NAME();
    }
    if (v_is_ptr(obj) && (v_ptr(obj)->tt == T_STRINGIO || v_ptr(obj)->tt == T_BYTESIO)) {
        Value dv;
        if (pyl_io_getattr(vm, obj, name, &dv))
            return dv;
        name = NAME();
    }
    // 原生类型方法表
    PrimKind k = prim_kind(vm, obj);
    if (vm.method_tables[k]) {
        Value out;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.method_tables[k]), name, &out))
            return bind_method(vm, obj, out);
    }
    {
        Value cv;
        if (builtin_clsdict_lookup(vm, k, name, &cv))
            return builtin_clsdict_resolve(vm, k, obj, cv);
    }
    pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'", pyl_type_name(vm, obj), NAME()->data);
}

Value pyl_getattr(VM &vm, Value obj, Str *name) { return pyl_getattr_impl(vm, obj, name, true, true); }
// object.__getattribute__(obj, name) 的默认语义：完整描述符协议，但不回落 __getattr__。
Value pyl_getattr_default(VM &vm, Value obj, Str *name) { return pyl_getattr_impl(vm, obj, name, false, false); }

// ---- v0.13 台账轮：native 方法 doc 旁表（裁定：静态 doc 表 + getattr 分支） ----
// 单位语义与编码契约的脚本面说明（'x'.find.__doc__ / help('x'.find)）
static const struct NativeDocEntry {
    const char *key;
    const char *doc;
} NATIVE_DOCS[] = {
    {"str.find", "S.find(sub[, start[, end]]) -> int\n"
                 "返回 sub 首次出现的码点下标——与 len(s)/s[i]/s[a:b] 同单位（v0.13 起统一码点，\n"
                 "此前返回字节偏移）。start/end 为码点单位、切片钳位语义（负值 +len(s)）。\n"
                 "未找到返回 -1；查抛版本见 index()。"},
    {"str.rfind", "S.rfind(sub[, start[, end]]) -> int\n"
                  "返回 sub 最后出现的码点下标（v0.13 起统一码点单位）；start/end 同 find 的\n"
                  "钳位语义。未找到返回 -1。"},
    {"str.index", "S.index(sub[, start[, end]]) -> int\n"
                  "同 find 但未找到抛 ValueError（码点下标，v0.13 起统一）。"},
    {"str.rindex", "S.rindex(sub[, start[, end]]) -> int\n"
                   "同 rfind 但未找到抛 ValueError（码点下标，v0.13 起统一）。"},
    {"str.count", "S.count(sub[, start[, end]]) -> int\n"
                  "窗 [start:end)（码点单位钳位）内 sub 的非重叠出现次数；空 sub 返回窗内\n"
                  "码点数+1（v0.13 起随 len(s) 码点口径）。"},
    {"str.startswith", "S.startswith(prefix[, start[, end]]) -> bool\n"
                       "窗 [start:end)（码点单位）内判断前缀；prefix 可为 str 或 str 元组（任一命中）。"},
    {"str.endswith", "S.endswith(suffix[, start[, end]]) -> bool\n"
                     "窗 [start:end)（码点单位）内判断后缀；suffix 可为 str 或 str 元组（任一命中）。"},
    {"bytes.find", "B.find(sub[, start[, end]]) -> int\n"
                   "返回 sub 首次出现的字节偏移（bytes 恒字节单位，与 len(B)/B[i] 同口径；\n"
                   "v0.13 补齐）。sub 可为 bytes-like 或 0..255 整数（单字节）。未找到返回 -1。"},
    {"bytes.rfind", "B.rfind(sub[, start[, end]]) -> int\n"
                    "返回 sub 最后出现的字节偏移（v0.13 补齐）；start/end 字节单位钳位。未找到 -1。"},
    {"bytes.index", "B.index(sub[, start[, end]]) -> int\n"
                    "同 bytes.find 但未找到抛 ValueError（v0.13 补齐）。"},
    {"bytes.rindex", "B.rindex(sub[, start[, end]]) -> int\n"
                     "同 bytes.rfind 但未找到抛 ValueError（v0.13 补齐）。"},
    {"bytes.count", "B.count(sub[, start[, end]]) -> int\n"
                    "窗（字节单位）内非重叠计数；空 sub 返回窗内字节数+1（v0.13 补齐）。"},
    {"getenv", "os.getenv(name) -> str | None\n"
               "取进程环境变量（实时读，未设置返回 None）。返回值经系统首选编码\n"
               "（locale.getpreferredencoding()，如中文 Windows 的 cp936）转码为 UTF-8 str——\n"
               "v0.13 起生效；此前 CRT 的 ACP 字节被原样当 UTF-8 返回（中文 Windows 缺陷）。"},
    {"getpreferredencoding", "locale.getpreferredencoding() -> str\n"
                             "系统首选编码名（进程级缓存，系统值进程内不变）：Windows 报 GetACP 的\n"
                             "\"cp936\" 形态，POSIX 报 nl_langinfo(CODESET)（空值兜底 \"UTF-8\"）。\n"
                             "本仓边界编码契约：文件名/环境变量按该编码与内部 UTF-8 互转（归口 codec）。"},
};
const char *pyl_native_doc(const char *owner, const char *name) {
    if (owner && *owner && name && *name) {
        char buf[64];
        snprintf(buf, sizeof buf, "%s.%s", owner, name);
        for (auto &d : NATIVE_DOCS)
            if (strcmp(d.key, buf) == 0)
                return d.doc;
    }
    if (name)
        for (auto &d : NATIVE_DOCS)
            if (strcmp(d.key, name) == 0)
                return d.doc;
    return nullptr;
}

bool descr_readonly_field(VM &vm, uint8_t pk, Str *name) {
    if (pk == PK_PROPERTY) {
        return str_eq(name, pyl_str_c(vm, "fget")) || str_eq(name, pyl_str_c(vm, "fset")) ||
               str_eq(name, pyl_str_c(vm, "fdel")) || str_eq(name, pyl_str_c(vm, "__isabstractmethod__"));
    }
    if (pk == PK_CLASSMETHOD || pk == PK_STATICMETHOD) {
        return str_eq(name, pyl_str_c(vm, "__func__")) || str_eq(name, pyl_str_c(vm, "__isabstractmethod__"));
    }
    return false;
}

// 实例通用属性写（property setter / __dict__ 整体替换 / attrs 落表）——CPython
// PyObject_GenericSetAttr 同序；object.__setattr__ 与无自定义 __setattr__ 时的公共落点。

} // namespace pyl

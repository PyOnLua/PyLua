// functools_native.cpp — functools.partial 原生可调用对象
//
// partial 以 T_PARTIAL 原生对象存储 fn / 绑定位置参数元组 / 关键字字典；
// 调用分派在 vm_call.cpp precall 的 T_PARTIAL 分支完成（免脚本 __call__ 帧）。

#include "methods_internal.h"
#include <string>

namespace pyl {

Value pyl_partial_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "partial() missing required argument 'func'");
    Root<Value> pfn(vm, ARG(0));
    Value args_v;
    if (nargs > 1) {
        Tuple *t = pyl_new_tuple(vm, vm.co->vs.slots + args_base + 1, (uint32_t)(nargs - 1));
        args_v = v_ptrv(t);
    } else {
        args_v = v_ptrv(pyl_new_tuple(vm, nullptr, 0));
    }
    Root<Value> pargs(vm, args_v);
    Value kw_v = VAL_NONE;
    if (kw && kw->elive) {
        Root<Dict> dk(vm, pyl_new_dict(vm));
        for (uint32_t i = 0; i < kw->esize; i++) {
            Value k, v;
            {
                NoGCGuard ng(vm);
                Dict *kwc = kw.raw(ng);
                k = kwc->entries[i].k;
                v = kwc->entries[i].v;
            }
            if (k == VAL_UNDEF)
                continue;
            Root<Value> pk(vm, k), pv(vm, v);
            dict_set(vm, ::pyl::root_arg(vm, dk), pk.get(), pv.get());
        }
        kw_v = dk.value();
    }
    Root<Value> pkw(vm, kw_v);
    Partial *pt = (Partial *)gc_alloc(vm, T_PARTIAL, sizeof(Partial));
    pt->fn = VAL_NONE;
    pt->args = VAL_NONE;
    pt->kw = VAL_NONE;
    pt->fn = pfn.get();
    pt->args = pargs.get();
    pt->kw = pkw.get();
    gc_barrier(vm, (GCObject *)pt, pt->fn);
    gc_barrier(vm, (GCObject *)pt, pt->args);
    gc_barrier(vm, (GCObject *)pt, pt->kw);
    return v_ptrv(pt);
}

Str *pyl_partial_repr(VM &vm, Value v) {
    Root<Value> pself(vm, v);
    Partial *pt = (Partial *)v_ptr(pself.get());
    std::string s = "functools.partial(";
    Str *fr = pyl_repr(vm, pt->fn);
    s.append(fr->data, fr->len);
    pt = (Partial *)v_ptr(pself.get());
    if (v_is_ptr(pt->args) && v_ptr(pt->args)->tt == T_TUPLE) {
        Root<Value> pargs(vm, pt->args);
        uint32_t n0 = ((Tuple *)v_ptr(pargs.get()))->len;
        for (uint32_t i = 0; i < n0; i++) {
            Tuple *t = (Tuple *)v_ptr(pargs.get());
            if (i >= t->len)
                break;
            Value av = t->items[i];
            Root<Value> pav(vm, av);
            Str *ar = pyl_repr(vm, pav.get());
            s += ", ";
            s.append(ar->data, ar->len);
        }
    }
    pt = (Partial *)v_ptr(pself.get());
    if (v_is_ptr(pt->kw) && v_ptr(pt->kw)->tt == T_DICT) {
        Root<Value> pkw(vm, pt->kw);
        for (uint32_t i = 0;; i++) {
            Dict *kd = (Dict *)v_ptr(pkw.get());
            if (!kd->entries || i >= kd->esize)
                break;
            if (kd->entries[i].k == VAL_UNDEF)
                continue;
            Value k = kd->entries[i].k, vv = kd->entries[i].v;
            std::string kname;
            if (v_is_ptr(k) && v_ptr(k)->tt == T_STR)
                kname.assign(((Str *)v_ptr(k))->data, ((Str *)v_ptr(k))->len);
            Root<Value> pvv(vm, vv);
            Str *vr = pyl_repr(vm, pvv.get());
            s += ", ";
            s += kname;
            s += "=";
            s.append(vr->data, vr->len);
        }
    }
    s += ")";
    return pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
}

// cmp_to_key：原生可调用工厂返回 T_BOUND（flags=OBJ_FLAG_CMPKEY，self=obj, func=mycmp）；
// 比较由 obj_proto.cpp 的 pyl_cmp/pyl_eq/pyl_ne 快路直接调用 mycmp，免每比较多帧 Python 包装。
static Value n_cmpkey_make(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "KeyWrapper() takes exactly one argument");
    Value callee0 = vm.co->vs.slots[args_base - 1];
    if (!(v_is_ptr(callee0) && v_ptr(callee0)->tt == T_NATIVE))
        pyl_error(vm, EXC_TYPE, "cmp_to_key key factory invalid");
    Bound *b = (Bound *)gc_alloc(vm, T_BOUND, sizeof(Bound));
    // gc_alloc 可能搬迁：分配后在 NoGCGuard 窗口内重取 callee 与 ARG(0)
    NoGCGuard ng(vm);
    Value callee = vm.co->vs.slots[args_base - 1];
    Native *n = (Native *)v_ptr(callee);
    Value obj = ARG(0);
    Value fn = n->owner;
    b->self = obj;
    b->func = fn;
    b->h.flags |= mm::OBJ_FLAG_CMPKEY;
    gc_barrier(vm, (GCObject *)b, obj);
    gc_barrier(vm, (GCObject *)b, fn);
    return v_ptrv(b);
}

Value pyl_cmp_to_key_native(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "cmp_to_key() takes exactly one argument");
    // 先分配并入根名称串，再分配 Native，最后在 NoGCGuard 窗口内从栈重取 cmp
    Root<Str> rname(vm, pyl_str_c(vm, "KeyWrapper"));
    Native *n = (Native *)gc_alloc(vm, T_NATIVE, sizeof(Native));
    NoGCGuard ng(vm);
    Value cmp = ARG(0);
    Str *nm = rname.raw(ng);
    n->name = nm;
    n->owner = cmp;
    n->fn = n_cmpkey_make;
    n->user = nullptr;
    n->user_free = nullptr;
    n->flags = 0;
    n->mode = NATIVE_SYNC;
    n->fast_id = NAT_FAST_NONE;
    n->block_fn = nullptr;
    if (nm)
        gc_barrier(vm, (GCObject *)n, v_ptrv(nm));
    gc_barrier(vm, (GCObject *)n, cmp);
    return v_ptrv(n);
}

void rt_register_functools_native(VM &vm) {
    (void)vm;
}

} // namespace pyl

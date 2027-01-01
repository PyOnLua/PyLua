// loadlib_api_v13.cpp — pyl_ApiV1 v8-v13 扩展槽位与导出表
#include "loadlib_internal.h"

namespace pyl {

static uint32_t x_temp_mark(pyl_vm *v) { return abi_frame_mark(as_vm(v)); }
static void x_temp_release(pyl_vm *v, uint32_t mark) { abi_frame_release(as_vm(v), mark); }

// ---- v13：缓冲区/容器直通/核心协议/异常链（22 槽） ----
static int x_buffer_info(pyl_vm *v, pyl_value val, pyl_buffer_info *out, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    if (out)
        memset(out, 0, sizeof(*out));
    if (!out)
        return 0;
    Value x = hval(vm, val);
    if (vm.err_pending) {
        if (err)
            *err = 1;
        return 0;
    }
    if (!v_is_ptr(x))
        return 0;
    switch (v_ptr(x)->tt) {
    case T_BYTES: {
        Bytes *b = (Bytes *)v_ptr(x);
        out->data = b->len ? (void *)b->data : nullptr;
        out->len = b->len;
        out->itemsize = 1;
        out->readonly = 1;
        out->kind = PYL_BUF_BYTES;
        return 1;
    }
    case T_BYTEARRAY: {
        ByteArray *b = (ByteArray *)v_ptr(x);
        out->data = b->size ? (void *)b->data : nullptr;
        out->len = b->size;
        out->itemsize = 1;
        out->readonly = 0;
        out->kind = PYL_BUF_BYTEARRAY;
        return 1;
    }
    case T_MEMVIEW: {
        MemView *m = (MemView *)v_ptr(x);
        if (m->released || !(m->contig & 1))
            return 0;
        size_t total = (size_t)m->len * m->itemsize;
        out->data = total ? (void *)m->data : nullptr;
        out->len = total;
        out->itemsize = m->itemsize;
        out->readonly = m->readonly ? 1 : 0;
        out->kind = PYL_BUF_MEMORYVIEW;
        return 1;
    }
    case T_ARRAY: {
        Array *a = (Array *)v_ptr(x);
        uint8_t isz = arr_itemsize(a);
        size_t total = (size_t)a->size * isz;
        out->data = total ? (void *)a->data : nullptr;
        out->len = total;
        out->itemsize = isz;
        out->readonly = 0;
        out->kind = PYL_BUF_ARRAY;
        return 1;
    }
    case T_SHARED: {
        SharedObj *s = (SharedObj *)v_ptr(x);
        if (s->kind == SHARED_KIND_QUEUE || s->kind == SHARED_KIND_MAP || pyl_shared_kind_is_sync(s->kind))
            return 0;
        size_t isz = (s->kind == SHARED_KIND_ARRAY) ? mv_itemsize_of(s->tc) : 1;
        size_t total = (size_t)s->len * isz;
        out->data = total ? (void *)s->data : nullptr;
        out->len = total;
        out->itemsize = isz;
        out->readonly = 0;
        out->kind = PYL_BUF_SHARED;
        return 1;
    }
    case T_PLUGIN: {
        PluginObj *po = (PluginObj *)v_ptr(x);
        const pyl_obj_hooks *hk = po->hooks;
        if (!hk || !PYL_OBJ_HAS(hk, buffer) || !hk->buffer)
            return 0;
        AbiSlotGuard guard(vm);
        try {
            return pyl_ext_hook_buffer(vm, po, out) ? 1 : 0;
        } catch (...) {
            guard.land();
            if (!vm.err_pending)
                abi_oom_pending(vm);
            if (err)
                *err = 1;
            return 0;
        }
    }
    default:
        return 0;
    }
}

static pyl_value x_new_bytes_uninit(pyl_vm *v, size_t len, void **out_data) {
    VM &vm = as_vm(v);
    if (out_data)
        *out_data = nullptr;
    if (len > 0xFFFFFFFFull) {
        abi_slot_error(vm, EXC_OVERFLOW, "new_bytes_uninit: length overflow");
        return PYL_UNDEF;
    }
    try {
        Bytes *b = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + (uint32_t)len);
        b->hash = 0;
        b->len = (uint32_t)len;
        pyl_value h = api_ret(vm, v_ptrv(b));
        if (h == PYL_UNDEF)
            return PYL_UNDEF;
        if (out_data)
            *out_data = len ? (void *)b->data : nullptr;
        return h;
    } catch (...) {
        if (!vm.err_pending)
            abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}

static pyl_value x_new_bytearray(pyl_vm *v, const void *data, size_t len) {
    VM &vm = as_vm(v);
    if (len > 0xFFFFFFFFull) {
        abi_slot_error(vm, EXC_OVERFLOW, "new_bytearray: length overflow");
        return PYL_UNDEF;
    }
    try {
        if (len == 0)
            return api_ret(vm, v_ptrv(pyl_new_bytearray(vm, nullptr, 0)));
        if (data)
            return api_ret(vm, v_ptrv(pyl_new_bytearray(vm, data, (uint32_t)len)));
        Root<ByteArray> rb(vm, pyl_new_bytearray(vm, nullptr, 0));
        {
            NoGCGuard ng(vm);
            ByteArray *b = rb.raw(ng);
            bytearray_reserve(vm, b, (uint32_t)len);
            memset(b->data, 0, len);
            b->size = (uint32_t)len;
        }
        return api_ret(vm, rb.value());
    } catch (...) {
        if (!vm.err_pending)
            abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}

static pyl_value x_new_list_n(pyl_vm *v, size_t cap) {
    VM &vm = as_vm(v);
    if (cap > 0x3FFFFFFFu) {
        abi_slot_error(vm, EXC_OVERFLOW, "new_list_n: capacity overflow");
        return PYL_UNDEF;
    }
    try {
        List *l = cap ? pyl_new_list_n(vm, (uint32_t)cap) : pyl_new_list(vm);
        return api_ret(vm, v_ptrv(l));
    } catch (...) {
        if (!vm.err_pending)
            abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}

static pyl_value x_seq_get(pyl_vm *v, pyl_value seq, int64_t idx, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    Value s = hval(vm, seq);
    if (vm.err_pending) {
        if (err)
            *err = 1;
        return PYL_UNDEF;
    }
    if (v_is_ptr(s) && v_ptr(s)->tt == T_LIST) {
        List *l = (List *)v_ptr(s);
        int64_t i = idx < 0 ? idx + (int64_t)l->size : idx;
        if (i < 0 || (uint64_t)i >= l->size) {
            if (err)
                *err = 1;
            return PYL_UNDEF;
        }
        return api_ret(vm, l->items[i]);
    }
    if (v_is_ptr(s) && v_ptr(s)->tt == T_TUPLE) {
        Tuple *t = (Tuple *)v_ptr(s);
        int64_t i = idx < 0 ? idx + (int64_t)t->len : idx;
        if (i < 0 || (uint64_t)i >= t->len) {
            if (err)
                *err = 1;
            return PYL_UNDEF;
        }
        return api_ret(vm, t->items[i]);
    }
    if (err)
        *err = 1;
    return PYL_UNDEF;
}

static int x_list_set(pyl_vm *v, pyl_value list, int64_t idx, pyl_value val, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    Value lv = hval(vm, list);
    Value x = hval(vm, val);
    if (vm.err_pending || !v_is_ptr(lv) || v_ptr(lv)->tt != T_LIST) {
        if (err)
            *err = 1;
        return -1;
    }
    List *l = (List *)v_ptr(lv);
    int64_t i = idx < 0 ? idx + (int64_t)l->size : idx;
    if (i < 0 || (uint64_t)i >= l->size) {
        if (err)
            *err = 1;
        return -1;
    }
    l->items[i] = x;
    list_observe_val(l, x);
    gc_barrier(vm, (GCObject *)l, x);
    return 0;
}

static pyl_value x_dict_get(pyl_vm *v, pyl_value dict, pyl_value key, int *found, int *err) {
    VM &vm = as_vm(v);
    if (found)
        *found = 0;
    if (err)
        *err = 0;
    Value dv = hval(vm, dict);
    Value kv = hval(vm, key);
    if (vm.err_pending || !v_is_ptr(dv) || v_ptr(dv)->tt != T_DICT) {
        if (err)
            *err = 1;
        return PYL_UNDEF;
    }
    AbiSlotGuard guard(vm);
    ExtSelfGuard esg(vm);
    try {
        Root<Dict> pd(vm, (Dict *)v_ptr(dv));
        Root<Value> pk(vm, kv);
        Value out = VAL_NONE;
        if (dict_get(vm, ::pyl::root_arg(vm, pd), pk.get(), &out)) {
            if (found)
                *found = 1;
            return api_ret(vm, out);
        }
        return PYL_NONE;
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return PYL_UNDEF;
    }
}

static pyl_value x_dict_get_cstr(pyl_vm *v, pyl_value dict, const char *key, int *found, int *err) {
    VM &vm = as_vm(v);
    if (found)
        *found = 0;
    if (err)
        *err = 0;
    Value dv = hval(vm, dict);
    if (vm.err_pending || !key || !v_is_ptr(dv) || v_ptr(dv)->tt != T_DICT) {
        if (err)
            *err = 1;
        return PYL_UNDEF;
    }
    AbiSlotGuard guard(vm);
    ExtSelfGuard esg(vm);
    try {
        Root<Dict> pd(vm, (Dict *)v_ptr(dv));
        Value out = VAL_NONE;
        bool hit = false;
        {
            NoGCGuard ng(vm);
            Dict *dp = pd.raw(ng);
            if (!dp->generic) {
                hit = dict_get_str_view(vm, ::pyl::root_arg(vm, pd), key, (uint32_t)strlen(key), &out);
            }
        }
        if (!hit && ((Dict *)v_ptr(pd.value()))->generic)
            hit = dict_get_str_internal(vm, ::pyl::root_arg(vm, pd), pyl_str_c(vm, key), &out);
        if (hit) {
            if (found)
                *found = 1;
            return api_ret(vm, out);
        }
        return PYL_NONE;
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return PYL_UNDEF;
    }
}

static int x_dict_del(pyl_vm *v, pyl_value dict, pyl_value key, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    Value dv = hval(vm, dict);
    Value kv = hval(vm, key);
    if (vm.err_pending || !v_is_ptr(dv) || v_ptr(dv)->tt != T_DICT) {
        if (err)
            *err = 1;
        return -1;
    }
    AbiSlotGuard guard(vm);
    ExtSelfGuard esg(vm);
    try {
        Root<Dict> pd(vm, (Dict *)v_ptr(dv));
        Root<Value> pk(vm, kv);
        return dict_del(vm, ::pyl::root_arg(vm, pd), pk.get()) ? 1 : 0;
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return -1;
    }
}

static int x_dict_next(pyl_vm *v, pyl_value dict, size_t *cursor, pyl_value *key, pyl_value *val) {
    if (!cursor)
        return -1;
    VM &vm = as_vm(v);
    Value dv = hval(vm, dict);
    if (vm.err_pending || !v_is_ptr(dv) || v_ptr(dv)->tt != T_DICT)
        return -1;
    Dict *dp = (Dict *)v_ptr(dv);
    if (!dp->entries) {
        *cursor = 0;
        return 0;
    }
    for (size_t i = *cursor; i < dp->esize; i++) {
        Value kv = dp->entries[i].k;
        if (kv == VAL_UNDEF)
            continue;
        Value vv = dp->entries[i].v;
        pyl_value kh = key ? api_ret(vm, kv) : PYL_NONE;
        if (key && kh == PYL_UNDEF)
            return -1;
        pyl_value vh = val ? api_ret(vm, vv) : PYL_NONE;
        if (val && vh == PYL_UNDEF)
            return -1;
        if (key)
            *key = kh;
        if (val)
            *val = vh;
        *cursor = i + 1;
        return 1;
    }
    *cursor = dp->esize;
    return 0;
}

static int x_delitem(pyl_vm *v, pyl_value obj, pyl_value key, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    Value ov = hval(vm, obj);
    Value kv = hval(vm, key);
    if (vm.err_pending) {
        if (err)
            *err = 1;
        return -1;
    }
    AbiSlotGuard guard(vm);
    ExtSelfGuard esg(vm);
    try {
        Root<Value> po(vm, ov), pk(vm, kv);
        pyl_delitem(vm, po.get(), pk.get());
        return 0;
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return -1;
    }
}

static int x_delattr(pyl_vm *v, pyl_value obj, const char *name, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    Value ov = hval(vm, obj);
    if (vm.err_pending || !name) {
        if (err)
            *err = 1;
        return -1;
    }
    AbiSlotGuard guard(vm);
    ExtSelfGuard esg(vm);
    try {
        Root<Value> po(vm, ov);
        pyl_delattr(vm, po.get(), pyl_str_c(vm, name));
        return 0;
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return -1;
    }
}

static Value t_str(VM &vm, const Value *a) { return v_ptrv(pyl_strvalue(vm, a[0])); }
static pyl_value x_str_value(pyl_vm *v, pyl_value val, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    Value x = hval(vm, val);
    if (vm.err_pending) {
        if (err)
            *err = 1;
        return PYL_NONE;
    }
    int rc = 0;
    Value out = prot_call(vm, t_str, &x, 1, &rc);
    if (rc) {
        if (err)
            *err = 1;
        return PYL_NONE;
    }
    return api_ret(vm, out);
}

static int x_callable(pyl_vm *v, pyl_value val) {
    VM &vm = as_vm(v);
    Value x = hval(vm, val);
    if (vm.err_pending || !v_is_ptr(x))
        return 0;
    switch (v_ptr(x)->tt) {
    case T_NATIVE:
    case T_FUNCTION:
    case T_BOUND:
    case T_TYPE:
    case T_LRU:
    case T_PARTIAL:
        return 1;
    case T_WRAPPER:
        return ((Wrapper *)v_ptr(x))->kind == W_STATICMETHOD ? 1 : 0;
    case T_PLUGIN: {
        const pyl_obj_hooks *hk = ((PluginObj *)v_ptr(x))->hooks;
        return (hk && PYL_OBJ_HAS(hk, call) && hk->call) ? 1 : 0;
    }
    case T_INSTANCE: {
        AbiSlotGuard guard(vm);
        try {
            Instance *in = (Instance *)v_ptr(x);
            return type_find_attr(vm, in->type, pyl_str_c(vm, "__call__")) != VAL_UNDEF ? 1 : 0;
        } catch (...) {
            guard.land();
            vm.err_pending = 0;
            return 0;
        }
    }
    default:
        return 0;
    }
}

static int x_equal(pyl_vm *v, pyl_value a, pyl_value b, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    Value av = hval(vm, a), bv = hval(vm, b);
    if (vm.err_pending) {
        if (err)
            *err = 1;
        return -1;
    }
    AbiSlotGuard guard(vm);
    ExtSelfGuard esg(vm);
    try {
        Root<Value> pa(vm, av), pb(vm, bv);
        return pyl_eq(vm, pa.get(), pb.get()) ? 1 : 0;
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return -1;
    }
}

static int x_compare(pyl_vm *v, pyl_value a, pyl_value b, int op, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    if (op < PYL_CMP_LT || op > PYL_CMP_GE) {
        if (err)
            *err = 1;
        return -1;
    }
    Value av = hval(vm, a), bv = hval(vm, b);
    if (vm.err_pending) {
        if (err)
            *err = 1;
        return -1;
    }
    AbiSlotGuard guard(vm);
    ExtSelfGuard esg(vm);
    try {
        Root<Value> pa(vm, av), pb(vm, bv);
        if (op == PYL_CMP_EQ)
            return pyl_eq(vm, pa.get(), pb.get()) ? 1 : 0;
        if (op == PYL_CMP_NE)
            return pyl_eq(vm, pa.get(), pb.get()) ? 0 : 1;
        static const uint8_t cmp_map[] = {0, 1, 0, 0, 2, 3}; // LT=0, LE=1, GT=2, GE=3
        int c = pyl_cmp(vm, pa.get(), pb.get(), cmp_map[op]);
        if (c == 2)
            return 0; // NaN 无序
        switch (op) {
        case PYL_CMP_LT:
            return c < 0 ? 1 : 0;
        case PYL_CMP_LE:
            return c <= 0 ? 1 : 0;
        case PYL_CMP_GT:
            return c > 0 ? 1 : 0;
        case PYL_CMP_GE:
            return c >= 0 ? 1 : 0;
        default:
            return 0;
        }
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return -1;
    }
}

static uint64_t x_hash(pyl_vm *v, pyl_value val, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    Value x = hval(vm, val);
    if (vm.err_pending) {
        if (err)
            *err = 1;
        return 0;
    }
    AbiSlotGuard guard(vm);
    ExtSelfGuard esg(vm);
    try {
        Root<Value> px(vm, x);
        return pyl_hash(vm, px.get());
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return 0;
    }
}

static pyl_value x_new_exception_type(pyl_vm *v, const char *module, const char *name, pyl_value base) {
    VM &vm = as_vm(v);
    if (!name || !name[0]) {
        abi_slot_error(vm, EXC_VALUE, "new_exception_type: empty name");
        return PYL_UNDEF;
    }
    AbiSlotGuard guard(vm);
    ExtSelfGuard esg(vm);
    try {
        Value cc = VAL_NONE;
        if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__create_class__"), &cc)) {
            abi_slot_error(vm, EXC_RUNTIME, "__create_class__ missing");
            return PYL_UNDEF;
        }
        Root<Value> pcc(vm, cc);
        Value bv = VAL_NONE;
        if (base == PYL_NONE || base == PYL_UNDEF) {
            if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "Exception"), &bv)) {
                abi_slot_error(vm, EXC_RUNTIME, "builtins.Exception missing");
                return PYL_UNDEF;
            }
        } else {
            bv = hval(vm, base);
            if (vm.err_pending)
                return PYL_UNDEF;
            if (!v_is_ptr(bv) || v_ptr(bv)->tt != T_TYPE) {
                abi_slot_error(vm, EXC_TYPE, "new_exception_type: base must be a type");
                return PYL_UNDEF;
            }
        }
        Root<Value> pbase(vm, bv);
        Value bval = pbase.get();
        Root<Value> pbases(vm, v_ptrv(pyl_new_tuple(vm, &bval, 1)));
        Root<Dict> pns(vm, pyl_new_dict(vm));
        if (module && module[0])
            dict_set_str_internal(vm, ::pyl::root_arg(vm, pns), pyl_str_c(vm, "__module__"), v_ptrv(pyl_str_c(vm, module)));
        Root<Value> pname(vm, v_ptrv(pyl_str_c(vm, name)));
        Value args[3] = {pname.get(), pbases.get(), pns.value()};
        Value cls = pyl_call(vm, pcc.get(), args, 3);
        return api_ret(vm, cls);
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}

static pyl_value x_import_module(pyl_vm *v, const char *name, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    if (!name || !name[0]) {
        if (err)
            *err = 1;
        return PYL_NONE;
    }
    AbiSlotGuard guard(vm);
    ExtSelfGuard esg(vm);
    try {
        Module *m = pyl_import_module(vm, pyl_str_c(vm, name));
        return api_ret(vm, v_ptrv(m));
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return PYL_NONE;
    }
}

static pyl_value x_get_pending(pyl_vm *v) {
    VM &vm = as_vm(v);
    return vm.err_pending ? api_ret(vm, vm.err) : PYL_NONE;
}

static void x_clear_pending(pyl_vm *v) {
    VM &vm = as_vm(v);
    vm.err_pending = 0;
    vm.err = VAL_NONE;
    if (vm.gc.heap)
        vm.gc.heap->errors().clear();
}

static pyl_value x_raise_from(pyl_vm *v, pyl_value exc, pyl_value cause) {
    VM &vm = as_vm(v);
    Value ev = hval(vm, exc);
    if (vm.err_pending)
        return PYL_UNDEF;
    Value cv = (cause == PYL_NONE || cause == PYL_UNDEF) ? VAL_NONE : hval(vm, cause);
    if (vm.err_pending)
        return PYL_UNDEF;
    AbiSlotGuard guard(vm);
    try {
        Root<Value> pe(vm, ev), pc(vm, cv);
        if (v_is_ptr(pe.get()) && v_ptr(pe.get())->tt == T_INSTANCE) {
            exc_link(vm, pe.get(), "__cause__", pc.get());
            exc_link(vm, pe.get(), "__suppress_context__", VAL_TRUE);
        }
        pyl_set_pending_error(vm, pe.get());
        return PYL_UNDEF;
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}

static int x_blocking_call(pyl_vm *v, pyl_blocking_fn fn, void *ud, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    if (!fn) {
        if (err)
            *err = 1;
        return -1;
    }
    try {
        return pyl_blocking_run_sync(vm, fn, ud, err);
    } catch (...) {
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return -1;
    }
}

static int x_green_yield(pyl_vm *v) {
    VM &vm = as_vm(v);
    if (vm.co && vm.co->green_mode) {
        pyl_green_safepoint_tick(vm);
        vm.co->green_due = 1;
        return 1;
    }
    return 0;
}

static int x_green_cancelled(pyl_vm *v) {
    VM &vm = as_vm(v);
    return (vm.co && vm.co->green_cancelled) ? 1 : 0;
}

static int x_shared_data(pyl_vm *v, pyl_value val, void **out_data, size_t *out_len, int *out_writable) {
    if (out_data)
        *out_data = nullptr;
    if (out_len)
        *out_len = 0;
    if (out_writable)
        *out_writable = 0;
    VM &vm = as_vm(v);
    Value x = hval(vm, val);
    if (vm.err_pending || !v_is_ptr(x) || v_ptr(x)->tt != T_SHARED)
        return 0;
    SharedObj *s = (SharedObj *)v_ptr(x);
    if (s->kind == SHARED_KIND_QUEUE || s->kind == SHARED_KIND_MAP || pyl_shared_kind_is_sync(s->kind))
        return 0;
    size_t isz = (s->kind == SHARED_KIND_ARRAY) ? mv_itemsize_of(s->tc) : 1;
    size_t total = (size_t)s->len * isz;
    if (out_data)
        *out_data = total ? (void *)s->data : nullptr;
    if (out_len)
        *out_len = total;
    if (out_writable)
        *out_writable = 1;
    return 1;
}

// v13 同版本表尾追加：插件侧 Fiber 协作等待（仅 GreenThread 可挂起；见 pyl_fiber_event_wait）
static int x_fiber_event_wait(pyl_vm *v, intptr_t fd, uint32_t mask, double timeout_s, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    try {
        return pyl_fiber_event_wait(vm, fd, mask, timeout_s, err);
    } catch (const PylThrown &) {
        if (err)
            *err = PYL_FIBER_WAIT_ERR_ABORTED;
        return -1;
    } catch (...) {
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = PYL_FIBER_WAIT_ERR_FAILED;
        return -1;
    }
}

// API 表实例（v5；object.cpp T_PLUGIN 分发共用——pyl.h extern 声明）
const pyl_ApiV1 pyl_ext_api_v1 = {
    PYL_ABI_VERSION,
    (uint32_t)sizeof(pyl_ApiV1),
    x_arg,
    x_nargs,
    x_kwarg,
    x_typeof,
    x_truth,
    x_new_int,
    x_new_float,
    x_new_str,
    x_new_bytes,
    x_new_list,
    x_new_dict,
    x_new_module,
    x_new_function,
    x_new_object,
    x_list_push,
    x_dict_set,
    x_module_set,
    x_setattr,
    x_setitem,
    x_str_data,
    x_bytes_data,
    x_as_int,
    x_as_float,
    x_len,
    x_getitem,
    x_getattr,
    x_pcall,
    x_raise,
    x_raise_value,
    x_new_int_u64,
    x_as_int_u64,
    x_pcall_native,
    x_vm_state_get,
    x_vm_state_set,
    x_new_tuple,
    x_new_set,
    x_new_exception,
    x_raise_exception,
    x_barrier,
    x_getiter,
    x_iternext,
    // v6：asyncio 事件桥 8 槽
    x_aio_watch,
    x_aio_unwatch,
    x_aio_warm,
    x_aio_wake,
    x_aio_wake_ref,
    x_aio_wake_unref,
    x_aio_post,
    x_aio_running,
    // v6：通用 8 槽
    x_self_value,
    x_find_global,
    x_pcall_kw,
    x_kwargs,
    x_repr_value,
    x_isinstance,
    x_plugin_self,
    x_type_name,
    // v6 同版本表尾追加：就绪回调
    x_aio_watch_cb,
    // v7：精确根 safepoint 轮询
    x_gc_poll,
    // v8：句柄生命周期 + 借用数据复制
    x_handle_retain,
    x_handle_retain_slot,
    x_handle_release,
    x_handle_same,
    x_handle_identity,
    x_str_copy,
    x_bytes_copy,
    // v8 同版本表尾追加：文本 UTF-8 字节数
    x_byte_len,
    // v8 同版本表尾追加：临时句柄帧内水位
    x_temp_mark,
    x_temp_release,
    // v9：pending 异常查询（raise* 为表头既有槽，v9 起非抛出）
    x_pending,
    // v13：缓冲区/容器直通/核心协议/异常链
    x_buffer_info,
    x_new_bytes_uninit,
    x_new_bytearray,
    x_new_list_n,
    x_seq_get,
    x_list_set,
    x_dict_get,
    x_dict_get_cstr,
    x_dict_del,
    x_dict_next,
    x_delitem,
    x_delattr,
    x_str_value,
    x_callable,
    x_equal,
    x_compare,
    x_hash,
    x_new_exception_type,
    x_import_module,
    x_get_pending,
    x_clear_pending,
    x_raise_from,
    x_blocking_call,
    x_green_yield,
    x_green_cancelled,
    x_shared_data,
    x_fiber_event_wait,
};


} // namespace pyl

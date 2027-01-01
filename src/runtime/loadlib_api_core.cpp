// loadlib_api_core.cpp — pyl_ApiV1 核心槽位实现（v1-v7）
#include "loadlib_internal.h"

namespace pyl {

pyl_value x_arg(pyl_vm *v, int i) {
    VM &vm = as_vm(v);
    if (i < 0 || (uint32_t)i >= (uint32_t)vm.ext_nargs)
        return PYL_UNDEF;
    return hret(vm, vm.co->vs.slots[vm.ext_args_base + (uint32_t)i]);
}
int x_nargs(pyl_vm *v) { return as_vm(v).ext_nargs; }
pyl_value x_kwarg(pyl_vm *v, const char *name) {
    VM &vm = as_vm(v);
    if (!vm.ext_kw || !name)
        return PYL_UNDEF;
    AbiSlotGuard guard(vm);
    try {
        Value out;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.ext_kw), pyl_str_c(vm, name), &out))
            return hret(vm, out);
        return PYL_UNDEF;
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}

// —— 类型与判定
int x_typeof(pyl_vm *v, pyl_value val) {
    VM &vm = as_vm(v);
    Value x = hval(vm, val);
    if (vm.err_pending)
        return PYL_T_NONE; // M36：陈旧句柄错误统一经 pending 传递
    if (x == VAL_NONE)
        return PYL_T_NONE;
    if (v_is_bool(x))
        return PYL_T_BOOL;
    if (v_is_int(x))
        return PYL_T_INT;
    if (v_is_double(x))
        return PYL_T_FLOAT;
    if (!v_is_ptr(x))
        return PYL_T_NONE;
    switch (v_ptr(x)->tt) {
    case T_STR:
        return PYL_T_STR;
    case T_BYTES:
    case T_BYTEARRAY:
        return PYL_T_BYTES;
    case T_LIST:
        return PYL_T_LIST;
    case T_DICT:
        return PYL_T_DICT;
    case T_TUPLE:
        return PYL_T_TUPLE;
    case T_SET:
        return PYL_T_SET;
    case T_RANGE:
        return PYL_T_RANGE;
    case T_FUNCTION:
    case T_NATIVE:
    case T_BOUND:
        return PYL_T_FUNCTION;
    case T_MODULE:
        return PYL_T_MODULE;
    case T_TYPE:
        return PYL_T_TYPE;
    case T_INSTANCE:
        return PYL_T_INSTANCE;
    case T_PLUGIN:
        return PYL_T_PLUGIN;
    case T_INT64:
    case T_BIGINT:
        return PYL_T_INT;
    default:
        return PYL_T_OTHER;
    }
}
int x_truth(pyl_vm *v, pyl_value val, int *err) {
    VM &vm = as_vm(v);
    Value x = hval(vm, val);
    if (err)
        *err = 0;
    if (vm.err_pending) {
        if (err)
            *err = 1;
        return 0;
    } // M36
    if (v_is_ptr(x) && v_ptr(x)->tt == T_PLUGIN) {
        // v13：bool_val 优先于 len；无 bool_val/len 钩子 → 恒真（v4 行为）
        PluginObj *po = (PluginObj *)v_ptr(x);
        const pyl_obj_hooks *hk = po->hooks;
        if (hk && PYL_OBJ_HAS(hk, bool_val) && hk->bool_val) {
            int berr = 0;
            int bv = 0;
            try {
                bv = pyl_ext_hook_bool(vm, po, &berr);
            } catch (...) {
                if (!vm.err_pending)
                    abi_oom_pending(vm);
                if (err)
                    *err = 1;
                return 0;
            }
            if (berr) {
                if (err)
                    *err = 1;
                return 0;
            }
            return bv != 0;
        }
        if (!hk || !PYL_OBJ_HAS(hk, len) || !hk->len)
            return 1;
        int lerr = 0;
        int64_t ln;
        try {
            ln = pyl_ext_hook_len(vm, po, &lerr);
        } catch (...) {
            if (!vm.err_pending)
                abi_oom_pending(vm);
            if (err)
                *err = 1;
            return 0;
        }
        if (lerr) {
            if (err)
                *err = 1;
            return 0;
        }
        return ln != 0;
    }
    if (v_is_ptr(x) && v_ptr(x)->tt == T_INSTANCE) {
        int rc;
        Value out = prot_call(vm, t_truth, &x, 1, &rc); // __bool__/__len__ 可执行脚本
        if (rc) {
            if (err)
                *err = 1;
            return 0;
        }
        return out == VAL_TRUE;
    }
    return pyl_truthy(vm, x) ? 1 : 0; // 内建类型真值（不执行脚本、永不抛错）
}

// —— 构造
pyl_value api_ret(VM &vm, Value v);
void abi_oom_pending(VM &vm);
void abi_slot_error(VM &vm, ExcKind kind, const char *msg);
pyl_value x_new_int(pyl_vm *v, int64_t i) {
    VM &vm = as_vm(v);
    try {
        return api_ret(vm, pyl_int(vm, i));
    } catch (...) {
        abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
pyl_value x_new_int_u64(pyl_vm *v, uint64_t u) { // v2：u64 全正域（超域升 bigint）
    VM &vm = as_vm(v);
    try {
        if (u <= (uint64_t)INT64_MAX)
            return api_ret(vm, pyl_int(vm, (int64_t)u));
        return api_ret(vm, bi_canonical(vm, bi_from_u64(vm, u)));
    } catch (...) {
        abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
uint64_t x_as_int_u64(pyl_vm *v, pyl_value val, int *ok) { // v2：u64 正域读回
    VM &vm = as_vm(v);
    Value x = hval(vm, val);
    if (ok)
        *ok = 1;
    if (vm.err_pending) {
        if (ok)
            *ok = 0;
        return 0;
    } // M36
    if (v_is_int(x)) {
        int64_t i = v_int(x);
        if (i < 0) {
            if (ok)
                *ok = 0;
            return 0;
        }
        return (uint64_t)i;
    }
    if (x == VAL_TRUE)
        return 1;
    if (x == VAL_FALSE)
        return 0;
    if (v_is_ptr(x) && v_ptr(x)->tt == T_INT64) {
        int64_t i = ((Int64 *)v_ptr(x))->v;
        if (i < 0) {
            if (ok)
                *ok = 0;
            return 0;
        }
        return (uint64_t)i;
    }
    if (v_is_bigint(x)) {
        uint64_t u = 0;
        if (bi_as_u64((BigInt *)v_ptr(x), &u))
            return u;
    }
    if (ok)
        *ok = 0;
    return 0;
}
pyl_value x_new_float(double d) { return v_dblv(d); } // 无分配（NaN 归一化）
// ABI v8：对象返回值一律生成当前 native/插件帧的临时句柄；立即数直传。
pyl_value api_ret(VM &vm, Value v) { return hret(vm, v); }

// ABI 槽边界：任何 PylThrown/foreign 异常都不得穿出 C 帧；登记 pending 后返回哨兵。
void abi_oom_pending(VM &vm) {
    if (vm.err_pending)
        return;
    if (v_is_ptr(vm.mem_err)) {
        pyl_set_pending_error(vm, vm.mem_err);
        return;
    }
    try {
        pyl_set_pending_error(vm, pyl_make_exc(vm, EXC_MEMORY, "out of memory"));
    } catch (...) {
    }
}
void abi_slot_error(VM &vm, ExcKind kind, const char *msg) {
    try {
        pyl_set_pending_error(vm, pyl_make_exc(vm, kind, msg));
    } catch (...) {
        abi_oom_pending(vm);
    }
}

pyl_value x_new_str(pyl_vm *v, const char *s, size_t n) {
    VM &vm = as_vm(v);
    if (!s) {
        s = "";
        n = 0;
    }
    if (n > 0xFFFFFFFFull) {
        abi_slot_error(vm, EXC_VALUE, "new_str: too long");
        return PYL_UNDEF;
    }
    try {
        return api_ret(vm, v_ptrv(pyl_str_new(vm, s, (uint32_t)n, false)));
    } catch (...) {
        abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
pyl_value x_new_bytes(pyl_vm *v, const void *p, size_t n) {
    VM &vm = as_vm(v);
    if (!p) {
        p = "";
        n = 0;
    }
    if (n > 0xFFFFFFFFull) {
        abi_slot_error(vm, EXC_VALUE, "new_bytes: too long");
        return PYL_UNDEF;
    }
    try {
        return api_ret(vm, v_ptrv(pyl_new_bytes(vm, p, (uint32_t)n)));
    } catch (...) {
        abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
pyl_value x_new_list(pyl_vm *v) {
    VM &vm = as_vm(v);
    try {
        return api_ret(vm, v_ptrv(pyl_new_list(vm)));
    } catch (...) {
        abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
pyl_value x_new_dict(pyl_vm *v) {
    VM &vm = as_vm(v);
    try {
        return api_ret(vm, v_ptrv(pyl_new_dict(vm)));
    } catch (...) {
        abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
pyl_value x_new_module(pyl_vm *v, const char *name) {
    VM &vm = as_vm(v);
    AbiSlotGuard asg(vm);
    try {
        // 先清字段（gc_alloc 不清零）；到返回之间只有分配——不是 GC 点，无需挂根
        Module *m = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
        m->name = nullptr;
        m->globals = nullptr;
        m->name = pyl_str_c(vm, name ? name : "plugin");
        gc_barrier(vm, (GCObject *)m, v_ptrv(m->name));
        m->globals = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)m, v_ptrv(m->globals)); // 清扫期 Module 出生即 OLD、globals 可为幼年
        dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__name__"), v_ptrv(m->name));
        return api_ret(vm, v_ptrv(m));
    } catch (...) {
        abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
pyl_value x_new_function(pyl_vm *v, pyl_cfun_t fn, void *user) {
    VM &vm = as_vm(v);
    try {
        Native *n = make_ext_native(vm, (void *)fn, user, nullptr);
        if (vm.ext_self && user && vm.ext_self->self == user) {
            NoGCGuard ng(vm);
            n->owner = v_ptrv(vm.ext_self);
            gc_barrier(vm, (GCObject *)n, n->owner);
        }
        return api_ret(vm, v_ptrv(n));
    } catch (...) {
        abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
// 测试接缝的判定（变量与设置入口在文件头，需外部链接给 tests/test_all.cpp）。
static bool take_test_newobj_failure(const pyl_obj_hooks *hooks) {
    const char *want = g_test_newobj_fail_type;
    if (!want)
        return false;
    if (!hooks || !hooks->type_name || strcmp(want, hooks->type_name) != 0)
        return false;
    g_test_newobj_fail_type = nullptr;
    return true;
}

struct NewObjectInit {
    PluginObj *po;
    const pyl_obj_hooks *hooks;
    pyl_value out;
};
static void new_object_init(VM &vm, void *ud) {
    NewObjectInit *w = (NewObjectInit *)ud;
    if (take_test_newobj_failure(w->hooks))
        pyl_error(vm, EXC_MEMORY, "test: injected new_object failure");
    w->po->type = pyl_plugin_type(vm, w->hooks);
    gc_barrier(vm, (GCObject *)w->po, v_ptrv(w->po->type));
    // v8：插件对象字段持有的是句柄；句柄表已覆盖根，不再登记 mark 链。
    w->out = api_ret(vm, v_ptrv(w->po));
}

pyl_value x_new_object(pyl_vm *v, const pyl_obj_hooks *hooks, void *self) {
    VM &vm = as_vm(v);
    if (!hooks) {
        abi_slot_error(vm, EXC_VALUE, "new_object: bad hooks table");
        return PYL_UNDEF;
    }
    ExtSelfGuard esg(vm);
    PluginObj *po = nullptr;
    try {
        po = (PluginObj *)gc_alloc(vm, T_PLUGIN, sizeof(PluginObj));
        po->hooks = hooks;
        po->self = self;
        po->type = nullptr;
        po->attrs = nullptr;
        // 类型身份懒建与句柄交付都可能 OOM：整段走 pcall_native 落点。失败时对象从未交付给
        // 插件——清空 hooks/self，GC sweep 不得再调插件 free，否则与插件 on_fail 二次释放同一
        // self（2026-12-09 审核 P1）；self 的所有权仍在插件侧。
        RootScope rs(vm);
        rs.pin(v_ptrv(po));
        NewObjectInit w{po, hooks, PYL_NONE};
        Value err = VAL_NONE;
        if (pyl_pcall_native(vm, new_object_init, &w, &err)) {
            po->hooks = nullptr;
            po->self = nullptr;
            po->type = nullptr;
            // ABI 槽不抛：登记 pending 后返回哨兵（助手层用 pcall_native 包本槽仍能收到错误）。
            if (err != VAL_NONE)
                pyl_set_pending_error(vm, err);
            else
                abi_oom_pending(vm);
            return PYL_UNDEF;
        }
        return w.out;
    } catch (...) {
        // 审计-15 H-20：RootScope::pin 等构造窗 OOM 时 po 已写好 hooks/self，必须清空字段，
        // 否则插件收到错误已 on_fail 释放 self，GC sweep 再经 hooks->free 二次释放。
        if (po) {
            po->hooks = nullptr;
            po->self = nullptr;
            po->type = nullptr;
        }
        abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}

// ---- v5：值构造 / 异常 / 屏障 ----
pyl_value x_new_tuple(pyl_vm *v, const pyl_value *items, uint32_t n) {
    VM &vm = as_vm(v);
    if (n && !items) {
        abi_slot_error(vm, EXC_VALUE, "new_tuple: null items");
        return PYL_UNDEF;
    }
    try {
        std::vector<Value> vals(n ? n : 1);
        for (uint32_t i = 0; i < n; i++) {
            vals[i] = hval(vm, items[i]);
            if (vm.err_pending)
                throw PylThrown{}; // M36：陈旧句柄不得构造含 None 的元组
        }
        return api_ret(vm, v_ptrv(pyl_new_tuple(vm, n ? vals.data() : nullptr, n)));
    } catch (...) {
        abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
pyl_value x_new_set(pyl_vm *v, const pyl_value *items, uint32_t n, int frozen) {
    VM &vm = as_vm(v);
    if (n && !items) {
        abi_slot_error(vm, EXC_VALUE, "new_set: null items");
        return PYL_UNDEF;
    }
    AbiSlotGuard guard(vm);
    try {
        Value sv = v_ptrv(pyl_new_set(vm, frozen != 0));
        Root<Value> lps(RootLocalTag{}, vm, sv); // 元素入表可跑 __hash__/__eq__（重入分配 + GC）
        if (n) {
            Value stv = v_ptrv(pyl_new_list(vm));
            Root<Value> lpst(RootLocalTag{}, vm, stv);
            for (uint32_t i = 0; i < n; i++) {
                Value iv = hval(vm, items[i]);
                if (vm.err_pending)
                    throw PylThrown{}; // M36
                list_push(vm, (List *)v_ptr(stv), iv);
            }
            for (uint32_t i = 0; i < ((List *)v_ptr(stv))->size; i++) {
                dict_set(vm, ::pyl::root_arg(vm, ((Set *)v_ptr(sv))->items), ((List *)v_ptr(stv))->items[i], VAL_NONE);
            }
        }
        return api_ret(vm, sv);
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
// 按 模块/类名 查异常类：module 为 NULL/""/"builtins" 走内建，否则 sys.modules[module]
static bool ext_lookup_exc(VM &vm, const char *module, const char *cls, Value *out) {
    if (!cls || !*cls)
        return false;
    Dict *scope = vm.builtins;
    if (module && *module && strcmp(module, "builtins") != 0) {
        Value mv;
        if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, module), &mv))
            return false;
        if (!v_is_ptr(mv) || v_ptr(mv)->tt != T_MODULE)
            return false;
        scope = ((Module *)v_ptr(mv))->globals;
        if (!scope)
            return false;
    }
    if (!scope)
        return false;
    Value c;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, scope), pyl_str_c(vm, cls), &c))
        return false;
    if (!v_is_ptr(c) || v_ptr(c)->tt != T_TYPE)
        return false;
    *out = c;
    return true;
}
pyl_value x_new_exception(pyl_vm *v, const char *module, const char *cls, const char *msg, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    AbiSlotGuard guard(vm);
    try {
        Value c;
        if (!ext_lookup_exc(vm, module, cls, &c)) {
            if (err)
                *err = 1;
            return PYL_NONE;
        }
        if (!msg)
            msg = "";
        Value args[1] = {v_ptrv(pyl_str_new(vm, msg, (uint32_t)strlen(msg), false))};
        return api_ret(vm, pyl_call(vm, c, args, 1)); // 异常类 __init__ 的错误直接上抛
    } catch (...) {
        // C ABI 槽不得抛：收口 VM 状态后保留脚本异常 pending；外来/OOM 转 MemoryError。
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return PYL_UNDEF;
    }
}
void x_barrier(pyl_vm *v, pyl_value val) {
    VM &vm = as_vm(v);
    Value x = hval(vm, val);
    if (vm.err_pending)
        return; // M36
    gc_barrier_value(vm, x);
}

// v5 迭代协议（保护式）：getiter 不可迭代 → *err=1；iternext 出错 → -1 + *err=1（*out=异常）
pyl_value x_getiter(pyl_vm *v, pyl_value val, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    try {
        int rc;
        Value x = hval(vm, val);
        if (vm.err_pending) {
            if (err)
                *err = 1;
            return PYL_NONE;
        } // M36
        Value out = prot_call(vm, t_getiter, &x, 1, &rc);
        if (rc) {
            if (err)
                *err = 1; // 不可迭代 / __iter__ 抛错：统一按探测失败（同 trygetitem 全吞语义）
            return PYL_NONE;
        }
        return api_ret(vm, out);
    } catch (...) {
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return PYL_NONE;
    }
}
int x_iternext(pyl_vm *v, pyl_value it, pyl_value *out, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    if (!out) {
        if (err)
            *err = 1;
        return -1;
    }
    try {
        int rc;
        Value itv = hval(vm, it);
        if (vm.err_pending) {
            *out = PYL_NONE;
            if (err)
                *err = 1;
            return -1;
        } // M36
        Value r = prot_call(vm, t_iternext, &itv, 1, &rc);
        if (rc) {
            *out = api_ret(vm, r); // 异常对象
            if (err)
                *err = 1;
            return -1;
        }
        if (r == VAL_UNDEF) { // 耗尽
            *out = PYL_NONE;
            return 0;
        }
        *out = api_ret(vm, r);
        return 1;
    } catch (...) {
        if (!vm.err_pending)
            abi_oom_pending(vm);
        *out = PYL_NONE;
        if (err)
            *err = 1;
        return -1;
    }
}

// ---- v6：asyncio 事件桥 ----
int x_aio_watch(pyl_vm *v, void *owner, intptr_t fd, uint32_t mask, int64_t token, uint32_t flags) {
    VM &vm = as_vm(v);
    try {
        return pyl_aio_watch(vm, owner, fd, mask, token, flags);
    } catch (...) {
        abi_oom_pending(vm);
        return -1;
    }
}
int x_aio_watch_cb(pyl_vm *v, void *owner, intptr_t fd, uint32_t mask, int64_t token, uint32_t flags,
                          pyl_cfun_t fn, void *user) {
    VM &vm = as_vm(v);
    try {
        PluginObj *owner_obj = (vm.ext_self && owner && vm.ext_self->self == owner) ? vm.ext_self : nullptr;
        return pyl_aio_watch_cb(vm, owner, fd, mask, token, flags, fn, user, owner_obj);
    } catch (...) {
        abi_oom_pending(vm);
        return -1;
    }
}
int x_aio_unwatch(pyl_vm *v, void *owner, intptr_t fd, uint32_t mask, int64_t token) {
    VM &vm = as_vm(v);
    try {
        return pyl_aio_unwatch(vm, owner, fd, mask, token);
    } catch (...) {
        abi_oom_pending(vm);
        return -1;
    }
}
void *x_aio_warm(pyl_vm *v) {
    VM &vm = as_vm(v);
    try {
        return pyl_aio_warm(vm);
    } catch (...) {
        abi_oom_pending(vm);
        return nullptr;
    }
}
int x_aio_wake(void *h) {
    try {
        return pyl_aio_wake(h) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}
void x_aio_wake_ref(void *h) { pyl_aio_wake_ref(h); }
void x_aio_wake_unref(void *h) { pyl_aio_wake_unref(h); }
int x_aio_post(void *h, void *owner, pyl_cfun_t fn, void *user, pyl_value payload, uint32_t flags) {
    try {
        return pyl_aio_post(h, owner, fn, user, payload, flags);
    } catch (...) {
        return 0;
    }
}
int x_aio_running(pyl_vm *v) { return pyl_aio_running(as_vm(v)); }
// v7：插件长循环显式 safepoint 轮询
void x_gc_poll(pyl_vm *v) {
    VM &vm = as_vm(v);
    try {
        pyl_gc_poll(vm);
    } catch (...) {
        abi_oom_pending(vm);
    }
}

// ---- v6：通用 8 槽 ----
pyl_value x_self_value(pyl_vm *v) {
    VM &vm = as_vm(v);
    return vm.ext_self ? hret(vm, v_ptrv(vm.ext_self)) : PYL_NONE;
}
pyl_value x_find_global(pyl_vm *v, const char *module, const char *name, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    if (!name || !*name) {
        if (err)
            *err = 1;
        return PYL_NONE;
    }
    AbiSlotGuard guard(vm);
    try {
        Dict *scope = vm.builtins;
        if (module && *module && strcmp(module, "builtins") != 0) {
            Value mv;
            if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, module), &mv)) {
                if (err)
                    *err = 1;
                return PYL_NONE;
            }
            if (!v_is_ptr(mv) || v_ptr(mv)->tt != T_MODULE) {
                if (err)
                    *err = 1;
                return PYL_NONE;
            }
            scope = ((Module *)v_ptr(mv))->globals;
        }
        Value out;
        if (!scope || !dict_get_str_internal(vm, ::pyl::root_arg(vm, scope), pyl_str_c(vm, name), &out)) {
            if (err)
                *err = 1;
            return PYL_NONE;
        }
        return api_ret(vm, out);
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return PYL_UNDEF;
    }
}
pyl_value x_pcall_kw(pyl_vm *v, pyl_value fn, const pyl_value *args, int n, pyl_value kwdict, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    if (n < 0 || (n && !args)) {
        if (err)
            *err = 1;
        return PYL_NONE;
    }
    ExtSelfGuard esg(vm); // 失败/成功都恢复：探测式 pcall 不属于被抛弃帧
    // H-08：Root<Value>/hval 自身也可能 OOM 抛错（gc_pin 扩容），整个槽最外层纳入异常边界。
    try {
        Value kwv = hval(vm, kwdict);
        if (vm.err_pending) {
            if (err)
                *err = 1;
            return PYL_NONE;
        }
        // 必须先于 entry_roots_n 快照构造：落点恢复水位后，守卫槽仍在有效区间内。
        Root<Dict> kwr(vm, kwv);
        if (kwdict != PYL_NONE) {
            if (!v_is_ptr(kwv) || v_ptr(kwv)->tt != T_DICT) {
                if (err)
                    *err = 1;
                return PYL_NONE;
            }
        }

        Coroutine *volatile co0 = vm.co;
        Frame *volatile ci0 = vm.co->ci;
        uint32_t volatile top0 = vm.co->vs.top;
        uint32_t volatile entry_roots_n = vm.co->roots_n;
        uint32_t volatile pause_d0 = vm.pause_n;
        uint32_t volatile addr_root_n0 = pyl_addr_root_depth(vm);
        try {
            std::vector<Value> av((size_t)(n > 0 ? n : 0));
            for (int i = 0; i < n; i++)
                av[(size_t)i] = hval(vm, args[i]);
            Value fnv = hval(vm, fn);
            if (vm.err_pending)
                throw PylThrown{};
            Value out = pyl_call_kw(vm, fnv, n ? av.data() : nullptr, (uint32_t)n, kwr.handle());
            if (vm.err_pending)
                throw PylThrown{}; // 错误码版 raise：非抛出投递在边界统一转抛
            return api_ret(vm, out);
        } catch (const PylThrown &) {
            // Root<Value> 已在栈展开时析构；落点只收口 VM 状态。
            pyl_land_recover(vm, co0, ci0, top0, entry_roots_n, pause_d0, addr_root_n0);
            vm.err_pending = 0;
            Value e = vm.err;
            if (err)
                *err = 1;
            return api_ret(vm, e);
        } catch (...) {
            // bad_alloc/外来异常同样不得穿过 C ABI；先收口 VM/根/帧水位，再转 MemoryError。
            pyl_land_recover(vm, co0, ci0, top0, entry_roots_n, pause_d0, addr_root_n0);
            if (!vm.err_pending)
                abi_oom_pending(vm);
            Value e = vm.err;
            vm.err_pending = 0;
            if (err)
                *err = 1;
            return api_ret(vm, e);
        }
    } catch (...) {
        // 外层：kw 解码/Root<Value> 构造（gc_pin 扩容 OOM）等前置段失败。
        if (!vm.err_pending)
            abi_oom_pending(vm);
        Value e = vm.err;
        vm.err_pending = 0;
        if (err)
            *err = 1;
        return api_ret(vm, e);
    }
}
pyl_value x_kwargs(pyl_vm *v) {
    VM &vm = as_vm(v);
    if (!vm.ext_kw)
        return PYL_NONE;
    AbiSlotGuard guard(vm);
    try {
        Value outv = v_ptrv(pyl_new_dict(vm));
        Root<Value> lpout(RootLocalTag{}, vm, outv);
        Value dictv = v_ptrv(vm.ext_kw);
        Root<Value> lpdict(RootLocalTag{}, vm, dictv);
        Value it = pyl_getiter(vm, dictv);
        Root<Value> lpit(RootLocalTag{}, vm, it);
        Value k;
        while (pyl_iternext(vm, it, &k)) {
            Root<Value> lpk(RootLocalTag{}, vm, k);
            Value val = pyl_getitem(vm, dictv, k);
            Root<Value> lpval(RootLocalTag{}, vm, val);
            dict_set(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(outv)), k, val);
        }
        return api_ret(vm, outv);
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
// repr 走保护式（可执行用户代码）
Value t_repr(VM &vm, const Value *a) { return v_ptrv(pyl_repr(vm, a[0])); }
pyl_value x_repr_value(pyl_vm *v, pyl_value val, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    int rc;
    Value x = hval(vm, val);
    if (vm.err_pending) {
        if (err)
            *err = 1;
        return PYL_NONE;
    } // M36
    Value out = prot_call(vm, t_repr, &x, 1, &rc);
    if (rc) {
        if (err)
            *err = 1;
        return PYL_NONE;
    }
    return api_ret(vm, out);
}
int x_isinstance(pyl_vm *v, pyl_value val, pyl_value cls, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    try {
        Value fn;
        if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "isinstance"), &fn)) {
            if (err)
                *err = 1;
            return -1;
        }
        Value av = hval(vm, val), cv = hval(vm, cls);
        if (vm.err_pending) {
            if (err)
                *err = 1;
            return -1;
        } // M36
        Value args[2] = {av, cv};
        Value out;
        {
            ExtSelfGuard esg(vm);
            if (pyl_pcall(vm, fn, args, 2, &out)) { // 0 ok / 1 err
                if (err)
                    *err = 1;
                return -1;
            }
        }
        return out == VAL_TRUE ? 1 : 0;
    } catch (...) {
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return -1;
    }
}
int x_plugin_self(pyl_vm *v, pyl_value val, const pyl_obj_hooks *hooks, void **out) {
    if (!out)
        return 0;
    *out = nullptr;
    VM &vm = as_vm(v);
    Value x = hval(vm, val);
    if (vm.err_pending)
        return 0; // M36
    if (!v_is_ptr(x) || v_ptr(x)->tt != T_PLUGIN)
        return 0;
    PluginObj *po = (PluginObj *)v_ptr(x);
    if (!hooks || po->hooks != hooks)
        return 0;
    *out = po->self;
    return 1;
}
const char *x_type_name(pyl_vm *v, pyl_value val) {
    VM &vm = as_vm(v);
    Value x = hval(vm, val);
    if (vm.err_pending)
        return "None"; // M36
    return pyl_type_name(vm, x);
}
pyl_value x_handle_retain(pyl_vm *v, pyl_value h) {
    try {
        return abi_handle_retain(as_vm(v), h);
    } catch (...) {
        abi_oom_pending(as_vm(v));
        return PYL_UNDEF;
    }
}
int x_handle_retain_slot(pyl_vm *v, pyl_value *slot) {
    try {
        return abi_handle_retain_slot(as_vm(v), slot);
    } catch (...) {
        abi_oom_pending(as_vm(v));
        return -1;
    }
}
void x_handle_release(pyl_vm *v, pyl_value h) { abi_handle_release(as_vm(v), h); }
int x_handle_same(pyl_vm *v, pyl_value a, pyl_value b) {
    try {
        return abi_handle_same(as_vm(v), a, b);
    } catch (...) {
        abi_oom_pending(as_vm(v));
        return 0;
    }
}
uint64_t x_handle_identity(pyl_vm *v, pyl_value h) {
    try {
        return abi_handle_identity(as_vm(v), h);
    } catch (...) {
        abi_oom_pending(as_vm(v));
        return 0;
    }
}
size_t x_str_copy(pyl_vm *v, pyl_value val, char *dst, size_t cap) {
    size_t n = 0;
    const char *p = x_str_data(v, val, &n);
    if (!p)
        return 0;
    if (dst && cap)
        memcpy(dst, p, n < cap ? n : cap);
    return n;
}
size_t x_bytes_copy(pyl_vm *v, pyl_value val, void *dst, size_t cap) {
    size_t n = 0;
    const void *p = x_bytes_data(v, val, &n);
    if (!p)
        return 0;
    if (dst && cap)
        memcpy(dst, p, n < cap ? n : cap);
    return n;
}

// —— 写侧（类型违约登记 pending 并返回错误码——ABI 槽不得抛）
int x_list_push(pyl_vm *v, pyl_value l, pyl_value val) {
    VM &vm = as_vm(v);
    Value lv = hval(vm, l), vv = hval(vm, val);
    if (vm.err_pending)
        return -1;
    if (!(v_is_ptr(lv) && v_ptr(lv)->tt == T_LIST)) {
        abi_slot_error(vm, EXC_TYPE, "list_push: not a list");
        return -1;
    }
    try {
        list_push(vm, (List *)v_ptr(lv), vv);
    } catch (...) {
        abi_oom_pending(vm);
        return -1;
    }
    return 0;
}
int x_dict_set(pyl_vm *v, pyl_value d, pyl_value k, pyl_value val) {
    VM &vm = as_vm(v);
    Value dv = hval(vm, d), kv = hval(vm, k), vv = hval(vm, val);
    if (vm.err_pending)
        return -1;
    if (!(v_is_ptr(dv) && v_ptr(dv)->tt == T_DICT)) {
        abi_slot_error(vm, EXC_TYPE, "dict_set: not a dict");
        return -1;
    }
    // 插件实参可能仅存插件 C 局部：d/k/val 跨 dict_set 内部的重入（实例键
    // __hash__/__eq__）保活——内核原语不承诺替调用方保活实参，这里必须留根
    AbiSlotGuard guard(vm);
    try {
        Root<Value> p1(vm, dv);
        Root<Value> p2(vm, kv);
        Root<Value> p3(vm, vv);
        dict_set(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(dv)), p2.get(), p3.get());
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        return -1;
    }
    return 0;
}
int x_module_set(pyl_vm *v, pyl_value m, const char *name, pyl_value val) {
    VM &vm = as_vm(v);
    Value mv = hval(vm, m), vv = hval(vm, val);
    if (vm.err_pending)
        return -1;
    if (!(v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE)) {
        abi_slot_error(vm, EXC_TYPE, "module_set: not a module");
        return -1;
    }
    if (!name) {
        abi_slot_error(vm, EXC_TYPE, "module_set: null name");
        return -1;
    }
    AbiSlotGuard guard(vm);
    try {
        Root<Value> pmv(vm, mv), pvv(vm, vv);
        dict_set_str_internal(vm, ::pyl::root_arg(vm, ((Module *)v_ptr(pmv.get()))->globals), pyl_str_c(vm, name), pvv.get());
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        return -1;
    }
    return 0;
}
int x_setattr(pyl_vm *v, pyl_value obj, const char *name, pyl_value val, int *err) {
    VM &vm = as_vm(v);
    if (!name || !*name) {
        if (err)
            *err = 1;
        return -1;
    }
    try {
        Value av = hval(vm, obj), vv = hval(vm, val);
        if (vm.err_pending) {
            if (err)
                *err = 1;
            return -1;
        } // M36
        Value a[3] = {av, v_ptrv(pyl_str_new(vm, name, (uint32_t)strlen(name), false)), vv};
        int rc;
        Value out = prot_call(vm, t_setattr, a, 3, &rc);
        if (err)
            *err = rc;
        (void)out;
        return rc ? -1 : 0;
    } catch (...) {
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return -1;
    }
}
int x_setitem(pyl_vm *v, pyl_value obj, pyl_value key, pyl_value val, int *err) {
    VM &vm = as_vm(v);
    try {
        Value ov = hval(vm, obj), kv = hval(vm, key), vv = hval(vm, val);
        if (vm.err_pending) {
            if (err)
                *err = 1;
            return -1;
        } // M36
        Value a[3] = {ov, kv, vv};
        int rc;
        Value out = prot_call(vm, t_setitem, a, 3, &rc);
        if (err)
            *err = rc;
        (void)out;
        return rc ? -1 : 0;
    } catch (...) {
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return -1;
    }
}

// —— 读侧（指针有效期至下次 api 调用）
const char *x_str_data(pyl_vm *v, pyl_value val, size_t *n) {
    VM &vm = as_vm(v);
    Value x = hval(vm, val);
    if (n)
        *n = 0;
    if (vm.err_pending)
        return nullptr; // M36
    if (!(v_is_ptr(x) && v_ptr(x)->tt == T_STR))
        return nullptr;
    Str *s = (Str *)v_ptr(x);
    if (n)
        *n = s->len; // 字节数口径（len 是字符数口径——头注双口径警告）
    return s->data;  // 恒 NUL 结尾（string.cpp 分配契约）
}
const void *x_bytes_data(pyl_vm *v, pyl_value val, size_t *n) {
    VM &vm = as_vm(v);
    try {
        Value x = hval(vm, val);
        if (n)
            *n = 0;
        if (vm.err_pending)
            return nullptr; // M36
        if (v_is_byteslike(x)) {
            if (n)
                *n = v_bl_len(x);
            const void *p = v_bl_data(x);
            return p ? p : "";
        }
        // memoryview 轮：视图同收。
        if (v_is_memview(x)) {
            MemView *m = (MemView *)v_ptr(x);
            if (mv_is_released(m) || !(m->contig & 1))
                return nullptr;         // 契约：出错返回 nullptr，不得让异常从插件 C 帧展开（C 帧无 EH 表）
            const uint8_t *p = nullptr; // R12
            uint32_t ln;
            if (!pyl_buffer_view(vm, x, &p, &ln))
                return nullptr;
            if (n)
                *n = ln;
            return p;
        }
        return nullptr;
    } catch (...) {
        if (n)
            *n = 0;
        if (!vm.err_pending)
            abi_oom_pending(vm);
        return nullptr;
    }
}
int64_t x_as_int(pyl_vm *v, pyl_value val, int *ok) {
    VM &vm = as_vm(v);
    Value x = hval(vm, val);
    if (vm.err_pending) {
        if (ok)
            *ok = 0;
        return 0;
    } // M36
    int64_t out = 0;
    if (v_as_int64(vm, x, &out)) { // int48/bool/Int64；BigInt 恒 false
        if (ok)
            *ok = 1;
        return out;
    }
    if (ok)
        *ok = 0;
    return 0;
}
double x_as_float(pyl_vm *v, pyl_value val, int *ok) {
    if (ok)
        *ok = 1;
    VM &vm = as_vm(v);
    Value x = hval(vm, val);
    if (vm.err_pending) {
        if (ok)
            *ok = 0;
        return 0.0;
    } // M36
    if (v_is_double(x))
        return v_dbl(x);
    if (v_is_int(x))
        return (double)v_int(x);
    if (v_is_bool(x))
        return x == VAL_TRUE ? 1.0 : 0.0;
    if (v_is_ptr(x) && v_ptr(x)->tt == T_INT64)
        return (double)((Int64 *)v_ptr(x))->v;
    if (ok)
        *ok = 0; // bigint（超域）与其余类型——v1 不做 __float__ 强转
    return 0.0;
}
int64_t x_len(pyl_vm *v, pyl_value val, int *err) {
    VM &vm = as_vm(v);
    Value x = hval(vm, val);
    if (err)
        *err = 0;
    if (vm.err_pending) {
        if (err)
            *err = 1;
        return -1;
    } // M36
    if (v_is_ptr(x)) {
        switch (v_ptr(x)->tt) { // 内建定长类型：直读（永不抛错、不执行脚本）
        case T_STR:
        case T_BYTES:
        case T_BYTEARRAY:
        case T_LIST:
        case T_DICT:
        case T_TUPLE:
        case T_SET:
            return (int64_t)pyl_len(vm, x);
        default:
            break;
        }
    }
    int rc;
    Value out = prot_call(vm, t_len, &x, 1, &rc); // instance __len__ 保护式
    if (rc) {
        if (err)
            *err = 1;
        return -1;
    }
    int64_t n = -1;
    return v_as_int64(vm, out, &n) ? n : -1;
}
// v8 同版本表尾追加：文本 UTF-8 字节数（str O(1)）；其它类型 *err=1、返回 -1（同 len 的错误口径）
int64_t x_byte_len(pyl_vm *v, pyl_value val, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    Value x = hval(vm, val);
    if (vm.err_pending) {
        if (err)
            *err = 1;
        return -1;
    } // M36
    if (v_is_ptr(x)) {
        if (v_ptr(x)->tt == T_STR)
            return (int64_t)((Str *)v_ptr(x))->len;
    }
    if (err)
        *err = 1;
    return -1;
}
pyl_value x_getattr(pyl_vm *v, pyl_value obj, const char *name, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    if (!name || !*name) {
        if (err)
            *err = 1;
        return PYL_NONE;
    }
    try {
        Value ov = hval(vm, obj);
        if (vm.err_pending) {
            if (err)
                *err = 1;
            return PYL_UNDEF;
        } // M36
        Value a[2] = {ov, v_ptrv(pyl_str_new(vm, name, (uint32_t)strlen(name), false))};
        int rc;
        Value out = prot_call(vm, t_getattr, a, 2, &rc);
        if (rc && err)
            *err = 1;
        return api_ret(vm, out);
    } catch (...) {
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return PYL_UNDEF;
    }
}
pyl_value x_getitem(pyl_vm *v, pyl_value obj, pyl_value key, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    try {
        Value ov = hval(vm, obj), kv = hval(vm, key);
        if (vm.err_pending) {
            if (err)
                *err = 1;
            return PYL_UNDEF;
        } // M36
        Value a[2] = {ov, kv};
        int rc;
        pyl_value out = prot_call(vm, t_getitem, a, 2, &rc);
        if (rc && err)
            *err = 1;
        return api_ret(vm, out);
    } catch (...) {
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        return PYL_UNDEF;
    }
}

// —— 调用与抛错
pyl_value x_pcall(pyl_vm *v, pyl_value fn, const pyl_value *args, int n, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    if (n < 0 || n > 4096) {
        if (err)
            *err = 1;
        return PYL_NONE;
    }
    if (n && !args) {
        if (err)
            *err = 1;
        return PYL_NONE;
    }
    ExtSelfGuard esg(vm);
    try {
        std::vector<Value> av((size_t)n);
        for (int i = 0; i < n; i++)
            av[(size_t)i] = hval(vm, args[i]);
        Value f = hval(vm, fn);
        if (vm.err_pending) {
            if (err)
                *err = 1;
            Value e = vm.err;
            vm.err_pending = 0;
            return api_ret(vm, e);
        }
        Value out;
        int rc = 1;
        try {
            rc = pyl_pcall(vm, f, n ? av.data() : nullptr, (uint32_t)n, &out);
        } catch (...) {
            abi_oom_pending(vm);
            out = VAL_NONE;
        }
        if (err)
            *err = rc;
        return api_ret(vm, out);
    } catch (...) {
        // H-07：vector 分配/hval 异常也不得穿过 C ABI。
        if (!vm.err_pending)
            abi_oom_pending(vm);
        if (err)
            *err = 1;
        Value e = vm.err;
        vm.err_pending = 0;
        return api_ret(vm, e);
    }
}
// v3：受保护原生调用。fn 是插件侧 C 回调，整段运行在 pyl_pcall_native 的 catch 落点内，
// 使 new_*/list_push/getitem 等可能 OOM 异常的调用不会穿透外部 C/libffi 栈帧。
struct PcallNativeCtx {
    int (*fn)(pyl_vm *, void *);
    void *ud;
};
void x_pcall_native_adapter(VM &vm, void *ud) {
    PcallNativeCtx *c = (PcallNativeCtx *)ud;
    c->fn((pyl_vm *)(void *)&vm, c->ud);
    if (vm.err_pending)
        throw PylThrown{};
}

int x_pcall_native(pyl_vm *v, int (*fn)(pyl_vm *, void *), void *ud, pyl_value *err) {
    if (err)
        *err = PYL_NONE;
    if (!fn)
        return 1;
    PcallNativeCtx c{fn, ud};
    Value out = VAL_NONE;
    VM &vm = as_vm(v);
    Value saved_self_v = vm.ext_self ? v_ptrv(vm.ext_self) : VAL_NONE;
    Root<Value> lp_sself(RootLocalTag{}, vm, saved_self_v);
    int rc = 1;
    try {
        rc = pyl_pcall_native(vm, x_pcall_native_adapter, &c, &out);
    } catch (...) {
        abi_oom_pending(vm);
        out = VAL_NONE;
    }
    vm.ext_self = v_is_ptr(saved_self_v) ? (PluginObj *)v_ptr(saved_self_v) : nullptr;
    if (rc && err)
        *err = api_ret(vm, out);
    return rc;
}
// v9：raise 三槽一律**非抛出**——只登记待抛异常并返回 PYL_UNDEF，异常由宿主边界
// （ext_trampoline / 钩子分发 / pcall·pcall_native 落点）在 C++ 侧重抛。C 帧因此总是
// 正常返回，插件持有的 malloc/句柄清理不会被打断。
pyl_value x_raise(pyl_vm *v, const char *fmt, ...) {
    VM &vm = as_vm(v);
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    try {
        pyl_set_pending_error(vm, pyl_make_exc(vm, EXC_RUNTIME, buf));
    } catch (...) {
        abi_oom_pending(vm);
    }
    return PYL_UNDEF;
}
pyl_value x_raise_value(pyl_vm *v, pyl_value exc) {
    VM &vm = as_vm(v);
    try {
        Value e = hval(vm, exc);
        if (!vm.err_pending)
            pyl_set_pending_error(vm, e); // 陈旧句柄不覆盖既有的 pending
    } catch (...) {
        if (!vm.err_pending)
            abi_oom_pending(vm);
    }
    return PYL_UNDEF;
}
int x_pending(pyl_vm *v) { return as_vm(v).err_pending ? 1 : 0; }
pyl_value x_raise_exception(pyl_vm *v, const char *module, const char *cls, const char *msg) {
    VM &vm = as_vm(v);
    if (!msg)
        msg = "";
    AbiSlotGuard guard(vm);
    try {
        Value c;
        if (!ext_lookup_exc(vm, module, cls, &c)) { // 查找失败回落 RuntimeError(msg)
            pyl_set_pending_error(vm, pyl_make_exc(vm, EXC_RUNTIME, msg));
            return PYL_UNDEF;
        }
        Value args[1] = {v_ptrv(pyl_str_new(vm, msg, (uint32_t)strlen(msg), false))};
        Value inst = pyl_call(vm, c, args, 1);
        pyl_set_pending_error(vm, inst);
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
    }
    return PYL_UNDEF;
}

// —— v4：per-VM 插件私有状态
void *x_vm_state_get(pyl_vm *v, const void *key) {
    if (!v || !key)
        return nullptr;
    for (ExtStateNode *n = (ExtStateNode *)as_vm(v).ext_states; n; n = n->next)
        if (n->key == key)
            return n->state;
    return nullptr;
}
int x_vm_state_set(pyl_vm *v, const void *key, void *state, void (*free_fn)(void *)) {
    if (!v || !key)
        return -1;
    VM &vm = as_vm(v);
    for (ExtStateNode *n = (ExtStateNode *)vm.ext_states; n; n = n->next)
        if (n->key == key) {
            void *old = n->state;
            void (*old_free)(void *) = n->free_fn;
            n->state = state;
            n->free_fn = free_fn;
            if (old_free)
                old_free(old); // 替换语义：旧状态先释放（回调不得触碰 VM/api）
            return 0;
        }
    ExtStateNode *n = (ExtStateNode *)malloc(sizeof(ExtStateNode));
    if (!n)
        return -1;
    n->key = key;
    n->state = state;
    n->free_fn = free_fn;
    n->next = (ExtStateNode *)vm.ext_states;
    vm.ext_states = n;
    return 0;
}


// vm_destroy：释放插件私有状态链。调用点固定在 gc_free_all 之后——T_PLUGIN 的 free 钩子
// （如 ctypes 闭包归还空闲槽）此时已执行完，状态仍然有效。
void pyl_vm_state_destroy(VM &vm) {
    ExtStateNode *n = (ExtStateNode *)vm.ext_states;
    vm.ext_states = nullptr;
    while (n) {
        ExtStateNode *next = n->next;
        if (n->free_fn)
            n->free_fn(n->state);
        free(n);
        n = next;
    }
}

// ABI v5：插件对象 __call__ 钩子分发。与 ext_trampoline 同型——设置 ext 帧上下文供
// api->arg/nargs/kwarg 读取；钩子内抛错（异常）经本地落点恢复上下文后重抛。
Value pyl_ext_plugin_call(VM &vm, PluginObj *po, uint32_t args_base, int nargs, Handle<Dict> kw) {
    CallDepthGuard call_depth_guard(vm, "pyl_ext_plugin_call");
    ReentryGuard reentry_guard(vm, "pyl_ext_plugin_call");
    const pyl_obj_hooks *hk = po->hooks;
    uint32_t volatile save_base = vm.ext_args_base;
    int32_t volatile save_n = vm.ext_nargs;
    Value save_kw_v = vm.ext_kw ? v_ptrv(vm.ext_kw) : VAL_NONE;
    Root<Value> lp_skw(RootLocalTag{}, vm, save_kw_v);
    Value save_self_v = vm.ext_self ? v_ptrv(vm.ext_self) : VAL_NONE;
    Root<Value> lp_sself(RootLocalTag{}, vm, save_self_v);
    vm.ext_args_base = args_base;
    vm.ext_nargs = nargs;
    Dict *kwp = kw ? (Dict *)v_ptr(kw.value()) : nullptr;
    vm.ext_kw = kwp;
    vm.ext_self = po;
    Coroutine *volatile co0 = vm.co;
    Frame *volatile ci0 = vm.co->ci;
    uint32_t volatile top0 = vm.co->vs.top;
    uint32_t volatile entry_roots_n = vm.co->roots_n;
    uint32_t volatile save_abi_floor = vm.abi_temp_floor;
    uint32_t abi_base = abi_frame_mark(vm);
    uint32_t volatile pause_d0 = vm.pause_n;
    uint32_t volatile addr_root_n0 = pyl_addr_root_depth(vm);
    vm.abi_temp_floor = abi_base;
    Value r = VAL_NONE;
    try {
        pyl_value rh = hk->call(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, args_base, nargs, (pyl_kw *)kwp, po->self);
        if (vm.err_pending)
            throw PylThrown{};
        r = hval(vm, rh);
        // H-13：陈旧句柄在 hval 中只登记 pending——必须转抛，不能以 None 成功返回。
        if (vm.err_pending)
            throw PylThrown{};
    } catch (const PylThrown &) {
        pyl_land_recover(vm, co0, ci0, top0, entry_roots_n, pause_d0, addr_root_n0);
        abi_frame_release(vm, abi_base);
        vm.abi_temp_floor = save_abi_floor;
        vm.ext_self = v_is_ptr(save_self_v) ? (PluginObj *)v_ptr(save_self_v) : nullptr;
        vm.ext_args_base = save_base;
        vm.ext_nargs = save_n;
        vm.ext_kw = v_is_ptr(save_kw_v) ? (Dict *)v_ptr(save_kw_v) : nullptr;
        throw;
    } catch (...) {
        pyl_land_recover(vm, co0, ci0, top0, entry_roots_n, pause_d0, addr_root_n0);
        abi_frame_release(vm, abi_base);
        vm.abi_temp_floor = save_abi_floor;
        vm.ext_self = v_is_ptr(save_self_v) ? (PluginObj *)v_ptr(save_self_v) : nullptr;
        vm.ext_args_base = save_base;
        vm.ext_nargs = save_n;
        vm.ext_kw = v_is_ptr(save_kw_v) ? (Dict *)v_ptr(save_kw_v) : nullptr;
        if (!vm.err_pending && v_is_ptr(vm.mem_err))
            pyl_set_pending_error(vm, vm.mem_err);
        throw PylThrown{};
    }
    abi_frame_release(vm, abi_base);
    vm.abi_temp_floor = save_abi_floor;
    vm.ext_self = v_is_ptr(save_self_v) ? (PluginObj *)v_ptr(save_self_v) : nullptr;
    vm.ext_args_base = save_base;
    vm.ext_nargs = save_n;
    vm.ext_kw = v_is_ptr(save_kw_v) ? (Dict *)v_ptr(save_kw_v) : nullptr;
    return r;
}


} // namespace pyl

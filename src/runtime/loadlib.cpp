// loadlib.cpp — 二进制扩展库（.pil）：loadlib 内建 + pyl_ApiV1 实现 + T_PLUGIN对象构造 + 插件入口包装。
#include "../pyl.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace pyl {

// 测试接缝（tests/test_all.cpp 的 white-box 用例）：让下一次匹配 type_name 的 new_object
// 在“self/hooks 已挂、句柄尚未交付”的窗口失败（模拟 OOM），用于回归失败后 GC 不得再跑
// 插件 free 钩子。传 nullptr 关闭；命中一次后自动复位。
static const char *g_test_newobj_fail_type = nullptr;
void pyl_test_new_object_fail_next(const char *type_name) { g_test_newobj_fail_type = type_name; }

namespace {

// 插件函数盒：所有权归所属 Native（GC 回收时经 user_free 释放）
struct ExtFn {
    void *fn;
    void *user;
};

// per-VM 插件私有状态节点（malloc；vm_destroy 统一释放）
struct ExtStateNode {
    const void *key;
    void *state;
    void (*free_fn)(void *);
    ExtStateNode *next;
};

inline VM &as_vm(pyl_vm *v) { return *(VM *)(void *)v; }
static inline Value hval(VM &vm, pyl_value h);
static inline pyl_value hret(VM &vm, Value v);

// H-12：ABI 槽调用脚本期间的 ext_self 保存/恢复（异常展开也恢复）。
struct ExtSelfGuard {
    VM &vm;
    Value save_v;
    Root<Value> pin;
    explicit ExtSelfGuard(VM &v)
        : vm(v), save_v(v.ext_self ? v_ptrv(v.ext_self) : VAL_NONE), pin(RootLocalTag{}, v, save_v) {}
    ~ExtSelfGuard() { vm.ext_self = v_is_ptr(pin.get()) ? (PluginObj *)v_ptr(pin.get()) : nullptr; }
    ExtSelfGuard(const ExtSelfGuard &) = delete;
    ExtSelfGuard &operator=(const ExtSelfGuard &) = delete;
};

// ---- trampoline：T_NATIVE.fn 壳 → 插件 pyl_cfun_t ----
Value ext_trampoline(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    // P0：插件回调桥入口深度守卫（在保存/改写 ext_* 帧上下文之前检查；异常时无半改状态）。
    CallDepthGuard call_depth_guard(vm, "ext_trampoline");
    ReentryGuard reentry_guard(vm, "ext_trampoline");
    Native *n = (Native *)v_ptr(vm.co->vs.slots[args_base - 1]); // 被调槽（调用约定）
    ExtFn *e = (ExtFn *)n->user;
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
    if (v_is_ptr(n->owner) && v_ptr(n->owner)->tt == T_PLUGIN)
        vm.ext_self = (PluginObj *)v_ptr(n->owner);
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
        pyl_value rh =
            ((pyl_cfun_t)e->fn)(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, args_base, nargs, (pyl_kw *)kwp, e->user);
        // 边界 B：C 帧已正常返回；若 C 侧只挂起而未抛，这里重抛。
        if (vm.err_pending)
            throw PylThrown{};
        r = hval(vm, rh);
        // H-13：返回句柄陈旧时 hval 只登记 pending 并给 None——不得当作成功值返回，转抛到本层 catch。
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
        throw; // 交给 execute/pcall 的 catch；C 栈帧已完成正常返回
    } catch (...) {
        // 非 PylThrown（坏新/自定义异常）：同一收口后转成脚本可见的 PylThrown，不让异常
        // 继续穿越外层 C 帧；C 侧清理已被栈展开跳过，至少保证 VM/ABI 帧状态一致。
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

static void extfn_free(void *p) { free(p); }

// 插件入口/函数 → 可调用 Native（ExtFn 盒随 Native 回收；name 仅诊断显示）
Native *make_ext_native(VM &vm, void *fn, void *user, const char *name) {
    ExtFn *e = (ExtFn *)malloc(sizeof(ExtFn));
    if (!e)
        pyl_error(vm, EXC_RUNTIME, "loadlib: out of memory");
    RawBufOwner eowner; // 下方 gc_alloc/pyl_str_c 可 OOM 长跳：盒须有属主
    eowner.p = (char *)e;
    e->fn = fn;
    e->user = user;
    // 先清字段（gc_alloc 不清零）；到挂根之间只有分配——不是 GC 点，无需挂根
    Native *n = (Native *)gc_alloc(vm, T_NATIVE, sizeof(Native));
    n->name = nullptr;
    n->owner = VAL_NONE;
    n->name = pyl_str_c(vm, name ? name : "extfn");
    gc_barrier(vm, (GCObject *)n, v_ptrv(n->name));
    n->fn = ext_trampoline;
    n->user = e;
    n->user_free = extfn_free;
    eowner.p = nullptr; // 所有权移交 Native（GC 回收时经 user_free 释放）
    return n;
}

// ---- 保护式执行底座：轻量 thunk(a[0..n]) 经 pyl_pcall_native ----
// 旧版每次经缓存 Native + pyl_pcall/precall 帧；现直接走原生落点，参数挂 RootScope 根槽。
using ProtFn = Value (*)(VM &, const Value *);
static Value t_truth(VM &vm, const Value *a) { return pyl_truthy(vm, a[0]) ? VAL_TRUE : VAL_FALSE; }
static Value t_len(VM &vm, const Value *a) { return pyl_int(vm, (int64_t)pyl_len(vm, a[0])); }
static Value t_getattr(VM &vm, const Value *a) { return pyl_getattr(vm, a[0], (Str *)v_ptr(a[1])); }
static Value t_getitem(VM &vm, const Value *a) { return pyl_getitem(vm, a[0], a[1]); }
static Value t_setattr(VM &vm, const Value *a) {
    pyl_setattr(vm, a[0], (Str *)v_ptr(a[1]), a[2]);
    return VAL_NONE;
}
static Value t_setitem(VM &vm, const Value *a) {
    pyl_setitem(vm, a[0], a[1], a[2]);
    return VAL_NONE;
}
// v5 迭代：t_iternext 以 VAL_UNDEF 表示耗尽（脚本值不可能是该哨兵）
static Value t_getiter(VM &vm, const Value *a) { return pyl_getiter(vm, a[0]); }
static Value t_iternext(VM &vm, const Value *a) {
    Value out;
    if (!pyl_iternext(vm, a[0], &out))
        return VAL_UNDEF;
    return out;
}
struct ProtCallCtx {
    ProtFn fn;
    Value a[3];
    int n;
    Value out;
};
static void prot_call_adapter(VM &vm, void *ud) {
    ProtCallCtx *c = (ProtCallCtx *)ud;
    RootScope rs(vm);
    RootScope::Slot slots[3] = {};
    for (int i = 0; i < c->n; i++)
        slots[i] = rs.slot(c->a[i]);
    Value av[3];
    for (int i = 0; i < c->n; i++)
        av[i] = rs.get(slots[i]);
    c->out = c->fn(vm, av);
}

// 保护执行 thunk(a[0..n])：rc=0 out=结果
static void abi_oom_pending(VM &vm); // 定义在构造段；prot_call 需要 ABI 边界收口
static pyl_value prot_call(VM &vm, ProtFn thunk, const Value *a, int n, int *rc) {
    *rc = 1;
    try {
        if (n < 0 || n > 3)
            return pyl_make_exc(vm, EXC_RUNTIME, "ext api: too many protected-call arguments");
        ProtCallCtx pc;
        pc.fn = thunk;
        pc.n = n;
        pc.out = VAL_NONE;
        for (int i = 0; i < n; i++)
            pc.a[i] = a[i];
        Value out = VAL_NONE;
        ExtSelfGuard esg(vm); // 保护调用只是探测失败/重入：不得废掉外层插件帧的 self
        try {
            *rc = pyl_pcall_native(vm, prot_call_adapter, &pc, &out);
        } catch (...) {
            abi_oom_pending(vm);
            *rc = 1;
            out = VAL_NONE;
        }
        return *rc ? out : pc.out;
    } catch (...) {
        // 错误对象构造异常也不得穿过 C ABI 边界（H-07）。
        abi_oom_pending(vm);
        *rc = 1;
        return vm.err_pending ? vm.err : VAL_NONE; // 内部契约返回原始 Value（由调用方 api_ret）
    }
}

// ================= pyl_ApiV1 实现 =================

// 句柄解码：ABI 入口统一走这里；立即数原样返回。陈旧句柄不在 C 帧内抛，
// 只登记 pending 并返回 VAL_NONE（内部 abi_handle_get 仍保持抛错契约）。
static inline Value hval(VM &vm, pyl_value h) {
    try {
        return abi_handle_get(vm, h);
    } catch (...) {
        if (!vm.err_pending && v_is_ptr(vm.mem_err))
            pyl_set_pending_error(vm, vm.mem_err);
        return VAL_NONE;
    }
}
// 句柄返回：对象值分配当前帧临时句柄；立即数直传。
static inline pyl_value hret(VM &vm, Value v) {
    try {
        return abi_handle_temp(vm, v);
    } catch (...) { // 句柄表扩容 OOM：ABI 槽不抛，登记 pending 后返回哨兵
        if (!vm.err_pending && v_is_ptr(vm.mem_err))
            pyl_set_pending_error(vm, vm.mem_err);
        return PYL_UNDEF;
    }
}
static const char *x_str_data(pyl_vm *, pyl_value, size_t *);
static const void *x_bytes_data(pyl_vm *, pyl_value, size_t *);

// C ABI 槽边界：槽内可能调用会执行用户代码/抛 PylThrown 的内核原语（dict_get_str 的
// generic 键哈希、dict_set、pyl_call、getiter/iternext 等）。建立 pyl_land_recover
// 落点，异常收口 VM 帧/根水位后再登记 pending，不得把半损坏状态留给后续槽调用（审计-16 C6）。
struct AbiSlotGuard {
    VM &vm;
    Coroutine *co0;
    Frame *ci0;
    uint32_t top0, roots0, pause0, localpin0, mon_cb0;
    bool active = true;
    explicit AbiSlotGuard(VM &v)
        : vm(v), co0(v.co), ci0(v.co->ci), top0(v.co->vs.top), roots0(v.co->roots_n), pause0(v.pause_n),
          localpin0(pyl_addr_root_depth(v)), mon_cb0(v.mon ? v.mon->in_cb_mask : 0) {}
    ~AbiSlotGuard() = default;
    AbiSlotGuard(const AbiSlotGuard &) = delete;
    AbiSlotGuard &operator=(const AbiSlotGuard &) = delete;
    void land() noexcept {
        if (!active)
            return;
        if (vm.mon)
            vm.mon->in_cb_mask = mon_cb0;
        pyl_land_recover(vm, co0, ci0, top0, roots0, pause0, localpin0);
        active = false;
    }
};

// —— 实参（仅在本函数/入口调用内有效；实参区在协程栈上有根）
static pyl_value x_arg(pyl_vm *v, int i) {
    VM &vm = as_vm(v);
    if (i < 0 || (uint32_t)i >= (uint32_t)vm.ext_nargs)
        return PYL_UNDEF;
    return hret(vm, vm.co->vs.slots[vm.ext_args_base + (uint32_t)i]);
}
static int x_nargs(pyl_vm *v) { return as_vm(v).ext_nargs; }
static pyl_value x_kwarg(pyl_vm *v, const char *name) {
    VM &vm = as_vm(v);
    if (!vm.ext_kw || !name)
        return PYL_UNDEF;
    AbiSlotGuard guard(vm);
    try {
        Value out;
        if (dict_get_str(vm, ::pyl::root_arg(vm, vm.ext_kw), pyl_str_c(vm, name), &out))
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
static int x_typeof(pyl_vm *v, pyl_value val) {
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
static int x_truth(pyl_vm *v, pyl_value val, int *err) {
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
static pyl_value api_ret(VM &vm, Value v);
static void abi_oom_pending(VM &vm);
static void abi_slot_error(VM &vm, ExcKind kind, const char *msg);
static pyl_value x_new_int(pyl_vm *v, int64_t i) {
    VM &vm = as_vm(v);
    try {
        return api_ret(vm, pyl_int(vm, i));
    } catch (...) {
        abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
static pyl_value x_new_int_u64(pyl_vm *v, uint64_t u) { // v2：u64 全正域（超域升 bigint）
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
static uint64_t x_as_int_u64(pyl_vm *v, pyl_value val, int *ok) { // v2：u64 正域读回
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
static pyl_value x_new_float(double d) { return v_dblv(d); } // 无分配（NaN 归一化）
// ABI v8：对象返回值一律生成当前 native/插件帧的临时句柄；立即数直传。
static pyl_value api_ret(VM &vm, Value v) { return hret(vm, v); }

// ABI 槽边界：任何 PylThrown/foreign 异常都不得穿出 C 帧；登记 pending 后返回哨兵。
static void abi_oom_pending(VM &vm) {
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
static void abi_slot_error(VM &vm, ExcKind kind, const char *msg) {
    try {
        pyl_set_pending_error(vm, pyl_make_exc(vm, kind, msg));
    } catch (...) {
        abi_oom_pending(vm);
    }
}

static pyl_value x_new_str(pyl_vm *v, const char *s, size_t n) {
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
static pyl_value x_new_bytes(pyl_vm *v, const void *p, size_t n) {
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
static pyl_value x_new_list(pyl_vm *v) {
    VM &vm = as_vm(v);
    try {
        return api_ret(vm, v_ptrv(pyl_new_list(vm)));
    } catch (...) {
        abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
static pyl_value x_new_dict(pyl_vm *v) {
    VM &vm = as_vm(v);
    try {
        return api_ret(vm, v_ptrv(pyl_new_dict(vm)));
    } catch (...) {
        abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
static pyl_value x_new_module(pyl_vm *v, const char *name) {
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
        dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__name__"), v_ptrv(m->name));
        return api_ret(vm, v_ptrv(m));
    } catch (...) {
        abi_oom_pending(vm);
        return PYL_UNDEF;
    }
}
static pyl_value x_new_function(pyl_vm *v, pyl_cfun_t fn, void *user) {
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

namespace {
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
} // namespace

static pyl_value x_new_object(pyl_vm *v, const pyl_obj_hooks *hooks, void *self) {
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
static pyl_value x_new_tuple(pyl_vm *v, const pyl_value *items, uint32_t n) {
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
static pyl_value x_new_set(pyl_vm *v, const pyl_value *items, uint32_t n, int frozen) {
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
        if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, module), &mv))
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
    if (!dict_get_str(vm, ::pyl::root_arg(vm, scope), pyl_str_c(vm, cls), &c))
        return false;
    if (!v_is_ptr(c) || v_ptr(c)->tt != T_TYPE)
        return false;
    *out = c;
    return true;
}
static pyl_value x_new_exception(pyl_vm *v, const char *module, const char *cls, const char *msg, int *err) {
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
static void x_barrier(pyl_vm *v, pyl_value val) {
    VM &vm = as_vm(v);
    Value x = hval(vm, val);
    if (vm.err_pending)
        return; // M36
    gc_barrier_value(vm, x);
}

// v5 迭代协议（保护式）：getiter 不可迭代 → *err=1；iternext 出错 → -1 + *err=1（*out=异常）
static pyl_value x_getiter(pyl_vm *v, pyl_value val, int *err) {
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
static int x_iternext(pyl_vm *v, pyl_value it, pyl_value *out, int *err) {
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
static int x_aio_watch(pyl_vm *v, void *owner, intptr_t fd, uint32_t mask, int64_t token, uint32_t flags) {
    VM &vm = as_vm(v);
    try {
        return pyl_aio_watch(vm, owner, fd, mask, token, flags);
    } catch (...) {
        abi_oom_pending(vm);
        return -1;
    }
}
static int x_aio_watch_cb(pyl_vm *v, void *owner, intptr_t fd, uint32_t mask, int64_t token, uint32_t flags,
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
static int x_aio_unwatch(pyl_vm *v, void *owner, intptr_t fd, uint32_t mask, int64_t token) {
    VM &vm = as_vm(v);
    try {
        return pyl_aio_unwatch(vm, owner, fd, mask, token);
    } catch (...) {
        abi_oom_pending(vm);
        return -1;
    }
}
static void *x_aio_warm(pyl_vm *v) {
    VM &vm = as_vm(v);
    try {
        return pyl_aio_warm(vm);
    } catch (...) {
        abi_oom_pending(vm);
        return nullptr;
    }
}
static int x_aio_wake(void *h) {
    try {
        return pyl_aio_wake(h) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}
static void x_aio_wake_ref(void *h) { pyl_aio_wake_ref(h); }
static void x_aio_wake_unref(void *h) { pyl_aio_wake_unref(h); }
static int x_aio_post(void *h, void *owner, pyl_cfun_t fn, void *user, pyl_value payload, uint32_t flags) {
    try {
        return pyl_aio_post(h, owner, fn, user, payload, flags);
    } catch (...) {
        return 0;
    }
}
static int x_aio_running(pyl_vm *v) { return pyl_aio_running(as_vm(v)); }
// v7：插件长循环显式 safepoint 轮询
static void x_gc_poll(pyl_vm *v) {
    VM &vm = as_vm(v);
    try {
        pyl_gc_poll(vm);
    } catch (...) {
        abi_oom_pending(vm);
    }
}

// ---- v6：通用 8 槽 ----
static pyl_value x_self_value(pyl_vm *v) {
    VM &vm = as_vm(v);
    return vm.ext_self ? hret(vm, v_ptrv(vm.ext_self)) : PYL_NONE;
}
static pyl_value x_find_global(pyl_vm *v, const char *module, const char *name, int *err) {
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
            if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, module), &mv)) {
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
        if (!scope || !dict_get_str(vm, ::pyl::root_arg(vm, scope), pyl_str_c(vm, name), &out)) {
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
static pyl_value x_pcall_kw(pyl_vm *v, pyl_value fn, const pyl_value *args, int n, pyl_value kwdict, int *err) {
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
static pyl_value x_kwargs(pyl_vm *v) {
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
static Value t_repr(VM &vm, const Value *a) { return v_ptrv(pyl_repr(vm, a[0])); }
static pyl_value x_repr_value(pyl_vm *v, pyl_value val, int *err) {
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
static int x_isinstance(pyl_vm *v, pyl_value val, pyl_value cls, int *err) {
    VM &vm = as_vm(v);
    if (err)
        *err = 0;
    try {
        Value fn;
        if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "isinstance"), &fn)) {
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
static int x_plugin_self(pyl_vm *v, pyl_value val, const pyl_obj_hooks *hooks, void **out) {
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
static const char *x_type_name(pyl_vm *v, pyl_value val) {
    VM &vm = as_vm(v);
    Value x = hval(vm, val);
    if (vm.err_pending)
        return "None"; // M36
    return pyl_type_name(vm, x);
}
static pyl_value x_handle_retain(pyl_vm *v, pyl_value h) {
    try {
        return abi_handle_retain(as_vm(v), h);
    } catch (...) {
        abi_oom_pending(as_vm(v));
        return PYL_UNDEF;
    }
}
static int x_handle_retain_slot(pyl_vm *v, pyl_value *slot) {
    try {
        return abi_handle_retain_slot(as_vm(v), slot);
    } catch (...) {
        abi_oom_pending(as_vm(v));
        return -1;
    }
}
static void x_handle_release(pyl_vm *v, pyl_value h) { abi_handle_release(as_vm(v), h); }
static int x_handle_same(pyl_vm *v, pyl_value a, pyl_value b) {
    try {
        return abi_handle_same(as_vm(v), a, b);
    } catch (...) {
        abi_oom_pending(as_vm(v));
        return 0;
    }
}
static uint64_t x_handle_identity(pyl_vm *v, pyl_value h) {
    try {
        return abi_handle_identity(as_vm(v), h);
    } catch (...) {
        abi_oom_pending(as_vm(v));
        return 0;
    }
}
static size_t x_str_copy(pyl_vm *v, pyl_value val, char *dst, size_t cap) {
    size_t n = 0;
    const char *p = x_str_data(v, val, &n);
    if (!p)
        return 0;
    if (dst && cap)
        memcpy(dst, p, n < cap ? n : cap);
    return n;
}
static size_t x_bytes_copy(pyl_vm *v, pyl_value val, void *dst, size_t cap) {
    size_t n = 0;
    const void *p = x_bytes_data(v, val, &n);
    if (!p)
        return 0;
    if (dst && cap)
        memcpy(dst, p, n < cap ? n : cap);
    return n;
}

// —— 写侧（类型违约登记 pending 并返回错误码——ABI 槽不得抛）
static int x_list_push(pyl_vm *v, pyl_value l, pyl_value val) {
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
static int x_dict_set(pyl_vm *v, pyl_value d, pyl_value k, pyl_value val) {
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
static int x_module_set(pyl_vm *v, pyl_value m, const char *name, pyl_value val) {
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
        dict_set_str(vm, ::pyl::root_arg(vm, ((Module *)v_ptr(pmv.get()))->globals), pyl_str_c(vm, name), pvv.get());
    } catch (...) {
        guard.land();
        if (!vm.err_pending)
            abi_oom_pending(vm);
        return -1;
    }
    return 0;
}
static int x_setattr(pyl_vm *v, pyl_value obj, const char *name, pyl_value val, int *err) {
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
static int x_setitem(pyl_vm *v, pyl_value obj, pyl_value key, pyl_value val, int *err) {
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
static const char *x_str_data(pyl_vm *v, pyl_value val, size_t *n) {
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
static const void *x_bytes_data(pyl_vm *v, pyl_value val, size_t *n) {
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
static int64_t x_as_int(pyl_vm *v, pyl_value val, int *ok) {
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
static double x_as_float(pyl_vm *v, pyl_value val, int *ok) {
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
static int64_t x_len(pyl_vm *v, pyl_value val, int *err) {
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
static int64_t x_byte_len(pyl_vm *v, pyl_value val, int *err) {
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
static pyl_value x_getattr(pyl_vm *v, pyl_value obj, const char *name, int *err) {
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
static pyl_value x_getitem(pyl_vm *v, pyl_value obj, pyl_value key, int *err) {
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
static pyl_value x_pcall(pyl_vm *v, pyl_value fn, const pyl_value *args, int n, int *err) {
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
namespace {
struct PcallNativeCtx {
    int (*fn)(pyl_vm *, void *);
    void *ud;
};
static void x_pcall_native_adapter(VM &vm, void *ud) {
    PcallNativeCtx *c = (PcallNativeCtx *)ud;
    c->fn((pyl_vm *)(void *)&vm, c->ud);
    if (vm.err_pending)
        throw PylThrown{};
}
} // namespace
static int x_pcall_native(pyl_vm *v, int (*fn)(pyl_vm *, void *), void *ud, pyl_value *err) {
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
static pyl_value x_raise(pyl_vm *v, const char *fmt, ...) {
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
static pyl_value x_raise_value(pyl_vm *v, pyl_value exc) {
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
static int x_pending(pyl_vm *v) { return as_vm(v).err_pending ? 1 : 0; }
static pyl_value x_raise_exception(pyl_vm *v, const char *module, const char *cls, const char *msg) {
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
static void *x_vm_state_get(pyl_vm *v, const void *key) {
    if (!v || !key)
        return nullptr;
    for (ExtStateNode *n = (ExtStateNode *)as_vm(v).ext_states; n; n = n->next)
        if (n->key == key)
            return n->state;
    return nullptr;
}
static int x_vm_state_set(pyl_vm *v, const void *key, void *state, void (*free_fn)(void *)) {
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

} // namespace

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

// ---- ABI v8 钩子桥 ----
namespace {
struct HookFrame {
    ReentryGuard reentry_guard;
    VM &vm;
    Value save_self_v;
    Root<Value> pin_self;
    uint32_t base;
    uint32_t save_floor;
    bool active;
    HookFrame(VM &v, PluginObj *po)
        : reentry_guard(v, "ext_hook"), vm(v), save_self_v(v.ext_self ? v_ptrv(v.ext_self) : VAL_NONE),
          pin_self(RootLocalTag{}, v, save_self_v), base(abi_frame_mark(v)), save_floor(v.abi_temp_floor),
          active(true) {
        v.ext_self = po;
        v.abi_temp_floor = base;
    }
    void finish() {
        if (!active)
            return;
        active = false;
        abi_frame_release(vm, base);
        vm.abi_temp_floor = save_floor;
        vm.ext_self = v_is_ptr(save_self_v) ? (PluginObj *)v_ptr(save_self_v) : nullptr;
    }
    ~HookFrame() { finish(); }
    HookFrame(const HookFrame &) = delete;
    HookFrame &operator=(const HookFrame &) = delete;
};
} // namespace

Value pyl_ext_hook_getattr(VM &vm, PluginObj *po, Str *name, int *err) {
    const pyl_obj_hooks *hk = po->hooks;
    HookFrame hf(vm, po);
    pyl_value rh = hk->getattr(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, name->data, err);
    if (vm.err_pending)
        throw PylThrown{}; // 错误码版 raise：C 帧已正常返回
    return abi_handle_get(vm, rh);
}
int pyl_ext_hook_setattr(VM &vm, PluginObj *po, Str *name, Value v) {
    const pyl_obj_hooks *hk = po->hooks;
    HookFrame hf(vm, po);
    int rc = hk->setattr(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, name->data, abi_handle_temp(vm, v));
    if (vm.err_pending)
        throw PylThrown{}; // 错误码版 raise：C 帧已正常返回
    return rc;
}
Value pyl_ext_hook_getitem(VM &vm, PluginObj *po, Value key, int *err) {
    const pyl_obj_hooks *hk = po->hooks;
    HookFrame hf(vm, po);
    pyl_value rh = hk->getitem(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, abi_handle_temp(vm, key), err);
    if (vm.err_pending)
        throw PylThrown{}; // 错误码版 raise：C 帧已正常返回
    return abi_handle_get(vm, rh);
}
int pyl_ext_hook_contains(VM &vm, PluginObj *po, Value item, int *err) {
    const pyl_obj_hooks *hk = po->hooks;
    HookFrame hf(vm, po);
    int rc = hk->contains(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, abi_handle_temp(vm, item), err);
    if (vm.err_pending)
        throw PylThrown{}; // 错误码版 raise：C 帧已正常返回
    return rc;
}
int pyl_ext_hook_iter(VM &vm, PluginObj *po, Value *out) {
    const pyl_obj_hooks *hk = po->hooks;
    HookFrame hf(vm, po);
    pyl_value rh = PYL_UNDEF;
    int rc = hk->iter(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, &rh);
    if (vm.err_pending)
        throw PylThrown{}; // 错误码版 raise：C 帧已正常返回
    if (rc)
        *out = abi_handle_get(vm, rh);
    return rc;
}
int pyl_ext_hook_next(VM &vm, PluginObj *po, Value *out) {
    const pyl_obj_hooks *hk = po->hooks;
    HookFrame hf(vm, po);
    pyl_value rh = PYL_NONE;
    int rc = hk->next(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, &rh);
    if (vm.err_pending)
        throw PylThrown{}; // 错误码版 raise：C 帧已正常返回
    if (rc)
        *out = abi_handle_get(vm, rh);
    return rc;
}
int64_t pyl_ext_hook_len(VM &vm, PluginObj *po, int *err) {
    const pyl_obj_hooks *hk = po->hooks;
    HookFrame hf(vm, po);
    int64_t n = hk->len(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, err);
    if (vm.err_pending)
        throw PylThrown{}; // 错误码版 raise：C 帧已正常返回
    return n;
}
    Value pyl_ext_hook_repr(VM &vm, PluginObj *po, int *err) {
    const pyl_obj_hooks *hk = po->hooks;
    HookFrame hf(vm, po);
    pyl_value rh = hk->repr(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, err);
    if (vm.err_pending)
        throw PylThrown{}; // 错误码版 raise：C 帧已正常返回
    return abi_handle_get(vm, rh);
}

int pyl_ext_hook_setitem(VM &vm, PluginObj *po, Value key, Value val) {
    const pyl_obj_hooks *hk = po->hooks;
    Root<Value> pk(vm, key), pv(vm, val);
    HookFrame hf(vm, po);
    pyl_value kh = abi_handle_temp(vm, pk.get());
    pyl_value vh = abi_handle_temp(vm, pv.get());
    int rc = hk->setitem(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, kh, vh);
    if (vm.err_pending)
        throw PylThrown{};
    return rc;
}

int pyl_ext_hook_delitem(VM &vm, PluginObj *po, Value key) {
    const pyl_obj_hooks *hk = po->hooks;
    Root<Value> pk(vm, key);
    HookFrame hf(vm, po);
    pyl_value kh = abi_handle_temp(vm, pk.get());
    int rc = hk->delitem(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, kh);
    if (vm.err_pending)
        throw PylThrown{};
    return rc;
}

int pyl_ext_hook_delattr(VM &vm, PluginObj *po, Str *name) {
    const pyl_obj_hooks *hk = po->hooks;
    HookFrame hf(vm, po);
    int rc = hk->delattr(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, name ? name->data : "");
    if (vm.err_pending)
        throw PylThrown{};
    return rc;
}

Value pyl_ext_hook_str(VM &vm, PluginObj *po, int *err) {
    const pyl_obj_hooks *hk = po->hooks;
    HookFrame hf(vm, po);
    pyl_value sh = hk->str(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, err);
    if (vm.err_pending)
        throw PylThrown{};
    return abi_handle_get(vm, sh);
}

int pyl_ext_hook_bool(VM &vm, PluginObj *po, int *err) {
    const pyl_obj_hooks *hk = po->hooks;
    HookFrame hf(vm, po);
    int b = hk->bool_val(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, err);
    if (vm.err_pending)
        throw PylThrown{};
    return b;
}

int pyl_ext_hook_equal(VM &vm, PluginObj *po, Value other, int *err) {
    const pyl_obj_hooks *hk = po->hooks;
    Root<Value> po2(vm, other);
    HookFrame hf(vm, po);
    pyl_value oh = abi_handle_temp(vm, po2.get());
    int rc = hk->equal(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, oh, err);
    if (vm.err_pending)
        throw PylThrown{};
    return rc;
}

uint64_t pyl_ext_hook_hash(VM &vm, PluginObj *po, int *err) {
    const pyl_obj_hooks *hk = po->hooks;
    HookFrame hf(vm, po);
    uint64_t h = hk->hash(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, err);
    if (vm.err_pending)
        throw PylThrown{};
    return h;
}

int pyl_ext_hook_buffer(VM &vm, PluginObj *po, pyl_buffer_info *out) {
    const pyl_obj_hooks *hk = po->hooks;
    if (!out)
        return 0;
    memset(out, 0, sizeof(*out));
    HookFrame hf(vm, po);
    int ok = hk->buffer(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, out);
    if (vm.err_pending)
        throw PylThrown{};
    if (ok) {
        if (out->kind == 0)
            out->kind = PYL_BUF_PLUGIN;
        if (out->itemsize == 0)
            out->itemsize = 1;
    }
    return ok;
}

static Value plugin_enter_trampoline(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs != 0 || (kw && kw->elive))
        pyl_error(vm, EXC_TYPE, "__enter__() takes no arguments");
    Native *self_n = (Native *)v_ptr(vm.co->vs.slots[args_base - 1]);
    if (!v_is_ptr(self_n->owner) || v_ptr(self_n->owner)->tt != T_PLUGIN)
        pyl_error(vm, EXC_RUNTIME, "__enter__: invalid plugin owner");
    PluginObj *po = (PluginObj *)v_ptr(self_n->owner);
    const pyl_obj_hooks *hk = po->hooks;
    if (!hk || !PYL_OBJ_HAS(hk, enter) || !hk->enter)
        pyl_error(vm, EXC_ATTRIBUTE, "__enter__");
    int err = 0;
    HookFrame hf(vm, po);
    pyl_value rh = hk->enter(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, &err);
    if (vm.err_pending)
        throw PylThrown{};
    if (err)
        pyl_error(vm, EXC_RUNTIME, "__enter__ failed");
    return abi_handle_get(vm, rh);
}

static Value plugin_exit_trampoline(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs != 3 || (kw && kw->elive))
        pyl_error(vm, EXC_TYPE, "__exit__() takes 3 arguments");
    Native *self_n = (Native *)v_ptr(vm.co->vs.slots[args_base - 1]);
    if (!v_is_ptr(self_n->owner) || v_ptr(self_n->owner)->tt != T_PLUGIN)
        pyl_error(vm, EXC_RUNTIME, "__exit__: invalid plugin owner");
    PluginObj *po = (PluginObj *)v_ptr(self_n->owner);
    const pyl_obj_hooks *hk = po->hooks;
    if (!hk || !PYL_OBJ_HAS(hk, exit) || !hk->exit)
        pyl_error(vm, EXC_ATTRIBUTE, "__exit__");
    Value et = vm.co->vs.slots[args_base];
    Value ev = vm.co->vs.slots[args_base + 1];
    Value eb = vm.co->vs.slots[args_base + 2];
    int err = 0;
    HookFrame hf(vm, po);
    pyl_value ht = abi_handle_temp(vm, et);
    pyl_value hv = abi_handle_temp(vm, ev);
    pyl_value hb = abi_handle_temp(vm, eb);
    int rc = hk->exit(&pyl_ext_api_v1, (pyl_vm *)(void *)&vm, po->self, ht, hv, hb, &err);
    if (vm.err_pending)
        throw PylThrown{};
    if (err)
        pyl_error(vm, EXC_RUNTIME, "__exit__ failed");
    return rc ? VAL_TRUE : VAL_FALSE;
}

Value pyl_ext_make_ctx_method(VM &vm, PluginObj *po, bool is_exit) {
    Root<PluginObj> rpo(vm, po);
    Native *n = (Native *)gc_alloc(vm, T_NATIVE, sizeof(Native));
    n->owner = VAL_NONE;
    n->fn = is_exit ? plugin_exit_trampoline : plugin_enter_trampoline;
    Root<Native> rn(vm, n);
    rn->owner = rpo.value();
    gc_barrier(vm, (GCObject *)v_ptr(rn.value()), rn->owner);
    rn->name = pyl_str_c(vm, is_exit ? "__exit__" : "__enter__");
    gc_barrier(vm, (GCObject *)v_ptr(rn.value()), v_ptrv(rn->name));
    return rn.value();
}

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
            hit = dict_get_str(vm, ::pyl::root_arg(vm, pd), pyl_str_c(vm, key), &out);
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
        if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__create_class__"), &cc)) {
            abi_slot_error(vm, EXC_RUNTIME, "__create_class__ missing");
            return PYL_UNDEF;
        }
        Root<Value> pcc(vm, cc);
        Value bv = VAL_NONE;
        if (base == PYL_NONE || base == PYL_UNDEF) {
            if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "Exception"), &bv)) {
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
            dict_set_str(vm, ::pyl::root_arg(vm, pns), pyl_str_c(vm, "__module__"), v_ptrv(pyl_str_c(vm, module)));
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

// ---- loadlib(path, symbol) 内建 ----
// f = loadlib("x.pil", "pyl_module_x") → 可调用（调用执行入口）loadlib("x.pil", "*")                → 仅加载链接，返回
// True（Lua 语义）
static Value n_loadlib(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2 || !(v_is_ptr(vm.co->vs.slots[args_base]) && v_ptr(vm.co->vs.slots[args_base])->tt == T_STR) ||
        !(v_is_ptr(vm.co->vs.slots[args_base + 1]) && v_ptr(vm.co->vs.slots[args_base + 1])->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "loadlib expects (path: str, symbol: str)");
    Str *path = (Str *)v_ptr(vm.co->vs.slots[args_base]);
    Str *sym = (Str *)v_ptr(vm.co->vs.slots[args_base + 1]);
    char errbuf[256];
    void *lib = pyl_dylib_open(path->data, errbuf, (int)sizeof errbuf);
    if (!lib)
        pyl_error(vm, EXC_IMPORT, "loadlib: could not load library '%s': %s", path->data,
                  errbuf[0] ? errbuf : "unknown error");
    if (sym->len == 1 && sym->data[0] == '*') // 仅链接
        return VAL_TRUE;
    void *fn = pyl_dylib_sym(lib, sym->data);
    if (!fn)
        pyl_error(vm, EXC_IMPORT, "loadlib: symbol '%s' not found in library '%s'", sym->data, path->data);
    // ABI 版本探测（版本符号为必需：未导出视为 v1，已不兼容）。
    void *vfn = pyl_dylib_sym(lib, "pyl_abi_version");
    int pv = vfn ? ((int (*)(void))vfn)() : 1;
    if (pv < PYL_ABI_MIN_VERSION || pv > PYL_ABI_VERSION)
        pyl_error(vm, EXC_IMPORT, "loadlib: ABI version mismatch in library '%s' (plugin %d, host %d, min %d)",
                  path->data, pv, PYL_ABI_VERSION, PYL_ABI_MIN_VERSION);
    return v_ptrv(make_ext_native(vm, fn, nullptr, sym->data));
}

// 已解析入口符号 → 可调用 Native（import .pil 分支共用）
Value pyl_ext_wrap_entry(VM &vm, void *fn, void *user, const char *name) {
    return v_ptrv(make_ext_native(vm, fn, user, name));
}

Value native_register_module(VM &vm, const char *modname) {
    // B 级：构造窗挂根 + 先清字段（宿主建模块统一入口）
    Module *m = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
    m->name = nullptr;
    m->globals = nullptr;
    m->name = pyl_str_c(vm, modname);
    if (m->name)
        gc_barrier(vm, (GCObject *)m, v_ptrv(m->name));
    m->globals = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject *)m, v_ptrv(m->globals)); // 清扫期 Module 出生即 OLD、globals 可为幼年
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__name__"), v_ptrv(m->name));
    dict_set_str(vm, ::pyl::root_arg(vm, vm.modules), m->name, v_ptrv(m));
    return v_ptrv(m);
}

void rt_register_loadlib(VM &vm) { pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.builtins), "loadlib", n_loadlib); }

} // namespace pyl

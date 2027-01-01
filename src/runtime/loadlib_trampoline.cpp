// loadlib_trampoline.cpp — .pil 插件 trampoline、保护式调用与 loadlib() 内建
#include "loadlib_internal.h"

namespace pyl {

const char *g_test_newobj_fail_type = nullptr;
void pyl_test_new_object_fail_next(const char *type_name) { g_test_newobj_fail_type = type_name; }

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

void extfn_free(void *p) { free(p); }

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
Value t_truth(VM &vm, const Value *a) { return pyl_truthy(vm, a[0]) ? VAL_TRUE : VAL_FALSE; }
Value t_len(VM &vm, const Value *a) { return pyl_int(vm, (int64_t)pyl_len(vm, a[0])); }
Value t_getattr(VM &vm, const Value *a) { return pyl_getattr(vm, a[0], (Str *)v_ptr(a[1])); }
Value t_getitem(VM &vm, const Value *a) { return pyl_getitem(vm, a[0], a[1]); }
Value t_setattr(VM &vm, const Value *a) {
    pyl_setattr(vm, a[0], (Str *)v_ptr(a[1]), a[2]);
    return VAL_NONE;
}
Value t_setitem(VM &vm, const Value *a) {
    pyl_setitem(vm, a[0], a[1], a[2]);
    return VAL_NONE;
}
// v5 迭代：t_iternext 以 VAL_UNDEF 表示耗尽（脚本值不可能是该哨兵）
Value t_getiter(VM &vm, const Value *a) { return pyl_getiter(vm, a[0]); }
Value t_iternext(VM &vm, const Value *a) {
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
pyl_value prot_call(VM &vm, ProtFn thunk, const Value *a, int n, int *rc) {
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
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__name__"), v_ptrv(m->name));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.modules), m->name, v_ptrv(m));
    return v_ptrv(m);
}

void rt_register_loadlib(VM &vm) { pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.builtins), "loadlib", n_loadlib); }

} // namespace pyl

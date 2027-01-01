// rt_lifecycle.cpp — 基础类型对象、ABI v5 插件类型工厂、builtins 注册与 VM 生命周期

#include "runtime_internal.h"

namespace pyl {

// PYLUA_ALLOC_FAIL_NTH 故障注入
static void *default_alloc(void *ud, void *ptr, size_t osize, size_t nsize) {
    (void)osize;
    if (nsize == 0) {
        free(ptr);
        return nullptr;
    } // 释放不消耗计数
    VM *vm = (VM *)ud;
    if (vm->gc.alloc_fail_hard == 1)
        return nullptr; // 持续失败期：释放照常、分配恒 NULL
    if (vm->gc.alloc_fail_nth > 0 && --vm->gc.alloc_fail_nth == 0) {
        if (vm->gc.alloc_fail_hard == 2) // HARD 已武装：命中即转入持续失败（计数归零停用）
            vm->gc.alloc_fail_hard = 1;
        else
            vm->gc.alloc_fail_nth = -1; // 一次性触发后关闭（重试可成功→测 OOM 自愈路径）
        return nullptr;
    }
    return realloc(ptr, nsize);
}

// ---------------- 基础类型对象 ----
// mro 数组为 Type 块内联分配（GC 遍历只读 [0,nmro)）——容量多留 1 槽给object 根类尾接（vm_create 内统一追加；不重分配）

// 基类子类表登记：b 持 cls 的弱引用——弱引用不保活（__subclasses__
// 不复活死类），建类钩子全部成功后才调用（半成品废类不进表）。
void register_subclass(VM &vm, Type *b, Type *cls) {
    if (!b->subclasses_wrefs) {
        b->subclasses_wrefs = pyl_new_list(vm);
        gc_barrier(vm, (GCObject *)b, v_ptrv(b->subclasses_wrefs));
    }
    WeakRef *w = (WeakRef *)gc_alloc(vm, T_WEAKREF, sizeof(WeakRef));
    w->referent = v_ptrv(cls);
    w->callback = VAL_NONE;
    list_push(vm, b->subclasses_wrefs, v_ptrv(w));
}

static Type *new_prim_type(VM &vm, const char *name, PrimKind kind) {
    // 4 槽 mro 容量：预留 object 根类尾接与 datetime 的原生→脚本 date 基类绑定（[self, date, object]）
    Type *t = (Type *)gc_alloc(vm, T_TYPE, sizeof(Type) + 4 * sizeof(Type *));
    // 先清字段：gc_alloc 不清零且对象已链入 objects——半建对象被回收扫到时不读垃圾字段（trav 判空化为第二道防线）
    type_attr_cache_init(t);
    t->name = nullptr;
    t->dict = nullptr;
    t->nmro = 0;
    t->meta = nullptr;
    t->bases = nullptr;
    t->nbases = 0;
    t->qualname = nullptr;
    t->subclasses_wrefs = nullptr;
    t->name = pyl_str_c(vm, name);
    t->dict = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject *)t, v_ptrv(t->dict)); // 年轻非搬 Type → young dict：精确记忆集必需
    t->prim_kind = (uint8_t)kind;
    t->tp_flags = 0;
    t->vm_flags = 0;
    t->mro_stamp = 0;
    t->mro_epoch = 0;
    t->hook_epoch = 0;
    t->payload_kind = 0xFF;
    t->mro = (Type **)((char *)t + sizeof(Type));
    t->mro[0] = t;
    t->nmro = 1;
    return t;
}

static Type *new_prim_type_with_base(VM &vm, const char *name, PrimKind kind, Type *base) {
    Type *t = (Type *)gc_alloc(vm, T_TYPE, sizeof(Type) + 3 * sizeof(Type *));
    // 先清字段：现仅 vm_create（freeze 窗）调用，防御未来调用点（new_prim_type 同型；trav 判空化的构造点对偶）
    type_attr_cache_init(t);
    t->name = nullptr;
    t->dict = nullptr;
    t->nmro = 0;
    t->meta = nullptr;
    t->bases = nullptr;
    t->nbases = 0;
    t->qualname = nullptr;
    t->subclasses_wrefs = nullptr;
    t->name = pyl_str_c(vm, name);
    t->dict = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject *)t, v_ptrv(t->dict)); // 年轻非搬 Type → young dict：精确记忆集必需
    t->prim_kind = (uint8_t)kind;
    t->tp_flags = 0;
    t->vm_flags = 0;
    t->mro_stamp = 0;
    t->mro_epoch = 0;
    t->hook_epoch = 0;
    t->payload_kind = 0xFF;
    t->mro = (Type **)((char *)t + sizeof(Type));
    t->mro[0] = t;
    t->mro[1] = base;
    t->nmro = 2;
    register_subclass(vm, base, t); // freeze 窗内分配（无回收）
    return t;
}

// ---------------- ABI v5：插件类型工厂 ----------------
// 每个 (VM, hooks) 懒建一个 Type 并缓存于 per-VM 链（GC 根）。身份语义：
//   type(obj) is type(other_same_hooks_obj)；class Sub(PluginType) 可建；
//   Sub() 产生普通 T_INSTANCE（payload_kind=0xFF，不代理原生句柄）；
//   直接实例化 PluginType() 由 prim_type_call PK_PLUGIN 报 TypeError。
Type *pyl_plugin_type(VM &vm, const pyl_obj_hooks *hooks) {
    for (PluginTypeNode *n = vm.plugin_types; n; n = n->next)
        if (n->hooks == hooks)
            return n->type;
    const char *tn = (hooks && hooks->type_name && *hooks->type_name) ? hooks->type_name : "plugin";
    const char *dot = nullptr;
    for (const char *p = tn; *p; p++)
        if (*p == '.')
            dot = p;
    const char *clsname = tn;
    Str *modstr = nullptr;
    if (dot) {
        uint32_t mn = (uint32_t)(dot - tn);
        if (mn)
            modstr = pyl_str_new(vm, tn, mn, true);
        clsname = dot + 1;
    }
    if (!*clsname)
        clsname = "plugin";
    Type *t = (Type *)gc_alloc(vm, T_TYPE, sizeof(Type) + 3 * sizeof(Type *));
    // 先清字段（gc_alloc 不清零；已链入 objects——半建对象被扫到时不读垃圾）
    type_attr_cache_init(t);
    t->name = nullptr;
    t->dict = nullptr;
    t->mro = nullptr;
    t->nmro = 0;
    t->meta = nullptr;
    t->bases = nullptr;
    t->nbases = 0;
    t->qualname = nullptr;
    t->subclasses_wrefs = nullptr;
    t->name = pyl_str_c(vm, clsname);
    t->qualname = t->name;
    t->dict = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject *)t, v_ptrv(t->name)); // GCS_SWEEP 期 T_TYPE 以 OLD 出生：name 可为幼年 Str
    gc_barrier(vm, (GCObject *)t, v_ptrv(t->dict)); // GCS_SWEEP 期 T_TYPE 以 OLD 出生：漏屏障则 OLD→幼年边不入记忆集
    t->prim_kind = (uint8_t)PK_PLUGIN;
    t->payload_kind = 0xFF;
    // 与 PK_PLUGIN 表位对齐，另置 BASETYPE/HEAPTYPE：允许 class Sub(PluginType) 与类属性写入。
    // 位值与 CPython 扩展类型一致（22400 = HAVE_GC|READY|BASETYPE|HEAPTYPE|IMMUTABLETYPE|
    // DISALLOW_INSTANTIATION）；静态内置位(1<<1)不适用于动态堆类型。
    t->tp_flags = (20738u & ~2u) | (1u << 7) | TFC_BASETYPE | TFC_HEAPTYPE;
    t->vm_flags = 0;
    t->mro_stamp = 0;
    t->mro_epoch = 0;
    t->hook_epoch = 0;
    t->mro = (Type **)((char *)t + sizeof(Type));
    t->mro[0] = t;
    t->nmro = 1;
    if (vm.object_type) {
        t->mro[1] = vm.object_type;
        t->nmro = 2;
    }
    // 直接基类数组（__bases__）内联在 mro 容量之后：object 存在时恒 (object,)
    t->bases = t->mro + 2;
    t->nbases = 0;
    if (vm.object_type) {
        t->bases[0] = vm.object_type;
        t->nbases = 1;
    }
    t->meta = vm.prim_types[PK_TYPE];
    dict_set_str_internal(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "__module__"),
                 v_ptrv(modstr ? modstr : pyl_str_c(vm, "builtins")));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "__qualname__"), v_ptrv(t->name));
    // 缓存节点最后分配：此前若 OOM 长跳，Type 由 GC 回收、无裸内存泄漏
    PluginTypeNode *node = (PluginTypeNode *)malloc(sizeof(PluginTypeNode));
    if (!node)
        pyl_error(vm, EXC_MEMORY, "plugin type cache: out of memory");
    node->hooks = hooks;
    node->type = t;
    node->next = vm.plugin_types;
    vm.plugin_types = node;
    return t;
}

// vm_destroy：释放缓存节点。调用点在 gc_free_all 之后——Type 指针可能已失效，节点只 free 不解引用。
void pyl_plugin_types_destroy(VM &vm) {
    PluginTypeNode *n = vm.plugin_types;
    vm.plugin_types = nullptr;
    while (n) {
        PluginTypeNode *next = n->next;
        free(n);
        n = next;
    }
}

// ---------------- 注册 ----
static Native *reg_native(VM &vm, const char *name, NativeFn fn) {
    return pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.builtins), name, fn);
}

// object.__init__ 空实现：super.__init__ 在 MRO 中无人定义 __init__ 时的落点（CPython object.__init__）。
static Value n_object_init(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)vm;
    (void)args_base;
    (void)nargs;
    return VAL_NONE;
}

// object.__init_subclass__ 空实现
static Value n_object_init_subclass(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (kw && kw->elive > 0) {
        Value cls = nargs > 0 ? ARG(0) : VAL_NONE;
        const char *qn = "?";
        if (v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE && ((Type *)v_ptr(cls))->qualname)
            qn = ((Type *)v_ptr(cls))->qualname->data;
        pyl_error(vm, EXC_TYPE, "%s.__init_subclass__() takes no keyword arguments", qn);
    }
    return VAL_NONE;
}

// __generic_base__：typing.Generic——带类型参数的类（class C[T]:，PEP 695）的隐式基类，代码生成在基类表末尾调它。
// maybe-reentrant: pyl_import_module/pyl_trygetattr 可执行模块代码；modname 由 import 入口内部锚根。
static Value n_generic_base(VM &vm, uint32_t, int, Handle<Dict>) {
    Str *modname = pyl_str_c(vm, "typing");
    Module *m = pyl_import_module(vm, modname);
    Value g = VAL_UNDEF;
    if (!m || !pyl_trygetattr(vm, v_ptrv(m), pyl_str_c(vm, "Generic"), &g))
        pyl_error(vm, EXC_IMPORT, "generic classes need typing.Generic (cannot import typing)");
    return g;
}

// 内建容器的 __class_getitem__：list[int] → types.GenericAlias(list, (int,))。
// maybe-reentrant: pyl_import_module/pyl_trygetattr/pyl_call 可执行用户/模块代码；modname 由 import 内部锚根。
static Value n_class_getitem(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "__class_getitem__() requires 2 arguments");
    Str *modname = pyl_str_c(vm, "types");
    Module *tm = pyl_import_module(vm, modname);
    Value GA = VAL_UNDEF;
    if (!tm || !pyl_trygetattr(vm, v_ptrv(tm), pyl_str_c(vm, "GenericAlias"), &GA))
        pyl_error(vm, EXC_IMPORT, "generic aliases need types.GenericAlias (cannot import types)");
    // 实参不得提前缓存：pyl_import_module/pyl_trygetattr 可执行脚本并触发移动 GC，
    // key 若是 young 容器（list[(int, str)]）搬迁后旧地址即悬垂（审计-11 C4）。
    Value args[2] = {ARG(0), ARG(1)};
    return pyl_call(vm, GA, args, 2);
}

// 类的 __or__ / __ror__：int | str → types.UnionType（经 types._make_union 折叠）。
// maybe-reentrant: pyl_import_module/pyl_trygetattr/pyl_call 可执行用户/模块代码；modname 由 import 内部锚根。
static Value n_type_or(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "__or__() requires 2 arguments");
    Str *modname = pyl_str_c(vm, "types");
    Module *tm = pyl_import_module(vm, modname);
    Value mk = VAL_UNDEF;
    if (!tm || !pyl_trygetattr(vm, v_ptrv(tm), pyl_str_c(vm, "_make_union"), &mk))
        pyl_error(vm, EXC_IMPORT, "unions need types._make_union (cannot import types)");
    Value args[2] = {ARG(0), ARG(1)};
    return pyl_call(vm, mk, args, 2);
}
// maybe-reentrant: pyl_import_module/pyl_trygetattr/pyl_call 可执行用户/模块代码；modname 由 import 内部锚根。
static Value n_type_ror(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "__ror__() requires 2 arguments");
    Str *modname = pyl_str_c(vm, "types");
    Module *tm = pyl_import_module(vm, modname);
    Value mk = VAL_UNDEF;
    if (!tm || !pyl_trygetattr(vm, v_ptrv(tm), pyl_str_c(vm, "_make_union"), &mk))
        pyl_error(vm, EXC_IMPORT, "unions need types._make_union (cannot import types)");
    Value args[2] = {ARG(1), ARG(0)};
    return pyl_call(vm, mk, args, 2);
}

static Value n_type_subclasses(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "__subclasses__() requires an argument");
    Value self = ARG(0);
    if (!(v_is_ptr(self) && v_ptr(self)->tt == T_TYPE))
        pyl_error(vm, EXC_TYPE, "descriptor '__subclasses__' of 'type' object needs an argument");
    Type *cls = (Type *)v_ptr(self);
    List *out = pyl_new_list(vm);
    if (List *wl = cls->subclasses_wrefs) {
        // 遍历中无用户代码（list_push 只分配不回收），无需挂根；原地压实死弱引用（CPython 惰性清除）
        uint32_t w = 0;
        for (uint32_t i = 0; i < wl->size; i++) {
            Value r = wl->items[i];
            if (v_is_ptr(r) && v_ptr(r)->tt == T_WEAKREF && v_is_ptr(((WeakRef *)v_ptr(r))->referent)) {
                wl->items[w++] = r;
                list_push(vm, out, ((WeakRef *)v_ptr(r))->referent);
            }
        }
        wl->size = w;
        gc_barrier_holder(vm, (GCObject *)wl); // 原地压实移位：全块标脏
    }
    return v_ptrv(out);
}

static Value n_hash_slot(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "__hash__() requires an argument");
    // object.__hash__ 是身份哈希入口：不能经 pyl_hash 回派 __hash__（否则
    // `def __hash__(self): return object.__hash__(self)` 无限递归，H-06）。
    return pyl_int(vm, (int64_t)pyl_identity_hash(vm, ARG(0)));
}
static Value n_call_slot(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "__call__() requires an argument");
    Value self = ARG(0);
    return pyl_call_kw(vm, self, vm.co->vs.slots + args_base + 1, (uint32_t)(nargs - 1), kw);
}

void rt_register_core(VM &vm) {
    reg_native(vm, "__object_init__", n_object_init);
    reg_native(vm, "__object_init_subclass__", n_object_init_subclass);
    reg_native(vm, "__generic_base__", n_generic_base);
    dict_set_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "type"), v_ptrv(vm.prim_types[PK_TYPE]));
    rt_reg_builtins(vm);
    rt_reg_async_match(vm);
    rt_reg_class(vm);
}

// ---------------- 生命周期 ----
VM *vm_create(void *(*alloc_fn_param)(void *, void *, size_t, size_t), void *alloc_ud_param) {
    char stack_base_anchor = 0;
    VM *vm = (VM *)calloc(1, sizeof(VM));
    if (!vm)
        return nullptr;
    vm->c_stack_base = (uintptr_t)&stack_base_anchor; // P0：C 栈余量检查锚点（深调用在栈增长方向上远离此地址）
    gc_registry_init();                               // 类型注册表一次性初始化（此后分配热路径不再逐次查 magic static）
    vm->alloc_fn = alloc_fn_param ? alloc_fn_param : default_alloc;
    // 默认分配器时 ud 强制指回 vm（default_alloc 的 NTH 注入按 VM 计数需要；宿主自定义 alloc_fn 的 ud
    // 语义不变——旧默认分配器本就忽略 ud，无人依赖）
    vm->alloc_ud = alloc_fn_param ? alloc_ud_param : (void *)vm;
    vm->out = stdout;
    vm->errout = stderr;
    vm->tb.init();
    vm->tb.nofail = 1;              // Traceback 缓冲不抛错扩容
    vm->mem_err = VAL_NONE;         // 预置 MemoryError 单例：prelude 异常类就绪后由 rt_run_prelude 建
    vm->not_impl = VAL_NONE;        // NotImplemented 单例同上（prelude 就绪后由 rt_run_prelude 取回）
    vm->exc_default_init = VAL_UNDEF; // BaseException.__init__ 缓存（prelude 就绪后填）
    vm->meta_call_skip = VAL_UNDEF; // VM 由 calloc 清零，全零不是 VAL_UNDEF——须显式置"无标记"
    vm->type_dict_epoch = 1;        // 0 保留作 Type::hook_epoch 未初始化哨兵
    vm->ic_epoch = 1;               // ICSlot.valid：0=无效，其余=代际
    vm->ic_addr_epoch = 1;          // ICSlot.addr 老年代/非指针键代际（0 保留给"槽未填"）
    vm->ic_young_epoch = 1;         // ICSlot.addr 年轻代键代际（bit15=1 标志）
    ic_sync_check_stamps(*vm);      // 合并校验戳初始值
    vm->gc.next_uid = 1;            // 稳定身份号从 1 起（0 未使用）
    vm->oom_size = 0;
    vm->rng_state = 0x9E3779B97F4A7C15ull; // random 内核初值（per-VM）
    vm->recursion_limit = 1000;            // CPython 默认值（Python 帧深度上限）
    vm->call_depth = 0;
    vm->reentry_depth = 0;
    vm->last_exc = VAL_NONE; // VM 由 calloc 清零，VAL_NONE 须显式
    vm->gc.freeze = 0;
    vm->gc.backedge_young_limit = (size_t)-1;
    vm->gc.eval_breaker = 0;
    vm->gc.pool_off = alloc_fn_param != nullptr ? 1 : 0;
    if (getenv("PYLUA_NO_POOL"))
        vm->gc.pool_off = 1;
    size_t immix_chunk_bytes = 0;
    {
        const char *ck = getenv("PYLUA_IMMIX_CHUNK");
        if (ck && ck[0]) {
            long v = atol(ck);
            if (v > 0)
                immix_chunk_bytes = (size_t)v * 1024;
        }
    }
    vm->gc.young_fill_pct = 90;
    vm->gc.minor_frac_pct = 25;
    vm->gc.stepmul_pct = 150;
    vm->gc.major_growth_pct = 200;
    vm->gc.major_min_minors = 16;
    vm->gc.major_min_bytes = 1024 * 1024;
    vm->gc.old_limit_bytes = 0;
    vm->gc.old_limit_armed = 1;
    vm->gc.major_catch_up = 0;
    vm->gc.shape_off = getenv("PYLUA_NO_SHAPE") ? 1 : 0;
    vm->str_intern_all = getenv("PYLUA_STR_INTERN_ALL") ? 1 : 0;
    {
        const char *v = getenv("PYLUA_GC_FILL_PCT");
        if (v && v[0]) {
            long n = atol(v);
            if (n >= 1 && n <= 100)
                vm->gc.young_fill_pct = (uint32_t)n;
        }
        v = getenv("PYLUA_GC_MINOR_PCT");
        if (v && v[0]) {
            long n = atol(v);
            if (n >= 1 && n <= 10000)
                vm->gc.minor_frac_pct = (uint32_t)n;
        }
        v = getenv("PYLUA_GC_STEPMUL_PCT");
        if (v && v[0]) {
            long n = atol(v);
            if (n >= 1 && n <= 100000)
                vm->gc.stepmul_pct = (uint32_t)n;
        }
        v = getenv("PYLUA_GC_OLD_LIMIT_KB");
        if (v && v[0]) {
            long n = atol(v);
            if (n >= 0)
                vm->gc.old_limit_bytes = (size_t)n * 1024;
        }
        v = getenv("PYLUA_GC_MAJOR_GROWTH_PCT");
        if (v && v[0]) {
            long n = atol(v);
            if (n >= 1 && n <= 100000)
                vm->gc.major_growth_pct = (uint32_t)n;
        }
        v = getenv("PYLUA_GC_MAJOR_MIN_MINORS");
        if (v && v[0]) {
            long n = atol(v);
            if (n >= 1 && n <= 1000000)
                vm->gc.major_min_minors = (uint32_t)n;
        }
        v = getenv("PYLUA_GC_MAJOR_MIN_KB");
        if (v && v[0]) {
            long n = atol(v);
            if (n >= 0)
                vm->gc.major_min_bytes = (size_t)n * 1024;
        }
    }
    const char *stress = getenv("PYLUA_GC_STRESS");
    vm->gc.stress = (stress && stress[0] == '1') ? 1 : 0;
    // PYLUA_GC_STRESS_MINOR=1：仅 minor 压力档（stress=2，每个安全点一次年轻代回收/搬迁，不触发
    // major）；与 PYLUA_GC_STRESS=1 同时设置时后者优先。
    const char *stress_minor = getenv("PYLUA_GC_STRESS_MINOR");
    if (!vm->gc.stress && stress_minor && stress_minor[0] == '1')
        vm->gc.stress = 2;
    const char *move_check = getenv("PYLUA_GC_MOVE_CHECK");
    const char *force_move = getenv("PYLUA_GC_FORCE_MOVE");
    vm->gc.move_check = ((move_check && move_check[0] == '1') || (force_move && force_move[0] == '1')) ? 1 : 0;
    gc_heap_create(*vm, immix_chunk_bytes);
    {
        const char *hard = getenv("PYLUA_ALLOC_FAIL_HARD");
        if (hard && atol(hard) > 0) {
            vm->gc.alloc_fail_nth = atol(hard);
            vm->gc.alloc_fail_hard = 2;
            vm->gc.pool_off = 1;
        } else {
            const char *nth = getenv("PYLUA_ALLOC_FAIL_NTH");
            vm->gc.alloc_fail_nth = (nth && atol(nth) > 0) ? atol(nth) : -1;
            if (vm->gc.alloc_fail_nth > 0)
                vm->gc.pool_off = 1;
        }
    }
    gc_update_thresholds(*vm);
#ifdef PYL_GC_STRESS_DEFAULT
    vm->gc.stress = 1;
    vm->gc.eval_breaker = 1;
#endif
    vm->main_co.vs.size = 4096;
    vm->main_co.vs.slots = stack_reserve(*vm, 4096, &vm->main_co.vs.size, &vm->main_co.vs.os_reserved);
    if (!vm->main_co.vs.slots) {
        fprintf(stderr, "pylua: fatal: out of memory (%u bytes, initial stack)\n", 4096u * (unsigned)sizeof(Value));
        abort();
    }
    vm->main_co.vs.top = 0;
    vm->main_co.vs.dead_wm = vm->main_co.vs.size; // 初栈全 NONE——清水位满格
    frame_stack_init(vm->main_co.fs);
    vm->main_co.ci = frame_stack_base(vm->main_co.fs);
    vm->main_co.active_frames = 0;
    vm->main_co.status = CO_RUNNING;
    vm->main_co.prev = nullptr;
    vm->main_co.fiber_ctx = nullptr;
    vm->main_co.green_mode = 0;
    vm->main_co.green_due = 0;
    vm->main_co.green_quantum = 0;
    vm->main_co.green_ticks = 0;
    vm->main_co.no_switch_depth = 0;
    vm->main_co.held_lock_count = 0;
    vm->main_co.fiber_locals = nullptr;
    vm->main_co.fiber_cleanup = nullptr;
    vm->main_co.saved_last_exc = VAL_NONE;
    vm->main_co.green_result = VAL_NONE;
    vm->main_co.green_error = VAL_NONE;
    vm->main_co.green_wake = VAL_NONE;
    vm->main_co.green_context = VAL_NONE;
    vm->main_co.green_state = 0;
    vm->main_co.green_wake_kind = 0;
    vm->main_co.fiber_id = 0;
    vm->main_co.fiber_generation = 0;
    vm->main_co.owner_token = pyl_thread_shared_new_owner_token();
    vm->main_co.green_wait_token = 0;
    vm->main_co.pending_event_flags = 0;
    vm->main_co.event_mailbox = nullptr;
    vm->green_rt = nullptr;
    vm->event_disp = nullptr;
    vm->blocking_rt = nullptr;
    vm->fiber_exec_rt = nullptr;
    vm->fiber_limits = FiberLimits{};
    vm->fiber_live_count = 0;
    vm->shutdown_state = VMS_RUNNING;
    if (!pyl_fiber_ctx_init_main(*vm)) {
        fprintf(stderr, "pylua: fatal: failed to initialize main fiber context\n");
        abort();
    }
    vm->co = &vm->main_co;

    vm->gc.freeze++;
    // 空元组单例（CPython 同型）：old 出生——永不搬迁/Nursery 不收，C 侧裸指针稳定；
    // gc_mark_roots 挂根（major 才能保活）。Tuple 只读，可安全跨模块共享同一身份。
    {
        Tuple *et = (Tuple *)gc_alloc_old(*vm, T_TUPLE, sizeof(Tuple));
        et->len = 0;
        et->hash_ok = 0;
        et->hash = 0;
        vm->empty_tuple = et;
    }
    vm->builtins = pyl_new_dict(*vm);
    vm->builtins_epoch = 0;
    vm->jit_epoch = 0;
    // builtins.__name__（CPython：内建命名空间是个名为 builtins 的模块）。
    dict_set_str_internal(*vm, ::pyl::root_arg(*vm, vm->builtins), pyl_str_c(*vm, "__name__"),
                 v_ptrv(pyl_str_c(*vm, "builtins")));
    vm->compile_roots_n = 0; // 编译期常量挂根（pyl.h 注；数组内容只读 [0,n)）
    vm->modules = pyl_new_dict(*vm);
    // 基础类型对象
    vm->prim_types[PK_NONE] = new_prim_type(*vm, "NoneType", PK_NONE);
    vm->prim_types[PK_BOOL] = new_prim_type(*vm, "bool", PK_BOOL);
    vm->prim_types[PK_INT] = new_prim_type(*vm, "int", PK_INT);
    vm->prim_types[PK_FLOAT] = new_prim_type(*vm, "float", PK_FLOAT);
    vm->prim_types[PK_STR] = new_prim_type(*vm, "str", PK_STR);
    vm->prim_types[PK_LIST] = new_prim_type(*vm, "list", PK_LIST);
    vm->prim_types[PK_DICT] = new_prim_type(*vm, "dict", PK_DICT);
    vm->prim_types[PK_TUPLE] = new_prim_type(*vm, "tuple", PK_TUPLE);
    vm->prim_types[PK_RANGE] = new_prim_type(*vm, "range", PK_RANGE);
    vm->prim_types[PK_FUNCTION] = new_prim_type(*vm, "function", PK_FUNCTION);
    vm->prim_types[PK_NATIVEFN] = new_prim_type(*vm, "builtin_function_or_method", PK_NATIVEFN);
    vm->prim_types[PK_BOUND] = vm->prim_types[PK_NATIVEFN];
    vm->prim_types[PK_GENERATOR] = new_prim_type(*vm, "generator", PK_GENERATOR);
    vm->prim_types[PK_TYPE] = new_prim_type(*vm, "type", PK_TYPE);
    vm->prim_types[PK_MODULE] = new_prim_type(*vm, "module", PK_MODULE);
    vm->prim_types[PK_ITER] = new_prim_type(*vm, "iterator", PK_ITER);
    vm->prim_types[PK_SET] = new_prim_type(*vm, "set", PK_SET);
    vm->prim_types[PK_FILE] = new_prim_type(*vm, "file", PK_FILE);
    vm->prim_types[PK_BYTES] = new_prim_type(*vm, "bytes", PK_BYTES);
    vm->prim_types[PK_BYTEARRAY] = new_prim_type(*vm, "bytearray", PK_BYTEARRAY);
    vm->prim_types[PK_CHANNEL] = new_prim_type(*vm, "Channel", PK_CHANNEL);
    vm->prim_types[PK_THREAD] = new_prim_type(*vm, "Thread", PK_THREAD);
    vm->prim_types[PK_PLUGIN] = new_prim_type(*vm, "plugin", PK_PLUGIN);
    vm->prim_types[PK_DECIMAL] = new_prim_type(*vm, "Decimal", PK_DECIMAL);
    vm->prim_types[PK_DECCTX] = new_prim_type(*vm, "Context", PK_DECCTX);
    vm->prim_types[PK_MAPPINGPROXY] =
        new_prim_type(*vm, "mappingproxy", PK_MAPPINGPROXY); // 类 __dict__ 只读视图（typing 轮 3d-2）
    vm->prim_types[PK_REGEX] = new_prim_type(*vm, "Pattern", PK_REGEX);
    vm->prim_types[PK_REMATCH] = new_prim_type(*vm, "Match", PK_REMATCH);
    // 字典视图三类型（typing 轮 3d-3）：PK_DICTVIEW 此前没登记——type({}.keys) 取到空指针即崩
    vm->prim_types[PK_DICTVIEW] = new_prim_type(*vm, "dict_keys", PK_DICTVIEW);
    vm->prim_types[PK_DICTVALUES] = new_prim_type(*vm, "dict_values", PK_DICTVALUES);
    vm->prim_types[PK_DICTITEMS] = new_prim_type(*vm, "dict_items", PK_DICTITEMS);
    vm->prim_types[PK_PROPERTY] = new_prim_type(*vm, "property", PK_PROPERTY);
    vm->prim_types[PK_CLASSMETHOD] = new_prim_type(*vm, "classmethod", PK_CLASSMETHOD);
    vm->prim_types[PK_STATICMETHOD] = new_prim_type(*vm, "staticmethod", PK_STATICMETHOD);
    vm->prim_types[PK_SLICE] = new_prim_type(*vm, "slice", PK_SLICE);
    vm->prim_types[PK_SUPER] = new_prim_type(*vm, "super", PK_SUPER);
    vm->prim_types[PK_WEAKREF] = new_prim_type(*vm, "ReferenceType", PK_WEAKREF);
    vm->prim_types[PK_METHOD] = new_prim_type(*vm, "method", PK_METHOD);       // 脚本函数的绑定方法
    vm->prim_types[PK_MEMVIEW] = new_prim_type(*vm, "memoryview", PK_MEMVIEW); // 本次轮
    // 惰性原生迭代器四型——CPython 同名类型对象；方法表为空
    vm->prim_types[PK_MAP] = new_prim_type(*vm, "map", PK_MAP);
    vm->prim_types[PK_FILTER] = new_prim_type(*vm, "filter", PK_FILTER);
    vm->prim_types[PK_ZIP] = new_prim_type(*vm, "zip", PK_ZIP);
    vm->prim_types[PK_CALLABLEITER] = new_prim_type(*vm, "callable_iterator", PK_CALLABLEITER);
    vm->prim_types[PK_ARRAY] = new_prim_type(*vm, "array", PK_ARRAY);
    vm->prim_types[PK_LRU] = new_prim_type(*vm, "_lru_cache_wrapper", PK_LRU);
    vm->prim_types[PK_FRAME] = new_prim_type(*vm, "frame", PK_FRAME);   // 调试帧对象
    vm->prim_types[PK_SHARED] = new_prim_type(*vm, "Block", PK_SHARED); // thread_shared 句柄
    vm->prim_types[PK_PARTIAL] = new_prim_type(*vm, "partial", PK_PARTIAL);
    vm->prim_types[PK_DEQUE] = new_prim_type(*vm, "deque", PK_DEQUE);
    vm->prim_types[PK_DEFAULTDICT] = new_prim_type(*vm, "defaultdict", PK_DEFAULTDICT);
    vm->prim_types[PK_TIMEDELTA] = new_prim_type(*vm, "timedelta", PK_TIMEDELTA);
    vm->prim_types[PK_DATETIME] = new_prim_type(*vm, "datetime", PK_DATETIME);
    vm->prim_types[PK_STRINGIO] = new_prim_type(*vm, "StringIO", PK_STRINGIO);
    vm->prim_types[PK_BYTESIO] = new_prim_type(*vm, "BytesIO", PK_BYTESIO);
    // 带所属模块的内建类型（CPython：repr 是 <class 're.Pattern'>、__module__ 是 're'）
    static const struct {
        PrimKind k;
        const char *mod = nullptr;
    } OWNED[] = {{PK_REGEX, "re"},       {PK_REMATCH, "re"},      {PK_DECIMAL, "decimal"},
                 {PK_DECCTX, "decimal"}, {PK_WEAKREF, "weakref"}, {PK_SHARED, "thread_shared"},
                 {PK_PARTIAL, "functools"}, {PK_DEQUE, "collections"}, {PK_DEFAULTDICT, "collections"},
                 {PK_TIMEDELTA, "datetime"}, {PK_DATETIME, "datetime"}, {PK_STRINGIO, "io"},
                 {PK_BYTESIO, "io"}};
    for (const auto &e : OWNED)
        dict_set_str_internal(*vm, ::pyl::root_arg(*vm, vm->prim_types[e.k]->dict), pyl_str_c(*vm, "__module__"),
                     v_ptrv(pyl_str_c(*vm, e.mod)));
    vm->frozenset_type = new_prim_type(*vm, "frozenset", PK_SET);
    // bool <: int
    vm->prim_types[PK_BOOL] = new_prim_type_with_base(*vm, "bool", PK_BOOL, vm->prim_types[PK_INT]);
    // object 根类：一切 Type 的公共尾。
    {
        Type *obj = (Type *)gc_alloc(*vm, T_TYPE, sizeof(Type) + sizeof(Type *));
        type_attr_cache_init(obj);
        obj->name = nullptr; // 先清（gc_alloc 不清零；下两行是分配点）
        obj->dict = nullptr;
        obj->nmro = 0;
        obj->meta = nullptr;
        obj->bases = nullptr;
        obj->nbases = 0;
        obj->qualname = nullptr;
        obj->subclasses_wrefs = nullptr;
        obj->vm_flags = 0;
        obj->mro_stamp = 0;
        obj->mro_epoch = 0;
        obj->hook_epoch = 0;
        obj->name = pyl_str_c(*vm, "object");
        obj->dict = pyl_new_dict(*vm);
        obj->prim_kind = 0xFF;
        obj->tp_flags = 5378;
        obj->payload_kind = 0xFF;
        obj->mro = (Type **)((char *)obj + sizeof(Type));
        obj->mro[0] = obj;
        obj->nmro = 1;
        vm->object_type = obj;
        dict_set_str_internal(*vm, ::pyl::root_arg(*vm, vm->builtins), pyl_str_c(*vm, "object"), v_ptrv(obj));
        for (int k = 0; k < PK_MAX; k++) {
            Type *t = vm->prim_types[k];
            if (!t)
                continue;
            if (t->nmro > 0 && t->mro[t->nmro - 1] == obj)
                continue; // 别名去重（PK_BOUND）
            t->mro[t->nmro++] = obj;
        }
        vm->frozenset_type->mro[vm->frozenset_type->nmro++] = obj;
        // 元类：一切内建类型、object、frozenset 的类对象都是 type 的实例（type 自身的元类是它自己）
        Type *tp = vm->prim_types[PK_TYPE];
        for (int k = 0; k < PK_MAX; k++) {
            Type *t = vm->prim_types[k];
            if (t && !t->meta)
                t->meta = tp;
        }
        vm->frozenset_type->meta = tp;
        obj->meta = tp;
        // 限定名槽位：内建类型与 object 的 __qualname__ 即类名（CPython 同）
        for (int k = 0; k < PK_MAX; k++) {
            Type *t = vm->prim_types[k];
            if (t && !t->qualname)
                t->qualname = t->name;
        }
        vm->frozenset_type->qualname = vm->frozenset_type->name;
        obj->qualname = obj->name;
        {
            static const struct {
                PrimKind k;
                uint32_t f;
            } TF_VALUE[] = {
                {PK_NONE, 4354},           {PK_BOOL, 20975874},      {PK_INT, 20976898},      {PK_FLOAT, 4199682},
                {PK_STR, 272635138},       {PK_LIST, 37770530},      {PK_DICT, 541087042},    {PK_TUPLE, 71324962},
                {PK_RANGE, 4386},          {PK_FUNCTION, 153858},    {PK_NATIVEFN, 22914},    {PK_BOUND, 22914},
                {PK_GENERATOR, 20866},     {PK_TYPE, 2155896066},    {PK_MODULE, 21762},      {PK_ITER, 20738},
                {PK_SET, 4216066},         {PK_FILE, 22272},         {PK_REGEX, 21376},       {PK_REMATCH, 21376},
                {PK_DICTVIEW, 20866},      {PK_BYTES, 138417410},    {PK_BYTEARRAY, 4199682}, {PK_CHANNEL, 20738},
                {PK_THREAD, 20738},        {PK_PLUGIN, 20738},       {PK_DECIMAL, 22272},     {PK_DECCTX, 22272},
                {PK_MAPPINGPROXY, 20802},  {PK_DICTVALUES, 20866},   {PK_DICTITEMS, 20866},   {PK_PROPERTY, 21762},
                {PK_CLASSMETHOD, 21762},   {PK_STATICMETHOD, 21762}, {PK_SLICE, 20738},       {PK_SUPER, 21762},
                {PK_WEAKREF, 23810},       {PK_METHOD, 22914},       {PK_MEMVIEW, 20770},     {PK_ARRAY, 22304},
                {PK_SHARED, 20770},        {PK_MAP, 546050},         {PK_FILTER, 546050},     {PK_ZIP, 546050},
                {PK_CALLABLEITER, 545154}, {PK_PARTIAL, 20738},      {PK_DEQUE, 20738},       {PK_DEFAULTDICT, 21762},
                {PK_STRINGIO, 22272},      {PK_BYTESIO, 22272},
            };
            for (const auto &e : TF_VALUE) {
                Type *t = vm->prim_types[e.k];
                if (t)
                    t->tp_flags = e.f;
            }
            vm->frozenset_type->tp_flags = 4216066;
        }
        // 类运算符：一切内建类型的 __or__/__ror__（int | str → types.UnionType）
        {
            static const PrimKind GENERIC[] = {PK_LIST, PK_DICT, PK_TUPLE, PK_SET, PK_TYPE};
            auto hang = [&](Type *t, const char *name, NativeFn fn) {
                Native *n = (Native *)gc_alloc(*vm, T_NATIVE, sizeof(Native));
                n->name = nullptr;
                n->owner = VAL_NONE;
                n->name = pyl_str_c(*vm, name);
                n->fn = fn;
                n->user = nullptr;
                n->user_free = nullptr;
                dict_set_str_internal(*vm, ::pyl::root_arg(*vm, t->dict), n->name, v_ptrv(n));
            };
            for (int k = 0; k < PK_MAX; k++) {
                Type *t = vm->prim_types[k];
                if (!t)
                    continue;
                hang(t, "__or__", n_type_or);
                hang(t, "__ror__", n_type_ror);
            }
            hang(vm->frozenset_type, "__or__", n_type_or);
            hang(vm->frozenset_type, "__ror__", n_type_ror);
            for (PrimKind k : GENERIC)
                hang(vm->prim_types[k], "__class_getitem__", n_class_getitem);
            hang(vm->frozenset_type, "__class_getitem__", n_class_getitem);
            // object.__hash__（Hashable 判定经 MRO）+ 函数 / 内建函数 __call__（Callable 判定）
            hang(obj, "__hash__", n_hash_slot);
            hang(vm->prim_types[PK_FUNCTION], "__call__", n_call_slot);
            hang(vm->prim_types[PK_NATIVEFN], "__call__", n_call_slot); // PK_BOUND 别名 PK_NATIVEFN
        }
        // object.__new__：object 类字典里的原生方法（用户 __new__ 经 super.__new__(cls) 落到这）
        {
            Native *on = (Native *)gc_alloc(*vm, T_NATIVE, sizeof(Native));
            on->name = nullptr;
            on->fn = nullptr;
            on->user = nullptr;
            on->user_free = nullptr;
            on->owner = VAL_NONE;
            on->name = pyl_str_c(*vm, "__new__");
            on->fn = n_object_new;
            dict_set_str_internal(*vm, ::pyl::root_arg(*vm, obj->dict), on->name, v_ptrv(on));
        }
        // object.__setattr__ / __delattr__：通用属性写/删（CPython slot wrapper 同型）。
        // 同时是实例级钩子分派的"默认语义"锚点——MRO 上 owner==object 即视作无自定义；
        // 挂载发生在任何用户类建类之前，类侧 per-MRO 判定首算即见
        rt_init_object_attrs(*vm, obj);
        rt_init_type_methods(*vm, tp);
        {
            Native *tn = (Native *)gc_alloc(*vm, T_NATIVE, sizeof(Native));
            tn->name = nullptr;
            tn->fn = nullptr;
            tn->user = nullptr;
            tn->user_free = nullptr;
            tn->owner = VAL_NONE;
            tn->name = pyl_str_c(*vm, "__subclasses__");
            tn->fn = n_type_subclasses;
            dict_set_str_internal(*vm, ::pyl::root_arg(*vm, tp->dict), tn->name, v_ptrv(tn));
        }
    }
    // 基础类型作为可调用对象暴露到 builtins（list/int/str...）
    {
        static const struct {
            PrimKind k;
            const char *name = nullptr;
        } PT[] = {
            {PK_INT, "int"},
            {PK_FLOAT, "float"},
            {PK_STR, "str"},
            {PK_BOOL, "bool"},
            {PK_LIST, "list"},
            {PK_DICT, "dict"},
            {PK_TUPLE, "tuple"},
            {PK_RANGE, "range"},
            {PK_SET, "set"},
            {PK_BYTES, "bytes"},
            {PK_BYTEARRAY, "bytearray"},
            {PK_MEMVIEW, "memoryview"}, // 本次轮
            {PK_SLICE, "slice"},        // 一等类型化轮：类型对象暴露（构造走 prim_type_call）
            {PK_PROPERTY, "property"},
            {PK_CLASSMETHOD, "classmethod"},
            {PK_STATICMETHOD, "staticmethod"},
            // 描述符三件套真类型化轮：类型对象暴露（构造走 prim_type_call）
        };
        for (auto &e : PT)
            dict_set_str_internal(*vm, ::pyl::root_arg(*vm, vm->builtins), pyl_str_c(*vm, e.name), v_ptrv(vm->prim_types[e.k]));
        dict_set_str_internal(*vm, ::pyl::root_arg(*vm, vm->builtins), pyl_str_c(*vm, "frozenset"), v_ptrv(vm->frozenset_type));
    }
    // 方法表（内容在各 methods/stdlib 文件填充）
    for (int k = 0; k < PK_MAX; k++)
        vm->method_tables[k] = pyl_new_dict(*vm);
    rt_register_core(*vm);
    // 引导期全程冻结 GC：避免把 Type/Module 等非移动对象提前晋升 OLD，而它们的
    // dict/globals 仍是 movable young 对象（OLD→young 边未登记，首次搬迁即悬垂）。
    vm_bootstrap(*vm); // 方法表 + 标准库 + prelude（异常类层级）
    pyl_event_register(*vm, &vm->main_co);
    vm->gc.freeze--;
    return vm;
}

void vm_destroy(VM *vm) {
    if (!vm)
        return;
    vm->shutdown_state = VMS_STOPPING;
    pyl_threads_note_vm_destroy(*vm); // threads：清除指向本 VM 的等待登记（先于 aio 释放）
    pyl_fiber_executor_destroy(*vm);  // 先停/join 执行器 workers（会 post 事件/唤醒 aio），再销毁底座
    pyl_aio_destroy(*vm);             // aio 底座（per-VM；登记过跨线程唤醒的保留句柄）
    vm->shutdown_state = VMS_CANCELLING;
    free(vm->script_dir);             // import 查找根（spawn 子 VM 继承时 malloc）
    if (vm->weak_pending) {
        vm->alloc_fn(vm->alloc_ud, vm->weak_pending, 0, 0);
        vm->weak_pending = nullptr;
    }
    prof_destroy(*vm);
    pyl_zip_destroy(*vm);
    mon_destroy(*vm); // 监控状态：先摘 vm.mon（对象本身随 gc_free_all 回收）
    vm->shutdown_state = VMS_DRAINING;
    pyl_blocking_destroy(*vm);
    // 块分配器（OldSpace 原始块页）上的 VM 自有缓冲先于堆销毁释放：小块落在原始块页里，
    // 堆销毁（gc_free_all 内的 destroy_all）之后就不能再按地址归还。free_buf/gc_block_free 幂等。
    vm->tb.free_buf(*vm);
    if (vm->tb_frames) {
        gc_block_free(*vm, vm->tb_frames, (size_t)vm->tb_frames_cap * sizeof(TbFrame));
        vm->tb_frames = nullptr;
        vm->tb_frames_n = vm->tb_frames_cap = 0;
    }
    if (vm->main_co.roots) {
        gc_block_free(*vm, vm->main_co.roots, (size_t)vm->main_co.roots_cap * sizeof(Value));
        vm->main_co.roots = nullptr;
        vm->main_co.roots_n = vm->main_co.roots_cap = 0;
    }
    if (vm->diag_cache_buf) {
        gc_block_free(*vm, vm->diag_cache_buf, 0);
        vm->diag_cache_buf = nullptr;
        vm->diag_cache_len = 0;
    }
    // 释放所有 GC 对象（含子结构）；Heap 的 destroy_all 在 gc_free_all 内完成。
    gc_free_all(*vm);
    gc_heap_destroy(*vm);
    rt_fiber_green_destroy(*vm);
    pyl_event_unregister(*vm, &vm->main_co);
    pyl_event_destroy(*vm);
    pyl_fiber_ctx_destroy_main(*vm);
    vm->shutdown_state = VMS_DESTROYING;
    // 插件私有状态在 GC 全清之后释放：T_PLUGIN 的 free 钩子（ctypes 闭包归还空闲槽等）需要状态仍有效
    pyl_vm_state_destroy(*vm);
    // v5：插件类型缓存节点（Type 本体已随 gc_free_all 回收——节点只 free，不解引用）
    pyl_plugin_types_destroy(*vm);
    abi_handles_destroy(*vm); // 插件 free 钩子已跑完；此处只归还句柄表内存
    stack_release(*vm, vm->main_co.vs.slots, vm->main_co.vs.size, vm->main_co.vs.os_reserved);
    vm->alloc_fn(vm->alloc_ud, vm->strtab, 0, 0);
    vm->strtab = nullptr;
    vm->alloc_fn(vm->alloc_ud, vm->gc.co_roots, 0, 0);
    vm->gc.co_roots = nullptr;
    if (vm->gc.memviews) {
        vm->alloc_fn(vm->alloc_ud, vm->gc.memviews, (size_t)vm->gc.memviews_cap * sizeof(GCObject *), 0);
        vm->gc.memviews = nullptr;
        vm->gc.memviews_n = 0;
        vm->gc.memviews_cap = 0;
    }
    frame_stack_free_pages(*vm, vm->main_co.fs);
    vm->tb.free_buf(*vm); // 兜底：堆销毁之后若又被写入，这块只能来自 alloc_fn
    vm->shutdown_state = VMS_STOPPED;
    free(vm);
}

void rt_register_import(VM &vm);       // import.cpp
void rt_register_binascii(VM &vm);     // binascii_mod.cpp：_binascii 模块
void rt_run_script_modules(VM &vm);    // prelude.cpp：collections/itertools/functools
void rt_register_fiber(VM &vm);        // fiber_mod.cpp：fiber 模块
void rt_register_blocking(VM &vm);     // blocking_mod.cpp：_blocking Worker 模块
void rt_register_perf_kernels(VM &vm); // perf_kernels.cpp：_bisect/_heapq/_struct 原生内核
void rt_register_itertools_kernels(VM &vm); // itertools_mod.cpp：_itertools 原生内核
void rt_register_datetime_kernel(VM &vm);   // datetime_core.cpp：_datetime 原生热路径
void stdlib_reg_os(VM &vm);
void stdlib_reg_json(VM &vm);
void stdlib_reg_time(VM &vm);
void stdlib_reg_math_random(VM &vm);

static bool lazy_name_eq(Str *name, const char *s) {
    size_t n = strlen(s);
    return name && name->len == n && memcmp(name->data, s, n) == 0;
}

// 惰性原生模块注册：bootstrap 只建核心模块（sys/os 前端等按需经 import 触发），
// 子线程 VM（每次 spawn 新建）与主 VM 启动都免去未用原生模块的构造开销。
struct LazyNativeModEnt {
    const char *mod;
    void (*fn)(VM &);
};
struct LazyNativeFreezeGuard {
    VM &vm;
    explicit LazyNativeFreezeGuard(VM &v) : vm(v) { vm.gc.freeze++; }
    ~LazyNativeFreezeGuard() { vm.gc.freeze--; }
};
bool rt_lazy_register_native_module(VM &vm, Str *name) {
    static const LazyNativeModEnt TABLE[] = {
        {"_bisect", rt_register_perf_kernels},        {"_heapq", rt_register_perf_kernels},
        {"_struct", rt_register_perf_kernels},        {"_itertools", rt_register_itertools_kernels},
        {"_datetime", rt_register_datetime_kernel},   {"_re", rt_register_re},
        {"zlib", rt_register_zlib},                   {"_decimal", rt_register_decimal_core},
        {"_binascii", rt_register_binascii},
        {"_cachestore", rt_register_cachestore_core}, {"array", rt_register_array_core},
        {"fiber", rt_register_fiber},                 {"_blocking", rt_register_blocking},
        {"_fiber_executor", rt_register_fiber_executor},
        {"_thread_shared", rt_register_thread_shared},
        {"_os", stdlib_reg_os},                       {"_json", stdlib_reg_json},
        {"_time", stdlib_reg_time},                   {"math", stdlib_reg_math_random},
        {"_random", stdlib_reg_math_random},
    };
    for (const LazyNativeModEnt &e : TABLE)
        if (lazy_name_eq(name, e.mod)) {
            // 各原生注册函数按 bootstrap 冻结窗编写（构造窗内不得 GC/搬迁）：惰性注册同样在冻结下执行
            LazyNativeFreezeGuard fg(vm);
            e.fn(vm);
            return true;
        }
    return false;
}

void vm_bootstrap(VM &vm) {
    rt_register_methods(vm);
    rt_register_stdlib(vm);
    rt_register_import(vm);
    rt_register_loadlib(vm);
    rt_run_prelude(vm); // 异常类层级（re.error 的基类在此建立）
    rt_register_lru(vm);
    rt_run_script_modules(vm);
}

} // namespace pyl

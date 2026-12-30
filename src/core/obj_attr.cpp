// obj_attr.cpp — 类型名、类属性查找、通用描述符协议、全吞读取与注解模型

#include "object_internal.h"

namespace pyl {

// ---------------- 类型名 ----
static PrimKind prim_kind(VM &vm, Value v) {
    (void)vm;
    if (v == VAL_NONE)
        return PK_NONE;
    if (v_is_bool(v))
        return PK_BOOL;
    if (v_is_int(v))
        return PK_INT;
    if (v_is_double(v))
        return PK_FLOAT;
    if (!v_is_ptr(v))
        return PK_NONE;
    switch (v_ptr(v)->tt) {
    case T_STR:
        return PK_STR;
    case T_LIST:
        return PK_LIST;
    case T_DICT:
        return PK_DICT;
    case T_TUPLE:
        return PK_TUPLE;
    case T_RANGE:
        return PK_RANGE;
    case T_ARRAY:
        return PK_ARRAY;
    case T_SHARED:
        return PK_SHARED;
    case T_LRU:
        return PK_LRU;
    case T_PARTIAL:
        return PK_PARTIAL;
    case T_DEQUE:
        return PK_DEQUE;
    case T_DEFAULTDICT:
        return PK_DEFAULTDICT;
    case T_TIMEDELTA:
        return PK_TIMEDELTA;
    case T_DATETIME:
        return PK_DATETIME;
    case T_STRINGIO:
        return PK_STRINGIO;
    case T_BYTESIO:
        return PK_BYTESIO;
    case T_FRAME:
        return PK_FRAME;
    case T_INT64:
        return PK_INT;
    case T_BIGINT:
        return PK_INT; // 语义上是 int（type/isinstance 报 int）
    case T_FUNCTION:
        return PK_FUNCTION;
    case T_NATIVE:
        return PK_NATIVEFN;
    case T_BOUND: { // 脚本函数的绑定方法是 method；内建函数的是 builtin_function_or_method
        Value f = ((Bound *)v_ptr(v))->func;
        return (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) ? PK_METHOD : PK_BOUND;
    }
    case T_COROUTINE:
        return PK_GENERATOR;
    case T_TYPE:
        return PK_TYPE;
    case T_MODULE:
        return PK_MODULE;
    case T_ITER:
        return PK_ITER;
    case T_SET:
        return PK_SET;
    case T_FILE:
        return PK_FILE;
    case T_REGEX:
        return PK_REGEX;
    case T_REMATCH:
        return PK_REMATCH;
    case T_SLICE:
        return PK_SLICE;
    case T_SUPER:
        return PK_SUPER;
    case T_WEAKREF:
        return PK_WEAKREF;
    case T_WRAPPER: {
        uint8_t wk = ((Wrapper *)v_ptr(v))->kind;
        return wk == W_PROPERTY ? PK_PROPERTY : wk == W_CLASSMETHOD ? PK_CLASSMETHOD : PK_STATICMETHOD;
    }
    case T_DICTVIEW: {
        uint8_t dk = ((DictView *)v_ptr(v))->kind;
        return dk == 1 ? PK_DICTVALUES : dk == 2 ? PK_DICTITEMS : PK_DICTVIEW;
    }
    case T_MAPPINGPROXY:
        return PK_MAPPINGPROXY;
    case T_MEMVIEW:
        return PK_MEMVIEW; // memoryview（本次轮）
    case T_NATITER: {
        switch (((NatIter *)v_ptr(v))->kind) {
        case 1:
            return PK_MAP;
        case 2:
            return PK_FILTER;
        case 3:
            return PK_ZIP;
        default:
            return PK_CALLABLEITER;
        }
    }
    case T_BYTES:
        return PK_BYTES;
    case T_BYTEARRAY:
        return PK_BYTEARRAY;
    case T_CHANNEL:
        return PK_CHANNEL;
    case T_THREAD:
        return PK_THREAD;
    case T_PLUGIN:
        return PK_PLUGIN;
    case T_DECIMAL:
        return PK_DECIMAL;
    case T_DECCTX:
        return PK_DECCTX;
    default:
        return PK_NONE;
    }
}
PrimKind pyl_prim_kind(VM &vm, Value v) { return prim_kind(vm, v); }

const char *pyl_type_name(VM &vm, Value v) {
    if (!v_is_ptr(v)) {
        PrimKind k = prim_kind(vm, v);
        switch (k) {
        case PK_NONE:
            return "NoneType";
        case PK_BOOL:
            return "bool";
        case PK_INT:
            return "int";
        case PK_FLOAT:
            return "float";
        default:
            return "?";
        }
    }
    GCObject *o = v_ptr(v);
    char *buf = vm.scratch[vm.scratch_i];
    vm.scratch_i ^= 1;
    switch (o->tt) {
    case T_STR:
        return "str";
    case T_LIST:
        return "list";
    case T_DICT:
        return "dict";
    case T_TUPLE:
        return "tuple";
    case T_RANGE:
        return "range";
    case T_ARRAY:
        return "array";
    case T_PARTIAL:
        return "partial";
    case T_DEQUE:
        return "deque";
    case T_DEFAULTDICT:
        return "defaultdict";
    case T_TIMEDELTA:
        return "timedelta";
    case T_DATETIME:
        return "datetime";
    case T_STRINGIO:
        return "StringIO";
    case T_BYTESIO:
        return "BytesIO";
    case T_INT64:
        return "int";
    case T_BIGINT:
        return "int";
    case T_DECIMAL:
        return "Decimal";
    case T_DECCTX:
        return "Context";
    case T_FUNCTION:
        return "function";
    case T_NATIVE:
        return "builtin_function_or_method";
    case T_BOUND: { // 脚本函数的绑定方法是 method（CPython 同）
        Value f = ((Bound *)o)->func;
        return (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) ? "method" : "builtin_function_or_method";
    }
    case T_COROUTINE:
        return "generator";
    case T_TYPE:
        return "type";
    case T_MODULE: {
        Module *m = (Module *)o;
        snprintf(buf, 96, "module '%s'", m->name ? m->name->data : "?");
        return buf;
    }
    case T_INSTANCE: {
        Instance *in = (Instance *)o;
        snprintf(buf, 96, "%s", in->type && in->type->name ? in->type->name->data : "object");
        return buf;
    }
    case T_PLUGIN: { // v5：类型名取插件类型（无类型的旧对象回落 hooks 显示名）
        PluginObj *po = (PluginObj *)o;
        if (po->type && po->type->name)
            return po->type->name->data;
        return po->hooks && po->hooks->type_name ? po->hooks->type_name : "plugin";
    }
    case T_ITER:
        return "iterator";
    case T_WRAPPER: // property / classmethod / staticmethod 对象各是其类型名
        return ((Wrapper *)o)->kind == W_PROPERTY      ? "property"
               : ((Wrapper *)o)->kind == W_CLASSMETHOD ? "classmethod"
                                                       : "staticmethod";
    case T_SLICE:
        return "slice";
    case T_SET:
        return ((Set *)o)->frozen ? "frozenset" : "set";
    case T_FILE:
        return "file";
    case T_BYTES:
        return "bytes";
    case T_BYTEARRAY:
        return "bytearray";
    case T_CHANNEL:
        return "threads.Channel";
    case T_THREAD:
        return "threads.Thread";
    case T_REGEX:
        return "re.Pattern";
    case T_REMATCH:
        return "re.Match";
    case T_DICTVIEW:
        return ((DictView *)o)->kind == 0 ? "dict_keys" : ((DictView *)o)->kind == 1 ? "dict_values" : "dict_items";
    case T_MAPPINGPROXY:
        return "mappingproxy";
    case T_MEMVIEW:
        return "memoryview"; // 本次轮
    case T_SHARED:
        return "Block";
    case T_NATITER:
        switch (((NatIter *)o)->kind) {
        case 1:
            return "map";
        case 2:
            return "filter";
        case 3:
            return "zip";
        case 5:
            return "enumerate";
        case 6:
        case 7:
            return "reversed";
        default:
            return "callable_iterator";
        }
    default:
        return "object";
    }
}

// ---------------- 类属性查找 ----
// per-Type 直接映射缓存（pyl.h TypeAttrCacheEntry）：name 指针 + type_dict_epoch 双校验。
// 命中/负缓存都省掉 MRO 逐类 dict_get_str；epoch 由 type_setattr_default/type_delattr_default/
// __annotations__ 缓存点全局递增，任何类字典变动都会让全部槽自然作废（无需逐 Type 清理）。
// 注意：str_hash_lazy 只算字符串哈希，不跑用户代码——缓存填充无重入风险。
static inline TypeAttrCacheEntry *type_attr_slot(Type *t, Str *name) {
    return &t->attr_cache[str_hash_lazy(name) & (TYPE_ATTR_CACHE_SLOTS - 1)];
}

static Value type_find_attr_cached(VM &vm, Type *t, Str *name, Type **owner_out) {
    uint32_t ep = vm.type_dict_epoch;
    TypeAttrCacheEntry *ce = type_attr_slot(t, name);
    if (ep && ce->name == name && ce->epoch == ep) { // 命中（含负缓存 value==VAL_UNDEF）：零分配零挂根
#ifdef PYLUA_APICHECK
        gc_apicheck_value(vm, ce->value, "type_find_attr.cache", &ce->value);
#endif
        if (owner_out)
            *owner_out = ce->owner;
        return ce->value;
    }
    // 未命中：MRO 扫描跨 dict_get_str（可回查/分配），名字与结果按根槽保活
    Root<Value> pname(vm, v_ptrv(name));
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    Value out = VAL_UNDEF;
    Type *owner = nullptr;
    for (uint32_t i = 0; i < t->nmro; i++) {
        Dict *d = t->mro[i]->dict;
        if (!d)
            continue;
        name = NAME();
        if (dict_get_str(vm, ::pyl::root_arg(vm, d), name, &out)) {
            owner = t->mro[i];
            break;
        }
    }
    name = NAME();
#ifdef PYLUA_APICHECK
    gc_apicheck_value(vm, out, "type_find_attr.dict", &out);
#endif
    if (ep) { // epoch 0 = 启动窗（类型字典还在直写）：不落缓存，防无 bump 的陈旧项
        ce->name = name;
        ce->value = out;
        ce->owner = owner;
        ce->epoch = ep;
        gc_barrier(vm, (GCObject *)t, v_ptrv(name));
        gc_barrier(vm, (GCObject *)t, out); // 缓存持有 GC 引用（值本已在类字典里可达，纯防御）
        if (owner)
            gc_barrier(vm, (GCObject *)t, v_ptrv(owner));
    }
    if (owner_out)
        *owner_out = owner;
    return out;
}

Value type_find_attr(VM &vm, Type *t, Str *name) { return type_find_attr_cached(vm, t, name, nullptr); }

// 带"定义者类"的 MRO 属性查找：owner 收命中类——实例级 __setattr__/__delattr__ 分派以
// "owner == object_type" 判定自带原生（通用语义）与用户自定义的边界（见 pyl_type_custom_hook）
static Value type_find_attr_owner(VM &vm, Type *t, Str *name, Type **owner) {
    return type_find_attr_cached(vm, t, name, owner);
}

// 类型 MRO 上是否自定义了具名实例钩子（__setattr__/__delattr__）：
// object 自带的原生 = 通用语义，不算自定义（分派层据此回落 generic、属性写 IC 据此放行缓存）
bool pyl_type_custom_hook(VM &vm, Type *t, Str *name) {
    Type *owner = nullptr;
    Value hook = type_find_attr_owner(vm, t, name, &owner);
    return hook != VAL_UNDEF && owner && owner != vm.object_type;
}
static void type_refresh_hooks(VM &vm, Type *t) {
    uint32_t ep = vm.type_dict_epoch ? vm.type_dict_epoch : 1u;
    if (t->hook_epoch == ep && t->hook_epoch != 0)
        return;
    uint32_t f = t->vm_flags & ~(TF_CUSTOM_SETATTR | TF_CUSTOM_DELATTR | TF_CUSTOM_GETATTRIBUTE);
    if (pyl_type_custom_hook(vm, t, pyl_str_c(vm, "__setattr__")))
        f |= TF_CUSTOM_SETATTR;
    if (pyl_type_custom_hook(vm, t, pyl_str_c(vm, "__delattr__")))
        f |= TF_CUSTOM_DELATTR;
    if (pyl_type_custom_hook(vm, t, pyl_str_c(vm, "__getattribute__")))
        f |= TF_CUSTOM_GETATTRIBUTE;
    t->vm_flags = f;
    t->hook_epoch = ep;
}
bool pyl_type_has_custom_setattr(VM &vm, Type *t) {
    type_refresh_hooks(vm, t);
    return (t->vm_flags & TF_CUSTOM_SETATTR) != 0;
}
bool pyl_type_has_custom_delattr(VM &vm, Type *t) {
    type_refresh_hooks(vm, t);
    return (t->vm_flags & TF_CUSTOM_DELATTR) != 0;
}
bool pyl_type_has_custom_getattribute(VM &vm, Type *t) {
    type_refresh_hooks(vm, t);
    return (t->vm_flags & TF_CUSTOM_GETATTRIBUTE) != 0;
}
static bool dict_has_str_readonly(const Dict *d, Str *name, uint32_t kh) {
    if (!d || d->elive == 0 || !d->entries)
        return false;
    if (!d->generic && d->index && d->icap > 0) {
        uint32_t mask = d->icap - 1;
        if (uint8_t *ctrl = dict_ctrl(d)) {
            uint8_t tag = dict_h2(kh);
            uint32_t pos = kh & mask;
            for (uint32_t g = 0; g < d->icap; g += 16, pos = (pos + 16) & mask) {
                uint16_t matches = ::pyl::simd::swiss_match_tag(ctrl + pos, tag);
                while (matches) {
                    uint32_t bit = (uint32_t)__builtin_ctz(matches);
                    uint32_t j = (pos + bit) & mask;
                    uint32_t s = d->index[j];
                    if (s && s != DICT_TOMB) {
                        const Entry &e = d->entries[s - 1];
                        if (v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR) {
                            Str *key = (Str *)v_ptr(e.k);
                            if (key == name || (key->len == name->len && str_hash_lazy(key) == kh &&
                                                (name->len == 0 || memcmp(key->data, name->data, name->len) == 0))) {
                                return e.v != VAL_UNDEF;
                            }
                        }
                    }
                    matches &= matches - 1u;
                }
                if (::pyl::simd::swiss_match_empty(ctrl + pos))
                    return false;
            }
            return false;
        }
        uint32_t j = kh & mask;
        while (d->index[j]) {
            if (d->index[j] != DICT_TOMB) {
                const Entry &e = d->entries[d->index[j] - 1];
                if (v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR) {
                    Str *key = (Str *)v_ptr(e.k);
                    if (key == name || (key->len == name->len && str_hash_lazy(key) == kh &&
                                        (name->len == 0 || memcmp(key->data, name->data, name->len) == 0))) {
                        return e.v != VAL_UNDEF;
                    }
                }
            }
            j = (j + 1) & mask;
        }
        return false;
    }
    for (uint32_t i = 0; i < d->esize; i++) {
        const Entry &e = d->entries[i];
        if (e.k == VAL_UNDEF || e.v == VAL_UNDEF)
            continue;
        if (v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR) {
            Str *key = (Str *)v_ptr(e.k);
            if (key == name || (key->len == name->len && str_hash_lazy(key) == kh &&
                                (name->len == 0 || memcmp(key->data, name->data, name->len) == 0))) {
                return true;
            }
        }
    }
    return false;
}
bool pyl_type_has_finalizer(VM &vm, Type *t) {
    // GC 终结预扫专用：零分配、零加根、零写屏障（不触碰 attr_cache 与 root_arg）。
    // 必须在 GC 入口 gc_ensure_del_str 之后调用（gc_minor/gc_full/gc_check 均先确保）。
    uint32_t ep = vm.type_dict_epoch ? vm.type_dict_epoch : 1u;
    if (t->del_epoch == ep && t->del_epoch != 0)
        return (t->vm_flags & TF_HAS_DEL) != 0;
    uint32_t f = t->vm_flags & ~TF_HAS_DEL;
    if (vm.gc.del_str) {
        uint32_t kh = str_hash_lazy(vm.gc.del_str);
        Type *owner = nullptr;
        for (uint32_t i = 0; i < t->nmro; i++) {
            Type *mt = t->mro[i];
            if (!mt)
                continue;
            if (dict_has_str_readonly(mt->dict, vm.gc.del_str, kh)) {
                owner = mt;
                break;
            }
        }
        if (owner && owner != vm.object_type)
            f |= TF_HAS_DEL;
    }
    t->vm_flags = f;
    t->del_epoch = ep;
    return (f & TF_HAS_DEL) != 0;
}

// ---------------- 属性协议 ----
static Value bind_method(VM &vm, Value self, Value func) {
    Bound *b = (Bound *)gc_alloc(vm, T_BOUND, sizeof(Bound));
    b->self = self;
    b->func = func;
    // Bound 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：self/func 可为幼年引用（审计-11 C2）
    gc_barrier(vm, (GCObject *)b, self);
    gc_barrier(vm, (GCObject *)b, func);
    return v_ptrv(b);
}

// ---------------- 通用描述符协议（ORM 兼容轮 / P4 统一）----------------
// 前置声明：本段在 super_getattr / inst_attr_get 定义之前，描述符回落与实例字典读取复用既有实现。
static bool try_call_swallows(VM &vm, Value f, Value *args, uint32_t nargs, uint32_t n_kinds, const ExcKind *kinds,
                              Value *out);
static bool inst_attr_get(VM &vm, Handle<Instance> in, Str *name, Value *out);

// 描述符能力位挂在“值对象的类型”上（该类型的实例是否有 __get__/__set__/__delete__/__set_name__），
// 与 hook_epoch 同型按 vm.type_dict_epoch 惰性重算：类字典任何写/删都会 ++epoch，旧缓存自然作废。
// MRO 查找限定类字典（硬不变式：非 generic），不会跑用户 __eq__/__hash__，无重入。
static void type_refresh_descr_flags(VM &vm, Type *t) {
    uint32_t ep = vm.type_dict_epoch ? vm.type_dict_epoch : 1u;
    if (t->descr_epoch == ep && t->descr_epoch != 0)
        return;
    uint32_t f = t->vm_flags & ~(TF_HAS_GET | TF_HAS_SET | TF_HAS_DELETE | TF_HAS_SET_NAME);
    static const char *const NAMES[4] = {"__get__", "__set__", "__delete__", "__set_name__"};
    static const uint32_t BITS[4] = {TF_HAS_GET, TF_HAS_SET, TF_HAS_DELETE, TF_HAS_SET_NAME};
    for (int i = 0; i < 4; i++) {
        if (type_find_attr(vm, t, pyl_str_c(vm, NAMES[i])) != VAL_UNDEF)
            f |= BITS[i];
    }
    t->vm_flags = f;
    t->descr_epoch = ep;
}

uint32_t pyl_descr_kind(VM &vm, Value v) {
    if (!v_is_ptr(v))
        return 0;
    GCObject *o = v_ptr(v);
    if (o->tt == T_WRAPPER) { // 原生三件套 = 原生描述符实现（P4 起不再走特殊分派）
        Wrapper *w = (Wrapper *)o;
        return w->kind == W_PROPERTY ? (TF_HAS_GET | TF_HAS_SET | TF_HAS_DELETE) : TF_HAS_GET;
    }
    if (o->tt != T_INSTANCE)
        return 0;
    // 脚本描述符（含 property/classmethod/staticmethod 的脚本子类：其 MRO 里有原生 dunder）
    Type *t = ((Instance *)o)->type;
    type_refresh_descr_flags(vm, t);
    return t->vm_flags & (TF_HAS_GET | TF_HAS_SET | TF_HAS_DELETE);
}

// 原生描述符载荷（T_WRAPPER 或三类型脚本子类实例的载荷）：不属于分派，仅服务 getset 字段读取。
static Value descr_native_payload(VM &vm, Value obj) {
    if (!v_is_ptr(obj))
        return VAL_UNDEF;
    GCObject *o = v_ptr(obj);
    if (o->tt == T_WRAPPER)
        return obj;
    if (o->tt != T_INSTANCE)
        return VAL_UNDEF;
    uint8_t pk = ((Instance *)o)->type->payload_kind;
    if (pk == PK_PROPERTY || pk == PK_CLASSMETHOD || pk == PK_STATICMETHOD) {
        Value p = pyl_payload(vm, obj, pk);
        if (v_is_ptr(p) && v_ptr(p)->tt == T_WRAPPER)
            return p;
    }
    return VAL_UNDEF;
}

// getset 字段读取（CPython property.fget/fset/fdel/__doc__、classmethod/staticmethod.__func__、
// 三者 __isabstractmethod__）：原生载荷直读，不绑定（数据描述符语义）。
// 载荷 T_WRAPPER 可搬且函数 attrs 可为 generic 字典：键 __hash__/__eq__ 可重入搬迁，
// 跨 dict_get_str 不得复用入口裸 Wrapper*（每次从 Root<Value> 重取）。
static bool descr_field_get(VM &vm, Value obj, Str *name, Value *out) {
    Root<Value> pobj(vm, obj);
    Value wv = descr_native_payload(vm, pobj.get());
    if (wv == VAL_UNDEF)
        return false;
    Root<Value> pw(vm, wv);
    auto W = [&]() -> Wrapper * { return (Wrapper *)v_ptr(pw.get()); };
    if (W()->kind == W_PROPERTY) {
        if (str_eq(name, pyl_str_c(vm, "fget"))) {
            *out = W()->a;
            return true;
        }
        if (str_eq(name, pyl_str_c(vm, "fset"))) {
            *out = W()->b;
            return true;
        }
        if (str_eq(name, pyl_str_c(vm, "fdel"))) {
            *out = W()->c;
            return true;
        }
        if (str_eq(name, pyl_str_c(vm, "__doc__"))) {
            *out = W()->d;
            return true;
        }
    } else if (str_eq(name, pyl_str_c(vm, "__func__"))) {
        *out = W()->a;
        return true;
    }
    if (str_eq(name, pyl_str_c(vm, "__isabstractmethod__"))) {
        Str *abl = pyl_str_c(vm, "__isabstractmethod__"); // 先驻留：分配后可搬迁 Wrapper
        int ncheck = W()->kind == W_PROPERTY ? 3 : 1;
        for (int i = 0; i < ncheck; i++) { // nogc: 只产出布尔，本轮不产根
            Value f = i == 0 ? W()->a : i == 1 ? W()->b : W()->c;
            if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION && ((Function *)v_ptr(f))->attrs) {
                Root<Value> lpf(RootLocalTag{}, vm, f);
                Function *fn = (Function *)v_ptr(lpf.get());
                Value av;
                if (dict_get_str(vm, ::pyl::root_arg(vm, fn->attrs), abl, &av) && pyl_truthy(vm, av)) {
                    *out = VAL_TRUE;
                    return true;
                }
            }
        }
        *out = VAL_FALSE;
        return true;
    }
    return false;
}

// 描述符 dunder 目标：T_WRAPPER 取对应原生类型字典里的 __get__/__set__/__delete__；
// T_INSTANCE 沿其类型 MRO 查找（子类覆写自然生效）。类字典非 generic，无用户代码。
static Value descr_dunder(VM &vm, Value descr, const char *name) {
    if (!v_is_ptr(descr))
        return VAL_UNDEF;
    GCObject *o = v_ptr(descr);
    if (o->tt == T_WRAPPER) {
        Wrapper *w = (Wrapper *)o;
        uint8_t pk = w->kind == W_PROPERTY ? PK_PROPERTY : w->kind == W_CLASSMETHOD ? PK_CLASSMETHOD : PK_STATICMETHOD;
        Type *pt = vm.prim_types[pk];
        Value out;
        if (pt && pt->dict && dict_get_str(vm, ::pyl::root_arg(vm, pt->dict), pyl_str_c(vm, name), &out))
            return out;
        return VAL_UNDEF;
    }
    if (o->tt != T_INSTANCE)
        return VAL_UNDEF;
    return type_find_attr(vm, ((Instance *)o)->type, pyl_str_c(vm, name));
}

// (owner type, name) 的描述符目标缓存：ORM 热路径（GETFIELD IC）命中后直取 descr/get_fn。
// 失效口径同 attr_cache：vm.type_dict_epoch 变即整槽作废；GC 只遍历当代 Value。
bool pyl_descr_cache_get(VM &vm, Type *t, Str *name, Value *descr_out, Value *get_out, Value *set_out, Value *del_out,
                         uint32_t *kind_out) {
    uint32_t ep = vm.type_dict_epoch;
    DescrCacheEntry *ce = &t->descr_cache[str_hash_lazy(name) & (TYPE_DESCR_CACHE_SLOTS - 1)];
    if (ep && ce->name == name && ce->epoch == ep) {
        if (!ce->kind)
            return false;
        *descr_out = ce->descr;
        *get_out = ce->get_fn;
        *set_out = ce->set_fn;
        *del_out = ce->del_fn;
        *kind_out = ce->kind;
        return true;
    }
    Root<Value> pname(vm, v_ptrv(name));
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    Value cv = type_find_attr(vm, t, name);
    name = NAME();
    uint32_t dk = v_is_ptr(cv) ? pyl_descr_kind(vm, cv) : 0;
    if (!v_is_ptr(cv) || !dk) {
        // 负缓存：当前 epoch 内该类无此描述符；类字典变更会递增 type_dict_epoch 使槽失效
        if (ep) {
            ce->name = name;
            ce->descr = VAL_UNDEF;
            ce->get_fn = VAL_UNDEF;
            ce->set_fn = VAL_UNDEF;
            ce->del_fn = VAL_UNDEF;
            ce->epoch = ep;
            ce->kind = 0;
            gc_barrier(vm, (GCObject *)t, v_ptrv(name));
        }
        return false;
    }
    cv = type_find_attr(vm, t, name); // 能力位刷新可能驻留名字：按现地址重取
    name = NAME();
    if (!v_is_ptr(cv))
        return false;
    Root<Value> pcv(RootLocalTag{}, vm, cv);
    Value g = VAL_UNDEF, s = VAL_UNDEF, d = VAL_UNDEF;
    Root<Value> pg(RootLocalTag{}, vm, g), ps(RootLocalTag{}, vm, s), pd(RootLocalTag{}, vm, d);
    if (dk & TF_HAS_GET)
        g = descr_dunder(vm, pcv.get(), "__get__");
    if (dk & TF_HAS_SET)
        s = descr_dunder(vm, pcv.get(), "__set__");
    if (dk & TF_HAS_DELETE)
        d = descr_dunder(vm, pcv.get(), "__delete__");
    cv = pcv.get();
    name = NAME();
    ce->name = name;
    ce->descr = cv;
    ce->get_fn = g;
    ce->set_fn = s;
    ce->del_fn = d;
    ce->epoch = ep;
    ce->kind = dk;
    if (ep) { // epoch 0 = 启动窗（类字典还在直写）：不进 GC 遍历口径
        gc_barrier(vm, (GCObject *)t, v_ptrv(name));
        gc_barrier(vm, (GCObject *)t, cv);
        if (g != VAL_UNDEF)
            gc_barrier(vm, (GCObject *)t, g);
        if (s != VAL_UNDEF)
            gc_barrier(vm, (GCObject *)t, s);
        if (d != VAL_UNDEF)
            gc_barrier(vm, (GCObject *)t, d);
    }
    *descr_out = cv;
    *get_out = g;
    *set_out = s;
    *del_out = d;
    *kind_out = dk;
    return true;
}

// 调 __get__(descr, obj, objtype)：1=已取值（*out）；0=无 __get__；-1=抛 AttributeError（*exc），
// 其余异常原样上抛。显式传 self，避免构造 T_BOUND；descr 可搬 → Root<Value> + 调用后按槽重取。
static int descr_get_call(VM &vm, Value descr, Value obj, Value objtype, Value *out, Value *exc) {
    ReentryGuard reentry_guard(vm, "descr_get_call");
    Root<Value> pd(vm, descr), pobj(vm, obj), pot(vm, objtype);
    Value fn = descr_dunder(vm, pd.get(), "__get__");
    if (fn == VAL_UNDEF)
        return 0;
    Root<Value> pf(vm, fn);
    Value args[3] = {pd.get(), pobj.get(), pot.get()};
    Value r;
    if (pyl_pcall(vm, pf.get(), args, 3, &r) == 0) {
        *out = r;
        return 1;
    }
    if (!exc_is(vm, r, EXC_ATTRIBUTE))
        pyl_throw(vm, r);
    *exc = r;
    return -1;
}

Value pyl_lookup_special(VM &vm, Value self, Str *name) {
    Root<Value> pself(vm, self);
    Root<Value> pname(vm, v_ptrv(name));
    Value tv = pyl_type_of(vm, pself.get());
    if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_TYPE))
        return VAL_UNDEF;
    Root<Value> ptv(vm, tv);
    Value raw = type_find_attr(vm, (Type *)v_ptr(ptv.get()), (Str *)v_ptr(pname.get()));
    if (raw == VAL_UNDEF)
        return VAL_UNDEF;
    Root<Value> praw(vm, raw);
    Value rv = praw.get();
    if (v_is_ptr(rv) && v_ptr(rv)->tt == T_FUNCTION)
        return bind_method(vm, pself.get(), rv);
    uint32_t dk = pyl_descr_kind(vm, rv);
    if (dk & TF_HAS_GET) {
        Value out = VAL_UNDEF, exc = VAL_UNDEF;
        int rc = descr_get_call(vm, praw.get(), pself.get(), ptv.get(), &out, &exc);
        if (rc > 0)
            return out;
        if (rc < 0)
            pyl_throw(vm, exc);
        return praw.get();
    }
    return praw.get();
}

static void descr_set_call(VM &vm, Value descr, Value obj, Value v) {
    ReentryGuard reentry_guard(vm, "descr_set_call");
    Root<Value> pd(vm, descr), pobj(vm, obj), pv(vm, v);
    Value fn = descr_dunder(vm, pd.get(), "__set__");
    if (fn == VAL_UNDEF)
        pyl_error(vm, EXC_ATTRIBUTE, "__set__");
    Root<Value> pf(vm, fn);
    Value args[3] = {pd.get(), pobj.get(), pv.get()};
    pyl_call(vm, pf.get(), args, 3); // 返回值丢弃（CPython 同）
}

// 已从 Type.descr_cache 取到 __set__/__delete__ 目标的快速入口（省一次类字典查找）。
void pyl_descr_set_call_fn(VM &vm, Value descr, Value fn, Value obj, Value v) {
    ReentryGuard reentry_guard(vm, "pyl_descr_set_call_fn");
    Root<Value> pd(vm, descr), pf(vm, fn), pv(vm, v);
    Value args[3] = {pd.get(), obj, pv.get()};
    pyl_call(vm, pf.get(), args, 3);
}

static void descr_del_call_fn(VM &vm, Value descr, Value fn, Value obj) {
    ReentryGuard reentry_guard(vm, "descr_del_call_fn");
    Root<Value> pd(vm, descr), pf(vm, fn);
    Value args[2] = {pd.get(), obj};
    pyl_call(vm, pf.get(), args, 2);
}

static void descr_del_call(VM &vm, Value descr, Value obj) {
    ReentryGuard reentry_guard(vm, "descr_del_call");
    Root<Value> pd(vm, descr), pobj(vm, obj);
    Value fn = descr_dunder(vm, pd.get(), "__delete__");
    if (fn == VAL_UNDEF)
        pyl_error(vm, EXC_ATTRIBUTE, "__delete__");
    Root<Value> pf(vm, fn);
    Value args[2] = {pd.get(), pobj.get()};
    pyl_call(vm, pf.get(), args, 2); // 返回值丢弃（CPython 同）
}

// 实例访问的通用描述符分支（CPython object.__getattribute__ 状态机）：
// 数据描述符先于实例字典；非数据描述符在实例字典之后。返回 0 = 不是通用描述符，调用方走旧路径；
// 1 = 已产出（*out）；-1 = swallow_attr 模式下 __get__ 抛 AttributeError（三参 getattr 视同未命中）。
static int descr_instance_get(VM &vm, Value obj, Str *name, Value cv, Value *out, bool swallow_attr, bool use_getattr) {
    if (!v_is_ptr(cv))
        return 0;
    Root<Value> pobj(vm, obj);
    Root<Value> pname(vm, v_ptrv(name)); // 慢路径跨回调未挂根 name 可被 Major GC 回收（L3）
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    Root<Value> pcv(RootLocalTag{}, vm, cv); // pyl_descr_kind 首次刷新可能驻留名字（分配搬迁）：先钉住
    uint32_t dk = pyl_descr_kind(vm, pcv.get());
    if (!dk)
        return 0;
    auto IN = [&]() -> Instance * { return (Instance *)v_ptr(pobj.get()); };
    auto attr_fallback = [&](Value *excp, Value *res) -> int {
        // __get__ 抛 AttributeError：有 __getattr__ 则回落调用（CPython slot_tp_getattr_hook），否则按模式处理
        Root<Value> pexc(vm, *excp);
        Value ga = VAL_UNDEF;
        if (use_getattr)
            ga = type_find_attr(vm, IN()->type, pyl_rstr(vm, RID_GETATTR));
        if (ga != VAL_UNDEF) {
            Root<Value> pga(vm, ga);
            Value gargs[2] = {pobj.get(), pname.get()};
            if (swallow_attr) {
                static const ExcKind ATTRK[] = {EXC_ATTRIBUTE};
                return try_call_swallows(vm, pga.get(), gargs, 2, 1, ATTRK, res) ? 1 : -1;
            }
            *res = pyl_call(vm, pga.get(), gargs, 2);
            return 1;
        }
        if (swallow_attr)
            return -1;
        pyl_throw(vm, pexc.get());
        return 0; // 不可达（pyl_throw 不返回），仅为编译器的返回路径完整性
    };
    if (dk & (TF_HAS_SET | TF_HAS_DELETE)) { // 数据描述符
        if (v_is_ptr(pcv.get()) && v_ptr(pcv.get())->tt == T_WRAPPER) {
            Wrapper *w = (Wrapper *)v_ptr(pcv.get());
            if (w->kind == W_PROPERTY && w->a != VAL_NONE) { // 原生 property 直调 getter（免 __get__ 分派）
                Root<Value> pget(vm, w->a);
                Value self = pobj.get();
                Value r;
                int rc = pyl_pcall(vm, pget.get(), &self, 1, &r);
                if (rc == 0) {
                    *out = r;
                    return 1;
                }
                if (!exc_is(vm, r, EXC_ATTRIBUTE))
                    pyl_throw(vm, r);
                return attr_fallback(&r, out);
            }
        }
        if (!(dk & TF_HAS_GET)) { // 只有 __set__/__delete__：返回描述符对象本身（同文档口径）
            *out = pcv.get();
            return 1;
        }
        Value exc;
        int rc = descr_get_call(vm, pcv.get(), pobj.get(), v_ptrv(IN()->type), out, &exc);
        if (rc > 0)
            return 1;
        if (rc < 0)
            return attr_fallback(&exc, out);
        *out = pcv.get(); // HAS_GET 与 __get__ 不一致（类字典并发修改的防御）：按对象本身
        return 1;
    }
    Value iv;
    if (inst_attr_get(vm, ::pyl::root_arg(vm, IN()), NAME(), &iv)) { // 非数据描述符：实例字典优先
        *out = iv;
        return 1;
    }
    if (v_is_ptr(pcv.get()) && v_ptr(pcv.get())->tt == T_WRAPPER) {
        Wrapper *w = (Wrapper *)v_ptr(pcv.get());
        if (w->kind == W_STATICMETHOD) {
            *out = w->a;
            return 1;
        }
        if (w->kind == W_CLASSMETHOD) {
            Root<Value> pfn(vm, w->a);
            *out = bind_method(vm, v_ptrv(IN()->type), pfn.get());
            return 1;
        }
    }
    Value exc;
    int rc = descr_get_call(vm, pcv.get(), pobj.get(), v_ptrv(IN()->type), out, &exc);
    if (rc > 0)
        return 1;
    if (rc < 0)
        return attr_fallback(&exc, out);
    *out = pcv.get();
    return 1;
}

// 类访问（C.x）：脚本描述符以 (obj, objtype) 调 __get__——类字典属性 obj=None、objtype=C；
// 元类属性 obj=C、objtype=meta（CPython type_getattro 的两段分支）。
// 返回 false = 非通用描述符，调用方走旧特判；true 时 *out 已产出。
static bool descr_class_get(VM &vm, Value cv, Value obj, Value objtype, Value *out) {
    if (!v_is_ptr(cv))
        return false;
    Root<Value> pcv(RootLocalTag{}, vm, cv); // 同上：刷新可能驻留名字，先钉住
    uint32_t dk = pyl_descr_kind(vm, pcv.get());
    if (!dk)
        return false;
    if (!(dk & TF_HAS_GET)) { // 数据描述符无 __get__：类访问返回描述符对象本身
        *out = pcv.get();
        return true;
    }
    if (v_is_ptr(pcv.get()) && v_ptr(pcv.get())->tt == T_WRAPPER) {
        Wrapper *w = (Wrapper *)v_ptr(pcv.get());
        if (w->kind == W_STATICMETHOD) {
            *out = w->a;
            return true;
        }
        if (w->kind == W_CLASSMETHOD) {
            Value owner = objtype;
            if (v_is_none(owner)) {
                if (v_is_none(obj))
                    pyl_error(vm, EXC_TYPE, "__get__(None, None) is invalid");
                owner = pyl_type_of(vm, obj);
            }
            Root<Value> pfn(vm, w->a);
            *out = bind_method(vm, owner, pfn.get());
            return true;
        }
        if (w->kind == W_PROPERTY && v_is_none(obj)) {
            *out = pcv.get();
            return true;
        }
    }
    Value exc;
    int rc = descr_get_call(vm, pcv.get(), obj, objtype, out, &exc);
    if (rc > 0)
        return true;
    if (rc < 0)
        pyl_throw(vm, exc);
    *out = pcv.get();
    return true;
}

// 元类数据描述符优先（CPython type_getattro 第一阶段）：类对象属性查找先看
// type(C) 的 MRO 上是否有数据描述符（__set__/__delete__），有则先于 C 自身类字典调用。
// 返回 1=*out 已产出；-1=__get__ 抛 AttributeError（*exc 带异常）；0=无数据描述符。
static int meta_data_descr_get(VM &vm, Type *t, Value obj, Str *name, Value *out, Value *exc) {
    Type *mt = t->meta;
    if (!mt || mt == t || mt == vm.prim_types[PK_TYPE])
        return 0;
    Value mv = type_find_attr(vm, mt, name);
    if (mv == VAL_UNDEF || !v_is_ptr(mv))
        return 0;
    Root<Value> lpmv(RootLocalTag{}, vm, mv);
    uint32_t dk = pyl_descr_kind(vm, lpmv.get());
    if (!(dk & (TF_HAS_SET | TF_HAS_DELETE)))
        return 0;
    if (!(dk & TF_HAS_GET)) { // 仅 __set__/__delete__：描述符对象本身
        *out = lpmv.get();
        return 1;
    }
    Value mtype_v = v_ptrv(mt);
    int rc = descr_get_call(vm, lpmv.get(), obj, mtype_v, out, exc);
    if (rc > 0)
        return 1;
    if (rc < 0)
        return -1;
    *out = lpmv.get(); // HAS_GET 与 __get__ 不一致（并发修改类字典的防御）
    return 1;
}

// 属性解析产物（内联缓存消费，技术方案 §5.3）

// 内建值的类字典回落：方法表未命中后由下方三处属性路径回落。
static bool builtin_clsdict_lookup(VM &vm, PrimKind k, Str *name, Value *raw) {
    Type *t = vm.prim_types[k];
    if (!t)
        return false;
    if (k == PK_DATETIME) {
        // datetime 原生类型以脚本 date 为基类：沿 MRO 继承 weekday/isocalendar 等
        for (uint32_t i = 0; i < t->nmro; i++) {
            Type *c = t->mro[i];
            if (c && c->dict && dict_get_str(vm, ::pyl::root_arg(vm, c->dict), name, raw))
                return true;
        }
        return false;
    }
    return t->dict && dict_get_str(vm, ::pyl::root_arg(vm, t->dict), name, raw);
}

// 内建值的类字典属性解析：描述符统一走 __get__（原生三件套含在内），普通函数绑 self。
static Value builtin_clsdict_resolve(VM &vm, PrimKind k, Value obj, Value cv) {
    if (v_is_ptr(cv) && pyl_descr_kind(vm, cv) != 0) {
        Value out, exc;
        int rc = descr_get_call(vm, cv, obj, v_ptrv(vm.prim_types[k]), &out, &exc);
        if (rc > 0)
            return out;
        if (rc < 0)
            pyl_throw(vm, exc);
        return cv; // 无 __get__ 的数据描述符：对象本身
    }
    if (v_is_ptr(cv) && (v_ptr(cv)->tt == T_FUNCTION || v_ptr(cv)->tt == T_NATIVE))
        return bind_method(vm, obj, cv);
    return cv;
}

// 实例属性读取的唯一咽喉点：字典模式走 attrs；shape 快速模式走槽数组。
static bool attrs_name_traceback(const Str *n) {
    return n && n->len == 13 && memcmp(n->data, "__traceback__", 13) == 0;
}
static bool attrs_name_dict(const Str *n) { return n && n->len == 8 && memcmp(n->data, "__dict__", 8) == 0; }
static bool inst_attr_get(VM &vm, Handle<Instance> hin, Str *name, Value *out) {
    Root<Value> pname(vm, v_ptrv(name));
    // 延迟 traceback：首次读取 __traceback__ 才物化文本（避免展开期读盘/格式化）。
    if (attrs_name_traceback(name))
        pyl_materialize_lazy_traceback(vm, hin.value());
    name = (Str *)v_ptr(pname.get());
    Root<Instance> in(vm, hin.value());
    if (in->attrs)
        return dict_get_str(vm, ::pyl::root_arg(vm, in->attrs), name, out);
    if (!in->shape)
        return false;
    int32_t sl = shape_find_slot(in->shape, name);
    if (sl < 0)
        return false;
    Value v = VAL_UNDEF;
    {
        NoGCGuard ng(vm);
        Instance *ip = in.raw(ng);
        v = (ip->slots && (uint32_t)sl < inst_cap(ip)) ? ip->slots[sl] : VAL_UNDEF;
    }
    if (v == VAL_UNDEF)
        return false;
    *out = v;
    return true;
}
// 宿主/VM 内部读实例自身属性（不经描述符/__getattr__）：字典模式或 shape 槽。
bool pyl_inst_attr_get(VM &vm, Value obj, Str *name, Value *out) {
    if (!v_is_ptr(obj) || v_ptr(obj)->tt != T_INSTANCE)
        return false;
    return inst_attr_get(vm, ::pyl::root_arg(vm, (Instance *)v_ptr(obj)), name, out);
}
// 内部元数据读：attrs 只按 str 键探测，不跑用户 __hash__/__eq__（异常打印/链接专用）。
bool pyl_inst_attr_get_internal(VM &vm, Value obj, Str *name, Value *out) {
    if (!v_is_ptr(obj) || v_ptr(obj)->tt != T_INSTANCE)
        return false;
    Instance *in = (Instance *)v_ptr(obj);
    if (in->attrs)
        return dict_get_str_internal(vm, ::pyl::root_arg(vm, in->attrs), name, out);
    if (!in->shape)
        return false;
    int32_t sl = shape_find_slot(in->shape, name);
    if (sl < 0)
        return false;
    Value v = (in->slots && (uint32_t)sl < inst_cap(in)) ? in->slots[sl] : VAL_UNDEF;
    if (v == VAL_UNDEF)
        return false;
    *out = v;
    return true;
}

int pyl_lookup_attr(VM &vm, Value obj, Str *name, Value *raw) {
    Root<Value> pname(vm, v_ptrv(name));
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    if (v_is_ptr(obj)) {
        GCObject *o = v_ptr(obj);
        if (o->tt == T_INSTANCE) {
            // 实例字典/类字典查找可重入键 __eq__（generic 表）与分配：typed 根，每次从根槽重取。
            Root<Instance> robj(vm, (Instance *)o);
            auto IN = [&]() -> Instance * {
                NoGCGuard nogc(vm);
                return robj.raw(nogc);
            };
            Instance *in = IN();
            // 实例级 __getattribute__ 覆写：所有名字（含 __class__/__dict__）都必须走用户钩子，IC 让路。
            if (pyl_type_has_custom_getattribute(vm, in->type))
                return 3;
            in = IN(); // 钩子判定可能驻留名字
            name = NAME();
            if (dunder_name(name, 8) && (str_eq(name, pyl_rstr(vm, RID_CLASS)) || str_eq(name, pyl_rstr(vm, RID_DICT))))
                return 3; // __class__ / __dict__ 与 pyl_getattr 同序，不走 attrs 遮蔽
            in = IN();    // pyl_rstr 首用可分配搬迁
            name = NAME();
            // 描述符三类型实例（真类型化轮）：getset 字段直读在 pyl_getattr——类字典原生一律慢路径
            if (in->type->payload_kind == PK_PROPERTY || in->type->payload_kind == PK_CLASSMETHOD ||
                in->type->payload_kind == PK_STATICMETHOD)
                return 3;
            Value cv = type_find_attr(vm, in->type, name);
            // 类字典 MRO 遍历可重入键 __eq__：实例可能已搬迁，后续 inst_attr_get 必须用现地址
            in = IN();
            name = NAME();
            if (cv != VAL_UNDEF) {
                Root<Value> lpcv(RootLocalTag{}, vm, cv); // inst_attr_get 可重入搬迁：cv 随槽更新，未命中回填时不悬垂
                if (pyl_descr_kind(vm, lpcv.get()) != 0)
                    return 3; // property/class/static（含三类型子类实例）
                              // 与脚本通用描述符：慢路径（kind2 值缓存按
                              // tt<<8 键会跨实例串值，且必须走 __get__）
                Value out;
                if (inst_attr_get(vm, ::pyl::root_arg(vm, in), name, &out)) {
                    *raw = out;
                    return 2;
                }
                name = NAME();
                // inst_attr_get 可重入（generic attrs 键 __eq__）删除类属性：不得缓存/返回已删的旧 cv，
                // 按未命中交慢路径回落 __getattr__/AttributeError（H17）。
                cv = type_find_attr(vm, IN()->type, name);
                if (cv == VAL_UNDEF)
                    return 3;
                if (v_is_ptr(cv) &&
                    (v_ptr(cv)->tt == T_FUNCTION || v_ptr(cv)->tt == T_NATIVE || v_ptr(cv)->tt == T_LRU)) {
                    *raw = cv;
                    return 1;
                }
                *raw = cv;
                return 2;
            }
            Value out;
            if (inst_attr_get(vm, ::pyl::root_arg(vm, in), name, &out)) {
                *raw = out;
                return 2;
            }
            return 3; // __getattr__ / AttributeError 慢路径
        }
        if (o->tt == T_TYPE || o->tt == T_MODULE || o->tt == T_FUNCTION || o->tt == T_PLUGIN)
            return 3;
        if (o->tt == T_WRAPPER)
            return 3; // 描述符三类型（真类型化轮）：getset 字段直读与方法绑定
                      // 全走 pyl_getattr 慢路径——类型字典原生不得在此按方法绑
        if (o->tt == T_LRU)
            return 3; // 含 __wrapped__ 等实例异质属性，走慢路径
        if (o->tt == T_ARRAY) {
            // 名字比较要 intern（可分配搬迁）：本分支内钉住 array，prim_kind 再取现态
            Root<Value> lpobj(RootLocalTag{}, vm, obj);
            if (str_eq(name, pyl_str_c(vm, "typecode")) || str_eq(name, pyl_str_c(vm, "itemsize")))
                return 3; // 同上：各 array 实例 typecode/itemsize 不同，不能按 tt<<8 缓存
        }
        PrimKind k = prim_kind(vm, obj);
        if (vm.method_tables[k]) {
            Value out;
            if (dict_get_str(vm, ::pyl::root_arg(vm, vm.method_tables[k]), name, &out)) {
                *raw = out;
                return 1; // bind self=obj
            }
            name = NAME();
        }
        {
            Value cv;
            if (builtin_clsdict_lookup(vm, k, name, &cv)) {
                if (pyl_descr_kind(vm, cv) != 0)
                    return 3;
                *raw = cv;
                return (v_is_ptr(cv) && (v_ptr(cv)->tt == T_FUNCTION || v_ptr(cv)->tt == T_NATIVE)) ? 1 : 2;
            }
        }
        return 3;
    }
    return 3;
}

// 下方 super_getattr 的只读快查（OP_SELF 用）：非 bind 形态、MRO 命中原始函数/native 才成功。
bool pyl_super_method_lookup(VM &vm, Super *sp, Str *name, Value *fn_out, Value *self_out) {
    Root<Super> rsp(vm, sp);
    Root<Value> pname(vm, v_ptrv(name));
    auto SP = [&]() -> Super * {
        Value v = rsp.value();
        return (v_is_ptr(v) && v_ptr(v)) ? (Super *)v_ptr(v) : nullptr;
    };
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    if (v_is_ptr(SP()->bind))
        return false;
    Type *t = nullptr;
    Value ob = SP()->obj;
    if (v_is_ptr(ob) && v_ptr(ob)->tt == T_INSTANCE)
        t = ((Instance *)v_ptr(ob))->type;
    else if (v_is_ptr(ob) && v_ptr(ob)->tt == T_TYPE)
        t = (Type *)v_ptr(ob);
    if (!t)
        return false;
    uint32_t from = 0;
    Type *cls = SP()->cls;
    for (uint32_t i = 0; i < t->nmro; i++)
        if (t->mro[i] == cls) {
            from = i + 1;
            break;
        }
    for (uint32_t j = from; j < t->nmro; j++) {
        Dict *d = t->mro[j]->dict;
        Value out;
        if (!(d && dict_get_str(vm, ::pyl::root_arg(vm, d), NAME(), &out)))
            continue;
        if (v_is_ptr(out) && (v_ptr(out)->tt == T_FUNCTION || v_ptr(out)->tt == T_NATIVE)) {
            Value ob2 = SP()->obj; // 查找可重入搬迁：按根槽重取
            *fn_out = out;
            *self_out = (v_is_ptr(ob2) && v_ptr(ob2)->tt == T_INSTANCE) ? ob2 : VAL_NOSELF;
            return true;
        }
        return false; // 描述符/普通值：交完整 super_getattr
    }
    return false;
}

// super 代理属性查找：沿 obj 实际类型 MRO 中 cls 之后的区间
static Value super_getattr(VM &vm, Handle<Super> hsp, Str *name) {
    Root<Super> sp(vm, hsp.value());
    Root<Value> pname(vm, v_ptrv(name));
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    // 内省属性（CPython 同）：__thisclass__ = 起点类
    if (str_eq(name, pyl_str_c(vm, "__thisclass__")))
        return v_ptrv(sp->cls);
    if (str_eq(name, pyl_str_c(vm, "__self__")))
        return v_is_ptr(sp->bind) ? sp->bind : sp->obj;
    // 沿 obj 的类型的 MRO
    Type *t = nullptr;
    if (v_is_ptr(sp->obj) && v_ptr(sp->obj)->tt == T_INSTANCE)
        t = ((Instance *)v_ptr(sp->obj))->type;
    else if (v_is_ptr(sp->obj) && v_ptr(sp->obj)->tt == T_TYPE)
        t = (Type *)v_ptr(sp->obj);
    if (!t)
        pyl_error(vm, EXC_TYPE, "super(cls, obj): obj is not an instance of cls");
    Value out = VAL_UNDEF;
    uint32_t from = 0; // 起点类在 MRO 里的下标 + 1；不在则 0
    for (uint32_t i = 0; i < t->nmro; i++)
        if (t->mro[i] == sp->cls) {
            from = i + 1;
            break;
        }
    // 取到的方法绑定到谁：常规是 obj；元类方法里的 super.__call__ 绑定到首参 cls
    for (uint32_t j = from; j < t->nmro; j++) { // nogc: 命中即返回，至多产出一个绑定方法
        Dict *d = t->mro[j]->dict;
        name = NAME();
        if (!(d && dict_get_str(vm, ::pyl::root_arg(vm, d), name, &out)))
            continue;
        name = NAME();
        Value self_v = v_is_ptr(sp->bind) ? sp->bind : sp->obj;
        // 描述符统一协议（P4）：沿 MRO 取到即调 __get__(descr, self, type(self))；
        // 数据描述符无 __get__ 时返回对象本身（CPython super 同型）。三件套/脚本描述符同一路径。
        if (v_is_ptr(out)) {
            Root<Value> lpout(RootLocalTag{}, vm, out); // 刷新/回调可搬迁
            uint32_t dk = pyl_descr_kind(vm, lpout.get());
            if (dk != 0) {
                if (dk & TF_HAS_GET) {
                    Root<Value> lpsv(RootLocalTag{}, vm, self_v);
                    Value objtype = v_is_ptr(lpsv.get()) && v_ptr(lpsv.get())->tt == T_INSTANCE
                                        ? v_ptrv(((Instance *)v_ptr(lpsv.get()))->type)
                                        : lpsv.get();
                    Value dv, exc;
                    int rc = descr_get_call(vm, lpout.get(), lpsv.get(), objtype, &dv, &exc);
                    if (rc > 0)
                        return dv;
                    if (rc < 0)
                        pyl_throw(vm, exc);
                }
                return lpout.get(); // 无 __get__ 的数据描述符：对象本身
            }
            out = lpout.get();
        }
        if (v_is_ptr(out) && (v_ptr(out)->tt == T_FUNCTION || v_ptr(out)->tt == T_NATIVE)) {
            // 绑定 self（脚本/native 方法）或原值
            Bound *b = (Bound *)gc_alloc(vm, T_BOUND, sizeof(Bound));
            b->self = self_v;
            b->func = out;
            // Bound 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：self/func 可为幼年引用（审计-11 C2）
            gc_barrier(vm, (GCObject *)b, b->self);
            gc_barrier(vm, (GCObject *)b, b->func);
            return v_ptrv(b);
        }
        return out;
    }
    // object.__init__ 空实现落点
    if (str_eq(name, pyl_rstr(vm, RID_INIT))) {
        Value f;
        if (dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__object_init__"), &f)) {
            Bound *b = (Bound *)gc_alloc(vm, T_BOUND, sizeof(Bound));
            b->self = sp->obj;
            b->func = f;
            gc_barrier(vm, (GCObject *)b, b->self); // OLD Bound → 幼年 self/func
            gc_barrier(vm, (GCObject *)b, b->func);
            return v_ptrv(b);
        }
    }
    // super.__init_subclass__(**kw) 同型：MRO 中 cls 之后无人定义时的落点（object 的空实现）。
    if (str_eq(name, pyl_str_c(vm, "__init_subclass__"))) {
        Value f;
        if (dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__object_init_subclass__"), &f)) {
            Bound *b = (Bound *)gc_alloc(vm, T_BOUND, sizeof(Bound));
            b->self = v_is_ptr(sp->bind) ? sp->bind : sp->obj;
            b->func = f;
            gc_barrier(vm, (GCObject *)b, b->self); // OLD Bound → 幼年 self/func
            gc_barrier(vm, (GCObject *)b, b->func);
            return v_ptrv(b);
        }
    }
    pyl_error(vm, EXC_ATTRIBUTE, "super() has no attribute '%s'", NAME()->data);
}

// ---------------- 全吞读取（??. / getattr 三参） ----
// pcall 辅助：执行可能抛错的查找回调
static bool try_call_swallows(VM &vm, Value f, Value *args, uint32_t nargs, uint32_t n_kinds, const ExcKind *kinds,
                              Value *out) {
    Value r;
    if (pyl_pcall(vm, f, args, nargs, &r) == 0) {
        *out = r;
        return true;
    }
    for (uint32_t i = 0; i < n_kinds; i++)
        if (exc_is(vm, r, kinds[i]))
            return false;
    pyl_throw(vm, r);
}

static Value module_annotations(VM &vm, Module *m); // 定义在后（注解模型一节）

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
            if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "getattr"), &getattr_fn))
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
                if (dict_get_str(vm, ::pyl::root_arg(vm, po->attrs), name, &av)) {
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
            // 函数 attrs（= __dict__）可被用户写入非 str 键而变 generic：dict_get_str 会跑
            // 用户 __hash__/__eq__ 并搬迁 fn。先钉住（槽随 GC 更新）。
            Root<Value> pfn(vm, obj);
            Function *fn = (Function *)v_ptr(pfn.get());
            Value fav;
            if (fn->slots && dict_get_str(vm, ::pyl::root_arg(vm, fn->slots), name, &fav)) {
                *out = fav;
                return true;
            }
            fn = (Function *)v_ptr(pfn.get()); // 查找可重入（generic 字典键 __eq__/__hash__）→ 重取
            name = NAME();
            if (dunder_name(name, 7) &&
                (str_eq(name, pyl_str_c(vm, "__globals__")) || str_eq(name, pyl_rstr(vm, RID_MODULE)) ||
                 str_eq(name, pyl_str_c(vm, "__code__")))) {
                *out = pyl_getattr(vm, pfn.get(), name); // 数据描述符：先于 __dict__（同 pyl_getattr）
                return true;
            }
            if (fn->attrs && dict_get_str(vm, ::pyl::root_arg(vm, fn->attrs), name, &fav)) {
                *out = fav;
                return true;
            }
            fn = (Function *)v_ptr(pfn.get()); // 同上：attrs 查找可重入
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
            if (m->globals && dict_get_str(vm, ::pyl::root_arg(vm, m->globals), name, &mv)) {
                *out = mv;
                return true;
            }
            name = NAME();
            // PEP 562 模块级 __getattr__：未命中时以 (name,) 调用；AttributeError 吞成 false
            Value mg;
            if (m->globals && dict_get_str(vm, ::pyl::root_arg(vm, m->globals), pyl_rstr(vm, RID_GETATTR), &mg)) {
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
        if (dict_get_str(vm, ::pyl::root_arg(vm, vm.method_tables[k]), name, &mv)) {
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
static bool func_slot_attr(VM &vm, Str *name) {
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
        dict_get_str(vm, ::pyl::root_arg(vm, f->slots), pyl_str_c(vm, name), &v);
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
    dict_set_str(vm, ::pyl::root_arg(vm, f->slots), pyl_str_c(vm, "__annotations__"), pd.get());
    return pd.get();
}

// 类的 __annotations__：类字典里有（算过或被赋值）就返回它
static Value type_annotations(VM &vm, Type *t) {
    Root<Value> pt(vm, v_ptrv(t)); // call_annotate 可重入 → t->dict 重取前须保活类对象
    Str *kann = pyl_str_c(vm, "__annotations__");
    Value d = VAL_UNDEF;
    if (t->dict)
        dict_get_str(vm, ::pyl::root_arg(vm, t->dict), kann, &d);
    if (d != VAL_UNDEF)
        return d;
    Value ann = VAL_NONE;
    if (t->dict)
        dict_get_str(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "__annotate__"), &ann);
    d = call_annotate(vm, ann);
    Root<Value> pd(RootLocalTag{}, vm, d); // 跨建类字典/dict_set 的键 __eq__ 重入（审计-11 H9）
    t = (Type *)v_ptr(pt.get());
    if (!t->dict) {
        t->dict = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)t, v_ptrv(t->dict));
    }
    dict_set_str(vm, ::pyl::root_arg(vm, t->dict), kann, pd.get());
    vm.type_dict_epoch++; // 类字典新增 __annotations__：令子类实例属性 IC 失效
    return pd.get();
}

// 模块的 __annotations__：模块全局表里有（算过或被赋值）就返回它
static Value module_annotations(VM &vm, Module *m) {
    Root<Value> pm(vm, v_ptrv(m)); // call_annotate 可重入 → m->globals 重取前须保活模块
    Str *kann = pyl_str_c(vm, "__annotations__");
    if (!m->globals)
        return v_ptrv(pyl_new_dict(vm));
    Value d = VAL_UNDEF;
    dict_get_str(vm, ::pyl::root_arg(vm, m->globals), kann, &d);
    if (d != VAL_UNDEF)
        return d;
    Value ann = VAL_NONE;
    dict_get_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__annotate__"), &ann);
    Root<Value> pann(RootLocalTag{}, vm, ann);         // pyl_setattr 可重入（用户 __setattr__/GC 搬迁；审计-11 H9）
    if (v_is_ptr(ann) && v_ptr(ann)->tt == T_FUNCTION) // 所属对象 = 这个模块（随 ForwardRef 走）
        pyl_setattr(vm, ann, pyl_str_c(vm, "__ann_owner__"), v_ptrv(m));
    d = call_annotate(vm, pann.get());
    Root<Value> pd(RootLocalTag{}, vm, d); // 跨 dict_set 的键 __eq__ 重入
    m = (Module *)v_ptr(pm.get());
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), kann, pd.get());
    return pd.get();
}

// 类对象上的 getset 属性（CPython：type 上的数据描述符，先于类字典）：__mro__/__bases__/ __base__/__dict__。
bool type_getset_attr(VM &vm, Type *t, Str *name, Value *out) {
    if (!dunder_name(name, 7))
        return false;                                  // 普通属性名：免掉下面几次名字比较
    if (str_eq(name, pyl_str_c(vm, "__annotate__"))) { // 只看类自己的字典（不继承：子类得 None，CPython 同）
        Value av = VAL_NONE;
        if (t->dict)
            dict_get_str(vm, ::pyl::root_arg(vm, t->dict), name, &av);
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
            dict_get_str(vm, ::pyl::root_arg(vm, t->dict), name, &tv);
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
            if (!(t->dict && dict_del_str(vm, ::pyl::root_arg(vm, t->dict), name)))
                pyl_error(vm, EXC_ATTRIBUTE, "__annotations__");
            dict_del_str(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "__annotate__"));
            return;
        }
        static const char *const NODEL[] = {"__name__",   "__qualname__", "__bases__",
                                            "__module__", "__doc__",      "__type_params__"};
        for (const char *dn : NODEL)
            if (str_eq(name, pyl_str_c(vm, dn)))
                pyl_error(vm, EXC_TYPE, "cannot delete '%s' attribute of type '%s'", name->data,
                          t->name ? t->name->data : "?");
    }
    if (t->dict && dict_del_str(vm, ::pyl::root_arg(vm, t->dict), NAME()))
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
        dict_set_str(vm, ::pyl::root_arg(vm, t->dict), name, v);
        dict_set_str(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "__annotate__"), VAL_NONE);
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
    dict_set_str(vm, ::pyl::root_arg(vm, t->dict), NAME(), v);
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
    if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__code_type__"), &cv))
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
            if (f->slots && dict_get_str(vm, ::pyl::root_arg(vm, f->slots), name, &fav))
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
                    if (dict_get_str(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(ev)), pyl_rstr(vm, RID_NAME), &mn))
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
                dict_set_str(vm, ::pyl::root_arg(vm, f->slots), (Str *)v_ptr(pname.get()), pcode.get());
                return pcode.get();
            }
            if (f->attrs && dict_get_str(vm, ::pyl::root_arg(vm, f->attrs), name, &fav))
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
                        dict_set_str(vm, ::pyl::root_arg(vm, kd), f->p->kwonly_names[j], dv);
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
            if (m->globals && dict_get_str(vm, ::pyl::root_arg(vm, m->globals), name, &out))
                return out;
            name = NAME();
            // PEP 562 模块级 __getattr__：未命中时以 (name,) 调用（CPython module_getattro 同型；
            // object.__getattribute__ 默认语义不回落）
            Value mg = VAL_UNDEF;
            if (use_getattr && m->globals)
                dict_get_str(vm, ::pyl::root_arg(vm, m->globals), pyl_rstr(vm, RID_GETATTR), &mg);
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
                if (dict_get_str(vm, ::pyl::root_arg(vm, po->attrs), name, &out))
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
        if (dict_get_str(vm, ::pyl::root_arg(vm, vm.method_tables[k]), name, &out))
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

static bool descr_readonly_field(VM &vm, uint8_t pk, Str *name) {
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
void pyl_inst_setattr_generic(VM &vm, Value obj, Str *name, Value v) {
    Root<Instance> robj(vm, (Instance *)v_ptr(obj)); // typed 根：探测里的 __eq__ 可能触发 GC
    Root<Value> lpv(RootLocalTag{}, vm, v);          // 值也跨 type_find_attr / property setter 重入（早于全部使用点）
    Root<Value> pname(vm, v_ptrv(name));
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    auto IN = [&]() -> Instance * {
        NoGCGuard nogc(vm);
        return robj.raw(nogc); // 每次从根槽重读最新地址
    };
    Instance *in = IN();
    if (attrs_name_traceback(name) || attrs_name_dict(name))
        pyl_discard_lazy_traceback(vm, in); // 显式覆盖/替换 __traceback__/__dict__ 丢弃惰性帧
    if (descr_readonly_field(vm, in->type->payload_kind, name))
        pyl_error(vm, EXC_ATTRIBUTE, "attribute '%s' of '%s' objects is not writable", name->data,
                  in->type->name ? in->type->name->data : "?");
    // 数据描述符优先（P4 统一：property/classmethod/staticmethod 与脚本描述符同一协议；
    // 原生 property setter 的文案由 m_prop_du_set 承接）。目标经 Type.descr_cache 直取。
    {
        Value descr, gfn, sfn, dfn;
        uint32_t dk;
        if (pyl_descr_cache_get(vm, in->type, name, &descr, &gfn, &sfn, &dfn, &dk)) {
            if (dk & (TF_HAS_SET | TF_HAS_DELETE)) {
                if (dk & TF_HAS_SET) {
                    if (v_is_ptr(descr) && v_ptr(descr)->tt == T_WRAPPER &&
                        ((Wrapper *)v_ptr(descr))->kind == W_PROPERTY) {
                        Root<Value> pd(vm, descr);
                        Wrapper *w = (Wrapper *)v_ptr(pd.get());
                        if (w->b != VAL_NONE) { // 原生 property setter 直调
                            Root<Value> pset(vm, w->b);
                            Value args[2] = {robj.value(), lpv.get()};
                            pyl_call(vm, pset.get(), args, 2);
                            return;
                        }
                    }
                    if (sfn == VAL_UNDEF)
                        descr_set_call(vm, descr, robj.value(), lpv.get());
                    else
                        pyl_descr_set_call_fn(vm, descr, sfn, robj.value(), lpv.get());
                    return;
                }
                pyl_error(vm, EXC_ATTRIBUTE, "__set__");
            }
            // 非数据描述符（只有 __get__）：按普通实例属性写
        }
        in = IN(); // cache_get 可能刷新名字驻留/搬迁实例
        name = NAME();
        v = lpv.get();
    }
    if (dunder_name(name, 9) && str_eq(name, pyl_rstr(vm, RID_CLASS))) {
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TYPE))
            pyl_error(vm, EXC_TYPE, "__class__ must be set to a class, not '%s' object", pyl_type_name(vm, v));
        pyl_error(vm, EXC_TYPE, "__class__ assignment is not supported");
    }
    // __dict__ 赋值：整体替换属性字典（须真 dict——引擎 Instance.attrs 是裸 Dict*，dict 子类实例
    // 不收，CPython 收——记入已知偏差）。替换后旧字典独立存活（CPython 同）
    if (dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) {
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_DICT))
            pyl_error(vm, EXC_TYPE, "__dict__ must be set to a dictionary, not a '%s'", pyl_type_name(vm, v));
        // shape 快速模式：丢弃槽布局，整体换成给定字典（CPython：旧字典独立存活）
        if (in->slots && !inst_slots_inline(in)) {
            gc_payload_sub(vm, (size_t)inst_cap(in) * sizeof(Value));
            gc_block_free(vm, in->slots, (size_t)inst_cap(in) * sizeof(Value));
        }
        in->slots = nullptr;
        inst_set_cap(in, 0);
        in->shape = nullptr;
        in->attrs = (Dict *)v_ptr(v);
        gc_barrier(vm, (GCObject *)in, v);
        in->attrs_version++; // 形状变化：迭代器/IC 失效
        return;
    }
    // shape 快速模式（item 2）：已在布局中 → 直写槽；新键 → 转移 + 扩容。
    // 超限（shape.cpp 的槽/边上限）则物化回字典模式，继续走下方既有路径。
    // TF_MODEL_LIKE 类型（声明式模型/数据描述符类）直接走字典模式，不建 shape。
    if (!in->attrs && !vm.gc.shape_off && !(in->type->vm_flags & TF_MODEL_LIKE)) {
        Shape *base = in->shape ? in->shape : shape_root_for(vm, in->type);
        int32_t sl = shape_find_slot(base, name);
        if (sl < 0) {
            uint32_t nslot = 0;
            Shape *child = shape_child(vm, base, name, &nslot);
            if (!child) {
                Value ov = robj.value();
                pyl_inst_materialize(vm, ov); // 超限：物化（幂等），随后走字典路径
                in = (Instance *)v_ptr(ov);
            } else {
                if (child->nslots > inst_cap(in) || !in->slots) {
                    inst_slots_reserve(vm, in, child->nslots);
                }
                in->shape = child;                             // 扩容成功后才提交布局（OOM 时实例保持原状）
                gc_barrier(vm, (GCObject *)in, v_ptrv(child)); // 🔴 OLD 实例 → 幼年 shape：minor 记忆集
                sl = (int32_t)nslot;
                in->attrs_version++;
            }
        }
        if (!in->attrs) { // 仍是快速模式
            in->slots[sl] = v;
            in->attrs_version++; // 内容/形状变化：kind2 值缓存失效（与 dict->version 同义）
            gc_barrier_chunk(vm, (GCObject *)in, (uint32_t)sl >> 6, v); // 仅标该槽所在脏块
            return;
        }
    }
    // 运行期升级为 TF_MODEL_LIKE 的既有 shape 实例：先按布局物化（保住已有值），再走字典路径。
    if (!in->attrs && in->shape && (in->type->vm_flags & TF_MODEL_LIKE)) {
        pyl_inst_materialize(vm, robj.value());
        in = IN();
    }
    // attrs 是裸 Dict*：dict_find_index_str 在 generic 字典上会跑用户 __eq__，期间脚本可
    // 把 __dict__ 整体替换。旧实现拿旧下标直接写 in->attrs，新字典可能 entries==nullptr。
    // 这里 pin 住探测时的字典，探测后复核仍是同一字典/同一条目；变化则重试或走原子 set。
    for (uint32_t tries = 0; tries < 64; tries++) {
        in = IN();
        name = NAME();
        v = lpv.get();
        if (!in->attrs) {
            in->attrs = pyl_new_dict(vm);
            // 首建边无屏障——OLD 实例惰性建表（如 self.cache={}）时新生 dict下轮 minor 无人标记即被回收
            gc_barrier(vm, (GCObject *)in, v_ptrv(in->attrs));
        }
        Dict *d0 = in->attrs;
        Root<Value> pd(vm, v_ptrv(d0));
        int32_t ei = dict_find_index_str(vm, ::pyl::root_arg(vm, d0), name);
        in = IN();
        name = NAME();
        v = lpv.get();
        Dict *dnow = (Dict *)v_ptr(pd.get()); // 探测期间 attrs 字典也可能被搬迁
        if (in->attrs != dnow)
            continue; // __eq__ 期间 __dict__ 被替换：以新字典重试
        if (ei >= 0 && (uint32_t)ei < dnow->esize && dnow->entries[ei].k == v_ptrv(name)) {
            dnow->entries[ei].v = v;
            dnow->version++;
            // 🔴holder 须为直接容器 attrs dict：记忆集重扫traverse_obj(holder)
            gc_barrier_chunk(vm, (GCObject *)dnow, (uint32_t)ei >> 6, v); // 仅标该条目所在脏块
            return;
        }
        dict_set_str(vm, ::pyl::root_arg(vm, dnow), name, v);
        in = IN();
        dnow = (Dict *)v_ptr(pd.get());
        if (in->attrs == dnow) {
            in->attrs_version++; // 形状变化（新键插入）：IC/迭代器失效
            return;
        }
    }
    pyl_error(vm, EXC_RUNTIME, "instance attributes mutated during setattr");
}

// 实例 setattro 钩子的绑定规约（CPython slot_tp_setattro：查到的特殊方法先过描述符
// __get__，再以 (name[, value]) 调）：函数/内建函数绑 self；classmethod 绑类；
// staticmethod 解包；property 以 getter(self) 的产物为被调体；其余可调用对象（无
// __get__ 形态）不前置 self——CPython 同。
static Value bind_setattro_hook(VM &vm, Value obj, Handle<Instance> hin, Value hook) {
    Root<Instance> in(vm, hin.value());
    Root<Value> phook(vm, hook);
    if (!v_is_ptr(phook.get()))
        return phook.get();
    uint32_t dk = pyl_descr_kind(vm, phook.get());
    if (dk & TF_HAS_GET) {
        Value out, exc;
        int rc = descr_get_call(vm, phook.get(), obj, v_ptrv(in->type), &out, &exc);
        if (rc > 0)
            return out;
        if (rc < 0)
            pyl_throw(vm, exc);
    }
    if (dk)
        return phook.get(); // 数据描述符无 __get__：被调体即对象本身
    switch (v_ptr(phook.get())->tt) {
    case T_FUNCTION:
    case T_NATIVE:
        return bind_method(vm, obj, phook.get());
    default:
        return phook.get();
    }
}

void pyl_setattr(VM &vm, Value obj, Str *name, Value v) {
    PYL_APICHECK_VALUE(vm, obj, "pyl_setattr.obj");
    PYL_APICHECK_VALUE(vm, v, "pyl_setattr.v");
    Root<Value> pname(vm, v_ptrv(name));
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    if (v_is_ptr(obj)) {
        GCObject *o = v_ptr(obj);
        if (o->tt == T_FRAME) {
            if (mon_frame_setattr(vm, (FrameObj *)o, name, v))
                return;
            pyl_error(vm, EXC_ATTRIBUTE, "'frame' object attribute '%s' is read-only", name->data);
        }
        if (o->tt == T_DECCTX) {
            dec_ctx_setattr(vm, (DecCtx *)o, name, v);
            return;
        }
        if (o->tt == T_SLICE) { // start / stop / step 只读 getset（CPython 同文案）；其余名落尾部报错
            if (str_eq(name, pyl_str_c(vm, "start")) || str_eq(name, pyl_str_c(vm, "stop")) ||
                str_eq(name, pyl_str_c(vm, "step")))
                pyl_error(vm, EXC_ATTRIBUTE, "readonly attribute");
        }
        if (o->tt == T_INSTANCE) {
            Instance *in = (Instance *)o;
            // 实例级 __setattr__（CPython slot_tp_setattro 写侧）：按 hook_epoch 缓存 O(1) 判定。
            if (pyl_type_has_custom_setattr(vm, in->type)) {
                Root<Value> lpname(vm, pname.get()); // bind_setattro_hook 可跑用户 __get__/GC（M20）
                Type *owner = nullptr;
                Value hook = type_find_attr_owner(vm, in->type, pyl_str_c(vm, "__setattr__"), &owner);
                if (owner && owner != vm.object_type) {
                    Root<Value> lpv(RootLocalTag{}, vm, v);
                    Value bound_hook = bind_setattro_hook(vm, obj, ::pyl::root_arg(vm, in), hook);
                    Value args[2] = {lpname.get(), lpv.get()};
                    pyl_call(vm, bound_hook, args, 2); // 返回值忽略；pyl_call 入口即挂根，nopin
                    return;
                }
            }
            if (in->type->payload_kind == PK_DEFAULTDICT && str_eq(name, pyl_str_c(vm, "default_factory"))) {
                pyl_defaultdict_set_factory(vm, obj, v);
                return;
            }
            pyl_inst_setattr_generic(vm, obj, NAME(), v);
            return;
        }
        if (o->tt == T_DEFAULTDICT) {
            if (str_eq(name, pyl_str_c(vm, "default_factory"))) {
                pyl_defaultdict_set_factory(vm, obj, v);
                return;
            }
        }
        if (o->tt == T_DEQUE) {
            if (str_eq(name, pyl_str_c(vm, "maxlen")))
                pyl_error(vm, EXC_ATTRIBUTE, "attribute 'maxlen' of 'deque' objects is not writable");
        }
        if (o->tt == T_FUNCTION) { // 函数属性：槽位属性进 slots，其余进 attrs（= __dict__）
            Str *fn_attr = NAME();
            if (dunder_name(fn_attr, 7) &&
                (str_eq(fn_attr, pyl_str_c(vm, "__code__")) || str_eq(fn_attr, pyl_str_c(vm, "__closure__")) ||
                 str_eq(fn_attr, pyl_str_c(vm, "__globals__"))))
                pyl_error(vm, EXC_ATTRIBUTE, "attribute '%s' of 'function' objects is not writable", NAME()->data);
            if (dunder_name(fn_attr, 9) && str_eq(fn_attr, pyl_rstr(vm, RID_CLASS))) {
                if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TYPE))
                    pyl_error(vm, EXC_TYPE, "__class__ must be set to a class, not '%s' object", pyl_type_name(vm, v));
                pyl_error(vm, EXC_TYPE, "__class__ assignment is not supported");
            }
            // generic attrs 的 dict_set_str 会跑用户 __hash__/__eq__：函数可能被搬迁。
            Root<Value> pfn(vm, obj);
            Function *fn = (Function *)v_ptr(pfn.get());
            Dict **slotp = func_slot_attr(vm, NAME()) ? &fn->slots : &fn->attrs;
            if (!*slotp) {
                *slotp = pyl_new_dict(vm);
                gc_barrier(vm, o, v_ptrv(*slotp)); // 首建边屏障（同实例 attrs 的 B2）
            }
            dict_set_str(vm, ::pyl::root_arg(vm, *slotp), NAME(), v);
            name = NAME();
            if (str_eq(name, pyl_str_c(vm, "__annotations__"))) { // 赋值即缓存；__annotate__ 置 None（CPython 同）
                Function *fn2 = (Function *)v_ptr(pfn.get());     // dict_set_str 可重入（generic 键哈希）→ 重取
                dict_set_str(vm, ::pyl::root_arg(vm, fn2->slots), pyl_str_c(vm, "__annotate__"), VAL_NONE);
            }
            return;
        }
        if (o->tt == T_MODULE) {
            Module *m = (Module *)o;
            if (!m->globals) {
                m->globals = pyl_new_dict(vm);
                gc_barrier(vm, (GCObject *)m, v_ptrv(m->globals));
            }
            dict_set_str(vm, ::pyl::root_arg(vm, m->globals), NAME(), v);
            name = NAME();
            if (str_eq(name, pyl_str_c(vm, "__annotations__"))) // 赋值即缓存；__annotate__ 置 None（CPython 同）
                dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__annotate__"), VAL_NONE);
            return;
        }
        if (o->tt == T_PLUGIN) {
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            Root<Value> pval(vm, v); // 值可搬：钩子返回后回落到属性字典时须取搬迁后地址
            char tn_buf[128];
            snprintf(tn_buf, sizeof(tn_buf), "%s",
                     hk && hk->type_name ? hk->type_name : (po->type && po->type->name ? po->type->name->data : "plugin"));
            bool attrs_ok = plugin_allows_attrs(hk);
            if (hk && hk->setattr) {
                int rc = pyl_ext_hook_setattr(vm, po, NAME(), pval.get());
                name = NAME();
                if (rc == 0)
                    return;
                if (!(rc == -1 && attrs_ok)) // -1 = 回落脚本属性字典（仅 ALLOW_ATTRS）
                    pyl_error(vm, EXC_ATTRIBUTE, "cannot set attribute '%s' on '%s' object", name->data, tn_buf);
            }
            // 无钩子（或钩子回落）且允许属性 → 宿主托管的属性字典；否则保持 v4 只读
            if (!attrs_ok)
                pyl_error(vm, EXC_ATTRIBUTE, "'%s' object does not support attribute assignment", tn_buf);
            if (!po->attrs) {
                po->attrs = pyl_new_dict(vm);
                gc_barrier(vm, o, v_ptrv(po->attrs)); // 首建边屏障
            }
            dict_set_str(vm, ::pyl::root_arg(vm, po->attrs), NAME(), pval.get());
            return;
        }
        if (o->tt == T_TYPE) {
            // 元类覆盖了 __setattr__
            Type *meta = ((Type *)o)->meta ? ((Type *)o)->meta : vm.prim_types[PK_TYPE];
            if (meta != vm.prim_types[PK_TYPE]) {
                Root<Value> pval(RootLocalTag{}, vm, v);
                Value f = type_find_attr(vm, meta, pyl_str_c(vm, "__setattr__"));
                if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
                    Value sargs[3] = {obj, pname.get(), pval.get()};
                    pyl_call(vm, f, sargs, 3); // 返回值忽略（CPython：__setattr__ 的返回值被丢弃）
                    return;
                }
                type_setattr_default(vm, obj, NAME(), pval.get());
                return;
            }
            type_setattr_default(vm, obj, NAME(), v);
            return;
        }
    }
    pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'", pyl_type_name(vm, obj), NAME()->data);
}

// 实例通用属性删（__dict__ 清空 / __class__ 与 property 拦截 / attrs 落表）——
// object.__delattr__ 与类型 MRO 上无自定义 __delattr__ 时的公共落点。
void pyl_inst_delattr_generic(VM &vm, Value obj, Str *name) {
    Root<Instance> robj(vm, (Instance *)v_ptr(obj));
    Root<Value> pname(vm, v_ptrv(name));
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    auto IN = [&]() -> Instance * {
        NoGCGuard nogc(vm);
        return robj.raw(nogc);
    };
    Instance *in = IN();
    if (attrs_name_traceback(name) && pyl_has_lazy_traceback(in)) {
        // 删除 __traceback__：先物化再走正常删属性（保持“异常捕获后该属性存在”语义）。
        pyl_materialize_lazy_traceback(vm, robj.value());
        in = IN();
        name = NAME();
    } else if (attrs_name_dict(name)) {
        pyl_discard_lazy_traceback(vm, in); // 删除/替换 __dict__ 丢弃未物化惰性帧
    }
    if (descr_readonly_field(vm, in->type->payload_kind, name))
        pyl_error(vm, EXC_ATTRIBUTE, "cannot delete attribute '%s' of '%s' objects", name->data,
                  in->type->name ? in->type->name->data : "?");
    // __dict__：换新空属性字典（旧字典独立存活——CPython 同）
    if (dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) {
        if (in->slots && !inst_slots_inline(in)) {
            gc_payload_sub(vm, (size_t)inst_cap(in) * sizeof(Value));
            gc_block_free(vm, in->slots, (size_t)inst_cap(in) * sizeof(Value));
        }
        in->slots = nullptr;
        inst_set_cap(in, 0);
        in->shape = nullptr;
        in->attrs = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)in, v_ptrv(in->attrs));
        in->attrs_version++; // 形状变化：IC/迭代器失效
        return;
    }
    if (dunder_name(name, 9) && str_eq(name, pyl_rstr(vm, RID_CLASS)))
        pyl_error(vm, EXC_TYPE, "can't delete __class__ attribute");
    // 数据描述符删除（P4 统一：property/脚本描述符同一协议）：__delete__ 优先；
    // 数据描述符无 __delete__ 不可删（只有 __set__ 亦然——CPython object.__delattr__ 同律）。
    {
        Value descr, gfn, sfn, dfn;
        uint32_t dk;
        if (pyl_descr_cache_get(vm, in->type, name, &descr, &gfn, &sfn, &dfn, &dk)) {
            if (dk & (TF_HAS_SET | TF_HAS_DELETE)) {
                if (dk & TF_HAS_DELETE) {
                    if (dfn == VAL_UNDEF)
                        descr_del_call(vm, descr, robj.value());
                    else
                        descr_del_call_fn(vm, descr, dfn, robj.value());
                    return;
                }
                pyl_error(vm, EXC_ATTRIBUTE, "__delete__");
            }
        }
        in = IN(); // cache_get 可能刷新名字驻留/搬迁实例
        name = NAME();
    }
    // 同 setattr：generic attrs 的 __eq__ 可替换 __dict__；pin 住探测字典并复核。
    // shape 快速模式的删除一律先物化（删除是冷路径；复用字典删除的完整语义）。
    if (!in->attrs && in->shape)
        pyl_inst_materialize(vm, robj.value());
    for (uint32_t tries = 0; tries < 64; tries++) {
        in = IN();
        name = NAME();
        if (!in->attrs)
            break;
        Dict *d0 = in->attrs;
        Root<Value> pd(vm, v_ptrv(d0));
        bool deleted = dict_del_str(vm, ::pyl::root_arg(vm, d0), name);
        in = IN();
        name = NAME();
        d0 = (Dict *)v_ptr(pd.get());
        if (in->attrs != d0)
            continue;
        if (deleted) {
            in->attrs_version++; // 形状变化（删除）：IC/迭代器失效
            return;
        }
        break;
    }
    pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'", pyl_type_name(vm, robj.value()), NAME()->data);
}

// 属性删除的兜底入口：实例（__delattr__ 分派 / 通用删）、类对象（问元类）、函数与模块的
// 属性字典（自内建 delattr 迁入——object.__delattr__ 同用此路）。
void pyl_delattr(VM &vm, Value obj, Str *name) {
    Root<Value> pname(vm, v_ptrv(name));
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    if (v_is_ptr(obj)) {
        GCObject *o = v_ptr(obj);
        if (o->tt == T_SLICE) { // 同 set 侧：start / stop / step 只读 getset（CPython 同文案）
            if (str_eq(name, pyl_str_c(vm, "start")) || str_eq(name, pyl_str_c(vm, "stop")) ||
                str_eq(name, pyl_str_c(vm, "step")))
                pyl_error(vm, EXC_ATTRIBUTE, "readonly attribute");
        }
        if (o->tt == T_INSTANCE) {
            Instance *in = (Instance *)o;
            // 实例级 __delattr__（CPython slot_tp_setattro 删侧）：按 hook_epoch 缓存 O(1) 判定
            if (pyl_type_has_custom_delattr(vm, in->type)) {
                Type *owner = nullptr;
                Value hook = type_find_attr_owner(vm, in->type, pyl_str_c(vm, "__delattr__"), &owner);
                if (owner && owner != vm.object_type) {
                    Value bound_hook = bind_setattro_hook(vm, obj, ::pyl::root_arg(vm, in), hook);
                    Value args[1] = {pname.get()};
                    pyl_call(vm, bound_hook, args, 1); // 返回值忽略；pyl_call 入口即挂根，nopin
                    return;
                }
            }
            pyl_inst_delattr_generic(vm, obj, NAME());
            return;
        }
        if (o->tt == T_FUNCTION) { // 函数属性字典（无该属性报错，CPython 同）
            Str *fn_attr = NAME();
            if (dunder_name(fn_attr, 7) &&
                (str_eq(fn_attr, pyl_str_c(vm, "__code__")) || str_eq(fn_attr, pyl_str_c(vm, "__closure__")) ||
                 str_eq(fn_attr, pyl_str_c(vm, "__globals__"))))
                pyl_error(vm, EXC_ATTRIBUTE, "cannot delete '%s' attribute of 'function' objects", NAME()->data);
            if (dunder_name(fn_attr, 9) && str_eq(fn_attr, pyl_rstr(vm, RID_CLASS)))
                pyl_error(vm, EXC_TYPE, "can't delete __class__ attribute");
            // T_FUNCTION 可搬：generic 属性字典的 __eq__ 可重入 GC，两次删除之间须从根槽重取 fn
            Root<Value> pf(vm, obj);
            Function *fn = (Function *)v_ptr(pf.get());
            bool deleted = fn->attrs && dict_del_str(vm, ::pyl::root_arg(vm, fn->attrs), NAME());
            fn = (Function *)v_ptr(pf.get());
            name = NAME();
            if (!deleted && fn->slots)
                deleted = dict_del_str(vm, ::pyl::root_arg(vm, fn->slots), name);
            if (!deleted)
                pyl_error(vm, EXC_ATTRIBUTE, "function has no attribute '%s'", NAME()->data);
            return;
        }
        if (o->tt == T_MODULE) { // 模块 globals；缺失属性报 AttributeError（旧版静默吞——CPython 同文案）
            Module *m = (Module *)o;
            if (!m->globals || !dict_del_str(vm, ::pyl::root_arg(vm, m->globals), NAME()))
                pyl_error(vm, EXC_ATTRIBUTE, "'module' object has no attribute '%s'", NAME()->data);
            return;
        }
        if (o->tt == T_PLUGIN) { // v13：delattr 钩子优先；-1 回落脚本属性字典（ALLOW_ATTRS）
            Root<Value> pobj(vm, obj);
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (hk && PYL_OBJ_HAS(hk, delattr) && hk->delattr) {
                int rc = pyl_ext_hook_delattr(vm, po, NAME());
                if (rc == 0)
                    return;
                if (rc != -1) {
                    po = (PluginObj *)v_ptr(pobj.get());
                    hk = po->hooks;
                    const char *tn = hk && hk->type_name ? hk->type_name
                                                         : (po->type && po->type->name ? po->type->name->data : "plugin");
                    pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'", tn, NAME()->data);
                }
                po = (PluginObj *)v_ptr(pobj.get());
                hk = po->hooks;
            }
            if (plugin_allows_attrs(hk)) {
                if (po->attrs && dict_del_str(vm, ::pyl::root_arg(vm, po->attrs), NAME()))
                    return;
                const char *tn = hk && hk->type_name ? hk->type_name
                                                     : (po->type && po->type->name ? po->type->name->data : "plugin");
                pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'", tn, NAME()->data);
            }
        }
        if (o->tt == T_TYPE) {
            Type *t = (Type *)o;
            Type *meta = t->meta ? t->meta : vm.prim_types[PK_TYPE];
            if (meta != vm.prim_types[PK_TYPE]) {
                Value f = type_find_attr(vm, meta, pyl_str_c(vm, "__delattr__"));
                if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
                    Value args[2] = {obj, pname.get()};
                    pyl_call(vm, f, args, 2);
                    return;
                }
            }
            type_delattr_default(vm, obj, NAME());
            return;
        }
    }
    if (v_is_mappingproxy(obj))
        pyl_error(vm, EXC_ATTRIBUTE, "'mappingproxy' object has no attribute '%s'", NAME()->data);
    pyl_error(vm, EXC_ATTRIBUTE, "cannot delete attribute");
}

} // namespace pyl

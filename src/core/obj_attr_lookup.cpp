// obj_attr_lookup.cpp — 类型名、MRO/属性缓存与描述符查找
#include "object_internal.h"

namespace pyl {


// ---------------- 类型名 ----
PrimKind prim_kind(VM &vm, Value v) {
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
// 命中/负缓存都省掉 MRO 逐类 dict_get_str_internal；epoch 由 type_setattr_default/type_delattr_default/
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
    // 未命中：MRO 扫描走 dict_get_str_internal（不重入），名字与结果仍按根槽保活（防御）
    Root<Value> pname(vm, v_ptrv(name));
    auto NAME = [&]() -> Str * { return (Str *)v_ptr(pname.get()); };
    Value out = VAL_UNDEF;
    Type *owner = nullptr;
    for (uint32_t i = 0; i < t->nmro; i++) {
        Dict *d = t->mro[i]->dict;
        if (!d)
            continue;
        name = NAME();
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, d), name, &out)) {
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
Value type_find_attr_owner(VM &vm, Type *t, Str *name, Type **owner) {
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
Value bind_method(VM &vm, Value self, Value func) {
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
// 载荷 T_WRAPPER 可搬；dict_get_str_internal 不重入，仍不得复用入口裸 Wrapper*（每次从 Root<Value> 重取，防御）。
bool descr_field_get(VM &vm, Value obj, Str *name, Value *out) {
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
                if (dict_get_str_internal(vm, ::pyl::root_arg(vm, fn->attrs), abl, &av) && pyl_truthy(vm, av)) {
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
        if (pt && pt->dict && dict_get_str_internal(vm, ::pyl::root_arg(vm, pt->dict), pyl_str_c(vm, name), &out))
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
int descr_get_call(VM &vm, Value descr, Value obj, Value objtype, Value *out, Value *exc) {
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

void descr_set_call(VM &vm, Value descr, Value obj, Value v) {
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

void descr_del_call_fn(VM &vm, Value descr, Value fn, Value obj) {
    ReentryGuard reentry_guard(vm, "descr_del_call_fn");
    Root<Value> pd(vm, descr), pf(vm, fn);
    Value args[2] = {pd.get(), obj};
    pyl_call(vm, pf.get(), args, 2);
}

void descr_del_call(VM &vm, Value descr, Value obj) {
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
int descr_instance_get(VM &vm, Value obj, Str *name, Value cv, Value *out, bool swallow_attr, bool use_getattr) {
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
bool descr_class_get(VM &vm, Value cv, Value obj, Value objtype, Value *out) {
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
int meta_data_descr_get(VM &vm, Type *t, Value obj, Str *name, Value *out, Value *exc) {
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
bool builtin_clsdict_lookup(VM &vm, PrimKind k, Str *name, Value *raw) {
    Type *t = vm.prim_types[k];
    if (!t)
        return false;
    if (k == PK_DATETIME) {
        // datetime 原生类型以脚本 date 为基类：沿 MRO 继承 weekday/isocalendar 等
        for (uint32_t i = 0; i < t->nmro; i++) {
            Type *c = t->mro[i];
            if (c && c->dict && dict_get_str_internal(vm, ::pyl::root_arg(vm, c->dict), name, raw))
                return true;
        }
        return false;
    }
    return t->dict && dict_get_str_internal(vm, ::pyl::root_arg(vm, t->dict), name, raw);
}

// 内建值的类字典属性解析：描述符统一走 __get__（原生三件套含在内），普通函数绑 self。
Value builtin_clsdict_resolve(VM &vm, PrimKind k, Value obj, Value cv) {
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
bool attrs_name_traceback(const Str *n) {
    return n && n->len == 13 && memcmp(n->data, "__traceback__", 13) == 0;
}
bool attrs_name_dict(const Str *n) { return n && n->len == 8 && memcmp(n->data, "__dict__", 8) == 0; }
bool inst_attr_get(VM &vm, Handle<Instance> hin, Str *name, Value *out) {
    Root<Value> pname(vm, v_ptrv(name));
    // 延迟 traceback：首次读取 __traceback__ 才物化文本（避免展开期读盘/格式化）。
    if (attrs_name_traceback(name))
        pyl_materialize_lazy_traceback(vm, hin.value());
    name = (Str *)v_ptr(pname.get());
    Root<Instance> in(vm, hin.value());
    if (in->attrs)
        return dict_get_str_internal(vm, ::pyl::root_arg(vm, in->attrs), name, out);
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
            if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.method_tables[k]), name, &out)) {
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
        if (!(d && dict_get_str_internal(vm, ::pyl::root_arg(vm, d), NAME(), &out)))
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
Value super_getattr(VM &vm, Handle<Super> hsp, Str *name) {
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
        if (!(d && dict_get_str_internal(vm, ::pyl::root_arg(vm, d), name, &out)))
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
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__object_init__"), &f)) {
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
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__object_init_subclass__"), &f)) {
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
bool try_call_swallows(VM &vm, Value f, Value *args, uint32_t nargs, uint32_t n_kinds, const ExcKind *kinds,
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




} // namespace pyl

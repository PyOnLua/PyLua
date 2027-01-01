// stdlib_json.cpp — _json 原生模块

#include "stdlib_internal.h"

namespace pyl {

// ---------------- json ----
// 桥职责：PyLua 值 ↔ yyjson 树互转
// yyjson.h 的 inline 实现里有 alc.free(...) 成员调用：mimalloc-override.h 的 free(p)
// 宏会把两参调用误判成宏参数。这里只在本头解析期临时撤掉 free 宏。
#pragma push_macro("free")
#undef free
#include "yyjson.h" // third_party/yyjson（两文件直接检入；build.sh -Ithird_party/yyjson）
#pragma pop_macro("free")

// VM 统一块分配器 ↔ yyjson 自定义分配器（小块进 OldSpace 原始块页；宿主自定义分配器同样生效）。
// yyjson 的 free 回调不带尺寸：gc_block_free 传 0 由页记录的槽位大小归还池块，非池块交 alloc_fn。
static void *yy_alc_malloc(void *ctx, size_t size) {
    VM *vm = (VM *)ctx;
    return gc_block_alloc(*vm, size);
}
static void yy_alc_free(void *ctx, void *ptr) {
    VM *vm = (VM *)ctx;
    gc_block_free(*vm, ptr, 0);
}
static void *yy_alc_realloc(void *ctx, void *ptr, size_t old, size_t size) {
    VM *vm = (VM *)ctx;
    return gc_block_grow(*vm, ptr, old, size);
}
static yyjson_alc yy_alc_of(VM &vm) {
    yyjson_alc alc;
    alc.malloc = yy_alc_malloc;
    alc.realloc = yy_alc_realloc;
    alc.free = yy_alc_free;
    alc.ctx = &vm;
    return alc;
}

// yyjson 树 → PyLua 值（显式栈迭代，不受 C 栈深度限制；转换期不跑用户代码、无 safepoint）
static Value json_from_yy(VM &vm, yyjson_val *node) {
    struct FromYYFrame {
        uint8_t kind = 0; // 0=待求值节点 1=数组 2=对象
        yyjson_val *node = nullptr;
        List *list = nullptr;
        Dict *dict = nullptr;
        yyjson_val *arr_next = nullptr;
        size_t arr_rem = 0;
        yyjson_obj_iter it{};
        Str *pending_key = nullptr;
    };
    std::vector<FromYYFrame> st;
    auto prim = [&](yyjson_val *n) -> Value {
        switch (yyjson_get_type(n)) {
        case YYJSON_TYPE_NULL:
            return VAL_NONE;
        case YYJSON_TYPE_BOOL:
            return yyjson_get_bool(n) ? VAL_TRUE : VAL_FALSE;
        case YYJSON_TYPE_RAW: {
            const char *r = yyjson_get_raw(n);
            size_t rl = yyjson_get_len(n);
            bool ok;
            BigInt *b = bi_from_dec(vm, r, (uint32_t)rl, &ok);
            if (ok)
                return bi_canonical(vm, b);
            double d; // 超界浮点（如 1e999）→ double（inf；CPython 同型）
            if (str_to_double(vm, r, (uint32_t)rl, &d))
                return v_dblv(d);
            pyl_error(vm, EXC_VALUE, "json: invalid number");
        }
        case YYJSON_TYPE_NUM: {
            switch (yyjson_get_subtype(n)) {
            case YYJSON_SUBTYPE_UINT: {
                uint64_t u = yyjson_get_uint(n);
                if (u <= (uint64_t)INT64_MAX)
                    return pyl_int(vm, (int64_t)u);
                char buf[24]; // > i64max 的 u64 → bigint
                snprintf(buf, sizeof(buf), "%llu", (unsigned long long)u);
                bool ok;
                BigInt *b = bi_from_dec(vm, buf, (uint32_t)strlen(buf), &ok);
                return bi_canonical(vm, b);
            }
            case YYJSON_SUBTYPE_SINT:
                return pyl_int(vm, yyjson_get_sint(n));
            default:
                return v_dblv(yyjson_get_real(n));
            }
        }
        case YYJSON_TYPE_STR:
            return v_ptrv(pyl_str_raw(vm, yyjson_get_str(n), yyjson_get_len(n)));
        default:
            pyl_error(vm, EXC_VALUE, "json: invalid value");
        }
    };
    FromYYFrame root;
    root.node = node;
    st.push_back(root);
    Value ret = VAL_NONE;
    bool ret_ready = false;
    while (!st.empty()) {
        FromYYFrame &fr = st.back();
        if (fr.kind == 0) {
            yyjson_val *n = fr.node;
            int tp = yyjson_get_type(n);
            if (tp == YYJSON_TYPE_ARR) {
                size_t an = yyjson_arr_size(n);
                List *l = pyl_new_list(vm);
                if (an > 4 && an <= 0x3FFFFFFFu) {
                    Root<List> lr(vm, l);
                    list_reserve(vm, lr, (uint32_t)an);
                    l = (List *)v_ptr(lr.value());
                }
                st.pop_back();
                FromYYFrame nf;
                nf.kind = 1;
                nf.list = l;
                nf.arr_next = yyjson_arr_get_first(n);
                nf.arr_rem = an;
                st.push_back(nf);
                continue;
            }
            if (tp == YYJSON_TYPE_OBJ) {
                size_t on = yyjson_obj_size(n);
                Dict *d = pyl_new_dict(vm);
                if (on > DICT_INLINE_ECAP && on <= 0x3FFFFFFFu) {
                    Root<Dict> dr(vm, d);
                    dict_reserve(vm, dr.handle(), (uint32_t)on);
                    d = (Dict *)v_ptr(dr.value());
                }
                st.pop_back();
                FromYYFrame nf;
                nf.kind = 2;
                nf.dict = d;
                yyjson_obj_iter_init(n, &nf.it);
                st.push_back(nf);
                continue;
            }
            ret = prim(n);
            st.pop_back();
            ret_ready = true;
            continue;
        }
        if (fr.kind == 1) {
            if (ret_ready) {
                list_push(vm, fr.list, ret);
                ret_ready = false;
            }
            if (!fr.arr_next || fr.arr_rem == 0) {
                ret = v_ptrv(fr.list);
                st.pop_back();
                ret_ready = true;
                continue;
            }
            yyjson_val *child = fr.arr_next;
            fr.arr_next = unsafe_yyjson_get_next(child);
            fr.arr_rem--;
            FromYYFrame cf;
            cf.node = child;
            st.push_back(cf);
            continue;
        }
        if (ret_ready) {
            dict_set_str_internal(vm, ::pyl::root_arg(vm, fr.dict), fr.pending_key, ret);
            ret_ready = false;
            fr.pending_key = nullptr;
        }
        yyjson_val *key = yyjson_obj_iter_next(&fr.it);
        if (!key) {
            ret = v_ptrv(fr.dict);
            st.pop_back();
            ret_ready = true;
            continue;
        }
        fr.pending_key = pyl_str_raw(vm, yyjson_get_str(key), yyjson_get_len(key));
        yyjson_val *val = yyjson_obj_iter_get_val(key);
        FromYYFrame cf;
        cf.node = val;
        st.push_back(cf);
    }
    return ret;
}

// PyLua 值 → yyjson mut 树（全部经拷贝构造：strncpy/rawncpy——doc 为 C 内存，GC 不可见，不得零拷贝引用 GC
// Str；strvalue/迭代可重入脚本 → 每层 pin）v0.11 dumps 三档：ctx.default= 钩子（不可序列化类型接管）/
// 循环引用检测（list/dict，替代静默 null——tuple 不可变不作环根，同 serialize 口径）/ sort_keys。
struct JCtx {
    Value *deflt = nullptr; // default= 钩子（指向调用帧上的 Root<Value> 局部槽）
    bool has_default = false;
    bool sort_keys = false;
    bool allow_nan = true; // CPython：默认输出 NaN/Infinity；False 则 ValueError
    bool skipkeys = false;
    bool check_circular = true;
    std::unordered_set<uint64_t> active; // 递归在栈容器 uid（循环检测；地址跨搬不稳定）
};
static yyjson_mut_val *jy_chk(VM &vm, yyjson_mut_val *v) {
    if (!v)
        pyl_error(vm, EXC_MEMORY, "json: out of memory"); // M32：嵌套节点 OOM 必须显式报错
    return v;
}
static void jy_ok(VM &vm, bool ok) {
    if (!ok)
        pyl_error(vm, EXC_MEMORY, "json: out of memory");
}
static yyjson_mut_val *json_to_yy(VM &vm, yyjson_mut_doc *doc, Value v, int depth, JCtx &ctx) {
    if (depth > 1024)
        pyl_error(vm, EXC_VALUE, "json: too deeply nested");
    if (v == VAL_NONE)
        return jy_chk(vm, yyjson_mut_null(doc));
    if (v == VAL_TRUE)
        return jy_chk(vm, yyjson_mut_true(doc));
    if (v == VAL_FALSE)
        return jy_chk(vm, yyjson_mut_false(doc));
    if (v_is_double(v)) {
        double d = v_dbl(v);
        if (d != d || d == HUGE_VAL || d == -HUGE_VAL) {
            if (!ctx.allow_nan)
                pyl_error(vm, EXC_VALUE, "Out of range float values are not JSON compliant");
            const char *lit = (d != d) ? "NaN" : (d == HUGE_VAL ? "Infinity" : "-Infinity");
            return jy_chk(vm, yyjson_mut_rawncpy(doc, lit, strlen(lit)));
        }
        Str *r = dbl_repr(vm, d); // 沿用既有浮点口径（非 yyjson dtoa）
        yyjson_mut_val *out = jy_chk(vm, yyjson_mut_rawncpy(doc, r->data, r->len));
        return out;
    }
    int64_t i;
    if (v_as_int64(vm, v, &i))
        return jy_chk(vm, yyjson_mut_int(doc, i)); // int48 + Int64 全域
    if (v_is_bigint(v)) {
        Str *r = bi_to_str(vm, (BigInt *)v_ptr(v));
        yyjson_mut_val *out = jy_chk(vm, yyjson_mut_rawncpy(doc, r->data, r->len));
        return out;
    }
    if (!v_is_ptr(v))
        return jy_chk(vm, yyjson_mut_null(doc));
    // dict / list / tuple 子类实例：按载荷编码（CPython：json 把它们当作裸容器）。
    Root<Value> pins(vm, v); // pinlocal: 原 owner 由 pins 保活；下方 v 改为 payload 并由 Root<Value> 更新
    v = pyl_payload(vm, v, 0xFF);
    Root<Value> pin(RootLocalTag{}, vm, v); // v 跨下方各分支的重入（__json__/default/__str__ 钩子、递归）自动更新
    GCObject *o = v_ptr(v);
    yyjson_mut_val *out = nullptr;
    switch (o->tt) {
    case T_STR: {
        Str *s = (Str *)o;
        out = jy_chk(vm, yyjson_mut_strncpy(doc, s->data, s->len));
        break;
    }
    case T_LIST:
    case T_TUPLE: {
        if (ctx.check_circular && ctx.active.count(gc_obj_uid(vm, o)))
            pyl_error(vm, EXC_VALUE, "Circular reference detected");
        if (o->tt == T_LIST && ctx.check_circular)
            ctx.active.insert(gc_obj_uid(vm, o));
        out = jy_chk(vm, yyjson_mut_arr(doc));
        // list/tuple 本体会随递归搬迁：每轮从 pin 槽重取 v/o，items/size 不缓存跨轮。
        for (uint32_t k = 0;; k++) {
            GCObject *o2 = v_ptr(v);
            if (!o2)
                break;
            Value e;
            if (o2->tt == T_LIST) {
                List *l = (List *)o2;
                if (k >= l->size)
                    break;
                e = l->items[k];
            } else if (o2->tt == T_TUPLE) {
                Tuple *tp = (Tuple *)o2;
                if (k >= tp->len)
                    break;
                e = tp->items[k];
            } else {
                break;
            }
            jy_ok(vm, yyjson_mut_arr_add_val(out, json_to_yy(vm, doc, e, depth + 1, ctx)));
        }
        {
            GCObject *o2 = v_ptr(v);
            if (o2 && o2->tt == T_LIST && ctx.check_circular)
                ctx.active.erase(gc_obj_uid(vm, o2));
        }
        break;
    }
    case T_DICT: {
        GCObject *od = v_ptr(v);
        if (!od || od->tt != T_DICT)
            break;
        if (ctx.check_circular && ctx.active.count(gc_obj_uid(vm, od))) // ② 循环引用（同 list）
            pyl_error(vm, EXC_VALUE, "Circular reference detected");
        if (ctx.check_circular)
            ctx.active.insert(gc_obj_uid(vm, od));
        out = jy_chk(vm, yyjson_mut_obj(doc));
        if (!ctx.sort_keys) {
            for (uint32_t k = 0;; k++) {
                GCObject *oc = v_ptr(v);
                if (!oc || oc->tt != T_DICT)
                    break;
                Dict *d = (Dict *)oc;
                if (k >= d->esize)
                    break;
                Value kv0 = d->entries[k].k; // 位级先拷贝：strvalue 重入（用户 __str__）可
                if (kv0 == VAL_UNDEF)
                    continue; // rehash/增删——重入后 entries 下标 k 不可信
                if (!((v_is_ptr(kv0) && v_ptr(kv0)->tt == T_STR) || v_is_int_kind(vm, kv0) || v_is_double(kv0) ||
                      v_is_bool(kv0) || v_is_none(kv0))) {
                    if (ctx.skipkeys)
                        continue;
                    pyl_error(vm, EXC_TYPE, "keys must be str, int, float, bool or None, not %s",
                              pyl_type_name(vm, kv0));
                }
                Root<Value> kpin(RootLocalTag{}, vm, kv0); // 键随搬迁自动更新
                Str *ks = pyl_strvalue(vm, kv0);           // 键 str 化（可重入脚本）
                yyjson_mut_val *kv = jy_chk(vm, yyjson_mut_strncpy(doc, ks->data, ks->len));
                // 值经 dict_get 重取（键对象位级不变=同键，取现值位；键被重入删除 → 跳过——dict_get 重验+restart
                // 同型，CPython 迭代中增删的宽松近似）
                Value cur;
                GCObject *oc2 = v_ptr(v);
                if (!oc2 || oc2->tt != T_DICT)
                    break;
                bool live = dict_get(vm, ::pyl::root_arg(vm, (Dict *)oc2), kv0, &cur);
                yyjson_mut_val *vv = live ? json_to_yy(vm, doc, cur, depth + 1, ctx) : nullptr;
                if (vv)
                    jy_ok(vm, yyjson_mut_obj_add(out, kv, vv));
            }
        } else { // ③ sort_keys：键 str 化后按字典序。
            RootScope scope(vm);
            struct KV {
                RootScope::Slot key;
                RootScope::Slot kstr;
            };
            std::vector<KV> kvs;
            {
                GCObject *oc = v_ptr(v);
                kvs.reserve(oc && oc->tt == T_DICT ? ((Dict *)oc)->elive : 0);
            }
            for (uint32_t k = 0;; k++) {
                GCObject *oc = v_ptr(v);
                if (!oc || oc->tt != T_DICT)
                    break;
                Dict *dcur = (Dict *)oc;
                if (k >= dcur->esize)
                    break;
                Value kv0 = dcur->entries[k].k; // 位级先拷贝（同上：重入后下标失效）
                if (kv0 == VAL_UNDEF)
                    continue;
                if (!((v_is_ptr(kv0) && v_ptr(kv0)->tt == T_STR) || v_is_int_kind(vm, kv0) || v_is_double(kv0) ||
                      v_is_bool(kv0) || v_is_none(kv0))) {
                    if (ctx.skipkeys)
                        continue;
                    pyl_error(vm, EXC_TYPE, "keys must be str, int, float, bool or None, not %s",
                              pyl_type_name(vm, kv0));
                }
                RootScope::Slot ks0 = scope.slot(kv0); // 原键先钉（重入可删键+GC）
                Value ksv = v_ptrv(pyl_strvalue(vm, scope.get(ks0)));
                RootScope::Slot kslot = scope.slot(ksv); // 字符串化键可搬：经根槽重取
                kvs.push_back({ks0, kslot});
            }
            std::sort(kvs.begin(), kvs.end(), [&scope](const KV &a, const KV &b) {
                Str *ak = (Str *)v_ptr(scope.get(a.kstr));
                Str *bk = (Str *)v_ptr(scope.get(b.kstr));
                uint32_t n = ak->len < bk->len ? ak->len : bk->len;
                int c = memcmp(ak->data, bk->data, n);
                return c != 0 ? c < 0 : ak->len < bk->len;
            });
            for (auto &e2 : kvs) {
                GCObject *oc = v_ptr(v);
                if (!oc || oc->tt != T_DICT)
                    break;
                Value cur;
                if (!dict_get(vm, ::pyl::root_arg(vm, (Dict *)oc), scope.get(e2.key), &cur))
                    continue; // 键被重入删除 → 跳过
                Str *ks = (Str *)v_ptr(scope.get(e2.kstr)); // dict_get 可重入搬迁：按根槽重取
                yyjson_mut_val *key = jy_chk(vm, yyjson_mut_strncpy(doc, ks->data, ks->len));
                yyjson_mut_val *vv = json_to_yy(vm, doc, cur, depth + 1, ctx);
                jy_ok(vm, yyjson_mut_obj_add(out, key, vv));
            }
        }
        {
            GCObject *oc = v_ptr(v);
            if (oc && oc->tt == T_DICT && ctx.check_circular)
                ctx.active.erase(gc_obj_uid(vm, oc));
        }
        break;
    }
    default: {
        // ② default 钩子或 TypeError（v 自身由函数入口的 Root<Value> 保活——原两处"回写保活槽"是同值重写，等价空操作）
        RootScope scope(vm);
        if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
            Value hj = type_find_attr(vm, ((Instance *)v_ptr(v))->type, pyl_str_c(vm, "__json__"));
            if (hj != VAL_UNDEF) {
                Value r = pyl_call(vm, hj, &v, 1);
                if (r == v)
                    pyl_error(vm, EXC_VALUE, "__json__() returned self (infinite recursion)");
                // 回调产物跨递归继续使用——真正需要根的就是这一种
                scope.pin(r);
                out = json_to_yy(vm, doc, r, depth + 1, ctx);
                break;
            }
        }
        if (ctx.has_default) {
            Value dv = pyl_call(vm, *ctx.deflt, &v, 1);
            scope.pin(dv);
            // 钩子产物不再过钩子（CPython 语义——防自返回死循环）；仍不可序列化则 TypeError
            ctx.has_default = false;
            out = json_to_yy(vm, doc, dv, depth + 1, ctx);
            ctx.has_default = true;
            break;
        }
        pyl_error(vm, EXC_TYPE, "Object of type %s is not JSON serializable", pyl_type_name(vm, v));
    }
    }
    return out;
}

// 纯内建对象图判定：可走显式栈迭代编码（不跑用户钩子/不重入，因而无搬迁风险）
static bool json_plain_tree(VM &vm, Value root) {
    std::vector<Value> st;
    std::unordered_set<GCObject *> seen;
    st.push_back(root);
    while (!st.empty()) {
        Value v = st.back();
        st.pop_back();
        if (v == VAL_NONE || v == VAL_TRUE || v == VAL_FALSE || v_is_double(v) || v_is_bigint(v))
            continue;
        int64_t iv = 0;
        if (v_as_int64(vm, v, &iv))
            continue;
        if (!v_is_ptr(v))
            return false;
        GCObject *o = v_ptr(v);
        if (o->tt == T_STR)
            continue;
        if (o->tt == T_LIST || o->tt == T_TUPLE) {
            if (!seen.insert(o).second)
                return false; // 共享/环：回退递归路径保持原语义
            if (o->tt == T_LIST) {
                List *l = (List *)o;
                for (uint32_t i = 0; i < l->size; i++)
                    st.push_back(l->items[i]);
            } else {
                Tuple *t = (Tuple *)o;
                for (uint32_t i = 0; i < t->len; i++)
                    st.push_back(t->items[i]);
            }
            continue;
        }
        if (o->tt == T_DICT) {
            if (!seen.insert(o).second)
                return false;
            Dict *d = (Dict *)o;
            for (uint32_t i = 0; i < d->esize; i++) {
                Entry &e = d->entries[i];
                if (e.k == VAL_UNDEF)
                    continue;
                Value k = e.k;
                if (!((v_is_ptr(k) && v_ptr(k)->tt == T_STR) || v_is_int_kind(vm, k) || v_is_double(k) ||
                      v_is_bool(k) || v_is_none(k)))
                    return false;
                st.push_back(e.v);
            }
            continue;
        }
        return false;
    }
    return true;
}

// 纯内建对象图编码：显式帧栈，支持任意深度（无 1024 递归上限/C 栈风险）
static yyjson_mut_val *json_to_yy_iter(VM &vm, yyjson_mut_doc *doc, Value root, JCtx &ctx) {
    struct Frame {
        uint8_t kind = 0; // 0=待求值值 1=list/tuple 2=dict
        Value v = VAL_NONE;
        yyjson_mut_val *out = nullptr;
        uint32_t idx = 0;
        yyjson_mut_val *key = nullptr;
        uint64_t uid = 0;
        bool active = false;
    };
    std::vector<Frame> st;
    Frame rf;
    rf.v = root;
    st.push_back(rf);
    yyjson_mut_val *retp = nullptr;
    bool ret_ready = false;
    while (!st.empty()) {
        Frame &fr = st.back();
        if (fr.kind == 0) {
            Value v = fr.v;
            if (!v_is_ptr(v)) {
                retp = json_to_yy(vm, doc, v, 0, ctx);
                st.pop_back();
                ret_ready = true;
                continue;
            }
            GCObject *o = v_ptr(v);
            if (o->tt == T_LIST || o->tt == T_TUPLE) {
                uint64_t uid = 0;
                if (ctx.check_circular) {
                    uid = gc_obj_uid(vm, o);
                    if (ctx.active.count(uid))
                        pyl_error(vm, EXC_VALUE, "Circular reference detected");
                }
                bool active_added = ctx.check_circular && o->tt == T_LIST;
                if (active_added)
                    ctx.active.insert(uid);
                yyjson_mut_val *arr = jy_chk(vm, yyjson_mut_arr(doc));
                st.pop_back();
                Frame nf;
                nf.kind = 1;
                nf.v = v;
                nf.out = arr;
                nf.uid = uid;
                nf.active = active_added;
                st.push_back(nf);
                continue;
            }
            if (o->tt == T_DICT) {
                uint64_t uid = 0;
                if (ctx.check_circular) {
                    uid = gc_obj_uid(vm, o);
                    if (ctx.active.count(uid))
                        pyl_error(vm, EXC_VALUE, "Circular reference detected");
                    ctx.active.insert(uid);
                }
                yyjson_mut_val *obj = jy_chk(vm, yyjson_mut_obj(doc));
                st.pop_back();
                Frame nf;
                nf.kind = 2;
                nf.v = v;
                nf.out = obj;
                nf.uid = uid;
                nf.active = ctx.check_circular;
                st.push_back(nf);
                continue;
            }
            retp = json_to_yy(vm, doc, v, 0, ctx);
            st.pop_back();
            ret_ready = true;
            continue;
        }
        if (fr.kind == 1) {
            if (ret_ready) {
                jy_ok(vm, yyjson_mut_arr_add_val(fr.out, retp));
                ret_ready = false;
            }
            GCObject *o = v_ptr(fr.v);
            uint32_t n = o->tt == T_LIST ? ((List *)o)->size : ((Tuple *)o)->len;
            if (fr.idx >= n) {
                if (fr.active)
                    ctx.active.erase(fr.uid);
                retp = fr.out;
                st.pop_back();
                ret_ready = true;
                continue;
            }
            Value e = o->tt == T_LIST ? ((List *)o)->items[fr.idx] : ((Tuple *)o)->items[fr.idx];
            fr.idx++;
            Frame cf;
            cf.v = e;
            st.push_back(cf);
            continue;
        }
        if (ret_ready) {
            jy_ok(vm, yyjson_mut_obj_add(fr.out, fr.key, retp));
            ret_ready = false;
            fr.key = nullptr;
        }
        GCObject *o = v_ptr(fr.v);
        Dict *d = (Dict *)o;
        bool found = false;
        Value ekey = VAL_NONE, eval = VAL_NONE;
        while (fr.idx < d->esize) {
            Entry &e = d->entries[fr.idx++];
            if (e.k == VAL_UNDEF)
                continue;
            ekey = e.k;
            eval = e.v;
            found = true;
            break;
        }
        if (!found) {
            if (fr.active)
                ctx.active.erase(fr.uid);
            retp = fr.out;
            st.pop_back();
            ret_ready = true;
            continue;
        }
        Str *ks = (v_is_ptr(ekey) && v_ptr(ekey)->tt == T_STR) ? (Str *)v_ptr(ekey) : pyl_strvalue(vm, ekey);
        fr.key = jy_chk(vm, yyjson_mut_strncpy(doc, ks->data, ks->len));
        Frame cf;
        cf.v = eval;
        st.push_back(cf);
    }
    return retp;
}

// ---------------- 纯内建树直写（免 yyjson 中间树 + 分隔符二遍重写） ----------------
static void jf_put(VM &vm, StrBuf &sb, const char *p, uint32_t n) { sb.put(vm, p, n); }

// 扫描是否存在需要 JSON 转义/编码的字节。escape_unicode=true 时 >=0x80 也算需要转义；
// 否则非 ASCII 字节原样输出（只影响 has_nonascii）。
static inline bool jf_scan_escape(const char *p, uint32_t n, bool escape_unicode, bool *has_nonascii) {
    bool high = false;
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
    const __m128i zero = _mm_setzero_si128();
    const __m128i quote = _mm_set1_epi8('"');
    const __m128i bslash = _mm_set1_epi8('\\');
    const __m128i ctrl_lim = _mm_set1_epi8(0x1f);
    uint32_t i = 0;
    for (; i + 16 <= n; i += 16) {
        __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p + i));
        unsigned hm = static_cast<unsigned>(_mm_movemask_epi8(v));
        if (hm) {
            if (escape_unicode) {
                if (has_nonascii)
                    *has_nonascii = true;
                return true;
            }
            high = true;
        }
        __m128i bad = _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(v, quote), _mm_cmpeq_epi8(v, bslash)),
                                   _mm_cmpeq_epi8(_mm_subs_epu8(v, ctrl_lim), zero));
        if (_mm_movemask_epi8(bad))
            return true;
    }
    for (; i < n; i++) {
        unsigned char c = static_cast<unsigned char>(p[i]);
        if (c >= 0x80) {
            if (escape_unicode) {
                if (has_nonascii)
                    *has_nonascii = true;
                return true;
            }
            high = true;
        } else if (c == '"' || c == '\\' || c < 0x20) {
            return true;
        }
    }
#else
    for (uint32_t i = 0; i < n; i++) {
        unsigned char c = static_cast<unsigned char>(p[i]);
        if (c >= 0x80) {
            if (escape_unicode) {
                if (has_nonascii)
                    *has_nonascii = true;
                return true;
            }
            high = true;
        } else if (c == '"' || c == '\\' || c < 0x20) {
            return true;
        }
    }
#endif
    if (has_nonascii)
        *has_nonascii = high;
    return false;
}

static inline char *jf_emit_ascii_esc(char *o, unsigned char c) {
    static const char HEX[] = "0123456789abcdef";
    o[0] = '\\';
    switch (c) {
    case '"': o[1] = '"'; return o + 2;
    case '\\': o[1] = '\\'; return o + 2;
    case '\b': o[1] = 'b'; return o + 2;
    case '\f': o[1] = 'f'; return o + 2;
    case '\n': o[1] = 'n'; return o + 2;
    case '\r': o[1] = 'r'; return o + 2;
    case '\t': o[1] = 't'; return o + 2;
    default:
        o[1] = 'u';
        o[2] = '0';
        o[3] = '0';
        o[4] = HEX[(c >> 4) & 15];
        o[5] = HEX[c & 15];
        return o + 6;
    }
}

// escape_unicode=true 且含非 ASCII：连续 UTF-8 解码标量路径（避免每个高字节都命中块扫描 mask）。
static char *jf_write_escaped_unicode_nonascii(const char *p, uint32_t n, char *o) {
    const char *end = p + n;
    static const char HEX[] = "0123456789abcdef";
    while (p < end) {
        unsigned char c = static_cast<unsigned char>(*p);
        if (c < 0x80) {
            p++;
            if (c == '"' || c == '\\' || c < 0x20)
                o = jf_emit_ascii_esc(o, c);
            else
                *o++ = static_cast<char>(c);
        } else {
            uint32_t adv = 1;
            uint32_t cp = pyl_utf8_decode_tolerant(p, end, &adv);
            p += adv ? adv : 1;
            if (cp <= 0xFFFF) {
                o[0] = '\\';
                o[1] = 'u';
                o[2] = HEX[(cp >> 12) & 15];
                o[3] = HEX[(cp >> 8) & 15];
                o[4] = HEX[(cp >> 4) & 15];
                o[5] = HEX[cp & 15];
                o += 6;
            } else {
                uint32_t u = cp - 0x10000;
                uint32_t hi = 0xD800 + (u >> 10);
                uint32_t lo = 0xDC00 + (u & 0x3FF);
                o[0] = '\\'; o[1] = 'u';
                o[2] = HEX[(hi >> 12) & 15]; o[3] = HEX[(hi >> 8) & 15];
                o[4] = HEX[(hi >> 4) & 15]; o[5] = HEX[hi & 15];
                o[6] = '\\'; o[7] = 'u';
                o[8] = HEX[(lo >> 12) & 15]; o[9] = HEX[(lo >> 8) & 15];
                o[10] = HEX[(lo >> 4) & 15]; o[11] = HEX[lo & 15];
                o += 12;
            }
        }
    }
    return o;
}

// 块扫描 + 整段拷贝写入（不含首尾引号）。调用方保证目标容量足够（最坏 6*n）。
// 仅处理：escape_unicode=false（非 ASCII 原样）或 escape_unicode=true 且纯 ASCII。
static char *jf_write_escaped(const char *p, uint32_t n, char *o, bool escape_unicode, bool has_nonascii) {
    if (escape_unicode && has_nonascii)
        return jf_write_escaped_unicode_nonascii(p, n, o);
    const char *end = p + n;
    while (p < end) {
#if defined(__SSE2__) || defined(_M_X64) || defined(_M_AMD64)
        if (end - p >= 16) {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p));
            unsigned mask = static_cast<unsigned>(_mm_movemask_epi8(
                _mm_or_si128(_mm_or_si128(_mm_cmpeq_epi8(v, _mm_set1_epi8('"')),
                                          _mm_cmpeq_epi8(v, _mm_set1_epi8('\\'))),
                             _mm_cmpeq_epi8(_mm_subs_epu8(v, _mm_set1_epi8(0x1f)), _mm_setzero_si128()))));
            if (mask == 0) {
                memcpy(o, p, 16);
                o += 16;
                p += 16;
                continue;
            }
            uint32_t k = 0;
            while ((mask & 1u) == 0) {
                mask >>= 1;
                k++;
            }
            if (k) {
                memcpy(o, p, k);
                o += k;
                p += k;
            }
            // p 指向首个需要转义的 ASCII 字节，落到下方标量分支处理
        }
#endif
        unsigned char c = static_cast<unsigned char>(*p++);
        if (c == '"' || c == '\\' || c < 0x20)
            o = jf_emit_ascii_esc(o, c);
        else
            *o++ = static_cast<char>(c);
    }
    return o;
}

static void jf_esc_str(VM &vm, StrBuf &sb, Str *s, bool escape_unicode) {
    bool has_nonascii = false;
    if (!jf_scan_escape(s->data, s->len, escape_unicode, &has_nonascii)) {
        // 无转义：输出长度恰为 n+2，免 6 倍最坏预留与逐字节循环
        uint64_t total = static_cast<uint64_t>(s->len) + 2u;
        if (total > 0x7FFFFFFFu)
            pyl_error(vm, EXC_MEMORY, "json: output too large");
        sb.need(vm, static_cast<uint32_t>(total));
        if (sb.failed)
            return;
        char *o = sb.p + sb.len;
        o[0] = '"';
        if (s->len)
            memcpy(o + 1, s->data, s->len);
        o[s->len + 1] = '"';
        sb.len += static_cast<uint32_t>(total);
        return;
    }
    // 最坏输出：ensure_ascii 每字节最多 6 字符（\uXXXX），否则 1 字节原样
    uint64_t worst = static_cast<uint64_t>(s->len) * 6u + 2u;
    if (worst > 0x7FFFFFFFu)
        pyl_error(vm, EXC_MEMORY, "json: output too large");
    sb.need(vm, static_cast<uint32_t>(worst));
    if (sb.failed)
        return;
    char *o = sb.p + sb.len;
    char *obase = o;
    o[0] = '"';
    o++;
    o = jf_write_escaped(s->data, s->len, o, escape_unicode, has_nonascii);
    *o++ = '"';
    sb.len += static_cast<uint32_t>(o - obase);
}

// 顶层单个 str 的直建快路径：无转义时直接分配定长 Str（引号+原文+引号），
// 跳过 StrBuf 临时块与 finish 二次拷贝。有转义/非 ASCII 编码时返回 false 交回通用路径。
static bool jf_try_dump_str_direct(VM &vm, Value v, bool escape_unicode, Value *out) {
    if (!v_is_ptr(v) || v_ptr(v)->tt != T_STR)
        return false;
    Root<Value> rv(vm, v);
    Str *s = (Str *)v_ptr(rv.get());
    bool has_nonascii = false;
    if (jf_scan_escape(s->data, s->len, escape_unicode, &has_nonascii))
        return false;
    bool ascii_out = escape_unicode || !has_nonascii;
    uint64_t total = static_cast<uint64_t>(s->len) + 2u;
    if (total > 0x7FFFFFFFu)
        pyl_error(vm, EXC_MEMORY, "json: output too large");
    Str *r = pyl_str_alloc(vm, static_cast<uint32_t>(total), !ascii_out);
    s = (Str *)v_ptr(rv.get());
    char *d = r->data;
    d[0] = '"';
    if (s->len)
        memcpy(d + 1, s->data, s->len);
    d[s->len + 1] = '"';
    Str *res = pyl_str_finalize(vm, r, static_cast<uint32_t>(total), ascii_out, 0);
    *out = v_ptrv(res);
    return true;
}
// 纯内建对象树直写：不支持对象/非 str 键/NaN（allow_nan=false）时返回 false 由调用方回退
// （异常仍按原口径抛）。不跑用户代码，无 GC 点；容器成员按下标即时读取。
static bool json_fast_plain(VM &vm, Value root, StrBuf &sb, Str *sep_item, Str *sep_key, bool escape_unicode,
                            bool allow_nan) {
    struct F {
        uint8_t kind; // 1=list/tuple 2=dict
        Value v;
        uint32_t idx;
        bool first;
    };
    std::vector<F> st;
    auto emit_scalar_or_open = [&](Value v) -> int { // 1=已消费（标量或空容器） 0=已压入容器帧 -1=不支持
        if (v == VAL_NONE) {
            jf_put(vm, sb, "null", 4);
            return 1;
        }
        if (v == VAL_TRUE) {
            jf_put(vm, sb, "true", 4);
            return 1;
        }
        if (v == VAL_FALSE) {
            jf_put(vm, sb, "false", 5);
            return 1;
        }
        if (v_is_double(v)) {
            double d = v_dbl(v);
            if (d != d || d == HUGE_VAL || d == -HUGE_VAL) {
                if (!allow_nan)
                    pyl_error(vm, EXC_VALUE, "Out of range float values are not JSON compliant");
                const char *lit = (d != d) ? "NaN" : (d == HUGE_VAL ? "Infinity" : "-Infinity");
                jf_put(vm, sb, lit, (uint32_t)strlen(lit));
            } else {
                char buf[64];
                uint32_t n = dbl_repr_to(buf, d);
                jf_put(vm, sb, buf, n);
            }
            return 1;
        }
        int64_t iv;
        if (v_as_int64(vm, v, &iv)) {
            char buf[24];
            uint32_t n = pyl_i64_to_dec_buf(buf, iv);
            jf_put(vm, sb, buf, n);
            return 1;
        }
        if (v_is_bigint(v)) {
            Str *bs = bi_to_str(vm, (BigInt *)v_ptr(v));
            jf_put(vm, sb, bs->data, bs->len);
            return 1;
        }
        if (!v_is_ptr(v))
            return -1;
        GCObject *o = v_ptr(v);
        if (o->tt == T_STR) {
            jf_esc_str(vm, sb, (Str *)o, escape_unicode);
            return 1;
        }
        if (o->tt == T_LIST || o->tt == T_TUPLE) {
            uint32_t n = o->tt == T_LIST ? ((List *)o)->size : ((Tuple *)o)->len;
            if (n == 0) {
                jf_put(vm, sb, "[]", 2);
                return 1;
            }
            jf_put(vm, sb, "[", 1);
            st.push_back(F{1, v, 0, true});
            return 0;
        }
        if (o->tt == T_DICT) {
            jf_put(vm, sb, "{", 1);
            st.push_back(F{2, v, 0, true});
            return 0;
        }
        return -1;
    };
    int r0 = emit_scalar_or_open(root);
    if (r0 < 0)
        return false;
    // 根为空容器时 emit 返回1；非空容器已压帧；若根非容器循环直接结束
    while (!st.empty()) {
        F &f = st.back();
        if (f.kind == 1) {
            GCObject *o = v_ptr(f.v);
            if (o->tt != T_LIST && o->tt != T_TUPLE)
                return false;
            uint32_t n = o->tt == T_LIST ? ((List *)o)->size : ((Tuple *)o)->len;
            if (f.idx >= n) {
                jf_put(vm, sb, "]", 1);
                st.pop_back();
                continue;
            }
            if (!f.first)
                jf_put(vm, sb, sep_item->data, sep_item->len);
            f.first = false;
            Value e = o->tt == T_LIST ? ((List *)o)->items[f.idx] : ((Tuple *)o)->items[f.idx];
            f.idx++;
            int r = emit_scalar_or_open(e);
            if (r < 0)
                return false;
        } else {
            GCObject *o = v_ptr(f.v);
            if (o->tt != T_DICT)
                return false;
            Dict *d = (Dict *)o;
            while (f.idx < d->esize && d->entries[f.idx].k == VAL_UNDEF)
                f.idx++;
            if (f.idx >= d->esize) {
                jf_put(vm, sb, "}", 1);
                st.pop_back();
                continue;
            }
            Entry &ent = d->entries[f.idx++];
            if (!(v_is_ptr(ent.k) && v_ptr(ent.k)->tt == T_STR))
                return false; // 非 str 键交回原路径（strvalue/数字键/报错语义）
            if (!f.first)
                jf_put(vm, sb, sep_item->data, sep_item->len);
            f.first = false;
            jf_esc_str(vm, sb, (Str *)v_ptr(ent.k), escape_unicode);
            jf_put(vm, sb, sep_key->data, sep_key->len);
            int r = emit_scalar_or_open(ent.v);
            if (r < 0)
                return false;
        }
    }
    return true;
}

// dumps(obj, *, default=None, indent=None, ensure_ascii=True, sort_keys=False) v0.11 三档
static Value js_dumps(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    NA1();
    Value deflt_val = VAL_NONE;
    // default 回调由 Root<Value> 挂局部简单变量保活，JCtx::deflt 指向该栈槽（满足 pin_check 纪律）。
    Root<Value> lp_deflt(RootLocalTag{}, vm, deflt_val);
    JCtx ctx;
    ctx.deflt = &deflt_val;
    Root<Value> pdef(vm,
                     VAL_NONE); // default 回调跨 抛错窗保活；槽在 entry_top 之下，落点必重抛时析构跳过即无残留（自愈）
    Root<Value> psep_item(vm, VAL_NONE), psep_key(vm, VAL_NONE);
    yyjson_write_flag wflg = 0;
    bool has_sep = false, indented = false;
    if (kw) {
        auto KWD = [&]() -> Handle<Dict> { return kw; };
        Value v;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "separators"), &v) && !v_is_none(v)) {
            uint32_t n = 0;
            Value *items = nullptr;
            if (v_is_ptr(v) && v_ptr(v)->tt == T_TUPLE) {
                items = ((Tuple *)v_ptr(v))->items;
                n = ((Tuple *)v_ptr(v))->len;
            } else if (v_is_ptr(v) && v_ptr(v)->tt == T_LIST) {
                items = ((List *)v_ptr(v))->items;
                n = ((List *)v_ptr(v))->size;
            } else {
                pyl_error(vm, EXC_TYPE, "separators must be a tuple or list");
            }
            if (n != 2 || !(v_is_ptr(items[0]) && v_ptr(items[0])->tt == T_STR) ||
                !(v_is_ptr(items[1]) && v_ptr(items[1])->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "separators must be a 2-tuple of strings");
            has_sep = true;
            psep_item.rebind(items[0]);
            psep_key.rebind(items[1]);
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "default"), &v) && !v_is_none(v)) {
            bool ok = false;
            if (v_is_ptr(v)) {
                switch (v_ptr(v)->tt) {
                case T_NATIVE:
                case T_FUNCTION:
                case T_BOUND:
                case T_TYPE:
                case T_LRU:
                    ok = true;
                    break;
                case T_WRAPPER:
                    ok = ((Wrapper *)v_ptr(v))->kind == W_STATICMETHOD;
                    break;
                case T_INSTANCE:
                    ok = type_find_attr(vm, ((Instance *)v_ptr(v))->type, pyl_str_c(vm, "__call__")) != VAL_UNDEF;
                    break;
                default:
                    break;
                }
            }
            if (!ok)
                pyl_error(vm, EXC_TYPE, "default must be callable");
            deflt_val = v;
            ctx.has_default = true;
            pdef.rebind(v);
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "indent"), &v) && !v_is_none(v)) {
            int64_t n;
            if (!v_as_int64(vm, v, &n) || (n != 2 && n != 4))
                pyl_error(vm, EXC_VALUE, "indent must be None, 2 or 4 (yyjson flag form)");
            wflg |= n == 2 ? YYJSON_WRITE_PRETTY_TWO_SPACES : YYJSON_WRITE_PRETTY;
            indented = true;
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "ensure_ascii"), &v)) {
            // CPython 收 bool；此处宽松收 truthy——False/None 即关转义
            if (!v_truthy_raw(v))
                wflg &= ~yyjson_write_flag(YYJSON_WRITE_ESCAPE_UNICODE);
            else
                wflg |= YYJSON_WRITE_ESCAPE_UNICODE;
        } else {
            wflg |= YYJSON_WRITE_ESCAPE_UNICODE; // 默认 True（既有 UTF-16 转义口径）
        }
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "sort_keys"), &v) && v_truthy_raw(v))
            ctx.sort_keys = true;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "allow_nan"), &v) && !v_truthy_raw(v))
            ctx.allow_nan = false;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "skipkeys"), &v))
            ctx.skipkeys = v_truthy_raw(v);
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KWD()), pyl_str_c(vm, "check_circular"), &v))
            ctx.check_circular = v_truthy_raw(v);
        for (uint32_t i = 0; i < KWD()->esize; i++) {
            Value kk;
            {
                NoGCGuard ng(vm);
                Dict *kwc = KWD().raw(ng);
                kk = kwc->entries[i].k;
            }
            if (kk == VAL_UNDEF)
                continue;
            if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "keywords must be strings");
            Str *kn = (Str *)v_ptr(kk);
            if (!(str_eq(kn, pyl_str_c(vm, "separators")) || str_eq(kn, pyl_str_c(vm, "default")) ||
                  str_eq(kn, pyl_str_c(vm, "indent")) || str_eq(kn, pyl_str_c(vm, "ensure_ascii")) ||
                  str_eq(kn, pyl_str_c(vm, "sort_keys")) || str_eq(kn, pyl_str_c(vm, "allow_nan")) ||
                  str_eq(kn, pyl_str_c(vm, "skipkeys")) || str_eq(kn, pyl_str_c(vm, "check_circular"))))
                pyl_error(vm, EXC_TYPE, "dumps() got an unexpected keyword argument '%s'", kn->data);
        }
    } else {
        wflg |= YYJSON_WRITE_ESCAPE_UNICODE;
    }
    // CPython 默认分隔符：无 indent 为 (', ', ': ')，有 indent 为 (',', ': ')。后者正是 yyjson PRETTY 的
    // 形态（逗号后换行缩进、"key": value），无需改写；前者走下方 separators 后处理（显式传则以其为准）。
    if (!has_sep && !indented) {
        Value si = v_ptrv(pyl_str_c(vm, ", "));
        psep_item.rebind(si); // 先入根再取第二项：pyl_str_c 可分配触发搬迁
        Value sk = v_ptrv(pyl_str_c(vm, ": "));
        psep_key.rebind(sk);
        has_sep = true;
    }
    // 纯内建树 + 无缩进：直接按 separators 流式写 StrBuf，免 yyjson 中间树与分隔符二遍重写；
    // 遇不支持对象/非 str 键交回原 yyjson 路径（保持全部语义）。
    if (!ctx.sort_keys && !indented && has_sep) {
        bool esc_unicode = (wflg & YYJSON_WRITE_ESCAPE_UNICODE) != 0;
        Value direct;
        if (jf_try_dump_str_direct(vm, ARG(0), esc_unicode, &direct))
            return direct;
        StrBuf fsb;
        fsb.init();
        SbGuard fsbg(vm, fsb);
        if (json_plain_tree(vm, ARG(0)) &&
            json_fast_plain(vm, ARG(0), fsb, (Str *)v_ptr(psep_item.get()), (Str *)v_ptr(psep_key.get()), esc_unicode,
                            ctx.allow_nan)) {
            Str *out = fsb.finish(vm, false);
            return v_ptrv(out);
        }
    }
    yyjson_alc alc = yy_alc_of(vm);
    yyjson_mut_doc *doc = yyjson_mut_doc_new(&alc);
    if (!doc)
        pyl_error(vm, EXC_MEMORY, "json: out of memory");
    // 实参 ARG(0) 在协程栈上本就是根
    Coroutine *volatile dp_co = vm.co;
    Frame *volatile dp_ci = vm.co->ci;
    uint32_t volatile dp_top = vm.co->vs.top;
    uint32_t volatile entry_roots_n = vm.co->roots_n;
    uint32_t volatile pause_d0 = vm.pause_n;
    uint32_t volatile addr_root_n0 = pyl_addr_root_depth(vm);
    yyjson_mut_doc *volatile dp_doc = doc;
    char *volatile dp_txt = nullptr;
    try {
        yyjson_mut_val *root = (!ctx.sort_keys && json_plain_tree(vm, ARG(0))) ? json_to_yy_iter(vm, doc, ARG(0), ctx)
                                                                               : json_to_yy(vm, doc, ARG(0), 0, ctx);
        if (!root)
            pyl_error(vm, EXC_MEMORY, "json: out of memory");
        yyjson_mut_doc_set_root(doc, root);
        size_t len = 0;
        char *txt = yyjson_mut_write_opts(doc, wflg, &alc, &len, nullptr);
        dp_doc = nullptr;
        yyjson_mut_doc_free(doc);
        if (!txt)
            pyl_error(vm, EXC_MEMORY, "json: dumps failed (out of memory)");
        dp_txt = txt;
        if (len > 0x7FFFFFFFu)
            pyl_error(vm, EXC_MEMORY, "json: output too large");
        if (has_sep) {
            // yyjson 不提供自定义分隔符：在字符串外把结构逗号/冒号替换成 separators。
            // 冒号后的既有空格（PRETTY 形态 ": "）先吞掉，再写 key_sep；逗号后的换行/缩进保留。
            // json_to_yy 期间可重入搬迁：此时按根槽取最终地址。
            Str *sep_item = (Str *)v_ptr(psep_item.get());
            Str *sep_key = (Str *)v_ptr(psep_key.get());
            // 两趟（先计长、后直写定长缓冲）：默认分隔符即走此路径，不再有 std::string 扩容重拷
            bool all_ascii = true;
            auto rewrite = [&](char *dst) -> size_t { // dst == nullptr：只计长
                size_t w = 0;
                bool instr = false, esc = false;
                for (size_t i = 0; i < len; i++) {
                    char c = txt[i];
                    const char *sep = nullptr;
                    uint32_t sepn = 0;
                    if (instr) {
                        if (esc)
                            esc = false;
                        else if (c == '\\')
                            esc = true;
                        else if (c == '"')
                            instr = false;
                    } else if (c == '"') {
                        instr = true;
                    } else if (c == ',') {
                        sep = sep_item->data, sepn = sep_item->len;
                    } else if (c == ':') {
                        sep = sep_key->data, sepn = sep_key->len;
                        while (i + 1 < len && txt[i + 1] == ' ')
                            i++;
                    }
                    if (sep) {
                        if (dst)
                            memcpy(dst + w, sep, sepn);
                        w += sepn;
                        continue;
                    }
                    if (!dst && (unsigned char)c >= 0x80u)
                        all_ascii = false;
                    if (dst)
                        dst[w] = c;
                    w++;
                }
                return w;
            };
            if (!((sep_item->h.marked & GC_ASCII) && (sep_key->h.marked & GC_ASCII)))
                all_ascii = false;
            size_t olen = rewrite(nullptr);
            if (olen > 0x7FFFFFFFu)
                pyl_error(vm, EXC_MEMORY, "json: output too large");
            Str *so = pyl_str_alloc(vm, (uint32_t)olen, !all_ascii);
            sep_item = (Str *)v_ptr(psep_item.get());
            sep_key = (Str *)v_ptr(psep_key.get());
            rewrite(so->data);
            so = pyl_str_finalize(vm, so, (uint32_t)olen, all_ascii);
            dp_txt = nullptr;
            (alc.free)(alc.ctx, txt);
            return v_ptrv(so);
        }
        Str *out = pyl_str_raw(vm, txt, (uint32_t)len);
        dp_txt = nullptr;
        (alc.free)(alc.ctx, txt);
        return v_ptrv(out);
    } catch (const PylThrown &) {
        pyl_land_recover(vm, dp_co, dp_ci, dp_top, entry_roots_n, pause_d0, addr_root_n0);
        if (dp_doc)
            yyjson_mut_doc_free(dp_doc);
        if (dp_txt)
            (alc.free)(alc.ctx, dp_txt);
        std::unordered_set<uint64_t>().swap(ctx.active);
        throw;
    } catch (...) {
        pyl_land_recover(vm, dp_co, dp_ci, dp_top, entry_roots_n, pause_d0, addr_root_n0);
        if (dp_doc)
            yyjson_mut_doc_free(dp_doc);
        if (dp_txt)
            (alc.free)(alc.ctx, dp_txt);
        std::unordered_set<uint64_t>().swap(ctx.active);
        if (!vm.err_pending)
            pyl_set_pending_error(vm,
                                  v_is_ptr(vm.mem_err) ? vm.mem_err : pyl_make_exc(vm, EXC_MEMORY, "out of memory"));
        throw PylThrown{};
    }
}

static Value js_loads(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    NA1();
    Str *s = nullptr; // R12：规范 §8 创建即 nullptr
    if (v_is_memview(ARG(0)))
        pyl_error(vm, EXC_TYPE, "the JSON object must be str, bytes or bytearray, not memoryview");
    if (v_is_byteslike(ARG(0))) {
        const uint8_t *p = v_bl_data(ARG(0));
        uint32_t n = v_bl_len(ARG(0));
        const char *enc = "utf-8";
        uint32_t skip = 0;
        if (n >= 4 && p[0] == 0xFF && p[1] == 0xFE && p[2] == 0 && p[3] == 0)
            enc = "utf-32";
        else if (n >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 0xFE && p[3] == 0xFF)
            enc = "utf-32";
        else if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF)
            skip = 3;
        else if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE)
            enc = "utf-16";
        else if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF)
            enc = "utf-16";
        s = pyl_codec_decode(vm, p + skip, n - skip, pyl_str_c(vm, enc), nullptr);
    } else if (v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR) {
        s = pyl_strvalue(vm, ARG(0));
    } else {
        pyl_error(vm, EXC_TYPE, "the JSON object must be str, bytes or bytearray, not %s", pyl_type_name(vm, ARG(0)));
    }
    yyjson_alc alc = yy_alc_of(vm);
    yyjson_read_err err;
    // BIGNUM_AS_RAW：超 i64/u64 的整数与超 double 的浮点保留原文（桥层分流）
    yyjson_doc *doc = yyjson_read_opts(s->data, s->len, YYJSON_READ_BIGNUM_AS_RAW, &alc, &err);
    if (!doc) {
        if (err.code == YYJSON_READ_ERROR_MEMORY_ALLOCATION)
            pyl_error(vm, EXC_MEMORY, "json: out of memory");
        pyl_error(vm, EXC_VALUE, "json: %s at position %u", err.msg, (unsigned)err.pos);
    }
    Coroutine *volatile ld_co = vm.co;
    Frame *volatile ld_ci = vm.co->ci;
    uint32_t volatile ld_top = vm.co->vs.top;
    uint32_t volatile entry_roots_n = vm.co->roots_n;
    uint32_t volatile pause_d0 = vm.pause_n;
    uint32_t volatile addr_root_n0 = pyl_addr_root_depth(vm);
    try {
        Value r = json_from_yy(vm, yyjson_doc_get_root(doc));
        yyjson_doc_free(doc);
        return r;
    } catch (const PylThrown &) {
        pyl_land_recover(vm, ld_co, ld_ci, ld_top, entry_roots_n, pause_d0, addr_root_n0);
        yyjson_doc_free(doc);
        throw;
    } catch (...) {
        pyl_land_recover(vm, ld_co, ld_ci, ld_top, entry_roots_n, pause_d0, addr_root_n0);
        yyjson_doc_free(doc);
        if (!vm.err_pending)
            pyl_set_pending_error(vm,
                                  v_is_ptr(vm.mem_err) ? vm.mem_err : pyl_make_exc(vm, EXC_MEMORY, "out of memory"));
        throw PylThrown{};
    }
}

void stdlib_reg_json(VM &vm) {
    // _json：原生内核（Phase A json 拆分——dump/load/Encoder/Decoder 在 stdlib/json.pyl）
    Module *json = stdlib_new_module(vm, "_json");
    stdlib_mod_fn(vm, json, "dumps", js_dumps);
    stdlib_mod_fn(vm, json, "loads", js_loads);
}

} // namespace pyl

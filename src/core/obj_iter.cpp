// obj_iter.cpp — 真值/长度/成员测试/迭代协议与 B 轨 dst 重载
#include "object_internal.h"

namespace pyl {

bool pyl_truthy(VM &vm, Value v) {
    bool fast;
    if (exact_truthy_fast(vm, v, &fast))
        return fast;
    if (!v_is_ptr(v))
        return v_truthy_raw(v);
    GCObject *o = v_ptr(v);
    switch (o->tt) {
    // 其余精确容器/标量已由 exact_truthy_fast 短路；这里只保留可回调/特殊状态路径。
    case T_SHARED: {
        SharedObj *s = (SharedObj *)o;
        if (pyl_shared_kind_is_sync(s->kind))
            return true;
        if (s->kind == SHARED_KIND_MAP)
            return pyl_thread_shared_map_count(s) != 0;
        return s->len != 0;
    }
    case T_MEMVIEW: {
        MemView *m = (MemView *)o;
        mv_check_live(vm, m);
        if (m->ndim == 0)
            pyl_error(vm, EXC_TYPE, "0-dim memory has no length");
        return mv_shape(m)[0] != 0;
    }
    case T_DECIMAL:
        return dec_truthy((Decimal *)o);
    case T_TIMEDELTA:
        return ((TimeDelta *)o)->us != 0;
    case T_PLUGIN: { // v13：bool_val 优先于 len；无钩子 → 恒真（v4 行为）
        PluginObj *po = (PluginObj *)o;
        const pyl_obj_hooks *hk = po->hooks;
        if (hk && PYL_OBJ_HAS(hk, bool_val) && hk->bool_val) {
            int err = 0;
            int b = pyl_ext_hook_bool(vm, po, &err);
            if (err)
                pyl_error(vm, EXC_TYPE, "__bool__() failed for '%s'", pyl_type_name(vm, v));
            return b != 0;
        }
        if (hk && PYL_OBJ_HAS(hk, len) && hk->len) {
            int err = 0;
            int64_t n = pyl_ext_hook_len(vm, po, &err);
            if (err)
                pyl_error(vm, EXC_TYPE, "object of type '%s' has no len()", pyl_type_name(vm, v));
            return n != 0;
        }
        return true;
    }
    case T_INSTANCE: {
        Instance *in = (Instance *)o;
        Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_BOOL));
        if (f != VAL_UNDEF) {
            // 传不钉：v 只作为实参传出，调用后不再解引用——无需 pin
            return v_truthy_raw(pyl_call(vm, f, &v, 1));
        }
        f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_LEN));
        if (f != VAL_UNDEF) {
            Value r = pyl_call(vm, f, &v, 1); // 传不钉：同上
            int64_t n;
            if (v_as_int64(vm, r, &n)) {
                if (n < 0)
                    pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
                return n != 0;
            }
            if (v_is_bigint(r)) {
                if (((BigInt *)v_ptr(r))->neg)
                    pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
                pyl_error(vm, EXC_OVERFLOW, "cannot fit 'int' into an index-sized integer");
            }
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, r));
        }
        return true;
    }
    default:
        return true;
    }
}

uint64_t pyl_len(VM &vm, Value v) {
    uint64_t fast;
    if (exact_len_fast(vm, v, &fast))
        return fast;
    if (v_is_ptr(v)) {
        GCObject *o = v_ptr(v);
        switch (o->tt) {
        // 其余精确 str/bytes/容器已由 exact_len_fast 短路；保留共享块/视图/插件/类/实例。
        case T_SHARED: {
            SharedObj *s = (SharedObj *)o;
            if (pyl_shared_kind_is_sync(s->kind))
                pyl_error(vm, EXC_TYPE, "'Block' object of kind %s has no len()", ::pyl::ts_kind_name(s->kind));
            if (s->kind == SHARED_KIND_MAP)
                return pyl_thread_shared_map_count(s);
            return s->len;
        }
        case T_MEMVIEW: {                         // shape[0]（ND 也不报错——CPython memory_length 同）
            MemView *m = (MemView *)o;
            mv_check_live(vm, m);
            if (m->ndim == 0)
                pyl_error(vm, EXC_TYPE, "0-dim memory has no length");
            return (uint64_t)mv_shape(m)[0];
        }
        case T_PLUGIN: { // v5：len 钩子；无钩子 → 落尾部 TypeError
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (hk && PYL_OBJ_HAS(hk, len) && hk->len) {
                int err = 0;
                int64_t n = pyl_ext_hook_len(vm, po, &err);
                if (!err) {
                    if (n < 0)
                        pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
                    return (uint64_t)n;
                }
            }
            break;
        }
        case T_TYPE: {
            // len(类) 走 type(类).__len__ 同型（EnumMeta.__len__ 计成员数）
            Type *t = (Type *)o;
            if (t->meta && t->meta != t) {
                Value f = type_find_attr(vm, t->meta, pyl_rstr(vm, RID_LEN));
                if (f != VAL_UNDEF) {
                    Value args[1] = {v}; // 传不钉：v 只作实参传出
                    Value r = pyl_call(vm, f, args, 1);
                    int64_t n;
                    if (v_as_int64(vm, r, &n)) {
                        if (n < 0)
                            pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
                        return (uint64_t)n;
                    }
                    if (v_is_bigint(r)) {
                        if (((BigInt *)v_ptr(r))->neg)
                            pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
                        pyl_error(vm, EXC_OVERFLOW, "cannot fit 'int' into an index-sized integer");
                    }
                    pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, r));
                }
            }
            break;
        }
        case T_INSTANCE: {
            Instance *in = (Instance *)o;
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_LEN));
            if (f != VAL_UNDEF) {
                // 传不钉：v 只作为实参传出
                Value r = pyl_call(vm, f, &v, 1);
                int64_t n;
                if (v_as_int64(vm, r, &n)) {
                    if (n < 0)
                        pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
                    return (uint64_t)n;
                }
                if (v_is_bigint(r)) {
                    if (((BigInt *)v_ptr(r))->neg)
                        pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
                    pyl_error(vm, EXC_OVERFLOW, "cannot fit 'int' into an index-sized integer");
                }
                pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, r));
            }
            break;
        }
        default:
            break;
        }
    }
    pyl_error(vm, EXC_TYPE, "object of type '%s' has no len()", pyl_type_name(vm, v));
}

bool pyl_contains(VM &vm, Value item, Value container) {
    PYL_APICHECK_VALUE(vm, item, "pyl_contains.item");
    PYL_APICHECK_VALUE(vm, container, "pyl_contains.container");
    // 集合/字典/同质列表成员快路径：int48/str 键、非 generic 表或 INT48 列表，无分配/无重入 → 免 Root/Handle 包装。
    if (v_is_ptr(container)) {
        GCObject *co = v_ptr(container);
        bool found = false;
        if (co->tt == T_SET) {
            if (dict_try_has_fast(((Set *)co)->items, item, &found))
                return found;
        } else if (co->tt == T_DICT) {
            if (dict_try_has_fast((Dict *)co, item, &found))
                return found;
        } else if (co->tt == T_DEFAULTDICT) {
            if (dict_try_has_fast(((DefaultDict *)co)->d, item, &found))
                return found;
        } else if (co->tt == T_LIST && v_is_int(item) && list_strat((List *)co) == LIST_STRAT_INT48) {
            List *l = (List *)co;
            for (uint32_t i = 0; i < l->size; i++) {
                if (l->items[i] == item)
                    return true;
            }
            return false;
        }
    }
    Root<Value> lp_item(RootLocalTag{}, vm, item), lp_cont(RootLocalTag{}, vm, container);
    if (v_is_ptr(container)) {
        GCObject *o = v_ptr(container);
        switch (o->tt) {
        case T_SHARED: {
            SharedObj *s = (SharedObj *)o;
            if (pyl_shared_kind_is_sync(s->kind))
                pyl_error(vm, EXC_TYPE, "thread_shared.%s block is not a container", ::pyl::ts_kind_name(s->kind));
            if (s->kind == SHARED_KIND_MAP)
                return pyl_thread_shared_map_contains(vm, container, item);
            break;
        }
        case T_DICT: {
            Value out;
            return dict_get(vm, ::pyl::root_arg(vm, (Dict *)o), item, &out);
        }
        case T_DEFAULTDICT: {
            DefaultDict *dd = (DefaultDict *)o;
            Value out;
            return dict_get(vm, ::pyl::root_arg(vm, dd->d), item, &out);
        }
        case T_DEQUE: {
            Root<Value> pc(vm, container), pe(vm, VAL_NONE);
            for (uint32_t i = 0;; i++) {
                Deque *dq = (Deque *)v_ptr(pc.get());
                if (i >= dq->size)
                    break;
                Value e = dq->items[(dq->head + i) & (dq->cap - 1)];
                pe.rebind(e);
                if (pyl_eq(vm, e, item))
                    return true;
            }
            return false;
        }
        case T_SET:
            return set_has(vm, ::pyl::root_arg(vm, (Set *)o), item);
        case T_MAPPINGPROXY: { // 键含：同 T_DICT
            Value out;
            return dict_get(vm, ::pyl::root_arg(vm, ((MappingProxy *)o)->d), item, &out);
        }
        case T_DICTVIEW: {
            // keys: 键含；values/items: 值/对 相等线性扫
            DictView *v = (DictView *)o;
            if (v->kind == 0) {
                Value out;
                return dict_get(vm, ::pyl::root_arg(vm, v->d), item, &out);
            }
            if (v->kind == 1) {
                Root<Value> pe(vm, VAL_NONE);
                for (uint32_t i = 0;; i++) {
                    v = (DictView *)v_ptr(container);
                    if (!v->d->entries || i >= v->d->esize)
                        break;
                    if (v->d->entries[i].k == VAL_UNDEF)
                        continue;
                    Value ev = v->d->entries[i].v;
                    pe.rebind(ev);
                    if (pyl_eq(vm, ev, item))
                        return true;
                }
                return false;
            }
            // items：item 需为 (k, v) 二元组；按键 O(1) 查找后比值（旧版线性扫全表 → O(N)）
            if (!(v_is_ptr(item) && v_ptr(item)->tt == T_TUPLE && ((Tuple *)v_ptr(item))->len == 2))
                return false;
            struct ItemsFindCtx {
                Dict *d = nullptr;
                Value k = VAL_NONE;
                Value out = VAL_NONE;
                bool hit = false;
            } ctx{v->d, ((Tuple *)v_ptr(item))->items[0], VAL_NONE, false};
            Value exc = VAL_NONE;
            int rc = pyl_pcall_native(
                vm,
                [](VM &v2, void *ud) {
                    ItemsFindCtx *c = (ItemsFindCtx *)ud;
                    c->hit = dict_get(v2, ::pyl::root_arg(v2, c->d), c->k, &c->out);
                },
                &ctx, &exc);
            if (rc != 0) {
                if (exc_is(vm, exc, EXC_TYPE))
                    return false;
                pyl_throw(vm, exc);
            }
            if (!ctx.hit)
                return false;
            Root<Value> po(vm, ctx.out);
            Tuple *t = (Tuple *)v_ptr(item);
            return pyl_eq(vm, po.get(), t->items[1]);
        }
        case T_LIST: {
            List *l = (List *)o;
            // int48 列表 + int48 目标：无用户 __eq__/无分配，纯 C 比较（命中/全 int 未命中直接收口）；
            // 遇非 int 元素（bool/float/实例等）立即交回下面的泛型路径，保 Python 相等语义。
            if (v_is_int(item)) {
                const int64_t needle = v_int(item);
                uint32_t i = 0;
                for (; i < l->size; i++) {
                    Value e = l->items[i];
                    if (!v_is_int(e))
                        break;
                    if (v_int(e) == needle)
                        return true;
                }
                if (i >= l->size)
                    return false;
            }
            // pyl_eq 可跑用户 __eq__（可能 clear 本表并触发 GC）：元素先拷出钉住再比较；
            // 容器本身也可能被搬迁，每轮从根槽重取。
            Root<Value> pc(vm, container), pe(vm, VAL_NONE);
            for (uint32_t i = 0;; i++) { // nogc: 每轮只产出布尔（pyl_eq），本轮不产根
                l = (List *)v_ptr(pc.get());
                if (i >= l->size)
                    break;
                Value e = l->items[i];
                pe.rebind(e);
                if (pyl_eq(vm, e, item))
                    return true;
            }
            return false;
        }
        case T_TUPLE: {
            Tuple *tp = (Tuple *)o;
            if (v_is_int(item)) {
                const int64_t needle = v_int(item);
                uint32_t i = 0;
                for (; i < tp->len; i++) {
                    Value e = tp->items[i];
                    if (!v_is_int(e))
                        break;
                    if (v_int(e) == needle)
                        return true;
                }
                if (i >= tp->len)
                    return false;
            }
            Root<Value> pc(vm, container);
            for (uint32_t i = 0;; i++) { // nogc: 同上
                Tuple *t = (Tuple *)v_ptr(pc.get());
                if (i >= t->len)
                    break;
                if (pyl_eq(vm, t->items[i], item))
                    return true;
            }
            return false;
        }
        case T_STR: {
            if (!(v_is_ptr(item) && v_ptr(item)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "'in <string>' requires string as left operand, not %s",
                          pyl_type_name(vm, item));
            Str *hay = (Str *)o, *ne = (Str *)v_ptr(item);
            if (ne->len == 0)
                return true;
            if (ne->len > hay->len)
                return false;
            return strfind::fastsearch(hay->data, (int64_t)hay->len, ne->data, (int64_t)ne->len, INT64_MAX,
                                       strfind::FAST_SEARCH) >= 0;
        }
        case T_BYTES:
        case T_BYTEARRAY: { // bytes 族：int=字节值成员 / bytes 族=子序列
            if (v_is_int_kind(vm, item)) {
                // 范围校验：此前 v_as_int64 的返回值被忽略——item 是BigInt 时 bv 未初始化就被读
                int64_t bv;
                if (!v_as_int64(vm, item, &bv) || bv < 0 || bv > 255)
                    pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
                uint8_t needle = (uint8_t)bv;
                return strfind::find_char((const char *)v_bl_data(container), (int64_t)v_bl_len(container),
                                          (char)needle) >= 0;
            }
            if (!v_is_byteslike(item))
                pyl_error(vm, EXC_TYPE, "'in <bytes>' requires bytes-like object as left operand, not %s",
                          pyl_type_name(vm, item));
            uint32_t hn = v_bl_len(container);
            uint32_t nn = v_bl_len(item);
            if (nn == 0)
                return true;
            if (nn > hn)
                return false;
            return strfind::fastsearch((const char *)v_bl_data(container), (int64_t)hn, (const char *)v_bl_data(item),
                                       (int64_t)nn, INT64_MAX, strfind::FAST_SEARCH) >= 0;
        }
        case T_RANGE: {
            int64_t i;
            if (!v_as_int64(vm, item, &i))
                pyl_error(vm, EXC_TYPE, "'in <range>' requires integer as left operand, not %s",
                          pyl_type_name(vm, item));
            Range *r = (Range *)v_ptr(container); // item 的 __index__ 可搬迁 Range
            if (r->step > 0) {
                if (i < r->start || i >= r->stop)
                    return false;
                return ((__int128)i - (__int128)r->start) % (__int128)r->step == 0;
            }
            if (i > r->start || i <= r->stop)
                return false;
            return ((__int128)r->start - (__int128)i) % (-(__int128)r->step) == 0;
        }
        case T_ARRAY: {
            for (uint32_t i = 0;; i++) {
                Array *a = (Array *)v_ptr(container);
                if (i >= a->size)
                    break;
                if (arr_elem_eq(vm, ::pyl::root_arg<Array>(vm, a), i, item))
                    return true;
            }
            return false;
        }
        case T_TYPE: {
            // CPython (cls, member) 同型；NotImplemented/无钩子回落迭代（经元类 __iter__）
            Type *t = (Type *)o;
            if (t->meta && t->meta != t) {
                Value f = type_find_attr(vm, t->meta, pyl_rstr(vm, RID_CONTAINS));
                if (f != VAL_UNDEF) {
                    Value args[2] = {container, item}; // 传不钉：双侧只作实参传出
                    Value r = pyl_call(vm, f, args, 2);
                    if (!v_is_notimpl(vm, r))
                        return pyl_truthy(vm, r);
                }
            }
            break; // 回落到迭代
        }
        case T_PLUGIN: { // v5：contains 钩子；无钩子回落迭代（同实例语义）
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (hk && PYL_OBJ_HAS(hk, contains) && hk->contains) {
                int err = 0;
                int r = pyl_ext_hook_contains(vm, po, item, &err);
                if (err)
                    pyl_error(vm, EXC_TYPE, "argument of type '%s' is not iterable", pyl_type_name(vm, container));
                return r != 0;
            }
            break; // 回落到迭代
        }
        case T_INSTANCE: {
            Instance *in = (Instance *)o;
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_CONTAINS));
            if (f != VAL_UNDEF) {
                Value args[2] = {container, item};
                // 传不钉：双侧操作数只作为实参传出，调用后不再解引用——无需 pin
                Value r = pyl_call(vm, f, args, 2);
                if (!v_is_notimpl(vm, r))
                    return pyl_truthy(vm, r); // NotImplemented：回落迭代（CPython 同）
            }
            break; // 回退到迭代
        }
        default:
            break;
        }
    }
    // 回退：迭代逐个比较（迭代器与元素跨 pyl_eq/__eq__ 脚本调用，挂根防回收）L3 守卫化（余量迁移轮②）：IterGuard
    // 双根（元素槽逐迭代刷新）
    IterGuard ig(vm, container);
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        if (pyl_eq(vm, out, item))
            return true;
    }
    return false;
}

// ---------------- 迭代协议 ----
Value pyl_getiter(VM &vm, Value v) {
    PYL_APICHECK_VALUE(vm, v, "pyl_getiter");
    // mappingproxy 迭代 = 迭代底层字典的键：迭代器直接持字典（src 是 GC 标记的根，迭代期间字典存活；gen
    // 取字典的，增删失效语义与 dict 一致）
    if (v_is_mappingproxy(v))
        v = mp_unwrap(v);
    if (v_is_ptr(v)) {
        GCObject *o = v_ptr(v);
        switch (o->tt) {
        case T_ITER:
            return v;
        case T_NATITER:
            return v;
        case T_LIST:
        case T_TUPLE:
        case T_DICT:
        case T_STR:
        case T_RANGE:
        case T_BYTES:
        case T_BYTEARRAY: { // bytes 族迭代产 int（0..255，CPython 语义）
            Iter *it = (Iter *)gc_alloc(vm, T_ITER, sizeof(Iter));
            it->src = v;
            it->pos = 0;
            it->gen = (o->tt == T_DICT) ? ((Dict *)o)->gen : 0;
            gc_barrier(vm, (GCObject *)it, it->src); // OLD 迭代器 → 幼年源容器（审计-11 C2）
            return v_ptrv(it);
        }
        case T_ARRAY: {
            Iter *it = (Iter *)gc_alloc(vm, T_ITER, sizeof(Iter));
            it->src = v;
            it->pos = 0;
            it->gen = 0;
            gc_barrier(vm, (GCObject *)it, it->src);
            return v_ptrv(it);
        }
        case T_DEQUE: {
            Iter *it = (Iter *)gc_alloc(vm, T_ITER, sizeof(Iter));
            it->src = v;
            it->pos = 0;
            it->gen = 0;
            gc_barrier(vm, (GCObject *)it, it->src);
            return v_ptrv(it);
        }
        case T_DEFAULTDICT: {
            DefaultDict *dd = (DefaultDict *)o;
            Iter *it = (Iter *)gc_alloc(vm, T_ITER, sizeof(Iter));
            it->src = v_ptrv(dd->d);
            it->pos = 0;
            it->gen = dd->d->gen;
            gc_barrier(vm, (GCObject *)it, it->src);
            return v_ptrv(it);
        }
        case T_SET: { // 直接迭代内部键表：与 dict 迭代失效语义一致（增删即失效）
            Set *s = (Set *)o;
            Iter *it = (Iter *)gc_alloc(vm, T_ITER, sizeof(Iter));
            it->src = v_ptrv(s->items);
            it->pos = 0;
            it->gen = s->items->gen;
            gc_barrier(vm, (GCObject *)it, it->src);
            return v_ptrv(it);
        }
        case T_DICTVIEW: { // 视图迭代：持视图（GC 经视图标记源字典）
            DictView *v = (DictView *)o;
            Iter *it = (Iter *)gc_alloc(vm, T_ITER, sizeof(Iter));
            it->src = v_ptrv(v);
            it->pos = 0;
            it->gen = v->d->gen;
            gc_barrier(vm, (GCObject *)it, it->src);
            return v_ptrv(it);
        }
        case T_FILE: // 文件即自身迭代器（耗尽语义同 Python）
        case T_STRINGIO:
        case T_BYTESIO:
        case T_COROUTINE:
            return v; // 生成器即迭代器
        case T_MEMVIEW: { // 视图迭代（本次轮）：released/0 维/ND/不支持格式 → iter 时报
            MemView *m = (MemView *)v_ptr(v);
            mv_check_live(vm, m);
            if (m->ndim == 0)
                pyl_error(vm, EXC_TYPE, "invalid indexing of 0-dim memory");
            if (m->ndim > 1)
                pyl_error(vm, EXC_NOT_IMPL, "multi-dimensional sub-views are not implemented");
            if (!mv_itemsize_of(m->fmt))
                pyl_error(vm, EXC_NOT_IMPL, "memoryview: unsupported format %c", (char)m->fmt);
            Iter *it = (Iter *)gc_alloc(vm, T_ITER, sizeof(Iter));
            it->src = v; // 持视图值（GC 经 Iter 标记视图 → 视图标记基对象）
            it->pos = 0;
            it->gen = 0;
            gc_barrier(vm, (GCObject *)it, it->src); // OLD 迭代器 → 幼年视图
            return v_ptrv(it);
        }
        case T_INSTANCE: {
            Instance *in = (Instance *)o;
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_ITER));
            if (f != VAL_UNDEF) {
                // 传不钉：v 只作为实参传出，调用后只看返回值 r——无需 pin（v 仅存调用方 C
                // 局部的宿主直调面同样成立；容器支线零开销）
                Value r = pyl_call(vm, f, &v, 1);
                if (v_is_ptr(r)) {
                    uint8_t rt = v_ptr(r)->tt;
                    // 与 T_TYPE 分支统一迭代器判定（M19）：natiter/file/memview 均合法；
                    // T_INSTANCE/T_MEMVIEW 的 __next__ 校验交给 pyl_iternext。
                    if (rt == T_ITER || rt == T_NATITER || rt == T_COROUTINE || rt == T_FILE ||
                        rt == T_INSTANCE || rt == T_MEMVIEW)
                        return r;
                }
                pyl_error(vm, EXC_TYPE, "__iter__ returned non-iterator of type '%s'", pyl_type_name(vm, r));
            }
            // 无 __iter__ 但有 __next__：自身即迭代器（宽松处理）
            Value n = type_find_attr(vm, in->type, pyl_rstr(vm, RID_NEXT));
            if (n != VAL_UNDEF)
                return v;
            break;
        }
        case T_PLUGIN: { // v5：iter 钩子——1/*out 为迭代器值（PYL_UNDEF → 自身即迭代器）；0 → 自身
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (!hk || !PYL_OBJ_HAS(hk, iter) || !hk->iter)
                break; // → 不可迭代
            Value itv = VAL_UNDEF;
            int rc = pyl_ext_hook_iter(vm, po, &itv);
            if (rc == 0 || itv == VAL_UNDEF)
                return v;
            return itv;
        }
        case T_TYPE: {
            // iter(类) 走 type(类).__iter__ 同型
            Type *t = (Type *)o;
            if (t->meta && t->meta != t) {
                Value f = type_find_attr(vm, t->meta, pyl_rstr(vm, RID_ITER));
                if (f != VAL_UNDEF) {
                    Value args[1] = {v};
                    Value r = pyl_call(vm, f, args, 1); // 传不钉：v 只作实参传出
                    bool ok = false;
                    if (v_is_ptr(r)) {
                        uint8_t rt = v_ptr(r)->tt;
                        if (rt == T_ITER || rt == T_NATITER || rt == T_COROUTINE || rt == T_FILE ||
                            rt == T_INSTANCE || rt == T_MEMVIEW)
                            ok = true;
                    }
                    if (ok)
                        return r;
                    pyl_error(vm, EXC_TYPE, "__iter__ returned non-iterator of type '%s'", pyl_type_name(vm, r));
                }
            }
            pyl_error(vm, EXC_TYPE, "'%s' object is not iterable", pyl_type_name(vm, v));
        }
        default:
            break;
        }
    }
    pyl_error(vm, EXC_TYPE, "'%s' object is not iterable", pyl_type_name(vm, v));
}

// 内建迭代器前进（list/tuple/str/dict/range）
static bool iter_builtin_next(VM &vm, Iter *it, Value *out) {
    if (!v_is_ptr(it->src))
        return false;
    GCObject *o = v_ptr(it->src);
    switch (o->tt) {
    case T_LIST: {
        List *l = (List *)o;
        if (it->pos >= (int64_t)l->size)
            return false;
        *out = l->items[it->pos++];
        return true;
    }
    case T_TUPLE: {
        Tuple *t = (Tuple *)o;
        if (it->pos >= (int64_t)t->len)
            return false;
        *out = t->items[it->pos++];
        return true;
    }
    case T_STR: {
        Str *s = (Str *)o;
        if (it->pos >= (int64_t)s->len)
            return false;
        const char *p = s->data + it->pos;
        if (s->h.marked & GC_ASCII) { // ASCII 码点 == 字节：直接常驻单例
            unsigned char c = (unsigned char)*p;
            Str *cs = vm.small_char_strs[c];
            if (!cs)
                cs = pyl_str_new_single(vm, p, 1);
            *out = v_ptrv(cs);
            it->pos++;
            return true;
        }
        const char *e = s->data + s->len;
        uint32_t adv;
        utf8_decode(p, e, &adv);
        *out = v_ptrv(pyl_str_new_single(vm, p, adv));
        it->pos += adv;
        return true;
    }
    case T_BYTES:
    case T_BYTEARRAY: { // 逐字节产 int
        uint32_t n = v_bl_len(it->src);
        if (it->pos >= (int64_t)n)
            return false;
        *out = pyl_int(vm, v_bl_data(it->src)[it->pos++]);
        return true;
    }
    case T_MEMVIEW: { // 视图逐元素（按 fmt 解包；release 后下一轮 ValueError——CPython 同）
        MemView *m = (MemView *)v_ptr(it->src);
        mv_check_live(vm, m);
        if (it->pos >= (int64_t)m->len)
            return false;
        if (m->ndim == 1 && (m->contig & 1) && m->fmt == 'B' && m->itemsize == 1) {
            *out = v_int48(m->data[it->pos++]);
            return true;
        }
        *out = mv_unpack_one(vm, mv_elem1(m, it->pos), m->fmt, m->itemsize);
        it->pos++;
        return true;
    }
    case T_DICT: {
        Dict *d = (Dict *)o;
        if (d->gen != it->gen)
            pyl_error(vm, EXC_RUNTIME, "dictionary changed size during iteration");
        while (it->pos < (int64_t)d->esize) {
            Entry &e = d->entries[it->pos++];
            if (e.k != VAL_UNDEF) {
                *out = e.k;
                return true;
            }
        }
        return false;
    }
    case T_DICTVIEW: { // 视图迭代（keys/values/items）；src 即视图对象
        DictView *v = (DictView *)v_ptr(it->src);
        Dict *d = v->d;
        if (d->gen != it->gen)
            pyl_error(vm, EXC_RUNTIME, "dictionary changed size during iteration");
        while (it->pos < (int64_t)d->esize) {
            Entry e = d->entries[it->pos++];
            if (e.k == VAL_UNDEF)
                continue;
            if (v->kind == 0) {
                *out = e.k;
            } else if (v->kind == 1) {
                *out = e.v;
            } else {
                Tuple *t = pyl_new_tuple_n(vm, 2);
                t->items[0] = e.k;
                t->items[1] = e.v;
                t->len = 2;
                if (gc_fill_barrier_needed(vm, (GCObject *)t)) {
                    gc_barrier_chunk(vm, (GCObject *)t, 0, e.k);
                    gc_barrier_chunk(vm, (GCObject *)t, 0, e.v);
                }
                *out = v_ptrv(t);
            }
            return true;
        }
        return false;
    }
    case T_RANGE: {
        Range *r = (Range *)o;
        uint64_t cnt = range_count(r);
        if ((uint64_t)it->pos >= cnt)
            return false;
        // pos*step 的中间积可越 int64（元素本身仍在 [start, stop) 内）——同 pyl_getitem 的 T_RANGE 走 __int128
        *out = pyl_int(vm, (int64_t)((__int128)r->start + (__int128)it->pos * (__int128)r->step));
        it->pos += 1;
        return true;
    }
    case T_ARRAY: {
        Array *a = (Array *)o;
        if (it->pos >= (int64_t)a->size)
            return false;
        *out = arr_get_elem(vm, a, (uint32_t)it->pos);
        it->pos += 1;
        return true;
    }
    case T_DEQUE: {
        Deque *dq = (Deque *)o;
        if (!dq->items || it->pos >= (int64_t)dq->size)
            return false;
        *out = dq->items[(dq->head + (uint32_t)it->pos) & (dq->cap - 1)];
        it->pos++;
        return true;
    }
    default:
        return false;
    }
}

bool pyl_iter_fast_builtin(Value iter) {
    if (!v_is_ptr(iter) || v_ptr(iter)->tt != T_ITER)
        return false;
    Iter *it = (Iter *)v_ptr(iter);
    if (!v_is_ptr(it->src))
        return false;
    switch (v_ptr(it->src)->tt) {
    case T_LIST:
    case T_TUPLE:
    case T_STR:
    case T_BYTES:
    case T_BYTEARRAY:
    case T_RANGE:
        return true;
    default:
        return false;
    }
}
int pyl_iter_fast_step(VM &vm, Value iter, Value *out) {
    Iter *it = (Iter *)v_ptr(iter);
    return iter_builtin_next(vm, it, out) ? 1 : 0;
}

enum class IterNextStatus : uint8_t { Got, Exhausted, Error };
// 无二次 throw 内核：协程/实例 __next__ 的 Python 异常返回 Error 状态（不在此抛），由公开
// pyl_iternext 边界统一转抛一次；其它分支（原生迭代器/插件钩子等）既有抛出行为原样传播。
static IterNextStatus iternext_status(VM &vm, Value iter, Value *out, Value *exc_out) {
    PYL_APICHECK_VALUE(vm, iter, "pyl_iternext.iter");
    if (!v_is_ptr(iter))
        pyl_error(vm, EXC_TYPE, "'%s' object is not an iterator", pyl_type_name(vm, iter));
    GCObject *o = v_ptr(iter);
    if (o->tt == T_ITER)
        return iter_builtin_next(vm, (Iter *)o, out) ? IterNextStatus::Got : IterNextStatus::Exhausted;
    if (o->tt == T_NATITER) {
        // natiter_next 入口自建 RootScope 钉住 self（本函数返回前不再触碰 iter/本地裸指针）
        return natiter_next(vm, iter, out) ? IterNextStatus::Got : IterNextStatus::Exhausted;
    }
    if (o->tt == T_STRINGIO || o->tt == T_BYTESIO) {
        Value line;
        if (pyl_io_next_line(vm, iter, &line)) {
            *out = line;
            return IterNextStatus::Got;
        }
        return IterNextStatus::Exhausted;
    }
    if (o->tt == T_FILE) {
        Value line = file_readline_value(vm, (File *)o); // 按模式版——binary 产 bytes、enc 解码
        if (line == VAL_UNDEF)
            return IterNextStatus::Exhausted;
        *out = line;
        return IterNextStatus::Got;
    }
    if (o->tt == T_COROUTINE) {
        // 本分支不设 Root<Value>：resume 期间协程即 vm.co——gc_mark_roots 的运行链显式根保活
        Coroutine *co = (Coroutine *)o;
        if (co->status == CO_DEAD)
            return IterNextStatus::Exhausted;
        bool errored = false;
        Value r = pyl_resume(vm, co, VAL_NONE, &errored);
        if (errored) {
            if (exc_is(vm, r, EXC_STOPITER))
                return IterNextStatus::Exhausted; // StopIteration → 耗尽
            *exc_out = r;
            return IterNextStatus::Error;
        }
        if (co->status == CO_DEAD)
            return IterNextStatus::Exhausted; // 正常 return → 耗尽
        *out = r;
        return IterNextStatus::Got;
    }
    if (o->tt == T_PLUGIN) { // v5：next 钩子——1=产出，0=耗尽；错误经 raise_exception 抛出
        PluginObj *po = (PluginObj *)o;
        const pyl_obj_hooks *hk = po->hooks;
        if (!hk || !PYL_OBJ_HAS(hk, next) || !hk->next)
            pyl_error(vm, EXC_TYPE, "'%s' object is not an iterator", pyl_type_name(vm, iter));
        Value outv = VAL_NONE;
        int rc = pyl_ext_hook_next(vm, po, &outv);
        if (rc == 0)
            return IterNextStatus::Exhausted;
        *out = outv;
        return IterNextStatus::Got;
    }
    if (o->tt == T_INSTANCE) {
        Instance *in = (Instance *)o;
        Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_NEXT));
        if (f == VAL_UNDEF)
            pyl_error(vm, EXC_TYPE, "'%s' object is not an iterator", pyl_type_name(vm, iter));
        // 传不钉：iter 只作为实参传给 pyl_pcall（入口先压栈成根），之后不再解引用——iter 仅存调用方 C 局部同样成立
        Value r;
        int rc = pyl_pcall(vm, f, &iter, 1, &r);
        if (rc == 0) {
            *out = r;
            return IterNextStatus::Got;
        }
        if (exc_is(vm, r, EXC_STOPITER))
            return IterNextStatus::Exhausted;
        *exc_out = r;
        return IterNextStatus::Error;
    }
    if (o->tt == T_STR || o->tt == T_LIST || o->tt == T_TUPLE || o->tt == T_DICT || o->tt == T_RANGE) {
        // 可迭代对象本身重复迭代：每次从头（宽松；for 循环已由 GETITER 包裹）
        Iter tmp;
        tmp.h.tt = T_ITER;
        tmp.src = iter;
        tmp.pos = 0;
        tmp.gen = (o->tt == T_DICT) ? ((Dict *)o)->gen : 0;
        return iter_builtin_next(vm, &tmp, out) ? IterNextStatus::Got : IterNextStatus::Exhausted;
    }
    pyl_error(vm, EXC_TYPE, "'%s' object is not an iterator", pyl_type_name(vm, iter));
}

bool pyl_iternext(VM &vm, Value iter, Value *out) {
    Value exc = VAL_NONE;
    IterNextStatus st = iternext_status(vm, iter, out, &exc);
    if (st == IterNextStatus::Got)
        return true;
    if (st == IterNextStatus::Exhausted)
        return false;
    pyl_throw(vm, exc); // 边界仅一次 throw
}

bool exc_is(VM &vm, Value exc, ExcKind kind) {
    Type *t = vm.exc_types[kind];
    if (!t || !v_is_ptr(exc) || v_ptr(exc)->tt != T_INSTANCE)
        return false;
    Instance *in = (Instance *)v_ptr(exc);
    for (uint32_t i = 0; i < in->type->nmro; i++)
        if (in->type->mro[i] == t)
            return true;
    return false;
}

// ============ B 轨 dst 重载：算毕经恒稳 ci 写回 ============
// 核心体（__eq__/__ne__/__lt__/__bool__/__len__/__contains__/property/__getitem__/ __iter__/__next__
// 等用户代码重入可搬栈）零改动；重载体单点写回覆盖一切窗口
bool pyl_eq(VM &vm, Value a, Value b, uint32_t dst) {
    bool r = pyl_eq(vm, a, b);
    PYL_WB(vm, dst, r ? VAL_TRUE : VAL_FALSE);
    return r;
}
bool pyl_ne(VM &vm, Value a, Value b, uint32_t dst) {
    bool r = pyl_ne(vm, a, b);
    PYL_WB(vm, dst, r ? VAL_TRUE : VAL_FALSE);
    return r;
}
int pyl_cmp(VM &vm, Value a, Value b, uint32_t dst, uint8_t cmpop) {
    // 集合偏序（CPython set_richcompare）：< / <= / > / >= = 真子集 / 子集 / 真超集 / 超集。
    {
        Value x = payload_for_order(vm, a, true), y = payload_for_order(vm, b, true);
        if (v_is_ptr(x) && v_is_ptr(y) && v_ptr(x)->tt == T_SET && v_ptr(y)->tt == T_SET) {
            Root<Value> lpx(RootLocalTag{}, vm, x), lpy(RootLocalTag{}, vm, y);
            bool sub = pyl_set_subset(vm, x, y), sup = pyl_set_subset(vm, y, x);
            bool t = cmpop == 0 ? sub && !sup : cmpop == 1 ? sub : cmpop == 2 ? sup && !sub : sup;
            PYL_WB(vm, dst, t ? VAL_TRUE : VAL_FALSE);
            return t ? 1 : 0;
        }
    }
    int c = pyl_cmp(vm, a, b, cmpop); // 不可比较抛错时不写（与 OP 旧行为一致：异常直通）
    bool t = cmpop == 0 ? c < 0 : cmpop == 1 ? (c <= 0 && c != 2) : cmpop == 2 ? (c > 0 && c != 2) : (c >= 0 && c != 2);
    PYL_WB(vm, dst, t ? VAL_TRUE : VAL_FALSE);
    return c;
}
bool pyl_contains(VM &vm, Value item, Value container, uint32_t dst) {
    bool r = pyl_contains(vm, item, container);
    PYL_WB(vm, dst, r ? VAL_TRUE : VAL_FALSE);
    return r;
}
bool pyl_truthy(VM &vm, Value v, uint32_t dst, bool invert) {
    bool t = pyl_truthy(vm, v);
    PYL_WB(vm, dst, (t != invert) ? VAL_TRUE : VAL_FALSE);
    return t;
}
uint64_t pyl_len(VM &vm, Value v, uint32_t dst) {
    uint64_t n = pyl_len(vm, v);
    PYL_WB(vm, dst, pyl_len_val(vm, n)); // len 结果物化后写回（超 i64 域的 range 升 bigint）
    return n;
}
Value pyl_getattr(VM &vm, Value obj, Str *name, uint32_t dst) {
    Value r = pyl_getattr(vm, obj, name);
    PYL_WB(vm, dst, r);
    return r;
}
Value pyl_getitem(VM &vm, Value obj, Value key, uint32_t dst) {
    Value r = pyl_getitem(vm, obj, key);
    PYL_WB(vm, dst, r);
    return r;
}
bool pyl_trygetattr(VM &vm, Value obj, Str *name, Value *out, uint32_t dst) {
    bool ok = pyl_trygetattr(vm, obj, name, out);
    PYL_WB(vm, dst, ok ? *out : VAL_NONE); // 全吞语义：缺失写 None（??. 契约）
    return ok;
}
bool pyl_trygetitem(VM &vm, Value obj, Value key, Value *out, uint32_t dst) {
    bool ok = pyl_trygetitem(vm, obj, key, out);
    PYL_WB(vm, dst, ok ? *out : VAL_NONE);
    return ok;
}
Value pyl_getiter(VM &vm, Value v, uint32_t dst) {
    Value r = pyl_getiter(vm, v);
    PYL_WB(vm, dst, r);
    return r;
}
bool pyl_iternext(VM &vm, Value iter, Value *out, uint32_t dst) {
    bool ok = pyl_iternext(vm, iter, out);
    if (ok)
        PYL_WB(vm, dst, *out); // 耗尽不写（OP 沿用 JMP exit 路径）
    return ok;
}


} // namespace pyl

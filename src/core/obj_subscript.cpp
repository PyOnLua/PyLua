// obj_subscript.cpp — 下标读取/赋值/删除协议 (pyl_getitem / pyl_setitem / pyl_delitem)
#include "object_internal.h"

namespace pyl {

Value pyl_getitem(VM &vm, Value obj, Value key) {
    PYL_APICHECK_VALUE(vm, obj, "pyl_getitem.obj");
    PYL_APICHECK_VALUE(vm, key, "pyl_getitem.key");
    {
        Value fast;
        if (exact_getitem_fast(vm, obj, key, &fast))
            return fast;
    }
    int64_t idx;
    if (v_is_ptr(obj)) {
        GCObject *o = v_ptr(obj);
        switch (o->tt) {
        case T_LIST: {
            Root<Value> po(vm, obj);
            List *l = (List *)v_ptr(po.get());
            if (v_as_int64(vm, key, &idx)) {
                l = (List *)v_ptr(po.get()); // __index__ 回调可能搬迁
                if (idx < 0)
                    idx += l->size;
                if (idx < 0 || idx >= (int64_t)l->size)
                    pyl_error(vm, EXC_INDEX, "list index out of range");
                return l->items[idx];
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE)
                return slice_container(vm, po.get(), (Slice *)v_ptr(key));
            pyl_error(vm, EXC_TYPE, "list indices must be integers or slices, not %s", pyl_type_name(vm, key));
        }
        case T_TUPLE: {
            Root<Value> po(vm, obj);
            Tuple *t = (Tuple *)v_ptr(po.get());
            if (v_as_int64(vm, key, &idx)) {
                t = (Tuple *)v_ptr(po.get()); // __index__ 回调可能搬迁
                if (idx < 0)
                    idx += t->len;
                if (idx < 0 || idx >= (int64_t)t->len)
                    pyl_error(vm, EXC_INDEX, "tuple index out of range");
                return t->items[idx];
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE)
                return slice_container(vm, po.get(), (Slice *)v_ptr(key));
            pyl_error(vm, EXC_TYPE, "tuple indices must be integers or slices, not %s", pyl_type_name(vm, key));
        }
        case T_DICT: {
            Root<Value> lpk(RootLocalTag{}, vm, key);
            Value out;
            if (dict_get(vm, ::pyl::root_arg(vm, (Dict *)o), key, &out))
                return out;
            Str *r = pyl_repr(vm, key);
            pyl_error(vm, EXC_KEY, "%s", r->data);
        }
        case T_MAPPINGPROXY: { // 只读视图：下标读转发底层字典（语义同 T_DICT）
            Root<Value> lpk(RootLocalTag{}, vm, key);
            Value out;
            if (dict_get(vm, ::pyl::root_arg(vm, ((MappingProxy *)o)->d), key, &out))
                return out;
            Str *r = pyl_repr(vm, key);
            pyl_error(vm, EXC_KEY, "%s", r->data);
        }
        case T_DEFAULTDICT:
            return pyl_defaultdict_getitem(vm, obj, key);
        case T_DEQUE:
            return pyl_deque_getitem(vm, obj, key);
        case T_STR: {
            if (v_as_int64(vm, key, &idx))
                return str_getitem_index(vm, (Str *)v_ptr(obj), idx);
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE)
                return slice_container(vm, obj, (Slice *)v_ptr(key));
            pyl_error(vm, EXC_TYPE, "string indices must be integers, not %s", pyl_type_name(vm, key));
        }
        case T_RANGE: {
            Range *r = (Range *)o;
            if (v_as_int64(vm, key, &idx)) {
                uint64_t cnt = range_count(r);
                __int128 pos = idx;
                if (pos < 0)
                    pos += (__int128)cnt;
                if (pos < 0 || pos >= (__int128)cnt)
                    pyl_error(vm, EXC_INDEX, "range object index out of range");
                return pyl_int(vm, (int64_t)((__int128)r->start + pos * (__int128)r->step));
            }
            pyl_error(vm, EXC_TYPE, "range indices must be integers, not %s", pyl_type_name(vm, key));
        }
        case T_ARRAY: {
            Array *a = (Array *)o;
            if (v_as_int64(vm, key, &idx)) {
                if (idx < 0)
                    idx += a->size;
                if (idx < 0 || idx >= (int64_t)a->size)
                    pyl_error(vm, EXC_INDEX, "array index out of range");
                return arr_get_elem(vm, a, (uint32_t)idx);
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                int64_t lo, hi, st;
                slice_bounds(vm, (int64_t)a->size, ::pyl::root_arg(vm, (Slice *)v_ptr(key)), &lo, &hi, &st);
                return v_ptrv(arr_slice(vm, a, lo, hi, st));
            }
            pyl_error(vm, EXC_TYPE, "array indices must be integers, not %s", pyl_type_name(vm, key));
        }
        case T_SHARED: {
            SharedObj *s = (SharedObj *)o;
            if (s->kind == SHARED_KIND_MAP)
                return pyl_thread_shared_map_get(vm, obj, key, VAL_NONE, false);
            if (s->kind == SHARED_KIND_QUEUE)
                pyl_error(vm, EXC_TYPE, "thread_shared.Queue block is not subscriptable");
            if (pyl_shared_kind_is_sync(s->kind))
                pyl_error(vm, EXC_TYPE, "thread_shared.%s block is not subscriptable", ::pyl::ts_kind_name(s->kind));
            uint32_t itemsize = 1;
            uint8_t fmt = 'B';
            if (s->kind == SHARED_KIND_ARRAY) {
                itemsize = mv_itemsize_of(s->tc);
                fmt = s->tc;
            }
            if (v_as_int64(vm, key, &idx)) {
                if (idx < 0)
                    idx += s->len;
                if (idx < 0 || idx >= (int64_t)s->len)
                    pyl_error(vm, EXC_INDEX, "shared block index out of range");
                return mv_unpack_one(vm, s->data + (size_t)idx * itemsize, fmt, itemsize);
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                int64_t lo, hi, st;
                slice_bounds(vm, (int64_t)s->len, ::pyl::root_arg(vm, (Slice *)v_ptr(key)), &lo, &hi, &st);
                uint32_t cnt = slice_count(lo, hi, st);
                uint32_t offset = cnt ? (uint32_t)lo : 0;
                return pyl_new_shared_view(vm, obj, offset, cnt, st, 0);
            }
            pyl_error(vm, EXC_TYPE, "Block indices must be integers or slices, not %s", pyl_type_name(vm, key));
        }
        case T_BYTES:
        case T_BYTEARRAY: { // 字节级索引：int → 0..255；slice → 同型
            if (v_as_int64(vm, key, &idx)) {
                uint32_t n = v_bl_len(obj);
                if (idx < 0)
                    idx += (int64_t)n;
                if (idx < 0 || idx >= (int64_t)n)
                    pyl_error(vm, EXC_INDEX, "index out of range");
                return pyl_int(vm, v_bl_data(obj)[idx]);
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE)
                return slice_container(vm, obj, (Slice *)v_ptr(key));
            pyl_error(vm, EXC_TYPE, "%s indices must be integers or slices, not %s", pyl_type_name(vm, obj),
                      pyl_type_name(vm, key));
        }
        case T_MEMVIEW: { // memoryview（本次轮）：CPython memory_item 同型
            MemView *m = mv_of(obj);
            mv_check_live(vm, m);
            if (m->ndim == 0) { // 0 维： → 元素；... → 自身；其余 TypeError
                if (v_is_ptr(key) && v_ptr(key)->tt == T_TUPLE && ((Tuple *)v_ptr(key))->len == 0)
                    return mv_unpack_one(vm, m->data, m->fmt, m->itemsize);
                if (mv_is_ellipsis(vm, key))
                    return obj;
                pyl_error(vm, EXC_TYPE, "invalid indexing of 0-dim memory");
            }
            if (v_as_int64(vm, key, &idx)) {
                if (m->ndim != 1)
                    pyl_error(vm, EXC_NOT_IMPL, "multi-dimensional sub-views are not implemented");
                const uint8_t *p = mv_elem_ptr(vm, m, idx, 0);
                return mv_unpack_one(vm, p, m->fmt, m->itemsize);
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                // dim 0 切片 → 派生视图共享基（offset/stride 调整；ND 只动 dim 0——CPython init_slice 同）
                Slice *sl = (Slice *)v_ptr(key);
                int64_t lo, hi, st;
                slice_bounds(vm, (int64_t)mv_shape(m)[0], ::pyl::root_arg(vm, sl), &lo, &hi, &st);
                int64_t cnt = slice_count(lo, hi, st);
                int64_t shape64[64], strides64[64];
                int64_t rest = 1;
                for (int i = 0; i < m->ndim; i++) {
                    shape64[i] = mv_shape(m)[i];
                    strides64[i] = mv_strides(m)[i];
                    if (i > 0)
                        rest *= mv_shape(m)[i];
                }
                shape64[0] = cnt;
                // L-1：cnt==0（如 memoryview(b'')[::-1] 算出 lo=-1）不得按 lo 偏移——data-1 是越界指针算术 UB
                {
                    int64_t sd = mv_strides(m)[0];
                    __int128 ns = (__int128)sd * (__int128)st;
                    if (ns > INT64_MAX || ns < INT64_MIN)
                        pyl_error(vm, EXC_OVERFLOW, "memoryview slice stride overflow");
                    strides64[0] = (int64_t)ns;
                    const uint8_t *base = m->data;
                    if (cnt != 0) {
                        __int128 off = (__int128)sd * (__int128)lo;
                        if (off > INT64_MAX || off < INT64_MIN)
                            pyl_error(vm, EXC_OVERFLOW, "memoryview slice offset overflow");
                        base += (int64_t)off;
                    }
                    return mv_derive(vm, m, base, (uint32_t)(cnt * rest), m->readonly, shape64, strides64);
                }
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_TUPLE) {
                Tuple *tk = (Tuple *)v_ptr(key);
                bool all_int = true, any_slice = false;
                for (uint32_t i = 0; i < tk->len; i++) {
                    if (v_is_ptr(tk->items[i]) && v_ptr(tk->items[i])->tt == T_SLICE) {
                        any_slice = true;
                        all_int = false;
                    } else if (!v_is_int_kind(vm, tk->items[i])) {
                        all_int = false;
                    }
                }
                if (any_slice)
                    pyl_error(vm, EXC_NOT_IMPL, "multi-dimensional slicing is not implemented");
                if (all_int) {
                    if (tk->len < m->ndim)
                        pyl_error(vm, EXC_NOT_IMPL, "sub-views are not implemented");
                    if (tk->len > m->ndim)
                        pyl_error(vm, EXC_TYPE, "cannot index %d-dimension view with %u-element tuple", (int)m->ndim,
                                  tk->len);
                    const uint8_t *p = m->data;
                    for (uint32_t i = 0; i < tk->len; i++) {
                        int64_t di;
                        if (!v_as_int64(vm, tk->items[i], &di))
                            pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
                        p += mv_dim_offset(vm, m, di, (int)i);
                    }
                    return mv_unpack_one(vm, p, m->fmt, m->itemsize);
                }
                pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
            }
            pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
        }
        case T_PLUGIN: { // v5：插件 getitem 钩子；*err=1 → KeyError（同 dict 文案）
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (!hk || !PYL_OBJ_HAS(hk, getitem) || !hk->getitem)
                pyl_error(vm, EXC_TYPE, "'%s' object is not subscriptable", pyl_type_name(vm, obj));
            Root<Value> lpk(RootLocalTag{}, vm, key);
            int err = 0;
            Value r = pyl_ext_hook_getitem(vm, po, key, &err);
            if (err) {
                Str *kr = pyl_repr(vm, key);
                pyl_error(vm, EXC_KEY, "%s", kr->data);
            }
            return r;
        }
        case T_INSTANCE: {
            Root<Value> po(RootLocalTag{}, vm, obj), pk(RootLocalTag{}, vm, key);
            Instance *in = (Instance *)v_ptr(obj);
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_GETITEM));
            if (f == VAL_UNDEF)
                pyl_error(vm, EXC_TYPE, "'%s' object is not subscriptable", pyl_type_name(vm, obj));
            Value args[2] = {obj, key};
            return pyl_call(vm, f, args, 2);
        }
        case T_TYPE: {
            Root<Value> pk(RootLocalTag{}, vm, key);
            // 元类覆盖了 __getitem__
            {
                Type *mt = ((Type *)o)->meta ? ((Type *)o)->meta : vm.prim_types[PK_TYPE];
                if (mt != vm.prim_types[PK_TYPE]) {
                    Value mf = type_find_attr(vm, mt, pyl_rstr(vm, RID_GETITEM));
                    if (v_is_ptr(mf) && v_ptr(mf)->tt == T_FUNCTION) {
                        Value margs[2] = {obj, key};
                        return pyl_call(vm, mf, margs, 2);
                    }
                }
            }
            // 类下标 C[key]：CPython 的 type.__getitem__ → 查类自身的
            // __class_getitem__（隐式类方法，类体里按普通函数定义、以 cls 为首参）。未定义报 "type 'C' is not
            // subscriptable"（同文案）；内建类型（list[int] 等）的下标在 types 模块落地后由各自的原生 __class_getitem__
            // 接入
            Type *ty = (Type *)o;
            Value f = type_find_attr(vm, ty, pyl_str_c(vm, "__class_getitem__"));
            if (f == VAL_UNDEF)
                pyl_error(vm, EXC_TYPE, "type '%s' is not subscriptable", ty->name ? ty->name->data : "?");
            Value cargs[2] = {obj, key};
            if (v_is_ptr(f) && v_ptr(f)->tt == T_WRAPPER) {
                Wrapper *w = (Wrapper *)v_ptr(f);
                // 建类时普通函数已自动包成 classmethod（CPython 同）；classmethod 显式传 cls，staticmethod 不传
                return pyl_call(vm, w->a, cargs + (w->kind == W_STATICMETHOD ? 1 : 0),
                                w->kind == W_STATICMETHOD ? 1 : 2);
            }
            return pyl_call(vm, f, cargs, 2);
        }
        default:
            pyl_error(vm, EXC_TYPE, "'%s' object is not subscriptable", pyl_type_name(vm, obj));
        }
    }
    pyl_error(vm, EXC_TYPE, "'%s' object is not subscriptable", pyl_type_name(vm, obj));
}

static void arr_assign_slice_impl(VM &vm, Value selfv, Slice *sl, Value val) {
    Root<Value> pa(vm, selfv); // array 可搬：迭代/编码回调里会跑 GC，裸指针每轮重取
    Root<Slice> rsl(vm, sl);
    auto A = [&]() -> Array * { return (Array *)v_ptr(pa.get()); };
    uint8_t isz = arr_itemsize(A());
    if (!(v_is_ptr(val) && v_ptr(val)->tt == T_ARRAY && ((Array *)v_ptr(val))->tc == A()->tc)) {
        // 非 array 源：先物化——迭代器可重入（__iter__/__next__ 清空或改动 a），
        // 边界必须在物化后按当前长度重算，否则 (size - hi) 下溢成巨量 memmove。
        Root<List> src(vm, pyl_new_list(vm));
        IterGuard ig(vm, val);
        Value out;
        while (true) {
            if (!ig.next(&out))
                break;
            list_push(vm, src, out);
        }
        int64_t lo, hi, st;
        slice_bounds(vm, (int64_t)A()->size, ::pyl::root_arg(vm, rsl), &lo, &hi, &st);
        if (st == 1 && hi < lo)
            hi = lo; // 同 list_assign_slice：空正向区间按插入处理
        if (st == 1) {
            int64_t n_old = hi - lo;
            int64_t need = (int64_t)A()->size - n_old + (int64_t)src->size;
            if (need < 0 || need > 0x7FFFFFFF)
                pyl_error(vm, EXC_OVERFLOW, "array size overflow");
            // 导出门禁：变长即拒绝（等长替换可过——与 resize 判定同口径）
            if (A()->exports && need != (int64_t)A()->size)
                pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
            // 先预编码全部元素再扩容/改写 size：若途中 arr_encode_elem 抛 TypeError/OverflowError，
            // Array 保持原状不暴露未初始化堆内存。
            RawBufOwner staged;
            staged.vm = &vm;
            size_t staged_bytes = (size_t)src->size * isz;
            if (staged_bytes > 0) {
                staged.p = (char *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, staged_bytes);
                if (!staged.p)
                    pyl_throw_oom(vm, staged_bytes);
                uint8_t tc = A()->tc;
                for (uint32_t i = 0; i < src->size; i++)
                    arr_encode_elem(vm, tc, (uint8_t *)staged.p + (size_t)i * isz, src->items[i]);
            }
            if (need != (int64_t)A()->size)
                arr_reserve(vm, A(), (uint32_t)need);
            size_t tail_bytes = (size_t)((int64_t)A()->size - hi) * isz;
            if (tail_bytes > 0)
                memmove(A()->data + (size_t)(lo + (int64_t)src->size) * isz, A()->data + (size_t)hi * isz,
                        tail_bytes);
            if (staged_bytes > 0)
                memcpy(A()->data + (size_t)lo * isz, staged.p, staged_bytes);
            A()->size = (uint32_t)need;
            return;
        }
        // 步长切片：等长替换
        int64_t n = (int64_t)slice_count(lo, hi, st);
        if ((int64_t)src->size != n)
            pyl_error(vm, EXC_VALUE, "attempt to assign array of size %d to extended slice of size %d", (int)src->size,
                      (int)n);
        for (int64_t k = 0; k < n; k++) {
            int64_t idx = lo + (int64_t)((__int128)k * (__int128)st);
            arr_set_elem(vm, A(), (uint32_t)idx, src->items[k]);
        }
        return;
    }
    // 同型 array 源：slice_bounds 可触发 __index__ 并导致 moving GC
    Root<Value> psrc(vm, val);
    int64_t lo, hi, st;
    slice_bounds(vm, (int64_t)A()->size, ::pyl::root_arg(vm, rsl), &lo, &hi, &st);
    Array *src = (Array *)v_ptr(psrc.get());
    if (st == 1 && hi < lo)
        hi = lo; // 同 list_assign_slice：空正向区间按插入处理
    if (st == 1) {
        int64_t n_old = hi - lo;
        int64_t need = (int64_t)A()->size - n_old + (int64_t)src->size;
        if (need < 0 || need > 0x7FFFFFFF)
            pyl_error(vm, EXC_OVERFLOW, "array size overflow");
        if (A()->exports && need != (int64_t)A()->size)
            pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
        if (need != (int64_t)A()->size)
            arr_reserve(vm, A(), (uint32_t)need);
        src = (Array *)v_ptr(psrc.get());
        size_t tail_bytes = (size_t)((int64_t)A()->size - hi) * isz;
        if (tail_bytes > 0)
            memmove(A()->data + (size_t)(lo + (int64_t)src->size) * isz, A()->data + (size_t)hi * isz, tail_bytes);
        size_t copy_bytes = (size_t)src->size * isz;
        if (copy_bytes > 0)
            memmove(A()->data + (size_t)lo * isz, src->data, copy_bytes); // memmove：src==a 自赋值重叠安全
        A()->size = (uint32_t)need;
        return;
    }
    // 步长切片：等长替换（src==a 时先物化，否则边写边读会污染尚未读取的源元素）
    int64_t n = (int64_t)slice_count(lo, hi, st);
    if ((int64_t)src->size != n)
        pyl_error(vm, EXC_VALUE, "attempt to assign array of size %d to extended slice of size %d", (int)src->size,
                  (int)n);
    if (src == A()) {
        // 自赋值物化：本作用域无 GC 安全点（arr_get_elem 只装箱数值、list_push 只扩容），无需挂根
        List *tmp = pyl_new_list(vm);
        for (uint32_t i = 0; i < src->size; i++)
            list_push(vm, tmp, arr_get_elem(vm, A(), i));
        for (int64_t k = 0; k < n; k++) {
            int64_t idx = lo + (int64_t)((__int128)k * (__int128)st);
            arr_set_elem(vm, A(), (uint32_t)idx, tmp->items[k]);
        }
        return;
    }
    for (int64_t k = 0; k < n; k++) {
        int64_t idx = lo + (int64_t)((__int128)k * (__int128)st);
        arr_set_elem(vm, A(), (uint32_t)idx, arr_get_elem(vm, src, (uint32_t)k));
    }
}

static void arr_del_slice_impl(VM &vm, Value selfv, Slice *sl) {
    Root<Value> pa(vm, selfv); // array 可搬：slice_bounds 的 __index__ 可搬走接收者
    auto A = [&]() -> Array * { return (Array *)v_ptr(pa.get()); };
    int64_t lo, hi, st;
    slice_bounds(vm, (int64_t)A()->size, ::pyl::root_arg(vm, sl), &lo, &hi, &st);
    if (st == 1 && hi < lo)
        hi = lo; // 空正向区间：无删除（否则 size -= (hi-lo) 反而变大）
    if (A()->exports)
        pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
    uint8_t isz = arr_itemsize(A());
    if (st == 1) {
        size_t tail_bytes = (size_t)((int64_t)A()->size - hi) * isz;
        if (tail_bytes > 0)
            memmove(A()->data + (size_t)lo * isz, A()->data + (size_t)hi * isz, tail_bytes);
        A()->size = (uint32_t)((int64_t)A()->size - (hi - lo));
        return;
    }
    // 步长绝对值取无符号域：st == INT64_MIN 时 -st 是有符号溢出 UB；st > 0 时禁止 st + 1 溢出
    uint64_t ast = (st < 0) ? ((uint64_t)(-(st + 1)) + 1) : (uint64_t)st;
    uint32_t w = 0;
    for (int64_t i = 0; i < (int64_t)A()->size; i++) {
        bool sel =
            (st > 0) ? (i >= lo && i < hi && (i - lo) % st == 0) : (i > hi && i <= lo && (uint64_t)(lo - i) % ast == 0);
        if (!sel) {
            if (w != (uint32_t)i)
                memcpy(A()->data + (size_t)w * isz, A()->data + (size_t)i * isz, isz);
            w++;
        }
    }
    A()->size = w;
}

void pyl_setitem(VM &vm, Value obj, Value key, Value v) {
    PYL_APICHECK_VALUE(vm, obj, "pyl_setitem.obj");
    PYL_APICHECK_VALUE(vm, key, "pyl_setitem.key");
    PYL_APICHECK_VALUE(vm, v, "pyl_setitem.v");
    if (exact_setitem_fast(vm, obj, key, v))
        return;
    if (v_is_mappingproxy(obj))
        pyl_error(vm, EXC_TYPE, "%s", MAPPINGPROXY_RO_MSG); // 只读视图：不解包（解包即变成可写）
    if (v_is_ptr(obj)) {
        GCObject *o = v_ptr(obj);
        int64_t idx;
        if (o->tt == T_LIST) {
            Root<Value> po(vm, obj);
            Root<Value> lpv(RootLocalTag{}, vm, v);
            List *l = (List *)v_ptr(po.get());
            if (v_as_int64(vm, key, &idx)) {
                l = (List *)v_ptr(po.get()); // __index__ 回调可能搬迁
                v = lpv.get();
                if (idx < 0)
                    idx += l->size;
                if (idx < 0 || idx >= (int64_t)l->size)
                    pyl_error(vm, EXC_INDEX, "list assignment index out of range");
                list_observe_val(l, v);
                l->items[idx] = v;
                gc_barrier_chunk(vm, (GCObject *)l, (uint32_t)idx >> 6, v);
                return;
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                list_assign_slice(vm, (List *)v_ptr(po.get()), (Slice *)v_ptr(key), lpv.get());
                return;
            }
            pyl_error(vm, EXC_TYPE, "list indices must be integers, not %s", pyl_type_name(vm, key));
        }
        if (o->tt == T_ARRAY) {
            Root<Value> po(vm, obj);
            Root<Value> lpv(RootLocalTag{}, vm, v);
            auto A = [&]() -> Array * { return (Array *)v_ptr(po.get()); };
            if (v_as_int64(vm, key, &idx)) {
                Array *a = A(); // __index__ 回调可能搬迁
                if (idx < 0)
                    idx += a->size;
                if (idx < 0 || idx >= (int64_t)a->size)
                    pyl_error(vm, EXC_INDEX, "array assignment index out of range");
                arr_set_elem(vm, A(), (uint32_t)idx, lpv.get());
                return;
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                arr_assign_slice_impl(vm, po.get(), (Slice *)v_ptr(key), lpv.get());
                return;
            }
            pyl_error(vm, EXC_TYPE, "array indices must be integers, not %s", pyl_type_name(vm, key));
        }
        if (o->tt == T_SHARED) {
            SharedObj *s = (SharedObj *)o;
            if (s->kind == SHARED_KIND_MAP) {
                pyl_thread_shared_map_set(vm, obj, key, v);
                return;
            }
            if (s->kind == SHARED_KIND_QUEUE)
                pyl_error(vm, EXC_TYPE, "thread_shared.Queue block is not subscriptable");
            if (pyl_shared_kind_is_sync(s->kind))
                pyl_error(vm, EXC_TYPE, "thread_shared.%s block is not subscriptable", ::pyl::ts_kind_name(s->kind));
            Root<Value> lpk(RootLocalTag{}, vm, key), lpv(RootLocalTag{}, vm, v);
            if (v_as_int64(vm, key, &idx)) {
                if (idx < 0)
                    idx += s->len;
                if (idx < 0 || idx >= (int64_t)s->len)
                    pyl_error(vm, EXC_INDEX, "shared block assignment index out of range");
                if (s->kind == SHARED_KIND_BUFFER) {
                    int64_t val;
                    if (!v_as_int64(vm, v, &val))
                        pyl_error(vm, EXC_TYPE, "an integer is required (got %s)", pyl_type_name(vm, v));
                    if (val < 0 || val > 255)
                        pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
                    s->data[idx] = (uint8_t)val;
                    return;
                }
                uint32_t itemsize = mv_itemsize_of(s->tc);
                mv_pack_one(vm, s->data + (size_t)idx * itemsize, s->tc, itemsize, v);
                return;
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE && s->kind == SHARED_KIND_BUFFER) {
                int64_t lo, hi, st;
                slice_bounds(vm, (int64_t)s->len, ::pyl::root_arg(vm, (Slice *)v_ptr(key)), &lo, &hi, &st);
                uint32_t cnt = slice_count(lo, hi, st);
                const uint8_t *rdata = nullptr;
                uint32_t rlen = 0;
                if (!pyl_buffer_view(vm, v, &rdata, &rlen))
                    pyl_error(vm, EXC_TYPE, "a bytes-like object is required, not '%s'", pyl_type_name(vm, v));
                if (rlen != cnt)
                    pyl_error(vm, EXC_VALUE, "shared buffer slice assignment size mismatch");
                if (st == 1)
                    memmove(s->data + lo, rdata, (size_t)cnt);
                else {
                    // 非单位步长时源/目标可重叠（如 buf[::-1] = buf.view()）：先拷快照再写入（M6）
                    std::vector<uint8_t> snap(rdata, rdata + cnt);
                    for (uint32_t i = 0; i < cnt; i++)
                        s->data[lo + (int64_t)i * st] = snap[i];
                }
                return;
            }
            pyl_error(vm, EXC_TYPE, "'%s' object does not support item assignment", pyl_type_name(vm, obj));
        }
        if (o->tt == T_DICT) {
            dict_set(vm, ::pyl::root_arg(vm, (Dict *)o), key, v);
            return;
        }
        if (o->tt == T_DEFAULTDICT) {
            DefaultDict *dd = (DefaultDict *)o;
            dict_set(vm, ::pyl::root_arg(vm, dd->d), key, v);
            return;
        }
        if (o->tt == T_DEQUE) {
            pyl_deque_setitem(vm, obj, key, v);
            return;
        }
        if (o->tt == T_BYTEARRAY) {
            Root<Value> po(vm, obj);
            Root<Value> lpv(RootLocalTag{}, vm, v);
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                bytearray_assign_slice(vm, po.get(), ::pyl::root_arg(vm, (Slice *)v_ptr(key)), lpv.get());
                return;
            }
            int64_t idx, val; // int 下标写：值须 0..255（CPython 语义）
            if (v_as_int64(vm, key, &idx) && v_as_int64(vm, lpv.get(), &val)) {
                ByteArray *bn = (ByteArray *)v_ptr(po.get()); // 两次 __index__ 都可能搬迁
                if (idx < 0)
                    idx += bn->size;
                if (idx < 0 || idx >= (int64_t)bn->size)
                    pyl_error(vm, EXC_INDEX, "bytearray index out of range");
                if (val < 0 || val > 255)
                    pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
                bn->data[idx] = (uint8_t)val;
                return;
            }
            pyl_error(vm, EXC_TYPE, "'%s' object does not support item assignment", pyl_type_name(vm, obj));
        }
        if (o->tt == T_MEMVIEW) {                   // memoryview（本次轮）：CPython memory_ass_sub 同型（检查顺序同）
            Root<Value> lpv(RootLocalTag{}, vm, v); // 值/键的 __index__ 可重入并搬迁被写值
            MemView *m = (MemView *)o;
            mv_check_live(vm, m);
            if (m->readonly) // 先于值检查（CPython 同序）
                pyl_error(vm, EXC_TYPE, "cannot modify read-only memory");
            if (m->ndim == 0) { // 0 维：... 或 → 写单元素
                if (mv_is_ellipsis(vm, key) ||
                    (v_is_ptr(key) && v_ptr(key)->tt == T_TUPLE && ((Tuple *)v_ptr(key))->len == 0)) {
                    mv_setitem_pack(vm, obj, 0, v);
                    return;
                }
                pyl_error(vm, EXC_TYPE, "invalid indexing of 0-dim memory");
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_TUPLE) {
                Tuple *tk = (Tuple *)v_ptr(key);
                bool all_int = true, any_slice = false;
                for (uint32_t i = 0; i < tk->len; i++) {
                    if (v_is_ptr(tk->items[i]) && v_ptr(tk->items[i])->tt == T_SLICE) {
                        any_slice = true;
                        all_int = false;
                    } else if (!v_is_int_kind(vm, tk->items[i])) {
                        all_int = false;
                    }
                }
                if (any_slice)
                    pyl_error(vm, EXC_NOT_IMPL, "memoryview slice assignments are currently restricted to ndim = 1");
                if (all_int) {
                    if (tk->len < m->ndim)
                        pyl_error(vm, EXC_NOT_IMPL, "sub-views are not implemented");
                    if (tk->len > m->ndim)
                        pyl_error(vm, EXC_TYPE, "cannot index %d-dimension view with %u-element tuple", (int)m->ndim,
                                  tk->len);
                    Root<Value> lpm(RootLocalTag{}, vm, obj), lpk(RootLocalTag{}, vm, key);
                    ptrdiff_t off = 0;
                    for (uint32_t i = 0; i < ((Tuple *)v_ptr(key))->len; i++) {
                        int64_t di;
                        if (!v_as_int64(vm, ((Tuple *)v_ptr(key))->items[i], &di))
                            pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
                        off += mv_dim_offset(vm, (MemView *)v_ptr(obj), di, (int)i);
                    }
                    mv_setitem_pack(vm, obj, off, v);
                    return;
                }
                pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
            }
            {
                Root<Value> lpm(RootLocalTag{}, vm, obj); // key 的 __index__ 可搬迁视图
                if (v_as_int64(vm, key, &idx)) {
                    m = (MemView *)v_ptr(obj);
                    mv_check_live(vm, m);
                    if (m->ndim != 1)
                        pyl_error(vm, EXC_NOT_IMPL, "sub-views are not implemented");
                    uint8_t *p = (uint8_t *)mv_elem_ptr(vm, m, idx, 0);
                    mv_setitem_pack(vm, obj, p - m->data, v);
                    return;
                }
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE && m->ndim == 1) {
                // 1 维切片赋值：rvalue 须 buffer 且结构等价（格式/itemsize/ndim/shape[0]）
                Root<Value> lpm(RootLocalTag{}, vm, obj); // slice 分量 __index__ 可搬迁视图
                Slice *sl = (Slice *)v_ptr(key);
                int64_t lo, hi, st;
                slice_bounds(vm, (int64_t)mv_shape(m)[0], ::pyl::root_arg(vm, sl), &lo, &hi, &st);
                m = (MemView *)v_ptr(obj); // slice_bounds 内可搬迁
                mv_check_live(vm, m);
                int64_t cnt = slice_count(lo, hi, st);
                const uint8_t *rdata = nullptr; // R12
                uint32_t rlen;
                int64_t rstride = 1;
                if (v_is_memview(v)) {
                    MemView *rm = mv_of(v);
                    mv_check_live(vm, rm);
                    if (!(rm->contig & 1))
                        pyl_error(vm, EXC_BUFFER, "memoryview: underlying buffer is not C-contiguous");
                    if (rm->fmt != m->fmt || rm->itemsize != m->itemsize || rm->ndim != m->ndim ||
                        mv_shape(rm)[0] != cnt)
                        pyl_error(vm, EXC_VALUE, "memoryview assignment: lvalue and rvalue have different structures");
                    if (v_is_ptr(rm->owner) && rm->owner == m->owner) { // 同基：先物化（防自拷覆盖）。
                        // 物化后到拷贝循环之间无收集点（memcpy/报错异常）——无需 pin（R14 核实）
                        uint64_t total = (uint64_t)rm->len * rm->itemsize;
                        if (total > 0xFFFFFFFFull)
                            pyl_error(vm, EXC_OVERFLOW, "memoryview assignment too large");
                        Bytes *tb = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (size_t)total);
                        for (uint32_t i2 = 0; i2 < rm->len; i2++)
                            memcpy(tb->data + (size_t)i2 * rm->itemsize, mv_elem1(rm, (int64_t)i2), rm->itemsize);
                        tb->len = (uint32_t)total;
                        tb->hash = 0;
                        rdata = (const uint8_t *)tb->data;
                        rstride = rm->itemsize; // 物化区按元素紧排：跨步 = itemsize（旧版恒 1 → 多字节型错位读）
                    } else {
                        rdata = rm->data;
                        rstride = mv_strides(rm)[0];
                    }
                    rlen = rm->len;
                } else if (v_is_byteslike(v)) {
                    rlen = v_bl_len(v);
                    rdata = v_bl_data(v);
                    if (m->fmt != 'B' || m->itemsize != 1 || rlen != (uint32_t)cnt)
                        pyl_error(vm, EXC_VALUE, "memoryview assignment: lvalue and rvalue have different structures");
                    if (v == m->owner &&
                        (st != 1 || mv_strides(m)[0] != 1)) { // 同基 bytearray 跨步/倒序赋值：先物化防自拷覆盖
                        Bytes *tb = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + rlen);
                        memcpy(tb->data, rdata, rlen);
                        tb->len = rlen;
                        tb->hash = 0;
                        rdata = (const uint8_t *)tb->data;
                    }
                } else {
                    pyl_error(vm, EXC_TYPE, "a bytes-like object is required, not '%s'", pyl_type_name(vm, v));
                }
                (void)rlen;
                if (st == 1 && m->itemsize == 1 && rstride == 1 && (m->contig & 1) &&
                    mv_strides(m)[0] == 1) { // 双侧连续且正向：整段 memmove（重叠安全）
                    memmove((uint8_t *)m->data + lo, rdata, (size_t)cnt);
                } else {
                    for (int64_t i = 0; i < cnt; i++)
                        memcpy((uint8_t *)m->data + mv_strides(m)[0] * (lo + i * st), rdata + rstride * i, m->itemsize);
                }
                return;
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE && m->ndim != 1)
                pyl_error(vm, EXC_NOT_IMPL, "memoryview slice assignments are currently restricted to ndim = 1");
            pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
        }
        if (o->tt == T_PLUGIN) {
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (hk && PYL_OBJ_HAS(hk, setitem) && hk->setitem) {
                if (pyl_ext_hook_setitem(vm, po, key, v) != 0)
                    pyl_error(vm, EXC_TYPE, "'%s' object does not support item assignment", pyl_type_name(vm, obj));
                return;
            }
        }
        if (o->tt == T_INSTANCE) {
            Root<Value> po(RootLocalTag{}, vm, obj), pk(RootLocalTag{}, vm, key), pv(RootLocalTag{}, vm, v);
            Instance *in = (Instance *)v_ptr(obj);
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_SETITEM));
            if (f == VAL_UNDEF)
                pyl_error(vm, EXC_TYPE, "'%s' object does not support item assignment", pyl_type_name(vm, obj));
            Value args[3] = {obj, key, v};
            pyl_call(vm, f, args, 3);
            return;
        }
    }
    pyl_error(vm, EXC_TYPE, "'%s' object does not support item assignment", pyl_type_name(vm, obj));
}

void pyl_delitem(VM &vm, Value obj, Value key) {
    if (exact_delitem_fast(vm, obj, key))
        return;
    if (v_is_mappingproxy(obj))
        pyl_error(vm, EXC_TYPE, "%s", "'mappingproxy' object does not support item deletion");
    if (v_is_ptr(obj)) {
        GCObject *o = v_ptr(obj);
        if (o->tt == T_LIST) {
            Root<Value> po(vm, obj);
            List *l = (List *)v_ptr(po.get());
            int64_t idx;
            if (v_as_int64(vm, key, &idx)) {
                l = (List *)v_ptr(po.get()); // __index__ 回调可能搬迁
                if (idx < 0)
                    idx += l->size;
                if (idx < 0 || idx >= (int64_t)l->size)
                    pyl_error(vm, EXC_INDEX, "list assignment index out of range");
                memmove(l->items + idx, l->items + idx + 1, (l->size - (uint32_t)idx - 1) * sizeof(Value));
                l->size--;
                gc_barrier_holder(vm, (GCObject *)l); // 尾段移位：全块标脏
                return;
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                list_del_slice(vm, (List *)v_ptr(po.get()), (Slice *)v_ptr(key));
                return;
            }
            pyl_error(vm, EXC_TYPE, "list indices must be integers, not %s", pyl_type_name(vm, key));
        }
        if (o->tt == T_BYTEARRAY) {
            Root<Value> po(vm, obj); // bytearray 可搬：v_as_int64 可跑 __index__
            ByteArray *b = (ByteArray *)v_ptr(po.get());
            int64_t idx;
            if (v_as_int64(vm, key, &idx)) {
                b = (ByteArray *)v_ptr(po.get()); // __index__ 回调可能搬迁
                if (idx < 0)
                    idx += b->size;
                if (idx < 0 || idx >= (int64_t)b->size)
                    pyl_error(vm, EXC_INDEX, "bytearray index out of range");
                bytearray_check_resize(vm, b); // 本轮：删一字节=变长（导出期禁）
                memmove(b->data + idx, b->data + idx + 1, b->size - (uint32_t)idx - 1);
                b->size--;
                return;
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                bytearray_del_slice(vm, obj, (Slice *)v_ptr(key));
                return;
            }
            pyl_error(vm, EXC_TYPE, "bytearray indices must be integers, not %s", pyl_type_name(vm, key));
        }
        if (o->tt == T_ARRAY) {
            Root<Value> po(vm, obj); // array 可搬：v_as_int64 可跑 __index__
            auto A = [&]() -> Array * { return (Array *)v_ptr(po.get()); };
            int64_t idx;
            if (v_as_int64(vm, key, &idx)) {
                Array *a = A();
                if (idx < 0)
                    idx += a->size;
                if (idx < 0 || idx >= (int64_t)a->size)
                    pyl_error(vm, EXC_INDEX, "array index out of range");
                if (a->exports)
                    pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
                uint8_t isz = arr_itemsize(a);
                memmove(a->data + (size_t)idx * isz, a->data + (size_t)(idx + 1) * isz,
                        (size_t)((int64_t)a->size - idx - 1) * isz);
                a->size--;
                return;
            }
            if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
                arr_del_slice_impl(vm, obj, (Slice *)v_ptr(key));
                return;
            }
            pyl_error(vm, EXC_TYPE, "array indices must be integers, not %s", pyl_type_name(vm, key));
        }
        if (o->tt == T_SHARED) {
            SharedObj *s = (SharedObj *)o;
            if (s->kind == SHARED_KIND_MAP) {
                if (!pyl_thread_shared_map_del(vm, obj, key)) {
                    Str *r = pyl_repr(vm, key);
                    pyl_error(vm, EXC_KEY, "%s", r->data);
                }
                return;
            }
            pyl_error(vm, EXC_TYPE, "cannot delete from a non-map Block");
        }
        if (o->tt == T_MEMVIEW) // 视图不可删元素（CPython memory_ass_sub 同款文案）
            pyl_error(vm, EXC_TYPE, "cannot delete memory");
        if (o->tt == T_DICT) {
            Root<Value> lpk(RootLocalTag{}, vm, key);
            if (dict_del(vm, ::pyl::root_arg(vm, (Dict *)o), key))
                return;
            Str *r = pyl_repr(vm, key);
            pyl_error(vm, EXC_KEY, "%s", r->data);
        }
        if (o->tt == T_DEFAULTDICT) {
            Root<Value> lpk(RootLocalTag{}, vm, key);
            DefaultDict *dd = (DefaultDict *)o;
            if (dict_del(vm, ::pyl::root_arg(vm, dd->d), key))
                return;
            Str *r = pyl_repr(vm, key);
            pyl_error(vm, EXC_KEY, "%s", r->data);
        }
        if (o->tt == T_DEQUE) {
            pyl_deque_delitem(vm, obj, key);
            return;
        }
        if (o->tt == T_PLUGIN) {
            Root<Value> lpk(RootLocalTag{}, vm, key);
            PluginObj *po = (PluginObj *)o;
            const pyl_obj_hooks *hk = po->hooks;
            if (hk && PYL_OBJ_HAS(hk, delitem) && hk->delitem) {
                if (pyl_ext_hook_delitem(vm, po, lpk.get()) != 0) {
                    Str *r = pyl_repr(vm, lpk.get());
                    pyl_error(vm, EXC_KEY, "%s", r->data);
                }
                return;
            }
        }
        if (o->tt == T_INSTANCE) {
            Root<Value> po(RootLocalTag{}, vm, obj), pk(RootLocalTag{}, vm, key);
            Instance *in = (Instance *)v_ptr(obj);
            Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_DELITEM));
            if (f != VAL_UNDEF) {
                Value args[2] = {obj, key};
                pyl_call(vm, f, args, 2);
                return;
            }
        }
    }
    pyl_error(vm, EXC_TYPE, "'%s' object doesn't support item deletion", pyl_type_name(vm, obj));
}

// ---------------- truthy / len / contains ----

} // namespace pyl

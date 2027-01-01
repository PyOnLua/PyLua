// vm_prim_ctor.cpp — 内置原生类型构造器（bytes/bytearray/memoryview/list/dict/set/str/int 等）
#include "vm_internal.h"

namespace pyl {

static Value bytes_ctor(VM &vm, bool mut, uint32_t args_base, Value a0, int nargs) {
    if (nargs == 0)
        return mut ? v_ptrv(pyl_new_bytearray(vm, nullptr, 0)) : v_ptrv(pyl_new_bytes(vm, "", 0));
    if (v_is_ptr(a0) && v_ptr(a0)->tt == T_STR) {
        Str *s = (Str *)v_ptr(a0);
        if (nargs >= 2) { // bytes('中', 'gbk'[, 'strict'])
            Value ve = vm.co->vs.slots[args_base + 1];
            if (!(v_is_ptr(ve) && v_ptr(ve)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "bytes() encoding must be str");
            Str *errs = nullptr;
            if (nargs >= 3) {
                Value vr = vm.co->vs.slots[args_base + 2];
                if (!(v_is_ptr(vr) && v_ptr(vr)->tt == T_STR))
                    pyl_error(vm, EXC_TYPE, "bytes() errors must be str");
                errs = (Str *)v_ptr(vr);
            }
            Bytes *b = pyl_codec_encode(vm, s, (Str *)v_ptr(ve), errs);
            if (mut)
                return v_ptrv(pyl_new_bytearray(vm, b->data, b->len));
            return v_ptrv(b);
        }
        return mut ? v_ptrv(pyl_new_bytearray(vm, s->data, s->len)) : v_ptrv(pyl_new_bytes(vm, s->data, s->len));
    }
    if (v_is_memview(a0)) {
        // memoryview 轮：bytes/bytearray 对视图跨步也收——C 序拉平拷贝
        MemView *mv = (MemView *)v_ptr(a0);
        if (mv_is_released(mv))
            pyl_error(vm, EXC_VALUE, "operation forbidden on released memoryview object");
        uint64_t total = (uint64_t)mv->len * mv->itemsize;
        if (total > 0x7FFFFFFFull)
            pyl_error(vm, EXC_OVERFLOW, "memoryview: byte length overflow");
        uint32_t n = (uint32_t)total;
        if (mv->contig & 1) {
            if (mut)
                return v_ptrv(pyl_new_bytearray(vm, mv->data, n));
            return v_ptrv(pyl_new_bytes(vm, mv->data, n));
        }
        ByteArray *tmp = pyl_new_bytearray(vm, nullptr, 0);
        bytearray_reserve(vm, tmp, n ? n : 1);
        for (uint32_t i = 0; i < mv->len; i++)
            memcpy(tmp->data + (size_t)i * mv->itemsize, mv_flat_addr(mv, (int64_t)i), mv->itemsize);
        tmp->size = n;
        if (mut)
            return v_ptrv(tmp);
        return v_ptrv(pyl_new_bytes(vm, tmp->data, n));
    }
    {
        const uint8_t *d = nullptr; // R12
        uint32_t n;
        if (pyl_buffer_view(vm, a0, &d, &n))
            return mut ? v_ptrv(pyl_new_bytearray(vm, d, n)) : v_ptrv(pyl_new_bytes(vm, d, n));
    }
    int64_t n;
    if (v_as_int64(vm, a0, &n)) {
        if (n < 0)
            pyl_error(vm, EXC_VALUE, "negative count");
        if (n > 0x3FFFFFFF)
            pyl_error(vm, EXC_OVERFLOW, "bytes too large");
        if (mut) {
            ByteArray *b = pyl_new_bytearray(vm, nullptr, 0);
            bytearray_reserve(vm, b, (uint32_t)(n ? n : 1));
            if (n)
                memset(b->data, 0, (size_t)n);
            b->size = (uint32_t)n;
            return v_ptrv(b);
        }
        Bytes *b = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (size_t)n);
        if (n)
            memset(b->data, 0, (size_t)n);
        b->len = (uint32_t)n;
        b->hash = 0;
        return v_ptrv(b);
    }
    if (v_is_ptr(a0) && (v_ptr(a0)->tt == T_LIST || v_ptr(a0)->tt == T_TUPLE)) {
        // list/tuple 直写快路径：元素转换全走 v_as_int64（无用户代码），免 T_ITER + 逐字节 push + 末尾拷贝
        GCObject *seq = v_ptr(a0);
        uint32_t n = seq->tt == T_LIST ? ((List *)seq)->size : ((Tuple *)seq)->len;
        if (n <= 0x3FFFFFFFu) {
            auto at = [&](uint32_t i) -> Value {
                GCObject *o = v_ptr(a0);
                return o->tt == T_LIST ? ((List *)o)->items[i] : ((Tuple *)o)->items[i];
            };
            if (mut) {
                ByteArray *b = pyl_new_bytearray(vm, nullptr, 0);
                if (n)
                    bytearray_reserve(vm, b, n);
                for (uint32_t i = 0; i < n; i++) {
                    int64_t bv;
                    if (!v_as_int64(vm, at(i), &bv) || bv < 0 || bv > 255)
                        pyl_error(vm, EXC_VALUE, "bytes must be in range(0, 256)");
                    b->data[i] = (uint8_t)bv;
                }
                b->size = n;
                return v_ptrv(b);
            }
            Bytes *out = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + n);
            out->hash = 0;
            for (uint32_t i = 0; i < n; i++) {
                int64_t bv;
                if (!v_as_int64(vm, at(i), &bv) || bv < 0 || bv > 255)
                    pyl_error(vm, EXC_VALUE, "bytes must be in range(0, 256)");
                out->data[i] = (char)bv;
            }
            out->len = n;
            return v_ptrv(out);
        }
    }
    // 迭代组装：先入 bytearray（跨迭代挂根），immutable 收尾一次转 Bytes
    Root<Value> pb(vm, v_ptrv(pyl_new_bytearray(vm, nullptr, 0))); // 跨迭代（iternext 可重入）保活
    {
        IterGuard ig(vm, a0);
        Value out;
        while (true) {
            if (!ig.next(&out))
                break;
            int64_t bv;
            if (!v_as_int64(vm, out, &bv) || bv < 0 || bv > 255)
                pyl_error(vm, EXC_VALUE, "bytes must be in range(0, 256)");
            // bytearray 可搬：取元素回调里会跑 GC，裸指针每轮从根槽重取
            bytearray_push(vm, (ByteArray *)v_ptr(pb.get()), (uint8_t)bv);
        }
    }
    {
        ByteArray *b = (ByteArray *)v_ptr(pb.get());
        return mut ? pb.get() : v_ptrv(pyl_new_bytes(vm, b->data, b->size));
    }
}

// memoryview(obj)（本次轮）：bytes|bytearray → 1 维 'B' 视图
static Value mv_ctor(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "memoryview() takes at most 1 argument (%d given)", nargs);
    Value a0 = nargs == 1 ? vm.co->vs.slots[args_base] : VAL_UNDEF;
    if (kw && kw->esize) {
        // P1：原遍历界是 ecap——[esize,ecap) 是分配器未清零尾段，垃圾值呈指针形态时 v_is_ptr
        // 通过→野指针读（项目铁律"dict 遍历一律 esize"，全仓唯一违例点）
        for (uint32_t i = 0; i < kw->esize; i++) {
            if (kw->entries[i].k == VAL_UNDEF)
                continue;
            Value k = kw->entries[i].k, kv = kw->entries[i].v;
            if (v_is_ptr(k) && v_ptr(k)->tt == T_STR && str_eq((Str *)v_ptr(k), pyl_str_c(vm, "object"))) {
                if (nargs == 1)
                    pyl_error(vm, EXC_TYPE, "memoryview() got multiple values for argument 'object'");
                a0 = kv;
            } else {
                Str *sn = v_is_ptr(k) && v_ptr(k)->tt == T_STR ? (Str *)v_ptr(k) : nullptr;
                pyl_error(vm, EXC_TYPE, "memoryview() got an unexpected keyword argument '%.*s'", sn ? (int)sn->len : 1,
                          sn ? sn->data : "?");
            }
        }
    }
    if (a0 == VAL_UNDEF)
        pyl_error(vm, EXC_TYPE, "memoryview() missing required argument 'object' (pos 1)");
    if (v_is_memview(a0)) {
        MemView *src = (MemView *)v_ptr(a0);
        if (mv_is_released(src))
            pyl_error(vm, EXC_VALUE, "operation forbidden on released memoryview object");
        // 复用 mv_derive：Queue 槽视图及链上派生视图的 owner 必须指向父视图（而非绕过父
        // released 检查直接共享底层 owner），否则父视图释放后子视图仍可读写已复用槽位。
        return mv_derive(vm, src, src->data, src->len, src->readonly, mv_shape(src), mv_strides(src));
    }
    if (v_is_byteslike(a0) || (v_is_ptr(a0) && (v_ptr(a0)->tt == T_ARRAY || v_ptr(a0)->tt == T_SHARED ||
                                                (v_ptr(a0)->tt == T_PLUGIN && ((PluginObj *)v_ptr(a0))->hooks &&
                                                 PYL_OBJ_HAS(((PluginObj *)v_ptr(a0))->hooks, buffer) &&
                                                 ((PluginObj *)v_ptr(a0))->hooks->buffer))))
        return v_ptrv(pyl_new_memview(vm, a0));
    pyl_error(vm, EXC_TYPE, "memoryview: a bytes-like object is required, not '%s'", pyl_type_name(vm, a0));
}

// ---- list/dict 构造专用快路径（迭代源为定序内建、无用户回调） ----
static inline int dict_ctor_key_kind(Value k) {
    if (v_is_int(k))
        return 1;
    if (v_is_ptr(k) && v_ptr(k)->tt == T_STR)
        return 2;
    return 0;
}
static bool list_fill_range_fast(VM &vm, Value src, Value *out) {
    if (!v_is_ptr(src) || v_ptr(src)->tt != T_RANGE)
        return false;
    Root<Value> ps(vm, src);
    Range *r = (Range *)v_ptr(ps.get());
    uint64_t cnt = range_count(r);
    if (cnt > 0x7FFFFFFFu) // 超大范围交回通用迭代（由分配失败按 OOM 报错）
        return false;
    const int64_t start = r->start, step = r->step;
    List *nl = pyl_new_list_n(vm, (uint32_t)cnt);
    Root<List> pl(vm, nl);
    if (cnt) {
        for (uint32_t i = 0; i < (uint32_t)cnt; i++) {
            int64_t iv = (int64_t)((__int128)start + (__int128)i * (__int128)step);
            Value v = i_fits48(iv) ? v_int48(iv) : pyl_int(vm, iv);
            List *l = (List *)v_ptr(pl.value());
            l->items[i] = v;
            gc_barrier_chunk(vm, (GCObject *)l, i >> 6, v);
        }
        List *l = (List *)v_ptr(pl.value());
        l->size = (uint32_t)cnt;
    }
    *out = pl.value();
    return true;
}
// enumerate / zip(非 strict) 的 list(...) 构造：内层全为 list/tuple 的 T_ITER 时直接填列表+元组。
static bool list_fill_nat_fast(VM &vm, Value src, Value *out) {
    if (!v_is_ptr(src) || v_ptr(src)->tt != T_NATITER)
        return false;
    Root<Value> ps(vm, src);
    NatIter *ni = (NatIter *)v_ptr(ps.get());
    if (ni->kind == 5 && ni->n == 1) {
        Value iv = ni_its(ni)[0];
        if (!v_is_ptr(iv) || v_ptr(iv)->tt != T_ITER)
            return false;
        Iter *it = (Iter *)v_ptr(iv);
        if (!v_is_ptr(it->src))
            return false;
        GCObject *so = v_ptr(it->src);
        if (so->tt != T_LIST && so->tt != T_TUPLE)
            return false;
        uint32_t n = so->tt == T_LIST ? ((List *)so)->size : ((Tuple *)so)->len;
        int64_t pos = it->pos;
        if (pos < 0 || pos > (int64_t)n)
            return false;
        uint64_t rem = (uint64_t)((int64_t)n - pos);
        if (rem > 0x7FFFFFFFu || !i_fits48(ni->aux) ||
            (rem > 0 && (rem - 1 > (uint64_t)(INT64_MAX - ni->aux) || !i_fits48(ni->aux + (int64_t)(rem - 1)))))
            return false;
        List *nl = pyl_new_list_n(vm, (uint32_t)rem);
        Root<List> pl(vm, nl);
        int64_t idx = ni->aux;
        for (uint64_t k = 0; k < rem; k++) {
            Tuple *t = pyl_new_tuple_n(vm, 2);
            ni = (NatIter *)v_ptr(ps.get());
            it = (Iter *)v_ptr(ni_its(ni)[0]);
            so = v_ptr(it->src);
            const Value *items = so->tt == T_LIST ? ((List *)so)->items : ((Tuple *)so)->items;
            t->items[0] = v_int48(idx++);
            t->items[1] = items[pos + (int64_t)k];
            t->len = 2;
            if (gc_fill_barrier_needed(vm, (GCObject *)t)) {
                gc_barrier_chunk(vm, (GCObject *)t, 0, t->items[0]);
                gc_barrier_chunk(vm, (GCObject *)t, 0, t->items[1]);
            }
            List *l = (List *)v_ptr(pl.value());
            l->items[k] = v_ptrv(t);
            gc_barrier_chunk(vm, (GCObject *)l, (uint32_t)k >> 6, l->items[k]);
        }
        ni = (NatIter *)v_ptr(ps.get());
        it = (Iter *)v_ptr(ni_its(ni)[0]);
        it->pos = (int64_t)n;
        ni->aux += (int64_t)rem;
        List *l = (List *)v_ptr(pl.value());
        l->size = (uint32_t)rem;
        *out = pl.value();
        return true;
    }
    if (ni->kind == 3 && ni->strict == 0 && ni->n >= 1 && ni->n <= 8) {
        int32_t n = ni->n;
        // 同一 Iter 对象可能在 zip 实参中重复（如 zip(it, it)）：按对象归并，每次 next 顺序推进。
        Iter *uits[8] = {nullptr};
        int32_t mapj[8];
        int64_t uplen[8], uppos[8];
        uint32_t upcnt[8];
        int32_t firstj[8];
        uint32_t ucnt = 0;
        for (int32_t j = 0; j < n; j++) {
            if (!v_is_ptr(ni_its(ni)[j]))
                return false;
            Value iv = ni_its(ni)[j];
            if (v_ptr(iv)->tt != T_ITER)
                return false;
            Iter *it = (Iter *)v_ptr(iv);
            if (!v_is_ptr(it->src))
                return false;
            GCObject *so = v_ptr(it->src);
            if (so->tt != T_LIST && so->tt != T_TUPLE)
                return false;
            uint32_t len = so->tt == T_LIST ? ((List *)so)->size : ((Tuple *)so)->len;
            if (it->pos < 0 || it->pos > (int64_t)len)
                return false;
            uint32_t u = 0;
            while (u < ucnt && uits[u] != it)
                u++;
            if (u == ucnt) {
                uits[u] = it;
                uplen[u] = (int64_t)len;
                uppos[u] = it->pos;
                upcnt[u] = 0;
                firstj[u] = j;
                ucnt++;
            }
            upcnt[u]++;
            mapj[j] = (int32_t)u;
        }
        uint64_t minrem = UINT64_MAX;
        for (uint32_t u = 0; u < ucnt; u++) {
            uint64_t rem = (uint64_t)(uplen[u] - uppos[u]) / upcnt[u];
            if (rem < minrem)
                minrem = rem;
        }
        if (minrem > 0x7FFFFFFFu)
            return false;
        List *nl = pyl_new_list_n(vm, (uint32_t)minrem);
        Root<List> pl(vm, nl);
        for (uint64_t k = 0; k < minrem; k++) {
            Tuple *t = pyl_new_tuple_n(vm, (uint32_t)n);
            for (int32_t j = 0; j < n; j++) {
                ni = (NatIter *)v_ptr(ps.get());
                Iter *it = (Iter *)v_ptr(ni_its(ni)[j]);
                GCObject *so = v_ptr(it->src);
                const Value *items = so->tt == T_LIST ? ((List *)so)->items : ((Tuple *)so)->items;
                uint32_t u = (uint32_t)mapj[j];
                t->items[j] = items[uppos[u]++];
            }
            t->len = (uint32_t)n;
            if (gc_fill_barrier_needed(vm, (GCObject *)t)) {
                for (int32_t j = 0; j < n; j++)
                    gc_barrier_chunk(vm, (GCObject *)t, 0, t->items[j]);
            }
            List *l = (List *)v_ptr(pl.value());
            l->items[k] = v_ptrv(t);
            gc_barrier_chunk(vm, (GCObject *)l, (uint32_t)k >> 6, l->items[k]);
        }
        for (int32_t j = 0; j < n; j++) {
            uint32_t u = (uint32_t)mapj[j];
            if (uppos[u] >= uplen[u])
                break;
            uppos[u]++;
        }
        ni = (NatIter *)v_ptr(ps.get());
        for (uint32_t u = 0; u < ucnt; u++) {
            Iter *it = (Iter *)v_ptr(ni_its(ni)[firstj[u]]);
            it->pos = uppos[u];
        }
        List *l = (List *)v_ptr(pl.value());
        l->size = (uint32_t)minrem;
        *out = pl.value();
        return true;
    }
    return false;
}
// dict(zip(keys, vals)) 快路径：仅 2 路 zip、非 strict、内层 list/tuple、键同型 int48/str 且空字典。
static bool dict_fill_zip_fast(VM &vm, Value zipv, Handle<Dict> d) {
    if (!v_is_ptr(zipv) || v_ptr(zipv)->tt != T_NATITER)
        return false;
    Root<Value> pz(vm, zipv);
    NatIter *ni = (NatIter *)v_ptr(pz.get());
    if (ni->kind != 3 || ni->strict != 0 || ni->n != 2)
        return false;
    Value iv0 = ni_its(ni)[0], iv1 = ni_its(ni)[1];
    if (!v_is_ptr(iv0) || v_ptr(iv0)->tt != T_ITER || !v_is_ptr(iv1) || v_ptr(iv1)->tt != T_ITER)
        return false;
    Iter *i0 = (Iter *)v_ptr(iv0), *i1 = (Iter *)v_ptr(iv1);
    if (!v_is_ptr(i0->src) || !v_is_ptr(i1->src))
        return false;
    GCObject *s0 = v_ptr(i0->src), *s1 = v_ptr(i1->src);
    if ((s0->tt != T_LIST && s0->tt != T_TUPLE) || (s1->tt != T_LIST && s1->tt != T_TUPLE))
        return false;
    uint32_t n0 = s0->tt == T_LIST ? ((List *)s0)->size : ((Tuple *)s0)->len;
    uint32_t n1 = s1->tt == T_LIST ? ((List *)s1)->size : ((Tuple *)s1)->len;
    if (i0->pos < 0 || i1->pos < 0 || i0->pos > (int64_t)n0 || i1->pos > (int64_t)n1)
        return false;
    const bool same_it = (i0 == i1);
    uint64_t r0 = (uint64_t)((int64_t)n0 - i0->pos), r1 = (uint64_t)((int64_t)n1 - i1->pos);
    uint64_t pairs = same_it ? r0 / 2u : (r0 < r1 ? r0 : r1);
    if (pairs > 0x7FFFFFFFu)
        return false;
    Dict *dp0 = (Dict *)v_ptr(d.value());
    if (dp0->generic || dp0->esize != 0 || dp0->elive != 0 || dp0->dead != 0)
        return false;
    const int64_t pos0 = i0->pos, pos1 = i1->pos;
    const Value *kitems = s0->tt == T_LIST ? ((List *)s0)->items : ((Tuple *)s0)->items;
    int kind = 0;
    for (uint64_t k = 0; k < pairs; k++) {
        int kk = dict_ctor_key_kind(kitems[pos0 + (int64_t)(same_it ? k * 2u : k)]);
        if (!kk || (kind && kk != kind))
            return false;
        kind = kk;
    }
    auto advance_zip_iters = [&]() {
        ni = (NatIter *)v_ptr(pz.get());
        i0 = (Iter *)v_ptr(ni_its(ni)[0]);
        i1 = (Iter *)v_ptr(ni_its(ni)[1]);
        if (same_it) {
            int64_t np = pos0 + (int64_t)(pairs * 2u);
            if (np < (int64_t)n0)
                np++; // 终止轮：第 1 路拉取成功、第 2 路耗尽
            i0->pos = np;
        } else {
            int64_t np0 = pos0 + (int64_t)pairs;
            int64_t np1 = pos1 + (int64_t)pairs;
            if (np0 < (int64_t)n0)
                np0++; // 终止轮：第 0 路拉取成功、第 1 路耗尽
            i0->pos = np0;
            i1->pos = np1;
        }
    };
    if (!kind) {
        advance_zip_iters();
        return true;
    }
    dict_reserve(vm, d, (uint32_t)pairs);
    Dict *dp = (Dict *)v_ptr(d.value());
    if (dp->ecap == 0 || dp->icap == 0)
        return false;
    for (uint64_t k = 0; k < pairs; k++) {
        ni = (NatIter *)v_ptr(pz.get());
        i0 = (Iter *)v_ptr(ni_its(ni)[0]);
        i1 = (Iter *)v_ptr(ni_its(ni)[1]);
        s0 = v_ptr(i0->src);
        s1 = v_ptr(i1->src);
        kitems = s0->tt == T_LIST ? ((List *)s0)->items : ((Tuple *)s0)->items;
        const Value *vitems = s1->tt == T_LIST ? ((List *)s1)->items : ((Tuple *)s1)->items;
        Value key, val;
        if (same_it) {
            key = kitems[pos0 + (int64_t)(k * 2u)];
            val = vitems[pos0 + (int64_t)(k * 2u + 1u)];
        } else {
            key = kitems[pos0 + (int64_t)k];
            val = vitems[pos1 + (int64_t)k];
        }
        dp = (Dict *)v_ptr(d.value());
        if (dict_try_set_fast(vm, dp, key, val) == 0)
            dict_set(vm, d, key, val);
    }
    advance_zip_iters();
    return true;
}

Value prim_type_call(VM &vm, Type *t, uint32_t args_base, int nargs, Handle<Dict> kw = {}) {
    Value a0 = nargs > 0 ? vm.co->vs.slots[args_base] : VAL_NONE;
    switch (t->prim_kind) {
    case PK_RANGE: {
        // 承接——原 reg_native("range") 后注册覆盖 prim_type，致 isinstance(x, range)不可用
        Value ks = VAL_UNDEF, kst = VAL_UNDEF, kp = VAL_UNDEF;
        if (kw) {
            dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "start"), &ks);
            dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "stop"), &kst);
            dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "step"), &kp);
        }
        if (nargs > 3)
            pyl_error(vm, EXC_TYPE, "range() takes at most 3 arguments");
        Value start = VAL_UNDEF, stop = VAL_UNDEF, step = VAL_UNDEF;
        if (nargs == 1)
            stop = vm.co->vs.slots[args_base];
        else if (nargs == 2) {
            start = vm.co->vs.slots[args_base];
            stop = vm.co->vs.slots[args_base + 1];
        } else if (nargs == 3) {
            start = vm.co->vs.slots[args_base];
            stop = vm.co->vs.slots[args_base + 1];
            step = vm.co->vs.slots[args_base + 2];
        }
        if (ks != VAL_UNDEF) {
            if (start != VAL_UNDEF)
                pyl_error(vm, EXC_TYPE, "range() got multiple values for 'start'");
            start = ks;
        }
        if (kst != VAL_UNDEF) {
            if (stop != VAL_UNDEF)
                pyl_error(vm, EXC_TYPE, "range() got multiple values for 'stop'");
            stop = kst;
        }
        if (kp != VAL_UNDEF) {
            if (step != VAL_UNDEF)
                pyl_error(vm, EXC_TYPE, "range() got multiple values for 'step'");
            step = kp;
        }
        if (stop == VAL_UNDEF)
            pyl_error(vm, EXC_TYPE, "range expected at least 1 argument, got 0");
        int64_t a[3] = {0, 0, 1};
        if (start != VAL_UNDEF && !v_as_int64(vm, start, &a[0]))
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, start));
        if (!v_as_int64(vm, stop, &a[1]))
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, stop));
        if (step != VAL_UNDEF && !v_as_int64(vm, step, &a[2]))
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, step));
        return v_ptrv(pyl_new_range(vm, a[0], a[1], a[2]));
    }
    case PK_INT: {
        Value base_kw = VAL_UNDEF;
        if (kw)
            dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "base"), &base_kw);
        if (nargs == 0 && base_kw == VAL_UNDEF)
            return pyl_int(vm, 0);
        if (nargs >= 2 || base_kw != VAL_UNDEF) { // int(str, base=)
            if (nargs > 2 || (nargs >= 2 && base_kw != VAL_UNDEF))
                return pyl_error_soft(vm, EXC_TYPE, "int() got multiple values for argument 'base'");
            if (nargs < 1)
                return pyl_error_soft(vm, EXC_TYPE, "int() missing string argument");
            if (!(v_is_ptr(a0) && v_ptr(a0)->tt == T_STR))
                return pyl_error_soft(vm, EXC_TYPE, "int() can't convert non-string with explicit base");
            Value bv = base_kw != VAL_UNDEF ? base_kw : vm.co->vs.slots[args_base + 1];
            int64_t base = 0;
            if (!v_as_int64(vm, bv, &base))
                return pyl_error_soft(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer",
                                      pyl_type_name(vm, bv));
            if (base != 0 && (base < 2 || base > 36))
                return pyl_error_soft(vm, EXC_VALUE, "int() base must be >= 2 and <= 36, or 0");
            Str *s = (Str *)v_ptr(a0);
            bool ok = false;
            BigInt *b = bi_from_int_literal(vm, s->data, s->len, (int)base, &ok);
            if (!ok)
                return pyl_error_soft(vm, EXC_VALUE, "invalid literal for int() with base %lld: '%s'", (long long)base,
                                      s->data);
            return bi_canonical(vm, b);
        }
        if (v_is_int(a0))
            return a0;
        if (v_is_bigint(a0))
            return a0;
        if (v_is_decimal(a0))
            return dec_to_int(vm, (Decimal *)v_ptr(a0));
        int64_t i;
        if (v_as_int64(vm, a0, &i))
            return pyl_int(vm, i);
        if (v_is_double(a0)) {
            double d = v_dbl(a0);
            if (std::isnan(d))
                return pyl_error_soft(vm, EXC_VALUE, "cannot convert float NaN to integer");
            if (std::isinf(d))
                return pyl_error_soft(vm, EXC_OVERFLOW, "cannot convert float infinity to integer");
            if (d > -9223372036854775808.0 && d < 9223372036854775808.0)
                return pyl_int(vm, (int64_t)d); // 截断向零（CPython 语义）
            bool neg = d < 0.0;
            double ad = std::fabs(d);
            int exp = 0;
            double m = std::frexp(ad, &exp);
            uint64_t mant = (uint64_t)(m * 9007199254740992.0); // m in [0.5, 1) * 2^53 -> 53-bit exact integer
            int shift = exp - 53;
            uint8_t mag[140] = {};
            int byte_off = shift >> 3;
            int bit_off = shift & 7;
            uint64_t lo = mant << bit_off;
            uint64_t hi = bit_off ? (mant >> (64 - bit_off)) : 0;
            for (int k = 0; k < 8 && byte_off + k < (int)sizeof(mag); k++)
                mag[byte_off + k] = (uint8_t)((lo >> (k * 8)) & 0xFFu);
            if (hi && byte_off + 8 < (int)sizeof(mag))
                mag[byte_off + 8] = (uint8_t)(hi & 0xFFu);
            uint32_t mag_len = (uint32_t)sizeof(mag);
            while (mag_len > 1 && mag[mag_len - 1] == 0)
                mag_len--;
            BigInt *bi = bi_from_mag_bytes(vm, mag, mag_len, true);
            bi->neg = neg ? 1 : 0;
            return bi_canonical(vm, bi);
        }
        if (v_is_ptr(a0) && v_ptr(a0)->tt == T_STR) {
            Str *s = (Str *)v_ptr(a0);
            int64_t i2;
            if (str_to_int64(s->data, s->len, &i2))
                return pyl_int(vm, i2);
            bool ok = false;
            BigInt *b = bi_from_dec(vm, s->data, s->len, &ok);
            if (ok)
                return bi_canonical(vm, b);
            return pyl_error_soft(vm, EXC_VALUE, "invalid literal for int() with base 10: '%s'", s->data);
        }
        if (v_is_ptr(a0) && v_ptr(a0)->tt == T_INSTANCE) {
            Root<Value> pa0(RootLocalTag{}, vm, a0);
            Instance *in = (Instance *)v_ptr(a0);
            Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__int__"));
            if (f == VAL_UNDEF) {
                in = (Instance *)v_ptr(a0);
                f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_INDEX));
            }
            if (f != VAL_UNDEF)
                return pyl_call(vm, f, &a0, 1);
        }
        return pyl_error_soft(vm, EXC_TYPE, "int() argument must be a number or a string, not '%s'",
                              pyl_type_name(vm, a0));
    }
    case PK_FLOAT: {
        if (nargs == 0)
            return v_dblv(0.0);
        if (v_is_double(a0))
            return a0;
        if (v_is_decimal(a0))
            return v_dblv(dec_to_double(vm, (Decimal *)v_ptr(a0)));
        if (v_is_ptr(a0) && v_ptr(a0)->tt == T_STR) {
            Str *s = (Str *)v_ptr(a0);
            double d;
            if (str_to_double(vm, s->data, s->len, &d))
                return v_dblv(d);
            return pyl_error_soft(vm, EXC_VALUE, "could not convert string to float: '%s'", s->data);
        }
        if (v_is_bigint(a0)) // 超 1.8e308 抛 OverflowError（bi_to_double）
            return v_dblv(bi_to_double(vm, (BigInt *)v_ptr(a0)));
        int64_t i;
        if (v_as_int64(vm, a0, &i))
            return v_dblv((double)i);
        if (v_is_ptr(a0) && v_ptr(a0)->tt == T_INSTANCE) {
            Root<Value> pa0(RootLocalTag{}, vm, a0);
            Instance *in = (Instance *)v_ptr(a0);
            Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__float__"));
            if (f == VAL_UNDEF) {
                in = (Instance *)v_ptr(a0);
                f = type_find_attr(vm, in->type, pyl_str_c(vm, "__int__"));
            }
            if (f != VAL_UNDEF)
                return pyl_call(vm, f, &a0, 1);
        }
        return pyl_error_soft(vm, EXC_TYPE, "float() argument must be a number or a string, not '%s'",
                              pyl_type_name(vm, a0));
    }
    case PK_STR:
        if (nargs == 0)
            return v_ptrv(pyl_str_new(vm, "", 0, false));
        if (nargs >= 2 && (v_is_byteslike(a0) || v_is_memview(a0))) {
            Value ve = vm.co->vs.slots[args_base + 1];
            if (!(v_is_ptr(ve) && v_ptr(ve)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "str() decoding of bytes requires str encoding");
            Str *errs = nullptr;
            if (nargs >= 3) {
                Value vr = vm.co->vs.slots[args_base + 2];
                if (!(v_is_ptr(vr) && v_ptr(vr)->tt == T_STR))
                    pyl_error(vm, EXC_TYPE, "str() errors must be str");
                errs = (Str *)v_ptr(vr);
            }
            const uint8_t *d = nullptr; // R12
            uint32_t n;
            if (v_is_memview(a0) && !(((MemView *)v_ptr(a0))->contig & 1)) {
                // 视图非连续：CPython PyUnicode_FromEncodedObject 专款 TypeError（非 BufferError）
                pyl_error(vm, EXC_TYPE, "decoding to str: need a bytes-like object, memoryview found");
            }
            if (!pyl_buffer_view(vm, a0, &d, &n)) // 视图：C 连续限定 + released 检查（本轮）
                pyl_error(vm, EXC_TYPE, "str() argument must be str or bytes-like");
            return v_ptrv(pyl_codec_decode(vm, d, n, (Str *)v_ptr(ve), errs));
        }
        return v_ptrv(pyl_strvalue(vm, a0));
    case PK_BOOL:
        if (nargs == 0)
            return VAL_FALSE;
        return pyl_truthy(vm, a0) ? VAL_TRUE : VAL_FALSE;
    case PK_DECIMAL: {
        if (nargs > 1)
            pyl_error(vm, EXC_TYPE, "Decimal takes at most 1 positional argument");
        if (kw && kw->elive)
            pyl_error(vm, EXC_TYPE, "Decimal takes no keyword arguments");
        if (nargs == 0)
            return dec_construct(vm, v_ptrv(pyl_str_c(vm, "0")), nullptr);
        return dec_construct(vm, a0, nullptr);
    }
    case PK_DECCTX:
        return dec_ctx_construct(vm, args_base, nargs, kw);
    case PK_PLUGIN: // v5：插件类型只可由插件 new_object 产出；脚本侧直接实例化报错
        pyl_error(vm, EXC_TYPE, "cannot create '%s' instances", t->name ? t->name->data : "plugin");
    case PK_LIST: {
        if (nargs == 0)
            return v_ptrv(pyl_new_list(vm));
        if (v_is_ptr(a0) && (v_ptr(a0)->tt == T_LIST || v_ptr(a0)->tt == T_TUPLE)) {
            Root<Value> ps(vm, a0);
            GCObject *so = v_ptr(ps.get());
            uint32_t n = so->tt == T_LIST ? ((List *)so)->size : ((Tuple *)so)->len;
            List *nl = pyl_new_list_n(vm, n);
            so = v_ptr(ps.get());
            const Value *items = so->tt == T_LIST ? ((List *)so)->items : ((Tuple *)so)->items;
            if (n) {
                memcpy(nl->items, items, (size_t)n * sizeof(Value));
                if (gc_fill_barrier_needed(vm, (GCObject *)nl))
                    for (uint32_t i = 0; i < n; i++)
                        gc_barrier_chunk(vm, (GCObject *)nl, i >> 6, nl->items[i]);
            }
            nl->size = n;
            return v_ptrv(nl);
        }
        if (v_is_ptr(a0) && v_ptr(a0)->tt == T_SET) {
            Root<Value> ps(vm, a0);
            uint32_t cnt = ((Set *)v_ptr(ps.get()))->items->elive;
            List *nl = pyl_new_list_n(vm, cnt);
            Set *s0 = (Set *)v_ptr(ps.get());
            Dict *d0 = s0->items;
            uint32_t w = 0;
            for (uint32_t i = 0; i < d0->esize; i++) {
                Value k = d0->entries[i].k;
                if (k != VAL_UNDEF)
                    nl->items[w++] = k;
            }
            nl->size = w;
            if (w && gc_fill_barrier_needed(vm, (GCObject *)nl))
                for (uint32_t i = 0; i < w; i++)
                    gc_barrier_chunk(vm, (GCObject *)nl, i >> 6, nl->items[i]);
            return v_ptrv(nl);
        }
        if (v_is_ptr(a0) && v_ptr(a0)->tt == T_RANGE) {
            Value outv;
            if (list_fill_range_fast(vm, a0, &outv))
                return outv;
        }
        if (v_is_ptr(a0) && v_ptr(a0)->tt == T_NATITER) {
            Value outv;
            if (list_fill_nat_fast(vm, a0, &outv))
                return outv;
        }
        if (v_is_ptr(a0) && v_ptr(a0)->tt == T_DICTVIEW) {
            Root<Value> ps(vm, a0);
            Dict *d0 = ((DictView *)v_ptr(ps.get()))->d;
            uint8_t dkind = ((DictView *)v_ptr(ps.get()))->kind;
            List *nl = pyl_new_list_n(vm, d0->elive);
            if (dkind != 2) {
                DictView *dv = (DictView *)v_ptr(ps.get());
                Dict *d = dv->d;
                uint32_t esz = d->esize;
                Entry *ents = d->entries;
                Value *dst = nl->items;
                uint32_t wrote = 0;
                if (dkind == 0) {
                    if (d->dead == 0) {
                        for (uint32_t i = 0; i < esz; i++)
                            dst[wrote++] = ents[i].k;
                    } else {
                        for (uint32_t i = 0; i < esz; i++)
                            if (ents[i].k != VAL_UNDEF)
                                dst[wrote++] = ents[i].k;
                    }
                } else {
                    if (d->dead == 0) {
                        for (uint32_t i = 0; i < esz; i++)
                            dst[wrote++] = ents[i].v;
                    } else {
                        for (uint32_t i = 0; i < esz; i++)
                            if (ents[i].k != VAL_UNDEF)
                                dst[wrote++] = ents[i].v;
                    }
                }
                nl->size = wrote;
                if (wrote && gc_fill_barrier_needed(vm, (GCObject *)nl))
                    for (uint32_t i = 0; i < wrote; i++)
                        gc_barrier_chunk(vm, (GCObject *)nl, i >> 6, dst[i]);
                return v_ptrv(nl);
            }
            // items：预分配 list + 直接构造 2 元组（避免 pyl_new_tuple_n 与逐项重取 view/屏障探测）。
            {
                DictView *dv = (DictView *)v_ptr(ps.get());
                Dict *d = dv->d;
                uint32_t esz = d->esize;
                Entry *ents = d->entries;
                Value *dst = nl->items;
                const bool dead = d->dead != 0;
                const bool list_bar = gc_fill_barrier_needed(vm, (GCObject *)nl);
                const bool marking = vm.gc.heap && vm.gc.heap->major_marking();
                uint32_t wrote = 0;
                for (uint32_t i = 0; i < esz; i++) {
                    Entry e = ents[i];
                    if (dead && e.k == VAL_UNDEF)
                        continue;
                    Tuple *t = (Tuple *)gc_alloc_nozero(vm, T_TUPLE, sizeof(Tuple) + 2 * sizeof(Value));
                    t->len = 2;
                    t->hash = 0;
                    t->hash_ok = 0;
                    t->items[0] = e.k;
                    t->items[1] = e.v;
                    if (__builtin_expect(marking || gc_is_old((GCObject *)t), 0)) {
                        gc_barrier_chunk(vm, (GCObject *)t, 0, e.k);
                        gc_barrier_chunk(vm, (GCObject *)t, 0, e.v);
                    }
                    dst[wrote++] = v_ptrv(t);
                }
                nl->size = wrote;
                if (wrote && list_bar)
                    for (uint32_t i = 0; i < wrote; i++)
                        gc_barrier_chunk(vm, (GCObject *)nl, i >> 6, dst[i]);
                return v_ptrv(nl);
            }
        }
        Root<List> l(vm, pyl_new_list(vm)); // 迭代源可为生成器/实例：跨 resume 必须挂根
        IterGuard ig(vm, a0);               // L3：迭代器挂根（循环体现无重入，纵深防御+范式统一）
        Value out;
        while (true) {
            if (!ig.next(&out))
                break;
            list_push(vm, l, out);
        }
        return v_ptrv(l);
    }
    case PK_DICT: {
        // 恒返回新字典：此前 dict(d) 直接把 d 原样返回——dict(d) is d 为 True，改"副本"影响原件
        if (nargs > 1)
            pyl_error(vm, EXC_TYPE, "dict expected at most 1 argument, got %d", nargs);
        Root<Dict> d(vm, pyl_new_dict(vm)); // L3：构造窗守卫化（stress+poison 实证位）
        if (nargs == 1) {
            // mappingproxy（类 __dict__ 视图）：按底层字典拷贝（CPython dict(mp) 同）；视图由实参槽保活
            if (v_is_ptr(a0) && v_ptr(a0)->tt == T_MAPPINGPROXY)
                a0 = v_ptrv(((MappingProxy *)v_ptr(a0))->d);
            a0 = pyl_payload(vm, a0, PK_DICT); // dict 子类实例：按载荷（实例留在实参槽上保活）
            if (v_is_ptr(a0) && v_ptr(a0)->tt == T_DICT && dict_clone_plain(vm, d.value(), a0)) {
                // plain 键批量拷贝快路径（int/str 等无重入键）
            } else if (v_is_ptr(a0) && v_ptr(a0)->tt == T_DICT) {
                Root<Value> ps(RootLocalTag{}, vm,
                               a0); // 键可能是实例：dict_set 跑 __hash__ / __eq__，期间源字典保活并随搬迁更新
                for (uint32_t i = 0; i < ((Dict *)v_ptr(a0))->esize;
                     i++) { // 每轮重取：源字典可能在上一轮 __hash__ 中被搬迁
                    Dict *src = (Dict *)v_ptr(a0);
                    if (src->entries[i].k == VAL_UNDEF)
                        continue;
                    // 键、值先按位拷出并钉住（dict_set 可重入：用户 __hash__ 可能改写源字典）
                    Value k = src->entries[i].k, v = src->entries[i].v;
                    Root<Value> pk(vm, k);
                    Root<Value> pv(vm, v);
                    dict_set(vm, ::pyl::root_arg(vm, d), k, v);
                }
            } else {
                // dict(zip(str_keys/all_int_keys, vals)) 快路径：一次预留 + 直写
                if ((!kw || kw->elive == 0) && dict_fill_zip_fast(vm, a0, d))
                    return v_ptrv(d);
                // dict(iterable_of_pairs)：键值对序列构造（含生成器）
                IterGuard ig(vm, a0);
                Root<Value> pk2(vm, VAL_NONE), pv2(vm, VAL_NONE);
                Value kv;
                while (true) {
                    if (!ig.next(&kv))
                        break;
                    if (!(v_is_ptr(kv) && (v_ptr(kv)->tt == T_TUPLE || v_ptr(kv)->tt == T_LIST) &&
                          ((v_ptr(kv)->tt == T_TUPLE) ? ((Tuple *)v_ptr(kv))->len : ((List *)v_ptr(kv))->size) == 2))
                        pyl_error(vm, EXC_TYPE, "dict() expects a dict or an iterable of (k, v) pairs");
                    Value k2 =
                        v_ptr(kv)->tt == T_TUPLE ? ((Tuple *)v_ptr(kv))->items[0] : ((List *)v_ptr(kv))->items[0];
                    Value v2 =
                        v_ptr(kv)->tt == T_TUPLE ? ((Tuple *)v_ptr(kv))->items[1] : ((List *)v_ptr(kv))->items[1];
                    pk2.rebind(k2); // kv 为可变 list 时，k2.__hash__ 可清空该 list 并 GC
                    pv2.rebind(v2);
                    dict_set(vm, ::pyl::root_arg(vm, d), k2, v2);
                }
            }
        }
        if (kw) {
            for (uint32_t i = 0; i < kw->esize; i++) { // nogc: 每轮只调 dict_set（键为 str，不重入）
                Value kk, vv;
                {
                    NoGCGuard ng(vm);
                    Dict *kwc = kw.raw(ng);
                    if (kwc->entries[i].k == VAL_UNDEF)
                        continue;
                    kk = kwc->entries[i].k;
                    vv = kwc->entries[i].v;
                }
                if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                    pyl_error(vm, EXC_TYPE, "keywords must be strings");
                dict_set(vm, ::pyl::root_arg(vm, d), kk, vv);
            }
        }
        return v_ptrv(d);
    }
    case PK_TUPLE: {
        if (nargs == 0)
            return v_ptrv(pyl_new_tuple(vm, nullptr, 0));
        if (v_is_ptr(a0) && (v_ptr(a0)->tt == T_LIST || v_ptr(a0)->tt == T_TUPLE)) {
            Root<Value> ps(vm, a0);
            GCObject *so = v_ptr(ps.get());
            uint32_t n = so->tt == T_LIST ? ((List *)so)->size : ((Tuple *)so)->len;
            if (n == 0)
                return v_ptrv(pyl_new_tuple(vm, nullptr, 0));
            Tuple *t = pyl_new_tuple_n(vm, n);
            so = v_ptr(ps.get());
            const Value *items = so->tt == T_LIST ? ((List *)so)->items : ((Tuple *)so)->items;
            memcpy(t->items, items, (size_t)n * sizeof(Value));
            t->len = n;
            if (gc_fill_barrier_needed(vm, (GCObject *)t))
                for (uint32_t i = 0; i < n; i++)
                    gc_barrier_chunk(vm, (GCObject *)t, i >> 6, t->items[i]);
            return v_ptrv(t);
        }
        Root<List> l(vm, pyl_new_list(vm));
        IterGuard ig(vm, a0); // L3：同 PK_LIST
        Value out;
        while (true) {
            if (!ig.next(&out))
                break;
            list_push(vm, l, out);
        }
        return v_ptrv(pyl_new_tuple(vm, l->items, l->size));
    }
    case PK_SET: { // set / frozenset：类型对象区分 frozen
        bool frozen = t == vm.frozenset_type;
        Root<Set> s(vm, pyl_new_set(vm, frozen)); // L3：构造窗守卫化
        if (nargs > 0) {                          // 构造期直接写键表（绕过 frozen 写保护）
            bool done = false;
            Root<Value> psrc(vm, a0);
            GCObject *so = v_is_ptr(psrc.get()) ? v_ptr(psrc.get()) : nullptr;
            if (so && (so->tt == T_LIST || so->tt == T_TUPLE)) {
                uint32_t n = so->tt == T_LIST ? ((List *)so)->size : ((Tuple *)so)->len;
                const Value *items = so->tt == T_LIST ? ((List *)so)->items : ((Tuple *)so)->items;
                int same_kind = 0;
                bool plain = true;
                for (uint32_t i = 0; i < n; i++) {
                    int k = v_is_int(items[i]) ? 1 : (v_is_ptr(items[i]) && v_ptr(items[i])->tt == T_STR ? 2 : 0);
                    if (!k || (same_kind && k != same_kind)) {
                        plain = false;
                        break;
                    }
                    same_kind = k;
                }
                if (plain) {
                    if (n) {
                        dict_reserve(vm, ::pyl::root_arg<Dict>(vm, s->items), n);
                        NoGCGuard ng(vm);
                        so = v_ptr(psrc.get());
                        items = so->tt == T_LIST ? ((List *)so)->items : ((Tuple *)so)->items;
                        bool ok = true;
                        for (uint32_t i = 0; i < n; i++)
                            if (dict_try_set_fast(vm, s->items, items[i], VAL_NONE) == 0) {
                                ok = false;
                                break;
                            }
                        done = ok; // 中途失败时 partial 表可被下方通用循环重复插入（set 幂等）
                    } else {
                        done = true;
                    }
                }
            }
            if (!done) {
                IterGuard ig(vm, psrc.get());
                Value out;
                while (true) {
                    if (!ig.next(&out))
                        break;
                    dict_set(vm, ::pyl::root_arg(vm, s->items), out, VAL_NONE);
                }
            }
        }
        return v_ptrv(s);
    }
    case PK_BYTES:
    case PK_BYTEARRAY:
        return bytes_ctor(vm, t->prim_kind == PK_BYTEARRAY, args_base, a0, nargs);
    case PK_MEMVIEW: // memoryview(obj)（本次轮；kw 仅 object=）
        return mv_ctor(vm, args_base, nargs, kw);
    case PK_ARRAY:
        return arr_type_construct(vm, args_base, nargs, kw);
    case PK_PARTIAL:
        return pyl_partial_new(vm, args_base, nargs, kw);
    case PK_DEQUE:
        return pyl_deque_new(vm, args_base, nargs, kw);
    case PK_DEFAULTDICT:
        return pyl_dd_construct(vm, args_base, nargs, kw);
    case PK_TIMEDELTA:
        return pyl_timedelta_new(vm, args_base, nargs, kw);
    case PK_DATETIME:
        return pyl_datetime_new(vm, args_base, nargs, kw);
    case PK_STRINGIO:
        return pyl_stringio_new(vm, args_base, nargs, kw);
    case PK_BYTESIO:
        return pyl_bytesio_new(vm, args_base, nargs, kw);
    case PK_SLICE: { // slice([start,] stop[, step])：类对象暴露后的构造承接（原 reg_native("slice")，
                     // range/type 同病理同修）。槽位原样存（3.12+ 不收窄：None=缺省，其余任意值——
                     // 使用期才在 slice_bounds 解包；step 0 亦使用期报）
        if (kw && kw->elive)
            pyl_error(vm, EXC_TYPE, "slice() takes no keyword arguments");
        if (nargs == 0)
            pyl_error(vm, EXC_TYPE, "slice expected at least 1 argument, got 0");
        if (nargs > 3)
            pyl_error(vm, EXC_TYPE, "slice expected at most 3 arguments, got %d", nargs);
        Value start, stop;
        if (nargs == 1) {
            start = VAL_NONE;
            stop = a0;
        } else {
            start = a0;
            stop = vm.co->vs.slots[args_base + 1];
        }
        Value step = nargs >= 3 ? vm.co->vs.slots[args_base + 2] : VAL_NONE;
        return v_ptrv(pyl_new_slice(vm, start, stop, step));
    }
    case PK_PROPERTY:
    case PK_CLASSMETHOD:
    case PK_STATICMETHOD: // 描述符三件套真类型化轮
        return pyl_descr_construct(vm, args_base, nargs, kw, t->prim_kind);
    case PK_TYPE: {
        // type 改类对象暴露后的构造承接——default 落 VAL_UNDEF 会写空槽，必须显式接住
        if (nargs == 3)
            return pyl_create_class_call(vm, args_base, nargs, kw);
        if (nargs != 1)
            pyl_error(vm, EXC_TYPE, "type() takes 1 or 3 arguments");
        return pyl_type_of(vm, a0);
    }
    case PK_MODULE: {
        // types.ModuleType(name)：建未注册模块（importlib.machinery 动态子模块用）
        if (nargs < 1 || !(v_is_ptr(a0) && v_ptr(a0)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "module() argument 1 must be str, not %s", pyl_type_name(vm, a0));
        Module *m = (Module *)gc_alloc(vm, T_MODULE, sizeof(Module));
        m->name = nullptr;
        m->globals = nullptr;
        m->name = (Str *)v_ptr(a0);
        m->globals = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject *)m, v_ptrv(m->name));    // 清扫期 Module 出生即 OLD、name 可为幼年 Str
        gc_barrier(vm, (GCObject *)m, v_ptrv(m->globals)); // 清扫期 Module 出生即 OLD
        dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__name__"), a0);
        return v_ptrv(m);
    }
    case PK_NONE: {
        if (nargs != 0 || (kw && kw->elive))
            pyl_error(vm, EXC_TYPE, "NoneType takes no arguments");
        return VAL_NONE;
    }
    default:
        pyl_error(vm, EXC_TYPE, "cannot create '%s' instances", t->name ? t->name->data : "object");
    }
}

// hops：precall 内部转发（T_BOUND 插 self / wrapper 解包 / 元类 __call__ / 实例 __call__）的递归层数

} // namespace pyl

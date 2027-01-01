// methods_seq.cpp — list、tuple、generator 与 async_generator 方法

#include "methods_internal.h"

namespace pyl {

// ---------------- list ----
static Value m_list_append(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "append");
    (void)nargs;
    list_push(vm, methods_as_list(vm, MSELF, "append"), MARG(1));
    return VAL_NONE;
}
static Value m_list_extend(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "extend");
    (void)nargs;
    List *l = methods_as_list(vm, MSELF, "extend");
    if (v_is_ptr(MARG(1)) && (v_ptr(MARG(1))->tt == T_LIST || v_ptr(MARG(1))->tt == T_TUPLE)) {
        list_extend_bulk(vm, l, MARG(1));
        return VAL_NONE;
    }
    // R6 同类窗收编：裸 it（容器源=现造 T_ITER / 脚本 __iter__现造迭代器）无根跨 iternext——__next__ 内的 gc_check 可扫
    IterGuard ig(vm, MARG(1));
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        list_push(vm, methods_as_list(vm, MSELF, "extend"), out); // __next__ 可能搬迁目标列表
    }
    return VAL_NONE;
}
static void list_make_room(VM &vm, List *l) {
    if (l->size == l->cap) {
        uint32_t nc = l->cap ? l->cap * 2 : 8;
        // 统一走 list_reserve：小列表的 items 可能指向 List 内联缓冲（不能 realloc）。
        list_reserve(vm, l, nc);
    }
}
static Value m_list_insert(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "insert");
    (void)nargs;
    List *l = methods_as_list(vm, MSELF, "insert");
    int64_t idx;
    if (!v_as_int64(vm, MARG(1), &idx))
        pyl_error(vm, EXC_TYPE, "insert index must be int");
    l = methods_as_list(vm, MSELF, "insert"); // 转换可调 __index__ → 可能搬迁
    if (idx < 0)
        idx += l->size;
    if (idx < 0)
        idx = 0;
    if (idx > (int64_t)l->size)
        idx = l->size;
    list_make_room(vm, l);
    list_observe_val(l, MARG(2));
    memmove(l->items + idx + 1, l->items + idx, (l->size - (uint32_t)idx) * sizeof(Value));
    l->items[idx] = MARG(2);
    l->size++;
    gc_barrier_holder(vm, (GCObject *)l); // 插入导致尾段移位：全块标脏
    return VAL_NONE;
}
static Value m_list_pop(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    List *l = methods_as_list(vm, MSELF, "pop");
    int64_t idx = l->size - 1;
    if (MNARG(1) && !v_as_int64(vm, MARG(1), &idx))
        pyl_error(vm, EXC_TYPE, "pop index must be int");
    l = methods_as_list(vm, MSELF, "pop"); // 转换可调 __index__ → 可能搬迁
    if (idx < 0)
        idx += l->size;
    if (idx < 0 || idx >= (int64_t)l->size)
        pyl_error(vm, EXC_INDEX, "pop index out of range");
    Value r = l->items[idx];
    int64_t tail = (int64_t)l->size - idx - 1; // idx ∈ [0,size) → 非负，不依赖 uint32 回绕
    if (tail > 0) {
        memmove(l->items + idx, l->items + idx + 1, (size_t)tail * sizeof(Value));
        l->size--;
        gc_barrier_holder(vm, (GCObject *)l); // 尾段移位：全块标脏
    } else {
        l->size--;
    }
    return r;
}
static Value m_list_index(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "index");
    List *l = methods_as_list(vm, MSELF, "index");
    int64_t st = 0, en = (int64_t)l->size;
    if (MNARG(2)) {
        if (!v_as_int64(vm, MARG(2), &st))
            pyl_error(vm, EXC_TYPE, "slice indices must be integers or have an __index__ method");
        l = methods_as_list(vm, MSELF, "index");
        if (st < 0)
            st += l->size;
        if (st < 0)
            st = 0;
        if (st > (int64_t)l->size)
            st = l->size;
    }
    if (MNARG(3)) {
        if (!v_as_int64(vm, MARG(3), &en))
            pyl_error(vm, EXC_TYPE, "slice indices must be integers or have an __index__ method");
        l = methods_as_list(vm, MSELF, "index");
        if (en < 0)
            en += l->size;
        if (en < 0)
            en = 0;
        if (en > (int64_t)l->size)
            en = l->size;
    }
    Root<Value> pe(vm, VAL_NONE);
    l = methods_as_list(vm, MSELF, "index");     // 索引转换可调 __index__ → 可能搬迁
    // int48 目标 + 全 int48 区间：直接比较（无 pyl_eq/无重入），遇非 int 元素回退通用循环
    if (v_is_int(MARG(1))) {
        const int64_t needle = v_int(MARG(1));
        int64_t lim = en < (int64_t)l->size ? en : (int64_t)l->size;
        int64_t i = st;
        if (lim - st >= 16) {
            size_t stopped = 0;
            ptrdiff_t hit = ::pyl::simd::find_u64_tagged(
                l->items + st, (size_t)(lim - st), ~mm::box::PAYLOAD, mm::box::TAG_INT << 48, MARG(1), &stopped);
            if (hit >= 0)
                return pyl_int(vm, st + hit);
            i = st + (int64_t)stopped;
        }
        for (; i < lim; i++) {
            Value e = l->items[i];
            if (!v_is_int(e))
                break;
            if (v_int(e) == needle)
                return pyl_int(vm, i);
        }
        if (i >= lim)
            return pyl_error_soft(vm, EXC_VALUE, "value not in list");
    }
    for (int64_t i = st; i < en; i++) {          // nogc: 每轮只产出布尔（pyl_eq），本轮不产根
        l = methods_as_list(vm, MSELF, "index"); // pyl_eq 可能搬迁目标列表
        if ((uint32_t)i >= l->size)
            break;
        Value elem = l->items[i];
        pe.rebind(elem);
        if (pyl_eq(vm, elem, MARG(1)))
            return pyl_int(vm, i);
    }
    return pyl_error_soft(vm, EXC_VALUE, "value not in list");
}
static Value m_list_count(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "count");
    (void)nargs;
    List *l = methods_as_list(vm, MSELF, "count");
    // int48 目标 + 全 int48 列表：纯 C 计数；遇非 int 元素回退通用循环
    if (v_is_int(MARG(1))) {
        if (l->size >= 16) {
            size_t cnt = 0;
            if (::pyl::simd::count_u64_tagged(
                    l->items, l->size, ~mm::box::PAYLOAD, mm::box::TAG_INT << 48, MARG(1), &cnt))
                return pyl_int(vm, (int64_t)cnt);
        }
        const int64_t needle = v_int(MARG(1));
        uint32_t i = 0;
        int64_t c = 0;
        for (; i < l->size; i++) {
            Value e = l->items[i];
            if (!v_is_int(e))
                break;
            if (v_int(e) == needle)
                c++;
        }
        if (i >= l->size)
            return pyl_int(vm, c);
    }
    Root<Value> pe(vm, VAL_NONE);
    int64_t c = 0;
    for (uint32_t i = 0;; i++) {                 // nogc: 每轮只产出布尔（pyl_eq），本轮不产根
        l = methods_as_list(vm, MSELF, "count"); // pyl_eq 可能搬迁目标列表
        if (i >= l->size)
            break;
        Value elem = l->items[i];
        pe.rebind(elem);
        if (pyl_eq(vm, elem, MARG(1)))
            c++;
    }
    return pyl_int(vm, c);
}
static Value m_list_remove(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "remove");
    (void)nargs;
    List *l = methods_as_list(vm, MSELF, "remove");
    Root<Value> pe(vm, VAL_NONE);
    for (uint32_t i = 0;; i++) {                  // nogc: 逐元素比较，只取布尔结果
        l = methods_as_list(vm, MSELF, "remove"); // pyl_eq 可能搬迁目标列表
        if (i >= l->size)
            break;
        Value elem = l->items[i];
        pe.rebind(elem);
        if (pyl_eq(vm, elem, MARG(1))) {
            l = methods_as_list(vm, MSELF, "remove");
            if (i >= l->size)
                return VAL_NONE;
            memmove(l->items + i, l->items + i + 1, (l->size - i - 1) * sizeof(Value));
            l->size--;
            gc_barrier_holder(vm, (GCObject *)l); // 尾段移位：全块标脏
            return VAL_NONE;
        }
    }
    return pyl_error_soft(vm, EXC_VALUE, "list.remove(x): x not in list");
}
static Value m_list_reverse(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    List *l = methods_as_list(vm, MSELF, "reverse");
    if (l->size > 1) { // 空表 j=size-1 会无符号下溢
        for (uint32_t i = 0, j = l->size - 1; i < j; i++, j--) {
            Value t = l->items[i];
            l->items[i] = l->items[j];
            l->items[j] = t;
        }
        gc_barrier_holder(vm, (GCObject *)l); // 元素重排：全块标脏
    }
    return VAL_NONE;
}
// ---- 同质内建类型排序快路径（无用户代码：不触发 GC/回调，免 MoveFreeze 与通用 pyl_cmp） ----
struct SortEnt {
    Value v;
    Value k;
    union {
        int64_t ik;
        double dk;
        const Str *sk;
    };
};
static inline int64_t sort_int_of(Value v) {
    if (v_is_int(v))
        return v_int(v);
    if (v == VAL_TRUE)
        return 1;
    if (v == VAL_FALSE)
        return 0;
    return ((Int64 *)v_ptr(v))->v;
}
// 1=全 int（含 bool/Int64）2=全 float（无 NaN）3=全 str；0=异质/不支持
static int sort_homog_kind(const Value *arr, uint32_t n) {
    bool all_i = true, all_f = true, all_s = true;
    for (uint32_t i = 0; i < n && (all_i || all_f || all_s); i++) {
        Value v = arr[i];
        if (all_i && !(v_is_int(v) || v_is_bool(v) || (v_is_ptr(v) && v_ptr(v)->tt == T_INT64)))
            all_i = false;
        if (all_f) {
            if (!v_is_double(v) || std::isnan(v_dbl(v)))
                all_f = false;
        }
        if (all_s && !(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
            all_s = false;
    }
    return all_i ? 1 : all_f ? 2 : all_s ? 3 : 0;
}
static inline int sort_str_cmp(const Str *a, const Str *b) {
    uint32_t mn = a->len < b->len ? a->len : b->len;
    int c = mn ? memcmp(a->data, b->data, mn) : 0;
    if (c)
        return c < 0 ? -1 : 1;
    return a->len < b->len ? -1 : a->len > b->len ? 1 : 0;
}
static inline int sort_val_cmp(Value a, Value b, int kind) {
    if (kind == 1) {
        int64_t x = sort_int_of(a), y = sort_int_of(b);
        return x < y ? -1 : x > y ? 1 : 0;
    }
    if (kind == 2) {
        double x = v_dbl(a), y = v_dbl(b);
        return x < y ? -1 : x > y ? 1 : 0;
    }
    return sort_str_cmp((const Str *)v_ptr(a), (const Str *)v_ptr(b));
}
static inline int sort_ent_cmp(const SortEnt &a, const SortEnt &b, int kind) {
    if (kind == 1)
        return a.ik < b.ik ? -1 : a.ik > b.ik ? 1 : 0;
    if (kind == 2)
        return a.dk < b.dk ? -1 : a.dk > b.dk ? 1 : 0;
    return sort_str_cmp(a.sk, b.sk);
}
// 对 vec 按 kind 排序（含 reverse 稳定性）；返回 false 表示无需改动（已按目标顺序）
static bool sort_ent_run(std::vector<SortEnt> &vec, int kind, bool reverse) {
    uint32_t n = (uint32_t)vec.size();
    if (n < 2)
        return false;
    // 预检：已有序（稳定不动）/ 严格逆序（可直接反转，无相等元素故稳定）
    bool asc = true, desc_strict = true;
    for (uint32_t i = 1; i < n; i++) {
        int c = sort_ent_cmp(vec[i - 1], vec[i], kind);
        if (reverse)
            c = -c;
        if (c > 0)
            asc = false;
        if (c <= 0)
            desc_strict = false;
        if (!asc && !desc_strict)
            break;
    }
    if (asc)
        return false;
    if (desc_strict) {
        for (uint32_t a = 0, b = n - 1; a < b; a++, b--)
            std::swap(vec[a], vec[b]);
        return true;
    }
    std::stable_sort(vec.begin(), vec.end(), [&](const SortEnt &a, const SortEnt &b) {
        int c = sort_ent_cmp(a, b, kind);
        return reverse ? c > 0 : c < 0;
    });
    return true;
}
static void sort_fill_ent(SortEnt &e, Value v, Value k, int kind) {
    e.v = v;
    e.k = k;
    e.ik = 0;
    e.dk = 0.0;
    e.sk = nullptr;
    if (kind == 1)
        e.ik = sort_int_of(k);
    else if (kind == 2)
        e.dk = v_dbl(k);
    else
        e.sk = (const Str *)v_ptr(k);
}
static bool m_list_sort_fast_plain(VM &vm, List *l, bool reverse) {
    uint32_t sz = l->size;
    int kind = sort_homog_kind(l->items, sz);
    if (!kind)
        return false;
    bool asc = true, desc_strict = true;
    for (uint32_t i = 1; i < sz; i++) {
        int c = sort_val_cmp(l->items[i - 1], l->items[i], kind);
        if (reverse)
            c = -c;
        if (c > 0)
            asc = false;
        if (c <= 0)
            desc_strict = false;
        if (!asc && !desc_strict)
            break;
    }
    if (asc)
        return true;
    if (desc_strict) {
        for (uint32_t a = 0, b = sz - 1; a < b; a++, b--)
            std::swap(l->items[a], l->items[b]);
        gc_barrier_holder(vm, (GCObject *)l);
        return true;
    }
    std::vector<Value> vec(l->items, l->items + sz);
    std::stable_sort(vec.begin(), vec.end(), [&](Value a, Value b) {
        int c = sort_val_cmp(a, b, kind);
        return reverse ? c > 0 : c < 0;
    });
    for (uint32_t i = 0; i < sz; i++)
        l->items[i] = vec[i];
    gc_barrier_holder(vm, (GCObject *)l);
    return true;
}
static Value m_list_sort(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "sort() takes no positional arguments");
    Root<List> r_self(vm, methods_as_list(vm, MSELF, "sort"));
    bool reverse = false;
    Root<Value> r_keyf(vm, VAL_NONE);
    if (kw) {
        Value v;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "reverse"), &v))
            reverse = pyl_truthy(vm, v);
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "key"), &v))
            r_keyf.set(v);
        for (uint32_t i = 0; i < kw->esize; i++) {
            Value kk;
            {
                NoGCGuard ng(vm);
                Dict *kwc = kw.raw(ng);
                kk = kwc->entries[i].k;
            }
            if (kk == VAL_UNDEF)
                continue;
            if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "keywords must be strings");
            Str *kn = (Str *)v_ptr(kk);
            if (!(str_eq(kn, pyl_str_c(vm, "key")) || str_eq(kn, pyl_str_c(vm, "reverse"))))
                pyl_error(vm, EXC_TYPE, "sort() got an unexpected keyword argument '%s'", kn->data);
        }
    }
    uint32_t sz = r_self->size;
    if (sz < 2)
        return VAL_NONE;
    if (r_keyf.get() == VAL_NONE) {
        NoGCGuard ng(vm);
        if (m_list_sort_fast_plain(vm, r_self.raw(ng), reverse))
            return VAL_NONE;
    }

    Root<List> r_snap(vm, pyl_new_list_n(vm, sz));
    Root<List> r_keys(vm, pyl_new_list_n(vm, sz));
    Root<List> r_ti(vm, pyl_new_list_n(vm, sz));
    Root<List> r_tk(vm, pyl_new_list_n(vm, sz));
    {
        NoGCGuard ng(vm);
        List *sp = r_self.raw(ng);
        List *snap_p = r_snap.raw(ng);
        List *keys_p = r_keys.raw(ng);
        List *ti_p = r_ti.raw(ng);
        List *tk_p = r_tk.raw(ng);
        memcpy(snap_p->items, sp->items, (size_t)sz * sizeof(Value));
        snap_p->size = sz;
        list_set_strat(snap_p, LIST_STRAT_GENERIC);
        gc_barrier_holder(vm, (GCObject *)snap_p);
        for (uint32_t i = 0; i < sz; i++) {
            keys_p->items[i] = VAL_NONE;
            ti_p->items[i] = VAL_NONE;
            tk_p->items[i] = VAL_NONE;
        }
        keys_p->size = sz;
        ti_p->size = sz;
        tk_p->size = sz;
        list_set_strat(keys_p, LIST_STRAT_GENERIC);
        list_set_strat(ti_p, LIST_STRAT_GENERIC);
        list_set_strat(tk_p, LIST_STRAT_GENERIC);
        // 借出缓冲：排序期间将原列表置空（CPython 语义），防止重入回调并发篡改缓冲
        sp->size = 0;
        list_set_strat(sp, LIST_STRAT_EMPTY);
    }

    struct SortRestoreGuard {
        VM *vm = nullptr;
        Root<List> *r_self = nullptr;
        Root<List> *r_snap = nullptr;
        uint32_t sz = 0;
        bool committed = false;
        ~SortRestoreGuard() {
            if (committed || !vm || !r_self || !r_snap)
                return;
            NoGCGuard ng(*vm);
            List *sp = r_self->raw(ng);
            List *snap_p = r_snap->raw(ng);
            if (sp && snap_p && sp->size == 0 && sp->cap >= sz && snap_p->size == sz) {
                memcpy(sp->items, snap_p->items, (size_t)sz * sizeof(Value));
                sp->size = sz;
                list_set_strat(sp, LIST_STRAT_GENERIC);
                gc_barrier_holder(*vm, (GCObject *)sp);
            }
        }
    } restore_guard{&vm, &r_self, &r_snap, sz};

    for (uint32_t i = 0; i < sz; i++) {
        Value item = r_snap->items[i];
        Value kv = (r_keyf.get() == VAL_NONE) ? item : pyl_call(vm, r_keyf.get(), &item, 1);
        if (r_self->size != 0)
            pyl_error(vm, EXC_VALUE, "list modified during sort");
        {
            NoGCGuard ng(vm);
            List *kp = r_keys.raw(ng);
            kp->items[i] = kv;
            gc_barrier_chunk(vm, (GCObject *)kp, i >> 6, kv);
        }
    }

    bool fast_done = false;
    {
        NoGCGuard ng(vm);
        List *snap_p = r_snap.raw(ng);
        List *keys_p = r_keys.raw(ng);
        Value *items = snap_p->items;
        Value *keys = keys_p->items;
        int kk = sort_homog_kind(keys, sz);
        if (kk) {
            bool asc = true, desc_strict = true;
            for (uint32_t i = 1; i < sz; i++) {
                int c = sort_val_cmp(keys[i - 1], keys[i], kk);
                if (reverse)
                    c = -c;
                if (c > 0)
                    asc = false;
                if (c <= 0)
                    desc_strict = false;
                if (!asc && !desc_strict)
                    break;
            }
            if (asc) {
                fast_done = true;
            } else if (desc_strict) {
                for (uint32_t a = 0, b = sz - 1; a < b; a++, b--)
                    std::swap(items[a], items[b]);
                gc_barrier_holder(vm, (GCObject *)snap_p);
                fast_done = true;
            } else {
                std::vector<SortEnt> fvec(sz);
                for (uint32_t i = 0; i < sz; i++)
                    sort_fill_ent(fvec[i], items[i], keys[i], kk);
                std::stable_sort(fvec.begin(), fvec.end(), [&](const SortEnt &a, const SortEnt &b) {
                    int c = sort_ent_cmp(a, b, kk);
                    return reverse ? c > 0 : c < 0;
                });
                for (uint32_t i = 0; i < sz; i++)
                    items[i] = fvec[i].v;
                gc_barrier_holder(vm, (GCObject *)snap_p);
                fast_done = true;
            }
        }
    }

    if (!fast_done) {
        // ---- Timsort 主干：run 检测 + minrun + 二分插入扩展 + run 栈自然归并 ----
        auto dcmp = [&](Value a, Value b) -> int {
            int c = pyl_cmp(vm, a, b);
            if (r_self->size != 0)
                pyl_error(vm, EXC_VALUE, "list modified during sort");
            return (c == 2) ? 0 : (reverse ? -c : c); // d<0 = a 应在 b 前；NaN 无序按相等
        };
        auto binsort_range = [&](uint32_t lo, uint32_t mid, uint32_t hi) {
            for (uint32_t i3 = mid; i3 < hi; i3++) {
                Value vi = r_snap->items[i3];
                Value vk = r_keys->items[i3];
                Root<Value> r_vi(vm, vi), r_vk(vm, vk);
                uint32_t a = lo, b = i3;
                while (a < b) {
                    uint32_t m = a + (b - a) / 2;
                    Value km = r_keys->items[m];
                    if (dcmp(km, r_vk.get()) > 0)
                        b = m;
                    else
                        a = m + 1;
                }
                if (a != i3) {
                    NoGCGuard ng(vm);
                    List *snap_p = r_snap.raw(ng);
                    List *keys_p = r_keys.raw(ng);
                    memmove(snap_p->items + a + 1, snap_p->items + a, (i3 - a) * sizeof(Value));
                    memmove(keys_p->items + a + 1, keys_p->items + a, (i3 - a) * sizeof(Value));
                    snap_p->items[a] = r_vi.get();
                    keys_p->items[a] = r_vk.get();
                    gc_barrier_holder(vm, (GCObject *)snap_p);
                    gc_barrier_holder(vm, (GCObject *)keys_p);
                }
            }
        };
        uint32_t run_start[85];
        uint32_t run_len[85];
        int nruns = 0;
        auto merge_runs = [&](int n) {
            uint32_t lo = run_start[n];
            uint32_t lenA = run_len[n], lenB = run_len[n + 1];
            uint32_t mi = lo + lenA, hi = mi + lenB;
            if (lenA <= lenB) {
                {
                    NoGCGuard ng(vm);
                    List *snap_p = r_snap.raw(ng);
                    List *keys_p = r_keys.raw(ng);
                    List *ti_p = r_ti.raw(ng);
                    List *tk_p = r_tk.raw(ng);
                    memcpy(ti_p->items, snap_p->items + lo, lenA * sizeof(Value));
                    memcpy(tk_p->items, keys_p->items + lo, lenA * sizeof(Value));
                    gc_barrier_holder(vm, (GCObject *)ti_p);
                    gc_barrier_holder(vm, (GCObject *)tk_p);
                }
                uint32_t a = 0, b = mi, k = lo;
                while (a < lenA && b < hi) {
                    Value tka = r_tk->items[a];
                    Value kb = r_keys->items[b];
                    if (dcmp(tka, kb) <= 0) {
                        Value tia = r_ti->items[a];
                        Value tka2 = r_tk->items[a];
                        NoGCGuard ng(vm);
                        List *snap_p = r_snap.raw(ng);
                        List *keys_p = r_keys.raw(ng);
                        snap_p->items[k] = tia;
                        keys_p->items[k] = tka2;
                        gc_barrier_chunk(vm, (GCObject *)snap_p, k >> 6, tia);
                        gc_barrier_chunk(vm, (GCObject *)keys_p, k >> 6, tka2);
                        a++;
                    } else {
                        Value ib = r_snap->items[b];
                        Value kb2 = r_keys->items[b];
                        NoGCGuard ng(vm);
                        List *snap_p = r_snap.raw(ng);
                        List *keys_p = r_keys.raw(ng);
                        snap_p->items[k] = ib;
                        keys_p->items[k] = kb2;
                        gc_barrier_chunk(vm, (GCObject *)snap_p, k >> 6, ib);
                        gc_barrier_chunk(vm, (GCObject *)keys_p, k >> 6, kb2);
                        b++;
                    }
                    k++;
                }
                if (a < lenA) {
                    NoGCGuard ng(vm);
                    uint32_t rem = lenA - a;
                    memcpy(r_snap.raw(ng)->items + k, r_ti.raw(ng)->items + a, rem * sizeof(Value));
                    memcpy(r_keys.raw(ng)->items + k, r_tk.raw(ng)->items + a, rem * sizeof(Value));
                }
            } else {
                {
                    NoGCGuard ng(vm);
                    List *snap_p = r_snap.raw(ng);
                    List *keys_p = r_keys.raw(ng);
                    List *ti_p = r_ti.raw(ng);
                    List *tk_p = r_tk.raw(ng);
                    memcpy(ti_p->items, snap_p->items + mi, lenB * sizeof(Value));
                    memcpy(tk_p->items, keys_p->items + mi, lenB * sizeof(Value));
                    gc_barrier_holder(vm, (GCObject *)ti_p);
                    gc_barrier_holder(vm, (GCObject *)tk_p);
                }
                uint32_t a = mi, b = lenB, k = hi;
                while (a > lo && b > 0) {
                    Value ka = r_keys->items[a - 1];
                    Value tkb = r_tk->items[b - 1];
                    if (dcmp(ka, tkb) > 0) {
                        k--;
                        a--;
                        Value ia = r_snap->items[a];
                        Value ka2 = r_keys->items[a];
                        NoGCGuard ng(vm);
                        List *snap_p = r_snap.raw(ng);
                        List *keys_p = r_keys.raw(ng);
                        snap_p->items[k] = ia;
                        keys_p->items[k] = ka2;
                        gc_barrier_chunk(vm, (GCObject *)snap_p, k >> 6, ia);
                        gc_barrier_chunk(vm, (GCObject *)keys_p, k >> 6, ka2);
                    } else {
                        k--;
                        b--;
                        Value tib = r_ti->items[b];
                        Value tkb2 = r_tk->items[b];
                        NoGCGuard ng(vm);
                        List *snap_p = r_snap.raw(ng);
                        List *keys_p = r_keys.raw(ng);
                        snap_p->items[k] = tib;
                        keys_p->items[k] = tkb2;
                        gc_barrier_chunk(vm, (GCObject *)snap_p, k >> 6, tib);
                        gc_barrier_chunk(vm, (GCObject *)keys_p, k >> 6, tkb2);
                    }
                }
                if (b > 0) {
                    NoGCGuard ng(vm);
                    memcpy(r_snap.raw(ng)->items + lo, r_ti.raw(ng)->items, b * sizeof(Value));
                    memcpy(r_keys.raw(ng)->items + lo, r_tk.raw(ng)->items, b * sizeof(Value));
                }
            }
            {
                NoGCGuard ng(vm);
                gc_barrier_holder(vm, (GCObject *)r_snap.raw(ng));
                gc_barrier_holder(vm, (GCObject *)r_keys.raw(ng));
            }
            run_len[n] = lenA + lenB;
            for (int m2 = n + 1; m2 + 1 < nruns; m2++) {
                run_start[m2] = run_start[m2 + 1];
                run_len[m2] = run_len[m2 + 1];
            }
        };
        uint32_t minrun = sz;
        if (sz >= 64) {
            uint32_t n2 = sz, r = 0;
            while (n2 >= 64) {
                r |= n2 & 1;
                n2 >>= 1;
            }
            minrun = n2 + r;
        }
        uint32_t pos = 0;
        while (pos < sz) {
            if (pos + 1 == sz) {
                run_start[nruns] = pos;
                run_len[nruns] = 1;
                nruns++;
                pos++;
            } else {
                Value k0 = r_keys->items[pos];
                Value k1 = r_keys->items[pos + 1];
                int d0 = dcmp(k0, k1);
                uint32_t endp = pos + 1;
                if (d0 <= 0) {
                    while (endp + 1 < sz) {
                        Value ka = r_keys->items[endp];
                        Value kb = r_keys->items[endp + 1];
                        if (dcmp(ka, kb) > 0)
                            break;
                        endp++;
                    }
                    endp++;
                } else {
                    while (endp + 1 < sz) {
                        Value ka = r_keys->items[endp];
                        Value kb = r_keys->items[endp + 1];
                        if (dcmp(ka, kb) <= 0)
                            break;
                        endp++;
                    }
                    endp++;
                    {
                        NoGCGuard ng(vm);
                        List *snap_p = r_snap.raw(ng);
                        List *keys_p = r_keys.raw(ng);
                        for (uint32_t x = pos, y = endp - 1; x < y; x++, y--) {
                            std::swap(snap_p->items[x], snap_p->items[y]);
                            std::swap(keys_p->items[x], keys_p->items[y]);
                        }
                        gc_barrier_holder(vm, (GCObject *)snap_p);
                        gc_barrier_holder(vm, (GCObject *)keys_p);
                    }
                }
                uint32_t want = (sz - pos < minrun) ? sz - pos : minrun;
                uint32_t rlen = endp - pos;
                if (rlen < want) {
                    binsort_range(pos, endp, pos + want);
                    rlen = want;
                }
                run_start[nruns] = pos;
                run_len[nruns] = rlen;
                nruns++;
                pos += rlen;
            }
            while (nruns > 1) {
                int n = nruns - 2;
                if ((n > 0 && run_len[n - 1] <= run_len[n] + run_len[n + 1]) ||
                    (n > 1 && run_len[n - 2] <= run_len[n - 1] + run_len[n])) {
                    if (run_len[n - 1] < run_len[n + 1])
                        --n;
                } else if (n < 0 || run_len[n] <= run_len[n + 1]) {
                    ;
                } else
                    break;
                merge_runs(n);
                nruns--;
            }
        }
        while (nruns > 1) {
            int n = nruns - 2;
            if (n > 0 && run_len[n - 1] < run_len[n + 1])
                --n;
            merge_runs(n);
            nruns--;
        }
    } // !fast_done

    if (r_self->size != 0)
        pyl_error(vm, EXC_VALUE, "list modified during sort");
    if (r_self->cap < sz)
        list_reserve(vm, r_self, sz);
    {
        NoGCGuard ng(vm);
        List *sp = r_self.raw(ng);
        List *snap_p = r_snap.raw(ng);
        memcpy(sp->items, snap_p->items, (size_t)sz * sizeof(Value));
        sp->size = sz;
        list_set_strat(sp, LIST_STRAT_GENERIC);
        gc_barrier_holder(vm, (GCObject *)sp);
    }
    restore_guard.committed = true;
    return VAL_NONE;
}
static Value m_list_clear(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    List *l = methods_as_list(vm, MSELF, "clear");
    l->size = 0;
    list_set_strat(l, LIST_STRAT_EMPTY);
    return VAL_NONE;
}
static Value m_list_copy(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    List *l = methods_as_list(vm, MSELF, "copy");
    List *out = pyl_new_list_n(vm, l->size); // 副本按长度内联
    if (l->size)
        memcpy(out->items, l->items, (size_t)l->size * sizeof(Value));
    out->size = l->size;
    // 产物可能非 young 出生（GCS_SWEEP/禁搬窗）：批量拷贝后补 OLD→幼年屏障（审计-11 C2）
    if (gc_fill_barrier_needed(vm, (GCObject *)out))
        for (uint32_t i = 0; i < out->size; i++)
            gc_barrier(vm, (GCObject *)out, out->items[i]);
    return v_ptrv(out);
}

// ---------------- tuple / generator ----
static Value m_tuple_index(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "index");
    Tuple *t = (Tuple *)v_ptr(MSELF);
    int64_t st = 0, en = (int64_t)t->len;
    if (MNARG(2)) {
        if (!v_as_int64(vm, MARG(2), &st))
            pyl_error(vm, EXC_TYPE, "slice indices must be integers or have an __index__ method");
        t = (Tuple *)v_ptr(MSELF); // __index__ 回调可能搬迁 self
        if (st < 0)
            st += t->len;
        if (st < 0)
            st = 0;
        if (st > (int64_t)t->len)
            st = t->len;
        en = (int64_t)t->len;
    }
    if (MNARG(3)) {
        if (!v_as_int64(vm, MARG(3), &en))
            pyl_error(vm, EXC_TYPE, "slice indices must be integers or have an __index__ method");
        t = (Tuple *)v_ptr(MSELF);
        if (en < 0)
            en += t->len;
        if (en < 0)
            en = 0;
        if (en > (int64_t)t->len)
            en = t->len;
    }
    for (int64_t i = st; i < en; i++) {
        t = (Tuple *)v_ptr(MSELF); // pyl_eq 可跑用户 __eq__（搬迁 self/MARG(1)）
        if (pyl_eq(vm, t->items[i], MARG(1)))
            return pyl_int(vm, i);
    }
    return pyl_error_soft(vm, EXC_VALUE, "tuple.index(x): x not in tuple");
}
static Value m_tuple_count(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "count");
    (void)nargs;
    int64_t c = 0;
    for (uint32_t i = 0; i < ((Tuple *)v_ptr(MSELF))->len; i++) {
        Tuple *t = (Tuple *)v_ptr(MSELF); // 每轮重取：pyl_eq 的 __eq__ 可搬迁 tuple/实参
        if (pyl_eq(vm, t->items[i], MARG(1)))
            c++;
    }
    return pyl_int(vm, c);
}
// 生成器辅助：从 builtins 取 GeneratorExit 类并构造实例
static Value make_genexit(VM &vm) {
    Value cls;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "GeneratorExit"), &cls) ||
        !(v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE))
        pyl_error(vm, EXC_RUNTIME, "GeneratorExit class missing");
    return pyl_call(vm, cls, nullptr, 0);
}
static bool exc_is_genexit(VM &vm, Value exc) {
    if (!(v_is_ptr(exc) && v_ptr(exc)->tt == T_INSTANCE))
        return false;
    Value cls;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "GeneratorExit"), &cls))
        return false;
    Instance *in = (Instance *)v_ptr(exc);
    for (uint32_t i = 0; i < in->type->nmro; i++)
        if (in->type->mro[i] == (Type *)v_ptr(cls))
            return true;
    return false;
}
// dict 视图 isdisjoint：物化为 set 后判交集空（keys/items；values 视图无此方法——CPython 同为 AttributeError）
static Value m_dv_isdisjoint(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "isdisjoint() takes exactly one argument");
    DictView *v = (DictView *)v_ptr(MSELF);
    if (v->kind == 1)
        pyl_error(vm, EXC_ATTRIBUTE, "'dict_values' object has no attribute 'isdisjoint'");
    RootScope scope(vm);
    scope.pin(v_ptrv(v));
    Set *s = pyl_dictview_as_set(vm, ::pyl::root_arg(vm, v)); // 物化（返回前挂根，pyl.h 契约）
    // set 可搬：后面的 getiter/contains 都跑用户代码；sv 必须是槽真相而不是裸 Value 快照
    RootScope::Slot sv = scope.slot(v_ptrv(s));
    bool dis = true;
    // 迭代器+当前元素双根（原 it / elem 两槽）：iternext 可分配（实例 __iter__/__next__）
    IterGuard ig(vm, vm.co->vs.slots[args_base + 1]); // 参数（ARG(0)=self）
    Value elem;
    while (true) {
        if (!ig.next(&elem))
            break;
        if (pyl_contains(vm, elem, scope.get(sv))) {
            dis = false;
            break;
        }
    }
    return dis ? VAL_TRUE : VAL_FALSE;
}

static Value m_gen_send(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (!(v_is_ptr(MSELF) && v_ptr(MSELF)->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "send: expected generator");
    Coroutine *co = (Coroutine *)v_ptr(MSELF);
    bool err;
    Value r = pyl_resume(vm, co, MNARG(1) ? MARG(1) : VAL_NONE, &err);
    if (err)
        pyl_throw(vm, r);
    return r; // 本仓生成器协议：耗尽时返回 return 值（yield from 代码生成依赖此约定）
}
// GC 终结：对挂起生成器执行 close（finally/GeneratorExit）。
// 由 Heap::drain_finalizers 在 GC 状态机之外（引擎安全点）调用；构造/恢复期异常一律吞掉（CPython ignored 口径），
// 再次 yield 也强制置死，避免下一轮重复终结。
struct GenCloseArgs {
    Coroutine *co;
};
static void gen_close_guarded(VM &vm, void *ud) {
    Coroutine *co = ((GenCloseArgs *)ud)->co;
    if (co->status != CO_SUSPENDED)
        return;
    co->pending_exc = make_genexit(vm);
    gc_barrier(vm, (GCObject *)co, co->pending_exc);
    bool errored;
    pyl_resume(vm, co, VAL_NONE, &errored);
    if (errored || co->status == CO_SUSPENDED) {
        pyl_fiber_count_release(vm, co);
        co_finalize_dead(vm, co);
    }
}
void pyl_gen_close_for_gc(VM &vm, Coroutine *co) {
    if (co->status != CO_SUSPENDED)
        return;
    GenCloseArgs a{co};
    Value inner = VAL_NONE;
    if (pyl_pcall_native(vm, gen_close_guarded, &a, &inner) != 0) {
        pyl_fiber_count_release(vm, co);
        co_finalize_dead(vm, co);
    }
}

static Value m_gen_close(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (!(v_is_ptr(MSELF) && v_ptr(MSELF)->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "close: expected generator");
    Coroutine *co = (Coroutine *)v_ptr(MSELF);
    if (co->status == CO_SUSPENDED) {
        co->pending_exc = make_genexit(vm);
        gc_barrier(vm, (GCObject *)co, co->pending_exc);
        bool errored;
        Value r = pyl_resume(vm, co, VAL_NONE, &errored);
        if (errored) {
            if (exc_is_genexit(vm, r)) {
                // 正常关闭：GeneratorExit 展开期间收集的 traceback 帧不得泄漏到后续异常。
                vm.tb_frames_n = 0;
                vm.tb_est = 0;
                vm.tb.len = 0;
                vm.err = VAL_NONE;
                vm.err_pending = 0;
                vm.mon_throw = 0;
                return VAL_NONE;
            }
            pyl_throw(vm, r);    // finally 抛出的其他异常传播
        }
        if (co->status == CO_SUSPENDED)
            pyl_error(vm, EXC_RUNTIME, "generator ignored GeneratorExit");
    } else if (co->status == CO_NEW) {
        pyl_fiber_count_release(vm, co);
        stack_shrink_top(co, 0);
        co->status = CO_DEAD;
        co->roots_n = 0;
        co->gen_func = VAL_NONE; // 未启动 close 同样释放 Function/参数表
        co->gen_args = nullptr;
        co->yield_value = VAL_NONE;
        co->pending_exc = VAL_NONE;
        co->resume_arg = VAL_NONE;
    }
    return VAL_NONE;
}
static Value m_gen_throw(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "throw");
    if (!(v_is_ptr(MSELF) && v_ptr(MSELF)->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "throw: expected generator");
    Coroutine *co = (Coroutine *)v_ptr(MSELF);
    if (co->status == CO_DEAD) {
        Value e = MARG(1);
        if (v_is_ptr(e) && v_ptr(e)->tt == T_TYPE)
            e = pyl_call(vm, e, nullptr, 0);
        pyl_throw(vm, e);
    }
    Value e = MARG(1);
    if (v_is_ptr(e) && v_ptr(e)->tt == T_TYPE)
        e = pyl_call(vm, e, nullptr, 0);
    if (!(v_is_ptr(e) && v_ptr(e)->tt == T_INSTANCE))
        pyl_error(vm, EXC_TYPE, "throw() expects an exception instance");
    if (co->status == CO_RUNNING || co->status == CO_NORMAL)
        pyl_error(vm, EXC_VALUE, "generator already executing");
    co->pending_exc = e;
    gc_barrier(vm, (GCObject *)co, e);
    bool errored;
    Value r = pyl_resume(vm, co, VAL_NONE, &errored);
    if (errored)
        pyl_throw(vm, r);
    return r; // 耗尽时返回 return 值；调用方用 __co_alive 判定是否已结束
}
// 内联协程恢复识别：把生成器恢复原生函数暴露给 VM CALL 边界探针（指针比较，防用户同名覆写）。
NativeFn pyl_gen_send_fn() { return &m_gen_send; }
NativeFn pyl_gen_close_fn() { return &m_gen_close; }
NativeFn pyl_gen_throw_fn() { return &m_gen_throw; }
Value pyl_genexit_new(VM &vm) { return make_genexit(vm); }
bool pyl_exc_is_genexit(VM &vm, Value exc) { return exc_is_genexit(vm, exc); }

// ---- async generator 协议方法（route A：泵协程见 _prelude __agen_*_pump）----
static Coroutine *as_asyncgen(VM &vm, Value self, const char *who) {
    if (!(v_is_ptr(self) && v_ptr(self)->tt == T_COROUTINE))
        pyl_error(vm, EXC_TYPE, "%s: expected async generator", who);
    Coroutine *co = (Coroutine *)v_ptr(self);
    if (!co->asyncgen)
        pyl_error(vm, EXC_ATTRIBUTE, "'generator' object has no attribute '%s'", who);
    return co;
}
static Value agen_call_helper(VM &vm, const char *name, Value *args, int nargs) {
    Value fn;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, name), &fn) ||
        !(v_is_ptr(fn) && v_ptr(fn)->tt == T_FUNCTION))
        pyl_error(vm, EXC_RUNTIME, "async generator helper missing: %s", name);
    Root<Value> lpf(RootLocalTag{}, vm, fn);
    return pyl_call(vm, lpf.get(), args, nargs);
}
static bool agen_is_exc_inst(VM &vm, Value v) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE))
        return false;
    Type *base = vm.exc_types[EXC_BASE];
    if (!base)
        return false;
    Instance *in = (Instance *)v_ptr(v);
    for (uint32_t i = 0; i < in->type->nmro; i++)
        if (in->type->mro[i] == base)
            return true;
    return false;
}
static bool agen_is_exc_class(VM &vm, Value v) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TYPE))
        return false;
    Type *base = vm.exc_types[EXC_BASE];
    if (!base)
        return false;
    Type *t = (Type *)v_ptr(v);
    for (uint32_t i = 0; i < t->nmro; i++)
        if (t->mro[i] == base)
            return true;
    return false;
}
static Value m_agen_aiter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "__aiter__() takes no arguments");
    Coroutine *co = as_asyncgen(vm, MSELF, "__aiter__");
    return v_ptrv(co);
}
static Value m_agen_anext(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "__anext__() takes no arguments");
    Coroutine *co = as_asyncgen(vm, MSELF, "__anext__");
    Value args[2] = {v_ptrv(co), VAL_NONE};
    return agen_call_helper(vm, "__agen_send_pump", args, 2);
}
static Value m_agen_asend(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "asend");
    Coroutine *co = as_asyncgen(vm, MSELF, "asend");
    Value v = MARG(1);
    if (co->status == CO_NEW && !v_is_none(v))
        pyl_error(vm, EXC_TYPE, "can't send non-None value to a just-started async generator");
    Root<Value> lpv(RootLocalTag{}, vm, v);
    Value args[2] = {v_ptrv(co), lpv.get()};
    return agen_call_helper(vm, "__agen_send_pump", args, 2);
}
static Value m_agen_athrow(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "athrow");
    Coroutine *co = as_asyncgen(vm, MSELF, "athrow");
    Value typ = MARG(1);
    Value val = MNARG(2) ? MARG(2) : VAL_NONE;
    Value exc;
    if (agen_is_exc_class(vm, typ)) {
        if (v_is_none(val)) {
            exc = pyl_call(vm, typ, nullptr, 0);
        } else if (agen_is_exc_inst(vm, val)) {
            exc = val;
        } else {
            Root<Value> lpv(RootLocalTag{}, vm, val);
            Value args[1] = {lpv.get()};
            exc = pyl_call(vm, typ, args, 1);
        }
    } else if (agen_is_exc_inst(vm, typ)) {
        exc = typ;
    } else {
        pyl_error(vm, EXC_TYPE, "exceptions must derive from BaseException");
    }
    if (!agen_is_exc_inst(vm, exc))
        pyl_error(vm, EXC_TYPE, "exceptions must derive from BaseException");
    Root<Value> lpe(RootLocalTag{}, vm, exc);
    Value args[2] = {v_ptrv(co), lpe.get()};
    return agen_call_helper(vm, "__agen_athrow_pump", args, 2);
}
static Value m_agen_aclose(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "aclose() takes no arguments");
    Coroutine *co = as_asyncgen(vm, MSELF, "aclose");
    Value args[1] = {v_ptrv(co)};
    return agen_call_helper(vm, "__agen_aclose_pump", args, 1);
}

void methods_reg_seq(VM &vm) {
    reg_method(vm, PK_LIST, "append", m_list_append)->fast_id = NAT_FAST_LIST_APPEND;
    reg_method(vm, PK_LIST, "extend", m_list_extend);
    reg_method(vm, PK_LIST, "insert", m_list_insert);
    reg_method(vm, PK_LIST, "pop", m_list_pop);
    reg_method(vm, PK_LIST, "index", m_list_index);
    reg_method(vm, PK_LIST, "count", m_list_count);
    reg_method(vm, PK_LIST, "remove", m_list_remove);
    reg_method(vm, PK_LIST, "reverse", m_list_reverse);
    reg_method(vm, PK_LIST, "sort", m_list_sort);
    reg_method(vm, PK_LIST, "clear", m_list_clear);
    reg_method(vm, PK_LIST, "copy", m_list_copy);

    reg_method(vm, PK_TUPLE, "index", m_tuple_index);
    reg_method(vm, PK_TUPLE, "count", m_tuple_count);

    reg_method(vm, PK_DICTVIEW, "isdisjoint", m_dv_isdisjoint);
    reg_method(vm, PK_DICTITEMS, "isdisjoint", m_dv_isdisjoint); // dict_items 与 dict_keys 同有（dict_values 没有）
    reg_method(vm, PK_GENERATOR, "send", m_gen_send);
    reg_method(vm, PK_GENERATOR, "resume", m_gen_send);
    reg_method(vm, PK_GENERATOR, "close", m_gen_close);
    reg_method(vm, PK_GENERATOR, "throw", m_gen_throw);
    reg_method(vm, PK_GENERATOR, "__aiter__", m_agen_aiter);
    reg_method(vm, PK_GENERATOR, "__anext__", m_agen_anext);
    reg_method(vm, PK_GENERATOR, "asend", m_agen_asend);
    reg_method(vm, PK_GENERATOR, "athrow", m_agen_athrow);
    reg_method(vm, PK_GENERATOR, "aclose", m_agen_aclose);
}

} // namespace pyl

// perf_heap_bisect.cpp — bisect 与 heapq 原生加速核
// perf_kernels.cpp — 高频标准库原生内核（_bisect / _heapq）。
// 脚本前端 stdlib/bisect.pyl、stdlib/heapq.pyl 直接转出这些原生实现，
// 避免 Python 层逐元素循环与函数调用开销；语义与既有脚本实现保持同型。

#include "stdlib_internal.h"
#include "../pyl.h"

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <vector>

namespace pyl {

#define PARG(i) (vm.co->vs.slots[ab + (i)])

// ---------------- 公共小工具 ----------------
static bool kw_get(VM &vm, Handle<Dict> kw, const char *name, Value *out) {
    if (!kw || !kw->elive)
        return false;
    Str *k = pyl_str_c(vm, name);
    return dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), k, out);
}

static Value seq_get(VM &vm, Root<Value> &pa, int64_t mid) {
    Value a = pa.get();
    if (v_is_ptr(a)) {
        GCObject *o = v_ptr(a);
        if (o->tt == T_LIST) {
            List *l = (List *)o;
            if (mid < 0 || (uint64_t)mid >= l->size)
                pyl_error(vm, EXC_INDEX, "list index out of range");
            return l->items[mid];
        }
        if (o->tt == T_TUPLE) {
            Tuple *t = (Tuple *)o;
            if (mid < 0 || (uint64_t)mid >= t->len)
                pyl_error(vm, EXC_INDEX, "tuple index out of range");
            return t->items[mid];
        }
    }
    Value iv = pyl_int(vm, mid);
    return pyl_getitem(vm, pa.get(), iv);
}

static int64_t seq_len(VM &vm, Root<Value> &pa) {
    Value a = pa.get();
    if (v_is_ptr(a)) {
        if (v_ptr(a)->tt == T_LIST)
            return (int64_t)((List *)v_ptr(a))->size;
        if (v_ptr(a)->tt == T_TUPLE)
            return (int64_t)((Tuple *)v_ptr(a))->len;
    }
    return (int64_t)pyl_len(vm, pa.get());
}

static int64_t arg_index(VM &vm, Value v, const char *who) {
    int64_t x;
    if (!v_as_int64(vm, v, &x))
        pyl_error(vm, EXC_TYPE, "%s argument must be integer", who);
    return x;
}

// 标量比较快路（heapq/bisect 热路径）：int/double 直接比较，其余回退 pyl_cmp。
// 返回 true 表示 c 已填（-1/0/1/2，2=NaN 无序与 pyl_cmp 同口径）。
static inline bool scalar_cmp2(Value a, Value b, int *c) {
    if (v_is_int(a) && v_is_int(b)) {
        int64_t x = v_int(a), y = v_int(b);
        *c = x < y ? -1 : x > y ? 1 : 0;
        return true;
    }
    if (v_is_double(a) && v_is_double(b)) {
        double x = v_dbl(a), y = v_dbl(b);
        if (x != x || y != y) {
            *c = 2;
            return true;
        }
        *c = x < y ? -1 : x > y ? 1 : 0;
        return true;
    }
    return false;
}

// ---------------- bisect ----------------
static int64_t bisect_index(VM &vm, Root<Value> &pa, Root<Value> &px, int64_t lo, Root<Value> &phi, bool has_hi,
                            Root<Value> &pkey, bool right) {
    if (lo < 0)
        pyl_error(vm, EXC_VALUE, "lo must be non-negative");
    int64_t hi;
    if (!has_hi || v_is_none(phi.get()))
        hi = seq_len(vm, pa);
    else
        hi = arg_index(vm, phi.get(), "hi");
    bool use_key = !v_is_none(pkey.get());
    // 纯 int 目标 + list/tuple 序列（无 key）：直接下标循环，全 int 元素不挂根不调 pyl_cmp；
    // 遇非 int 元素/越界 hi 立即退回通用路径（此前无用户代码/GC，从原边界重跑同结果）。
    if (!use_key && v_is_int(px.get())) {
        Value av = pa.get();
        if (v_is_ptr(av) && (v_ptr(av)->tt == T_LIST || v_ptr(av)->tt == T_TUPLE)) {
            int64_t seqn = v_ptr(av)->tt == T_LIST ? (int64_t)((List *)v_ptr(av))->size
                                                   : (int64_t)((Tuple *)v_ptr(av))->len;
            if (hi <= seqn) {
                int64_t l = lo, h = hi;
                int64_t target = v_int(px.get());
                bool all_int = true;
                const Value *items = v_ptr(av)->tt == T_LIST ? ((List *)v_ptr(av))->items : ((Tuple *)v_ptr(av))->items;
                while (l < h) {
                    int64_t mid = l + ((h - l) >> 1);
                    Value it = items[mid];
                    if (!v_is_int(it)) {
                        all_int = false;
                        break;
                    }
                    int64_t v = v_int(it);
                    if (right ? (target < v) : (v < target)) {
                        if (right)
                            h = mid;
                        else
                            l = mid + 1;
                    } else {
                        if (right)
                            l = mid + 1;
                        else
                            h = mid;
                    }
                }
                if (all_int)
                    return l;
            }
        }
    }
    Root<Value> pitem(vm, VAL_NONE), pkeyed(vm, VAL_NONE);
    while (lo < hi) {
        int64_t mid = lo + ((hi - lo) >> 1);
        Value item = seq_get(vm, pa, mid);
        pitem.rebind(item);
        Value k = pitem.get();
        if (use_key) {
            Value arg = pitem.get();
            k = pyl_call(vm, pkey.get(), &arg, 1);
            pkeyed.rebind(k);
            k = pkeyed.get();
        }
        int c;
        if (right) { // bisect_right: x < key(a[mid]) -> hi=mid
            if (!scalar_cmp2(px.get(), k, &c))
                c = pyl_cmp(vm, px.get(), k);
        } else { // bisect_left: key(a[mid]) < x -> lo=mid+1
            if (!scalar_cmp2(k, px.get(), &c))
                c = pyl_cmp(vm, k, px.get());
        }
        if (c == -1) {
            if (right)
                hi = mid;
            else
                lo = mid + 1;
        } else {
            if (right)
                lo = mid + 1;
            else
                hi = mid;
        }
    }
    return lo;
}

// 解析 bisect/insort 公共实参；成功返回 true
static bool parse_bisect_args(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw, Root<Value> &pa, Root<Value> &px,
                              int64_t *lo, Root<Value> &phi, bool *has_hi, Root<Value> &pkey) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "bisect() takes at least 2 arguments");
    if (nargs > 4)
        pyl_error(vm, EXC_TYPE, "bisect() takes at most 4 positional arguments");
    pa.rebind(PARG(0));
    px.rebind(PARG(1));
    bool has_lo = false;
    if (nargs >= 3) {
        *lo = arg_index(vm, PARG(2), "lo");
        has_lo = true;
    }
    if (nargs >= 4) {
        phi.rebind(PARG(3));
        *has_hi = true;
    }
    Value tmp;
    if (!has_lo && kw_get(vm, kw, "lo", &tmp)) {
        *lo = arg_index(vm, tmp, "lo");
        has_lo = true;
    }
    if (!*has_hi && kw_get(vm, kw, "hi", &tmp)) {
        phi.rebind(tmp);
        *has_hi = true;
    }
    if (kw_get(vm, kw, "key", &tmp))
        pkey.rebind(tmp);
    return true;
}

Value n_bisect_left(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    int64_t lo = 0;
    bool has_hi = false;
    Root<Value> pa(vm, VAL_NONE), px(vm, VAL_NONE), phi(vm, VAL_NONE), pkey(vm, VAL_NONE);
    parse_bisect_args(vm, ab, nargs, kw, pa, px, &lo, phi, &has_hi, pkey);
    int64_t idx = bisect_index(vm, pa, px, lo, phi, has_hi, pkey, false);
    return pyl_int(vm, idx);
}

Value n_bisect_right(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    int64_t lo = 0;
    bool has_hi = false;
    Root<Value> pa(vm, VAL_NONE), px(vm, VAL_NONE), phi(vm, VAL_NONE), pkey(vm, VAL_NONE);
    parse_bisect_args(vm, ab, nargs, kw, pa, px, &lo, phi, &has_hi, pkey);
    int64_t idx = bisect_index(vm, pa, px, lo, phi, has_hi, pkey, true);
    return pyl_int(vm, idx);
}

static Value do_insort(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw, bool right) {
    int64_t lo = 0;
    bool has_hi = false;
    Root<Value> pa(vm, VAL_NONE), px(vm, VAL_NONE), phi(vm, VAL_NONE), pkey(vm, VAL_NONE);
    parse_bisect_args(vm, ab, nargs, kw, pa, px, &lo, phi, &has_hi, pkey);
    Root<Value> pkx(vm, px.get());
    if (!v_is_none(pkey.get())) {
        Value arg = px.get();
        Value kx = pyl_call(vm, pkey.get(), &arg, 1);
        pkx.rebind(kx);
    }
    int64_t idx = bisect_index(vm, pa, pkx, lo, phi, has_hi, pkey, right);
    Value a = pa.get();
    if (v_is_ptr(a) && v_ptr(a)->tt == T_LIST) {
        List *l = (List *)v_ptr(a);
        if (idx < 0)
            idx = 0;
        if (idx > (int64_t)l->size)
            idx = (int64_t)l->size;
        list_reserve(vm, l, l->size + 1);
        l = (List *)v_ptr(pa.get());
        if (idx > (int64_t)l->size)
            idx = (int64_t)l->size;
        memmove(l->items + idx + 1, l->items + idx, (size_t)(l->size - (uint32_t)idx) * sizeof(Value));
        list_observe_val(l, px.get());
        l->items[idx] = px.get();
        l->size++;
        gc_barrier_holder(vm, (GCObject *)l);
    } else {
        Str *iname = pyl_str_c(vm, "insert");
        // maybe-reentrant: pyl_getattr/pyl_call 可执行用户代码；callee/实参由 pyl_call 入口复制成根（传不钉）。
        Value meth = pyl_getattr(vm, pa.get(), iname);
        Value iv = pyl_int(vm, idx);
        Value args[2] = {iv, px.get()};
        pyl_call(vm, meth, args, 2);
    }
    return VAL_NONE;
}

Value n_insort_left(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    return do_insort(vm, ab, nargs, kw, false);
}
Value n_insort_right(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    return do_insort(vm, ab, nargs, kw, true);
}

// ---------------- heapq ----------------
static void heap_require(VM &vm, Value v, const char *who) {
    (void)vm;
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_LIST))
        pyl_error(vm, EXC_TYPE, "%s argument must be a list", who);
}

static Value heap_item(VM &vm, Root<Value> &h, uint32_t i) {
    List *l = (List *)v_ptr(h.get());
    if (i >= l->size)
        pyl_error(vm, EXC_INDEX, "heap index out of range");
    return l->items[i];
}

static void heap_set(VM &vm, Root<Value> &h, uint32_t i, Value v) {
    List *l = (List *)v_ptr(h.get());
    if (i >= l->size)
        return;
    list_observe_val(l, v);
    l->items[i] = v;
    gc_barrier_chunk(vm, (GCObject *)l, i >> 6, v);
}

// 小根堆 siftdown（heappush 尾部上浮）
static void siftdown(VM &vm, Root<Value> &h, uint32_t start, uint32_t pos) {
    Root<Value> pitem(vm, VAL_NONE), pparent(vm, VAL_NONE);
    while (pos > start) {
        List *l = (List *)v_ptr(h.get());
        if (pos >= l->size)
            return;
        uint32_t parent = (pos - 1) >> 1;
        Value iv = l->items[pos], pv = l->items[parent];
        int c;
        if (scalar_cmp2(iv, pv, &c)) { // 标量快路：无重入/无搬迁，直接写槽免屏障/根槽
            if (c != -1)
                return;
            l->items[pos] = pv;
            l->items[parent] = iv;
            pos = parent;
            continue;
        }
        pitem.rebind(iv);
        pparent.rebind(pv);
        if (pyl_cmp(vm, pitem.get(), pparent.get()) == -1) {
            heap_set(vm, h, pos, pparent.get());
            heap_set(vm, h, parent, pitem.get());
            pos = parent;
        } else {
            return;
        }
    }
}

// 小根堆 siftup（根下沉）
static void siftup(VM &vm, Root<Value> &h, uint32_t pos) {
    Root<Value> pleft(vm, VAL_NONE), pright(vm, VAL_NONE), ppos(vm, VAL_NONE), pbest(vm, VAL_NONE);
    for (;;) {
        List *l = (List *)v_ptr(h.get());
        uint32_t n = l->size;
        uint32_t left = 2 * pos + 1;
        if (left >= n)
            return;
        uint32_t c = left;
        uint32_t right = left + 1;
        if (right < n) {
            Value lv = l->items[left], rv = l->items[right];
            int cmp;
            if (scalar_cmp2(rv, lv, &cmp)) {
                if (cmp == -1)
                    c = right;
            } else {
                pleft.rebind(lv);
                pright.rebind(rv);
                if (pyl_cmp(vm, pright.get(), pleft.get()) == -1)
                    c = right;
            }
        }
        l = (List *)v_ptr(h.get());
        if (pos >= l->size || c >= l->size)
            return;
        Value best = l->items[c], cur = l->items[pos];
        int cmp;
        if (scalar_cmp2(best, cur, &cmp)) {
            if (cmp == -1) {
                l->items[pos] = best;
                l->items[c] = cur;
                pos = c;
                continue;
            }
            return;
        }
        pbest.rebind(best);
        ppos.rebind(cur);
        if (pyl_cmp(vm, pbest.get(), ppos.get()) == -1) {
            heap_set(vm, h, pos, pbest.get());
            heap_set(vm, h, c, ppos.get());
            pos = c;
        } else {
            return;
        }
    }
}

Value n_heapify(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "heapify() missing argument");
    Root<Value> h(vm, PARG(0));
    heap_require(vm, h.get(), "heapify");
    int64_t n = (int64_t)((List *)v_ptr(h.get()))->size;
    for (int64_t i = n / 2 - 1; i >= 0; i--)
        siftup(vm, h, (uint32_t)i);
    return VAL_NONE;
}

Value n_heappush(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "heappush() missing argument");
    Root<Value> h(vm, PARG(0)), px(vm, PARG(1));
    heap_require(vm, h.get(), "heappush");
    List *l = (List *)v_ptr(h.get());
    list_push(vm, l, px.get());
    l = (List *)v_ptr(h.get());
    siftdown(vm, h, 0, l->size - 1);
    return VAL_NONE;
}

Value n_heappop(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "heappop() missing argument");
    Root<Value> h(vm, PARG(0));
    heap_require(vm, h.get(), "heappop");
    List *l = (List *)v_ptr(h.get());
    if (l->size == 0)
        pyl_error(vm, EXC_INDEX, "index out of range");
    Root<Value> plast(vm, l->items[l->size - 1]);
    l->size--;
    if (l->size == 0)
        return plast.get();
    l = (List *)v_ptr(h.get());
    Root<Value> proot(vm, l->items[0]);
    heap_set(vm, h, 0, plast.get());
    siftup(vm, h, 0);
    return proot.get();
}

Value n_heappushpop(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "heappushpop() missing argument");
    Root<Value> h(vm, PARG(0)), px(vm, PARG(1));
    heap_require(vm, h.get(), "heappushpop");
    List *l = (List *)v_ptr(h.get());
    if (l->size == 0)
        return px.get();
    Root<Value> proot(vm, l->items[0]);
    if (pyl_cmp(vm, proot.get(), px.get()) == -1) {
        heap_set(vm, h, 0, px.get());
        siftup(vm, h, 0);
        return proot.get();
    }
    return px.get();
}

Value n_heapreplace(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "heapreplace() missing argument");
    Root<Value> h(vm, PARG(0)), px(vm, PARG(1));
    heap_require(vm, h.get(), "heapreplace");
    List *l = (List *)v_ptr(h.get());
    if (l->size == 0)
        pyl_error(vm, EXC_INDEX, "index out of range");
    Root<Value> proot(vm, l->items[0]);
    heap_set(vm, h, 0, px.get());
    siftup(vm, h, 0);
    return proot.get();
}

// ---- max-堆族（脚本 heapq.py 同型）----
static void siftdown_max(VM &vm, Root<Value> &h, uint32_t start, uint32_t pos) {
    Root<Value> pnew(vm, VAL_NONE), pparent(vm, VAL_NONE);
    List *l = (List *)v_ptr(h.get());
    if (pos >= l->size)
        return;
    pnew.rebind(l->items[pos]);
    while (pos > start) {
        l = (List *)v_ptr(h.get());
        if (pos >= l->size)
            return;
        uint32_t parentpos = (pos - 1) >> 1;
        pparent.rebind(l->items[parentpos]);
        if (pyl_cmp(vm, pparent.get(), pnew.get()) == -1) {
            heap_set(vm, h, pos, pparent.get());
            pos = parentpos;
        } else {
            break;
        }
    }
    heap_set(vm, h, pos, pnew.get());
}

static void siftup_max(VM &vm, Root<Value> &h, uint32_t pos) {
    Root<Value> pnew(vm, VAL_NONE), pright(vm, VAL_NONE), pchild(vm, VAL_NONE);
    List *l = (List *)v_ptr(h.get());
    uint32_t endpos = l->size;
    if (pos >= endpos)
        return;
    uint32_t startpos = pos;
    pnew.rebind(l->items[pos]);
    uint32_t childpos = 2 * pos + 1;
    while (childpos < endpos) {
        uint32_t rightpos = childpos + 1;
        if (rightpos < endpos) {
            l = (List *)v_ptr(h.get());
            if (rightpos >= l->size || childpos >= l->size)
                break;
            pright.rebind(l->items[rightpos]);
            pchild.rebind(l->items[childpos]);
            if (pyl_cmp(vm, pright.get(), pchild.get()) != -1)
                childpos = rightpos;
        }
        l = (List *)v_ptr(h.get());
        if (pos >= l->size || childpos >= l->size)
            break;
        pchild.rebind(l->items[childpos]);
        heap_set(vm, h, pos, pchild.get());
        pos = childpos;
        childpos = 2 * pos + 1;
    }
    heap_set(vm, h, pos, pnew.get());
    siftdown_max(vm, h, startpos, pos);
}

Value n_heapify_max(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "heapify_max() missing argument");
    Root<Value> h(vm, PARG(0));
    heap_require(vm, h.get(), "heapify_max");
    int64_t n = (int64_t)((List *)v_ptr(h.get()))->size;
    for (int64_t i = n / 2 - 1; i >= 0; i--)
        siftup_max(vm, h, (uint32_t)i);
    return VAL_NONE;
}

Value n_heappop_max(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "heappop_max() missing argument");
    Root<Value> h(vm, PARG(0));
    heap_require(vm, h.get(), "heappop_max");
    List *l = (List *)v_ptr(h.get());
    if (l->size == 0)
        pyl_error(vm, EXC_INDEX, "index out of range");
    Root<Value> plast(vm, l->items[l->size - 1]);
    l->size--;
    if (l->size == 0)
        return plast.get();
    l = (List *)v_ptr(h.get());
    Root<Value> proot(vm, l->items[0]);
    heap_set(vm, h, 0, plast.get());
    siftup_max(vm, h, 0);
    return proot.get();
}

Value n_heapreplace_max(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "heapreplace_max() missing argument");
    Root<Value> h(vm, PARG(0)), px(vm, PARG(1));
    heap_require(vm, h.get(), "heapreplace_max");
    List *l = (List *)v_ptr(h.get());
    if (l->size == 0)
        pyl_error(vm, EXC_INDEX, "index out of range");
    Root<Value> proot(vm, l->items[0]);
    heap_set(vm, h, 0, px.get());
    siftup_max(vm, h, 0);
    return proot.get();
}


Value n_heapq_topn(VM &vm, uint32_t ab, int nargs, Handle<Dict>, bool largest) {
    if (nargs != 2)
        return VAL_NONE;
    int64_t n64 = 0;
    if (!v_as_int64(vm, PARG(0), &n64) || n64 <= 0)
        return VAL_NONE;
    Value itv = PARG(1);
    if (!(v_is_ptr(itv) && (v_ptr(itv)->tt == T_LIST || v_ptr(itv)->tt == T_TUPLE)))
        return VAL_NONE;
    GCObject *io = v_ptr(itv);
    const Value *items = io->tt == T_LIST ? ((List *)io)->items : ((Tuple *)io)->items;
    uint32_t m = io->tt == T_LIST ? ((List *)io)->size : ((Tuple *)io)->len;
    bool all_int = true, all_dbl = true;
    for (uint32_t i = 0; i < m; i++) {
        Value v = items[i];
        if (v_is_int(v)) {
            all_dbl = false;
        } else if (v_is_double(v)) {
            if (std::isnan(v_dbl(v)))
                return VAL_NONE;
            all_int = false;
        } else {
            return VAL_NONE;
        }
    }
    if (m == 0)
        return v_ptrv(pyl_new_list(vm));
    if (!all_int && !all_dbl)
        return VAL_NONE;
    uint32_t k = (n64 >= (int64_t)m) ? m : (uint32_t)n64;
    struct Ent {
        Value v;
        double k;
        uint32_t idx;
    };
    auto key = [&](Value v) -> double { return all_int ? (double)v_int(v) : v_dbl(v); };
    auto better = [largest](const Ent &a, const Ent &b) {
        if (largest)
            return a.k > b.k || (a.k == b.k && a.idx < b.idx);
        return a.k < b.k || (a.k == b.k && a.idx < b.idx);
    };
    std::vector<Ent> h;
    try {
        h.reserve(k);
        for (uint32_t i = 0; i < k; i++)
            h.push_back(Ent{items[i], key(items[i]), i});
        std::make_heap(h.begin(), h.end(), better);
        for (uint32_t i = k; i < m; i++) {
            Value v = items[i];
            double kv = key(v);
            bool rep = largest ? (kv > h[0].k) : (kv < h[0].k);
            if (rep) {
                std::pop_heap(h.begin(), h.end(), better);
                h.back() = Ent{v, kv, i};
                std::push_heap(h.begin(), h.end(), better);
            }
        }
        std::sort(h.begin(), h.end(), better);
    } catch (const std::bad_alloc &) {
        pyl_throw_oom(vm, (size_t)k * sizeof(Ent));
    }
    List *out = pyl_new_list_n(vm, k);
    for (uint32_t i = 0; i < k; i++)
        out->items[i] = h[i].v;
    out->size = k;
    if (gc_fill_barrier_needed(vm, (GCObject *)out))
        for (uint32_t i = 0; i < k; i++)
            gc_barrier(vm, (GCObject *)out, out->items[i]);
    return v_ptrv(out);
}
Value n_heapq_nlargest_fast(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    return n_heapq_topn(vm, ab, nargs, kw, true);
}
Value n_heapq_nsmallest_fast(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    return n_heapq_topn(vm, ab, nargs, kw, false);
}


} // namespace pyl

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

namespace {

// ---------------- 公共小工具 ----------------
static bool kw_get(VM &vm, Handle<Dict> kw, const char *name, Value *out) {
    if (!kw || !kw->elive)
        return false;
    Str *k = pyl_str_c(vm, name);
    return dict_get_str(vm, ::pyl::root_arg(vm, kw), k, out);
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

static Value n_bisect_left(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    int64_t lo = 0;
    bool has_hi = false;
    Root<Value> pa(vm, VAL_NONE), px(vm, VAL_NONE), phi(vm, VAL_NONE), pkey(vm, VAL_NONE);
    parse_bisect_args(vm, ab, nargs, kw, pa, px, &lo, phi, &has_hi, pkey);
    int64_t idx = bisect_index(vm, pa, px, lo, phi, has_hi, pkey, false);
    return pyl_int(vm, idx);
}

static Value n_bisect_right(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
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
        Value meth = pyl_getattr(vm, pa.get(), iname);
        Root<Value> pm(vm, meth);
        Value iv = pyl_int(vm, idx);
        Value args[2] = {iv, px.get()};
        pyl_call(vm, pm.get(), args, 2);
    }
    return VAL_NONE;
}

static Value n_insort_left(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    return do_insort(vm, ab, nargs, kw, false);
}
static Value n_insort_right(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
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

static Value n_heapify(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "heapify() missing argument");
    Root<Value> h(vm, PARG(0));
    heap_require(vm, h.get(), "heapify");
    int64_t n = (int64_t)((List *)v_ptr(h.get()))->size;
    for (int64_t i = n / 2 - 1; i >= 0; i--)
        siftup(vm, h, (uint32_t)i);
    return VAL_NONE;
}

static Value n_heappush(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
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

static Value n_heappop(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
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

static Value n_heappushpop(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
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

static Value n_heapreplace(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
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

static Value n_heapify_max(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "heapify_max() missing argument");
    Root<Value> h(vm, PARG(0));
    heap_require(vm, h.get(), "heapify_max");
    int64_t n = (int64_t)((List *)v_ptr(h.get()))->size;
    for (int64_t i = n / 2 - 1; i >= 0; i--)
        siftup_max(vm, h, (uint32_t)i);
    return VAL_NONE;
}

static Value n_heappop_max(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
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

static Value n_heapreplace_max(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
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

// ---------------- struct ----------------
struct StItem {
    char code;
    uint32_t size; // s/p/x: 总宽度；标量：单元字节数
    uint32_t off;
    bool width;
};
struct StFmt {
    bool native = true;
    bool big = false;
    std::vector<StItem> items;
    uint32_t size = 0;
    uint32_t nvalues = 0;
};

static bool st_host_le() {
    uint16_t x = 1;
    return *(const uint8_t *)&x == 1;
}
static uint32_t st_std_size(char c, bool native) {
    switch (c) {
    case 'b': case 'B': case 'c': case '?': return 1;
    case 'h': case 'H': case 'e': return 2;
    case 'i': case 'I': case 'f': return 4;
    case 'l': case 'L':
        if (native) {
#ifdef _WIN32
            return 4;
#else
            return 8;
#endif
        }
        return 4;
    case 'q': case 'Q': case 'd': return 8;
    case 'n': case 'N': case 'P': return 8;
    default: return 0;
    }
}
static bool st_valid_code(char c, bool native, uint32_t *sz) {
    if (c == 's' || c == 'p' || c == 'x') {
        *sz = 1;
        return true;
    }
    if ((c == 'n' || c == 'N' || c == 'P') && !native)
        return false;
    uint32_t s = st_std_size(c, native);
    if (!s)
        return false;
    *sz = s;
    return true;
}
static uint64_t st_align(uint64_t off, uint32_t a) {
    uint64_t r = off % a;
    return r ? off + (a - r) : off;
}
static void st_parse(VM &vm, Value fmtv, StFmt *out) {
    if (!(v_is_ptr(fmtv) && v_ptr(fmtv)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "struct format must be a string");
    Str *fs = (Str *)v_ptr(fmtv);
    const char *f = fs->data;
    uint32_t flen = fs->len;
    out->native = true;
    out->big = !st_host_le();
    out->items.clear();
    out->size = 0;
    out->nvalues = 0;
    uint32_t i = 0;
    if (flen > 0) {
        char m = f[0];
        if (m == '@' || m == '=' || m == '<' || m == '>' || m == '!') {
            i = 1;
            out->native = (m == '@');
            if (m == '@' || m == '=')
                out->big = !st_host_le();
            else
                out->big = (m == '>' || m == '!');
        }
    }
    constexpr uint64_t kMaxStructSize = 0x3FFFFFFFull;
    constexpr uint64_t kMaxStructItems = 1ull << 20;
    uint64_t off = 0;
    while (i < flen) {
        char ch = f[i];
        if (ch == ' ' || ch == '\t') {
            i++;
            continue;
        }
        uint64_t count = 0;
        bool seen = false;
        while (i < flen && f[i] >= '0' && f[i] <= '9') {
            uint64_t digit = (uint64_t)(f[i] - '0');
            if (count > (kMaxStructSize - digit) / 10ull)
                pyl_error(vm, EXC_VALUE, "struct format size overflow");
            count = count * 10ull + digit;
            i++;
            seen = true;
        }
        if (i >= flen)
            pyl_error(vm, EXC_VALUE, "bad struct format");
        char code = f[i++];
        uint32_t unit = 0;
        if (!st_valid_code(code, out->native, &unit))
            pyl_error(vm, EXC_VALUE, "bad struct format");
        if (code == 's' || code == 'p' || code == 'x') {
            uint64_t width = seen ? count : 1;
            if (width > kMaxStructSize || off > kMaxStructSize - width)
                pyl_error(vm, EXC_VALUE, "struct format size overflow");
            if (out->items.size() >= kMaxStructItems)
                pyl_error(vm, EXC_VALUE, "struct format too many items");
            out->items.push_back(StItem{code, (uint32_t)width, (uint32_t)off, true});
            off += width;
            if (code != 'x')
                out->nvalues++;
        } else {
            uint64_t rep = seen ? count : 1;
            if (rep > kMaxStructItems || out->items.size() + rep > kMaxStructItems)
                pyl_error(vm, EXC_VALUE, "struct format too many items");
            for (uint64_t k = 0; k < rep; k++) {
                uint64_t aligned = out->native ? st_align(off, unit) : off;
                if (aligned > kMaxStructSize || unit > kMaxStructSize - aligned)
                    pyl_error(vm, EXC_VALUE, "struct format size overflow");
                out->items.push_back(StItem{code, unit, (uint32_t)aligned, false});
                off = aligned + unit;
                out->nvalues++;
            }
        }
    }
    out->size = (uint32_t)off;
}
static void st_write_uint(uint8_t *dst, uint64_t v, uint32_t size, bool big) {
    for (uint32_t k = 0; k < size; k++) {
        uint32_t shift = big ? (size - 1 - k) * 8u : k * 8u;
        dst[k] = (uint8_t)((v >> shift) & 0xffu);
    }
}
static uint64_t st_read_uint(const uint8_t *src, uint32_t size, bool big) {
    uint64_t v = 0;
    for (uint32_t k = 0; k < size; k++) {
        uint32_t shift = big ? (size - 1 - k) * 8u : k * 8u;
        v |= ((uint64_t)src[k]) << shift;
    }
    return v;
}
static void st_pack_int(VM &vm, Value v, char code, uint32_t size, bool big, uint8_t *dst) {
    bool is_signed = (code == 'b' || code == 'h' || code == 'i' || code == 'l' || code == 'q' || code == 'n');
    Root<Value> pv(vm, v);
    bool neg = false;
    unsigned __int128 mag = 0;
    bool is_int = false;
    int64_t iv = 0;
    if (v_as_int64(vm, pv.get(), &iv)) {
        is_int = true;
        if (iv < 0) {
            neg = true;
            mag = (unsigned __int128)(-(iv + 1)) + 1;
        } else {
            mag = (unsigned __int128)(uint64_t)iv;
        }
    } else if (v_is_bigint(pv.get())) {
        BigInt *b = (BigInt *)v_ptr(pv.get());
        is_int = true;
        neg = b->neg != 0;
        if (b->len > 3)
            pyl_error(vm, EXC_VALUE, "argument out of range");
        unsigned __int128 m = 0;
        for (uint32_t k = b->len; k-- > 0;)
            m = (m << 30) | b->limbs[k];
        mag = m;
    }
    if (!is_int)
        pyl_error(vm, EXC_VALUE, "required argument is not an integer");
    uint32_t bits = size * 8u;
    unsigned __int128 val;
    if (is_signed) {
        unsigned __int128 maxpos = (((unsigned __int128)1) << (bits - 1)) - 1;
        unsigned __int128 maxneg = ((unsigned __int128)1) << (bits - 1);
        if (neg) {
            if (mag > maxneg)
                pyl_error(vm, EXC_VALUE, "argument out of range");
            val = (~mag + 1) & ((((unsigned __int128)1) << bits) - 1);
        } else {
            if (mag > maxpos)
                pyl_error(vm, EXC_VALUE, "argument out of range");
            val = mag;
        }
    } else {
        if (neg)
            pyl_error(vm, EXC_VALUE, "argument out of range");
        unsigned __int128 maxv = (((unsigned __int128)1) << bits) - 1;
        if (mag > maxv)
            pyl_error(vm, EXC_VALUE, "argument out of range");
        val = mag;
    }
    st_write_uint(dst, (uint64_t)val, size, big);
}
static double st_as_double(VM &vm, Value v) {
    double d;
    if (v_as_double_chk(vm, v, &d))
        return d;
    pyl_error(vm, EXC_TYPE, "must be real number, not '%s'", pyl_type_name(vm, v));
    return 0.0;
}
static uint16_t st_double_to_half(VM &vm, double x) {
    if (x != x)
        return 0x7e00;
    bool neg = std::signbit(x);
    uint16_t sign = neg ? 0x8000 : 0;
    double ax = std::fabs(x);
    if (std::isinf(ax))
        return (uint16_t)(sign | 0x7c00);
    uint64_t bits;
    memcpy(&bits, &ax, sizeof(bits));
    int exp = (int)((bits >> 52) & 0x7ffu);
    uint64_t mant = bits & 0xfffffffffffffull;
    if (exp == 0x7ff)
        return (uint16_t)(sign | 0x7c00);
    int e = exp - 1023;
    if (e > 15)
        pyl_error(vm, EXC_OVERFLOW, "float too large to pack with e format");
    if (e >= -14) {
        uint64_t m = mant >> 42;
        uint64_t rem = mant & ((1ull << 42) - 1);
        uint64_t half = 1ull << 41;
        if (rem > half || (rem == half && (m & 1)))
            m++;
        if (m == 1024) {
            m = 0;
            e++;
        }
        if (e > 15)
            pyl_error(vm, EXC_OVERFLOW, "float too large to pack with e format");
        return (uint16_t)(sign | ((uint32_t)(e + 15) << 10) | m);
    }
    int shift = -14 - e;
    int total = 42 + shift;
    uint64_t full = (1ull << 52) | mant;
    uint64_t m;
    if (total >= 63)
        m = 0;
    else {
        m = full >> total;
        uint64_t rem = full & ((1ull << total) - 1);
        uint64_t half = 1ull << (total - 1);
        if (rem > half || (rem == half && (m & 1)))
            m++;
    }
    if (m >= 1024) {
        m = 0;
        return (uint16_t)(sign | (1 << 10));
    }
    return (uint16_t)(sign | m);
}
static double st_half_to_double(uint16_t bits) {
    double sign = (bits & 0x8000) ? -1.0 : 1.0;
    uint32_t exp = (bits >> 10) & 0x1fu;
    uint32_t mant = bits & 0x3ffu;
    if (exp == 0) {
        if (mant == 0)
            return sign * 0.0;
        return sign * ((double)mant / 16777216.0);
    }
    if (exp == 31) {
        if (mant == 0)
            return sign * std::numeric_limits<double>::infinity();
        return std::numeric_limits<double>::quiet_NaN();
    }
    return sign * (1.0 + (double)mant / 1024.0) * std::pow(2.0, (int)exp - 15);
}
static void st_pack_float(VM &vm, Value v, char code, bool big, uint8_t *dst) {
    double d = st_as_double(vm, v);
    if (code == 'd') {
        uint64_t bits;
        memcpy(&bits, &d, 8);
        st_write_uint(dst, bits, 8, big);
    } else if (code == 'f') {
        float f = (float)d;
        if (std::isfinite(d) && std::isinf(f))
            pyl_error(vm, EXC_OVERFLOW, "float too large to pack with f format");
        uint32_t bits;
        memcpy(&bits, &f, 4);
        st_write_uint(dst, bits, 4, big);
    } else {
        uint16_t bits = st_double_to_half(vm, d);
        st_write_uint(dst, bits, 2, big);
    }
}
// format 解析缓存：按内容直接映射（线程局部，无 GC 引用：只存格式字节与 StFmt 标量/偏移）。
// struct.pack/unpack 高频传同一格式串（字面量）；命中免每次解析 + StItem vector 分配。
constexpr uint32_t ST_FMT_CACHE_N = 16;
struct StFmtCacheEntry {
    bool valid = false;
    uint64_t hash = 0;
    uint32_t len = 0;
    std::string fmt;
    std::shared_ptr<const StFmt> val;
};
static thread_local StFmtCacheEntry g_st_cache[ST_FMT_CACHE_N];
static thread_local std::vector<std::shared_ptr<const StFmt>> g_st_retired;
static std::shared_ptr<const StFmt> st_parse_cached(VM &vm, Value fmtv) {
    if (!(v_is_ptr(fmtv) && v_ptr(fmtv)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "struct format must be a string");
    Str *fs = (Str *)v_ptr(fmtv);
    uint64_t h = 1469598103934665603ull ^ (uint64_t)fs->len;
    for (uint32_t i = 0; i < fs->len; i++) {
        h ^= (uint8_t)fs->data[i];
        h *= 1099511628211ull;
    }
    StFmtCacheEntry &e = g_st_cache[h & (ST_FMT_CACHE_N - 1)];
    if (e.valid && e.val && e.hash == h && e.len == fs->len && (fs->len == 0 || memcmp(e.fmt.data(), fs->data, fs->len) == 0))
        return e.val;
    auto parsed = std::make_shared<StFmt>();
    st_parse(vm, fmtv, parsed.get());
    if (e.val) {
        g_st_retired.push_back(std::move(e.val));
        if (g_st_retired.size() > 64)
            g_st_retired.erase(g_st_retired.begin(), g_st_retired.begin() + 32);
    }
    e.hash = h;
    e.len = fs->len;
    e.fmt.assign(fs->data, fs->len);
    e.val = parsed;
    e.valid = true;
    return e.val;
}
// _heapq._nlargest_fast / _nsmallest_fast：精确 list/tuple 的纯 int/double 有界堆快路。
// 其余输入返回 None 交回 heapq.pyl 的通用实现（保留自定义 key/对象比较/生成器语义）。
static Value n_heapq_topn(VM &vm, uint32_t ab, int nargs, Handle<Dict>, bool largest) {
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
static Value n_heapq_nlargest_fast(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    return n_heapq_topn(vm, ab, nargs, kw, true);
}
static Value n_heapq_nsmallest_fast(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    return n_heapq_topn(vm, ab, nargs, kw, false);
}

static Value n_st_calcsize(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "calcsize() missing argument");
    std::shared_ptr<const StFmt> fm_ptr = st_parse_cached(vm, PARG(0));
    const StFmt &fm = *fm_ptr;
    return pyl_int(vm, (int64_t)fm.size);
}
static Value n_st_pack(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "pack() missing format");
    std::shared_ptr<const StFmt> fm_ptr = st_parse_cached(vm, PARG(0));
    const StFmt &fm = *fm_ptr;
    uint32_t got = (uint32_t)(nargs - 1);
    if (got != fm.nvalues)
        pyl_error(vm, EXC_VALUE, "pack expected %u items for packing (got %u)", fm.nvalues, got);
    // 小格式用栈缓冲（免 vector 堆分配）；大格式仍走 heap vector
    uint8_t stackbuf[64];
    std::vector<uint8_t> heapbuf;
    uint8_t *out = nullptr;
    if (fm.size <= sizeof(stackbuf)) {
        out = stackbuf;
        if (fm.size)
            memset(out, 0, fm.size);
    } else {
        heapbuf.assign(fm.size, 0);
        out = heapbuf.data();
    }
    uint32_t vi = 0;
    for (const StItem &it : fm.items) {
        if (it.code == 'x')
            continue;
        Value val = PARG(1 + vi);
        vi++;
        uint8_t *dst = out + it.off;
        switch (it.code) {
        case 's':
        case 'p': {
            if (!(v_is_ptr(val) && (v_ptr(val)->tt == T_BYTES || v_ptr(val)->tt == T_BYTEARRAY)))
                pyl_error(vm, EXC_VALUE, "argument for '%c' must be a bytes-like object", it.code);
            const uint8_t *bp = v_bl_data(val);
            uint32_t bn = v_bl_len(val);
            if (it.code == 's') {
                uint32_t cp = bn < it.size ? bn : it.size;
                if (cp)
                    memcpy(dst, bp, cp);
            } else {
                if (it.size == 0)
                    break;
                uint32_t limit = it.size - 1;
                uint32_t cp = bn < limit ? bn : limit;
                dst[0] = (uint8_t)(cp > 255 ? 255 : cp);
                if (cp)
                    memcpy(dst + 1, bp, cp);
            }
            break;
        }
        case 'c': {
            if (!(v_is_ptr(val) && (v_ptr(val)->tt == T_BYTES || v_ptr(val)->tt == T_BYTEARRAY)) ||
                v_bl_len(val) != 1)
                pyl_error(vm, EXC_VALUE, "char format requires a bytes object of length 1");
            dst[0] = v_bl_data(val)[0];
            break;
        }
        case '?': {
            bool t = pyl_truthy(vm, val);
            dst[0] = t ? 1 : 0;
            break;
        }
        case 'e':
        case 'f':
        case 'd':
            st_pack_float(vm, val, it.code, fm.big, dst);
            break;
        default:
            st_pack_int(vm, val, it.code, it.size, fm.big, dst);
            break;
        }
    }
    return v_ptrv(pyl_new_bytes(vm, out, fm.size));
}
static Value st_unpack_common(VM &vm, uint32_t ab, int nargs, bool from, bool exact) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "unpack() missing argument");
    std::shared_ptr<const StFmt> fm_ptr = st_parse_cached(vm, PARG(0));
    const StFmt &fm = *fm_ptr;
    Root<Value> pb(vm, PARG(1));
    Value bv = pb.get();
    if (!(v_is_ptr(bv) && (v_ptr(bv)->tt == T_BYTES || v_ptr(bv)->tt == T_BYTEARRAY)))
        pyl_error(vm, EXC_TYPE, "a bytes-like object is required");
    int64_t offset = 0;
    if (from && nargs >= 3) {
        if (!v_as_int64(vm, PARG(2), &offset))
            pyl_error(vm, EXC_TYPE, "offset must be integer");
    }
    if (offset < 0)
        pyl_error(vm, EXC_VALUE, "offset must be non-negative");
    uint32_t blen = v_bl_len(pb.get());
    if (exact) {
        if ((uint64_t)blen != fm.size)
            pyl_error(vm, EXC_VALUE, "unpack requires a buffer of %u bytes", fm.size);
    } else if ((uint64_t)offset + fm.size > blen) {
        pyl_error(vm, EXC_VALUE, "unpack requires a buffer of %u bytes", fm.size);
    }
    RootScope scope(vm);
    uint32_t small_slots[16];
    std::vector<uint32_t> slots;
    uint32_t nslots = 0;
    auto slot_push = [&](uint32_t idx) {
        if (slots.empty() && nslots < 16) {
            small_slots[nslots] = idx;
        } else {
            if (slots.empty())
                slots.assign(small_slots, small_slots + nslots);
            slots.push_back(idx);
        }
        nslots++;
    };
    for (const StItem &it : fm.items) {
        if (it.code == 'x')
            continue;
        uint32_t pos = (uint32_t)offset + it.off;
        const uint8_t *bp = v_bl_data(pb.get());
        uint32_t bsize = v_bl_len(pb.get());
        Value v = VAL_NONE;
        switch (it.code) {
        case 's': {
            uint32_t n = it.size;
            if (pos + n > bsize)
                n = pos <= bsize ? bsize - pos : 0;
            if (n) {
                std::vector<uint8_t> tmp(bp + pos, bp + pos + n);
                v = v_ptrv(pyl_new_bytes(vm, tmp.data(), n));
            } else {
                v = v_ptrv(pyl_new_bytes(vm, nullptr, 0));
            }
            break;
        }
        case 'p': {
            if (it.size == 0) {
                v = v_ptrv(pyl_new_bytes(vm, nullptr, 0));
                break;
            }
            uint32_t ln = pos < bsize ? bp[pos] : 0;
            if (ln > it.size - 1)
                ln = it.size - 1;
            if (pos + 1 + ln > bsize)
                ln = 0;
            if (ln) {
                std::vector<uint8_t> tmp(bp + pos + 1, bp + pos + 1 + ln);
                v = v_ptrv(pyl_new_bytes(vm, tmp.data(), ln));
            } else {
                v = v_ptrv(pyl_new_bytes(vm, nullptr, 0));
            }
            break;
        }
        case 'c': {
            uint8_t b = bp[pos];
            v = v_ptrv(pyl_new_bytes(vm, &b, 1));
            break;
        }
        case '?':
            v = bp[pos] != 0 ? VAL_TRUE : VAL_FALSE;
            break;
        case 'e': {
            uint16_t bits = (uint16_t)st_read_uint(bp + pos, 2, fm.big);
            v = pyl_float(vm, st_half_to_double(bits));
            break;
        }
        case 'f': {
            uint32_t bits = (uint32_t)st_read_uint(bp + pos, 4, fm.big);
            float f;
            memcpy(&f, &bits, 4);
            v = pyl_float(vm, (double)f);
            break;
        }
        case 'd': {
            uint64_t bits = st_read_uint(bp + pos, 8, fm.big);
            double d;
            memcpy(&d, &bits, 8);
            v = pyl_float(vm, d);
            break;
        }
        default: {
            uint64_t raw = st_read_uint(bp + pos, it.size, fm.big);
            bool is_signed =
                (it.code == 'b' || it.code == 'h' || it.code == 'i' || it.code == 'l' || it.code == 'q' ||
                 it.code == 'n');
            if (is_signed) {
                int64_t sv;
                if (it.size == 8) {
                    sv = (int64_t)raw;
                } else {
                    uint64_t signbit = 1ull << (it.size * 8u - 1u);
                    if (raw & signbit)
                        raw |= ~((signbit << 1) - 1);
                    sv = (int64_t)raw;
                }
                v = pyl_int(vm, sv);
            } else {
                if (raw <= (uint64_t)INT64_MAX)
                    v = pyl_int(vm, (int64_t)raw);
                else
                    v = v_ptrv(bi_from_u64(vm, raw));
            }
            break;
        }
        }
        slot_push(scope.slot(v).idx);
    }
    uint32_t n = nslots;
    if (n == 0)
        return v_ptrv(pyl_new_tuple(vm, nullptr, 0));
    const uint32_t *sl = slots.empty() ? small_slots : slots.data();
    Tuple *tp = pyl_new_tuple_n(vm, n);
    Root<Tuple> rt(vm, tp);
    NoGCGuard ng(vm);
    Tuple *t = rt.raw(ng);
    for (uint32_t i = 0; i < n; i++) {
        Value v = vm.co->roots[sl[i]];
        t->items[i] = v;
        if (v_is_ptr(v))
            gc_barrier(vm, (GCObject *)t, v);
    }
    t->len = n;
    t->hash_ok = 0;
    t->hash = 0;
    return v_ptrv(t);
}
static Value n_st_unpack(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    return st_unpack_common(vm, ab, nargs, false, true);
}
static Value n_st_unpack_from(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    return st_unpack_common(vm, ab, nargs, true, false);
}

} // namespace

void rt_register_perf_kernels(VM &vm) {
    {
        Module *bm = stdlib_new_module(vm, "_bisect");
        stdlib_mod_fn(vm, bm, "bisect_left", n_bisect_left);
        stdlib_mod_fn(vm, bm, "bisect_right", n_bisect_right);
        stdlib_mod_fn(vm, bm, "insort_left", n_insort_left);
        stdlib_mod_fn(vm, bm, "insort_right", n_insort_right);
    }
    {
        Module *hm = stdlib_new_module(vm, "_heapq");
        stdlib_mod_fn(vm, hm, "heapify", n_heapify);
        stdlib_mod_fn(vm, hm, "heappush", n_heappush);
        stdlib_mod_fn(vm, hm, "heappop", n_heappop);
        stdlib_mod_fn(vm, hm, "heappushpop", n_heappushpop);
        stdlib_mod_fn(vm, hm, "heapreplace", n_heapreplace);
        stdlib_mod_fn(vm, hm, "heapify_max", n_heapify_max);
        stdlib_mod_fn(vm, hm, "heappop_max", n_heappop_max);
        stdlib_mod_fn(vm, hm, "heapreplace_max", n_heapreplace_max);
        stdlib_mod_fn(vm, hm, "_nlargest_fast", n_heapq_nlargest_fast);
        stdlib_mod_fn(vm, hm, "_nsmallest_fast", n_heapq_nsmallest_fast);
    }
    {
        Module *sm = stdlib_new_module(vm, "_struct");
        stdlib_mod_fn(vm, sm, "calcsize", n_st_calcsize);
        stdlib_mod_fn(vm, sm, "pack", n_st_pack);
        stdlib_mod_fn(vm, sm, "unpack", n_st_unpack);
        stdlib_mod_fn(vm, sm, "unpack_from", n_st_unpack_from);
    }
}

} // namespace pyl

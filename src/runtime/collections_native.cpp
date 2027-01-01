// collections_native.cpp — collections.deque / collections.defaultdict 原生类型
//
// 两类均为非移动原生对象（GC 遍历经 gc.cpp 注册）：deque 用 2 的幂环形缓冲，
// defaultdict 持有底层 Dict + default_factory（子类实例经 T_INSTANCE 载荷代理，
// 由 methods_misc.cpp 的内建继承槽位框架转发）。

#include "methods_internal.h"
#include <algorithm>
#include <string>
#include <vector>

namespace pyl {

// ================================ deque ================================

static Deque *deque_of(VM &vm, Value self, const char *who) {
    Value p = pyl_payload(vm, self, PK_DEQUE);
    if (!(v_is_ptr(p) && v_ptr(p)->tt == T_DEQUE))
        pyl_error(vm, EXC_TYPE, "descriptor '%s' for 'deque' objects doesn't apply to a '%s' object", who,
                  pyl_type_name(vm, self));
    return (Deque *)v_ptr(p);
}
static inline Deque *deque_self(VM &vm, Value self, const char *who) {
    if (v_is_ptr(self) && v_ptr(self)->tt == T_DEQUE)
        return (Deque *)v_ptr(self);
    return deque_of(vm, self, who);
}

static void deque_reserve(VM &vm, Deque *dq, uint32_t need) {
    if (need <= dq->cap)
        return;
    uint32_t ncap = dq->cap ? dq->cap : 8;
    while (ncap < need) {
        if (ncap > 0x40000000u)
            pyl_error(vm, EXC_OVERFLOW, "deque too large");
        ncap *= 2;
    }
    Value *nb = (Value *)gc_block_alloc_checked(vm, (size_t)ncap * sizeof(Value));
    if (dq->size && dq->items) {
        uint32_t mask = dq->cap - 1;
        for (uint32_t i = 0; i < dq->size; i++)
            nb[i] = dq->items[(dq->head + i) & mask];
    }
    if (dq->items) {
        gc_payload_sub(vm, (size_t)dq->cap * sizeof(Value));
        gc_block_free(vm, dq->items, (size_t)dq->cap * sizeof(Value));
    }
    dq->items = nb;
    dq->cap = ncap;
    dq->head = 0;
    gc_payload_add(vm, (size_t)ncap * sizeof(Value));
}

static void deque_drop_front(Deque *dq) {
    if (!dq->size || !dq->cap)
        return;
    uint32_t mask = dq->cap - 1;
    dq->items[dq->head] = VAL_UNDEF;
    dq->head = (dq->head + 1) & mask;
    dq->size--;
    if (dq->size == 0)
        dq->head = 0;
}

static void deque_drop_back(Deque *dq) {
    if (!dq->size || !dq->cap)
        return;
    uint32_t mask = dq->cap - 1;
    uint32_t idx = (dq->head + dq->size - 1) & mask;
    dq->items[idx] = VAL_UNDEF;
    dq->size--;
    if (dq->size == 0)
        dq->head = 0;
}

static void deque_push_back(VM &vm, Deque *dq, Value v) {
    if (dq->maxlen == 0)
        return;
    if (dq->maxlen > 0 && (int64_t)dq->size >= dq->maxlen)
        deque_drop_front(dq);
    if (dq->size == dq->cap)
        deque_reserve(vm, dq, dq->size + 1);
    uint32_t mask = dq->cap - 1;
    dq->items[(dq->head + dq->size) & mask] = v;
    dq->size++;
    if (v_is_ptr(v))
        gc_barrier(vm, (GCObject *)dq, v);
}

static void deque_push_front(VM &vm, Deque *dq, Value v) {
    if (dq->maxlen == 0)
        return;
    if (dq->maxlen > 0 && (int64_t)dq->size >= dq->maxlen)
        deque_drop_back(dq);
    if (dq->size == dq->cap)
        deque_reserve(vm, dq, dq->size + 1);
    uint32_t mask = dq->cap - 1;
    dq->head = (dq->head - 1u) & mask;
    dq->items[dq->head] = v;
    dq->size++;
    if (v_is_ptr(v))
        gc_barrier(vm, (GCObject *)dq, v);
}

static inline Value deque_at(const Deque *dq, uint32_t i) {
    uint32_t mask = dq->cap - 1;
    return dq->items[(dq->head + i) & mask];
}

Value pyl_deque_getitem(VM &vm, Value self, Value key) {
    Root<Value> pself(vm, self);
    int64_t idx;
    if (!v_as_int64(vm, key, &idx))
        pyl_error(vm, EXC_TYPE, "sequence index must be integer, not '%s'", pyl_type_name(vm, key));
    Deque *dq = deque_of(vm, pself.get(), "__getitem__");
    if (idx < 0)
        idx += (int64_t)dq->size;
    if (idx < 0 || idx >= (int64_t)dq->size)
        pyl_error(vm, EXC_INDEX, "deque index out of range");
    return deque_at(dq, (uint32_t)idx);
}

void pyl_deque_setitem(VM &vm, Value self, Value key, Value val) {
    Root<Value> pself(vm, self);
    Root<Value> pval(vm, val);
    int64_t idx;
    if (!v_as_int64(vm, key, &idx))
        pyl_error(vm, EXC_TYPE, "sequence index must be integer, not '%s'", pyl_type_name(vm, key));
    Deque *dq = deque_of(vm, pself.get(), "__setitem__");
    if (idx < 0)
        idx += (int64_t)dq->size;
    if (idx < 0 || idx >= (int64_t)dq->size)
        pyl_error(vm, EXC_INDEX, "deque index out of range");
    uint32_t mask = dq->cap - 1;
    uint32_t pos = (dq->head + (uint32_t)idx) & mask;
    dq->items[pos] = pval.get();
    gc_barrier(vm, (GCObject *)dq, pval.get());
}

void pyl_deque_delitem(VM &vm, Value self, Value key) {
    Root<Value> pself(vm, self);
    int64_t idx;
    if (!v_as_int64(vm, key, &idx))
        pyl_error(vm, EXC_TYPE, "sequence index must be integer, not '%s'", pyl_type_name(vm, key));
    Deque *dq = deque_of(vm, pself.get(), "__delitem__");
    if (idx < 0)
        idx += (int64_t)dq->size;
    if (idx < 0 || idx >= (int64_t)dq->size)
        pyl_error(vm, EXC_INDEX, "deque index out of range");
    uint32_t mask = dq->cap - 1;
    uint32_t at = (uint32_t)idx;
    for (uint32_t j = at; j + 1 < dq->size; j++)
        dq->items[(dq->head + j) & mask] = dq->items[(dq->head + j + 1) & mask];
    uint32_t last = (dq->head + dq->size - 1) & mask;
    dq->items[last] = VAL_UNDEF;
    dq->size--;
    if (dq->size == 0)
        dq->head = 0;
    gc_barrier_holder(vm, (GCObject *)dq);
}

static void deque_reverse_range(Deque *dq, uint32_t lo, uint32_t hi) {
    if (hi <= lo || hi - lo < 2)
        return;
    uint32_t mask = dq->cap - 1;
    uint32_t i = lo, j = hi - 1;
    while (i < j) {
        uint32_t pi = (dq->head + i) & mask;
        uint32_t pj = (dq->head + j) & mask;
        Value t = dq->items[pi];
        dq->items[pi] = dq->items[pj];
        dq->items[pj] = t;
        i++;
        j--;
    }
}

static void deque_reverse_inplace(Deque *dq) {
    deque_reverse_range(dq, 0, dq->size);
}

Value pyl_deque_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "deque expected at most 2 arguments, got %d", nargs);
    if (nargs == 0 && (!kw || !kw->elive)) { // 无参常见形态：直建空 deque，免参数/根槽/IterGuard
        Deque *dq = (Deque *)gc_alloc(vm, T_DEQUE, sizeof(Deque));
        dq->items = nullptr;
        dq->cap = 0;
        dq->head = 0;
        dq->size = 0;
        dq->maxlen = -1;
        return v_ptrv(dq);
    }
    int64_t maxlen = -1;
    bool have_pos_max = false;
    if (nargs >= 2) {
        Value mv = vm.co->vs.slots[args_base + 1];
        if (!v_is_none(mv)) {
            if (!v_as_int64(vm, mv, &maxlen))
                pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, mv));
            if (maxlen < 0)
                pyl_error(vm, EXC_VALUE, "maxlen must be non-negative");
        }
        have_pos_max = true;
    }
    if (kw && kw->elive) {
        Root<Value> pmk(vm, v_ptrv(pyl_str_c(vm, "maxlen")));
        Value mv;
        if (dict_get(vm, kw, pmk.get(), &mv)) {
            if (have_pos_max)
                pyl_error(vm, EXC_TYPE, "deque() got multiple values for argument 'maxlen'");
            if (!v_is_none(mv)) {
                if (!v_as_int64(vm, mv, &maxlen))
                    pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, mv));
                if (maxlen < 0)
                    pyl_error(vm, EXC_VALUE, "maxlen must be non-negative");
            }
            have_pos_max = true;
        }
        for (uint32_t i = 0; i < kw->esize; i++) {
            Value k = kw->entries[i].k;
            if (k == VAL_UNDEF)
                continue;
            if (!(v_is_ptr(k) && v_ptr(k)->tt == T_STR) || !str_eq((Str *)v_ptr(k), (Str *)v_ptr(pmk.get())))
                pyl_error(vm, EXC_TYPE, "deque() got an unexpected keyword argument '%s'",
                          v_is_ptr(k) && v_ptr(k)->tt == T_STR ? ((Str *)v_ptr(k))->data : "?");
        }
    }
    Deque *dq = (Deque *)gc_alloc(vm, T_DEQUE, sizeof(Deque));
    dq->items = nullptr;
    dq->cap = 0;
    dq->head = 0;
    dq->size = 0;
    dq->maxlen = maxlen;
    Root<Value> pself(vm, v_ptrv(dq));
    if (nargs >= 1) {
        Value it = vm.co->vs.slots[args_base];
        if (!v_is_none(it)) {
            IterGuard ig(vm, it);
            Value v;
            while (true) {
                if (!ig.next(&v))
                    break;
                Deque *d = (Deque *)v_ptr(pself.get());
                deque_push_back(vm, d, ig.pelem.get());
            }
        }
    }
    return pself.get();
}

static Value m_deque_append(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "deque.append() takes exactly one argument (%d given)", nargs > 0 ? nargs - 1 : 0);
    Deque *dq = deque_self(vm, MSELF, "append");
    deque_push_back(vm, dq, MARG(1));
    return VAL_NONE;
}

static Value m_deque_appendleft(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "deque.appendleft() takes exactly one argument (%d given)", nargs > 0 ? nargs - 1 : 0);
    Deque *dq = deque_self(vm, MSELF, "appendleft");
    deque_push_front(vm, dq, MARG(1));
    return VAL_NONE;
}

static Value m_deque_pop(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    Deque *dq = deque_self(vm, MSELF, "pop");
    if (!dq->size)
        pyl_error(vm, EXC_INDEX, "pop from an empty deque");
    uint32_t mask = dq->cap - 1;
    uint32_t idx = (dq->head + dq->size - 1) & mask;
    Value v = dq->items[idx];
    dq->items[idx] = VAL_UNDEF;
    dq->size--;
    if (dq->size == 0)
        dq->head = 0;
    return v;
}

static Value m_deque_popleft(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    Deque *dq = deque_self(vm, MSELF, "popleft");
    if (!dq->size)
        pyl_error(vm, EXC_INDEX, "pop from an empty deque");
    uint32_t mask = dq->cap - 1;
    Value v = dq->items[dq->head];
    dq->items[dq->head] = VAL_UNDEF;
    dq->head = (dq->head + 1) & mask;
    dq->size--;
    if (dq->size == 0)
        dq->head = 0;
    return v;
}

static Value m_deque_extend(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "deque.extend() takes exactly one argument (%d given)", nargs > 0 ? nargs - 1 : 0);
    Root<Value> pself(vm, pyl_payload(vm, MSELF, PK_DEQUE));
    deque_of(vm, pself.get(), "extend");
    IterGuard ig(vm, MARG(1));
    Value v;
    while (true) {
        if (!ig.next(&v))
            break;
        Deque *dq = (Deque *)v_ptr(pself.get());
        deque_push_back(vm, dq, ig.pelem.get());
    }
    return VAL_NONE;
}

static Value m_deque_extendleft(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "deque.extendleft() takes exactly one argument (%d given)", nargs > 0 ? nargs - 1 : 0);
    Root<Value> pself(vm, pyl_payload(vm, MSELF, PK_DEQUE));
    deque_of(vm, pself.get(), "extendleft");
    IterGuard ig(vm, MARG(1));
    Value v;
    while (true) {
        if (!ig.next(&v))
            break;
        Deque *dq = (Deque *)v_ptr(pself.get());
        deque_push_front(vm, dq, ig.pelem.get());
    }
    return VAL_NONE;
}

static Value m_deque_rotate(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "deque.rotate() takes at most one argument (%d given)", nargs - 1);
    int64_t n = 1;
    if (nargs == 2) {
        Value nv = MARG(1);
        if (!v_as_int64(vm, nv, &n))
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, nv));
    }
    Deque *dq = deque_of(vm, MSELF, "rotate");
    if (dq->size <= 1)
        return VAL_NONE;
    int64_t k = n % (int64_t)dq->size;
    if (k < 0)
        k += (int64_t)dq->size;
    if (k) {
        uint32_t uk = (uint32_t)k;
        uint32_t mask = dq->cap - 1u;
        if (dq->size == dq->cap) {
            dq->head = (dq->head - uk) & mask;
        } else if (uk <= dq->size - uk) {
            for (uint32_t i = 0; i < uk; i++) {
                uint32_t nh = (dq->head - 1u) & mask;
                uint32_t tail = (dq->head + dq->size - 1u) & mask;
                dq->items[nh] = dq->items[tail];
                dq->items[tail] = VAL_NONE;
                dq->head = nh;
            }
        } else {
            uint32_t left = dq->size - uk;
            for (uint32_t i = 0; i < left; i++) {
                uint32_t tail_next = (dq->head + dq->size) & mask;
                dq->items[tail_next] = dq->items[dq->head];
                dq->items[dq->head] = VAL_NONE;
                dq->head = (dq->head + 1u) & mask;
            }
        }
        gc_barrier_holder(vm, (GCObject *)dq);
    }
    return VAL_NONE;
}

static Value m_deque_reverse(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    Deque *dq = deque_of(vm, MSELF, "reverse");
    deque_reverse_inplace(dq);
    return VAL_NONE;
}

static Value m_deque_clear(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    Deque *dq = deque_of(vm, MSELF, "clear");
    if (dq->cap) {
        uint32_t mask = dq->cap - 1;
        for (uint32_t i = 0; i < dq->size; i++)
            dq->items[(dq->head + i) & mask] = VAL_UNDEF;
    }
    dq->head = 0;
    dq->size = 0;
    return VAL_NONE;
}

static int64_t deque_find(VM &vm, Value self, Value target, int64_t start, int64_t stop, bool stop_given) {
    Root<Value> pself(vm, self);
    Root<Value> ptgt(vm, target);
    Deque *dq = deque_of(vm, pself.get(), "index");
    int64_t n = (int64_t)dq->size;
    if (start < 0) {
        start += n;
        if (start < 0)
            start = 0;
    }
    if (!stop_given)
        stop = n;
    else if (stop < 0) {
        stop += n;
        if (stop < 0)
            stop = 0;
    }
    if (stop > n)
        stop = n;
    if (start > n)
        start = n;
    for (int64_t i = start; i < stop; i++) {
        dq = (Deque *)v_ptr(pself.get());
        if (i >= (int64_t)dq->size)
            break;
        Value elem = deque_at(dq, (uint32_t)i);
        Root<Value> pe(vm, elem);
        if (pyl_eq(vm, pe.get(), ptgt.get()))
            return i;
    }
    return -1;
}

static Value m_deque_count(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "deque.count() takes exactly one argument (%d given)", nargs > 0 ? nargs - 1 : 0);
    Root<Value> pself(vm, pyl_payload(vm, MSELF, PK_DEQUE));
    Root<Value> ptgt(vm, MARG(1));
    deque_of(vm, pself.get(), "count");
    int64_t cnt = 0;
    for (uint32_t i = 0;; i++) {
        Deque *dq = (Deque *)v_ptr(pself.get());
        if (i >= dq->size)
            break;
        Value elem = deque_at(dq, i);
        Root<Value> pe(vm, elem);
        if (pyl_eq(vm, pe.get(), ptgt.get()))
            cnt++;
    }
    return pyl_int(vm, cnt);
}

static Value m_deque_index(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2 || nargs > 4)
        pyl_error(vm, EXC_TYPE, "deque.index() takes 1 to 3 arguments (%d given)", nargs > 0 ? nargs - 1 : 0);
    int64_t start = 0, stop = 0;
    bool stop_given = nargs >= 4;
    if (nargs >= 3) {
        Value sv = MARG(2);
        if (!v_as_int64(vm, sv, &start))
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, sv));
    }
    if (stop_given) {
        Value ev = MARG(3);
        if (!v_as_int64(vm, ev, &stop))
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, ev));
    }
    int64_t pos = deque_find(vm, pyl_payload(vm, MSELF, PK_DEQUE), MARG(1), start, stop, stop_given);
    if (pos < 0)
        pyl_error(vm, EXC_VALUE, "deque.index(x): x not in deque");
    return pyl_int(vm, pos);
}

static Value m_deque_remove(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "deque.remove() takes exactly one argument (%d given)", nargs > 0 ? nargs - 1 : 0);
    Root<Value> pself(vm, pyl_payload(vm, MSELF, PK_DEQUE));
    int64_t pos = deque_find(vm, pself.get(), MARG(1), 0, 0, false);
    if (pos < 0)
        pyl_error(vm, EXC_VALUE, "deque.remove(x): x not in deque");
    Deque *dq = (Deque *)v_ptr(pself.get());
    if ((uint64_t)pos >= dq->size || dq->cap == 0)
        return VAL_NONE;
    uint32_t mask = dq->cap - 1;
    for (uint32_t j = (uint32_t)pos; j + 1 < dq->size; j++)
        dq->items[(dq->head + j) & mask] = dq->items[(dq->head + j + 1) & mask];
    uint32_t last = (dq->head + dq->size - 1) & mask;
    dq->items[last] = VAL_UNDEF;
    dq->size--;
    if (dq->size == 0)
        dq->head = 0;
    gc_barrier_holder(vm, (GCObject *)dq);
    return VAL_NONE;
}

static Value m_deque_insert(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 3)
        pyl_error(vm, EXC_TYPE, "deque.insert() takes exactly two arguments (%d given)", nargs > 0 ? nargs - 1 : 0);
    int64_t idx;
    Value iv = MARG(1);
    if (!v_as_int64(vm, iv, &idx))
        pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, iv));
    Root<Value> pself(vm, pyl_payload(vm, MSELF, PK_DEQUE));
    Deque *dq = deque_of(vm, pself.get(), "insert");
    if (dq->maxlen >= 0 && (int64_t)dq->size >= dq->maxlen)
        pyl_error(vm, EXC_INDEX, "deque already at its maximum size");
    if (dq->maxlen == 0)
        return VAL_NONE;
    int64_t n = (int64_t)dq->size;
    if (idx < 0) {
        idx += n;
        if (idx < 0)
            idx = 0;
    }
    if (idx > n)
        idx = n;
    if (dq->size == dq->cap)
        deque_reserve(vm, dq, dq->size + 1);
    uint32_t mask = dq->cap - 1;
    for (uint32_t j = dq->size; j > (uint32_t)idx; j--)
        dq->items[(dq->head + j) & mask] = dq->items[(dq->head + j - 1) & mask];
    Value x = MARG(2);
    dq->items[(dq->head + (uint32_t)idx) & mask] = x;
    dq->size++;
    gc_barrier(vm, (GCObject *)dq, x);
    gc_barrier_holder(vm, (GCObject *)dq);
    return VAL_NONE;
}

static Value m_deque_copy(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    Root<Value> pself(vm, pyl_payload(vm, MSELF, PK_DEQUE));
    Deque *src = deque_of(vm, pself.get(), "copy");
    Deque *dst = (Deque *)gc_alloc(vm, T_DEQUE, sizeof(Deque));
    dst->items = nullptr;
    dst->cap = 0;
    dst->head = 0;
    dst->size = 0;
    dst->maxlen = src->maxlen;
    Root<Value> pdst(vm, v_ptrv(dst));
    for (uint32_t i = 0;; i++) {
        Deque *s = (Deque *)v_ptr(pself.get());
        if (i >= s->size)
            break;
        Value v = deque_at(s, i);
        deque_push_back(vm, (Deque *)v_ptr(pdst.get()), v);
    }
    return pdst.get();
}

Str *pyl_deque_repr(VM &vm, Value v) {
    Root<Value> pself(vm, v);
    Deque *dq = deque_of(vm, pself.get(), "__repr__");
    std::string s = "deque([";
    uint32_t n0 = dq->size;
    bool first = true;
    for (uint32_t i = 0; i < n0; i++) {
        Deque *d = (Deque *)v_ptr(pself.get());
        if (i >= d->size)
            break;
        if (!first)
            s += ", ";
        first = false;
        Value elem = deque_at(d, i);
        Root<Value> pe(vm, elem);
        Str *r = pyl_repr(vm, pe.get());
        s.append(r->data, r->len);
    }
    s += "]";
    Deque *d = (Deque *)v_ptr(pself.get());
    if (d->maxlen >= 0) {
        s += ", maxlen=";
        s += std::to_string((long long)d->maxlen);
    }
    s += ")";
    return pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
}

// ================================ defaultdict ================================

static DefaultDict *dd_of(VM &vm, Value self, const char *who) {
    Value p = pyl_payload(vm, self, PK_DEFAULTDICT);
    if (!(v_is_ptr(p) && v_ptr(p)->tt == T_DEFAULTDICT))
        pyl_error(vm, EXC_TYPE, "descriptor '%s' for 'defaultdict' objects doesn't apply to a '%s' object", who,
                  pyl_type_name(vm, self));
    return (DefaultDict *)v_ptr(p);
}

static DefaultDict *new_defaultdict_raw(VM &vm) {
    DefaultDict *dd = (DefaultDict *)gc_alloc(vm, T_DEFAULTDICT, sizeof(DefaultDict));
    dd->d = nullptr;
    dd->default_factory = VAL_NONE;
    dd->d = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject *)dd, v_ptrv(dd->d));
    return dd;
}

DefaultDict *pyl_new_defaultdict(VM &vm) { return new_defaultdict_raw(vm); }

// 映射源归一化：dict / defaultdict / 对应子类实例 → 底层 Dict*（其余返回 nullptr）
static Dict *dd_source_dict(VM &vm, Value v) {
    if (!v_is_ptr(v))
        return nullptr;
    GCObject *o = v_ptr(v);
    if (o->tt == T_DICT)
        return (Dict *)o;
    if (o->tt == T_DEFAULTDICT)
        return ((DefaultDict *)o)->d;
    if (o->tt == T_INSTANCE) {
        Instance *in = (Instance *)o;
        if (in->type->payload_kind == PK_DICT || in->type->payload_kind == PK_DEFAULTDICT) {
            Value pl = inst_payload(in);
            if (pl != VAL_UNDEF)
                return dd_source_dict(vm, pl);
        }
    }
    return nullptr;
}

static void dd_update_dict(VM &vm, Value target, Dict *src) {
    Root<Value> ptarget(vm, target);
    Root<Value> psrc(vm, v_ptrv(src));
    for (uint32_t i = 0;; i++) {
        Dict *s = (Dict *)v_ptr(psrc.get());
        if (!s->entries || i >= s->esize)
            break;
        if (s->entries[i].k == VAL_UNDEF)
            continue;
        Value k = s->entries[i].k, v = s->entries[i].v;
        Root<Value> pk(vm, k), pv(vm, v);
        DefaultDict *dd = dd_of(vm, ptarget.get(), "update");
        dict_set(vm, ::pyl::root_arg(vm, dd->d), pk.get(), pv.get());
    }
}

static void dd_update_mapping(VM &vm, Value target, Value mapping) {
    Dict *src = dd_source_dict(vm, mapping);
    if (src) {
        dd_update_dict(vm, target, src);
        return;
    }
    Root<Value> ptarget(vm, target);
    IterGuard ig(vm, mapping);
    Value kv;
    while (true) {
        if (!ig.next(&kv))
            break;
        Value k = VAL_UNDEF, v = VAL_UNDEF;
        if (v_is_ptr(kv) && v_ptr(kv)->tt == T_TUPLE && ((Tuple *)v_ptr(kv))->len == 2) {
            Tuple *t = (Tuple *)v_ptr(kv);
            k = t->items[0];
            v = t->items[1];
        } else if (v_is_ptr(kv) && v_ptr(kv)->tt == T_LIST && ((List *)v_ptr(kv))->size == 2) {
            List *l = (List *)v_ptr(kv);
            k = l->items[0];
            v = l->items[1];
        } else {
            IterGuard ig2(vm, kv);
            Value extra;
            if (!ig2.next(&k))
                pyl_error(vm, EXC_VALUE, "dictionary update sequence element has length 0; 2 is required");
            Root<Value> pk(vm, k);
            if (!ig2.next(&v))
                pyl_error(vm, EXC_VALUE, "dictionary update sequence element has length 1; 2 is required");
            Root<Value> pv(vm, v);
            if (ig2.next(&extra))
                pyl_error(vm, EXC_VALUE, "dictionary update sequence element has length > 2; 2 is required");
            DefaultDict *dd = dd_of(vm, ptarget.get(), "update");
            dict_set(vm, ::pyl::root_arg(vm, dd->d), pk.get(), pv.get());
            continue;
        }
        Root<Value> pk(vm, k), pv(vm, v);
        DefaultDict *dd = dd_of(vm, ptarget.get(), "update");
        dict_set(vm, ::pyl::root_arg(vm, dd->d), pk.get(), pv.get());
    }
}

static void dd_update_kw(VM &vm, Value target, Handle<Dict> kw) {
    if (!kw || !kw->elive)
        return;
    Root<Value> ptarget(vm, target);
    for (uint32_t i = 0; i < kw->esize; i++) {
        Value k, v;
        {
            NoGCGuard ng(vm);
            Dict *kwc = kw.raw(ng);
            k = kwc->entries[i].k;
            v = kwc->entries[i].v;
        }
        if (k == VAL_UNDEF)
            continue;
        Root<Value> pk(vm, k), pv(vm, v);
        DefaultDict *dd = dd_of(vm, ptarget.get(), "update");
        dict_set(vm, ::pyl::root_arg(vm, dd->d), pk.get(), pv.get());
    }
}

void pyl_defaultdict_init_args(VM &vm, Value self, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "defaultdict expected at most 2 arguments, got %d", nargs);
    Root<Value> pself(vm, pyl_payload(vm, self, PK_DEFAULTDICT));
    DefaultDict *dd = dd_of(vm, pself.get(), "__init__");
    Value factory = nargs >= 1 ? vm.co->vs.slots[args_base] : VAL_NONE;
    if (v_is_none(factory))
        factory = VAL_NONE;
    dd = dd_of(vm, pself.get(), "__init__");
    dd->default_factory = factory;
    gc_barrier(vm, (GCObject *)dd, factory);
    if (nargs >= 2) {
        Value mapping = vm.co->vs.slots[args_base + 1];
        if (!v_is_none(mapping))
            dd_update_mapping(vm, pself.get(), mapping);
    }
    if (kw && kw->elive)
        dd_update_kw(vm, pself.get(), kw);
}

Value pyl_dd_construct(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    DefaultDict *dd = new_defaultdict_raw(vm);
    Root<Value> pself(vm, v_ptrv(dd));
    pyl_defaultdict_init_args(vm, pself.get(), args_base, nargs, kw);
    return pself.get();
}

void pyl_defaultdict_set_factory(VM &vm, Value self, Value factory) {
    DefaultDict *dd = dd_of(vm, self, "default_factory");
    if (v_is_none(factory))
        factory = VAL_NONE;
    dd->default_factory = factory;
    gc_barrier(vm, (GCObject *)dd, factory);
}

[[noreturn]] static void dd_raise_key(VM &vm, Value key) {
    Type *kt = vm.exc_types[EXC_KEY];
    if (kt) {
        Value args[1] = {key};
        Value exc = pyl_call(vm, v_ptrv(kt), args, 1);
        pyl_throw(vm, exc);
    }
    Str *r = pyl_repr(vm, key);
    pyl_error(vm, EXC_KEY, "%s", r->data);
}

Value pyl_defaultdict_missing(VM &vm, Value self, Value key) {
    // 原生 defaultdict + 非 generic 字典 + 精确 list/dict/set 工厂：单次探测插入，免根/分派/慢路径
    if (v_is_ptr(self) && v_ptr(self)->tt == T_DEFAULTDICT) {
        DefaultDict *dd0 = (DefaultDict *)v_ptr(self);
        if (dd0->d && !dd0->d->generic &&
            (v_is_int(key) || (v_is_ptr(key) && v_ptr(key)->tt == T_STR))) {
            Value fv = dd0->default_factory;
            Value nv = VAL_UNDEF;
            if (v_is_ptr(fv) && v_ptr(fv)->tt == T_TYPE) {
                Type *ft = (Type *)v_ptr(fv);
                if (ft == vm.prim_types[PK_LIST])
                    nv = v_ptrv(pyl_new_list(vm));
                else if (ft == vm.prim_types[PK_DICT])
                    nv = v_ptrv(pyl_new_dict(vm));
                else if (ft == vm.prim_types[PK_SET])
                    nv = v_ptrv(pyl_new_set(vm, false));
            }
            if (nv != VAL_UNDEF && dict_try_set_fast(vm, dd0->d, key, nv) != 0)
                return nv;
        }
    }
    Root<Value> pself(vm, self);
    Root<Value> pkey(vm, key);
    DefaultDict *dd = dd_of(vm, pself.get(), "__missing__");
    Value factory = dd->default_factory;
    if (factory == VAL_NONE)
        dd_raise_key(vm, pkey.get());
    Value v;
    // maybe-reentrant: 非内建工厂经 pyl_call 执行用户代码；callee 由入口复制成根（传不钉）。
    if (v_is_ptr(factory) && v_ptr(factory)->tt == T_TYPE) {
        Type *ft = (Type *)v_ptr(factory);
        if (ft == vm.prim_types[PK_LIST])
            v = v_ptrv(pyl_new_list(vm));
        else if (ft == vm.prim_types[PK_DICT])
            v = v_ptrv(pyl_new_dict(vm));
        else if (ft == vm.prim_types[PK_SET])
            v = v_ptrv(pyl_new_set(vm, false));
        else
            v = pyl_call(vm, factory, nullptr, 0);
    } else {
        v = pyl_call(vm, factory, nullptr, 0);
    }
    Root<Value> pv(vm, v);
    dd = dd_of(vm, pself.get(), "__missing__");
    dict_set(vm, ::pyl::root_arg(vm, dd->d), pkey.get(), pv.get());
    return pv.get();
}

Value pyl_defaultdict_getitem(VM &vm, Value self, Value key) {
    // 命中快路：原生 defaultdict + 简单键（int/str）非 generic 底层字典——无用户 hash/GC，免挂根与
    // dd_of/子类分派；未命中再落入通用路径走 __missing__/工厂。
    if (v_is_ptr(self) && v_ptr(self)->tt == T_DEFAULTDICT) {
        DefaultDict *dd0 = (DefaultDict *)v_ptr(self);
        if (dd0->d && !dd0->d->generic &&
            (v_is_int(key) || (v_is_ptr(key) && v_ptr(key)->tt == T_STR))) {
            Value out;
            if (dict_try_get_fast(dd0->d, key, &out))
                return out;
        }
    }
    Root<Value> pself(vm, self);
    Root<Value> pkey(vm, key);
    DefaultDict *dd = dd_of(vm, pself.get(), "__getitem__");
    Value out;
    if (dict_get(vm, ::pyl::root_arg(vm, dd->d), pkey.get(), &out))
        return out;
    Value cur = pself.get();
    if (v_is_ptr(cur) && v_ptr(cur)->tt == T_INSTANCE) {
        Value mname = v_ptrv(pyl_str_c(vm, "__missing__"));
        cur = pself.get();
        Instance *in = (Instance *)v_ptr(cur);
        Value mf = type_find_attr(vm, in->type, (Str *)v_ptr(mname));
        cur = pself.get();
        if (mf != VAL_UNDEF) {
            Value args[2] = {cur, pkey.get()};
            return pyl_call(vm, mf, args, 2);
        }
    }
    return pyl_defaultdict_missing(vm, pself.get(), pkey.get());
}

static Value m_dd_missing(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "defaultdict.__missing__() takes exactly one argument (%d given)",
                  nargs > 0 ? nargs - 1 : 0);
    return pyl_defaultdict_missing(vm, MSELF, MARG(1));
}

static Value m_dd_get(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2 || nargs > 3)
        pyl_error(vm, EXC_TYPE, "defaultdict.get() takes 1 to 2 arguments (%d given)", nargs > 0 ? nargs - 1 : 0);
    Root<Value> pself(vm, pyl_payload(vm, MSELF, PK_DEFAULTDICT));
    Root<Value> pkey(vm, MARG(1));
    DefaultDict *dd = dd_of(vm, pself.get(), "get");
    Value out;
    if (dict_get(vm, ::pyl::root_arg(vm, dd->d), pkey.get(), &out))
        return out;
    return nargs == 3 ? MARG(2) : VAL_NONE;
}

static Value m_dd_keys(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    DefaultDict *dd = dd_of(vm, MSELF, "keys");
    return v_ptrv(pyl_new_dictview(vm, dd->d, 0));
}
static Value m_dd_values(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    DefaultDict *dd = dd_of(vm, MSELF, "values");
    return v_ptrv(pyl_new_dictview(vm, dd->d, 1));
}
static Value m_dd_items(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    DefaultDict *dd = dd_of(vm, MSELF, "items");
    return v_ptrv(pyl_new_dictview(vm, dd->d, 2));
}

static Value m_dd_setdefault(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2 || nargs > 3)
        pyl_error(vm, EXC_TYPE, "defaultdict.setdefault() takes 1 to 2 arguments (%d given)",
                  nargs > 0 ? nargs - 1 : 0);
    Root<Value> pself(vm, pyl_payload(vm, MSELF, PK_DEFAULTDICT));
    Root<Value> pkey(vm, MARG(1));
    DefaultDict *dd = dd_of(vm, pself.get(), "setdefault");
    Value out;
    if (dict_get(vm, ::pyl::root_arg(vm, dd->d), pkey.get(), &out))
        return out;
    Value def = nargs == 3 ? MARG(2) : VAL_NONE;
    Root<Value> pv(vm, def);
    dd = dd_of(vm, pself.get(), "setdefault");
    dict_set(vm, ::pyl::root_arg(vm, dd->d), pkey.get(), pv.get());
    return pv.get();
}

static Value m_dd_update(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "update() takes at most 1 positional argument (%d given)", nargs - 1);
    Value target = pyl_payload(vm, MSELF, PK_DEFAULTDICT);
    dd_of(vm, target, "update");
    if (nargs == 2) {
        Value src = MARG(1);
        dd_update_mapping(vm, target, src);
    }
    if (kw && kw->elive)
        dd_update_kw(vm, target, kw);
    return VAL_NONE;
}

static Value m_dd_pop(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2 || nargs > 3)
        pyl_error(vm, EXC_TYPE, "defaultdict.pop() takes 1 to 2 arguments (%d given)", nargs > 0 ? nargs - 1 : 0);
    Root<Value> pself(vm, pyl_payload(vm, MSELF, PK_DEFAULTDICT));
    Root<Value> pkey(vm, MARG(1));
    DefaultDict *dd = dd_of(vm, pself.get(), "pop");
    Value out;
    if (dict_get(vm, ::pyl::root_arg(vm, dd->d), pkey.get(), &out)) {
        Root<Value> pout(vm, out);
        dd = dd_of(vm, pself.get(), "pop");
        dict_del(vm, ::pyl::root_arg(vm, dd->d), pkey.get());
        return pout.get();
    }
    if (nargs == 3)
        return MARG(2);
    dd_raise_key(vm, pkey.get());
}

static Value m_dd_popitem(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    Root<Value> pself(vm, pyl_payload(vm, MSELF, PK_DEFAULTDICT));
    DefaultDict *dd = dd_of(vm, pself.get(), "popitem");
    Dict *d = dd->d;
    for (uint32_t i = d->esize; i-- > 0;) {
        if (d->entries[i].k == VAL_UNDEF)
            continue;
        Value k = d->entries[i].k, v = d->entries[i].v;
        Root<Value> pk(vm, k), pv(vm, v);
        dd = dd_of(vm, pself.get(), "popitem");
        dict_del(vm, ::pyl::root_arg(vm, dd->d), pk.get());
        Value kv[2] = {pk.get(), pv.get()};
        return v_ptrv(pyl_new_tuple(vm, kv, 2));
    }
    pyl_error(vm, EXC_KEY, "popitem(): dictionary is empty");
}

static Value m_dd_clear(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    DefaultDict *dd = dd_of(vm, MSELF, "clear");
    dict_clear(vm, ::pyl::root_arg(vm, dd->d));
    return VAL_NONE;
}

static Value m_dd_copy(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    Root<Value> pself(vm, pyl_payload(vm, MSELF, PK_DEFAULTDICT));
    DefaultDict *src = dd_of(vm, pself.get(), "copy");
    DefaultDict *dst = new_defaultdict_raw(vm);
    Root<Value> pdst(vm, v_ptrv(dst));
    src = dd_of(vm, pself.get(), "copy");
    dst = (DefaultDict *)v_ptr(pdst.get());
    dst->default_factory = src->default_factory;
    gc_barrier(vm, (GCObject *)dst, src->default_factory);
    Root<Value> psrc(vm, v_ptrv(src->d));
    for (uint32_t i = 0;; i++) {
        Dict *s = (Dict *)v_ptr(psrc.get());
        if (!s->entries || i >= s->esize)
            break;
        if (s->entries[i].k == VAL_UNDEF)
            continue;
        Value k = s->entries[i].k, v = s->entries[i].v;
        Root<Value> pk(vm, k), pv(vm, v);
        dst = (DefaultDict *)v_ptr(pdst.get());
        dict_set(vm, ::pyl::root_arg(vm, dst->d), pk.get(), pv.get());
    }
    return pdst.get();
}

Str *pyl_defaultdict_repr(VM &vm, Value v) {
    Root<Value> pself(vm, v);
    DefaultDict *dd = dd_of(vm, pself.get(), "__repr__");
    std::string s = "defaultdict(";
    Value fv = dd->default_factory;
    Str *fr = pyl_repr(vm, fv == VAL_UNDEF ? VAL_NONE : fv);
    s.append(fr->data, fr->len);
    s += ", ";
    dd = dd_of(vm, pself.get(), "__repr__");
    Str *dr = pyl_repr(vm, v_ptrv(dd->d));
    s.append(dr->data, dr->len);
    s += ")";
    return pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
}

// _collections._most_common(d, n=None)：Counter.most_common 原生实现（按计数稳定降序）。
Value n_collections_most_common(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || nargs > 2)
        pyl_error(vm, EXC_TYPE, "_most_common expects 1 or 2 arguments");
    Value dv = vm.co->vs.slots[args_base];
    if (!(v_is_ptr(dv) && v_ptr(dv)->tt == T_DICT)) {
        dv = pyl_payload(vm, dv, PK_DICT);
        if (!(v_is_ptr(dv) && v_ptr(dv)->tt == T_DICT))
            pyl_error(vm, EXC_TYPE, "_most_common expects dict");
    }
    int64_t limit = -1;
    if (nargs == 2 && vm.co->vs.slots[args_base + 1] != VAL_NONE) {
        if (!v_as_int64(vm, vm.co->vs.slots[args_base + 1], &limit))
            pyl_error(vm, EXC_TYPE, "_most_common n must be int or None");
        if (limit <= 0)
            return v_ptrv(pyl_new_list(vm));
    }
    Root<Dict> rd(vm, (Dict *)v_ptr(dv));
    RootScope scope(vm);
    struct Item {
        RootScope::Slot k_slot;
        int64_t c;
    };
    std::vector<Item> items;
    items.reserve(rd->elive);
    for (uint32_t i = 0;; i++) {
        Dict *d = (Dict *)v_ptr(rd.value());
        if (!d->entries || i >= d->esize)
            break;
        Entry &e = d->entries[i];
        if (e.k == VAL_UNDEF)
            continue;
        RootScope::Slot ks = scope.slot(e.k);
        Value ev = e.v;
        int64_t c = 0;
        if (!v_as_int64(vm, ev, &c))
            c = 0;
        items.push_back(Item{ks, c});
    }
    std::stable_sort(items.begin(), items.end(), [](const Item &a, const Item &b) { return a.c > b.c; });
    size_t outn = items.size();
    if (limit >= 0 && (uint64_t)limit < outn)
        outn = (size_t)limit;
    Root<List> rout(vm, outn ? pyl_new_list_n(vm, (uint32_t)outn) : pyl_new_list(vm));
    for (size_t i = 0; i < outn; i++) {
        Value kv[2] = {scope.get(items[i].k_slot), pyl_int(vm, items[i].c)};
        list_push(vm, (List *)v_ptr(rout.value()), v_ptrv(pyl_new_tuple(vm, kv, 2)));
    }
    return rout.value();
}

void rt_register_collections_native(VM &vm) {
    reg_method(vm, PK_DEQUE, "append", m_deque_append)->fast_id = NAT_FAST_DEQUE_APPEND;
    reg_method(vm, PK_DEQUE, "appendleft", m_deque_appendleft);
    reg_method(vm, PK_DEQUE, "pop", m_deque_pop);
    reg_method(vm, PK_DEQUE, "popleft", m_deque_popleft)->fast_id = NAT_FAST_DEQUE_POPLEFT;
    reg_method(vm, PK_DEQUE, "extend", m_deque_extend);
    reg_method(vm, PK_DEQUE, "extendleft", m_deque_extendleft);
    reg_method(vm, PK_DEQUE, "rotate", m_deque_rotate);
    reg_method(vm, PK_DEQUE, "reverse", m_deque_reverse);
    reg_method(vm, PK_DEQUE, "clear", m_deque_clear);
    reg_method(vm, PK_DEQUE, "count", m_deque_count);
    reg_method(vm, PK_DEQUE, "index", m_deque_index);
    reg_method(vm, PK_DEQUE, "remove", m_deque_remove);
    reg_method(vm, PK_DEQUE, "insert", m_deque_insert);
    reg_method(vm, PK_DEQUE, "copy", m_deque_copy);

    reg_method(vm, PK_DEFAULTDICT, "get", m_dd_get);
    reg_method(vm, PK_DEFAULTDICT, "keys", m_dd_keys);
    reg_method(vm, PK_DEFAULTDICT, "values", m_dd_values);
    reg_method(vm, PK_DEFAULTDICT, "items", m_dd_items);
    reg_method(vm, PK_DEFAULTDICT, "setdefault", m_dd_setdefault);
    reg_method(vm, PK_DEFAULTDICT, "update", m_dd_update);
    reg_method(vm, PK_DEFAULTDICT, "pop", m_dd_pop);
    reg_method(vm, PK_DEFAULTDICT, "popitem", m_dd_popitem);
    reg_method(vm, PK_DEFAULTDICT, "clear", m_dd_clear);
    reg_method(vm, PK_DEFAULTDICT, "copy", m_dd_copy);
    reg_method(vm, PK_DEFAULTDICT, "__missing__", m_dd_missing);
}

} // namespace pyl

// itertools_mod.cpp — _itertools 原生内核（count/repeat/chain/islice/accumulate/
// permutations/combinations/combinations_with_replacement/product）。
// 复用 T_NATITER 载体（kind 8..17），next 分派在 natiter_next → itertools_natiter_next。
// 状态数组（下标/循环计数）放 NatIter::state（malloc，GC 回收时 free），其中不含 GC 引用；
// 脚本值（池/当前值/累计值）放 NatIter 的受遍历字段。

#include "stdlib_internal.h"
#include "../pyl.h"

#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace pyl {

namespace {

#define PARG(i) (vm.co->vs.slots[ab + (i)])

enum {
    IT_COUNT = 8,
    IT_REPEAT = 9,
    IT_CHAIN = 10,
    IT_CHAIN_FROM_ITERABLE = 11,
    IT_ISLICE = 12,
    IT_ACCUMULATE = 13,
    IT_PERMUTATIONS = 14,
    IT_COMBINATIONS = 15,
    IT_COMBINATIONS_R = 16,
    IT_PRODUCT = 17,
    IT_PAIRWISE = 18,
    IT_STARMAP = 19,
};

static bool kw_get(VM &vm, Handle<Dict> kw, const char *name, Value *out) {
    if (!kw || !kw->elive)
        return false;
    Str *k = pyl_str_c(vm, name);
    return dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), k, out);
}

static int64_t as_int_arg(VM &vm, Value v, const char *msg) {
    int64_t x;
    if (!v_as_int64(vm, v, &x))
        pyl_error(vm, EXC_TYPE, "%s", msg);
    return x;
}

static int64_t opt_index(VM &vm, Value v, const char *msg) {
    if (v_is_none(v))
        return -1;
    if (!v_is_int_kind(vm, v))
        pyl_error(vm, EXC_TYPE, "%s", msg);
    return as_int_arg(vm, v, msg);
}

// 迭代器构造器：由 RootScope 槽位收集 its[] 后建 NatIter
static Value make_natiter(VM &vm, RootScope &s, const std::vector<RootScope::Slot> &slots, uint8_t kind,
                          uint8_t strict, Value fn, Value sentinel, int64_t aux) {
    std::vector<Value> vals(slots.size());
    for (size_t i = 0; i < slots.size(); i++)
        vals[i] = s.get(slots[i]);
    return pyl_natiter_new(vm, kind, strict, fn, sentinel, (int32_t)vals.size(), vals.empty() ? nullptr : vals.data(),
                           aux);
}

// 把可迭代对象物化为 List，返回其在 RootScope 中的槽位
static RootScope::Slot materialize(VM &vm, RootScope &s, Value iterable) {
    Value it = pyl_getiter(vm, iterable);
    RootScope::Slot sit = s.slot(it);
    List *lst = pyl_new_list(vm);
    Root<List> rl(vm, lst);
    RootScope::Slot sx = s.slot(VAL_NONE);
    for (;;) {
        Value x;
        if (!pyl_iternext(vm, s.get(sit), &x))
            break;
        s.set(sx, x);
        list_push(vm, rl, s.get(sx));
    }
    return s.slot(rl.value());
}

// 单个池 + 下标数组 → 元组（permutations / combinations）
static Value tuple_from_pool(VM &vm, RootScope &s, RootScope::Slot pit, const int64_t *idx, int64_t r) {
    if (r < 0 || r > INT32_MAX)
        pyl_error(vm, EXC_OVERFLOW, "itertools result tuple length overflow");
    if (r == 0)
        return v_ptrv(pyl_new_tuple(vm, nullptr, 0));
    Tuple *tp = pyl_new_tuple_n(vm, (uint32_t)r);
    Root<Tuple> rt(vm, tp);
    NatIter *it = (NatIter *)v_ptr(s.get(pit));
    Value poolv = ni_its(it)[0];
    if (!(v_is_ptr(poolv) && v_ptr(poolv)->tt == T_LIST))
        pyl_error(vm, EXC_RUNTIME, "itertools pool corrupted");
    List *pl = (List *)v_ptr(poolv);
    bool oob = false;
    {
        NoGCGuard ng(vm);
        Tuple *t = rt.raw(ng);
        for (int64_t i = 0; i < r; i++) {
            int64_t k = idx[i];
            if (k < 0 || (uint64_t)k >= pl->size) {
                oob = true;
                break;
            }
            Value v = pl->items[k];
            t->items[i] = v;
            if (v_is_ptr(v))
                gc_barrier(vm, (GCObject *)t, v);
        }
        t->len = (uint32_t)r;
        t->hash_ok = 0;
        t->hash = 0;
    }
    if (oob)
        pyl_error(vm, EXC_RUNTIME, "itertools index out of range");
    return rt.value();
}

// 多个池 + 每池一个下标 → 元组（product）
static Value tuple_from_pools(VM &vm, RootScope &s, RootScope::Slot pit, const int64_t *idx, int32_t n) {
    if (n == 0)
        return v_ptrv(pyl_new_tuple(vm, nullptr, 0));
    Tuple *tp = pyl_new_tuple_n(vm, (uint32_t)n);
    Root<Tuple> rt(vm, tp);
    NatIter *it = (NatIter *)v_ptr(s.get(pit));
    Value *its = ni_its(it);
    int bad_err = 0;
    {
        NoGCGuard ng(vm);
        Tuple *t = rt.raw(ng);
        for (int32_t i = 0; i < n; i++) {
            Value poolv = its[i];
            if (!(v_is_ptr(poolv) && v_ptr(poolv)->tt == T_LIST)) {
                bad_err = 1;
                break;
            }
            List *pl = (List *)v_ptr(poolv);
            int64_t k = idx[i];
            if (k < 0 || (uint64_t)k >= pl->size) {
                bad_err = 2;
                break;
            }
            Value v = pl->items[k];
            t->items[i] = v;
            if (v_is_ptr(v))
                gc_barrier(vm, (GCObject *)t, v);
        }
        t->len = (uint32_t)n;
        t->hash_ok = 0;
        t->hash = 0;
    }
    if (bad_err == 1)
        pyl_error(vm, EXC_RUNTIME, "itertools pool corrupted");
    if (bad_err == 2)
        pyl_error(vm, EXC_RUNTIME, "itertools index out of range");
    return rt.value();
}

static Value tuple_from_pool_raw(VM &vm, NatIter *it, const int64_t *idx, int64_t r) {
    if (r < 0 || r > INT32_MAX)
        pyl_error(vm, EXC_OVERFLOW, "itertools result tuple length overflow");
    if (r == 0)
        return v_ptrv(pyl_new_tuple(vm, nullptr, 0));
    Value poolv = ni_its(it)[0];
    if (!(v_is_ptr(poolv) && v_ptr(poolv)->tt == T_LIST))
        pyl_error(vm, EXC_RUNTIME, "itertools pool corrupted");
    List *pl = (List *)v_ptr(poolv);
    Tuple *t = pyl_new_tuple_n(vm, (uint32_t)r);
    for (int64_t i = 0; i < r; i++) {
        int64_t k = idx[i];
        if (k < 0 || (uint64_t)k >= pl->size)
            pyl_error(vm, EXC_RUNTIME, "itertools index out of range");
        Value v = pl->items[k];
        t->items[i] = v;
        if (v_is_ptr(v))
            gc_barrier(vm, (GCObject *)t, v);
    }
    t->len = (uint32_t)r;
    t->hash_ok = 0;
    t->hash = 0;
    return v_ptrv(t);
}

static Value tuple_from_pools_raw(VM &vm, NatIter *it, const int64_t *idx, int32_t n) {
    if (n == 0)
        return v_ptrv(pyl_new_tuple(vm, nullptr, 0));
    Value *its = ni_its(it);
    Tuple *t = pyl_new_tuple_n(vm, (uint32_t)n);
    for (int32_t i = 0; i < n; i++) {
        Value poolv = its[i];
        if (!(v_is_ptr(poolv) && v_ptr(poolv)->tt == T_LIST))
            pyl_error(vm, EXC_RUNTIME, "itertools pool corrupted");
        List *pl = (List *)v_ptr(poolv);
        int64_t k = idx[i];
        if (k < 0 || (uint64_t)k >= pl->size)
            pyl_error(vm, EXC_RUNTIME, "itertools index out of range");
        Value v = pl->items[k];
        t->items[i] = v;
        if (v_is_ptr(v))
            gc_barrier(vm, (GCObject *)t, v);
    }
    t->len = (uint32_t)n;
    t->hash_ok = 0;
    t->hash = 0;
    return v_ptrv(t);
}

static void set_extra(VM &vm, NatIter *it, Value v) {
    it->extra = v;
    gc_barrier(vm, (GCObject *)it, v);
}

static bool starmap_call_item(VM &vm, Value self, Value item, Value *out) {
    RootScope s(vm);
    RootScope::Slot pit = s.slot(self);
    RootScope::Slot sitem = s.slot(item);
    std::vector<RootScope::Slot> argv;
    int32_t direct_n = 0;
    Value itv = s.get(sitem);
    if (v_is_ptr(itv) && v_ptr(itv)->tt == T_TUPLE) {
        direct_n = (int32_t)((Tuple *)v_ptr(itv))->len;
        argv.reserve((size_t)direct_n);
        for (int32_t i = 0; i < direct_n; i++) {
            itv = s.get(sitem);
            argv.push_back(s.slot(((Tuple *)v_ptr(itv))->items[i]));
        }
    } else if (v_is_ptr(itv) && v_ptr(itv)->tt == T_LIST) {
        direct_n = (int32_t)((List *)v_ptr(itv))->size;
        argv.reserve((size_t)direct_n);
        for (int32_t i = 0; i < direct_n; i++) {
            itv = s.get(sitem);
            argv.push_back(s.slot(((List *)v_ptr(itv))->items[i]));
        }
    } else {
        Value sub = pyl_getiter(vm, s.get(sitem));
        RootScope::Slot ssub = s.slot(sub);
        for (;;) {
            Value a;
            if (!pyl_iternext(vm, s.get(ssub), &a))
                break;
            argv.push_back(s.slot(a));
            if (argv.size() > 1000000)
                pyl_error(vm, EXC_RUNTIME, "starmap too many arguments");
        }
    }
    size_t n = argv.size();
    std::vector<Value> args(n);
    for (size_t i = 0; i < n; i++)
        args[i] = s.get(argv[i]);
    NatIter *it = (NatIter *)v_ptr(s.get(pit));
    Value r;
    int rc = pyl_pcall(vm, it->fn, args.empty() ? nullptr : args.data(), (uint32_t)n, &r);
    if (rc) {
        if (exc_is(vm, r, EXC_STOPITER))
            return false;
        pyl_throw(vm, r);
    }
    *out = r;
    return true;
}

} // namespace

// kind>=8 的单步推进；self 由调用方 Root<Value> 钉住（本函数自行再挂根）
bool itertools_natiter_next(VM &vm, Value self, Value *out) {
    NatIter *it0 = (NatIter *)v_ptr(self);
    // 快路：无分配/无用户代码的 kind 不建 RootScope
    if (it0->kind == IT_REPEAT) {
        if (it0->aux == 0)
            return false;
        if (it0->aux > 0)
            it0->aux--;
        *out = it0->fn;
        return true;
    }
    if (it0->kind == IT_COUNT && v_is_int(it0->fn) && v_is_int(it0->sentinel)) {
        int64_t cur = v_int(it0->fn), step = v_int(it0->sentinel);
        __int128 nxt = (__int128)cur + (__int128)step;
        if (nxt >= -(__int128)(1ll << 47) && nxt <= (__int128)(1ll << 47) - 1) {
            *out = it0->fn;
            it0->fn = v_int48((int64_t)nxt);
            return true;
        }
    }
    if (it0->kind == IT_CHAIN) {
        // 当前子源为 T_ITER 内建序列：直接下标取下一项（无重入/无分配，免 RootScope+pyl_iternext 分派）
        Value cur = it0->extra;
        if (v_is_ptr(cur) && v_ptr(cur)->tt == T_ITER) {
            Iter *ii = (Iter *)v_ptr(cur);
            if (v_is_ptr(ii->src)) {
                GCObject *so = v_ptr(ii->src);
                if (so->tt == T_LIST) {
                    List *l = (List *)so;
                    if (ii->pos < (int64_t)l->size) {
                        *out = l->items[ii->pos++];
                        return true;
                    }
                } else if (so->tt == T_TUPLE) {
                    Tuple *t = (Tuple *)so;
                    if (ii->pos < (int64_t)t->len) {
                        *out = t->items[ii->pos++];
                        return true;
                    }
                } else if (so->tt == T_BYTES) {
                    Bytes *b = (Bytes *)so;
                    if (ii->pos < (int64_t)b->len) {
                        *out = v_int48((uint8_t)b->data[ii->pos++]);
                        return true;
                    }
                } else if (so->tt == T_BYTEARRAY) {
                    ByteArray *ba = (ByteArray *)so;
                    if (ii->pos < (int64_t)ba->size) {
                        *out = v_int48((uint8_t)ba->data[ii->pos++]);
                        return true;
                    }
                }
            }
        }
    }
    if (it0->kind == IT_ISLICE) {
        NatIter *it = it0;
        Value src = ni_its(it)[0];
        bool src_fast = pyl_iter_fast_builtin(src);
        bool src_count = false;
        if (!src_fast && v_is_ptr(src) && v_ptr(src)->tt == T_NATITER &&
            ((NatIter *)v_ptr(src))->kind == IT_COUNT && v_is_int(((NatIter *)v_ptr(src))->fn) &&
            v_is_int(((NatIter *)v_ptr(src))->sentinel)) {
            NatIter *ci = (NatIter *)v_ptr(src);
            int64_t skip_steps = (it->strict == 0) ? it->aux4 : 0;
            int64_t max_steps = 0;
            if (skip_steps >= 0 && it->aux3 > 0 && skip_steps <= (1LL << 46) && it->aux3 <= (1LL << 46)) {
                max_steps = skip_steps + it->aux3;
                __int128 end_v = (__int128)v_int(ci->fn) + (__int128)v_int(ci->sentinel) * (__int128)max_steps;
                if (end_v >= -((__int128)1 << 47) && end_v <= ((__int128)1 << 47) - 1)
                    src_count = true;
            }
        }
        if (src_fast || src_count) {
            auto step = [&](Value *x) -> bool {
                if (src_fast)
                    return pyl_iter_fast_step(vm, src, x) == 1;
                NatIter *ci = (NatIter *)v_ptr(src);
                __int128 nxt = (__int128)v_int(ci->fn) + (__int128)v_int(ci->sentinel);
                *x = ci->fn;
                if (nxt >= -((__int128)1 << 47) && nxt <= ((__int128)1 << 47) - 1) {
                    ci->fn = v_int48((int64_t)nxt);
                } else {
                    ci->fn = pyl_int(vm, (int64_t)nxt);
                    gc_barrier(vm, (GCObject *)ci, ci->fn);
                }
                return true;
            };
            // 源是 int48 count 且即将越过 int48 边界时退出快路（改走通用路径前先恢复状态不可行，
            // 故仅在下一步仍落在 int48 域时使用；常规规模恒满足）
            if (it->strict == 0) {
                int64_t skip = it->aux4;
                for (int64_t k = 0; k < skip; k++) {
                    Value tmp;
                    if (!step(&tmp))
                        return false;
                }
                it->aux = it->aux4;
                if (it->aux2 != -1 && it->aux >= it->aux2)
                    return false;
                it->strict = 1;
            }
            for (;;) {
                if (it->aux2 != -1 && it->aux >= it->aux2)
                    return false;
                Value x;
                if (!step(&x))
                    return false;
                int64_t pos = it->aux;
                it->aux = pos + 1;
                if ((pos - it->aux4) % it->aux3 == 0) {
                    *out = x;
                    return true;
                }
            }
        }
    }
    if (it0->kind == IT_ACCUMULATE) {
        NatIter *it = it0;
        Value src = ni_its(it)[0];
        if (pyl_iter_fast_builtin(src)) {
            if (it->strict == 0) { // 无 initial：首元素作初值
                Value x;
                if (pyl_iter_fast_step(vm, src, &x) != 1)
                    return false;
                it->extra = x;
                gc_barrier(vm, (GCObject *)it, x);
                it->strict = 2;
                *out = x;
                return true;
            }
            if (it->strict == 1) { // 有 initial：先产出 initial
                it->strict = 2;
                *out = it->extra;
                return true;
            }
            if (it->fn == VAL_NONE && v_is_int(it->extra)) {
                Value x;
                if (pyl_iter_fast_step(vm, src, &x) != 1)
                    return false;
                if (v_is_int(x)) {
                    Value sum = pyl_int(vm, v_int(it->extra) + v_int(x));
                    it->extra = sum;
                    gc_barrier(vm, (GCObject *)it, sum);
                    *out = sum;
                    return true;
                }
                // 非 int 元素：本步转通用 arith（根槽保护 x/self）
                RootScope s(vm);
                auto pit = s.slot(self);
                auto sx = s.slot(x);
                NatIter *it2 = (NatIter *)v_ptr(s.get(pit));
                Value total = pyl_arith(vm, OP_ADD, it2->extra, s.get(sx));
                it2 = (NatIter *)v_ptr(s.get(pit));
                set_extra(vm, it2, total);
                *out = total;
                return true;
            }
        }
    }
    if (it0->kind == IT_PAIRWISE) {
        NatIter *it = it0;
        Value src = ni_its(it)[0];
        if (pyl_iter_fast_builtin(src)) {
            Value prev;
            if (it->strict == 0) {
                if (pyl_iter_fast_step(vm, src, &prev) != 1)
                    return false;
                it->extra = prev;
                gc_barrier(vm, (GCObject *)it, prev);
                it->strict = 1;
            } else {
                prev = it->extra;
            }
            Value y;
            if (pyl_iter_fast_step(vm, src, &y) != 1)
                return false;
            it->extra = y;
            gc_barrier(vm, (GCObject *)it, y);
            Value vals[2] = {prev, y};
            *out = v_ptrv(pyl_new_tuple(vm, vals, 2));
            return true;
        }
    }
    if (it0->kind == IT_STARMAP) {
        NatIter *it = it0;
        Value src = ni_its(it)[0];
        if (pyl_iter_fast_builtin(src)) {
            Value item;
            if (pyl_iter_fast_step(vm, src, &item) != 1)
                return false;
            if (v_is_ptr(item) && v_ptr(item)->tt == T_TUPLE && ((Tuple *)v_ptr(item))->len == 2) {
                Tuple *t = (Tuple *)v_ptr(item);
                Value a0 = t->items[0], a1 = t->items[1];
                Root<Value> ps(vm, self);
                Root<Value> p0(vm, a0);
                Root<Value> p1(vm, a1);
                NatIter *it2 = (NatIter *)v_ptr(ps.get());
                Value fn = it2->fn;
                Value args[2] = {p0.get(), p1.get()};
                Value r;
                int rc = pyl_pcall(vm, fn, args, 2, &r);
                if (rc) {
                    if (exc_is(vm, r, EXC_STOPITER))
                        return false;
                    pyl_throw(vm, r);
                }
                *out = r;
                return true;
            }
            return starmap_call_item(vm, self, item, out);
        }
    }
    if (it0->kind == IT_PERMUTATIONS || it0->kind == IT_COMBINATIONS || it0->kind == IT_COMBINATIONS_R ||
        it0->kind == IT_PRODUCT) {
        // 组合类迭代器：池为 List、无用户代码可重入——省 RootScope + tuple_from_pool 的 Root/NoGC 包装
        NatIter *it = it0;
        if (it->kind == IT_PERMUTATIONS) {
            int64_t r = it->aux, n = it->aux2;
            if (r > n)
                return false;
            int64_t *st = (int64_t *)it->state;
            if (it->strict == 1) {
                it->strict = 0;
                *out = tuple_from_pool_raw(vm, it, st, r);
                return true;
            }
            if (n <= 0)
                return false;
            while (n > 0) {
                for (int64_t i = r - 1; i >= 0; i--) {
                    st[n + i] -= 1;
                    if (st[n + i] == 0) {
                        int64_t first = st[i];
                        for (int64_t j = i; j < n - 1; j++)
                            st[j] = st[j + 1];
                        st[n - 1] = first;
                        st[n + i] = n - i;
                    } else {
                        int64_t j = st[n + i];
                        int64_t other = n - j;
                        int64_t tmp = st[i];
                        st[i] = st[other];
                        st[other] = tmp;
                        *out = tuple_from_pool_raw(vm, it, st, r);
                        return true;
                    }
                }
                return false;
            }
            return false;
        }
        if (it->kind == IT_COMBINATIONS) {
            int64_t r = it->aux, n = it->aux2;
            if (r > n)
                return false;
            int64_t *st = (int64_t *)it->state;
            if (it->strict == 1) {
                it->strict = 0;
                *out = tuple_from_pool_raw(vm, it, st, r);
                return true;
            }
            int64_t i;
            for (i = r - 1; i >= 0; i--)
                if (st[i] != i + n - r)
                    break;
            if (i < 0)
                return false;
            st[i]++;
            for (int64_t j = i + 1; j < r; j++)
                st[j] = st[j - 1] + 1;
            *out = tuple_from_pool_raw(vm, it, st, r);
            return true;
        }
        if (it->kind == IT_COMBINATIONS_R) {
            int64_t r = it->aux, n = it->aux2;
            if (n == 0 && r > 0)
                return false;
            int64_t *st = (int64_t *)it->state;
            if (it->strict == 1) {
                it->strict = 0;
                *out = tuple_from_pool_raw(vm, it, st, r);
                return true;
            }
            int64_t i;
            for (i = r - 1; i >= 0; i--)
                if (st[i] != n - 1)
                    break;
            if (i < 0)
                return false;
            int64_t nv = st[i] + 1;
            for (int64_t j = i; j < r; j++)
                st[j] = nv;
            *out = tuple_from_pool_raw(vm, it, st, r);
            return true;
        }
        // IT_PRODUCT
        int32_t n = it->n;
        if (it->aux < 0)
            return false;
        int64_t *st = (int64_t *)it->state;
        if (n == 0) {
            if (it->strict == 1) {
                it->strict = 0;
                *out = v_ptrv(pyl_new_tuple(vm, nullptr, 0));
                return true;
            }
            return false;
        }
        if (it->strict == 1) {
            it->strict = 0;
            *out = tuple_from_pools_raw(vm, it, st, n);
            return true;
        }
        Value *its = ni_its(it);
        int32_t i = n - 1;
        for (; i >= 0; i--) {
            st[i]++;
            Value poolv = its[i];
            if (!(v_is_ptr(poolv) && v_ptr(poolv)->tt == T_LIST))
                pyl_error(vm, EXC_RUNTIME, "itertools pool corrupted");
            List *pl = (List *)v_ptr(poolv);
            if ((uint64_t)st[i] < pl->size)
                break;
            st[i] = 0;
        }
        if (i < 0)
            return false;
        *out = tuple_from_pools_raw(vm, it, st, n);
        return true;
    }
    RootScope s(vm);
    RootScope::Slot pit = s.slot(self);
    auto IT = [&]() -> NatIter * { return (NatIter *)v_ptr(s.get(pit)); };
    auto ITS = [&]() -> Value * { return ni_its(IT()); };
    NatIter *it = IT();
    switch (it->kind) {
    case IT_COUNT: {
        RootScope::Slot scur = s.slot(it->fn);
        RootScope::Slot sstep = s.slot(it->sentinel);
        Value nxt = pyl_arith(vm, OP_ADD, s.get(scur), s.get(sstep));
        RootScope::Slot snxt = s.slot(nxt);
        it = IT();
        it->fn = s.get(snxt);
        gc_barrier(vm, (GCObject *)it, it->fn);
        *out = s.get(scur);
        return true;
    }
    case IT_REPEAT: {
        if (it->aux == 0)
            return false;
        if (it->aux > 0)
            it->aux--;
        *out = it->fn;
        return true;
    }
    case IT_CHAIN: {
        for (;;) {
            it = IT();
            Value cur = it->extra;
            if (v_is_none(cur)) {
                int32_t idx = (int32_t)it->aux;
                if (idx >= it->n)
                    return false;
                Value src = ITS()[idx];
                RootScope::Slot ssrc = s.slot(src);
                Value nxt = pyl_getiter(vm, s.get(ssrc));
                RootScope::Slot snxt = s.slot(nxt);
                it = IT();
                it->aux = idx + 1;
                set_extra(vm, it, s.get(snxt));
                continue;
            }
            RootScope::Slot scur = s.slot(cur);
            Value x;
            if (pyl_iternext(vm, s.get(scur), &x)) {
                *out = x;
                return true;
            }
            it = IT();
            it->extra = VAL_NONE;
        }
    }
    case IT_CHAIN_FROM_ITERABLE: {
        for (;;) {
            it = IT();
            Value inner = it->extra;
            if (v_is_none(inner)) {
                Value outer = ITS()[0];
                RootScope::Slot souter = s.slot(outer);
                Value nxt_iterable;
                if (!pyl_iternext(vm, s.get(souter), &nxt_iterable))
                    return false;
                RootScope::Slot sn = s.slot(nxt_iterable);
                Value inner_it = pyl_getiter(vm, s.get(sn));
                RootScope::Slot si = s.slot(inner_it);
                it = IT();
                set_extra(vm, it, s.get(si));
                continue;
            }
            RootScope::Slot si = s.slot(inner);
            Value x;
            if (pyl_iternext(vm, s.get(si), &x)) {
                *out = x;
                return true;
            }
            it = IT();
            it->extra = VAL_NONE;
        }
    }
    case IT_ISLICE: {
        if (it->strict == 0) {
            RootScope::Slot ssrc = s.slot(ITS()[0]);
            int64_t skip = it->aux4;
            for (int64_t k = 0; k < skip; k++) {
                Value tmp;
                if (!pyl_iternext(vm, s.get(ssrc), &tmp))
                    return false;
            }
            it = IT();
            it->aux = it->aux4;
            if (it->aux2 != -1 && it->aux >= it->aux2)
                return false;
            it->strict = 1;
        }
        RootScope::Slot ssrc = s.slot(ITS()[0]);
        for (;;) {
            it = IT();
            if (it->aux2 != -1 && it->aux >= it->aux2)
                return false;
            Value x;
            if (!pyl_iternext(vm, s.get(ssrc), &x))
                return false;
            it = IT();
            int64_t pos = it->aux;
            it->aux = pos + 1;
            if ((pos - it->aux4) % it->aux3 == 0) {
                *out = x;
                return true;
            }
        }
    }
    case IT_ACCUMULATE: {
        if (it->strict == 0) { // 无 initial：首元素作初值
            RootScope::Slot ssrc = s.slot(ITS()[0]);
            Value x;
            if (!pyl_iternext(vm, s.get(ssrc), &x))
                return false;
            RootScope::Slot sx = s.slot(x);
            it = IT();
            set_extra(vm, it, s.get(sx));
            it->strict = 2;
            *out = s.get(sx);
            return true;
        }
        if (it->strict == 1) { // 有 initial：先产出 initial
            it->strict = 2;
            *out = it->extra;
            return true;
        }
        RootScope::Slot ssrc = s.slot(ITS()[0]);
        Value x;
        if (!pyl_iternext(vm, s.get(ssrc), &x))
            return false;
        RootScope::Slot sx = s.slot(x);
        it = IT();
        RootScope::Slot stot = s.slot(it->extra);
        RootScope::Slot sfn = s.slot(it->fn);
        Value total;
        if (v_is_none(s.get(sfn))) {
            total = pyl_arith(vm, OP_ADD, s.get(stot), s.get(sx));
        } else {
            Value args[2] = {s.get(stot), s.get(sx)};
            total = pyl_call(vm, s.get(sfn), args, 2);
        }
        RootScope::Slot snt = s.slot(total);
        it = IT();
        set_extra(vm, it, s.get(snt));
        *out = s.get(snt);
        return true;
    }
    case IT_PERMUTATIONS: {
        int64_t r = it->aux, n = it->aux2;
        if (r > n)
            return false;
        int64_t *st = (int64_t *)it->state;
        if (it->strict == 1) {
            it->strict = 0;
            *out = tuple_from_pool(vm, s, pit, st, r);
            return true;
        }
        if (n <= 0)
            return false;
        while (n > 0) {
            for (int64_t i = r - 1; i >= 0; i--) {
                st[n + i] -= 1;
                if (st[n + i] == 0) {
                    int64_t first = st[i];
                    for (int64_t j = i; j < n - 1; j++)
                        st[j] = st[j + 1];
                    st[n - 1] = first;
                    st[n + i] = n - i;
                } else {
                    int64_t j = st[n + i];
                    int64_t other = n - j;
                    int64_t tmp = st[i];
                    st[i] = st[other];
                    st[other] = tmp;
                    *out = tuple_from_pool(vm, s, pit, st, r);
                    return true;
                }
            }
            return false;
        }
        return false;
    }
    case IT_COMBINATIONS: {
        int64_t r = it->aux, n = it->aux2;
        if (r > n)
            return false;
        int64_t *st = (int64_t *)it->state;
        if (it->strict == 1) {
            it->strict = 0;
            *out = tuple_from_pool(vm, s, pit, st, r);
            return true;
        }
        for (;;) {
            int64_t i;
            for (i = r - 1; i >= 0; i--)
                if (st[i] != i + n - r)
                    break;
            if (i < 0)
                return false;
            st[i]++;
            for (int64_t j = i + 1; j < r; j++)
                st[j] = st[j - 1] + 1;
            *out = tuple_from_pool(vm, s, pit, st, r);
            return true;
        }
    }
    case IT_COMBINATIONS_R: {
        int64_t r = it->aux, n = it->aux2;
        if (n == 0 && r > 0)
            return false;
        int64_t *st = (int64_t *)it->state;
        if (it->strict == 1) {
            it->strict = 0;
            *out = tuple_from_pool(vm, s, pit, st, r);
            return true;
        }
        for (;;) {
            int64_t i;
            for (i = r - 1; i >= 0; i--)
                if (st[i] != n - 1)
                    break;
            if (i < 0)
                return false;
            int64_t nv = st[i] + 1;
            for (int64_t j = i; j < r; j++)
                st[j] = nv;
            *out = tuple_from_pool(vm, s, pit, st, r);
            return true;
        }
    }
    case IT_PRODUCT: {
        int32_t n = it->n;
        if (it->aux < 0)
            return false;
        int64_t *st = (int64_t *)it->state;
        if (n == 0) {
            if (it->strict == 1) {
                it->strict = 0;
                *out = v_ptrv(pyl_new_tuple(vm, nullptr, 0));
                return true;
            }
            return false;
        }
        if (it->strict == 1) {
            it->strict = 0;
            *out = tuple_from_pools(vm, s, pit, st, n);
            return true;
        }
        it = IT();
        Value *its = ITS();
        int32_t i = n - 1;
        for (; i >= 0; i--) {
            st[i]++;
            Value poolv = its[i];
            if (!(v_is_ptr(poolv) && v_ptr(poolv)->tt == T_LIST))
                pyl_error(vm, EXC_RUNTIME, "itertools pool corrupted");
            List *pl = (List *)v_ptr(poolv);
            if ((uint64_t)st[i] < pl->size)
                break;
            st[i] = 0;
        }
        if (i < 0)
            return false;
        *out = tuple_from_pools(vm, s, pit, st, n);
        return true;
    }
    case IT_PAIRWISE: {
        RootScope::Slot ssrc = s.slot(ITS()[0]);
        RootScope::Slot sprev = s.slot(it->extra);
        if (it->strict == 0) {
            Value x;
            if (!pyl_iternext(vm, s.get(ssrc), &x))
                return false;
            s.set(sprev, x);
            it = IT();
            set_extra(vm, it, s.get(sprev));
            it->strict = 1;
        }
        Value y;
        if (!pyl_iternext(vm, s.get(ssrc), &y))
            return false;
        RootScope::Slot sy = s.slot(y);
        Value vals[2] = {s.get(sprev), s.get(sy)};
        it = IT();
        set_extra(vm, it, s.get(sy));
        *out = v_ptrv(pyl_new_tuple(vm, vals, 2));
        return true;
    }
    case IT_STARMAP: {
        RootScope::Slot ssrc = s.slot(ITS()[0]);
        Value item;
        if (!pyl_iternext(vm, s.get(ssrc), &item))
            return false;
        RootScope::Slot sitem = s.slot(item);
        std::vector<RootScope::Slot> argv;
        int32_t direct_n = 0;
        Value itv = s.get(sitem);
        if (v_is_ptr(itv) && v_ptr(itv)->tt == T_TUPLE) {
            direct_n = (int32_t)((Tuple *)v_ptr(itv))->len;
            argv.reserve((size_t)direct_n);
            for (int32_t i = 0; i < direct_n; i++) {
                itv = s.get(sitem);
                argv.push_back(s.slot(((Tuple *)v_ptr(itv))->items[i]));
            }
        } else if (v_is_ptr(itv) && v_ptr(itv)->tt == T_LIST) {
            direct_n = (int32_t)((List *)v_ptr(itv))->size;
            argv.reserve((size_t)direct_n);
            for (int32_t i = 0; i < direct_n; i++) {
                itv = s.get(sitem);
                argv.push_back(s.slot(((List *)v_ptr(itv))->items[i]));
            }
        } else {
            Value sub = pyl_getiter(vm, s.get(sitem));
            RootScope::Slot ssub = s.slot(sub);
            for (;;) {
                Value a;
                if (!pyl_iternext(vm, s.get(ssub), &a))
                    break;
                argv.push_back(s.slot(a));
                if (argv.size() > 1000000)
                    pyl_error(vm, EXC_RUNTIME, "starmap too many arguments");
            }
        }
        size_t n = argv.size();
        std::vector<Value> args(n);
        for (size_t i = 0; i < n; i++)
            args[i] = s.get(argv[i]);
        it = IT();
        Value r;
        int rc = pyl_pcall(vm, it->fn, args.empty() ? nullptr : args.data(), (uint32_t)n, &r);
        if (rc) {
            if (exc_is(vm, r, EXC_STOPITER))
                return false;
            pyl_throw(vm, r);
        }
        *out = r;
        return true;
    }
    default:
        return false;
    }
}

namespace {

// ---------------- 构造函数（native 模块入口） ----------------
static Value n_count(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "count() takes at most 2 arguments");
    RootScope s(vm);
    RootScope::Slot sstart = s.slot(VAL_NONE), sstep = s.slot(VAL_NONE);
    bool has_start = false, has_step = false;
    if (nargs >= 1) {
        s.set(sstart, PARG(0));
        has_start = true;
    }
    if (nargs >= 2) {
        s.set(sstep, PARG(1));
        has_step = true;
    }
    Value tmp;
    if (!has_start && kw_get(vm, kw, "start", &tmp)) {
        s.set(sstart, tmp);
        has_start = true;
    }
    if (!has_step && kw_get(vm, kw, "step", &tmp)) {
        s.set(sstep, tmp);
        has_step = true;
    }
    if (!has_start)
        s.set(sstart, pyl_int(vm, 0));
    if (!has_step)
        s.set(sstep, pyl_int(vm, 1));
    return pyl_natiter_new(vm, IT_COUNT, 0, s.get(sstart), s.get(sstep), 0, nullptr, 0);
}

static Value n_repeat(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "repeat() missing argument");
    RootScope s(vm);
    RootScope::Slot sobj = s.slot(PARG(0));
    int64_t times = -1;
    bool infinite = true;
    if (nargs >= 2) {
        Value tv = PARG(1);
        if (v_is_none(tv)) {
            times = -1;
        } else {
            infinite = false;
            times = as_int_arg(vm, tv, "repeat() times must be int or None");
        }
    } else {
        Value tv;
        if (kw_get(vm, kw, "times", &tv)) {
            if (v_is_none(tv)) {
                times = -1;
            } else {
                infinite = false;
                times = as_int_arg(vm, tv, "repeat() times must be int or None");
            }
        }
    }
    if (!infinite && times < 0)
        times = 0;
    return pyl_natiter_new(vm, IT_REPEAT, 0, s.get(sobj), VAL_NONE, 0, nullptr, times);
}

static Value n_chain_new(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "chain_new() missing iterables");
    RootScope s(vm);
    Value src = PARG(0);
    RootScope::Slot ssrc = s.slot(src);
    uint32_t n = 0;
    std::vector<RootScope::Slot> slots;
    Value sv = s.get(ssrc);
    if (v_is_ptr(sv) && (v_ptr(sv)->tt == T_TUPLE || v_ptr(sv)->tt == T_LIST)) {
        GCObject *o = v_ptr(sv);
        n = o->tt == T_TUPLE ? ((Tuple *)o)->len : ((List *)o)->size;
        slots.reserve(n);
        for (uint32_t i = 0; i < n; i++) {
            GCObject *cur = v_ptr(s.get(ssrc));
            Value e = cur->tt == T_TUPLE ? ((Tuple *)cur)->items[i] : ((List *)cur)->items[i];
            slots.push_back(s.slot(e));
        }
    } else {
        pyl_error(vm, EXC_TYPE, "chain_new expects tuple or list");
    }
    return make_natiter(vm, s, slots, IT_CHAIN, 0, VAL_NONE, VAL_NONE, 0);
}

static Value n_chain_from_iterable(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "chain_from_iterable() missing argument");
    RootScope s(vm);
    Value outer = pyl_getiter(vm, PARG(0));
    RootScope::Slot so = s.slot(outer);
    Value sv = s.get(so);
    return pyl_natiter_new(vm, IT_CHAIN_FROM_ITERABLE, 0, VAL_NONE, VAL_NONE, 1, &sv, 0);
}

static Value n_islice(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 2 || nargs > 4)
        pyl_error(vm, EXC_TYPE, "islice expects 1-3 range args");
    RootScope s(vm);
    Value src0 = pyl_getiter(vm, PARG(0));
    RootScope::Slot ssrc = s.slot(src0);
    Value va = VAL_NONE, vb = VAL_NONE, vc = VAL_NONE;
    if (nargs == 2) {
        vb = PARG(1);
    } else if (nargs == 3) {
        va = PARG(1);
        vb = PARG(2);
    } else {
        va = PARG(1);
        vb = PARG(2);
        vc = PARG(3);
    }
    RootScope::Slot sa = s.slot(va), sb = s.slot(vb), sc = s.slot(vc);
    auto idx_or_none = [&](RootScope::Slot sl, const char *msg) -> int64_t {
        Value v = s.get(sl);
        if (v_is_none(v))
            return -1;
        if (!v_is_int_kind(vm, v))
            pyl_error(vm, EXC_VALUE, "%s", msg);
        int64_t x;
        if (!v_as_int64(vm, v, &x))
            pyl_error(vm, EXC_VALUE, "%s", msg);
        if (x < 0)
            pyl_error(vm, EXC_VALUE, "%s", msg);
        return x;
    };
    const char *IDXMSG = "Indices for islice() must be None or an integer: 0 <= x <= sys.maxsize.";
    int64_t start = idx_or_none(sa, IDXMSG);
    if (start < 0)
        start = 0;
    int64_t stop = idx_or_none(sb, IDXMSG);
    int64_t step = 1;
    Value scv = s.get(sc);
    if (!v_is_none(scv)) {
        if (!v_is_int_kind(vm, scv))
            pyl_error(vm, EXC_VALUE, "Step for islice() must be a positive integer or None.");
        if (!v_as_int64(vm, scv, &step) || step <= 0)
            pyl_error(vm, EXC_VALUE, "Step for islice() must be a positive integer or None.");
    }
    Value src = s.get(ssrc);
    Value v = pyl_natiter_new(vm, IT_ISLICE, 0, VAL_NONE, VAL_NONE, 1, &src, 0);
    NatIter *ni = (NatIter *)v_ptr(v);
    ni->aux = 0;
    ni->aux2 = stop;
    ni->aux3 = step;
    ni->aux4 = start;
    ni->strict = 0;
    return v;
}

static Value n_accumulate(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "accumulate() missing argument");
    RootScope s(vm);
    Value src0 = pyl_getiter(vm, PARG(0));
    RootScope::Slot ssrc = s.slot(src0);
    Value func = VAL_NONE;
    if (nargs >= 2) {
        Value f = PARG(1);
        if (!v_is_none(f))
            func = f;
    }
    RootScope::Slot sfn = s.slot(func);
    Value initial = VAL_NONE;
    Value tmp;
    if (kw_get(vm, kw, "initial", &tmp))
        initial = tmp;
    RootScope::Slot sinit = s.slot(initial);
    bool has_init = !v_is_none(s.get(sinit));
    Value src = s.get(ssrc);
    Value v = pyl_natiter_new(vm, IT_ACCUMULATE, has_init ? 1 : 0, s.get(sfn), VAL_NONE, 1, &src, 0);
    NatIter *ni = (NatIter *)v_ptr(v);
    ni->extra = has_init ? s.get(sinit) : VAL_NONE;
    gc_barrier(vm, (GCObject *)ni, ni->extra);
    return v;
}

static Value n_permutations(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "permutations() missing argument");
    RootScope s(vm);
    bool has_r = false;
    int64_t r = 0;
    if (nargs >= 2) {
        Value rv = PARG(1);
        if (!v_is_none(rv)) {
            r = as_int_arg(vm, rv, "r must be an integer");
            has_r = true;
        }
    } else {
        Value rv;
        if (kw_get(vm, kw, "r", &rv) && !v_is_none(rv)) {
            r = as_int_arg(vm, rv, "r must be an integer");
            has_r = true;
        }
    }
    RootScope::Slot spool = materialize(vm, s, PARG(0));
    List *pl = (List *)v_ptr(s.get(spool));
    int64_t n = (int64_t)pl->size;
    if (!has_r)
        r = n;
    if (r < 0)
        pyl_error(vm, EXC_VALUE, "r must be non-negative");
    if (r > INT32_MAX)
        pyl_error(vm, EXC_OVERFLOW, "r is too large");
    std::unique_ptr<int64_t, decltype(&std::free)> st(nullptr, &std::free);
    if (r <= n) {
        size_t cnt = (size_t)(n + r);
        if (cnt == 0)
            cnt = 1;
        st.reset((int64_t *)std::calloc(cnt, sizeof(int64_t)));
        if (!st)
            pyl_throw_oom(vm, cnt * sizeof(int64_t));
        for (int64_t i = 0; i < n; i++)
            st.get()[i] = i;
        for (int64_t i = 0; i < r; i++)
            st.get()[n + i] = n - i;
    }
    Value pool = s.get(spool);
    Value v = pyl_natiter_new(vm, IT_PERMUTATIONS, r <= n ? 1 : 0, VAL_NONE, VAL_NONE, 1, &pool, r);
    NatIter *ni = (NatIter *)v_ptr(v);
    ni->aux = r;
    ni->aux2 = n;
    ni->state = st.release();
    return v;
}

static Value n_combinations(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "combinations() missing argument");
    RootScope s(vm);
    int64_t r;
    if (nargs >= 2) {
        r = as_int_arg(vm, PARG(1), "r must be an integer");
    } else {
        Value rv;
        if (!kw_get(vm, kw, "r", &rv))
            pyl_error(vm, EXC_TYPE, "combinations() missing required argument 'r'");
        r = as_int_arg(vm, rv, "r must be an integer");
    }
    if (r < 0)
        pyl_error(vm, EXC_VALUE, "r must be non-negative");
    if (r > INT32_MAX)
        pyl_error(vm, EXC_OVERFLOW, "r is too large");
    RootScope::Slot spool = materialize(vm, s, PARG(0));
    List *pl = (List *)v_ptr(s.get(spool));
    int64_t n = (int64_t)pl->size;
    std::unique_ptr<int64_t, decltype(&std::free)> st(nullptr, &std::free);
    if (r <= n) {
        size_t cnt = (size_t)r;
        st.reset((int64_t *)std::calloc(cnt ? cnt : 1, sizeof(int64_t)));
        if (!st)
            pyl_throw_oom(vm, (cnt ? cnt : 1) * sizeof(int64_t));
        for (int64_t i = 0; i < r; i++)
            st.get()[i] = i;
    }
    Value pool = s.get(spool);
    Value v = pyl_natiter_new(vm, IT_COMBINATIONS, r <= n ? 1 : 0, VAL_NONE, VAL_NONE, 1, &pool, r);
    NatIter *ni = (NatIter *)v_ptr(v);
    ni->aux = r;
    ni->aux2 = n;
    ni->state = st.release();
    return v;
}

static Value n_combinations_r(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "combinations_with_replacement() missing argument");
    RootScope s(vm);
    int64_t r;
    if (nargs >= 2) {
        r = as_int_arg(vm, PARG(1), "r must be an integer");
    } else {
        Value rv;
        if (!kw_get(vm, kw, "r", &rv))
            pyl_error(vm, EXC_TYPE, "combinations_with_replacement() missing required argument 'r'");
        r = as_int_arg(vm, rv, "r must be an integer");
    }
    if (r < 0)
        pyl_error(vm, EXC_VALUE, "r must be non-negative");
    if (r > INT32_MAX)
        pyl_error(vm, EXC_OVERFLOW, "r is too large");
    RootScope::Slot spool = materialize(vm, s, PARG(0));
    List *pl = (List *)v_ptr(s.get(spool));
    int64_t n = (int64_t)pl->size;
    bool yieldable = !(n == 0 && r > 0);
    std::unique_ptr<int64_t, decltype(&std::free)> st(nullptr, &std::free);
    if (yieldable) {
        size_t cnt = (size_t)r;
        st.reset((int64_t *)std::calloc(cnt ? cnt : 1, sizeof(int64_t)));
        if (!st)
            pyl_throw_oom(vm, (cnt ? cnt : 1) * sizeof(int64_t));
    }
    Value pool = s.get(spool);
    Value v = pyl_natiter_new(vm, IT_COMBINATIONS_R, yieldable ? 1 : 0, VAL_NONE, VAL_NONE, 1, &pool, r);
    NatIter *ni = (NatIter *)v_ptr(v);
    ni->aux = r;
    ni->aux2 = n;
    ni->state = st.release();
    return v;
}

static Value n_product(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
    RootScope s(vm);
    int64_t repeat = 1;
    Value tmp;
    if (kw_get(vm, kw, "repeat", &tmp)) {
        if (!v_is_int_kind(vm, tmp))
            pyl_error(vm, EXC_TYPE, "repeat argument must be an integer");
        repeat = as_int_arg(vm, tmp, "repeat argument must be an integer");
    }
    if (repeat < 0)
        pyl_error(vm, EXC_VALUE, "repeat argument cannot be negative");
    // 原始实参列表（复制重复）
    std::vector<RootScope::Slot> orig;
    orig.reserve((size_t)nargs);
    for (int i = 0; i < nargs; i++)
        orig.push_back(s.slot(PARG(i)));
    std::vector<RootScope::Slot> pools;
    if (repeat == 0) {
        // 无因子
    } else {
        uint64_t total = (uint64_t)orig.size() * (uint64_t)repeat;
        if (total > 1000000ull)
            pyl_error(vm, EXC_VALUE, "product() too many factors");
        pools.reserve((size_t)total);
        for (int64_t rep = 0; rep < repeat; rep++) {
            for (size_t i = 0; i < orig.size(); i++) {
                Value itv = s.get(orig[i]);
                pools.push_back(materialize(vm, s, itv));
            }
        }
    }
    int32_t n = (int32_t)pools.size();
    bool empty = false;
    for (int32_t i = 0; i < n; i++) {
        List *pl = (List *)v_ptr(s.get(pools[i]));
        if (pl->size == 0) {
            empty = true;
            break;
        }
    }
    std::unique_ptr<int64_t, decltype(&std::free)> st(nullptr, &std::free);
    if (n > 0) {
        st.reset((int64_t *)std::calloc((size_t)n, sizeof(int64_t)));
        if (!st)
            pyl_throw_oom(vm, (size_t)n * sizeof(int64_t));
    }
    std::vector<Value> vals(pools.size());
    for (size_t i = 0; i < pools.size(); i++)
        vals[i] = s.get(pools[i]);
    Value v = pyl_natiter_new(vm, IT_PRODUCT, empty ? 0 : 1, VAL_NONE, VAL_NONE, n,
                              vals.empty() ? nullptr : vals.data(), empty ? -1 : 0);
    NatIter *ni = (NatIter *)v_ptr(v);
    ni->aux = empty ? -1 : 0;
    ni->state = st.release();
    return v;
}

static Value n_pairwise(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "pairwise() missing argument");
    RootScope s(vm);
    Value src = pyl_getiter(vm, PARG(0));
    RootScope::Slot ss = s.slot(src);
    Value sv = s.get(ss);
    return pyl_natiter_new(vm, IT_PAIRWISE, 0, VAL_NONE, VAL_NONE, 1, &sv, 0);
}

static Value n_starmap(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "starmap() missing argument");
    RootScope s(vm);
    RootScope::Slot sfn = s.slot(PARG(0));
    Value src = pyl_getiter(vm, PARG(1));
    RootScope::Slot ss = s.slot(src);
    Value sv = s.get(ss);
    return pyl_natiter_new(vm, IT_STARMAP, 0, s.get(sfn), VAL_NONE, 1, &sv, 0);
}

} // namespace

void rt_register_itertools_kernels(VM &vm) {
    Module *m = stdlib_new_module(vm, "_itertools");
    stdlib_mod_fn(vm, m, "count", n_count);
    stdlib_mod_fn(vm, m, "repeat", n_repeat);
    stdlib_mod_fn(vm, m, "chain_new", n_chain_new);
    stdlib_mod_fn(vm, m, "chain_from_iterable", n_chain_from_iterable);
    stdlib_mod_fn(vm, m, "islice", n_islice);
    stdlib_mod_fn(vm, m, "accumulate", n_accumulate);
    stdlib_mod_fn(vm, m, "permutations", n_permutations);
    stdlib_mod_fn(vm, m, "combinations", n_combinations);
    stdlib_mod_fn(vm, m, "combinations_with_replacement", n_combinations_r);
    stdlib_mod_fn(vm, m, "product", n_product);
    stdlib_mod_fn(vm, m, "pairwise", n_pairwise);
    stdlib_mod_fn(vm, m, "starmap", n_starmap);
}

} // namespace pyl

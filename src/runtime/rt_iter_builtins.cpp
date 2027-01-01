// rt_iter_builtins.cpp — 惰性原生迭代器与迭代类内置函数
#include "runtime_internal.h"

namespace pyl {

// ---------------- 惰性原生迭代器 ----
// map/filter/zip/iter(callable, sentinel) 共用 T_NATITER 载体（结构注见 pyl.h）。
Value nat_make(VM &vm, uint8_t kind, uint8_t strict, Value fn, Value sentinel, int32_t n, const Value *its,
               int64_t aux = 0);
Value nat_make(VM &vm, uint8_t kind, uint8_t strict, Value fn, Value sentinel, int32_t n, const Value *its,
               int64_t aux) {
    size_t total = sizeof(NatIter) + sizeof(Value) * (size_t)(n > 0 ? n : 0);
    NatIter *it = (NatIter *)gc_alloc(vm, T_NATITER, total);
    // 半建窗防御（pyl_new_coroutine_tmp 同范式）：gc_alloc 不清零且对象已上 GC 链，字段写全之前若被 trav 扫到，n/its
    // 是垃圾会越界。
    memset((char *)it + sizeof(GCObject), 0, total - sizeof(GCObject));
    it->kind = kind;
    it->strict = strict;
    it->fn = fn;
    it->sentinel = sentinel;
    it->aux = aux;
    it->aux2 = 0;
    it->aux3 = 0;
    it->aux4 = 0;
    it->extra = VAL_NONE;
    it->state = nullptr;
    it->n = n;
    Value *p = ni_its(it);
    for (int32_t i = 0; i < n; i++)
        p[i] = its[i];
    // NatIter 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：fn/sentinel/extra/its 可为幼年引用（审计-11 C2）
    if (gc_fill_barrier_needed(vm, (GCObject *)it)) {
        gc_barrier(vm, (GCObject *)it, it->fn);
        gc_barrier(vm, (GCObject *)it, it->sentinel);
        gc_barrier(vm, (GCObject *)it, it->extra);
        for (int32_t i = 0; i < n; i++)
            gc_barrier(vm, (GCObject *)it, p[i]);
    }
    return v_ptrv(it);
}

Value pyl_natiter_new(VM &vm, uint8_t kind, uint8_t strict, Value fn, Value sentinel, int32_t n, const Value *its,
                      int64_t aux) {
    return nat_make(vm, kind, strict, fn, sentinel, n, its, aux);
}

// 单步推进。self 由调用方（pyl_iternext）Root<Value> 钉住
bool natiter_next(VM &vm, Value self, Value *out) {
    // 零开销 kind 快路（无分配/无用户代码，免 RootScope + 根槽）：
    //   kind>=8 → 交 itertools 原生步进（其内部按需建根，避免本层再包一层）
    //   kind 6 反向迭代器 → list/tuple/bytes/bytearray 直接取下标
    if (v_is_ptr(self) && v_ptr(self)->tt == T_NATITER) {
        NatIter *it0 = (NatIter *)v_ptr(self);
        if (it0->kind >= 8)
            return itertools_natiter_next(vm, self, out);
        if (it0->kind == 6) {
            int64_t idx = it0->aux;
            if (idx < 0)
                return false;
            Value seq = ni_its(it0)[0];
            if (v_is_ptr(seq)) {
                GCObject *so = v_ptr(seq);
                if (so->tt == T_LIST || so->tt == T_TUPLE || so->tt == T_BYTES || so->tt == T_BYTEARRAY) {
                    it0->aux = idx - 1;
                    if (so->tt == T_LIST) {
                        List *L = (List *)so;
                        if ((uint64_t)idx < L->size)
                            *out = L->items[idx];
                        else
                            return false;
                    } else if (so->tt == T_TUPLE) {
                        Tuple *T = (Tuple *)so;
                        if ((uint64_t)idx < T->len)
                            *out = T->items[idx];
                        else
                            return false;
                    } else if (so->tt == T_BYTES) {
                        Bytes *B = (Bytes *)so;
                        if ((uint64_t)idx < B->len)
                            *out = v_int48(B->data[idx]);
                        else
                            return false;
                    } else {
                        ByteArray *A = (ByteArray *)so;
                        if ((uint64_t)idx < A->size)
                            *out = v_int48(A->data[idx]);
                        else
                            return false;
                    }
                    return true;
                }
            }
        }
    }
    // ---- 内建容器源快路（map/filter/zip/enumerate）：源是 T_ITER(list/tuple/str/bytes/range)
    // 时直接下标步进，去 RootScope/ScratchMem/通用 pyl_iternext 分派。map/filter 仍需用户函数
    // 调用，用 Root<Value> 钉 self/元素；zip/enumerate 无用户代码/无 GC 点，零根槽。----
    if (v_is_ptr(self) && v_ptr(self)->tt == T_NATITER) {
        NatIter *it0 = (NatIter *)v_ptr(self);
        if (it0->kind == 1 && it0->n == 1 && pyl_is_builtin_ord(it0->fn) && pyl_iter_fast_builtin(ni_its(it0)[0])) {
            Value sv = ni_its(it0)[0];
            if (v_is_ptr(sv) && v_ptr(sv)->tt == T_ITER) {
                Iter *si = (Iter *)v_ptr(sv);
                if (v_is_ptr(si->src) && v_ptr(si->src)->tt == T_STR) {
                    Str *s = (Str *)v_ptr(si->src);
                    if (si->pos >= (int64_t)s->len)
                        return false;
                    const char *p = s->data + si->pos;
                    uint32_t cp, adv;
                    if (s->h.marked & GC_ASCII) {
                        cp = (uint8_t)*p;
                        adv = 1;
                    } else {
                        cp = pyl_utf8_decode_tolerant(p, s->data + s->len, &adv);
                        if (adv == 0)
                            adv = 1;
                    }
                    si->pos += adv;
                    *out = pyl_int(vm, (int64_t)cp);
                    return true;
                }
            }
        }
        if (it0->kind == 1 && it0->n == 1 && pyl_iter_fast_builtin(ni_its(it0)[0])) {
            Value sv = ni_its(it0)[0];
            Value a;
            if (pyl_iter_fast_step(vm, sv, &a) != 1)
                return false;
            Root<Value> ps(vm, self);
            Root<Value> pa(vm, a);
            NatIter *it = (NatIter *)v_ptr(ps.get());
            Value fn = it->fn;
            Value av = pa.get();
            Value r;
            int rc = pyl_pcall(vm, fn, &av, 1, &r);
            if (rc) {
                if (exc_is(vm, r, EXC_STOPITER))
                    return false;
                pyl_throw(vm, r);
            }
            *out = r;
            return true;
        }
        if (it0->kind == 2 && it0->n == 1 && pyl_iter_fast_builtin(ni_its(it0)[0])) {
            Root<Value> ps(vm, self);
            for (;;) {
                NatIter *it = (NatIter *)v_ptr(ps.get());
                Value sv = ni_its(it)[0];
                Value a;
                if (pyl_iter_fast_step(vm, sv, &a) != 1)
                    return false;
                Root<Value> pa(vm, a);
                it = (NatIter *)v_ptr(ps.get());
                Value fn = it->fn;
                bool keep;
                if (fn == VAL_NONE) {
                    keep = pyl_truthy(vm, pa.get());
                } else {
                    Value av = pa.get();
                    Value r;
                    int rc = pyl_pcall(vm, fn, &av, 1, &r);
                    if (rc) {
                        if (exc_is(vm, r, EXC_STOPITER))
                            return false;
                        pyl_throw(vm, r);
                    }
                    Root<Value> pr(vm, r);
                    keep = pyl_truthy(vm, pr.get());
                }
                if (keep) {
                    *out = pa.get();
                    return true;
                }
            }
        }
        if (it0->kind == 3 && it0->strict == 0 && it0->n >= 1 && it0->n <= 8) {
            bool all_fast = true;
            for (int32_t i = 0; i < it0->n; i++) {
                if (!pyl_iter_fast_builtin(ni_its(it0)[i])) {
                    all_fast = false;
                    break;
                }
            }
            if (all_fast) {
                Value args[8];
                for (int32_t i = 0; i < it0->n; i++) {
                    if (pyl_iter_fast_step(vm, ni_its(it0)[i], &args[i]) != 1)
                        return false;
                }
                *out = v_ptrv(pyl_new_tuple(vm, args, (uint32_t)it0->n));
                return true;
            }
        }
        if (it0->kind == 5 && pyl_iter_fast_builtin(ni_its(it0)[0])) {
            Value a;
            if (pyl_iter_fast_step(vm, ni_its(it0)[0], &a) != 1)
                return false;
            int64_t idx = it0->aux;
            if (idx == INT64_MAX)
                pyl_error(vm, EXC_OVERFLOW, "enumerate counter overflow");
            it0->aux = idx + 1;
            Value kv[2] = {pyl_int(vm, idx), a};
            *out = v_ptrv(pyl_new_tuple(vm, kv, 2));
            return true;
        }
    }
    // 搬迁：self 本体可搬。it/its 是 C++ 裸指针，pyl_iternext/pyl_pcall/pyl_truthy/pyl_eq
    // 都是 GC 点——每轮回根槽重取（its 是变长内联数组，偏移随对象地址走，必须 ni_its(活体)）。
    RootScope s(vm);
    auto pit = s.slot(self);
    auto IT = [&]() -> NatIter * { return (NatIter *)v_ptr(s.get(pit)); };
    auto ITS = [&]() -> Value * { return ni_its(IT()); };
    switch (IT()->kind) {
    case 1: {                // map
        int32_t n = IT()->n; // 构造后不变
        if (n == 1) {
            Value a;
            if (!pyl_iternext(vm, ITS()[0], &a))
                return false;
            s.pin(a);
            Value r;
            int rc = pyl_pcall(vm, IT()->fn, &a, 1, &r);
            if (rc) {
                if (exc_is(vm, r, EXC_STOPITER))
                    return false; // 函数抛 StopIteration = 耗尽
                pyl_throw(vm, r);
            }
            *out = r;
            return true;
        }
        ScratchMem sc;
        Value *args = (Value *)sc.get(vm, (size_t)n * sizeof(Value));
        uint32_t rbase = s.co->roots_n;   // s.keep 的顺序即 args 下标
        for (int32_t i = 0; i < n; i++) { // nogc: 取出值逐个 s.keep 挂根（RootScope s 本函数级回收）
            if (!pyl_iternext(vm, ITS()[i], &args[i])) {
                sc.release(vm);
                return false;
            }
            s.pin(args[i]); // 先保活再拉下一个（拉取可跑用户 __next__）
        }
        for (int32_t i = 0; i < n; i++)
            args[i] = s.co->roots[rbase + (uint32_t)i]; // 后续拉取可能搬迁前面的值
        Value r;
        int rc = pyl_pcall(vm, IT()->fn, args, (uint32_t)n, &r);
        sc.release(vm);
        if (rc) {
            if (exc_is(vm, r, EXC_STOPITER))
                return false;
            pyl_throw(vm, r);
        }
        *out = r;
        return true;
    }
    case 2: { // filter
        auto sa = s.slot(VAL_NONE);
        auto sr = s.slot(VAL_NONE);
        while (true) {
            Value a;
            if (!pyl_iternext(vm, ITS()[0], &a))
                return false;
            s.set(sa, a);
            Value fn = IT()->fn; // 拉取是 GC 点：重取
            bool keep;
            if (fn == VAL_NONE) {
                keep = pyl_truthy(vm, s.get(sa)); // None = 完整真值过滤（CPython 同）
            } else {
                Value av = s.get(sa);
                Value r;
                int rc = pyl_pcall(vm, fn, &av, 1, &r);
                if (rc) {
                    if (exc_is(vm, r, EXC_STOPITER))
                        return false;
                    pyl_throw(vm, r);
                }
                s.set(sr, r);
                keep = pyl_truthy(vm, s.get(sr));
            }
            if (keep) {
                *out = s.get(sa);
                return true;
            }
        }
    }
    case 3: {                // zip
        int32_t n = IT()->n; // 构造后不变
        if (n == 0)
            return false; // zip：零源恒空迭代器（CPython 同）
        ScratchMem sc;
        Value *args = (Value *)sc.get(vm, (size_t)n * sizeof(Value));
        uint32_t rbase = s.co->roots_n; // s.keep 的顺序即 args 下标
        int32_t failed = -1;
        for (int32_t i = 0; i < n; i++) { // nogc: 取出值逐个 s.keep 挂根（RootScope s 本函数级回收）
            if (!pyl_iternext(vm, ITS()[i], &args[i])) {
                failed = i;
                break;
            }
            s.pin(args[i]);
        }
        if (failed < 0) // 后续拉取可能搬迁前面的值：建元组前从根槽刷新
            for (int32_t i = 0; i < n; i++)
                args[i] = s.co->roots[rbase + (uint32_t)i];
        if (failed >= 0) {
            sc.release(vm);
            bool strict = IT()->strict != 0; // 重取（上面的拉取是 GC 点）
            if (!strict)
                return false;
            if (failed > 0) { // 短侧：CPython 立即报错、不扫其余（3.12 bltinmodule.c 同型）
                if (failed == 1)
                    pyl_error(vm, EXC_VALUE, "zip() argument %d is shorter than argument %d", failed + 1, failed);
                pyl_error(vm, EXC_VALUE, "zip() argument %d is shorter than arguments 1-%d", failed + 1, failed);
            }
            for (int32_t j = 1; j < n; j++) { // 长侧：按序扫，首个仍产出者即报
                Value extra;
                // nogc: extra 只判"是否仍有产出"即弃（布尔用途，产出值不入任何容器）
                if (pyl_iternext(vm, ITS()[j], &extra)) {
                    if (j == 1)
                        pyl_error(vm, EXC_VALUE, "zip() argument %d is longer than argument %d", j + 1, j);
                    pyl_error(vm, EXC_VALUE, "zip() argument %d is longer than arguments 1-%d", j + 1, j);
                }
            }
            return false; // 其余全耗尽 → 正常结束（CPython 同）
        }
        *out = v_ptrv(pyl_new_tuple(vm, args, (uint32_t)n));
        sc.release(vm);
        return true;
    }
    case 5: {
        Value a;
        if (!pyl_iternext(vm, ITS()[0], &a))
            return false;
        s.pin(a);
        int64_t idx = IT()->aux; // 拉取是 GC 点：重取计数
        if (idx == INT64_MAX)    // CPython：序号越过 int64 报错
            pyl_error(vm, EXC_OVERFLOW, "enumerate counter overflow");
        IT()->aux = idx + 1;
        Value kv[2] = {pyl_int(vm, idx), a};
        s.pin(kv[0]); // pyl_int 超 int48 会分配——建 tuple 前挂根
        *out = v_ptrv(pyl_new_tuple(vm, kv, 2));
        return true;
    }
    case 6: {
        int64_t idx = IT()->aux;
        if (idx < 0)
            return false;
        IT()->aux = idx - 1;
        Value seq = ITS()[0];
        GCObject *o = v_ptr(seq);
        // 每次取都按当前长度校验（CPython list_reverseiterator 同）
        switch (o->tt) {
        case T_LIST: {
            List *L = (List *)o;
            if (idx >= (int64_t)L->size)
                return false;
            *out = L->items[idx];
            return true;
        }
        case T_TUPLE: {
            Tuple *T = (Tuple *)o;
            if (idx >= (int64_t)T->len)
                return false;
            *out = T->items[idx];
            return true;
        }
        case T_BYTES: {
            Bytes *B = (Bytes *)o;
            if (idx >= (int64_t)B->len)
                return false;
            *out = v_int48(B->data[idx]);
            return true;
        }
        case T_BYTEARRAY: {
            ByteArray *A = (ByteArray *)o;
            if (idx >= (int64_t)A->size)
                return false;
            *out = v_int48(A->data[idx]);
            return true;
        }
        case T_RANGE: {
            Range *R = (Range *)o;
            *out = pyl_int(vm, (int64_t)((__int128)R->start + (__int128)R->step * idx));
            return true;
        }
        default:
            return false; // 构造时只放行上述类型（见 n_reversed）
        }
    }
    case 7: { // reversed(range) 惰性（元素数 > int64）：aux=当前值，strict=done
        if (IT()->strict)
            return false;
        Range *R = (Range *)v_ptr(ITS()[0]);
        int64_t cur = IT()->aux;
        __int128 nxt = (__int128)cur - (__int128)R->step;
      if (R->step > 0 ? nxt < (__int128)R->start : nxt > (__int128)R->start)
          IT()->strict = 1;
      else
          IT()->aux = (int64_t)nxt;
      *out = pyl_int(vm, cur);
      return true;
    }
    case 8: case 9: case 10: case 11: case 12: case 13: case 14: case 15: case 16: case 17:
        return itertools_natiter_next(vm, self, out);
    default: { // callable iterator：fn == sentinel 即停（== 走 pyl_eq 全语义）
        Value d0 = VAL_NONE;
        Value r;
        int rc = pyl_pcall(vm, IT()->fn, &d0, 0, &r);
        if (rc) {
            if (exc_is(vm, r, EXC_STOPITER))
                return false;
            pyl_throw(vm, r);
        }
        auto sr = s.slot(r); // pyl_eq 可跑 __eq__：r 也要按槽重取
        if (pyl_eq(vm, s.get(sr), IT()->sentinel))
            return false;
        *out = s.get(sr);
        return true;
    }
    }
}

Value n_callable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);

Value n_iter(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs == 1)
        return pyl_getiter(vm, ARG(0));
    if (nargs == 2) {
        if (n_callable(vm, args_base, 1, Handle<Dict>()) != VAL_TRUE)
            pyl_error(vm, EXC_TYPE, "iter(object, sentinel): object must be callable");
        return nat_make(vm, 4, 0, ARG(0), ARG(1), 0, nullptr);
    }
    pyl_error(vm, EXC_TYPE, "iter expected at most 2 arguments, got %d", nargs);
}

Value n_next(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value out;
    if (pyl_iternext(vm, ARG(0), &out))
        return out;
    if (nargs >= 2)
        return ARG(1); // next(it, default)
    pyl_throw(vm, pyl_make_exc(vm, EXC_STOPITER, ""));
}
PyResumeKind pyl_resume_native_kind(NativeFn fn) {
    if (!fn)
        return PY_RESUME_NONE;
    if (fn == &n_next)
        return PY_RESUME_NEXT;
    if (fn == pyl_gen_send_fn())
        return PY_RESUME_SEND;
    if (fn == pyl_gen_throw_fn())
        return PY_RESUME_THROW;
    if (fn == pyl_gen_close_fn())
        return PY_RESUME_CLOSE;
    return PY_RESUME_NONE;
}

Value n_callable(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value v = ARG(0);
    if (!v_is_ptr(v))
        return VAL_FALSE;
    switch (v_ptr(v)->tt) {
    case T_NATIVE:
    case T_FUNCTION:
    case T_BOUND:
    case T_TYPE:
    case T_WRAPPER:
    case T_LRU:
    case T_PARTIAL:
        // property 对象不可调用（precall 同判）；classmethod 对象不可自调（CPython 同——须经属性
        // 访问绑定）；staticmethod 可调（3.10+）
        if (v_ptr(v)->tt == T_WRAPPER && ((Wrapper *)v_ptr(v))->kind != W_STATICMETHOD)
            return VAL_FALSE;
        return VAL_TRUE;
    case T_INSTANCE: {
        Instance *in = (Instance *)v_ptr(v);
        return type_find_attr(vm, in->type, pyl_str_c(vm, "__call__")) != VAL_UNDEF ? VAL_TRUE : VAL_FALSE;
    }
    case T_PLUGIN: {
        PluginObj *po = (PluginObj *)v_ptr(v);
        const pyl_obj_hooks *hk = po->hooks;
        return (hk && PYL_OBJ_HAS(hk, call) && hk->call) ? VAL_TRUE : VAL_FALSE;
    }
    default:
        return VAL_FALSE;
    }
}

// ---------------- 迭代类内置 ----
Value n_sorted(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    NARGC(nargs, 1);
    Root<List> l(vm, pyl_new_list(vm)); // 迭代源可为生成器：跨 resume 挂根
    // kw 由调用方（precall/TAILCALL 的 Root<Value>）保活，但本函数内是裸 Dict*：迭代源可跑用户
    // __iter__/__next__ 触发 minor，dict 被复制后旧地址即悬垂。跨迭代一律从根槽重取。
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    // 迭代器+当前元素双根：迭代器（容器源会现造 T_ITER / 脚本 __iter__ 亦现造）与当前元素在 next 之后可能仅存 C 局部
    IterGuard ig(vm, ARG(0));
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        list_push(vm, l, out);
    }
    // l 仍钉着跨 sort 方法查找与调用（pyl_getattr 可分配、pyl_call_kw 跑用户代码）
    Value sortm = pyl_getattr(vm, v_ptrv(l), pyl_str_c(vm, "sort"));
    pyl_call_kw(vm, sortm, nullptr, 0, KW());
    return v_ptrv(l);
}
// _count_elements(mapping, iterable)：脚本层逐元素 `d[x] = d.get(x,0)+1`是 1 次方法解析 + 2 次哈希查找
Value n_count_elements(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) { // 非 static：stdlib.cpp 挂 _collections
    NARGC(nargs, 2);
    Value mv = ARG(0);
    if (!v_is_ptr(mv) || v_ptr(mv)->tt != T_DICT)
        pyl_error(vm, EXC_TYPE, "_count_elements: mapping must be a dict");
    Dict *mp = (Dict *)v_ptr(mv);
    Root<Dict> pm(vm, mp); // dict 跨迭代（元素 __hash__/__eq__ 可重入）挂根
    RootScope scope(vm);
    RootScope::Slot pin = scope.slot(VAL_NONE); // 累加产物槽（pyl_arith 可分配）
    Root<Value> pit(vm, pyl_getiter(vm, ARG(1))); // 仅迭代器挂根；当前元素仅慢路径才挂根
    Value k;
    while (pyl_iternext(vm, pit.get(), &k)) {
        bool simple_key = !((Dict *)v_ptr(pm.value()))->generic &&
                          (v_is_int(k) || (v_is_ptr(k) && v_ptr(k)->tt == T_STR));
        if (simple_key) {
            // 简单键无用户 hash/__eq__：单次 find 探询直接命中（免 dict_get+find 双查 & 逐元素挂根）
            int32_t ei = dict_find_index(vm, ::pyl::root_arg(vm, pm), k);
            if (ei >= 0) {
                Dict *d = (Dict *)v_ptr(pm.value());
                Value cur = d->entries[ei].v;
                if (v_is_int(cur) && v_int(cur) < ((1ll << 47) - 1)) {
                    d->entries[ei].v = v_int48(v_int(cur) + 1);
                    d->version++; // 内容变更：IC 失效
                    gc_barrier_chunk(vm, (GCObject *)d, (uint32_t)ei >> 6, d->entries[ei].v);
                    continue;
                }
                Root<Value> lpk(vm, k);
                Root<Value> pcur(RootLocalTag{}, vm, cur);
                scope.set(pin, pyl_arith(vm, OP_ADD, pcur.get(), v_int48(1)));
                dict_set(vm, ::pyl::root_arg(vm, pm), lpk.get(), scope.get(pin));
                continue;
            }
            Root<Value> lpk(vm, k);
            dict_set(vm, ::pyl::root_arg(vm, pm), lpk.get(), v_int48(1));
            continue;
        }
        Root<Value> lpk(RootLocalTag{}, vm, k); // dict_get 的用户 __hash__/__eq__ 可搬迁键：后续从槽重取
        Value cur;
        if (dict_get(vm, ::pyl::root_arg(vm, pm), lpk.get(), &cur)) {
            Root<Value> pcur(vm, cur);
            scope.set(pin, pyl_arith(vm, OP_ADD, pcur.get(), v_int48(1))); // 值可能是任何数（mapping 累计形态）
            dict_set(vm, ::pyl::root_arg(vm, pm), lpk.get(), scope.get(pin));
        } else {
            dict_set(vm, ::pyl::root_arg(vm, pm), lpk.get(),
                     v_int48(1)); // 缺失直接放 1（CPython 缓存 fast_int 1 同义）
        }
    }
    return pm.value(); // 返回根槽真相：迭代中键的 __hash__/__eq__ 可搬迁该 dict
}
// reversed：定宽内建序列（list/tuple/bytes/bytearray）返回**惰性**反向迭代器（下标从 len-1 递减，每次 O(1)）
Value n_reversed(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value src = ARG(0);
    int64_t len = -1;
    if (v_is_ptr(src)) {
        GCObject *o = v_ptr(src);
        switch (o->tt) {
        case T_LIST:
            len = (int64_t)((List *)o)->size;
            break;
        case T_TUPLE:
            len = (int64_t)((Tuple *)o)->len;
            break;
        case T_BYTES:
            len = (int64_t)((Bytes *)o)->len;
            break;
        case T_BYTEARRAY:
            len = (int64_t)((ByteArray *)o)->size;
            break;
        case T_RANGE: { // 惰性：不物化（range 元素数可到 2^64；超 int64 用 kind7 惰性倒数）
            Range *r = (Range *)o;
            __int128 span = r->step > 0 ? (__int128)r->stop - r->start : (__int128)r->start - r->stop;
            if (span <= 0) {
                len = 0;
            } else {
                __int128 d = r->step > 0 ? (__int128)r->step : -(__int128)r->step;
                __int128 cnt = (span + d - 1) / d;
                if (cnt <= (__int128)INT64_MAX) {
                    len = (int64_t)cnt;
                } else {
                    __int128 last = (__int128)r->start + (__int128)r->step * (cnt - 1);
                    RootScope s(vm);
                    s.pin(src);
                    return nat_make(vm, 7, 0, VAL_NONE, VAL_NONE, 1, &src, (int64_t)last);
                }
            }
            break;
        }
        default:
            break;
        }
    }
    if (len >= 0) {
        RootScope s(vm); // keepin: nat_make 内的 gc_alloc 可触发 GC（分配补救/周期性），
                         // 分类器视 gc_alloc 为不重入故判"无 GC 点"，但 src 是栈上实参之外唯一的活引用——保住才能跨分配
        s.pin(src);      // 序列跨 gc_alloc 挂根
        return nat_make(vm, 6, 0, VAL_NONE, VAL_NONE, 1, &src, len - 1);
    }
    Root<List> l(vm, pyl_new_list(vm)); // 迭代源可为生成器：跨 resume 挂根
    IterGuard ig(vm, src);              // 同 n_sorted：迭代器+当前元素双根
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        list_push(vm, l, out);
    }
    if (l->size > 1) { // 空表 j=size-1 会无符号下溢
        for (uint32_t i = 0, j = l->size - 1; i < j; i++, j--) {
            Value t = l->items[i];
            l->items[i] = l->items[j];
            l->items[j] = t;
        }
        gc_barrier_holder(vm, (GCObject *)v_ptr(l.value())); // 元素重排：全块标脏
    }
    return v_ptrv(l);
}
// enumerate：返回**惰性**迭代器，产出与 CPython 同型（(index, value) 元组）。
Value n_enumerate(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    NARGC(nargs, 1);
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "enumerate() takes at most 2 arguments (%d given)", nargs);
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    int64_t start = 0;
    bool have_sv = nargs >= 2;
    Value sv = nargs >= 2 ? ARG(1) : VAL_NONE;
    Root<Value> lpsv(RootLocalTag{}, vm, sv); // kw 查询可重入搬迁：位置实参随 Root<Value> 更新（H24）
    if (KW()) {
        Value kv = VAL_UNDEF;
        Root<Value> lpkv(RootLocalTag{}, vm, kv);
        Str *skey = pyl_str_c(vm, "start");
        bool kw_start = dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), skey, &kv);
        for (uint32_t i = 0; i < KW()->esize; i++) {
            Value kk;
            {
                NoGCGuard ng(vm);
                Dict *kwc = KW().raw(ng);
                kk = kwc->entries[i].k;
            }
            if (kk == VAL_UNDEF)
                continue;
            if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "keywords must be strings");
            if (!str_eq((Str *)v_ptr(kk), pyl_str_c(vm, "start")))
                pyl_error(vm, EXC_TYPE, "enumerate() got an unexpected keyword argument '%s'",
                          ((Str *)v_ptr(kk))->data);
        }
        if (kw_start) {
            if (have_sv)
                pyl_error(vm, EXC_TYPE, "enumerate() got multiple values for argument 'start'");
            sv = kv;
            have_sv = true;
        }
    }
    if (have_sv && !v_as_int64(vm, sv, &start))
        pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, sv));
    RootScope s(vm);
    Value it = pyl_getiter(vm, ARG(0));
    s.pin(it); // getiter 可跑用户 __iter__——建 NatIter 前先挂根
    return nat_make(vm, 5, 0, VAL_NONE, VAL_NONE, 1, &it, start);
}
// list/tuple 同质 int48/double/str 且无 key/default：直接数组扫描（无 getiter/iternext/pyl_cmp/RootScope）。
static bool minmax_fast_seq(Value src, bool is_max, Value *out) {
    if (!v_is_ptr(src))
        return false;
    const Value *items = nullptr;
    uint32_t n = 0;
    if (v_ptr(src)->tt == T_LIST) {
        List *l = (List *)v_ptr(src);
        items = l->items;
        n = l->size;
    } else if (v_ptr(src)->tt == T_TUPLE) {
        Tuple *tp = (Tuple *)v_ptr(src);
        items = tp->items;
        n = tp->len;
    } else {
        return false;
    }
    if (n == 0)
        return false; // 空序列错误/default 语义由通用路径处理
    int kind = v_is_int(items[0]) ? 1 : (v_is_double(items[0]) ? 2
                                         : (v_is_ptr(items[0]) && v_ptr(items[0])->tt == T_STR ? 3 : 0));
    if (!kind)
        return false;
    for (uint32_t i = 1; i < n; i++) {
        if (kind == 1 && !v_is_int(items[i]))
            return false;
        if (kind == 2 && !v_is_double(items[i]))
            return false;
        if (kind == 3 && !(v_is_ptr(items[i]) && v_ptr(items[i])->tt == T_STR))
            return false;
    }
    uint32_t bi = 0;
    if (kind == 1) {
        int64_t best = v_int(items[0]);
        for (uint32_t i = 1; i < n; i++) {
            int64_t v = v_int(items[i]);
            if (is_max ? v > best : v < best) {
                best = v;
                bi = i;
            }
        }
    } else if (kind == 2) {
        double best = v_dbl(items[0]);
        for (uint32_t i = 1; i < n; i++) {
            double v = v_dbl(items[i]);
            if (is_max ? v > best : v < best) {
                best = v;
                bi = i;
            }
        }
    } else {
        Str *best = (Str *)v_ptr(items[0]);
        for (uint32_t i = 1; i < n; i++) {
            Str *v = (Str *)v_ptr(items[i]);
            uint32_t mn = best->len < v->len ? best->len : v->len;
            int c = mn ? memcmp(v->data, best->data, mn) : 0;
            bool less = c < 0 || (c == 0 && v->len < best->len);
            bool greater = c > 0 || (c == 0 && v->len > best->len);
            if (is_max ? greater : less) {
                best = v;
                bi = i;
            }
        }
    }
    *out = items[bi];
    return true;
}
// min/max 共体：补 key=（按键比较、返回原值）与 default=（仅单可迭代形参——空序列返回之；多参形参给了报 TypeError）。
static Value minmax_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, bool is_max) {
    const char *fname = is_max ? "max" : "min";
    if (nargs == 0)
        pyl_error(vm, EXC_TYPE, "%s expected at least 1 argument", fname);
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    RootScope scope(vm);
    Value keyf = VAL_NONE;
    Root<Value> lpkeyf(RootLocalTag{}, vm, keyf);   // key 回调/迭代搬迁后自动更新（kw 查询前就建根）
    RootScope::Slot pin_def = scope.slot(VAL_NONE); // default：getiter/iternext 后仍要返回
    bool has_def = false;
    if (KW()) {
        Value v;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "key"), &v))
            keyf = v;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), pyl_str_c(vm, "default"), &v)) {
            scope.set(pin_def, v);
            has_def = true;
        }
        for (uint32_t i = 0; i < KW()->esize; i++) {
            Value kk;
            {
                NoGCGuard ng(vm);
                Dict *kwc = KW().raw(ng);
                kk = kwc->entries[i].k;
            }
            if (kk == VAL_UNDEF)
                continue;
            if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "keywords must be strings");
            Str *kn = (Str *)v_ptr(kk);
            if (!(str_eq(kn, pyl_str_c(vm, "key")) || str_eq(kn, pyl_str_c(vm, "default"))))
                pyl_error(vm, EXC_TYPE, "%s() got an unexpected keyword argument '%s'", fname, kn->data);
        }
    }
    bool has_key = keyf != VAL_NONE;
    if (nargs == 1 && !has_key && !has_def) {
        Value fast_out;
        if (minmax_fast_seq(ARG(0), is_max, &fast_out))
            return fast_out;
    }
    RootScope::Slot pin_best = scope.slot(VAL_NONE);  // 当前最优槽：换值不换槽
    RootScope::Slot pin_kbest = scope.slot(VAL_NONE); // 最优的键（无 key 时即 best）
    RootScope::Slot pin_v = scope.slot(VAL_NONE);     // 当前元素槽：跨 pyl_cmp / key 调用重入保活
    RootScope::Slot pin_kv = scope.slot(VAL_NONE);    // 当前元素的键（key 调用的产物）
    Value best, v, kv;
    if (nargs == 1) { // 单可迭代参数
        Value it = pyl_getiter(vm, ARG(0));
        Root<Value> lpit(RootLocalTag{}, vm, it); // 迭代器跨 __lt__/key 重入自动更新
        if (!pyl_iternext(vm, it, &best)) {
            if (has_def)
                return scope.get(pin_def); // getiter 可能已搬走 default
            pyl_error(vm, EXC_VALUE, "%s() arg is an empty sequence", fname);
        }
        scope.set(pin_best, best);
        scope.set(pin_kbest, has_key ? pyl_call(vm, keyf, &best, 1) : best);
        while (true) {
            if (!pyl_iternext(vm, it, &v))
                break;
            scope.set(pin_v, v);
            kv = has_key ? pyl_call(vm, keyf, &v, 1) : v;
            scope.set(pin_kv, kv);
            // 严格比较：pyl_cmp 对 NaN 返回 2（无序）
            int c = pyl_cmp(vm, kv, scope.get(pin_kbest));
            if (is_max ? c == 1 : c == -1) {
                // pyl_cmp（用户 __lt__）可能触发搬迁：最优元素/键从根槽重取
                scope.set(pin_best, scope.get(pin_v));
                scope.set(pin_kbest, scope.get(pin_kv));
            }
        }
        return scope.get(pin_best);
    }
    if (has_def)
        pyl_error(vm, EXC_TYPE, "Cannot specify a default for %s() with multiple positional arguments", fname);
    best = ARG(0);
    scope.set(pin_best, best);
    scope.set(pin_kbest, has_key ? pyl_call(vm, keyf, &best, 1) : best);
    for (int i = 1; i < nargs; i++) {
        v = ARG(i);
        scope.set(pin_v, v);
        kv = has_key ? pyl_call(vm, keyf, &v, 1) : v;
        scope.set(pin_kv, kv);
        int c = pyl_cmp(vm, kv, scope.get(pin_kbest)); // nogc: 每轮只产出比较结果，跨轮值在槽里
        if (is_max ? c == 1 : c == -1) {
            scope.set(pin_best, scope.get(pin_v));
            scope.set(pin_kbest, scope.get(pin_kv));
        }
    }
    return scope.get(pin_best);
}
Value n_min(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return minmax_impl(vm, args_base, nargs, kw, false);
}
Value n_max(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return minmax_impl(vm, args_base, nargs, kw, true);
}

Value n_sum(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    NARGC(nargs, 1);
    if (!kw && nargs <= 2 && v_is_ptr(ARG(0))) {
        Value acc0 = nargs >= 2 ? ARG(1) : v_int48(0);
        if (v_is_int(acc0)) {
            int64_t init = v_int(acc0);
            GCObject *seq = v_ptr(ARG(0));
            if (seq->tt == T_LIST) {
                List *l = (List *)seq;
                if (l->size >= 32) {
                    int64_t sum_out = 0;
                    if (::pyl::simd::sum_int48_values(l->items, l->size, init, &sum_out))
                        return v_int48(sum_out);
                } else {
                    int64_t s = init;
                    bool ok = true;
                    for (uint32_t i = 0; i < l->size; i++) {
                        Value e = l->items[i];
                        if (!v_is_int(e)) {
                            ok = false;
                            break;
                        }
                        s += v_int(e);
                        if (!i_fits48(s)) {
                            ok = false;
                            break;
                        }
                    }
                    if (ok)
                        return v_int48(s);
                }
            } else if (seq->tt == T_TUPLE) {
                Tuple *t = (Tuple *)seq;
                if (t->len >= 32) {
                    int64_t sum_out = 0;
                    if (::pyl::simd::sum_int48_values(t->items, t->len, init, &sum_out))
                        return v_int48(sum_out);
                } else {
                    int64_t s = init;
                    bool ok = true;
                    for (uint32_t i = 0; i < t->len; i++) {
                        Value e = t->items[i];
                        if (!v_is_int(e)) {
                            ok = false;
                            break;
                        }
                        s += v_int(e);
                        if (!i_fits48(s)) {
                            ok = false;
                            break;
                        }
                    }
                    if (ok)
                        return v_int48(s);
                }
            } else if (seq->tt == T_RANGE) {
                Range *r = (Range *)seq;
                uint64_t cnt = range_count(r);
                if (cnt <= (1ull << 32)) {
                    __int128 c = (__int128)cnt;
                    __int128 sum = c * (2 * (__int128)r->start + (c - 1) * (__int128)r->step) / 2;
                    __int128 tot = (__int128)init + sum;
                    if (tot >= (__int128)INT64_MIN && tot <= (__int128)INT64_MAX)
                        return pyl_int(vm, (int64_t)tot);
                }
            }
        }
    }
    RootScope scope(vm);
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    Value acc = nargs >= 2 ? ARG(1) : v_int48(0);
    Root<Value> lpacc(RootLocalTag{}, vm, acc); // kw 查询与 getiter 可重入搬迁：累加器随 Root<Value> 更新（H24）
    if (KW()) {
        Value kv = VAL_UNDEF;
        Root<Value> lpkv(RootLocalTag{}, vm, kv);
        Str *skey = pyl_str_c(vm, "start");
        bool kw_start = dict_get_str_internal(vm, ::pyl::root_arg(vm, KW()), skey, &kv);
        for (uint32_t i = 0; i < KW()->esize; i++) {
            Value kk;
            {
                NoGCGuard ng(vm);
                Dict *kwc = KW().raw(ng);
                kk = kwc->entries[i].k;
            }
            if (kk == VAL_UNDEF)
                continue;
            if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
                pyl_error(vm, EXC_TYPE, "keywords must be strings");
            if (!str_eq((Str *)v_ptr(kk), pyl_str_c(vm, "start")))
                pyl_error(vm, EXC_TYPE, "sum() got an unexpected keyword argument '%s'", ((Str *)v_ptr(kk))->data);
        }
        if (kw_start) {
            if (nargs >= 2)
                pyl_error(vm, EXC_TYPE, "sum() got multiple values for argument 'start'");
            acc = kv;
        }
    }
    int mode = v_is_int(acc) ? 1 : (v_is_double(acc) ? 2 : 0);
    __int128 is = mode == 1 ? v_int(acc) : 0;
    double hi = mode == 2 ? v_dbl(acc) : 0.0, lo = 0.0; // CompensatedSum：hi 累加值、lo 丢失低位补偿
    if (mode == 1 && v_is_ptr(ARG(0))) {
        GCObject *seq = v_ptr(ARG(0));
        if (seq->tt == T_LIST && ((List *)seq)->size >= 32) {
            int64_t sum_out = 0;
            if (::pyl::simd::sum_int48_values(((List *)seq)->items, ((List *)seq)->size, (int64_t)is, &sum_out))
                return v_int48(sum_out);
        } else if (seq->tt == T_TUPLE && ((Tuple *)seq)->len >= 32) {
            int64_t sum_out = 0;
            if (::pyl::simd::sum_int48_values(((Tuple *)seq)->items, ((Tuple *)seq)->len, (int64_t)is, &sum_out))
                return v_int48(sum_out);
        } else if (seq->tt == T_RANGE) {
            Range *r = (Range *)seq;
            uint64_t cnt = range_count(r);
            // 等差求和闭式：cnt*(2*start+(cnt-1)*step)/2；仅 cnt<=2^32 防 __int128 溢出，越界/超 i64 回退通用循环
            if (cnt <= (1ull << 32)) {
                __int128 c = (__int128)cnt;
                __int128 sum = c * (2 * (__int128)r->start + (c - 1) * (__int128)r->step) / 2;
                __int128 tot = is + sum;
                if (tot >= (__int128)INT64_MIN && tot <= (__int128)INT64_MAX)
                    return pyl_int(vm, (int64_t)tot);
            }
        } else if (seq->tt == T_BYTES || seq->tt == T_BYTEARRAY) {
            const uint8_t *p = v_bl_data(ARG(0));
            uint32_t n = v_bl_len(ARG(0));
            int64_t s = 0;
            for (uint32_t i = 0; i < n; i++)
                s += p[i];
            __int128 tot = is + (__int128)s;
            if (tot >= -((__int128)1 << 47) && tot <= ((__int128)1 << 47) - 1)
                return v_int48((int64_t)tot);
        }
    }
    Value it = pyl_getiter(vm, ARG(0)), v;
    Root<Value> lpit(RootLocalTag{}, vm, it); // 迭代器跨元素运算重入自动更新
    RootScope::Slot pin_acc = scope.slot(acc); // 累加器槽：换值不换槽
    const bool sum_nat = v_is_ptr(it) && v_ptr(it)->tt == T_NATITER;
    while (true) {
        if (sum_nat) {
            if (!natiter_next(vm, it, &v))
                break;
        } else if (!pyl_iternext(vm, it, &v)) {
            break;
        }
        bool from_int = false; // 本轮由整数快路径回落（CPython：其后结果若已是 float，接续浮点补偿路径）
        if (mode == 1) {
            __int128 b;
            if (v_is_int(v))
                b = v_int(v);
            else if (v == VAL_TRUE)
                b = 1;
            else if (v == VAL_FALSE)
                b = 0;
            else
                b = 0, mode = 0; // 异类元素
            __int128 ns = is + b;
            if (mode == 1 && !i_fits48((int64_t)ns))
                mode = 0; // 越界：is 仍是 int48，交 pyl_arith 晋升
            else if (mode == 1) {
                is = ns;
                continue;
            }
            acc = v_int48((int64_t)is);
            scope.set(pin_acc, acc);
            from_int = true;
        } else if (mode == 2) {
            double x;
            if (v_is_double(v))
                x = v_dbl(v);
            else if (v_is_int(v))
                x = (double)v_int(v);
            else if (v == VAL_TRUE)
                x = 1.0;
            else if (v == VAL_FALSE)
                x = 0.0;
            else if (v_is_bigint(v) || (v_is_ptr(v) && v_ptr(v)->tt == T_INT64))
                x = v_as_double(vm, v); // CPython PyLong_Check：整数一律转 double 入补偿累加（超界抛 OverflowError）
            else
                x = 0.0, mode = 0; // 其它类型：回落通用（pyl_arith 做运算符分派）
            if (mode == 2) {
                double t = hi + x; // cs_add（Neumaier）：大者减和加小者，得丢失的低位
                lo += (fabs(hi) >= fabs(x)) ? (hi - t) + x : (x - t) + hi;
                hi = t;
                continue;
            }
            // cs_to_double：补偿非零且有限才并回（NaN/inf 不污染结果）
            acc = v_dblv((lo != 0.0 && std::isfinite(lo)) ? hi + lo : hi);
            scope.set(pin_acc, acc);
        }
        acc = pyl_arith(vm, OP_ADD, scope.get(pin_acc), v); // iternext 可能搬迁累加器
        scope.set(pin_acc, acc);
        // CPython builtin_sum 的两个快路径是顺序的两段
        if (from_int && v_is_double(acc)) {
            mode = 2;
            hi = v_dbl(acc);
            lo = 0.0;
        }
    }
    if (mode == 1)
        return v_int48((int64_t)is); // 恒在 int48 域内
    if (mode == 2)
        return v_dblv((lo != 0.0 && std::isfinite(lo)) ? hi + lo : hi);
    // 通用路径：收尾那次 pyl_iternext 抛 StopIteration 前会跑 GC，acc 局部可能已陈旧
    return scope.get(pin_acc);
}
static inline bool fast_truthy(VM &vm, Value v) {
    if (v == VAL_TRUE)
        return true;
    if (v == VAL_FALSE || v == VAL_NONE)
        return false;
    if (v_is_int(v))
        return v_int(v) != 0;
    if (v_is_double(v))
        return v_dbl(v) != 0.0;
    return pyl_truthy(vm, v);
}
Value n_any(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value seq = ARG(0);
    if (v_is_ptr(seq)) {
        uint8_t tt = v_ptr(seq)->tt;
        if (tt == T_LIST) {
            Root<Value> lp(RootLocalTag{}, vm, seq);
            for (uint32_t i = 0;; i++) {
                List *l = (List *)v_ptr(seq);
                if (i >= l->size)
                    return VAL_FALSE;
                if (fast_truthy(vm, l->items[i]))
                    return VAL_TRUE;
            }
        }
        if (tt == T_TUPLE) {
            Root<Value> lp(RootLocalTag{}, vm, seq);
            uint32_t n = ((Tuple *)v_ptr(seq))->len;
            for (uint32_t i = 0; i < n; i++) {
                if (fast_truthy(vm, ((Tuple *)v_ptr(seq))->items[i]))
                    return VAL_TRUE;
            }
            return VAL_FALSE;
        }
    }
    RootScope scope(vm);
    Value it = pyl_getiter(vm, seq), v;
    Root<Value> lpit(RootLocalTag{}, vm, it);
    while (true) {
        if (!pyl_iternext(vm, it, &v))
            break;
        if (fast_truthy(vm, v))
            return VAL_TRUE;
    }
    return VAL_FALSE;
}
Value n_all(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    NARGC(nargs, 1);
    Value seq = ARG(0);
    if (v_is_ptr(seq)) {
        uint8_t tt = v_ptr(seq)->tt;
        if (tt == T_LIST) {
            Root<Value> lp(RootLocalTag{}, vm, seq);
            for (uint32_t i = 0;; i++) {
                List *l = (List *)v_ptr(seq);
                if (i >= l->size)
                    return VAL_TRUE;
                if (!fast_truthy(vm, l->items[i]))
                    return VAL_FALSE;
            }
        }
        if (tt == T_TUPLE) {
            Root<Value> lp(RootLocalTag{}, vm, seq);
            uint32_t n = ((Tuple *)v_ptr(seq))->len;
            for (uint32_t i = 0; i < n; i++) {
                if (!fast_truthy(vm, ((Tuple *)v_ptr(seq))->items[i]))
                    return VAL_FALSE;
            }
            return VAL_TRUE;
        }
    }
    RootScope scope(vm);
    Value it = pyl_getiter(vm, seq), v;
    Root<Value> lpit(RootLocalTag{}, vm, it);
    while (true) {
        if (!pyl_iternext(vm, it, &v))
            break;
        if (!fast_truthy(vm, v))
            return VAL_FALSE;
    }
    return VAL_TRUE;
}
Value n_zip(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    bool strict = false;
    // kw 由调用方保活但本函数持裸 Dict*：strict 的真值判定可跑 __bool__（搬迁 GC），
    // 之后继续按旧 kw->entries 遍历即悬垂。跨判定从根槽重取。
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    if (KW() && KW()->esize) {
        for (uint32_t i = 0; i < KW()->esize; i++) { // nogc: 键/值只读名与真值，不入新容器
            Value k, kv;
            {
                NoGCGuard ng(vm);
                Dict *kwc = KW().raw(ng);
                k = kwc->entries[i].k;
                kv = kwc->entries[i].v;
            }
            if (k == VAL_UNDEF)
                continue;
            if (v_is_ptr(k) && v_ptr(k)->tt == T_STR && str_eq((Str *)v_ptr(k), pyl_str_c(vm, "strict"))) {
                strict = pyl_truthy(vm, kv); // 非常规真值对象走 __bool__（CPython PyObject_IsTrue 同型）
            } else {
                Str *sn = v_is_ptr(k) && v_ptr(k)->tt == T_STR ? (Str *)v_ptr(k) : nullptr;
                pyl_error(vm, EXC_TYPE, "zip() got an unexpected keyword argument '%.*s'", sn ? (int)sn->len : 1,
                          sn ? sn->data : "?");
            }
        }
    }
    if (nargs > SCRATCH_MAX_N)
        pyl_error(vm, EXC_TYPE, "zip() too many iterables");
    ScratchMem isc;
    const size_t nit = (size_t)nargs;
    void *zmem = nit ? isc.get(vm, nit * sizeof(Value) + nit * sizeof(uint32_t)) : nullptr;
    Value *iters = (Value *)zmem;
    uint32_t *zslots = (uint32_t *)((char *)zmem + nit * sizeof(Value));
    RootScope s(vm);
    for (int i = 0; i < nargs; i++) { // 后位 __iter__ 可搬迁先建迭代器：根槽存真相
        iters[i] = pyl_getiter(vm, ARG(i));
        zslots[i] = s.slot(iters[i]).idx;
    }
    for (int i = 0; i < nargs; i++)
        iters[i] = s.get(RootScope::Slot{zslots[i]}); // 重取
    Value r = nat_make(vm, 3, strict ? 1 : 0, VAL_NONE, VAL_NONE, nargs, iters);
    isc.release(vm);
    return r;
}

// super([cls[, obj]])：零参/单参/两参
Value n_super(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Type *cls = nullptr;
    Value obj = VAL_NONE;
    Value bind = VAL_UNDEF; // 经本代理取到的方法绑定到谁；VAL_UNDEF = 绑定到 obj（常规）
    if (nargs >= 2) {
        if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_TYPE))
            pyl_error(vm, EXC_TYPE, "super() argument 1 must be a class");
        cls = (Type *)v_ptr(ARG(0));
        obj = ARG(1);
    } else {
        bool explicit_cls = false;
        if (nargs == 1) {
            if (!(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_TYPE))
                pyl_error(vm, EXC_TYPE, "super() argument 1 must be a class");
            cls = (Type *)v_ptr(ARG(0));
            explicit_cls = true;
        }
        // 零参/单参：当前帧首参 self（实例）或 cls（类）；零参时起点类 = 持有当前执行函数的类
        Frame *ci = vm.co->ci;
        Value self = ci->base ? ci->base[0] : VAL_NONE;
        Type *t = nullptr;  // 第一搜索范围：首参的类型（实例的类型 / 首参类自己）
        Type *t2 = nullptr; // 第二搜索范围：首参的元类（仅首参是类时有）
        if (v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE)
            t = ((Instance *)v_ptr(self))->type;
        else if (v_is_ptr(self) && v_ptr(self)->tt == T_TYPE) {
            t = (Type *)v_ptr(self);
            t2 = t->meta ? t->meta : vm.prim_types[PK_TYPE];
        } else if (!explicit_cls) {
            pyl_error(vm, EXC_RUNTIME, "super(): no self in current frame (use super(Cls, obj))");
        }
        Str *mname = (ci->proto && ci->proto->name) ? ci->proto->name : nullptr;
        if (t) {
            obj = self;
            if (explicit_cls) {
                auto in_mro = [](Type *scope, Type *target) -> bool {
                    for (uint32_t i = 0; i < scope->nmro; i++)
                        if (scope->mro[i] == target)
                            return true;
                    return false;
                };
                if (!in_mro(t, cls) && t2 && in_mro(t2, cls)) {
                    obj = v_ptrv(t2);
                    if (mname && !str_eq(mname, pyl_str_c(vm, "__new__")))
                        bind = self;
                }
            } else {
                Value curfn = ci->func ? *ci->func : VAL_NONE; // 当前执行 Function
                cls = t;                                       // 回退
                // 在 scope 的 MRO 上找"字典里以 mname 存着 curfn"的类。
                auto holder = [&](Type *scope) -> Type * {
                    if (!(mname && v_is_ptr(curfn) && v_ptr(curfn)->tt == T_FUNCTION))
                        return nullptr;
                    for (uint32_t i = 0; i < scope->nmro; i++) {
                        Dict *d = scope->mro[i]->dict;
                        Value v;
                        if (d && dict_get_str_internal(vm, ::pyl::root_arg(vm, d), mname, &v)) {
                            bool same = v == curfn;
                            if (!same && v_is_ptr(v) && v_ptr(v)->tt == T_WRAPPER)
                                same = ((Wrapper *)v_ptr(v))->a == curfn;
                            if (same)
                                return scope->mro[i];
                        }
                    }
                    return nullptr;
                };
                Type *h = holder(t);
                if (h) {
                    cls = h; // 定义在首参类（或其基类）里：obj = 首参（__new__(cls) / classmethod）
                } else if (t2 && (h = holder(t2))) {
                    // 定义在首参的元类 M 里：obj = M 本身
                    cls = h;
                    obj = v_ptrv(t2);
                    if (mname && !str_eq(mname, pyl_str_c(vm, "__new__")))
                        bind = self;
                }
            }
        }
    }
    Super *sp = (Super *)gc_alloc(vm, T_SUPER, sizeof(Super)); // gc_alloc 不清零：字段逐一初始化
    sp->cls = cls;
    sp->obj = obj;
    sp->bind = bind;
    // Super 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：cls/obj/bind 可为幼年引用（审计-11 C2）
    gc_barrier(vm, (GCObject *)sp, v_ptrv(sp->cls));
    gc_barrier(vm, (GCObject *)sp, sp->obj);
    gc_barrier(vm, (GCObject *)sp, sp->bind);
    return v_ptrv(sp);
}


} // namespace pyl

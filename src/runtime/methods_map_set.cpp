// methods_map_set.cpp — dict、mappingproxy、set 与 slice 方法

#include "methods_internal.h"

namespace pyl {

// ---------------- dict ----
static Value m_dict_get(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "get");
    Dict *d = methods_as_dict(vm, MSELF, "get");
    Value out;
    if (dict_get(vm, ::pyl::root_arg(vm, d), MARG(1), &out))
        return out;
    return MNARG(2) ? MARG(2) : VAL_NONE;
}
static Value m_dict_keys(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    Dict *d = methods_as_dict(vm, MSELF, "keys");
    return v_ptrv(pyl_new_dictview(vm, d, 0));
}
static Value m_dict_values(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    Dict *d = methods_as_dict(vm, MSELF, "values");
    return v_ptrv(pyl_new_dictview(vm, d, 1));
}
static Value m_dict_items(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    Dict *d = methods_as_dict(vm, MSELF, "items");
    return v_ptrv(pyl_new_dictview(vm, d, 2));
}
static Value m_dict_setdefault(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "setdefault");
    Dict *d0 = methods_as_dict(vm, MSELF, "setdefault"); // 类型校验
    Value def = MNARG(2) ? MARG(2) : VAL_NONE;
    Value out = VAL_NONE;
    if (dict_try_setdefault_fast(vm, d0, MARG(1), def, &out))
        return out; // 无分配单次探测（命中/插入均可，无扩容需求时）
    if (dict_setdefault_plain_fast(vm, ::pyl::root_arg(vm, d0), MARG(1), def, &out))
        return out; // 单次探测快路径（plain 键无重入，含扩容/清墓碑）
    Root<Value> pd(vm, MSELF); // 键 __hash__/__eq__ 重入：dict 与键/默认值都可能搬迁
    Root<Value> pk(vm, MARG(1));
    if (dict_get(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(pd.get())), pk.get(), &out))
        return out;
    Root<Value> pv(vm, def);
    dict_set(vm, ::pyl::root_arg(vm, (Dict *)v_ptr(pd.get())), pk.get(), pv.get());
    return pv.get();
}
static Value m_dict_update(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (MNARG(2))
        pyl_error(vm, EXC_TYPE, "update() takes at most 1 positional argument (%d given)", nargs - 1);
    methods_as_dict(vm, MSELF, "update"); // 类型校验
    Root<Value> pd(vm, MSELF);            // 目标 dict 跨键 __hash__ 重入：每轮从槽重取
    auto D = [&]() -> Dict * { return (Dict *)v_ptr(pd.get()); };
    // kw 在位置实参处理期间也可能被搬走（dict_set 跑键 __hash__/__eq__）：Handle 槽随 GC 更新，
    // 关键字分支每轮从槽重取。
    if (MNARG(1)) { // 位置实参（映射/键值对序列）在前，关键字实参后应用（CPython dict.update 同序）
        Value src_v = MARG(1);
        // mappingproxy（类 __dict__ 视图）是映射：按底层字典（视图留在实参槽上保活）
        if (v_is_ptr(src_v) && v_ptr(src_v)->tt == T_MAPPINGPROXY)
            src_v = v_ptrv(((MappingProxy *)v_ptr(src_v))->d);
        src_v = pyl_payload(vm, src_v, PK_DICT); // dict 子类实例：按载荷（实例留在实参槽上保活）
        if (v_is_ptr(src_v) && v_ptr(src_v)->tt == T_DICT) {
            Root<Value> lps(RootLocalTag{}, vm, src_v); // 源字典跨键 __hash__ 重入：每轮重取
            if (!dict_merge_plain(vm, pd.get(), src_v)) {
                uint32_t src_gen0 = ((Dict *)v_ptr(src_v))->gen;
                Root<Value> pk(vm, VAL_NONE), pv(vm, VAL_NONE); // 循环复用根槽
                for (uint32_t i = 0; i < ((Dict *)v_ptr(src_v))->esize; i++) {
                    Dict *src = (Dict *)v_ptr(src_v);
                    if (src->gen != src_gen0)
                        pyl_error(vm, EXC_RUNTIME, "dict mutated during update");
                    if (src->entries[i].k == VAL_UNDEF)
                        continue;
                    Value k = src->entries[i].k, v = src->entries[i].v;
                    pk.rebind(k);
                    pv.rebind(v);
                    dict_set(vm, ::pyl::root_arg(vm, D()), pk.get(), pv.get());
                }
            }
        } else {
            IterGuard ig(vm, MARG(1)); // L3：fresh T_ITER/当前对跨 dict_set 重入双根
            Value kv;
            Root<Value> pkt(vm, VAL_NONE), pvt(vm, VAL_NONE); // 循环复用根槽
            while (true) {
                if (!ig.next(&kv))
                    break;
                if (v_is_ptr(kv) && v_ptr(kv)->tt == T_TUPLE && ((Tuple *)v_ptr(kv))->len == 2) {
                    Tuple *t = (Tuple *)v_ptr(kv);
                    Value kt = t->items[0], vt = t->items[1];
                    pkt.rebind(kt);
                    pvt.rebind(vt);
                    dict_set(vm, ::pyl::root_arg(vm, D()), pkt.get(), pvt.get());
                } else if (v_is_ptr(kv) && v_ptr(kv)->tt == T_LIST && ((List *)v_ptr(kv))->size == 2) {
                    List *lst = (List *)v_ptr(kv);
                    Value kl = lst->items[0], vl = lst->items[1];
                    pkt.rebind(kl);
                    pvt.rebind(vl);
                    dict_set(vm, ::pyl::root_arg(vm, D()), pkt.get(), pvt.get());
                } else {
                    IterGuard ig2(vm, kv);
                    Value k = VAL_UNDEF, v = VAL_UNDEF, extra;
                    if (!ig2.next(&k))
                        pyl_error(vm, EXC_VALUE, "dictionary update sequence element has length 0; 2 is required");
                    pkt.rebind(k);
                    if (!ig2.next(&v))
                        pyl_error(vm, EXC_VALUE, "dictionary update sequence element has length 1; 2 is required");
                    pvt.rebind(v);
                    if (ig2.next(&extra))
                        pyl_error(vm, EXC_VALUE, "dictionary update sequence element has length > 2; 2 is required");
                    dict_set(vm, ::pyl::root_arg(vm, D()), pkt.get(), pvt.get()); // 取 v/extra 的迭代重入后从槽重取
                }
            }
        }
    } // MNARG(1) 位置实参分支收口
    // 关键字实参：与上面映射分支同款防重入（dict_set 跑键 __hash__/__eq__ 期间用户代码可改写
    // kw——逐条按位拷出钉住；遍历一律 esize）
    if (kw) {
        Root<Value> pk(vm, VAL_NONE), pv(vm, VAL_NONE); // 循环复用根槽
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
            pk.rebind(k);
            pv.rebind(v);
            dict_set(vm, ::pyl::root_arg(vm, D()), pk.get(), pv.get());
        }
    }
    return VAL_NONE;
}
static Value m_dict_pop(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "pop");
    Dict *d = methods_as_dict(vm, MSELF, "pop");
    bool applied = false;
    Value out;
    if (dict_pop_fast(vm, ::pyl::root_arg(vm, d), MARG(1), &out, &applied))
        return out; // int48/str 键：单次探测定位 index 槽并直接删除
    if (applied) { // 快路径确认未命中（键类型无重入）
        if (MNARG(2))
            return MARG(2);
        Str *r = pyl_repr(vm, MARG(1));
        pyl_error(vm, EXC_KEY, "%s", r->data);
    }
    // 异型/重入键：原路径（定位一次、按当时的下标删）
    int32_t ei = dict_find_index(vm, ::pyl::root_arg(vm, d), MARG(1)); // 本函数唯一一次用户代码
    if (ei >= 0) {
        d = methods_as_dict(vm, MSELF, "pop"); // v8：__hash__/__eq__ 可能搬走 self
        Value vv = d->entries[ei].v;
        dict_del_at(vm, ::pyl::root_arg(vm, d), (uint32_t)ei);
        return vv;
    }
    if (MNARG(2))
        return MARG(2);
    Str *r = pyl_repr(vm, MARG(1));
    pyl_error(vm, EXC_KEY, "%s", r->data);
}
static Value m_dict_popitem(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    Dict *d = methods_as_dict(vm, MSELF, "popitem");
    for (int64_t i = (int64_t)d->esize - 1; i >= 0; i--) { // nogc: 按下标删 + 建元组，全程不跑用户代码
        if (d->entries[i].k == VAL_UNDEF)
            continue;
        Value kv[2] = {d->entries[i].k, d->entries[i].v};
        // 按下标删，不再跑键的 __hash__（同 m_dict_pop）
        dict_del_at(vm, ::pyl::root_arg(vm, d), (uint32_t)i);
        return v_ptrv(pyl_new_tuple(vm, kv, 2));
    }
    pyl_error(vm, EXC_KEY, "popitem(): dictionary is empty");
}
static Value m_dict_clear(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    Dict *d = methods_as_dict(vm, MSELF, "clear");
    dict_clear(vm, ::pyl::root_arg(vm, d));
    return VAL_NONE;
}
static Value m_dict_copy(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    Value sv = MSELF;
    methods_as_dict(vm, sv, "copy");         // 类型校验
    Root<Value> lps(RootLocalTag{}, vm, sv); // 源字典跨键 __hash__ 重入：每轮重取
    Root<Dict> out(vm, pyl_new_dict(vm));    // L3：构造窗挂根（实例键 __hash__/__eq__ 重入）
    if (dict_clone_plain(vm, out.value(), sv))
        return out.value();
    uint32_t gen0 = ((Dict *)v_ptr(sv))->gen;
    Root<Value> pk(vm, VAL_NONE), pv(vm, VAL_NONE); // 循环复用根槽
    for (uint32_t i = 0; i < ((Dict *)v_ptr(sv))->esize; i++) {
        Dict *d = (Dict *)v_ptr(sv);
        if (d->gen != gen0)
            pyl_error(vm, EXC_RUNTIME, "dictionary changed size during copy");
        if (d->entries[i].k == VAL_UNDEF)
            continue;
        // 键、值先按位拷出并钉住：dict_set 跑键的 __hash__ / __eq__ 期间，源字典里的这个条目可能被用户代码删掉（同
        // m_dict_update）
        Value k = d->entries[i].k, v = d->entries[i].v;
        pk.rebind(k);
        pv.rebind(v);
        dict_set(vm, ::pyl::root_arg(vm, out), pk.get(), pv.get());
    }
    return out.value();
}

// ---- mappingproxy 的方法（typing 轮 3d-2）：self 是只读视图，把栈上的 self 槽临时换成它包的 ----
// 底层字典、调对应的 dict 方法、再换回来——逻辑完全复用，不会出现两份实现不一致。
static Dict *mp_self_dict(VM &vm, Value s) {
    if (!(v_is_ptr(s) && v_ptr(s)->tt == T_MAPPINGPROXY))
        pyl_error(vm, EXC_TYPE, "descriptor 'method' of 'mappingproxy' object needs an argument");
    return ((MappingProxy *)v_ptr(s))->d;
}
// 把 self 槽换成底层字典后调 dict 方法 fn。
static Value mp_forward(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw,
                        Value (*fn)(VM &, uint32_t, int, Handle<Dict>)) {
    Dict *d = mp_self_dict(vm, MSELF);
    vm.co->vs.slots[args_base] = v_ptrv(d);
    return fn(vm, args_base, nargs, kw);
}
static Value m_mp_get(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return mp_forward(vm, args_base, nargs, kw, m_dict_get);
}
static Value m_mp_keys(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return mp_forward(vm, args_base, nargs, kw, m_dict_keys);
}
static Value m_mp_values(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return mp_forward(vm, args_base, nargs, kw, m_dict_values);
}
static Value m_mp_items(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return mp_forward(vm, args_base, nargs, kw, m_dict_items);
}
static Value m_mp_copy(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return mp_forward(vm, args_base, nargs, kw, m_dict_copy);
}

// ---------------- set ----
static Set *as_set(VM &vm, Value v, const char *who) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_SET))
        pyl_error(vm, EXC_TYPE, "%s: expected set, got '%s'", who, pyl_type_name(vm, v));
    return (Set *)v_ptr(v);
}
static void set_check_mutable(VM &vm, Set *s, const char *who) {
    if (s->frozen)
        pyl_error(vm, EXC_ATTRIBUTE, "'frozenset' object has no attribute '%s'", who);
}
static Value m_set_add(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "add");
    (void)nargs;
    Set *s = as_set(vm, MSELF, "add");
    set_check_mutable(vm, s, "add");
    if (dict_try_set_fast(vm, s->items, MARG(1), VAL_NONE) != 0)
        return VAL_NONE; // int48/str 键、容量足够：无分配无重入，免 Root
    set_add(vm, ::pyl::root_arg(vm, s), MARG(1));
    return VAL_NONE;
}
static Value m_set_remove(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "remove");
    (void)nargs;
    Set *s = as_set(vm, MSELF, "remove");
    set_check_mutable(vm, s, "remove");
    if (!dict_del(vm, ::pyl::root_arg(vm, s->items), MARG(1))) {
        Str *r = pyl_repr(vm, MARG(1));
        pyl_error(vm, EXC_KEY, "%s", r->data);
    }
    return VAL_NONE;
}
static Value m_set_discard(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "discard");
    (void)nargs;
    Set *s = as_set(vm, MSELF, "discard");
    set_check_mutable(vm, s, "discard");
    bool found = false;
    if (dict_try_del_fast(vm, s->items, MARG(1), &found))
        return VAL_NONE;
    dict_del(vm, ::pyl::root_arg(vm, s->items), MARG(1));
    return VAL_NONE;
}
static Value m_set_pop(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    Set *s = as_set(vm, MSELF, "pop");
    set_check_mutable(vm, s, "pop");
    // 自 head 游标起扫：不变式"其下全死、head<esize ⇒ entries[head] 存活"（pyl.h Dict 注）⇒ 首轮即命中，均摊 O(1)。
    Dict *it = s->items;
    for (uint32_t i = it->head; i < it->esize; i++) { // nogc: 按下标删，全程不跑用户代码
        Value k = it->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        // 按下标删，不重入（同 m_dict_pop）
        dict_del_at(vm, ::pyl::root_arg(vm, it), i);
        return k;
    }
    pyl_error(vm, EXC_KEY, "'pop from an empty set'");
}
static Value m_set_clear(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    Set *s = as_set(vm, MSELF, "clear");
    set_check_mutable(vm, s, "clear");
    dict_clear(vm, ::pyl::root_arg(vm, s->items));
    return VAL_NONE;
}
static Set *set_copy_of(VM &vm, Value sv); // 定义在"产新集合族"段
static Value m_set_copy(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    Value sv = MSELF;
    return v_ptrv(set_copy_of(vm, sv));
}
// update 族：合并 ARG(1..n) 全部 iterable（frozen 结果走 dict_set 绕过写保护）
static void set_absorb(VM &vm, Value sv, Value itv) {
    // 目标集合可能是 C 局部新建（coerce/union）：Value 用 Root<Value> 跨迭代挂根并随搬迁更新
    MoveFreeze mf(vm);
    Root<Value> lps(RootLocalTag{}, vm, sv);
    IterGuard ig(vm, itv);
    Value out;
    while (true) {
        if (!ig.next(&out))
            break;
        dict_set(vm, ::pyl::root_arg(vm, ((Set *)v_ptr(sv))->items), out, VAL_NONE); // 目标可能被上一轮搬迁：每轮重取
    }
}
// 非 set 参数物化为临时集合（交集/差集/比较族接受任意可迭代，CPython 语义）。
static Value coerce_setarg(VM &vm, Value v) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_SET)
        return v;
    Root<Set> t(vm, pyl_new_set(vm, false)); // 先挂根再 absorb（absorb 分配点不悬窗）
    set_absorb(vm, t.value(), v);
    return t.value();
}
static Value m_set_update(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MoveFreeze mf(vm);
    Value sv = MSELF;
    Root<Value> lps(RootLocalTag{}, vm, sv);
    set_check_mutable(vm, (Set *)v_ptr(sv), "update");
    for (int i = 1; i < nargs; i++)
        set_absorb(vm, sv, ARG(i));
    return VAL_NONE;
}
// update 族的"按谓词删元素"公共体：drop_if_in_o=true 差集（在 o 中→删）、false 交集补（不在 o 中→删）。
static void set_drop_update(VM &vm, Value sv, Value arg, bool drop_if_in_o) {
    MoveFreeze mf(vm);
    Root<Value> lps(RootLocalTag{}, vm, sv);
    Value ov = coerce_setarg(vm, arg);
    Root<Value> lpo(RootLocalTag{}, vm, ov);
    Root<List> drop(vm, pyl_new_list(vm));
    Value vo;
    uint32_t s_gen0 = ((Set *)v_ptr(sv))->items->gen;
    Root<Value> pk(vm, VAL_NONE); // 循环复用根槽
    for (uint32_t i = 0; i < ((Set *)v_ptr(sv))->items->esize; i++) {
        Set *s = (Set *)v_ptr(sv); // 每轮重取：dict_get 可跑键 __hash__ 重入
        if (s->items->gen != s_gen0)
            pyl_error(vm, EXC_RUNTIME, "set changed size during iteration");
        Value k = s->items->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        // 钉住 k 再查 o：dict_get 跑键的 __hash__ / __eq__，用户代码期间 s 可能被清空，之后 list_push 进 drop
        // 的就是已释放的键
        pk.rebind(k);
        if (dict_get(vm, ::pyl::root_arg(vm, ((Set *)v_ptr(ov))->items), k, &vo) == drop_if_in_o)
            list_push(vm, drop, pk.get());
    }
    for (uint32_t i = 0; i < drop->size; i++)
        dict_del(vm, ::pyl::root_arg(vm, ((Set *)v_ptr(sv))->items), drop->items[i]);
}
static Value m_set_intersection_update(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MoveFreeze mf(vm);
    Value sv = MSELF;
    Root<Value> lps(RootLocalTag{}, vm, sv);
    set_check_mutable(vm, (Set *)v_ptr(sv), "intersection_update");
    for (int a = 1; a < nargs; a++)
        set_drop_update(vm, sv, ARG(a), false);
    return VAL_NONE;
}
static Value m_set_difference_update(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MoveFreeze mf(vm);
    Value sv = MSELF;
    Root<Value> lps(RootLocalTag{}, vm, sv);
    set_check_mutable(vm, (Set *)v_ptr(sv), "difference_update");
    for (int a = 1; a < nargs; a++)
        set_drop_update(vm, sv, ARG(a), true);
    return VAL_NONE;
}
static Value m_set_symdiff_update(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "symdiff_update");
    MoveFreeze mf(vm);
    Value sv = MSELF;
    Root<Value> lps(RootLocalTag{}, vm, sv);
    set_check_mutable(vm, (Set *)v_ptr(sv), "symmetric_difference_update");
    Value ov = coerce_setarg(vm, MARG(1));
    Root<Value> lpo(RootLocalTag{}, vm, ov);
    // s Δ o = (s−o) ∪ (o−s)：两份名单都按"原始 s"判定后再执行，否则先删共享元素会导致 o 侧把它们当作"不在 s"而加回
    Root<List> drop(vm, pyl_new_list(vm)); // s 中与 o 共享 → 删
    Root<List> add(vm, pyl_new_list(vm));  // o 中不在 s → 加
    Value vo;
    uint32_t s_gen0 = ((Set *)v_ptr(sv))->items->gen;
    Root<Value> pk(vm, VAL_NONE); // 循环复用根槽
    for (uint32_t i = 0; i < ((Set *)v_ptr(sv))->items->esize; i++) {
        Set *s = (Set *)v_ptr(sv); // 源集合可能被上一轮 __hash__ 搬迁：每轮重取
        if (s->items->gen != s_gen0)
            pyl_error(vm, EXC_RUNTIME, "set changed size during iteration");
        Value k = s->items->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        pk.rebind(k); // 钉住 k 再查 o（同 intersection_update）
        if (dict_get(vm, ::pyl::root_arg(vm, ((Set *)v_ptr(ov))->items), k, &vo))
            list_push(vm, drop, pk.get());
    }
    uint32_t o_gen0 = ((Set *)v_ptr(ov))->items->gen;
    for (uint32_t i = 0; i < ((Set *)v_ptr(ov))->items->esize; i++) {
        Set *o = (Set *)v_ptr(ov);
        if (o->items->gen != o_gen0)
            pyl_error(vm, EXC_RUNTIME, "set changed size during iteration");
        Value k = o->items->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        pk.rebind(k);
        if (!dict_get(vm, ::pyl::root_arg(vm, ((Set *)v_ptr(sv))->items), k, &vo))
            list_push(vm, add, pk.get());
    }
    for (uint32_t i = 0; i < drop->size; i++)
        dict_del(vm, ::pyl::root_arg(vm, ((Set *)v_ptr(sv))->items), drop->items[i]);
    for (uint32_t i = 0; i < add->size; i++)
        dict_set(vm, ::pyl::root_arg(vm, ((Set *)v_ptr(sv))->items), add->items[i], VAL_NONE);
    return VAL_NONE;
}
// 产新集合族（frozen 随 receiver）
static Set *set_copy_of(VM &vm, Value sv) {
    MoveFreeze mf(vm);
    Root<Value> lps(RootLocalTag{}, vm, sv);
    Root<Set> out(vm, pyl_new_set(vm, ((Set *)v_ptr(sv))->frozen != 0)); // L3：构造窗挂根
    uint32_t gen0 = ((Set *)v_ptr(sv))->items->gen;
    Root<Value> pk(vm, VAL_NONE); // 循环复用根槽
    for (uint32_t i = 0; i < ((Set *)v_ptr(sv))->items->esize; i++) {
        Set *s = (Set *)v_ptr(sv); // 源集合跨键 __hash__ 重入：每轮重取
        if (s->items->gen != gen0)
            pyl_error(vm, EXC_RUNTIME, "set changed size during copy");
        Value k = s->items->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        pk.rebind(k);
        dict_set(vm, ::pyl::root_arg(vm, out->items), pk.get(), VAL_NONE);
    }
    return (Set *)v_ptr(out.value());
}
static Value m_set_union(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Value sv = MSELF;
    Root<Value> lps(RootLocalTag{}, vm, sv);
    Root<Set> acc(vm, set_copy_of(vm, sv));
    for (int a = 1; a < nargs; a++)
        set_absorb(vm, acc.value(), ARG(a));
    return acc.value();
}
static Value m_set_intersection(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Value sv = MSELF;
    Root<Value> lps(RootLocalTag{}, vm, sv);
    Root<Set> racc(vm, set_copy_of(vm, sv)); // L3：acc 跨轮持续挂根（rebind 换持旧值交 GC）
    for (int a = 1; a < nargs; a++) {
        Value ov = coerce_setarg(vm, ARG(a));
        Root<Value> lpo(RootLocalTag{}, vm, ov);
        Root<Set> rna(vm, pyl_new_set(vm, ((Set *)v_ptr(sv))->frozen != 0));
        Value vo;
        Root<Value> pk(vm, VAL_NONE); // 循环复用根槽
        for (uint32_t i = 0; i < racc->items->esize; i++) {
            Value k = racc->items->entries[i].k; // acc/o/na 都可能被上一轮 __hash__ 搬迁：每轮从根槽重取
            if (k == VAL_UNDEF)
                continue;
            pk.rebind(k); // 钉住 k 跨 dict_get + dict_set（两者的 __hash__ / __eq__ 都可能改 acc）
            if (dict_get(vm, ::pyl::root_arg(vm, ((Set *)v_ptr(ov))->items), k, &vo))
                dict_set(vm, ::pyl::root_arg(vm, rna->items), pk.get(), VAL_NONE);
        }
        racc.set(rna.value()); // 换持后 na 由 racc 护（旧 acc 交 GC）
    }
    return racc.value();
}
static Value m_set_difference(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Value sv = MSELF;
    Root<Value> lps(RootLocalTag{}, vm, sv);
    Root<Set> drops(vm, pyl_new_set(vm, false)); // L3：构造窗挂根
    Root<Value> pk(vm, VAL_NONE); // 两个循环复用根槽
    for (int a = 1; a < nargs; a++) {
        Value ov = coerce_setarg(vm, ARG(a));
        Root<Value> lpo(RootLocalTag{}, vm, ov);
        for (uint32_t i = 0; i < ((Set *)v_ptr(ov))->items->esize; i++) {
            Set *o = (Set *)v_ptr(ov); // 每轮重取
            Value k = o->items->entries[i].k;
            if (k == VAL_UNDEF)
                continue;
            pk.rebind(k); // 同 m_set_copy
            dict_set(vm, ::pyl::root_arg(vm, drops->items), pk.get(), VAL_NONE);
        }
    }
    Value vo;
    Root<Set> out(vm, pyl_new_set(vm, ((Set *)v_ptr(sv))->frozen != 0)); // L3：构造窗挂根
    for (uint32_t i = 0; i < ((Set *)v_ptr(sv))->items->esize; i++) {
        Set *s = (Set *)v_ptr(sv); // 每轮重取
        Value k = s->items->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        pk.rebind(k); // 钉住 k 跨 dict_get + dict_set
        if (!dict_get(vm, ::pyl::root_arg(vm, drops->items), k, &vo))
            dict_set(vm, ::pyl::root_arg(vm, out->items), pk.get(), VAL_NONE);
    }
    return out.value();
}
static Value m_set_symdiff(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "symdiff");
    (void)nargs;
    Value sv = MSELF;
    Root<Value> lps(RootLocalTag{}, vm, sv);
    Value ov = coerce_setarg(vm, MARG(1)); // coerce 可重入：sv/ov 都由 Root<Value> 更新
    Root<Value> lpo(RootLocalTag{}, vm, ov);
    return pyl_arith(vm, OP_BXOR, sv, ov);
}
// 谓词公共体：遍历 a 的元素查 b——want_in=true 要求全部在（子集/超集）、false要求全部不在（不相交）
static bool set_all_in(VM &vm, Value av, Value bv, bool want_in) {
    MoveFreeze mf(vm);
    Root<Value> lpa(RootLocalTag{}, vm, av), lpb(RootLocalTag{}, vm, bv);
    RootScope scope(vm);
    RootScope::Slot pk = scope.slot(VAL_NONE);
    Value vo;
    for (uint32_t i = 0; i < ((Set *)v_ptr(av))->items->esize; i++) {
        Set *a = (Set *)v_ptr(av); // 每轮重取
        Set *b = (Set *)v_ptr(bv);
        if (!a->items->entries)
            break;
        Value k = a->items->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        scope.set(pk, k);
        if (dict_get(vm, ::pyl::root_arg(vm, b->items), k, &vo) != want_in)
            return false;
    }
    return true;
}
static Value m_set_issubset(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "issubset");
    (void)nargs;
    Value sv = MSELF;
    Root<Value> lps(RootLocalTag{}, vm, sv);
    Value ov = coerce_setarg(vm, MARG(1));
    Root<Value> lpo(RootLocalTag{}, vm, ov);
    return set_all_in(vm, sv, ov, true) ? VAL_TRUE : VAL_FALSE;
}
static Value m_set_issuperset(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "issuperset");
    (void)nargs;
    Value sv = MSELF;
    Root<Value> lps(RootLocalTag{}, vm, sv);
    Value ov = coerce_setarg(vm, MARG(1));
    Root<Value> lpo(RootLocalTag{}, vm, ov);
    return set_all_in(vm, ov, sv, true) ? VAL_TRUE : VAL_FALSE;
}
static Value m_set_isdisjoint(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "isdisjoint");
    (void)nargs;
    Value sv = MSELF;
    Root<Value> lps(RootLocalTag{}, vm, sv);
    Value ov = coerce_setarg(vm, MARG(1));
    Root<Value> lpo(RootLocalTag{}, vm, ov);
    return set_all_in(vm, sv, ov, false) ? VAL_TRUE : VAL_FALSE;
}

void methods_reg_map_set(VM &vm) {
    reg_method(vm, PK_DICT, "get", m_dict_get)->fast_id = NAT_FAST_DICT_GET;
    reg_method(vm, PK_DICT, "keys", m_dict_keys)->fast_id = NAT_FAST_DICT_KEYS;
    reg_method(vm, PK_DICT, "values", m_dict_values)->fast_id = NAT_FAST_DICT_VALUES;
    reg_method(vm, PK_DICT, "items", m_dict_items)->fast_id = NAT_FAST_DICT_ITEMS;
    reg_method(vm, PK_DICT, "setdefault", m_dict_setdefault)->fast_id = NAT_FAST_DICT_SETDEFAULT;
    reg_method(vm, PK_DICT, "update", m_dict_update);
    reg_method(vm, PK_DICT, "pop", m_dict_pop)->fast_id = NAT_FAST_DICT_POP;
    reg_method(vm, PK_DICT, "popitem", m_dict_popitem);
    reg_method(vm, PK_DICT, "clear", m_dict_clear);
    reg_method(vm, PK_DICT, "copy", m_dict_copy);

    // mappingproxy（类 __dict__ 只读视图，typing 轮 3d-2）
    reg_method(vm, PK_MAPPINGPROXY, "get", m_mp_get);
    reg_method(vm, PK_MAPPINGPROXY, "keys", m_mp_keys);
    reg_method(vm, PK_MAPPINGPROXY, "values", m_mp_values);
    reg_method(vm, PK_MAPPINGPROXY, "items", m_mp_items);
    reg_method(vm, PK_MAPPINGPROXY, "copy", m_mp_copy);

    // memoryview（本次轮）：显式 dunder 属性访问包装（咽喉点协议本身不走方法表）
    reg_method(vm, PK_SET, "add", m_set_add)->fast_id = NAT_FAST_SET_ADD;
    reg_method(vm, PK_SET, "remove", m_set_remove);
    reg_method(vm, PK_SET, "discard", m_set_discard)->fast_id = NAT_FAST_SET_DISCARD;
    reg_method(vm, PK_SET, "pop", m_set_pop);
    reg_method(vm, PK_SET, "clear", m_set_clear);
    reg_method(vm, PK_SET, "copy", m_set_copy);
    reg_method(vm, PK_SET, "update", m_set_update);
    reg_method(vm, PK_SET, "intersection_update", m_set_intersection_update);
    reg_method(vm, PK_SET, "difference_update", m_set_difference_update);
    reg_method(vm, PK_SET, "symmetric_difference_update", m_set_symdiff_update);
    reg_method(vm, PK_SET, "union", m_set_union);
    reg_method(vm, PK_SET, "intersection", m_set_intersection);
    reg_method(vm, PK_SET, "difference", m_set_difference);
    reg_method(vm, PK_SET, "symmetric_difference", m_set_symdiff);
    reg_method(vm, PK_SET, "issubset", m_set_issubset);
    reg_method(vm, PK_SET, "issuperset", m_set_issuperset);
    reg_method(vm, PK_SET, "isdisjoint", m_set_isdisjoint);
    reg_method(vm, PK_SLICE, "indices", m_slice_indices); // slice 一等类型化轮
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, vm.prim_types[PK_SLICE]->dict), "indices", m_slice_indices);
    // 内建继承：槽位转发器 + 方法蹦床挂进 dict / list / tuple / set
    // 的类字典（须在上面四种方法表登记完之后——蹦床按名从方法表取真身）
}

} // namespace pyl

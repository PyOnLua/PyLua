// lru_mod.cpp — functools.lru_cache 原生内核。

#include "../nat_args.h"
#include "../pyl.h"

namespace pyl {

namespace {

// 槽位数组扩容（×2，起 16）：vm.alloc_fn 托管（gc_free 同型释放）
void lru_slots_grow(VM &vm, LruCache *c) {
    uint32_t nc = c->cap ? c->cap * 2 : 16;
    LruSlot *ns =
        (LruSlot *)gc_block_grow_checked(vm, c->slots, (size_t)c->cap * sizeof(LruSlot), (size_t)nc * sizeof(LruSlot));
    gc_payload_add(vm, (size_t)(nc - c->cap) * sizeof(LruSlot));
    for (uint32_t i = c->cap; i < nc; i++) { // 新段串进 free 链（头插；prev/next 是槽下标）
        ns[i].key = ns[i].val = VAL_UNDEF;
        ns[i].prev = -1;
        ns[i].next = c->free_head;
        if (c->free_head >= 0)
            ns[c->free_head].prev = (int32_t)i;
        c->free_head = (int32_t)i;
    }
    c->slots = ns;
    c->cap = nc;
}

// 摘挂：unlink(s) + 追加到尾。纯指针操作，无分配
void lru_unlink(LruCache *c, int32_t s) {
    LruSlot *S = &c->slots[s];
    if (S->prev >= 0)
        c->slots[S->prev].next = S->next;
    else
        c->head = S->next;
    if (S->next >= 0)
        c->slots[S->next].prev = S->prev;
    else
        c->tail = S->prev;
    S->prev = S->next = -2; // -2 = 在用但未链接（瞬态）
}
void lru_link_tail(LruCache *c, int32_t s) {
    LruSlot *S = &c->slots[s];
    S->prev = c->tail;
    S->next = -1;
    if (c->tail >= 0)
        c->slots[c->tail].next = s;
    else
        c->head = s;
    c->tail = s;
}

// 键构造（调用方用 Root<Value> 挂根——跨 map 插入的分配窗）
// CPython _make_key 快路径：非 typed、无 kw、单参数且类型为 int/str 时直接以参数本身作键
// （免建元组与 tuple 哈希；bool 不是 fasttype——True 与 1 仍分属 (?)/1 键，见 905 用例）。
Value lru_make_key(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, bool typed) {
    if (!typed && nargs == 1 && !(kw && kw->elive)) {
        Value a = vm.co->vs.slots[args_base];
        if (v_is_int(a) || (v_is_ptr(a) && v_ptr(a)->tt == T_STR))
            return a;
    }
    uint32_t nkw = (kw && kw->elive) ? kw->elive : 0;
    uint32_t extra = typed ? (uint32_t)nargs + nkw : 0; // CPython：args 与 kw 值的类型都入键
    uint32_t klen = (uint32_t)nargs + (nkw ? 1 + 2 * nkw : 0) + extra;
    Tuple *t = (Tuple *)gc_alloc(vm, T_TUPLE, sizeof(Tuple) + (size_t)klen * sizeof(Value));
    t->len = klen;
    t->hash_ok = 0;
    t->hash = 0;
    // 键元组可能以 OLD 出生（GCS_SWEEP/禁搬窗/超大）：填充完毕后补 OLD→幼年屏障（审计-11 C2）
    auto done = [&]() -> Value {
        if (gc_fill_barrier_needed(vm, (GCObject *)t))
            for (uint32_t i = 0; i < t->len; i++)
                gc_barrier(vm, (GCObject *)t, t->items[i]);
        return v_ptrv(t);
    };
    VM &v = vm;
    Coroutine *co = v.co;
    for (int i = 0; i < nargs; i++)
        t->items[i] = co->vs.slots[args_base + (uint32_t)i];
    if (nkw) {
        // CPython 3.15 C 内核同型（_functoolsmodule.c make_key）
        t->items[nargs] = VAL_UNDEF; // kwd_mark
        uint32_t m = 0;
        for (uint32_t ei = 0; ei < kw->esize; ei++) {
            Entry &e = kw->entries[ei];
            if (e.k == VAL_UNDEF)
                continue;
            t->items[nargs + 1 + m * 2] = e.k;
            t->items[nargs + 2 + m * 2] = e.v;
            m++;
        }
    }
    if (typed) { // CPython 同型：先 args 类型后 kw 值类型（dict 序）
        uint32_t w = nargs + (nkw ? 1 + 2 * nkw : 0);
        for (int i = 0; i < nargs; i++)
            t->items[w + (uint32_t)i] = pyl_type_of(vm, t->items[i]);
        w += (uint32_t)nargs;
        if (!kw)
            return done(); // typed 但无 kw（kw 可为 nullptr——空指针守卫）
        for (uint32_t ei = 0; ei < kw->esize; ei++) {
            Entry &e = kw->entries[ei];
            if (e.k == VAL_UNDEF)
                continue;
            t->items[w++] = pyl_type_of(vm, e.v);
        }
    }
    return done();
}

} // namespace

struct LruSlotRollback {
    LruCache *c;
    VM *vm;
    int32_t slot;
    uint64_t key_uid; // 槽位键的稳定身份（Value 跨搬迁可能变址，uid 不随搬移）
    Value key_imm;    // 非指针键（如 int48）时的直接比对值
    ~LruSlotRollback() {
        // 只读 peek：析构可能跑在异常展开里，gc_obj_uid 的表扩容分配会 OOM 异常。
        if (!c || slot < 0 || (uint32_t)slot >= c->cap)
            return;
        bool match = key_uid ? (v_is_ptr(c->slots[slot].key) &&
                                gc_obj_uid_peek(*vm, v_ptr(c->slots[slot].key)) == key_uid)
                             : (!v_is_ptr(c->slots[slot].key) && c->slots[slot].key == key_imm);
        if (match) {
            c->slots[slot].key = c->slots[slot].val = VAL_UNDEF;
            c->slots[slot].prev = -1;
            c->slots[slot].next = c->free_head;
            if (c->free_head >= 0)
                c->slots[c->free_head].prev = slot;
            c->free_head = slot;
        }
    }
};

// 缓存内部临界段守卫：字典查找/插入/删除期间会调用用户键 __hash__/__eq__；重入的
// lru_call 见 busy 后绕过缓存直接调用被包装函数，避免改写 map/slots/链表（H28）。
struct LruBusy {
    LruCache *c;
    explicit LruBusy(LruCache *cc) : c(cc) { c->busy = 1; }
    ~LruBusy() { c->busy = 0; }
    LruBusy(const LruBusy &) = delete;
    LruBusy &operator=(const LruBusy &) = delete;
};

// precall 的 T_LRU 分派目标：func_idx 槽 = wrapper（栈根），实参自 func_idx+1
Value lru_call(VM &vm, uint32_t func_idx, int nargs, Handle<Dict> kw) {
    LruCache *c = (LruCache *)v_ptr(vm.co->vs.slots[func_idx]);
    auto call_fn = [&]() -> Value { return pyl_call_kw(vm, c->fn, vm.co->vs.slots + func_idx + 1, (uint32_t)nargs, kw); };
    // 重入（用户键 hash/eq 回调内再次调用同一缓存）：绕过缓存，不得在内部增删窗口里
    // 改写 map/slots/链表；外层键回调返回后仍按自身校验结果收敛。
    if (c->busy)
        return call_fn();
    Value key = lru_make_key(vm, func_idx + 1, nargs, kw, c->typed != 0);
    Root<Value> lpkey(RootLocalTag{}, vm, key); // 键元组跨 map 插入/用户 __hash__ 重入自动更新
    {
        LruBusy bz(c);
        Value out;
        if (dict_get(vm, ::pyl::root_arg(vm, c->map), lpkey.get(), &out)) {
            int64_t slot = -1;
            // 键相等由 dict_get 语义比较保证（命中键可为不同但相等的元组）；槽还必须仍有效
            // （重入 cache_clear 后 key 清空为 UNDEF，不能按复用槽返回旧值）。
            if (v_as_int64(vm, out, &slot) && slot >= 0 && (uint32_t)slot < c->cap && c->slots[slot].key != VAL_UNDEF) {
                lru_unlink(c, (int32_t)slot);
                lru_link_tail(c, (int32_t)slot); // 真 LRU：命中重排到尾
                c->hits++;
                return c->slots[slot].val;
            }
        }
    }
    c->misses++;
    if (c->maxsize == 0) // maxsize=0：CPython 不缓存任何结果（旧版总会留下 1 项）
        return call_fn();
    Value r = call_fn();
    Root<Value> lpr(RootLocalTag{}, vm, r); // 结果跨下方 map 插入/淘汰重入自动更新
    LruBusy bz(c);
    {
        // 递归重入同键：内层调用已把同键槽位写入 map；外层再插会覆盖槽下标，
        // 旧槽滞留链表（count 失真、淘汰链损坏）。检测到即直接返回外层结果。
        Value exist;
        if (dict_get(vm, ::pyl::root_arg(vm, c->map), lpkey.get(), &exist))
            return lpr.get();
    }
    // 淘汰（有界且满）：先删 map，重入返回后校验 victim 槽仍归原 key 才摘链归还空槽。
    // 期间用户键 __hash__/__eq__ 可调 cache_clear()；校验失败（槽已清空/复用）时不得动链。
    // 用 while 直到 count < maxsize，避免一次淘汰后重入令计数增长仍超限（H28）。
    Root<Value> pvkey(vm, VAL_NONE); // 循环复用淘汰键根
    while (c->maxsize > 0 && c->count >= (uint64_t)c->maxsize && c->head >= 0) {
        int32_t victim = c->head;
        if ((uint32_t)victim >= c->cap)
            break;
        Value vkey = c->slots[victim].key;
        if (vkey == VAL_UNDEF)
            break; // 损坏链：避免死循环
        pvkey.rebind(vkey);
        dict_del(vm, ::pyl::root_arg(vm, c->map), pvkey.get());
        if ((uint32_t)victim >= c->cap || c->slots[victim].key != pvkey.get())
            break;
        lru_unlink(c, victim);
        c->slots[victim].key = c->slots[victim].val = VAL_UNDEF;
        c->slots[victim].prev = -1;
        c->slots[victim].next = c->free_head;
        if (c->free_head >= 0)
            c->slots[c->free_head].prev = victim;
        c->free_head = victim;
        if (c->count > 0)
            c->count--;
    }
    {
        Value exist;
        if (dict_get(vm, ::pyl::root_arg(vm, c->map), lpkey.get(), &exist))
            return lpr.get();
    }
    // 取空槽（无则扩容）
    int32_t slot = c->free_head;
    if (slot < 0) {
        lru_slots_grow(vm, c); // 可分配/GC：此后键/结果一律从根槽重取
        slot = c->free_head;
    }
    c->free_head = c->slots[slot].next;
    if (c->free_head >= 0)
        c->slots[c->free_head].prev = -1;
    c->slots[slot].prev = -1;
    c->slots[slot].next = -1;
    Value kv = lpkey.get();
    Value rv = lpr.get();
    c->slots[slot].key = kv;
    c->slots[slot].val = rv;
    uint64_t key_uid = v_is_ptr(kv) ? gc_obj_uid(vm, v_ptr(kv)) : 0;
    LruSlotRollback rb{c, &vm, slot, key_uid, kv};
    // 槽位数组不被 GC 遍历持有者单独登记：老年代缓存写幼年键/值须补写屏障（否则下轮 minor 误收）
    gc_barrier(vm, (GCObject *)c, kv);
    gc_barrier(vm, (GCObject *)c, rv);
    dict_set(vm, ::pyl::root_arg(vm, c->map), lpkey.get(),
             v_int48(slot)); // 槽下标恒 < 2^31；先入 map 再连链防 dict_set 内重入 cache_clear() 毁链
    rb.c = nullptr;
    if ((uint32_t)slot >= c->cap || c->slots[slot].key != lpkey.get()) {
        // 插入期间用户键 __eq__ 执行了 cache_clear()/整表重排：槽已清空或被别的键复用。
        // 若放任 map 里的 key→slot，后续同键查找会读到复用槽的新键值（审计-11 H16）。
        // 撤销本次 map 项（仍持有同一 slot 下标时才删），保持"miss 但结果正确"。
        Value cur;
        if (dict_get(vm, ::pyl::root_arg(vm, c->map), lpkey.get(), &cur) && cur == v_int48(slot))
            dict_del(vm, ::pyl::root_arg(vm, c->map), lpkey.get());
        return lpr.get();
    }
    if (c->slots[slot].key == lpkey.get() && c->slots[slot].prev == -1 && c->slots[slot].next == -1 && c->head != slot) {
        lru_link_tail(c, slot);
        c->count++;
    }
    return lpr.get();
}

// ---- 模块工厂：_functools.lru_cache(fn, maxsize=128, typed=False) ----
static Value n_lru_make(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "lru_cache expects a function");
    int64_t maxsize = 128;
    if (nargs >= 2) {
        if (vm.co->vs.slots[args_base + 1] == VAL_NONE)
            maxsize = -1; // None = 无界（先于整型判定）
        else if (!v_as_int64(vm, vm.co->vs.slots[args_base + 1], &maxsize))
            pyl_error(vm, EXC_TYPE, "maxsize must be an int or None");
        else if (maxsize < 0)
            maxsize = 0; // CPython：负 maxsize 等价于 0，不误作内部 -1 无界哨兵
    }
    bool typed = false;
    if (nargs >= 3)
        typed = pyl_truthy(vm, vm.co->vs.slots[args_base + 2]);
    LruCache *c = (LruCache *)gc_alloc(vm, T_LRU, sizeof(LruCache));
    c->fn = vm.co->vs.slots[args_base];
    gc_barrier(vm, (GCObject *)c, c->fn); // fn 可为可搬 Function/Bound；清扫期 LruCache 出生即 OLD
    c->maxsize = maxsize;
    c->typed = typed ? 1 : 0;
    c->busy = 0;
    c->hits = c->misses = 0;
    c->map = nullptr; // R11：在下次可失败分配前清零全部引用与裸指针字段
    c->slots = nullptr;
    c->cap = c->count = 0;
    c->head = c->tail = c->free_head = -1;
    c->map = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject *)c, v_ptrv(c->map));
    return v_ptrv(c);
}

static Value m_lru_cache_info(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    LruCache *c = (LruCache *)v_ptr(MSELF);
    // CPython CacheInfo 字段序：(hits, misses, maxsize, currsize)；无界缓存的 maxsize 为 None（n_lru_make 以 -1
    // 记无界）
    Value kv[4] = {pyl_int(vm, (int64_t)c->hits), pyl_int(vm, (int64_t)c->misses),
                   c->maxsize < 0 ? VAL_NONE : pyl_int(vm, c->maxsize), pyl_int(vm, (int64_t)c->count)};
    return v_ptrv(pyl_new_tuple(vm, kv, 4));
}

static Value m_lru_cache_clear(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    LruCache *c = (LruCache *)v_ptr(MSELF);
    dict_clear(vm, ::pyl::root_arg(vm, c->map));
    for (uint32_t i = 0; i < c->cap; i++) { // 全槽归还 free 链
        c->slots[i].key = c->slots[i].val = VAL_UNDEF;
        c->slots[i].prev = -1;
        c->slots[i].next = (int32_t)i + 1 < (int32_t)c->cap ? (int32_t)i + 1 : -1;
    }
    c->count = 0;
    c->head = c->tail = -1;
    c->free_head = c->cap ? 0 : -1;
    c->hits = c->misses = 0;
    return VAL_NONE;
}

void rt_register_lru(VM &vm) {
    reg_method(vm, PK_LRU, "cache_info", m_lru_cache_info);
    reg_method(vm, PK_LRU, "cache_clear", m_lru_cache_clear);
    // 类型对象在 runtime.cpp 建（new_prim_type 是那里的 static）
    Value fmv;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "_functools"), &fmv) && v_is_ptr(fmv) &&
        v_ptr(fmv)->tt == T_MODULE)
        pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, ((Module *)v_ptr(fmv))->globals), "lru_cache", n_lru_make);
}

} // namespace pyl

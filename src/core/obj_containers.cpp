// obj_containers.cpp — 容器构造、Instance 扩展块与 set/frozenset

#include "object_internal.h"

namespace pyl {

// ---------------- 容器构造 ----
static inline bool list_items_inline(const List *l) { return l->items == (const Value *)l->inline_items; }
// 内联容量由对象实际分配大小推出（list_inline_cap）；用不到的槽不初始化，写入前不会被读
static inline List *list_init(List *l) {
    l->items = l->inline_items;
    l->size = 0;
    l->cap = list_inline_cap(l);
    return l;
}
// 扩容统一入口：内联缓冲不能 realloc——新块 + 拷贝；否则常规 realloc。
void list_grow(VM &vm, List *l, uint32_t nc) {
    if (nc <= l->cap)
        return;
    // 池内块（≤ GC_POOL_MAX）反正占满整个尺寸类：零头给容量，省掉下一次小扩容
    if ((size_t)nc * sizeof(Value) <= GC_POOL_MAX) {
        const uint32_t u = gc_block_usable_size(vm, (size_t)nc * sizeof(Value)) / (uint32_t)sizeof(Value);
        if (u > nc)
            nc = u;
    }
    size_t old_b = list_items_inline(l) ? 0 : (size_t)l->cap * sizeof(Value);
    Value *nb = nullptr;
    if (list_items_inline(l)) {
        nb = (Value *)gc_block_alloc_checked(vm, (size_t)nc * sizeof(Value));
        if (l->size)
            memcpy(nb, l->items, (size_t)l->size * sizeof(Value));
    } else {
        nb = (Value *)gc_block_grow_checked(vm, l->items, (size_t)l->cap * sizeof(Value), (size_t)nc * sizeof(Value));
    }
    l->items = nb;
    l->cap = nc;
    gc_payload_add(vm, (size_t)nc * sizeof(Value) - old_b);
}
List *pyl_new_list_tmp(VM &vm) {
    List *l = list_init((List *)gc_alloc_tmp(vm, T_LIST, sizeof(List)));
    list_set_strat(l, LIST_STRAT_EMPTY);
    return l;
}
// 已知元素数：总大小 ≤ kListInlineMax 时整个列表放进对象（单次分配，容量 ≥ n）；超过则
// 默认对象 + 外置块。与 pyl_new_list 一样返回未根对象，调用方立即写回扫描区/Root。
List *pyl_new_list_n(VM &vm, uint32_t n) {
    if (n == 0)
        return pyl_new_list_tmp(vm);
    if (n <= kListInlineMin) {
        List *l = pyl_new_list_tmp(vm);
        list_set_strat(l, LIST_STRAT_GENERIC);
        return l;
    }
    const size_t want = offsetof(List, inline_items) + (size_t)n * sizeof(Value);
    if (want > kListInlineMax) {
        List *l = pyl_new_list_tmp(vm);
        list_set_strat(l, LIST_STRAT_GENERIC);
        list_grow(vm, l, n);
        return l;
    }
    List *l = (List *)gc_alloc_nozero(vm, T_LIST, want);
    return list_init(l); // 载荷由调用方按 size 填充前不扫描；省掉整块清零
}
List *pyl_new_list(VM &vm) {
    // 精确根：返回未根对象；调用方写入扫描区/RootScope 后才能跨 safepoint。
    return pyl_new_list_tmp(vm);
}

// ---------------- Instance 扩展块（payload/host/host_type 惰性外置） ----------------
InstanceExt *inst_ensure_ext(VM &vm, Instance *in) {
    if (inst_has_ext(in))
        return in->ext;
    InstanceExt *e = (InstanceExt *)gc_block_alloc(vm, sizeof(InstanceExt));
    if (!e) {
        vm.gc.oom_pending = 1;
        pyl_throw_oom(vm, sizeof(InstanceExt));
    }
    e->payload = VAL_UNDEF;
    e->host = nullptr;
    e->host_free = nullptr;
    e->host_type = nullptr;
    e->tb_frames = nullptr;
    e->tb_n = 0;
    e->tb_lazy = 0;
    e->tb_prefix = VAL_NONE;
    in->ext = e;
    in->slot_cap |= INST_EXT_BIT;
    gc_payload_add(vm, sizeof(InstanceExt));
    return e;
}
void inst_set_payload(VM &vm, Instance *in, Value v) {
    InstanceExt *e = inst_ensure_ext(vm, in);
    e->payload = v;
    gc_barrier(vm, (GCObject *)in, v);
}
void inst_set_host_type(VM &vm, Instance *in, Type *t) {
    InstanceExt *e = inst_ensure_ext(vm, in);
    e->host_type = t;
    if (t)
        gc_barrier(vm, (GCObject *)in, v_ptrv(t));
}
bool pyl_has_lazy_traceback(const Instance *in) { return in && inst_has_ext(in) && in->ext && in->ext->tb_lazy; }
void pyl_discard_lazy_traceback(VM &vm, Instance *in) {
    if (!in || !inst_has_ext(in) || !in->ext)
        return;
    InstanceExt *e = in->ext;
    if (e->tb_frames) {
        if (e->tb_frames != e->tb_inline)
            gc_block_free(vm, e->tb_frames, (size_t)e->tb_n * sizeof(TbFrame));
        e->tb_frames = nullptr;
    }
    e->tb_n = 0;
    e->tb_lazy = 0;
    e->tb_prefix = VAL_NONE;
}
void inst_free_ext(VM &vm, Instance *in) {
    if (!inst_has_ext(in))
        return;
    pyl_discard_lazy_traceback(vm, in);
    if (in->ext->host && in->ext->host_free) {
        void *hp = in->ext->host;
        void (*hf)(void *) = in->ext->host_free;
        in->ext->host = nullptr;
        in->ext->host_free = nullptr;
        hf(hp);
    }
    gc_payload_sub(vm, sizeof(InstanceExt));
    gc_block_free(vm, in->ext, sizeof(InstanceExt));
    in->ext = nullptr;
    in->slot_cap &= ~INST_EXT_BIT;
}
// shape 槽扩容：首次用内联槽（槽数由对象实际分配大小推出，默认 5；见 inst_inline_cap），
// 超过才外置；内联段不计 payload/不走池。
void inst_slots_reserve(VM &vm, Instance *in, uint32_t need) {
    uint32_t cap = inst_cap(in);
    if (in->slots && need <= cap)
        return;
    if (!in->slots) { // 首次：用内联槽（未写槽必须是 VAL_UNDEF，否则物化/读取会看到垃圾）
        in->slots = in->inline_slots;
        cap = inst_inline_cap(in);
        for (uint32_t i = 0; i < cap; i++)
            in->slots[i] = VAL_UNDEF;
        inst_set_cap(in, cap);
        if (need <= cap)
            return;
    }
    bool was_inline = inst_slots_inline(in);
    uint32_t ncap = cap ? cap : 4;
    while (ncap < need)
        ncap *= 2;
    Value *ns = nullptr;
    if (was_inline) {
        ns = (Value *)gc_block_alloc_checked(vm, (size_t)ncap * sizeof(Value));
        for (uint32_t i = 0; i < cap; i++)
            ns[i] = in->slots[i];
    } else {
        ns = (Value *)gc_block_grow_checked(vm, in->slots, (size_t)cap * sizeof(Value), (size_t)ncap * sizeof(Value));
    }
    for (uint32_t i = cap; i < ncap; i++)
        ns[i] = VAL_UNDEF;
    in->slots = ns;
    inst_set_cap(in, ncap);
    gc_payload_add(vm, (size_t)(was_inline ? ncap : (ncap - cap)) * sizeof(Value));
}
void list_push_slow(VM &vm, List *l, Value v) {
    if (l->size == l->cap) {
        if (l->cap >= 0x40000000u)
            pyl_error(vm, EXC_OVERFLOW, "list capacity overflow");
        uint32_t nc = l->cap ? l->cap * 2 : 8;
        list_grow(vm, l, nc);
    }
    list_observe_val(l, v);
    l->items[l->size++] = v;
    gc_barrier_chunk(vm, (GCObject *)l, (l->size - 1u) >> 6, v);
}
void list_reserve(VM &vm, List *l, uint32_t need) { list_grow(vm, l, need); }
// 原位批量追加（l += list/tuple、extend(list/tuple)、[*y]）
void list_extend_bulk(VM &vm, List *l, Value src) {
    GCObject *so = v_ptr(src);
    auto src_of = [&]() -> const Value * { return so->tt == T_LIST ? ((List *)so)->items : ((Tuple *)so)->items; };
    uint32_t n = so->tt == T_LIST ? ((List *)so)->size : ((Tuple *)so)->len;
    if (!n)
        return;
    if ((uint64_t)l->size + n > 0x7FFFFFFFu)
        pyl_error(vm, EXC_OVERFLOW, "list extend overflow");
    uint32_t need = l->size + n;
    if (need > l->cap) { // 倍增：循环 l += [x] 不能每轮精确 realloc 退化成 O(N^2)
        uint32_t nc = l->cap ? l->cap : 8;
        while (nc < need && nc < 0x40000000u)
            nc *= 2;
        if (nc < need)
            nc = need;
        list_reserve(vm, l, nc);
    }
    const Value *sp = src_of();
    const uint32_t base = l->size;
    Value *dst = l->items + base;
    memcpy(dst, sp, (size_t)n * sizeof(Value));
    if (so->tt == T_LIST && list_strat((const List *)so) != LIST_STRAT_GENERIC &&
        (list_strat(l) == LIST_STRAT_EMPTY || list_strat(l) == list_strat((const List *)so))) {
        ListStrat ss = list_strat((const List *)so);
        if (ss != LIST_STRAT_EMPTY)
            list_set_strat(l, ss);
    } else if (list_strat(l) != LIST_STRAT_GENERIC) {
        for (uint32_t i = 0; i < n; i++) {
            list_observe_val(l, dst[i]);
            if (list_strat(l) == LIST_STRAT_GENERIC)
                break;
            if (base == 0 && i == 0)
                l->size = 1; // 让后续元素按非空列表校验
        }
    }
    l->size = base + n;
    if (gc_fill_barrier_needed(vm, (GCObject *)l) &&
        list_strat(l) != LIST_STRAT_INT48 && list_strat(l) != LIST_STRAT_DOUBLE) {
        for (uint32_t i = 0; i < n; i++)
            gc_barrier_chunk(vm, (GCObject *)l, (base + i) >> 6, dst[i]);
    }
}
Tuple *pyl_new_tuple(VM &vm, const Value *items, uint32_t n) {
    if (n == 0 && vm.empty_tuple)
        return vm.empty_tuple; // 全局只读单例（CPython 同型）
    Tuple *t = (Tuple *)gc_alloc_nozero(vm, T_TUPLE, sizeof(Tuple) + n * sizeof(Value));
    t->len = n;
    t->hash_ok = 0;
    t->hash = 0;
    if (n) {
        memcpy(t->items, items, n * sizeof(Value));
        // 元组可能以 OLD 出生（GCS_SWEEP/禁搬窗/超大）：拷贝后补 OLD→幼年屏障（审计-11 C2）
        if (gc_fill_barrier_needed(vm, (GCObject *)t))
            for (uint32_t i = 0; i < n; i++)
                gc_barrier(vm, (GCObject *)t, t->items[i]);
    }
    return t;
}
// 半建元组（deserialize 用）：len=0 返回，调用方逐项填 items 后再置 len=n。
// 半建窗内 len=0，traverse 不会读到未初始化槽；分配失败/异常由入口 gc.freeze 收口。
Tuple *pyl_new_tuple_n(VM &vm, uint32_t n) {
    if (n == 0 && vm.empty_tuple)
        return vm.empty_tuple;
    Tuple *t = (Tuple *)gc_alloc_nozero(vm, T_TUPLE, sizeof(Tuple) + (size_t)n * sizeof(Value));
    t->len = 0;
    t->hash_ok = 0;
    t->hash = 0;
    return t;
}
Dict *pyl_new_dict_tmp(VM &vm) {
    Dict *d = (Dict *)gc_alloc_tmp(vm, T_DICT, sizeof(Dict));
    d->entries = nullptr;
    d->index = nullptr;
    d->ecap = d->esize = d->elive = d->icap = d->dead = 0;
    d->head = 0;
    d->gen = 0;
    d->version = 0;
    d->generic = 0;
    d->key_bloom = 0;
    return d;
}
Dict *pyl_new_dict(VM &vm) {
    // 精确根：返回未根对象（见 pyl_new_list）。
    return pyl_new_dict_tmp(vm);
}
// 非移动老年代 dict：宿主/引擎长期裸 Dict* 缓存（Engine::env_/roots_ 等）。
Dict *pyl_new_dict_old(VM &vm) {
    Dict *d = (Dict *)gc_alloc_old(vm, T_DICT, sizeof(Dict));
    d->entries = nullptr;
    d->index = nullptr;
    d->ecap = d->esize = d->elive = d->icap = d->dead = 0;
    d->head = 0;
    d->gen = 0;
    d->version = 0;
    d->generic = 0;
    d->key_bloom = 0;
    return d;
}
Range *pyl_new_range(VM &vm, int64_t a, int64_t b, int64_t step) {
    if (step == 0)
        pyl_error(vm, EXC_VALUE, "range() arg 3 must not be zero");
    Range *r = (Range *)gc_alloc(vm, T_RANGE, sizeof(Range));
    r->start = a;
    r->stop = b;
    r->step = step;
    return r;
}
uint64_t range_count(Range *r) {
    // 跨度与元素数按 128 位算
    __int128 span = r->step > 0 ? (__int128)r->stop - r->start : (__int128)r->start - r->stop;
    if (span <= 0)
        return 0;
    __int128 d = r->step > 0 ? r->step : -(__int128)r->step;
    return (uint64_t)((span + d - 1) / d);
}
// 长度是 uint64（range 可到 2^64）：放得下 i64 给 int，否则升 bigint——不再强转成负数
Value pyl_len_val(VM &vm, uint64_t n) {
    return n <= (uint64_t)INT64_MAX ? pyl_int(vm, (int64_t)n) : v_ptrv(bi_from_u64(vm, n));
}
Slice *pyl_new_slice(VM &vm, Value start, Value stop, Value step) {
    Slice *s = (Slice *)gc_alloc(vm, T_SLICE, sizeof(Slice));
    s->start = start;
    s->stop = stop;
    s->step = step;
    // Slice 可搬：GCS_SWEEP/禁搬窗以 OLD 出生时，三分量（任意脚本值）须补屏障
    gc_barrier(vm, (GCObject *)s, start);
    gc_barrier(vm, (GCObject *)s, stop);
    gc_barrier(vm, (GCObject *)s, step);
    return s;
}

// ---------------- set / frozenset ----
// 条目复用 Dict 键空间（值恒 None）：保插入序、迭代失效语义与 dict 一致
Set *pyl_new_set_tmp(VM &vm, bool frozen) {
    Set *s = (Set *)gc_alloc_tmp(vm, T_SET, sizeof(Set));
    s->items = nullptr;
    s->frozen = frozen ? 1 : 0;
    s->items = pyl_new_dict_tmp(vm); // 内部条目块经 s 可达，不单独入根
    // Set 可搬：GCS_SWEEP/禁搬窗以 OLD 出生时，条目字典为幼年 → 补 OLD→幼年屏障
    gc_barrier(vm, (GCObject *)s, v_ptrv(s->items));
    return s;
}
Set *pyl_new_set(VM &vm, bool frozen) {
    // 精确根：返回未根对象（见 pyl_new_list）。
    return pyl_new_set_tmp(vm, frozen);
}
bool set_add(VM &vm, Handle<Set> hs, Value v) {
    if (hs->frozen)
        pyl_error(vm, EXC_ATTRIBUTE, "'frozenset' object has no attribute 'add'");
    return dict_add_if_absent(vm, ::pyl::root_arg(vm, hs->items), v, VAL_NONE);
}
bool set_has(VM &vm, Handle<Set> hs, Value v) {
    Value out;
    return dict_get(vm, ::pyl::root_arg(vm, hs->items), v, &out);
}
File *pyl_new_file(VM &vm, FILE *fp, bool writable, bool binary, Str *enc, Str *errs, Str *name, Str *mode_s) {
    File *f = (File *)gc_alloc(vm, T_FILE, sizeof(File));
    f->fp = fp;
    f->writable = writable ? 1 : 0;
    f->closed = 0;
    f->binary = binary ? 1 : 0;
    f->enc = enc;
    f->errs = errs; // GC 引用（gc.cpp mark T_FILE 挂根）
    f->std = 0;
    f->name = name;
    f->mode_s = mode_s;
    f->rbuf_on = 0;
    f->rbuf_len = 0;
    f->rbuf_pos = 0;
    if (enc)
        gc_barrier(vm, (GCObject *)f, v_ptrv(enc));
    if (errs)
        gc_barrier(vm, (GCObject *)f, v_ptrv(errs));
    if (name)
        gc_barrier(vm, (GCObject *)f, v_ptrv(name));
    if (mode_s)
        gc_barrier(vm, (GCObject *)f, v_ptrv(mode_s));
    return f;
}

FILE *file_stream(VM &vm, File *f) {
    if (f->std == 1)
        return vm.out;
    if (f->std == 2)
        return vm.errout;
    if (f->std == 3)
        return vm.in ? vm.in : stdin;
    return f->fp;
}

Str *file_text_encoding(VM &vm, File *f, FILE *stream) {
    if (f->enc)
        return f->enc;
    if (f->binary || !f->std)
        return nullptr;
    const char *cn = pyl_console_stream_encoding(stream);
    return cn ? pyl_str_c(vm, cn) : nullptr;
}

DictView *pyl_new_dictview(VM &vm, Dict *d, uint8_t kind) {
    DictView *v = (DictView *)gc_alloc(vm, T_DICTVIEW, sizeof(DictView));
    v->d = d;
    v->kind = kind;
    gc_barrier(vm, (GCObject *)v, v_ptrv(d)); // OLD 视图 → 幼年源字典（审计-11 C2）
    return v;
}

// 类 __dict__ 的只读视图（typing 轮 3d-2）。
MappingProxy *pyl_new_mappingproxy(VM &vm, Dict *d) {
    MappingProxy *m = (MappingProxy *)gc_alloc(vm, T_MAPPINGPROXY, sizeof(MappingProxy));
    m->d = d;
    gc_barrier(vm, (GCObject *)m, v_ptrv(d)); // 同上
    return m;
}

} // namespace pyl

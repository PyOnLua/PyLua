// gc_finalize.cpp — GC payload 释放、弱引用回调与终结器 drain
#include "gc_internal.h"

namespace pyl {

void gc_free_natiter(VM &, GCObject *o) {
    NatIter *it = (NatIter *)o;
    if (it->state) {
        free(it->state);
        it->state = nullptr;
    }
}


void gc_free_deque(VM &vm, GCObject *o) {
    Deque *d = (Deque *)o;
    if (d->items) {
        gc_payload_sub(vm, (size_t)d->cap * sizeof(Value));
        gc_block_free(vm, d->items, (size_t)d->cap * sizeof(Value));
        d->items = nullptr;
    }
    d->cap = 0;
    d->size = 0;
    d->head = 0;
}


void gc_free_stringio(VM &, GCObject *o) {
    StringIo *s = (StringIo *)o;
    if (s->cp)
        std::free(s->cp);
    s->cp = nullptr;
    s->len = s->cap = s->pos = 0;
}


void gc_free_bytesio(VM &, GCObject *o) {
    BytesIo *b = (BytesIo *)o;
    if (b->data)
        std::free(b->data);
    b->data = nullptr;
    b->len = b->cap = b->pos = 0;
}


void gc_free_none(VM &, GCObject *) {}


void gc_free_list(VM &vm, GCObject *o) {
    List *l = (List *)o;
    if (l->items && l->items != l->inline_items) {
        gc_payload_sub(vm, (size_t)l->cap * sizeof(Value));
        gc_block_free(vm, l->items, (size_t)l->cap * sizeof(Value));
    }
}


void gc_free_dict(VM &vm, GCObject *o) {
    Dict *d = (Dict *)o;
    const bool e_inline = d->entries && d->entries == d->inline_entries;
    const bool i_inline = d->index && d->index == d->inline_index;
    size_t eb = (d->entries && !e_inline) ? (size_t)d->ecap * (sizeof(Entry) + (d->generic ? sizeof(uint64_t) : 0)) : 0;
    size_t ib = (d->index && !i_inline) ? dict_index_bytes(d->icap) : 0;
    gc_payload_sub(vm, eb + ib);
    if (!e_inline)
        gc_block_free(vm, d->entries, eb);
    if (!i_inline)
        gc_block_free(vm, d->index, ib);
}


void gc_free_proto(VM &vm, GCObject *o) {
    Proto *p = (Proto *)o;
    if (p->arrays) { // deser 合并块：一次 free，内部指针不单独释放
        vm.alloc_fn(vm.alloc_ud, p->arrays, 0, 0);
        p->arrays = nullptr;
    } else {
        gc_pf_free(vm, p->code, o);
        gc_pf_free(vm, p->lines, o);
        gc_pf_free(vm, p->k, o);
        gc_pf_free(vm, p->protos, o);
        gc_pf_free(vm, p->upvals, o);
        gc_pf_free(vm, p->param_names, o);
        gc_pf_free(vm, p->kwonly_names, o);
        gc_pf_free(vm, p->tryb, o);
        gc_pf_free(vm, p->varnames, o);
        gc_pf_free(vm, p->localvars, o);
    }
    gc_pf_free(vm, p->cols, o);
    if (p->ics)
        gc_block_free(vm, p->ics, (size_t)p->ic_n * sizeof(ICSlot));
    if (p->ic_map)
        gc_block_free(vm, p->ic_map, (size_t)p->ncode * sizeof(uint16_t));
    if (p->quick_state)
        gc_block_free(vm, p->quick_state, (size_t)p->quick_cap);
    pyl_jit_free_proto(vm, p);
    mon_proto_free(vm, p);
}


void gc_free_monitor(VM &vm, GCObject *o) {
    if (vm.mon == (MonitorState *)o)
        vm.mon = nullptr;
}


void gc_free_coroutine(VM &vm, GCObject *o) {
    Coroutine *co = (Coroutine *)o;
    pyl_fiber_count_release(vm, co);
    // O(1) 从协程根表摘除（swap-and-pop）。
    uint32_t idx = co->co_roots_idx;
    if (idx < vm.gc.co_roots_n && vm.gc.co_roots[idx] == o) {
        uint32_t last = --vm.gc.co_roots_n;
        if (idx != last) {
            GCObject *moved = vm.gc.co_roots[last];
            vm.gc.co_roots[idx] = moved;
            ((Coroutine *)moved)->co_roots_idx = idx;
        }
        co->co_roots_idx = UINT32_MAX;
    }
    // 调试帧缓存：协程回收前把挂在它 Frame 上的帧移出缓存并失效（FrameObj 不保活 co，
    // 故此处可被回收；避免缓存持有已释放 ci 的帧对象）。清扫窗口用不 rehash 的变体：
    // 此处可能正处在 sweep_young 中，任何 OOM 异常 都会留下损坏的 GC 状态。
    if (vm.mon) {
        for (Frame *c = frame_stack_base(co->fs)->next; c; c = c->next)
            mon_frame_pop_dead(vm, c);
    }
    // 先断开本协程栈上的 open upvalue 指针（存活 Upvalue 已在 gc_before_sweep 闭合；
    // 不可在此遍历已释放/已清扫的死亡 Upvalue，否则会写坏空闲槽或把死对象塞进 remembered_）。
    co->open_upvals = nullptr;
    pyl_event_unregister(vm, co);
    if (co->fiber_ctx) {
        // 接管所有权并先置空字段：~FiberContext（经 destroy()）完成平台句柄回收与 pimpl 释放。
        std::unique_ptr<FiberContext> ctx(co->fiber_ctx);
        co->fiber_ctx = nullptr;
    }
    if (co->vs.os_reserved)
        stack_release(vm, co->vs.slots, co->vs.size, 1);
    else
        gc_block_free(vm, co->vs.slots, (size_t)co->vs.size * sizeof(Value));
    if (co->roots)
        gc_block_free(vm, co->roots, (size_t)co->roots_cap * sizeof(Value));
    frame_stack_free_pages(vm, co->fs);
}


void gc_free_instance(VM &vm, GCObject *o) {
    Instance *in = (Instance *)o;
    if (in->slots && !inst_slots_inline(in)) { // 内联 slots 随对象本体释放
        gc_payload_sub(vm, (size_t)inst_cap(in) * sizeof(Value));
        gc_block_free(vm, in->slots, (size_t)inst_cap(in) * sizeof(Value));
    }
    in->slots = nullptr;
    inst_set_cap(in, 0);
    in->shape = nullptr;
    inst_free_ext(vm, in);
}


void gc_free_shape(VM &vm, GCObject *o) {
    Shape *s = (Shape *)o;
    ShapeEdge *e = s->edges;
    size_t n = 0;
    while (e) {
        ShapeEdge *nxt = e->next;
        gc_block_free(vm, e, sizeof(ShapeEdge));
        n++;
        e = nxt;
    }
    gc_payload_sub(vm, n * sizeof(ShapeEdge));
    s->edges = nullptr;
}


void gc_free_file(VM &, GCObject *o) {
    File *f = (File *)o;
    if (f->fp && !f->closed) {
        fclose(f->fp);
        f->fp = nullptr;
    }
}


void gc_free_regex(VM &, GCObject *o) {
    re_free_prog(((Regex *)o)->prog); // C++ 编译产物（regex.cpp 导出，类型不外泄）
}


void gc_free_decimal(VM &, GCObject *o) {
    dec_free_mpd(((Decimal *)o)->d); // mpd_t（core/decimal.cpp 导出；mpd_del；禁碰 VM）
}


void gc_free_bytearray(VM &vm, GCObject *o) {
    ByteArray *b = (ByteArray *)o;
    if (b->data && b->data != b->inline_data) {
        gc_payload_sub(vm, b->cap);
        gc_block_free(vm, b->data, b->cap);
    }
}


void gc_free_array(VM &vm, GCObject *o) {
    Array *a = (Array *)o;
    size_t bytes = (size_t)a->cap * arr_itemsize(a);
    gc_payload_sub(vm, bytes);
    gc_block_free(vm, a->data, bytes);
}


void gc_free_lru(VM &vm, GCObject *o) {
    LruCache *c = (LruCache *)o;
    if (c->slots) {
        gc_payload_sub(vm, (size_t)c->cap * sizeof(LruSlot));
        gc_block_free(vm, c->slots, (size_t)c->cap * sizeof(LruSlot));
    }
}


void gc_free_memview(VM &vm, GCObject *o) {
    for (uint32_t i = 0; i < vm.gc.memviews_n; i++) {
        if (vm.gc.memviews[i] == o) {
            vm.gc.memviews[i] = vm.gc.memviews[--vm.gc.memviews_n];
            break;
        }
    }
    MemView *m = (MemView *)o;
    // 已显式 release 的视图在 m_mv_release 里递减过 exports 并清了 owner/data
    if (m->released || !v_is_ptr(m->owner))
        return;
    GCObject *own = v_ptr(m->owner);
    // 死亡视图不再被遍历，其 owner 槽没经搬迁写回：按转发条目（指针类型 tag）取幸存副本，
    // 否则 counted 的 exports 会落到 from-space（回收后计数永不归零）。
    if (own && mm::hb_is_forwarded(own))
        own = mm::hb_get_forward(own);
    if (!own)
        return;
    if (own->tt == T_BYTEARRAY)
        ((ByteArray *)own)->exports--;
    else if (own->tt == T_ARRAY)
        ((Array *)own)->exports--;
}


void gc_before_sweep(void *user, bool major) {
    VM *vmp = static_cast<VM *>(user);
    if (!vmp || !vmp->gc.heap || !major)
        return;
    // MajorSweep 开始前：为本轮判死的协程闭合其仍存活的 open upvalue（仅触碰已标记存活的 Upvalue，
    // 绝不在 sweep_step 中解引用可能已清扫释放的死 Upvalue），并同步压缩 vm.gc.co_roots，
    // 防止增量清扫期间嵌套 minor GC 的 gc_rescan_coroutines_minor 扫描已死亡/已复用页的协程槽。
    uint32_t co_keep = 0;
    for (uint32_t i = 0; i < vmp->gc.co_roots_n; i++) {
        Coroutine *co = (Coroutine *)vmp->gc.co_roots[i];
        if (!co)
            continue;
        if (vmp->gc.heap->is_marked_major((GCObject *)co)) {
            co->co_roots_idx = co_keep;
            vmp->gc.co_roots[co_keep++] = (GCObject *)co;
            continue;
        }
        co->co_roots_idx = UINT32_MAX;
        Upvalue *u = co->open_upvals;
        co->open_upvals = nullptr;
        while (u) {
            Upvalue *nxt = u->next_open;
            if (!vmp->gc.heap->is_marked_major((GCObject *)u)) {
                u = nxt;
                continue;
            }
            if (u->slot) {
                u->closed = *u->slot;
                gc_barrier(*vmp, (GCObject *)u, u->closed);
            }
            u->slot = &u->closed;
            u->next_open = nullptr;
            u = nxt;
        }
    }
    vmp->gc.co_roots_n = co_keep;
    uint32_t keep = 0;
    for (uint32_t i = 0; i < vmp->gc.memviews_n; i++) {
        GCObject *o = vmp->gc.memviews[i];
        if (!o)
            continue;
        if (vmp->gc.heap->is_marked_major(o)) {
            vmp->gc.memviews[keep++] = o;
            continue;
        }
        MemView *m = (MemView *)o;
        if (!m->released && v_is_ptr(m->owner)) {
            GCObject *own = v_ptr(m->owner);
            if (own && mm::hb_is_forwarded(own))
                own = mm::hb_get_forward(own);
            if (own) {
                if (own->tt == T_BYTEARRAY)
                    ((ByteArray *)own)->exports--;
                else if (own->tt == T_ARRAY)
                    ((Array *)own)->exports--;
            }
            m->owner = VAL_NONE;
            m->released = 1; // 防 free 钩子二次递减
        }
    }
    vmp->gc.memviews_n = keep;
}


void gc_free_shared(VM &, GCObject *o) {
    SharedObj *s = (SharedObj *)o;
    if (s->region) {
        pyl_thread_shared_region_release(s->region);
        s->region = nullptr;
    }
}


void gc_free_channel(VM &, GCObject *o) { pyl_channel_unref(((Channel *)o)->cid); }


void gc_free_thread(VM &, GCObject *o) { pyl_thread_unref(((ThreadH *)o)->tid); }


void gc_free_plugin(VM &vm, GCObject *o) {
    PluginObj *po = (PluginObj *)o;
    // v6：先摘除该对象的 asyncio 登记/排队回调，再跑插件 free（free 内禁用 VM/api）
    pyl_aio_release_owner(vm, po->self);
    if (po->hooks && po->hooks->free)
        (po->hooks->free)(po->self);
}


void gc_free_native(VM &, GCObject *o) {
    Native *n = (Native *)o;
    void (*f)(void *) = n->user_free;
    if (f) {
        n->user_free = nullptr; // 防重复释放
        f(n->user);
    }
}


bool weak_pending_push(VM &vm, Value cb, Value ref) {
    if (vm.weak_pending_n == vm.weak_pending_cap) {
        // 每条目成对 Value（callback, ref）→ elemsz=2*sizeof(Value)；realloc 全量搬旧块
        uint32_t nc;
        Value *np = (Value *)gc_arr_grow(vm, vm.weak_pending, vm.weak_pending_cap, &nc, 2 * sizeof(Value), 8);
        if (!np)
            return false;
        vm.weak_pending = np;
        vm.weak_pending_cap = nc;
    }
    vm.weak_pending[vm.weak_pending_n * 2] = cb;
    vm.weak_pending[vm.weak_pending_n * 2 + 1] = ref;
    vm.weak_pending_n++;
    vm.gc.eval_breaker = 1;
    return true;
}


void gc_drain_weak_callbacks(VM &vm) {
    if (!vm.weak_pending_n || vm.gc.freeze || !vm.gc.heap)
        return;
    if (vm.gc.weak_drain_depth >= 32)
        return;
#ifdef PYLUA_APICHECK
    vm.gc.heap->assert_gc_allowed("gc_drain_weak_callbacks");
    if (vm.gc.heap->phase() == mm::Heap::Phase::MinorMark ||
        vm.gc.heap->phase() == mm::Heap::Phase::MajorAtomic ||
        (vm.gc.heap->phase() == mm::Heap::Phase::Idle && vm.gc.heap->in_gc())) {
        fprintf(stderr, "[apicheck] gc_drain_weak_callbacks: invalid GC state phase=%d in_gc=%d\n",
                (int)vm.gc.heap->phase(), (int)vm.gc.heap->in_gc());
        abort();
    }
#endif
    struct DepthGuard {
        uint32_t *d = nullptr;
        explicit DepthGuard(uint32_t &x) : d(&x) { ++*d; }
        ~DepthGuard() {
            if (d && *d)
                --*d;
        }
        DepthGuard(const DepthGuard &) = delete;
        DepthGuard &operator=(const DepthGuard &) = delete;
    } dg(vm.gc.weak_drain_depth);

    stack_ensure(vm, vm.co, vm.co->vs.top + 2);
    uint32_t n = vm.weak_pending_n;
    uint32_t cap = vm.weak_pending_cap;
    size_t qbytes = (size_t)cap * 2 * sizeof(Value);
    Value *q = vm.weak_pending;
    struct QGuard {
        VM *vmp = nullptr;
        Value *p = nullptr;
        size_t bytes = 0;
        QGuard(VM &v, Value *qp, size_t b) : vmp(&v), p(qp), bytes(b) {}
        ~QGuard() {
            if (p)
                vmp->alloc_fn(vmp->alloc_ud, p, bytes, 0);
        }
        QGuard(const QGuard &) = delete;
        QGuard &operator=(const QGuard &) = delete;
    } qg(vm, q, qbytes);
    vm.weak_pending_n = 0;
    vm.weak_pending = nullptr;
    vm.weak_pending_cap = 0;

    mm::RootScope scope(*vm.gc.heap);
    const uint32_t root_base = scope.watermark();
    try {
        for (uint32_t i = 0; i < n; i++) {
            (void)scope.pin(q[i * 2]);
            (void)scope.pin(q[i * 2 + 1]);
        }
    } catch (...) {
        vm.weak_pending = q;
        vm.weak_pending_n = n;
        vm.weak_pending_cap = cap;
        qg.p = nullptr;
        throw;
    }
    vm.alloc_fn(vm.alloc_ud, q, qbytes, 0);
    q = nullptr;
    qg.p = nullptr;

    uint32_t cur_idx = 0;
    bool done = false;
    struct WeakResumeGuard {
        VM *v = nullptr;
        mm::RootScope *sc = nullptr;
        uint32_t base = 0;
        uint32_t total = 0;
        uint32_t *idx = nullptr;
        bool *finished = nullptr;
        WeakResumeGuard(VM *vp, mm::RootScope *sp, uint32_t b, uint32_t t, uint32_t *ip, bool *fp)
            : v(vp), sc(sp), base(b), total(t), idx(ip), finished(fp) {}
        ~WeakResumeGuard() {
            if (!finished || *finished || !v || !sc || !idx)
                return;
            for (uint32_t j = *idx + 1; j < total; j++) {
                (void)weak_pending_push(*v, sc->get(base + j * 2), sc->get(base + j * 2 + 1));
            }
        }
        WeakResumeGuard(const WeakResumeGuard &) = delete;
        WeakResumeGuard &operator=(const WeakResumeGuard &) = delete;
    } wrg(&vm, &scope, root_base, n, &cur_idx, &done);

    for (; cur_idx < n; cur_idx++) {
        Value cb = scope.get(root_base + cur_idx * 2);
        Value ref = scope.get(root_base + cur_idx * 2 + 1);
        if (!v_is_ptr(cb) || v_ptr(cb)->tt >= T_COUNT)
            continue; // [隔离D2] 僵尸cb跳过
        Value out;
        pyl_pcall(vm, cb, &ref, 1, &out);
    }
    done = true;
}


void gc_drain_finalizers_outside_gc(VM &vm) {
    GC &g = vm.gc;
    if (!g.heap || !g.heap->has_pending_finalizers())
        return;
    if (g.heap->phase() != mm::Heap::Phase::Idle)
        return;
#ifdef PYLUA_APICHECK
    if (g.heap->in_gc()) {
        fprintf(stderr, "[apicheck] gc_drain_finalizers_outside_gc: in_gc is true while phase == Idle\n");
        abort();
    }
    g.heap->assert_gc_allowed("gc_drain_finalizers_outside_gc");
#endif
    g.heap->drain_pending_finalizers();
}


void gc_on_finalize(void *user, Value obj) {
    VM &vm = *static_cast<VM *>(user);
    if (!v_is_ptr(obj))
        return;
    GCObject *o = v_ptr(obj);
    if (o->tt == T_COROUTINE) {
        pyl_gen_close_for_gc(vm, reinterpret_cast<Coroutine *>(o));
        return;
    }
    if (o->tt != T_INSTANCE)
        return;
    Instance *in = reinterpret_cast<Instance *>(o);
    if (!in->type)
        return;
    if (!vm.gc.del_str)
        vm.gc.del_str = pyl_str_c(vm, "__del__");
    Value del = type_find_attr(vm, in->type, vm.gc.del_str);
    if (del == VAL_UNDEF || !v_is_ptr(del))
        return;
    Value out;
    pyl_pcall(vm, del, &obj, 1, &out);
}


void gc_free_payload(VM &vm, GCObject *o) {
    if (!o || o->tt >= T_COUNT)
        gc_registry_abort();
    GcFreeFn f = g_gc_free[o->tt];
    if (!f)
        gc_registry_abort();
    f(vm, o);
}


void gc_free_all(VM &vm) {
    // 老化对象 LIFO 释放：Upvalue/Coroutine 的跨对象链可能指向已先释放的对象，
    // destroy_all 前先断开 per-Coroutine open_upvals——否则销毁期读写已释放节点 UAF。
    vm.main_co.open_upvals = nullptr;
    for (uint32_t i = 0; i < vm.gc.co_roots_n; i++) {
        ((Coroutine *)vm.gc.co_roots[i])->open_upvals = nullptr;
    }
    // 监控状态若先于 old 协程释放（destroy_all 先 young 后 old），gc_free_coroutine 的
    // mon_frame_pop_dead 会解引用已释放 frame_cache；先摘掉 vm.mon（帧/缓存随堆销毁）。
    vm.mon = nullptr;
    // 字符串码点侧表的 offs 表项由 destroy_all 的 gc_note_dead 逐串归还（原始块页此时还在）；
    // 先于 destroy_all 清表：表本体（≥2 KiB）走 alloc_fn，destroy_all 之后再清会落入已销毁的堆。
    pyl_str_pos_clear(vm);
    // 先断开所有 MemView 的 owner：销毁顺序不保证 owner 晚于视图，free_payload 解引用
    // 已释放 owner 会 UAF（旧 gc_free_all 的 pass0 同型）。
    if (vm.gc.heap) {
        auto detach = [](void *, GCObject *o) {
            if (o->tt == T_MEMVIEW)
                reinterpret_cast<MemView *>(o)->owner = VAL_NONE;
        };
        vm.gc.heap->for_each_object(detach, nullptr);
        vm.gc.heap->destroy_all();
    }
    gc_uid_clear(vm);
    // payload 原始块页随 Heap 销毁（mm::OldSpace::destroy），无独立池可清。
}


} // namespace pyl

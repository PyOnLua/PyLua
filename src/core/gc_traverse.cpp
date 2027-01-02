// gc_traverse.cpp — GC 对象遍历、脏卡扫描与根枚举
#include "gc_internal.h"

namespace pyl {

void gc_trav_none(mm::Heap &, GCObject *, mm::SlotVisitor &) {}


void gc_trav_list(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    List *l = (List *)o;
    ListStrat st = list_strat(l);
    if (st == LIST_STRAT_INT48 || st == LIST_STRAT_DOUBLE) {
#ifdef PYLUA_APICHECK
        for (uint32_t i = 0; i < l->size; i++) {
            if ((st == LIST_STRAT_INT48 && !v_is_int(l->items[i])) ||
                (st == LIST_STRAT_DOUBLE && !v_is_double(l->items[i]))) {
                fprintf(stderr, "pylua: fatal: list strategy invariant violated\n");
                abort();
            }
        }
#endif
        return;
    }
    v.visit_values(l->items, l->size);
}


void gc_trav_dict(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Dict *d = (Dict *)o;
    // [0, head) 是删除留下的死前缀（插入恒追加在 esize、不会回填），无需判空遍历
    for (uint32_t i = d->head; i < d->esize; i++) {
        if (d->entries[i].k == VAL_UNDEF)
            continue;
        gc_mark_value(v, &d->entries[i].k);
        gc_mark_value(v, &d->entries[i].v);
    }
}


void gc_trav_tuple(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Tuple *t = (Tuple *)o;
    v.visit_values(t->items, t->len);
}


void gc_trav_proto(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    VM &vm = *static_cast<VM *>(heap.hooks().user);
    Proto *p = (Proto *)o;
    gc_mark_obj(v, &p->annot);
    gc_mark_obj(v, &p->name);
    gc_mark_obj(v, &p->source);
    gc_mark_obj(v, &p->module_name);
    gc_mark_obj(v, &p->doc);
    gc_mark_obj(v, &p->qualname);
    // 五个数组判空：分配失败留下的"计数非零、指针为空"的半建 Proto 不得在遍历时取下标——与 gc_trav_function 同型
    if (p->k)
        for (uint32_t i = 0; i < p->nk; i++)
            gc_mark_value(v, &p->k[i]);
    if (p->protos)
        for (uint32_t i = 0; i < p->nprotos; i++)
            gc_mark_obj(v, &p->protos[i]);
    if (p->upvals)
        for (uint32_t i = 0; i < p->nupvals; i++)
            gc_mark_obj(v, &p->upvals[i].name);
    // param_names：bind_args 的 kw 匹配读此裸 Str** 数组（vm.cpp "unexpected keyword argument" 路径）
    if (p->param_names)
        for (uint32_t i = 0; i < p->nparam_names; i++)
            gc_mark_obj(v, &p->param_names[i]);
    if (p->kwonly_names)
        for (uint32_t i = 0; i < p->nkwonly; i++)
            gc_mark_obj(v, &p->kwonly_names[i]);
    // v18 调试信息：唯一名表（localvars 只存下标，不持有引用）
    if (p->varnames)
        for (uint32_t i = 0; i < p->nvarnames; i++)
            gc_mark_obj(v, &p->varnames[i]);
    if (p->ics) { // 内联缓存槽：只有 1/2/3/7/13/14/15/16 持 GC 引用；aux 与 val 共用 union，须按 kind 区分。
        // 有效性与执行侧同口径（合并代际戳校验）。
        for (uint32_t i = 0; i < p->ic_n; i++) {
            ICSlot &ic = p->ics[i];
            if (!ic_slot_live(vm, ic))
                continue;
            const uint8_t k = ic.kind;
            if (k == 1 || k == 2 || k == 3 || k == 7 || k == 13 || k == 14 || k == 15 || k == 16)
                gc_mark_value(v, &ic.val);
        }
    }
}


void gc_trav_frame(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    FrameObj *f = (FrameObj *)o;
    gc_mark_value(v, &f->func);
    gc_mark_value(v, &f->code);
    gc_mark_value(v, &f->globals);
    gc_mark_value(v, &f->trace);
    gc_mark_obj(v, &f->proto); // 代码对象/局部变量调试信息的宿主
}


void gc_trav_monitor(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    MonitorState *m = (MonitorState *)o;
    for (int t = 0; t < MON_TOOL_COUNT; t++) {
        gc_mark_value(v, &m->names[t]);
        for (int e = 0; e < MON_EV_COUNT; e++)
            gc_mark_value(v, &m->cbs[t][e]);
    }
    gc_mark_value(v, &m->missing);
    gc_mark_value(v, &m->disable);
    gc_mark_value(v, &m->trace_cb);
    gc_mark_value(v, &m->profile_cb);
    gc_mark_obj(v, &m->frame_cache);
    gc_mark_obj(v, &m->code_cache);
}


void gc_trav_function(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Function *f = (Function *)o;
    gc_mark_obj(v, &f->p);
    for (uint32_t i = 0; i < f->nupvals; i++)
        gc_mark_obj(v, &f->upvals[i]);
    gc_mark_obj(v, &f->defaults);
    gc_mark_obj(v, &f->kw_defaults);
    gc_mark_obj(v, &f->attrs);
    gc_mark_obj(v, &f->slots);
}


void gc_trav_native(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Native *n = (Native *)o;
    gc_mark_obj(v, &n->name);
    gc_mark_value(v, &n->owner);
}


void gc_trav_file(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    File *f2 = (File *)o;
    gc_mark_obj(v, &f2->enc);
    gc_mark_obj(v, &f2->errs);
    gc_mark_obj(v, &f2->name);
    gc_mark_obj(v, &f2->mode_s);
}


void gc_trav_bound(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Bound *b = (Bound *)o;
    gc_mark_value(v, &b->self);
    gc_mark_value(v, &b->func);
}


void gc_trav_wrapper(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Wrapper *w = (Wrapper *)o; // property: a-d 四脚本引用；class/static: a（b-d 构造点置 None）
    gc_mark_value(v, &w->a);
    gc_mark_value(v, &w->b);
    gc_mark_value(v, &w->c);
    gc_mark_value(v, &w->d);
}


void gc_trav_slice(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Slice *s = (Slice *)o; // 三槽位原样存任意脚本值（3.12+ 不收窄）
    gc_mark_value(v, &s->start);
    gc_mark_value(v, &s->stop);
    gc_mark_value(v, &s->step);
}


void gc_trav_upval(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Upvalue *u = (Upvalue *)o;
    gc_mark_value(v, &u->closed);
    if (u->slot)
        gc_mark_value(v, u->slot); // open 值在栈上（栈同为根）
}


void gc_trav_type(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    VM &vm = *static_cast<VM *>(heap.hooks().user);
    Type *t = (Type *)o;
    gc_mark_obj(v, &t->name);
    gc_mark_obj(v, &t->dict);
    for (uint32_t i = 0; i < t->nmro; i++)
        gc_mark_obj(v, &t->mro[i]);
    gc_mark_obj(v, &t->meta);
    gc_mark_obj(v, &t->qualname);
    for (uint32_t i = 0; i < t->nbases && t->bases; i++)
        gc_mark_obj(v, &t->bases[i]);
    // M-4：子类弱引用表——强标 List 与 WeakRef 对象本身（WeakRef.trav 不追 referent，弱语义保持：死子类可回收）
    gc_mark_obj(v, &t->subclasses_wrefs);
    gc_mark_obj(v, &t->shape_root); // 布局根（item 2）
    // per-Type 属性缓存：仅当前代际有效；陈旧项直接清空，避免 pin 住已死 Str*/Type*。
    for (int i = 0; i < TYPE_ATTR_CACHE_SLOTS; i++) {
        TypeAttrCacheEntry &ce = t->attr_cache[i];
        if (ce.epoch != 0 && ce.epoch == vm.type_dict_epoch) {
            gc_mark_obj(v, &ce.name);
            gc_mark_value(v, &ce.value);
            gc_mark_obj(v, &ce.owner);
        } else if (ce.epoch != 0 || ce.name || ce.owner || ce.value != VAL_UNDEF) {
            ce.name = nullptr;
            ce.value = VAL_UNDEF;
            ce.owner = nullptr;
            ce.epoch = 0;
        }
    }
    // 描述符目标缓存：同口径——失效槽位直接清空。
    for (int i = 0; i < TYPE_DESCR_CACHE_SLOTS; i++) {
        DescrCacheEntry &de = t->descr_cache[i];
        if (de.epoch != 0 && de.epoch == vm.type_dict_epoch) {
            gc_mark_obj(v, &de.name);
            gc_mark_value(v, &de.descr);
            gc_mark_value(v, &de.get_fn);
            gc_mark_value(v, &de.set_fn);
            gc_mark_value(v, &de.del_fn);
        } else if (de.epoch != 0 || de.name) {
            de.name = nullptr;
            de.descr = VAL_UNDEF;
            de.get_fn = VAL_UNDEF;
            de.set_fn = VAL_UNDEF;
            de.del_fn = VAL_UNDEF;
            de.epoch = 0;
        }
    }
    if (t->dunder_epoch != 0 && t->dunder_epoch == vm.type_dict_epoch) {
        gc_mark_value(v, &t->d_init);
        gc_mark_value(v, &t->d_next);
        gc_mark_value(v, &t->d_iter);
        gc_mark_value(v, &t->d_len);
        gc_mark_value(v, &t->d_add);
        gc_mark_value(v, &t->d_eq);
        gc_mark_value(v, &t->d_lt);
        gc_mark_value(v, &t->d_str);
        gc_mark_value(v, &t->d_repr);
        gc_mark_value(v, &t->d_contains);
    } else if (t->dunder_epoch != 0) {
        t->dunder_epoch = 0;
        t->dunder_mask = 0;
        t->d_init = VAL_UNDEF;
        t->d_next = VAL_UNDEF;
        t->d_iter = VAL_UNDEF;
        t->d_len = VAL_UNDEF;
        t->d_add = VAL_UNDEF;
        t->d_eq = VAL_UNDEF;
        t->d_lt = VAL_UNDEF;
        t->d_str = VAL_UNDEF;
        t->d_repr = VAL_UNDEF;
        t->d_contains = VAL_UNDEF;
    }
}


void gc_trav_instance(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Instance *in = (Instance *)o;
    gc_mark_obj(v, &in->type);
    gc_mark_obj(v, &in->attrs);
    gc_mark_obj(v, &in->shape);          // 两种布局互斥：非当前模式恒 nullptr
    if (InstanceExt *e = inst_ext(in)) { // 重实例字段（payload/host_type/lazy tb 是 GC 引用）
        gc_mark_value(v, &e->payload);
        gc_mark_obj(v, &e->host_type);
        gc_mark_value(v, &e->tb_prefix);
        for (uint32_t i = 0; i < e->tb_n && e->tb_frames; i++)
            if (e->tb_frames[i].proto)
                gc_mark_obj(v, &e->tb_frames[i].proto);
    }
    // shape 布局：slots 是实例自有 Value 数组（内联或外置）
    if (in->slots) {
        uint32_t n = in->shape ? in->shape->nslots : 0;
        uint32_t cap = inst_cap(in);
        if (n > cap)
            n = cap;
        v.visit_values(in->slots, n);
    }
}


void gc_trav_shape(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Shape *s = (Shape *)o;
    gc_mark_obj(v, &s->parent);
    gc_mark_obj(v, &s->key);
    for (ShapeEdge *e = s->edges; e; e = e->next) {
        gc_mark_obj(v, &e->key);
        gc_mark_obj(v, &e->child);
    }
}


void gc_trav_module(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Module *m = (Module *)o;
    gc_mark_obj(v, &m->name);
    gc_mark_obj(v, &m->globals);
}


void gc_trav_coroutine(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    FiberCore *co = (FiberCore *)o;
    if (co->status != CO_DEAD) {
        uint32_t sn = co->vs.top < co->vs.size ? co->vs.top : co->vs.size;
        v.visit_values(co->vs.slots, sn);
    }
    // CI_INIT_RET 帧的 self 独立根：脚本可改写/覆盖 base[0]（self=…、*args、del self），
    // 只靠参数槽会漏根——GC 回收后 RETURN 返回悬垂实例。
    for (Frame *c = frame_stack_base(co->fs)->next; c; c = c->next) {
        if (ci_init_ret(c))
            gc_mark_value(v, &c->init_self);
        // 活动帧的 Proto 是执行中的代码：必须显式保活（模块级 Proto 未必有 Function 值在栈上）。
        gc_mark_obj(v, &c->proto);
    }
    // 精确根：该协程当前所有活动 RootScope 的根槽（索引稳定，GC 只扫 [0, roots_n)）。
    uint32_t rn = co->roots_n < co->roots_cap ? co->roots_n : co->roots_cap;
    v.visit_values(co->roots, rn);
    for (AddrRootNode *lp = co->addr_roots; lp; lp = lp->next)
        if (lp->p)
            gc_mark_value(v, lp->p);
    gc_mark_value(v, &co->gen_func);
    gc_mark_obj(v, &co->gen_args);
    gc_mark_value(v, &co->resume_arg);
    gc_mark_value(v, &co->yield_value);
    gc_mark_value(v, &co->pending_exc);
    gc_mark_value(v, &co->saved_last_exc);
    if (co->status != CO_DEAD) {
        if (co->fiber_locals)
            gc_mark_obj(v, &co->fiber_locals);
        if (co->fiber_cleanup)
            gc_mark_obj(v, &co->fiber_cleanup);
        gc_mark_value(v, &co->entry);
        gc_mark_value(v, &co->args);
        gc_mark_value(v, &co->kw);
        gc_mark_value(v, &co->result);
    }
    if (co->caller)
        gc_mark_obj(v, &co->caller);
    if (co->sched_next)
        gc_mark_obj(v, &co->sched_next);
    if (co->green_mode) {
        gc_mark_value(v, &co->green_result);
        gc_mark_value(v, &co->green_error);
        gc_mark_value(v, &co->green_wake);
        gc_mark_value(v, &co->green_context);
    }
    if (co->event_mailbox) {
        for (auto &ev : co->event_mailbox->events)
            if (ev.vm_value != VAL_NONE)
                gc_mark_value(v, &ev.vm_value);
    }
    for (Upvalue *u = co->open_upvals; u; u = u->next_open) {
        Upvalue *up = u;
        gc_mark_obj(v, &up);
    }
}


void gc_rescan_coroutines_minor(VM &vm) {
    GC &g = vm.gc;
    if (!g.heap || g.heap->phase() != mm::Heap::Phase::MinorMark)
        return;
    auto scan_slot = [&](Value *slot, bool *young) {
        if (!slot)
            return;
        gc_mark_value(vm, slot);
        Value v = *slot;
        if (v_is_ptr(v)) {
            GCObject *o = v_ptr(v);
            if (o && !mm::hb_is_old(o))
                *young = true;
        }
    };
    for (uint32_t i = 0; i < g.co_roots_n; i++) {
        Coroutine *co = (Coroutine *)g.co_roots[i];
        if (!co || co == &vm.main_co)
            continue;
        if (co->status == CO_DEAD) {
            // 调度器会在 Fiber 死亡后把结果/异常写入 green_result/green_error；dead 协程
            // 仍可能被脚本 GreenThread 引用（并为 _sched_state 读取），minor 必须同步标记。
            if (v_is_ptr(co->yield_value))
                gc_mark_value(vm, &co->yield_value);
            if (v_is_ptr(co->gen_func))
                gc_mark_value(vm, &co->gen_func);
            if (v_is_ptr(co->resume_arg))
                gc_mark_value(vm, &co->resume_arg);
            if (v_is_ptr(co->pending_exc))
                gc_mark_value(vm, &co->pending_exc);
            if (v_is_ptr(co->saved_last_exc))
                gc_mark_value(vm, &co->saved_last_exc);
            if (co->gen_args)
                gc_mark_obj(vm, &co->gen_args);
            if (co->green_mode) {
                if (v_is_ptr(co->green_result))
                    gc_mark_value(vm, &co->green_result);
                if (v_is_ptr(co->green_error))
                    gc_mark_value(vm, &co->green_error);
                if (v_is_ptr(co->green_wake))
                    gc_mark_value(vm, &co->green_wake);
                if (v_is_ptr(co->green_context))
                    gc_mark_value(vm, &co->green_context);
            }
            if (co->event_mailbox) {
                for (auto &ev : co->event_mailbox->events)
                    if (ev.vm_value != VAL_NONE)
                        gc_mark_value(vm, &ev.vm_value);
            }
            continue;
        }
        const bool parked = co->status == CO_SUSPENDED || co->status == CO_NEW;
        bool young = false;
        // 跳扫只针对"大块且稳定"的栈：挂起且上次扫描确认栈内无幼年引用时不再重扫。
        // gen_*/roots 等小字段每轮照扫（它们可能长期指向幼年对象，不能作为跳扫判据）。
        if (parked && co != vm.co && !co->may_young) {
            ++g.co_skipped;
        } else {
            for (uint32_t k = 0; k < co->vs.top && k < co->vs.size; k++)
                scan_slot(&co->vs.slots[k], &young);
            ++g.co_scanned;
            if (parked && co != vm.co)
                co->may_young = young ? 1 : 0;
        }
        for (Frame *c = frame_stack_base(co->fs)->next; c; c = c->next)
            if (ci_init_ret(c))
                scan_slot(&c->init_self, &young);
        for (uint32_t k = 0; k < co->roots_n && k < co->roots_cap; k++)
            scan_slot(&co->roots[k], &young);
        for (AddrRootNode *lp = co->addr_roots; lp; lp = lp->next)
            if (lp->p)
                scan_slot(lp->p, &young);
        scan_slot(&co->gen_func, &young);
        scan_slot(&co->resume_arg, &young);
        scan_slot(&co->yield_value, &young);
        scan_slot(&co->pending_exc, &young);
        scan_slot(&co->saved_last_exc, &young);
        if (co->gen_args)
            gc_mark_obj(vm, &co->gen_args);
        if (co->fiber_locals)
            gc_mark_obj(vm, &co->fiber_locals);
        if (co->fiber_cleanup)
            gc_mark_obj(vm, &co->fiber_cleanup);
        scan_slot(&co->entry, &young);
        scan_slot(&co->args, &young);
        scan_slot(&co->kw, &young);
        scan_slot(&co->result, &young);
        if (co->caller)
            gc_mark_obj(vm, &co->caller);
        if (co->sched_next)
            gc_mark_obj(vm, &co->sched_next);
        if (co->green_mode) {
            scan_slot(&co->green_result, &young);
            scan_slot(&co->green_error, &young);
            scan_slot(&co->green_wake, &young);
            scan_slot(&co->green_context, &young);
        }
        if (co->event_mailbox) {
            for (auto &ev : co->event_mailbox->events)
                if (ev.vm_value != VAL_NONE)
                    scan_slot(&ev.vm_value, &young);
        }
    }
}


void gc_shrink_suspended_stacks(VM &vm) {
    GC &g = vm.gc;
    for (uint32_t i = 0; i < g.co_roots_n; i++) {
        Coroutine *co = (Coroutine *)g.co_roots[i];
        if (!co || co == vm.co || co == &vm.main_co)
            continue;
        if (co->status != CO_SUSPENDED && co->status != CO_NEW)
            continue;
        stack_shrink_memory(vm, co);
    }
}


void gc_trav_iter(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) { gc_mark_value(v, &((Iter *)o)->src); }


void gc_trav_natiter(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    NatIter *it = (NatIter *)o;
    gc_mark_value(v, &it->fn);
    gc_mark_value(v, &it->sentinel);
    gc_mark_value(v, &it->extra);
    Value *its = ni_its(it);
    for (int32_t i = 0; i < it->n; i++)
        gc_mark_value(v, &its[i]);
}


void gc_trav_partial(mm::Heap &, GCObject *o, mm::SlotVisitor &v) {
    Partial *p = (Partial *)o;
    gc_mark_value(v, &p->fn);
    gc_mark_value(v, &p->args);
    gc_mark_value(v, &p->kw);
}


void gc_trav_deque(mm::Heap &, GCObject *o, mm::SlotVisitor &v) {
    Deque *d = (Deque *)o;
    if (!d->items || !d->cap)
        return;
    uint32_t mask = d->cap - 1;
    for (uint32_t i = 0; i < d->size; i++)
        gc_mark_value(v, &d->items[(d->head + i) & mask]);
}


void gc_trav_defaultdict(mm::Heap &, GCObject *o, mm::SlotVisitor &v) {
    DefaultDict *d = (DefaultDict *)o;
    gc_mark_obj(v, &d->d);
    gc_mark_value(v, &d->default_factory);
}


void gc_trav_datetime(mm::Heap &, GCObject *o, mm::SlotVisitor &v) {
    DateTime *d = (DateTime *)o;
    gc_mark_value(v, &d->tzinfo);
}


void gc_trav_set(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    // 判空化：pyl_new_set 先清 items 再建内层 dict——半建 Set（items==nullptr、内层 dict
    // 未建）被回收扫到时这里会遇到空指针
    gc_mark_obj(v, &((Set *)o)->items);
}


void gc_trav_regex(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    gc_mark_value(v, &((Regex *)o)->pattern); // Value（str|bytes）
}


void gc_trav_decctx(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    DecCtx *c = (DecCtx *)o;
    gc_mark_obj(v, &c->flags);
    gc_mark_obj(v, &c->traps);
    gc_mark_value(v, &c->saved); // Value（VAL_NONE/零值常态，mark 自判）
}


void gc_trav_dictview(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) { gc_mark_obj(v, &((DictView *)o)->d); }


void gc_trav_mappingproxy(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    gc_mark_obj(v, &((MappingProxy *)o)->d);
}


void gc_trav_memview(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    gc_mark_value(v, &((MemView *)o)->owner);
}


void gc_trav_rematch(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    ReMatch *m = (ReMatch *)o;
    gc_mark_value(v, &m->subject);
    gc_mark_obj(v, &m->re);
}


void gc_trav_super(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Super *sp = (Super *)o;
    gc_mark_obj(v, &sp->cls);
    gc_mark_value(v, &sp->obj);
    gc_mark_value(v, &sp->bind); // 元类方法里 = 被实例化的类
}


void gc_mark_posts_cb(void *ud, Value *slot) { gc_mark_value(*(VM *)ud, slot); }


void gc_mark_abi_handles(VM &vm) {
    for (uint32_t i = 0; i < vm.abi_temp_n; i++)
        if (vm.abi_temp[i].v != VAL_NONE)
            gc_mark_value(vm, &vm.abi_temp[i].v);
    for (uint32_t i = 0; i < vm.abi_perm_n; i++)
        if (vm.abi_perm[i].v != VAL_NONE)
            gc_mark_value(vm, &vm.abi_perm[i].v);
}


void gc_mark_roots(VM &vm, bool minor) {

#ifdef PYL_VM_TRACE
    {
        char tb[160];
        int tn = snprintf(tb, sizeof(tb), "[gc] roots: co=%p(main=%d) top=%u s0=%llx s1=%llx s2=%llx\n", (void *)vm.co,
                          (int)(vm.co == &vm.main_co), vm.main_co.vs.top,
                          vm.main_co.vs.top > 0 ? (unsigned long long)vm.main_co.vs.slots[0] : 0ull,
                          vm.main_co.vs.top > 1 ? (unsigned long long)vm.main_co.vs.slots[1] : 0ull,
                          vm.main_co.vs.top > 2 ? (unsigned long long)vm.main_co.vs.slots[2] : 0ull);
        if (tn > 0)
            _write(2, tb, (unsigned)tn);
    }
#endif
    for (uint32_t i = 0; i < vm.main_co.vs.top && i < vm.main_co.vs.size; i++) {
        gc_mark_value(vm, &vm.main_co.vs.slots[i]);
    }
    if (vm.main_co.fiber_locals)
        gc_mark_obj(vm, &vm.main_co.fiber_locals);
    if (vm.main_co.fiber_cleanup)
        gc_mark_obj(vm, &vm.main_co.fiber_cleanup);
    if (v_is_ptr(vm.main_co.green_context))
        gc_mark_value(vm, &vm.main_co.green_context);
    if (v_is_ptr(vm.main_co.saved_last_exc))
        gc_mark_value(vm, &vm.main_co.saved_last_exc);
    if (vm.main_co.event_mailbox) {
        for (auto &ev : vm.main_co.event_mailbox->events)
            if (ev.vm_value != VAL_NONE)
                gc_mark_value(vm, &ev.vm_value);
    }
    // main 协程的 CI_INIT_RET 帧 init_self（同 gc_trav_coroutine：脚本覆盖 base[0] 时仍须有根）
    for (Frame *c = frame_stack_base(vm.main_co.fs)->next; c; c = c->next) {
        if (ci_init_ret(c))
            gc_mark_value(vm, &c->init_self);
        gc_mark_obj(vm, &c->proto); // 主协程活动帧的执行中 Proto
    }
    // minor：挂起协程栈重扫/跳扫（协程对象为非移动 OLD，minor 不遍历它）。
    gc_rescan_coroutines_minor(vm);
    // ============ 运行链显式根============
    // vm.co 与 co->prev 恢复链此前不是任何 GC 边（rf.caller 是 C 栈局部、prev 不入trav）
    if (vm.co && vm.co != &vm.main_co) {
        mark_obj_gray(vm, (GCObject *)vm.co);
        for (Coroutine *p = vm.co->prev; p && p != &vm.main_co; p = p->prev)
            mark_obj_gray(vm, (GCObject *)p);
    }
    // GreenThread 调度器表（ready/waits/wait_queues）里的协程同样不是任何 GC 边：显式挂根。
    rt_fiber_green_mark_roots(vm);
    gc_mark_obj(vm, &vm.builtins);
    for (uint32_t i = 0; i < vm.compile_roots_n; i++) // 编译期常量挂根（NK_Bytes 窗口）
        gc_mark_value(vm, &vm.compile_roots[i]);
    gc_mark_obj(vm, &vm.modules);
    for (int i = 0; i < PK_MAX; i++) {
        gc_mark_obj(vm, &vm.prim_types[i]);
        gc_mark_obj(vm, &vm.method_tables[i]);
    }
    gc_mark_obj(vm, &vm.object_type);
    gc_mark_obj(vm, &vm.frozenset_type);
    gc_mark_obj(vm, &vm.dt_tzinfo_type);
    gc_mark_obj(vm, &vm.dt_date_type);
    gc_mark_obj(vm, &vm.dt_timezone_type);
    gc_mark_obj(vm, &vm.empty_tuple); // 空元组单例（old 出生；major 需根）
    gc_mark_obj(vm, &vm.ext_self);
    gc_mark_obj(vm, &vm.ext_kw);
    for (int i = 0; i < EXC_KIND_COUNT; i++)
        gc_mark_obj(vm, &vm.exc_types[i]);
    if (vm.exc_default_init != VAL_UNDEF)
        gc_mark_value(vm, &vm.exc_default_init);
    // decimal：当前 Context + 脚本注册的信号类（calloc 零值非 VAL_NONE——守卫式判 T_DECCTX/T_TYPE，未初始化即跳过）
    if (v_is_decctx(vm.dec_ctx))
        gc_mark_value(vm, &vm.dec_ctx);
    for (int i = 0; i < 9; i++)
        if (v_is_ptr(vm.dec_exc[i]) && v_ptr(vm.dec_exc[i])->tt == T_TYPE)
            gc_mark_value(vm, &vm.dec_exc[i]);
    for (Upvalue *u = vm.main_co.open_upvals; u; u = u->next_open)
        mark_obj_gray(vm, (GCObject *)u);
    // 驻留串可回收：strtab 不再全量挂根
    gc_mark_obj(vm, &vm.gc.del_str);                    // "__del__" 预解析缓存（B1 预扫零分配契约——悬垂即 UAF）
    gc_mark_obj(vm, &vm.diag_cache_path);               // 诊断回显路径缓存（借自 Proto.source；str_eq 读悬垂即 UAF）
    for (uint32_t i = 0; i < vm.small_int_strs_hi; i++) // 整数缓存已用上界（避免每轮固定扫 8208 槽）
        gc_mark_obj(vm, &vm.small_int_strs[i]);
    for (uint32_t i = 0; i < vm.small_char_strs_hi; i++) // ASCII 单字符常驻单例（0..127，不回收）
        gc_mark_obj(vm, &vm.small_char_strs[i]);
    for (int i = 0; i < RID_COUNT; i++)
        gc_mark_obj(vm, &vm.reserved[i]);
    gc_mark_value(vm, &vm.err);
    // 延迟 traceback 待定帧里的 Proto 保活（unwind/catch 窗口内可能触发 GC）
    for (uint32_t i = 0; i < vm.tb_frames_n; i++)
        if (vm.tb_frames[i].proto)
            gc_mark_obj(vm, &vm.tb_frames[i].proto);
    // 预置 MemoryError 单例：分配失败零分配直抛的异常对象——常驻根
    gc_mark_value(vm, &vm.mem_err);
    // NotImplemented 单例：prelude 脚本实例，协议判定每每解引用——常驻根
    gc_mark_value(vm, &vm.not_impl);
    // <late-default> 单例：=> 延迟默认占位——常驻根
    gc_mark_value(vm, &vm.late_default);
    gc_mark_value(vm, &vm.last_exc); // 最近捕获异常（sys.exc_info 现状）
    // 监控状态：vm.mon 是裸指针根（sys.monitoring 的全部回调/缓存都在其内）
    gc_mark_obj(vm, &vm.mon);
    // 元类 __call__ 默认实现的一次性跳过标记（typing 轮 3c）：存活期持有被实例化的类——常驻根
    gc_mark_value(vm, &vm.meta_call_skip);
    // v5：插件类型缓存（per-VM 链；Type 本体随 GC 回收，节点是根登记处）
    for (PluginTypeNode *ptn = vm.plugin_types; ptn; ptn = ptn->next)
        gc_mark_obj(vm, &ptn->type);
    // weak_pending/finals 队根挂（审核轮存量洞修复）
    for (uint32_t i = 0; i < vm.weak_pending_n * 2; i++)
        gc_mark_value(vm, &vm.weak_pending[i]);
    // 精确根：main 协程的 RootScope 根槽。keep 表已删除——分配默认不入根。
    for (uint32_t i = 0; i < vm.main_co.roots_n && i < vm.main_co.roots_cap; i++) {
        gc_mark_value(vm, &vm.main_co.roots[i]);
    }
    // ABI v8 句柄表：插件/宿主可见值的根。搬迁时 gc_mark_value 就地写回 AbiHandle::v。
    gc_mark_abi_handles(vm);
    // 地址锚根（Root<Value>(RootLocalTag{}, vm, local)）：native/host 栈局部 Value 的自动搬迁根。
    // 按协程隔离；main_co 的节点在此扫描，子协程节点在 gc_trav_coroutine / gc_rescan_coroutines_minor 扫描。
    for (AddrRootNode *lp = vm.main_co.addr_roots; lp; lp = lp->next)
        if (lp->p) {
            gc_mark_value(vm, lp->p);
        }
    // aio_post 跨线程队列：payload 由宿主队列自持有根（锁内纯枚举，回调只置灰）
    pyl_aio_mark_posts(vm, gc_mark_posts_cb, &vm);
#ifdef PYL_VM_TRACE
    {
        char tb[200];
        int off = snprintf(tb, sizeof(tb), "[gc] frames(main top=%u):", vm.main_co.vs.top);
        for (Frame *c = vm.main_co.ci; c && c != frame_stack_base(vm.main_co.fs) && off < 180; c = c->prev)
            off += snprintf(tb + off, sizeof(tb) - (size_t)off, " p=%p", (void *)c->proto);
        snprintf(tb + off, sizeof(tb) - (size_t)off, "\n");
        _write(2, tb, (unsigned)strlen(tb));
    }
#endif
}


void gc_trav_lru(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    LruCache *c = (LruCache *)o;
    gc_mark_value(v, &c->fn);
    gc_mark_obj(v, &c->map);
    if (c->slots) {
        for (uint32_t i = 0; i < c->cap; i++) {
            if (c->slots[i].key == VAL_UNDEF)
                continue;
            gc_mark_value(v, &c->slots[i].key);
            gc_mark_value(v, &c->slots[i].val);
        }
    }
}


void gc_trav_plugin(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    PluginObj *po = (PluginObj *)o;
    gc_mark_obj(v, &po->type);
    gc_mark_obj(v, &po->attrs);
}


void gc_trav_weakref(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    WeakRef *w = (WeakRef *)o;
    heap.note_weak_slot(&w->referent);
    if (w->callback != VAL_NONE)
        gc_mark_value(v, &w->callback);
}


void gc_dirty_visit_list(mm::Heap &, GCObject *o, mm::SlotVisitor &v, uint32_t chunk) {
    List *l = (List *)o;
    ListStrat st = list_strat(l);
    if (st == LIST_STRAT_INT48 || st == LIST_STRAT_DOUBLE)
        return;
    uint32_t start = chunk * 64u;
    if (start >= l->size)
        return;
    uint32_t end = start + 64u;
    if (end > l->size)
        end = l->size;
    v.visit_values(l->items + start, end - start);
}


void gc_dirty_visit_dict(mm::Heap &, GCObject *o, mm::SlotVisitor &v, uint32_t chunk) {
    Dict *d = (Dict *)o;
    uint32_t start = chunk * 64u;
    if (start >= d->esize)
        return;
    uint32_t end = start + 64u;
    if (end > d->esize)
        end = d->esize;
    for (uint32_t i = start; i < end; i++) {
        if (d->entries[i].k == VAL_UNDEF)
            continue;
        v.visit(&d->entries[i].k);
        v.visit(&d->entries[i].v);
    }
}


void gc_dirty_visit_instance(mm::Heap &, GCObject *o, mm::SlotVisitor &v, uint32_t chunk) {
    Instance *in = (Instance *)o;
    if (!in->slots || !in->shape)
        return;
    uint32_t n = in->shape->nslots;
    const uint32_t cap = inst_cap(in);
    if (n > cap)
        n = cap;
    uint32_t start = chunk * 64u;
    if (start >= n)
        return;
    uint32_t end = start + 64u;
    if (end > n)
        end = n;
    if (in->attrs)
        v.visit_object(v.ctx, (GCObject **)&in->attrs);
    for (uint32_t i = start; i < end; i++)
        v.visit(&in->slots[i]);
}


} // namespace pyl

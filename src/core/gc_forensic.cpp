// gc_forensic.cpp — GC 法证/调试工具集：· gc_registry_abort / gc_registry_abort_forensic — 注册表分派失败 abort 路径· report_still_referenced — 漏标反扫· gc_debug_validate — 堆引用完整性校验（apicheck 档每 minor 尾执法）· gc_trace_mark_dead — mark_obj_gray 的尸体反扫 [实验 C]（trace 档专用）全部 abort/调试冷路径，release 常态零执行；字段清单与 gc_trav_* 同口径维护（新增类型四处同步：gc_trav_* / 反扫枚举 / gc_debug_validate / gc_free_*）。

#include "../pyl.h"
#include "gc_internal.h"
#include "mm/immix.h"
#ifdef _WIN32
#include <io.h>           // _write（调试输出）
#else
#include <unistd.h>
#define _write write      // POSIX：gc.cpp 同口径
#endif
#include <cstdio>

namespace pyl {

[[noreturn]] static void gc_registry_abort(const char* kind, uint8_t tt, const char* why) {
  const char* nm = (tt < T_COUNT && g_gc_names[tt]) ? g_gc_names[tt] : "?";
  fprintf(stderr, "pylua: GC %s dispatch failed: tt=%u name=%s (%s) — aborting\n",
          kind, (unsigned)tt, nm, why);
  abort();
}

// 法证（PYLUA_GC_POISON/GC 注册表越界触警时）：反扫持有者 + 帧链定位（abort 路径内执行，常态零开销；16:500 孤例定因工具）
[[noreturn]] void gc_registry_abort_forensic(VM& vm, GCObject* o, const char* kind,
                                                    uint8_t tt, const char* why) {
  fprintf(stderr, "pylua: GC %s dispatch failed: tt=%u (%s) at o=%p (%s) — forensic:\n",
          kind, (unsigned)tt, (tt < T_COUNT && g_gc_names[tt]) ? g_gc_names[tt] : "?",
          (void*)o, why);
  bool onlist = false;
  for (GCObject* x = vm.gc.objects; x; x = x->next)
    if (x == o) { onlist = true; break; }
  fprintf(stderr, "  [forensic] onlist=%d marked=%u size=%u\n",
          (int)onlist, (unsigned)(o->marked & 0x3f), o->size);
  report_still_referenced(vm, o);  // 活 holder 引用反扫（LEAK-PATH）
  {
    // main_co 内嵌于 VM 不在链上，单独扫
    Coroutine* targets[64]; int nt = 0;
    targets[nt++] = &vm.main_co;
    for (GCObject* x = vm.gc.objects; x && nt < 64; x = x->next)
      if (x->tt == T_COROUTINE) targets[nt++] = (Coroutine*)x;
    for (int c = 0; c < nt; c++) {
      Coroutine* co = targets[c];
      if (!co || !co->stack) continue;
      for (uint32_t i = 0; i < co->stacksize; i++) {
        if (i >= co->stack_top && !v_is_ptr(co->stack[i])) continue;
        if (v_is_ptr(co->stack[i]) && v_ptr(co->stack[i]) == o)
          fprintf(stderr, "  [forensic] REF-BY: coroutine(o=%p%s%s) stack[%u]%s top=%u\n",
                  (void*)co, co == &vm.main_co ? ",main" : "",
                  co == vm.co ? ",running" : "", i,
                  (i >= co->stack_top) ? " (ABOVE TOP!)" : "", co->stack_top);
      }
    }
  }
  {
    Coroutine* co = vm.co;
    fprintf(stderr, "  [forensic] co=%s status=%d frames:\n",
            co == &vm.main_co ? "main" : "other", (int)co->status);
    for (CallInfo* ci = co->ci; ci; ci = ci->prev) {
      const char* nm = (ci->proto && ci->proto->name) ? ci->proto->name->data : "?";
      long base = ci->base ? (long)(ci->base - co->stack) : -1;
      long pc = (ci->proto && ci->proto->code && ci->saved_pc >= ci->proto->code)
                    ? (long)(ci->saved_pc - ci->proto->code) : -1;
      fprintf(stderr, "    fn=%s base=%ld frame_top=%u entry_top=%u pc#%ld%s\n",
              nm, base, ci->frame_top, ci->entry_top, pc,
              ci == &co->base_ci ? " (base_ci)" : "");
      if (ci == &co->base_ci) break;
    }
  }
  {
     // 悬垂引用只能位于根集裸数组或协程五值字段（gen_func/gen_args/resume_arg/ yield_value/pending_exc——gc_trav_coroutine 同口径）
    {  // 协程五值字段（协程活而字段悬垂=零命中签名）
      Coroutine* cs[65]; int nc = 0;
      cs[nc++] = &vm.main_co;
      for (GCObject* x = vm.gc.objects; x && nc < 65; x = x->next)
        if (x->tt == T_COROUTINE) cs[nc++] = (Coroutine*)x;
      for (int c = 0; c < nc; c++) {
        Coroutine* co = cs[c];
        if (v_is_ptr(co->gen_func) && v_ptr(co->gen_func) == o)
          fprintf(stderr, "  [forensic] REF-BY: coroutine(o=%p%s) gen_func\n",
                  (void*)co, co == vm.co ? ",running" : "");
        if ((GCObject*)co->gen_args == o)
          fprintf(stderr, "  [forensic] REF-BY: coroutine(o=%p%s) gen_args\n",
                  (void*)co, co == vm.co ? ",running" : "");
        if (v_is_ptr(co->resume_arg) && v_ptr(co->resume_arg) == o)
          fprintf(stderr, "  [forensic] REF-BY: coroutine(o=%p%s) resume_arg\n",
                  (void*)co, co == vm.co ? ",running" : "");
        if (v_is_ptr(co->yield_value) && v_ptr(co->yield_value) == o)
          fprintf(stderr, "  [forensic] REF-BY: coroutine(o=%p%s) yield_value\n",
                  (void*)co, co == vm.co ? ",running" : "");
        if (v_is_ptr(co->pending_exc) && v_ptr(co->pending_exc) == o)
          fprintf(stderr, "  [forensic] REF-BY: coroutine(o=%p%s) pending_exc\n",
                  (void*)co, co == vm.co ? ",running" : "");
      }
    }
    for (uint32_t i = 0; i < vm.gc.co_roots_n; i++)
      if ((GCObject*)vm.gc.co_roots[i] == o)
        fprintf(stderr, "  [forensic] REF-BY: co_roots[%u] (swept coroutine residue)\n", i);
    for (Upvalue* u = vm.open_upvals; u; u = u->next_open)
      if ((GCObject*)u == o)
        fprintf(stderr, "  [forensic] REF-BY: open_upvals chain (swept upvalue residue)\n");
    for (uint32_t i = 0; i < vm.compile_roots_n; i++)
      if (v_is_ptr(vm.compile_roots[i]) && v_ptr(vm.compile_roots[i]) == o)
        fprintf(stderr, "  [forensic] REF-BY: compile_roots[%u]\n", i);
    for (int i = 0; i < 8208; i++)
      if ((GCObject*)vm.small_int_strs[i] == o)
        fprintf(stderr, "  [forensic] REF-BY: small_int_strs[%d] (i-16=%d)\n", i, i - 16);
    if ((GCObject*)vm.gc.del_str == o)
      fprintf(stderr, "  [forensic] REF-BY: gc.del_str cache\n");
    if ((GCObject*)vm.diag_cache_path == o)
      fprintf(stderr, "  [forensic] REF-BY: diag_cache_path cache\n");
    if (v_is_ptr(vm.err) && v_ptr(vm.err) == o)
      fprintf(stderr, "  [forensic] REF-BY: vm.err\n");
    for (uint32_t i = 0; i < vm.weak_pending_n * 2; i++)
      if (v_is_ptr(vm.weak_pending[i]) && v_ptr(vm.weak_pending[i]) == o)
        fprintf(stderr, "  [forensic] REF-BY: weak_pending[%u]\n", i);
    for (uint32_t i = 0; i < vm.gc.finals_n; i++)
      if (v_is_ptr(vm.gc.finals[i]) && v_ptr(vm.gc.finals[i]) == o)
        fprintf(stderr, "  [forensic] REF-BY: finals[%u]\n", i);
    if (vm.strtab)
      for (uint32_t i = 0; i < vm.strtab_cap; i++)
        if ((GCObject*)vm.strtab[i] == o)
          fprintf(stderr, "  [forensic] REF-BY: strtab[%u] (swept interned str residue)\n", i);
  }
  gc_registry_abort(kind, tt, why);
}

// （翻转是增量 GC 的机制，STW 下徒增边角复杂度）
template <class F>
static bool forensic_each_ref(GCObject* h, F&& f) {
  switch (h->tt) {
    case T_LIST: { List* l = (List*)h; if (l->items) for (uint32_t i = 0; i < l->size; i++) if (v_is_ptr(l->items[i]) && f("items", v_ptr(l->items[i]))) return true; break; }
    case T_TUPLE: { Tuple* t = (Tuple*)h; for (uint32_t i = 0; i < t->len; i++) if (v_is_ptr(t->items[i]) && f("items", v_ptr(t->items[i]))) return true; break; }
    case T_DICT: { Dict* d = (Dict*)h; if (d->entries) for (uint32_t i = 0; i < d->esize; i++) { if (d->entries[i].k == VAL_UNDEF) continue; if (v_is_ptr(d->entries[i].k) && f("entry.k", v_ptr(d->entries[i].k))) return true; if (v_is_ptr(d->entries[i].v) && f("entry.v", v_ptr(d->entries[i].v))) return true; } break; }
    case T_SET: if (f("items", (GCObject*)((Set*)h)->items)) return true; break;
    case T_INSTANCE: { Instance* in = (Instance*)h; if (f("type", (GCObject*)in->type)) return true; if (in->attrs && f("attrs", (GCObject*)in->attrs)) return true; if (in->shape && f("shape", (GCObject*)in->shape)) return true; if (InstanceExt* e = inst_ext(in)) { if (v_is_ptr(e->payload) && f("payload", v_ptr(e->payload))) return true; if (e->host_type && f("host_type", (GCObject*)e->host_type)) return true; } if (in->slots) { uint32_t sn = in->shape ? in->shape->nslots : 0; uint32_t cap = inst_cap(in); if (sn > cap) sn = cap; for (uint32_t i = 0; i < sn; i++) if (v_is_ptr(in->slots[i]) && f("slots", v_ptr(in->slots[i]))) return true; } break; }
    case T_SHAPE: { Shape* sp = (Shape*)h; if (sp->parent && f("parent", (GCObject*)sp->parent)) return true; if (sp->key && f("key", (GCObject*)sp->key)) return true; for (ShapeEdge* e = sp->edges; e; e = e->next) { if (e->key && f("edge.key", (GCObject*)e->key)) return true; if (e->child && f("edge.child", (GCObject*)e->child)) return true; } break; }
    case T_MODULE: { Module* m = (Module*)h; if (f("globals", (GCObject*)m->globals)) return true; if (f("name", (GCObject*)m->name)) return true; break; }
    case T_TYPE: { Type* t = (Type*)h; if (f("dict", (GCObject*)t->dict)) return true; if (f("name", (GCObject*)t->name)) return true; if (t->meta && f("meta", (GCObject*)t->meta)) return true; if (t->qualname && f("qualname", (GCObject*)t->qualname)) return true; for (uint32_t i = 0; i < t->nmro; i++) if (f("mro", (GCObject*)t->mro[i])) return true; if (t->bases) for (uint32_t i = 0; i < t->nbases; i++) if (f("bases", (GCObject*)t->bases[i])) return true; break; }
    case T_FUNCTION: { Function* fn = (Function*)h; if (f("p", (GCObject*)fn->p)) return true; if (fn->defaults && f("defaults", (GCObject*)fn->defaults)) return true; if (fn->kw_defaults && f("kw_defaults", (GCObject*)fn->kw_defaults)) return true; if (fn->attrs && f("attrs", (GCObject*)fn->attrs)) return true; if (fn->slots && f("slots", (GCObject*)fn->slots)) return true; if (fn->upvals) for (uint32_t i = 0; i < fn->nupvals; i++) if (f("upvals", (GCObject*)fn->upvals[i])) return true; break; }
    case T_PROTO: { Proto* p2 = (Proto*)h; if (f("name", (GCObject*)p2->name)) return true; if (f("source", (GCObject*)p2->source)) return true; if (f("module_name", (GCObject*)p2->module_name)) return true; if (p2->annot && f("annot", (GCObject*)p2->annot)) return true; if (p2->doc && f("doc", (GCObject*)p2->doc)) return true; if (p2->qualname && f("qualname", (GCObject*)p2->qualname)) return true; if (p2->k) for (uint32_t i = 0; i < p2->nk; i++) if (v_is_ptr(p2->k[i]) && f("k", v_ptr(p2->k[i]))) return true; if (p2->ics) for (uint32_t i = 0; i < p2->ic_n; i++) if (p2->ics[i].valid && v_is_ptr(p2->ics[i].val) && f("ic.val", v_ptr(p2->ics[i].val))) return true; if (p2->protos) for (uint32_t i = 0; i < p2->nprotos; i++) if (f("protos", (GCObject*)p2->protos[i])) return true; if (p2->param_names) for (uint32_t i = 0; i < p2->nparam_names; i++) if (f("param_names", (GCObject*)p2->param_names[i])) return true; if (p2->kwonly_names) for (uint32_t i = 0; i < p2->nkwonly; i++) if (f("kwonly_names", (GCObject*)p2->kwonly_names[i])) return true; if (p2->varnames) for (uint32_t i = 0; i < p2->nvarnames; i++) if (f("varnames", (GCObject*)p2->varnames[i])) return true; break; }
    case T_BOUND: { Bound* b = (Bound*)h; if (v_is_ptr(b->self) && f("self", v_ptr(b->self))) return true; if (v_is_ptr(b->func) && f("func", v_ptr(b->func))) return true; break; }
    case T_WRAPPER: { Wrapper* w = (Wrapper*)h; if (v_is_ptr(w->a) && f("a", v_ptr(w->a))) return true; if (v_is_ptr(w->b) && f("b", v_ptr(w->b))) return true; if (v_is_ptr(w->c) && f("c", v_ptr(w->c))) return true; if (v_is_ptr(w->d) && f("d", v_ptr(w->d))) return true; break; }
    case T_SLICE: { Slice* s = (Slice*)h; if (v_is_ptr(s->start) && f("start", v_ptr(s->start))) return true; if (v_is_ptr(s->stop) && f("stop", v_ptr(s->stop))) return true; if (v_is_ptr(s->step) && f("step", v_ptr(s->step))) return true; break; }
    case T_UPVAL: { Upvalue* u = (Upvalue*)h; if (v_is_ptr(u->closed) && f("closed", v_ptr(u->closed))) return true; if (u->slot && v_is_ptr(*u->slot) && f("slot*", v_ptr(*u->slot))) return true; break; }
    case T_COROUTINE: { Coroutine* c = (Coroutine*)h; if (c->stack) for (uint32_t i = 0; i < c->stack_top && i < c->stacksize; i++) if (v_is_ptr(c->stack[i]) && f("costack", v_ptr(c->stack[i]))) return true; break; }
    case T_ITER: { Iter* it = (Iter*)h; if (v_is_ptr(it->src) && f("src", v_ptr(it->src))) return true; break; }
    case T_NATITER: { NatIter* ni = (NatIter*)h; if (v_is_ptr(ni->fn) && f("fn", v_ptr(ni->fn))) return true; if (v_is_ptr(ni->sentinel) && f("sentinel", v_ptr(ni->sentinel))) return true; { Value* its = ni_its(ni); for (int32_t i = 0; i < ni->n; i++) if (v_is_ptr(its[i]) && f("its", v_ptr(its[i]))) return true; } break; }
    case T_DICTVIEW: if (f("d", (GCObject*)((DictView*)h)->d)) return true; break;
    case T_MAPPINGPROXY: if (f("d", (GCObject*)((MappingProxy*)h)->d)) return true; break;
    case T_MEMVIEW: { MemView* mv = (MemView*)h; if (v_is_ptr(mv->owner) && f("owner", v_ptr(mv->owner))) return true; break; }
    case T_FILE: { File* fl = (File*)h; if (fl->name && f("name", (GCObject*)fl->name)) return true; if (fl->mode_s && f("mode_s", (GCObject*)fl->mode_s)) return true; if (fl->enc && f("enc", (GCObject*)fl->enc)) return true; if (fl->errs && f("errs", (GCObject*)fl->errs)) return true; break; }
    case T_SUPER: { Super* sp = (Super*)h; if (f("cls", (GCObject*)sp->cls)) return true; if (v_is_ptr(sp->obj) && f("obj", v_ptr(sp->obj))) return true; if (v_is_ptr(sp->bind) && f("bind", v_ptr(sp->bind))) return true; break; }
    case T_REGEX: if (v_is_ptr(((Regex*)h)->pattern) && f("pattern", v_ptr(((Regex*)h)->pattern))) return true; break;
    case T_REMATCH: { ReMatch* rm = (ReMatch*)h; if (v_is_ptr(rm->subject) && f("subject", v_ptr(rm->subject))) return true; if (f("re", (GCObject*)rm->re)) return true; break; }
    case T_NATIVE: { Native* n = (Native*)h; if (f("name", (GCObject*)n->name)) return true; if (v_is_ptr(n->owner) && f("owner", v_ptr(n->owner))) return true; break; }
    case T_LRU: { LruCache* c = (LruCache*)h; if (v_is_ptr(c->fn) && f("fn", v_ptr(c->fn))) return true; if (f("map", (GCObject*)c->map)) return true; if (c->slots) for (uint32_t i = 0; i < c->cap; i++) { if (c->slots[i].key == VAL_UNDEF) continue; if (v_is_ptr(c->slots[i].key) && f("slot.key", v_ptr(c->slots[i].key))) return true; if (v_is_ptr(c->slots[i].val) && f("slot.val", v_ptr(c->slots[i].val))) return true; } break; }
    case T_PLUGIN: { PluginObj* po = (PluginObj*)h; if (f("type", (GCObject*)po->type)) return true; if (f("attrs", (GCObject*)po->attrs)) return true; break; }
    case T_DECCTX: { DecCtx* c = (DecCtx*)h; if (f("flags", (GCObject*)c->flags)) return true; if (f("traps", (GCObject*)c->traps)) return true; if (v_is_ptr(c->saved) && f("saved", v_ptr(c->saved))) return true; break; }
    case T_CSVDIALECT: { CsvDialect* d = (CsvDialect*)h; if (f("lineterminator", (GCObject*)d->lineterminator)) return true; break; }
    case T_CSVREADER: { CsvReader* r = (CsvReader*)h; if (v_is_ptr(r->input_iter) && f("input_iter", v_ptr(r->input_iter))) return true; if (v_is_ptr(r->dialect) && f("dialect", v_ptr(r->dialect))) return true; if (v_is_ptr(r->fields) && f("fields", v_ptr(r->fields))) return true; break; }
    case T_CSVWRITER: { CsvWriter* w = (CsvWriter*)h; if (v_is_ptr(w->write) && f("write", v_ptr(w->write))) return true; if (v_is_ptr(w->dialect) && f("dialect", v_ptr(w->dialect))) return true; break; }
    case T_FRAME: { FrameObj* fr = (FrameObj*)h; if (v_is_ptr(fr->func) && f("func", v_ptr(fr->func))) return true; if (v_is_ptr(fr->code) && f("code", v_ptr(fr->code))) return true; if (v_is_ptr(fr->globals) && f("globals", v_ptr(fr->globals))) return true; if (v_is_ptr(fr->trace) && f("trace", v_ptr(fr->trace))) return true; if (f("proto", (GCObject*)fr->proto)) return true; break; }
    case T_MONITOR: { MonitorState* m = (MonitorState*)h; for (int t = 0; t < MON_TOOL_COUNT; t++) { if (v_is_ptr(m->names[t]) && f("name", v_ptr(m->names[t]))) return true; for (int e = 0; e < MON_EV_COUNT; e++) if (v_is_ptr(m->cbs[t][e]) && f("cb", v_ptr(m->cbs[t][e]))) return true; } if (v_is_ptr(m->missing) && f("missing", v_ptr(m->missing))) return true; if (v_is_ptr(m->disable) && f("disable", v_ptr(m->disable))) return true; if (v_is_ptr(m->trace_cb) && f("trace_cb", v_ptr(m->trace_cb))) return true; if (v_is_ptr(m->profile_cb) && f("profile_cb", v_ptr(m->profile_cb))) return true; if (f("frame_cache", (GCObject*)m->frame_cache)) return true; if (f("code_cache", (GCObject*)m->code_cache)) return true; break; }
    default: break;
  }
  return false;
}

void report_still_referenced(VM& vm, GCObject* victim) {
  for (GCObject* o = vm.gc.objects; o; o = o->next) {
    if (o == victim) continue;
    const char* via = nullptr;
    forensic_each_ref(o, [&](const char* fld, GCObject* ref) {
      if (ref == victim) { via = fld; return true; }
      return false;
    });
    if (via && (o->marked & 3) != GC_WHITE0) {  // 活 holder（黑/灰）引用白 victim = 真漏标；死→死级联不报
      char tb[160];
      int tn = snprintf(tb, sizeof(tb),
          "[gc] LEAK-PATH: victim(tt=%u,o=%p) referenced by live tt=%u o=%p marked=%u via %s\n",
          (unsigned)victim->tt, (void*)victim, (unsigned)o->tt, (void*)o,
          (unsigned)(o->marked & 3), via);
      if (tn > 0) _write(2, tb, (unsigned)tn);
    }
  }
}

// APICHECK 分代不变式①（propagate 之后、from-space 回收之前调用）：活对象不得再指向
// from-space 对象——活对象都被遍历过，被搬走的子对象应已就地写回新地址；仍指 from-space
// 说明 holder 没被遍历（漏登记/出列过早），from-space 收口后即悬垂。
void gc_apicheck_no_fromspace_refs(VM& vm, const char* where) {
  GC& g = vm.gc;
  if (!g.nrs[0] && !g.nrs_from) return;
  if (!g.copy_allowed) return;
  size_t from_used = g.nrs_from ? g.nrs_from_used : g.nrs_used[g.nrs_active];
  if (!from_used) return;
  uint8_t* fb = g.nrs_from ? g.nrs_from : g.nrs[g.nrs_active];
  uint8_t* fe = fb + from_used;
  uint8_t* tb2 = g.nrs_to ? g.nrs_to : g.nrs[g.nrs_active ^ 1];
  size_t to_used = g.nrs_to ? g.nrs_to_used : g.nrs_used[g.nrs_active ^ 1];
  uint8_t* te2 = tb2 + to_used;
  auto in_from = [&](GCObject* o) {
    uint8_t* p = (uint8_t*)o;
    return p >= fb && p < fe;
  };
  char buf[256];
  int hits = 0;
  auto chk = [&](GCObject* o) {
    if (o->tt == T_MEMVIEW) return;  // owner 由 gc_detach_dead_memviews 单独修正
    forensic_each_ref(o, [&](const char* fld, GCObject* ref) {
      if (!in_from(ref)) return false;
      if (fld[0] == 'i' && fld[1] == 'c') return false;  // IC 槽：搬迁后由 ic_epoch 统一失效
      hits++;
      int tn = snprintf(buf, sizeof(buf),
          "[apicheck] %s: 活对象 tt=%u o=%p 仍指 from-space %p (tt=%u fwd=%d) via %s\n",
          where, (unsigned)o->tt, (void*)o, (void*)ref, (unsigned)ref->tt,
          (ref->marked & GC_FORWARDED) ? 1 : 0, fld);
      if (tn > 0) _write(2, buf, (unsigned)tn);
      return false;
    });
  };
  // 活对象：objects 链上的老年代 + 已黑幼年，以及 to-space 幸存者
  for (GCObject* o = g.objects; o; o = o->next) {
    if (!gc_is_old(o) && (o->marked & 0x3) != GC_BLACK) continue;
    chk(o);
  }
  for (uint8_t* p = tb2; p < te2;) {
    GCObject* o = (GCObject*)p;
    uint32_t sz = o->size;
    if (sz < sizeof(GCObject)) break;
    p += ((size_t)sz + 15u) & ~(size_t)15u;
    chk(o);
  }
  if (hits) {
    int tn = snprintf(buf, sizeof(buf), "[apicheck] %s: %d 条 from-space 悬垂引用\n", where, hits);
    if (tn > 0) _write(2, buf, (unsigned)tn);
    abort();
  }
}

static int forensic_ptr_cmp(const void* a, const void* b) {
  const GCObject* x = *(const GCObject* const*)a;
  const GCObject* y = *(const GCObject* const*)b;
  return (x < y) ? -1 : (x > y) ? 1 : 0;
}
static void forensic_snap_count_cb(void* p, mm::GCObject*) { ++*(uint32_t*)p; }
struct ForensicSnapFill { const GCObject** snap; uint32_t* si; };
static void forensic_snap_fill_cb(void* p, mm::GCObject* mo) {
  ForensicSnapFill* c = static_cast<ForensicSnapFill*>(p);
  c->snap[(*c->si)++] = (const GCObject*)mo;
}

void gc_debug_validate(VM& vm, bool pre_sweep) {
  GC& g = vm.gc;
  uint32_t n = 0;
  uint32_t immix_n = 0;
  for (GCObject* o = g.objects; o; o = o->next) n++;
  if (g.nrs[0]) {
    for (int s = 0; s < 2; s++) {
      uint8_t* p = g.nrs[s];
      uint8_t* end = p + g.nrs_used[s];
      while (p < end) {
        GCObject* o = (GCObject*)p;
        uint32_t sz = o->size;
        if (sz < sizeof(GCObject)) break;
        p += ((size_t)sz + 15u) & ~(size_t)15u;
        n++;
      }
    }
  }
  // Immix 对象不在 objects 链/半区里：必须一并进快照，否则指向它们的合法引用会被
  // 误报成 dangling（APICHECK+PYLUA_IMMIX 档）。
  if (g.immix) g.immix->for_each_object(&forensic_snap_count_cb, &immix_n);
  n += immix_n;
  if (!n) return;
  // 地址有序快照（局部暂存，alloc_fn 托管；混合 Immix 块后链表序不再近有序 → 通用排序）
  const GCObject** snap = (const GCObject**)vm.alloc_fn(vm.alloc_ud, nullptr, 0,
                                                        (size_t)n * sizeof(void*));
  if (!snap) return;  // 调试档容忍：分配失败跳过本轮校验
  uint32_t si = 0;
  for (GCObject* o = g.objects; o; o = o->next) snap[si++] = o;
  if (g.nrs[0]) {
    for (int s = 0; s < 2; s++) {
      uint8_t* p = g.nrs[s];
      uint8_t* end = p + g.nrs_used[s];
      while (p < end) {
        GCObject* o = (GCObject*)p;
        uint32_t sz = o->size;
        if (sz < sizeof(GCObject)) break;
        p += ((size_t)sz + 15u) & ~(size_t)15u;
        snap[si++] = o;
      }
    }
  }
  if (immix_n) {
    ForensicSnapFill fill{snap, &si};
    g.immix->for_each_object(&forensic_snap_fill_cb, &fill);
  }
  qsort(snap, n, sizeof(*snap), &forensic_ptr_cmp);
  auto in_list = [&](GCObject* o) {
    uint32_t lo = 0, hi = n;  // 手写二分（gc_assert_not_managed 同型）
    while (lo < hi) {
      uint32_t mid = (lo + hi) / 2;
      if (snap[mid] == o) return true;
      if (snap[mid] < o) lo = mid + 1; else hi = mid;
    }
    return false;
  };
  char tb[160];
  // APICHECK 分代不变式②（O2Y 登记）：老年代 holder 持**幼年**子对象 ⇒ 必须仍在记忆集
  // （t1/t2 之一，或 REM_T1 置位）。违反即写屏障登记丢失或出列过早——下一轮复制式 minor
  // 不会遍历该 holder，子对象被 sweep，entry 悬垂（016ee22 前 495 的 __cause__ 即此）。
  // 先于悬垂检查执行：本项是根因，悬垂只是后果。
  // 排除项：IC 槽（epoch 统一失效）、upvalue 的 slot*、协程栈（两者本身即根）。
  // 记忆集容量不足（GC_F_REM_OVERFLOW）：登记缺失是已知且被兜底的（下轮 minor 改做全量
  // 扫描/traverse 全部老年代 holder），不是写屏障不变式破裂——不得据此 abort。
  if (!(g.arr_flags & GC_F_REM_OVERFLOW)) {
    auto in_rem = [&](GCObject* o) {
      for (uint32_t i = 0; i < g.rem_n; i++) if (g.remembered[i] == o) return true;
      for (uint32_t i = 0; i < g.rem2_n; i++) if (g.remembered2[i] == o) return true;
      return false;
    };
    const char* young_fld = nullptr;
    GCObject* guilty = nullptr;
    for (GCObject* o = g.objects; o && !guilty; o = o->next) {
      if (!gc_is_old(o)) continue;
      // 监控状态是根（gc_minor 每轮 traverse_obj 强制重扫），帧缓存随其整体遍历；
      // 它们不需要 OLD→young 记忆集登记，只跳过 O2Y 项（悬垂反扫仍经 forensic_each_ref）。
      if (o->tt == T_MONITOR || o->tt == T_FRAME) continue;
      if (o->marked & GC_REM_T1) continue;
      if (in_rem(o)) continue;
      forensic_each_ref(o, [&](const char* fld, GCObject* ref) {
        if (fld[0] == 'i' && fld[1] == 'c') return false;              // IC 槽
        if (fld[0] == 's' && fld[1] == 'l' && fld[4] == '*') return false;  // upvalue slot*
        if (fld[0] == 'c' && fld[1] == 'o') return false;              // coroutine costack
        if (!ref || !in_list(ref)) return false;  // 悬垂另有专项检查，且此处不得解引用野指针
        if (!gc_is_old(ref)) { young_fld = fld; guilty = o; return true; }
        return false;
      });
    }
    if (guilty) {
      int tn = snprintf(tb, sizeof(tb),
          "[apicheck] O2Y 登记丢失: holder tt=%u o=%p age=%u marked=%#x 幼年子对象 via %s\n",
          (unsigned)guilty->tt, (void*)guilty,
          (unsigned)((guilty->marked & GC_AGE_MASK) >> 2), (unsigned)guilty->marked,
          young_fld ? young_fld : "?");
      if (tn > 0) _write(2, tb, (unsigned)tn);
      abort();
    }
  }
  for (GCObject* o = vm.gc.objects; o; o = o->next) {
    // pre_sweep（full minor 收口前）：链上仍有本轮待 sweep 的死对象，它们对已回收/已搬迁
    // 幼年值的悬垂引用是正常归宿（马上整对象释放），不是漏标——只审活口。
    if (pre_sweep && !gc_is_old(o) && (o->marked & 0x3) != GC_BLACK) continue;
    bool bad = false;
    const char* why = "";
    if (o->tt == T_FUNCTION) {
      Function* f = (Function*)o;
      bad = !in_list((GCObject*)f->p);
      why = "fn->p dangling";
      for (uint32_t i = 0; i < f->nupvals && !bad; i++) {
        bad = !in_list((GCObject*)f->upvals[i]);
        why = "fn->upvals dangling";
      }
    } else if (o->tt == T_UPVAL) {
      Upvalue* u = (Upvalue*)o;
      if (v_is_ptr(u->closed)) {
        bad = !in_list(v_ptr(u->closed));
        why = "upval->closed dangling";
      }
    } else if (o->tt == T_INSTANCE) {
      Instance* in = (Instance*)o;
      bad = !in_list((GCObject*)in->type);
      why = "instance->type dangling";
      if (bad) {
        int tn2 = snprintf(tb, sizeof(tb),
                           "[gc]   detail: inst=%p type=%p type->tt=%u name=%s marked=%u\n",
                           (void*)in, (void*)in->type,
                           in->type ? (unsigned)((GCObject*)in->type)->tt : 999u,
                           (in->type && in->type->name && in->type->name->len < 40)
                               ? in->type->name->data : "?",
                           (unsigned)(o->marked & 3));
        if (tn2 > 0) _write(2, tb, (unsigned)tn2);
      }
    } else if (o->tt == T_TYPE) {
      Type* t = (Type*)o;
      for (uint32_t i = 0; i < t->nmro && !bad; i++)
        bad = !in_list((GCObject*)t->mro[i]);
      why = "type->mro dangling";
      if (!bad && t->meta) { bad = !in_list((GCObject*)t->meta); why = "type->meta dangling"; }
      if (!bad && t->qualname) { bad = !in_list((GCObject*)t->qualname); why = "type->qualname dangling"; }
      for (uint32_t i = 0; !bad && t->bases && i < t->nbases; i++) {
        bad = !in_list((GCObject*)t->bases[i]);
        why = "type->bases dangling";
      }
    } else if (o->tt == T_DICT) {
      Dict* d = (Dict*)o;
      for (uint32_t i = 0; i < d->esize && !bad; i++) {
        if (d->entries[i].k == VAL_UNDEF) continue;
        if (v_is_ptr(d->entries[i].k)) bad = !in_list(v_ptr(d->entries[i].k));
        if (!bad && v_is_ptr(d->entries[i].v)) bad = !in_list(v_ptr(d->entries[i].v));
        if (bad) {
          // 法证细节（同 list 分支先例）：坏项 idx/原始值/payload 头，判定 k 侧还是 v 侧
          char side = 'v';
          Value bv = d->entries[i].v;
          if (v_is_ptr(d->entries[i].k) && !in_list(v_ptr(d->entries[i].k))) {
            bv = d->entries[i].k;
            side = 'k';
          }
          int tn2 = snprintf(tb, sizeof(tb),
              "[gc]   detail: dict=%p esize=%u elive=%u dead=%u gen=%llu bad_idx=%u side=%c\n",
              (void*)d, d->esize, d->elive, d->dead, (unsigned long long)d->gen, i, side);
          if (tn2 > 0) _write(2, tb, (unsigned)tn2);
          if (side == 'v' && v_is_ptr(d->entries[i].k)) {  // 活键内容 → dict 身份指认
            GCObject* ko = v_ptr(d->entries[i].k);
            if (ko->tt == T_STR) {
              Str* ks = (Str*)ko;
              int tnk = snprintf(tb, sizeof(tb), "[gc]     live key = '%.*s'\n",
                                 ks->len < 60 ? (int)ks->len : 60, ks->data);
              if (tnk > 0) _write(2, tb, (unsigned)tnk);
            } else {
              int tnk = snprintf(tb, sizeof(tb), "[gc]     live key tt=%u\n", ko->tt);
              if (tnk > 0) _write(2, tb, (unsigned)tnk);
            }
          }
          int tn3 = snprintf(tb, sizeof(tb), "[gc]     entry = 0x%016llx tag=%04x",
                             (unsigned long long)bv, (unsigned)((bv >> 48) & 0xffff));
          if (tn3 > 0) _write(2, tb, (unsigned)tn3);
          if (v_is_ptr(bv)) {
            unsigned char* pb = (unsigned char*)v_ptr(bv);
            int tn4 = snprintf(tb, sizeof(tb),
                " payload=%p head=%02x%02x%02x%02x%02x%02x%02x%02x "
                "size=%02x%02x%02x%02x tt=%02x marked=%02x age=%02x pad=%02x\n", (void*)pb,
                pb[0],pb[1],pb[2],pb[3],pb[4],pb[5],pb[6],pb[7],
                pb[8],pb[9],pb[10],pb[11],pb[12],pb[13],pb[14],pb[15]);
            if (tn4 > 0) _write(2, tb, (unsigned)tn4);
          } else {
            _write(2, "\n", 1);
          }
        }
      }
      // 索引表账目审计：占用槽 = elive、墓碑 = dead、非空槽 ≤ 半表（不变式 elive+dead ≤ icap/2，见 object.cpp dict_after_delete）。探测环（dict_get/ dict_set/dict_del…的 while (d->index[j])）靠空槽终止——表满即死循环。尾部回收轮的插删交错压力探针曾把表填满（gdb 现场卡在 dict_get 探测环），此后由本审计常驻执法
      const char* why_idx = nullptr;
      if (!bad) {
        // 条目区两头不变式（pyl.h Dict 注）
        for (uint32_t i = 0; i < d->head && !why_idx; i++)
          if (d->entries[i].k != VAL_UNDEF) why_idx = "dict head: live entry below head";
        if (!why_idx && d->head > d->esize) why_idx = "dict head > esize";
        if (!why_idx && d->head < d->esize &&
            (d->entries[d->head].k == VAL_UNDEF || d->entries[d->esize - 1].k == VAL_UNDEF))
          why_idx = "dict head/tail entry dead (head<esize)";
      }
      uint32_t occ = 0, tomb = 0;
      if (!bad && !why_idx) {
        for (uint32_t j = 0; j < d->icap && !why_idx; j++) {
          uint32_t sl = d->index[j];
          if (sl == 0xFFFFFFFFu) tomb++;
          else if (sl) {
            occ++;
            if (sl > d->esize || d->entries[sl - 1].k == VAL_UNDEF)
              why_idx = "dict index slot -> dead/out-of-range entry";
          }
        }
        if (!why_idx && (occ != d->elive || tomb != d->dead || d->elive + d->dead > d->icap / 2))
          why_idx = "dict index accounting (occ!=elive / tomb!=dead / elive+dead>icap/2)";
      }
      if (why_idx) {
        bad = true;
        int tn2 = snprintf(tb, sizeof(tb),
            "[gc]   detail: dict=%p icap=%u occ=%u tomb=%u elive=%u dead=%u esize=%u ecap=%u head=%u\n",
            (void*)d, d->icap, occ, tomb, d->elive, d->dead, d->esize, d->ecap, d->head);
        if (tn2 > 0) _write(2, tb, (unsigned)tn2);
      }
      why = why_idx ? why_idx : "dict entry dangling";
    } else if (o->tt == T_LIST || o->tt == T_TUPLE) {
      // 法证版：T_LIST(items 指针) / T_TUPLE(内联 items)；报 bad 项原始值 + payload 头
      List* l = (List*)o;
      Tuple* tp = (Tuple*)o;
      Value* items = (o->tt == T_LIST) ? l->items : tp->items;
      uint32_t n = (o->tt == T_LIST) ? l->size : tp->len;
      int first_bad = -1;
      for (uint32_t i = 0; i < n; i++)
        if (v_is_ptr(items[i]) && !in_list(v_ptr(items[i]))) { first_bad = (int)i; break; }
      bad = first_bad >= 0;
      why = (o->tt == T_LIST) ? "list->items dangling" : "tuple->items dangling";
      if (bad) {
        int tn2 = snprintf(tb, sizeof(tb),
            "[gc]   %s detail: o=%p marked=%u items=%p size=%u cap=%u bad_idx=%d\n",
            (o->tt == T_LIST) ? "list" : "tuple", (void*)o, (unsigned)(o->marked & 0x3f),
            (void*)items, n, (o->tt == T_LIST) ? l->cap : tp->len, first_bad);
        if (tn2 > 0) _write(2, tb, (unsigned)tn2);
        uint32_t lo = (uint32_t)(first_bad > 0 ? first_bad - 1 : 0);
        for (uint32_t i = lo; i < n && i < (uint32_t)first_bad + 3; i++) {
          Value v = items[i];
          int tn3 = snprintf(tb, sizeof(tb), "[gc]     item[%u] = 0x%016llx tag=%04x",
                             i, (unsigned long long)v, (unsigned)((v >> 48) & 0xffff));
          if (tn3 > 0) _write(2, tb, (unsigned)tn3);
          if (v_is_ptr(v)) {  // payload 头 16 字节（next/size/tt/marked + 后 8 字节）
            unsigned char* pb = (unsigned char*)v_ptr(v);
            int tn4 = snprintf(tb, sizeof(tb),
                " payload=%p head=%02x%02x%02x%02x%02x%02x%02x%02x %02x%02x%02x%02x%02x%02x%02x%02x\n",
                (void*)pb, pb[0],pb[1],pb[2],pb[3],pb[4],pb[5],pb[6],pb[7],
                pb[8],pb[9],pb[10],pb[11],pb[12],pb[13],pb[14],pb[15]);
            if (tn4 > 0) _write(2, tb, (unsigned)tn4);
          } else {
            _write(2, "\n", 1);
          }
        }
      }
    }
    if (bad) {
      int tn = snprintf(tb, sizeof(tb), "[gc] VALIDATE FAIL: tt=%u o=%p %s\n",
                        (unsigned)o->tt, (void*)o, why);
      if (tn > 0) _write(2, tb, (unsigned)tn);
      // 写坏时刻执行位置：当前帧函数名 + pc 指针 + 指令偏移
      if (vm.co && vm.co->ci) {
        CallInfo* ci = vm.co->ci;
        const char* fname = "?";
        uint32_t pc_off = 0;
        if (ci->func && v_is_ptr(*ci->func) && v_ptr(*ci->func)->tt == T_FUNCTION) {
          Proto* p = ((Function*)v_ptr(*ci->func))->p;
          if (p && p->name) fname = p->name->data;
          if (p && p->code && vm.co->pc >= p->code) {
            pc_off = (uint32_t)(vm.co->pc - p->code);
            if (pc_off > p->ncode) pc_off = p->ncode;
          }
        }
        int tn5 = snprintf(tb, sizeof(tb), "[gc]   at fn=%s pc#%u\n", fname, pc_off);
        if (tn5 > 0) _write(2, tb, (unsigned)tn5);
      }
      vm.alloc_fn(vm.alloc_ud, (void*)snap, 0, 0);
      return;
    }
  }
  // 精确根：keep 表已删除；根槽由 Coroutine::stack/roots 扫描，法证检查只保留堆链快照校验。
  //
  vm.alloc_fn(vm.alloc_ud, (void*)snap, 0, 0);
}

#ifdef PYL_VM_TRACE
void gc_trace_mark_dead(VM& vm, GCObject* o) {
  {
    bool onlist = false;
    for (GCObject* x = vm.gc.objects; x; x = x->next)
      if (x == o) { onlist = true; break; }
    if (!onlist) {
      char tb[220];
      int tn = snprintf(tb, sizeof(tb),
          "[gc] MARK-DEAD-PTR: o=%p tt=%u(graying) — NOT in objects list!\n",
          (void*)o, (unsigned)o->tt);
      if (tn > 0) _write(2, tb, (unsigned)tn);
      // 反扫：谁引用这具尸体？（全类型全字段 + 栈槽；字段枚举 = forensic_each_ref）
      for (GCObject* h = vm.gc.objects; h; h = h->next) {
        const char* fld = nullptr;
        forensic_each_ref(h, [&](const char* f2, GCObject* ref) {
          if (ref == o) { fld = f2; return true; }
          return false;
        });
        if (fld) {
          tn = snprintf(tb, sizeof(tb), "[gc]   REF-BY: holder tt=%u o=%p marked=%u via %s\n",
                        (unsigned)h->tt, (void*)h, (unsigned)(h->marked & 3), fld);
          if (tn > 0) _write(2, tb, (unsigned)tn);
        }
      }
      Coroutine* cm = vm.co;
      for (uint32_t i2 = 0; cm && i2 < cm->stacksize; i2++)
        if (v_is_ptr(cm->stack[i2]) && v_ptr(cm->stack[i2]) == o) {
          tn = snprintf(tb, sizeof(tb), "[gc]   REF-BY: stack[%u]%s top=%u\n", i2,
                        (i2 >= cm->stack_top) ? " (ABOVE TOP)" : "", cm->stack_top);
          if (tn > 0) _write(2, tb, (unsigned)tn);
        }
      Coroutine* c1 = vm.co;
      if (c1 && c1->ci && c1->ci->proto && c1->pc >= c1->ci->proto->code) {
        const char* nm = c1->ci->proto->name ? c1->ci->proto->name->data : "?";
        tn = snprintf(tb, sizeof(tb), "[gc]   at fn=%s pc#%u top=%u\n", nm,
                      (uint32_t)(c1->pc - c1->ci->proto->code), c1->stack_top);
        if (tn > 0) _write(2, tb, (unsigned)tn);
      }
    }
  }
}
#endif

}  // namespace pyl

// gc_forensic.cpp — GC 法证/调试工具集（自 gc.cpp 下沉，2026-11-28 gc 专项轮）：
//   · gc_registry_abort / gc_registry_abort_forensic — 注册表分派失败 abort 路径
//   · report_still_referenced — 漏标反扫（gc.cpp sweep [实验 B] 与 abort 法证共用）
//   · gc_debug_validate — 堆引用完整性校验（apicheck 档每 minor 尾执法）
//   · gc_trace_mark_dead — mark_obj_gray 的尸体反扫 [实验 C]（trace 档专用）
// 全部 abort/调试冷路径，release 常态零执行；字段清单与 gc_trav_* 同口径维护
//（新增类型四处同步：gc_trav_* / 反扫枚举 / gc_debug_validate / gc_free_*）。

#include "../pyl.h"
#include "gc_internal.h"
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

// 法证（PYLUA_GC_POISON/GC 注册表越界触警时）：反扫持有者 + 帧链定位
// （abort 路径内执行，常态零开销；16:500 孤例定因工具）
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
  {  // [临时法证③档] 全协程栈反扫（挂起生成器经 T_COROUTINE 保守根被 traverse；
    // main_co 内嵌于 VM 不在链上，单独扫）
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
  {  // [临时法证③档] 帧链：定位槽位归属帧与指令位（定因后撤）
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
  {  // 根集数组/协程值字段反扫（2026-11-23 N=757 案扩）：对象图与栈槽均无持有者时，
     // 悬垂引用只能位于根集裸数组（open_upvals/compile_roots/small_int_strs/
     // strtab/finals/weak_pending；co_roots 2026-11-28 起是弱枚举，sweep_release
     // 同步摘除——悬挂即摘除缺口）或协程五值字段（gen_func/gen_args/resume_arg/
     // yield_value/pending_exc——gc_trav_coroutine 同口径）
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

//（翻转是增量 GC 的机制，STW 下徒增边角复杂度）；分代/增量列为 M5 优化项。
// 反扫字段枚举（report_still_referenced 与 gc_trace_mark_dead 的公共实身）：
// 对 h 的全部 GC 引用字段调 f(字段名, 目标)；f 返回 true 即短路（首个命中）。
// Value 字段先判 v_is_ptr；typed-ptr 字段直传（null 恒不等于非空 victim，无需判空）。
// 冷路径（abort/trace 专用）；清单为两原实现的并集——新增类型与 gc_trav_* 同步
// 维护（gc_debug_validate 另有带 why-文案的清单，见其函数体）
template <class F>
static bool forensic_each_ref(GCObject* h, F&& f) {
  switch (h->tt) {
    case T_LIST: { List* l = (List*)h; for (uint32_t i = 0; i < l->size; i++) if (v_is_ptr(l->items[i]) && f("items", v_ptr(l->items[i]))) return true; break; }
    case T_TUPLE: { Tuple* t = (Tuple*)h; for (uint32_t i = 0; i < t->len; i++) if (v_is_ptr(t->items[i]) && f("items", v_ptr(t->items[i]))) return true; break; }
    case T_DICT: { Dict* d = (Dict*)h; for (uint32_t i = 0; i < d->esize; i++) { if (d->entries[i].k == VAL_UNDEF) continue; if (v_is_ptr(d->entries[i].k) && f("entry.k", v_ptr(d->entries[i].k))) return true; if (v_is_ptr(d->entries[i].v) && f("entry.v", v_ptr(d->entries[i].v))) return true; } break; }
    case T_SET: if (f("items", (GCObject*)((Set*)h)->items)) return true; break;
    case T_INSTANCE: { Instance* in = (Instance*)h; if (f("type", (GCObject*)in->type)) return true; if (f("attrs", (GCObject*)in->attrs)) return true; if (v_is_ptr(in->payload) && f("payload", v_ptr(in->payload))) return true; break; }
    case T_MODULE: { Module* m = (Module*)h; if (f("globals", (GCObject*)m->globals)) return true; if (f("name", (GCObject*)m->name)) return true; break; }
    case T_TYPE: { Type* t = (Type*)h; if (f("dict", (GCObject*)t->dict)) return true; if (f("name", (GCObject*)t->name)) return true; if (t->meta && f("meta", (GCObject*)t->meta)) return true; if (t->qualname && f("qualname", (GCObject*)t->qualname)) return true; for (uint32_t i = 0; i < t->nmro; i++) if (f("mro", (GCObject*)t->mro[i])) return true; if (t->bases) for (uint32_t i = 0; i < t->nbases; i++) if (f("bases", (GCObject*)t->bases[i])) return true; break; }
    case T_FUNCTION: { Function* fn = (Function*)h; if (f("p", (GCObject*)fn->p)) return true; if (fn->defaults && f("defaults", (GCObject*)fn->defaults)) return true; if (fn->kw_defaults && f("kw_defaults", (GCObject*)fn->kw_defaults)) return true; if (fn->attrs && f("attrs", (GCObject*)fn->attrs)) return true; if (fn->slots && f("slots", (GCObject*)fn->slots)) return true; for (uint32_t i = 0; i < fn->nupvals; i++) if (f("upvals", (GCObject*)fn->upvals[i])) return true; break; }
    case T_PROTO: { Proto* p2 = (Proto*)h; if (f("name", (GCObject*)p2->name)) return true; if (f("source", (GCObject*)p2->source)) return true; if (f("module_name", (GCObject*)p2->module_name)) return true; if (p2->annot && f("annot", (GCObject*)p2->annot)) return true; if (p2->doc && f("doc", (GCObject*)p2->doc)) return true; if (p2->qualname && f("qualname", (GCObject*)p2->qualname)) return true; for (uint32_t i = 0; i < p2->nk; i++) if (v_is_ptr(p2->k[i]) && f("k", v_ptr(p2->k[i]))) return true; if (p2->ics) for (uint32_t i = 0; i < p2->ncode; i++) if (p2->ics[i].valid && v_is_ptr(p2->ics[i].val) && f("ic.val", v_ptr(p2->ics[i].val))) return true; for (uint32_t i = 0; i < p2->nprotos; i++) if (f("protos", (GCObject*)p2->protos[i])) return true; if (p2->param_names) for (uint32_t i = 0; i < p2->nparam_names; i++) if (f("param_names", (GCObject*)p2->param_names[i])) return true; if (p2->kwonly_names) for (uint32_t i = 0; i < p2->nkwonly; i++) if (f("kwonly_names", (GCObject*)p2->kwonly_names[i])) return true; break; }
    case T_BOUND: { Bound* b = (Bound*)h; if (v_is_ptr(b->self) && f("self", v_ptr(b->self))) return true; if (v_is_ptr(b->func) && f("func", v_ptr(b->func))) return true; break; }
    case T_WRAPPER: { Wrapper* w = (Wrapper*)h; if (v_is_ptr(w->a) && f("a", v_ptr(w->a))) return true; if (v_is_ptr(w->b) && f("b", v_ptr(w->b))) return true; break; }
    case T_UPVAL: { Upvalue* u = (Upvalue*)h; if (v_is_ptr(u->closed) && f("closed", v_ptr(u->closed))) return true; if (u->slot && v_is_ptr(*u->slot) && f("slot*", v_ptr(*u->slot))) return true; break; }
    case T_COROUTINE: { Coroutine* c = (Coroutine*)h; for (uint32_t i = 0; i < c->stack_top && i < c->stacksize; i++) if (v_is_ptr(c->stack[i]) && f("costack", v_ptr(c->stack[i]))) return true; break; }
    case T_ITER: { Iter* it = (Iter*)h; if (v_is_ptr(it->src) && f("src", v_ptr(it->src))) return true; break; }
    case T_NATITER: { NatIter* ni = (NatIter*)h; if (v_is_ptr(ni->fn) && f("fn", v_ptr(ni->fn))) return true; if (v_is_ptr(ni->sentinel) && f("sentinel", v_ptr(ni->sentinel))) return true; { Value* its = ni_its(ni); for (int32_t i = 0; i < ni->n; i++) if (v_is_ptr(its[i]) && f("its", v_ptr(its[i]))) return true; } break; }
    case T_DICTVIEW: if (f("d", (GCObject*)((DictView*)h)->d)) return true; break;
    case T_MAPPINGPROXY: if (f("d", (GCObject*)((MappingProxy*)h)->d)) return true; break;
    case T_MEMVIEW: { MemView* mv = (MemView*)h; if (v_is_ptr(mv->owner) && f("owner", v_ptr(mv->owner))) return true; break; }
    case T_FILE: { File* fl = (File*)h; if (fl->name && f("name", (GCObject*)fl->name)) return true; if (fl->mode_s && f("mode_s", (GCObject*)fl->mode_s)) return true; if (fl->enc && f("enc", (GCObject*)fl->enc)) return true; if (fl->errs && f("errs", (GCObject*)fl->errs)) return true; break; }
    case T_SUPER: { Super* sp = (Super*)h; if (f("cls", (GCObject*)sp->cls)) return true; if (v_is_ptr(sp->obj) && f("obj", v_ptr(sp->obj))) return true; if (v_is_ptr(sp->bind) && f("bind", v_ptr(sp->bind))) return true; break; }
    case T_REGEX: if (v_is_ptr(((Regex*)h)->pattern) && f("pattern", v_ptr(((Regex*)h)->pattern))) return true; break;
    case T_REMATCH: { ReMatch* rm = (ReMatch*)h; if (v_is_ptr(rm->subject) && f("subject", v_ptr(rm->subject))) return true; if (f("re", (GCObject*)rm->re)) return true; break; }
    case T_NATIVE: if (f("name", (GCObject*)((Native*)h)->name)) return true; break;
    default: break;
  }
  return false;
}

// [实验 B] 释放前反向扫描：谁还引用着待死对象？（直接指认漏标链条；字段枚举
// = forensic_each_ref 公共实身——两份反扫器同清单，LEAK-PATH 附 via 字段名）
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

// 压测调试：验证堆内引用完整性（对象字段指向的对象仍在对象链上）。
// 2026-11-23 执法强化：in_list 由 O(n) 线性扫改为地址有序数组+二分（GUARD 快照
// 同型，整校 O(n log n)），PYLUA_APICHECK 档每 minor GC 尾常驻（此前仅 trace 档）
// ——未挂根/悬垂引用的通用探测器常态化（CPython Py_DEBUG 断言文化对照）
void gc_debug_validate(VM& vm) {
  uint32_t n = 0;
  for (GCObject* o = vm.gc.objects; o; o = o->next) n++;
  if (!n) return;
  // 地址有序快照（局部暂存，alloc_fn 托管；链表本近有序→插入排序摊销 O(n)）
  const GCObject** snap = (const GCObject**)vm.alloc_fn(vm.alloc_ud, nullptr, 0,
                                                        (size_t)n * sizeof(void*));
  if (!snap) return;  // 调试档容忍：分配失败跳过本轮校验
  uint32_t si = 0;
  for (GCObject* o = vm.gc.objects; o; o = o->next) snap[si++] = o;
  for (uint32_t a = 1; a < n; a++) {
    const GCObject* k = snap[a];
    uint32_t b = a;
    while (b > 0 && snap[b - 1] > k) { snap[b] = snap[b - 1]; b--; }
    snap[b] = k;
  }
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
  for (GCObject* o = vm.gc.objects; o; o = o->next) {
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
                "size=%02x%02x%02x%02x tt=%02x marked=%02x%02x\n", (void*)pb,
                pb[0],pb[1],pb[2],pb[3],pb[4],pb[5],pb[6],pb[7],
                pb[8],pb[9],pb[10],pb[11],pb[12],pb[13],pb[14],pb[15]);
            if (tn4 > 0) _write(2, tb, (unsigned)tn4);
          } else {
            _write(2, "\n", 1);
          }
        }
      }
      // 索引表账目审计（2026-11-28 批次5A-A2）：占用槽 = elive、墓碑 = dead、非空槽 ≤ 半表
      //（不变式 elive+dead ≤ icap/2，见 object.cpp dict_after_delete）。探测环（dict_get/
      // dict_set/dict_del…的 while (d->index[j])）靠空槽终止——表满即死循环。尾部回收轮的
      // 插删交错压力探针曾把表填满（gdb 现场卡在 dict_get 探测环），此后由本审计常驻执法
      const char* why_idx = nullptr;
      if (!bad) {
        // 条目区两头不变式（pyl.h Dict 注）：[0,head) 全死；head ≤ esize；head<esize ⇒ 首末条目皆
        // 存活——set.pop 自 head 取、dict.popitem 自尾取的 O(1) 前提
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
  // 保活表（2026-11-25）：表里的每一项都必须还活在堆链上。某条回收路径漏标保活表时，被
  // 收走的对象会留在表里，下一次标记就是释放后使用——在这里拦下并指认
  for (uint32_t i = 0; i < vm.keep_n; i++) {
    if (in_list(vm.keep[i])) continue;
    char kb[160];
    int tn = snprintf(kb, sizeof(kb),
        "[gc] VALIDATE FAIL: keep[%u]=%p 已不在堆链上（保活表项悬挂：回收路径漏标？）\n",
        i, (void*)vm.keep[i]);
    if (tn > 0) _write(2, kb, (unsigned)tn);
    break;
  }
  vm.alloc_fn(vm.alloc_ud, (void*)snap, 0, 0);
}

#ifdef PYL_VM_TRACE
void gc_trace_mark_dead(VM& vm, GCObject* o) {
  {  // [实验 C] 捕获"指向 objects 链外"的引用（尸体/野指针）——写 marked 前拦截 + 全面反扫引用者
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

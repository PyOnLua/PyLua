// gc.cpp — 三色标记 + 分代 GC（技术方案 §4.3）。
// 白位协议（Lua 同型）：分配即 current-white；回收开始时翻转 current_white，
// 幸存对象在 sweep 末重置为 current-white → 下一轮自动成为 other-white（可回收候选）。
// sweep 释放 other-white（本轮未被标记的旧对象）。
// v1 策略：minor STW（幼年分代 + 写屏障记忆集），major STW 全量；
// 压测模式每次分配做完整回收。M5+ 预留 major 增量化。

#include "../pyl.h"
#include <io.h>

namespace pyl {
void gc_debug_validate(VM& vm);  // 压测调试：堆引用完整性检查
#ifdef PYL_VM_TRACE
uintptr_t pyl_dbg_dead_ptrs[512];  // [实验 D] 最近 free 的 T_DICT 尸体（环形）
unsigned pyl_dbg_dead_n = 0;
#endif
void re_free_prog(void* prog);   // regex.cpp：释放编译产物
}

namespace pyl {

// 白位直接用色值 0/1（GC_WHITE0/GC_WHITE1）——不得用位掩码（会与 GC_GRAY=2 撞色）
static uint8_t g_white(VM& vm) { return vm.gc.current_white & 1; }
static uint8_t g_other(VM& vm) { return (vm.gc.current_white ^ 1) & 1; }

static void gray_push(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  if (g.gray_n == g.gray_cap) {
    g.gray_cap = g.gray_cap ? g.gray_cap * 2 : 256;
    g.gray = (GCObject**)realloc(g.gray, g.gray_cap * sizeof(GCObject*));
  }
  g.gray[g.gray_n++] = o;
}

static void gc_mark_value(VM& vm, Value v);
static void traverse_obj(VM& vm, GCObject* o, bool minor_skip_old);

static void mark_obj_gray(VM& vm, GCObject* o) {
#ifdef PYL_VM_TRACE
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
      // 反扫：谁引用这具尸体？（全类型全字段 + 栈槽）
      for (GCObject* h = vm.gc.objects; h; h = h->next) {
        const char* fld = nullptr;
        Value vs[8]; int nv = 0;
        switch (h->tt) {
          case T_LIST: { List* l = (List*)h; for (uint32_t i2 = 0; i2 < l->size; i2++) if (v_is_ptr(l->items[i2]) && v_ptr(l->items[i2]) == o) { fld = "items"; break; } break; }
          case T_TUPLE: { Tuple* t2 = (Tuple*)h; for (uint32_t i2 = 0; i2 < t2->len; i2++) if (v_is_ptr(t2->items[i2]) && v_ptr(t2->items[i2]) == o) { fld = "items"; break; } break; }
          case T_DICT: { Dict* d2 = (Dict*)h; for (uint32_t i2 = 0; i2 < d2->esize; i2++) { if (d2->entries[i2].k == VAL_UNDEF) continue; if (v_is_ptr(d2->entries[i2].k) && v_ptr(d2->entries[i2].k) == o) { fld = "entry.k"; break; } if (v_is_ptr(d2->entries[i2].v) && v_ptr(d2->entries[i2].v) == o) { fld = "entry.v"; break; } } break; }
          case T_INSTANCE: { Instance* in2 = (Instance*)h; if (v_is_ptr(v_ptrv(in2->type)) && v_ptr(v_ptrv(in2->type)) == o) fld = "type"; else if (in2->attrs == (Dict*)o) fld = "attrs"; break; }
          case T_MODULE: { Module* m2 = (Module*)h; if (m2->globals == (Dict*)o) fld = "globals"; break; }
          case T_ITER: { Iter* it2 = (Iter*)h; if (v_is_ptr(it2->src) && v_ptr(it2->src) == o) fld = "src"; break; }
          case T_DICTVIEW: { DictView* dv = (DictView*)h; if (v_ptr(v_ptrv(dv->d)) == o) fld = "d"; break; }
          case T_PROTO: { Proto* p2 = (Proto*)h; for (uint32_t i2 = 0; i2 < p2->nk && !fld; i2++) if (v_is_ptr(p2->k[i2]) && v_ptr(p2->k[i2]) == o) fld = "k"; if (!fld && p2->ics) for (uint32_t i2 = 0; i2 < p2->ncode && !fld; i2++) if (p2->ics[i2].valid && v_is_ptr(p2->ics[i2].val) && v_ptr(p2->ics[i2].val) == o) fld = "ic.val"; if (!fld) for (uint32_t i2 = 0; i2 < p2->nprotos && !fld; i2++) if ((GCObject*)p2->protos[i2] == o) fld = "protos"; break; }
          case T_FUNCTION: { Function* f2 = (Function*)h; if ((GCObject*)f2->p == o) fld = "p"; else if (f2->defaults && (GCObject*)f2->defaults == o) fld = "defaults"; else if (f2->kw_defaults && (GCObject*)f2->kw_defaults == o) fld = "kw_defaults"; else for (uint32_t i2 = 0; i2 < f2->nupvals && !fld; i2++) if ((GCObject*)f2->upvals[i2] == o) fld = "upvals"; break; }
          case T_BOUND: { Bound* b2 = (Bound*)h; if (v_is_ptr(b2->self) && v_ptr(b2->self) == o) fld = "self"; else if (v_is_ptr(b2->func) && v_ptr(b2->func) == o) fld = "func"; break; }
          case T_WRAPPER: { Wrapper* w2 = (Wrapper*)h; if (v_is_ptr(w2->a) && v_ptr(w2->a) == o) fld = "a"; else if (v_is_ptr(w2->b) && v_ptr(w2->b) == o) fld = "b"; break; }
          case T_UPVAL: { Upvalue* u2 = (Upvalue*)h; if (v_is_ptr(u2->closed) && v_ptr(u2->closed) == o) fld = "closed"; else if (u2->slot && v_is_ptr(*u2->slot) && v_ptr(*u2->slot) == o) fld = "slot*"; break; }
          case T_COROUTINE: { Coroutine* c2 = (Coroutine*)h; for (uint32_t i2 = 0; i2 < c2->stack_top && i2 < c2->stacksize; i2++) if (v_is_ptr(c2->stack[i2]) && v_ptr(c2->stack[i2]) == o) { fld = "costack"; break; } break; }
          default: break;
        }
        (void)vs; (void)nv;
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
#endif
  if (vm.gc.in_minor && (o->marked & GC_OLD)) return;  // 分代 minor：OLD 子图不追（记忆集另行）
  uint8_t c = o->marked & 0x3;
  if (c == GC_GRAY || c == GC_BLACK) return;
  o->marked = (o->marked & ~0x3) | GC_GRAY;
  gray_push(vm, o);
}
static void gc_mark_value(VM& vm, Value v) {
  if (v_is_ptr(v)) mark_obj_gray(vm, v_ptr(v));
}

// 遍历对象子引用；minor 模式 skip_old：OLD 对象子代不追（记忆集路径另行处理）
static void traverse_obj(VM& vm, GCObject* o, bool minor_skip_old) {
  if (minor_skip_old && (o->marked & GC_OLD)) return;
  switch (o->tt) {
    case T_LIST: {
      List* l = (List*)o;
      for (uint32_t i = 0; i < l->size; i++) gc_mark_value(vm, l->items[i]);
      break;
    }
    case T_DICT: {
      Dict* d = (Dict*)o;
      for (uint32_t i = 0; i < d->esize; i++) {
        if (d->entries[i].k == VAL_UNDEF) continue;
        gc_mark_value(vm, d->entries[i].k);
        gc_mark_value(vm, d->entries[i].v);
      }
      break;
    }
    case T_TUPLE: {
      Tuple* t = (Tuple*)o;
      for (uint32_t i = 0; i < t->len; i++) gc_mark_value(vm, t->items[i]);
      break;
    }
    case T_PROTO: {
      Proto* p = (Proto*)o;
      if (p->name) gc_mark_value(vm, v_ptrv(p->name));
      if (p->source) gc_mark_value(vm, v_ptrv(p->source));
      if (p->module_name) gc_mark_value(vm, v_ptrv(p->module_name));
      for (uint32_t i = 0; i < p->nk; i++) gc_mark_value(vm, p->k[i]);
      for (uint32_t i = 0; i < p->nprotos; i++) gc_mark_value(vm, v_ptrv(p->protos[i]));
      for (uint32_t i = 0; i < p->nupvals; i++)
        if (p->upvals[i].name) gc_mark_value(vm, v_ptrv(p->upvals[i].name));
      for (uint32_t i = 0; i < p->nkwonly; i++)
        if (p->kwonly_names[i]) gc_mark_value(vm, v_ptrv(p->kwonly_names[i]));
      if (p->ics)  // 内联缓存槽的 val 是 GC 引用
        for (uint32_t i = 0; i < p->ncode; i++)
          if (p->ics[i].valid) gc_mark_value(vm, p->ics[i].val);
      break;
    }
    case T_FUNCTION: {
      Function* f = (Function*)o;
      gc_mark_value(vm, v_ptrv(f->p));
      for (uint32_t i = 0; i < f->nupvals; i++) gc_mark_value(vm, v_ptrv(f->upvals[i]));
      if (f->defaults) gc_mark_value(vm, v_ptrv(f->defaults));
      if (f->kw_defaults) gc_mark_value(vm, v_ptrv(f->kw_defaults));
      break;
    }
    case T_NATIVE: gc_mark_value(vm, v_ptrv(((Native*)o)->name)); break;
    case T_BOUND: {
      Bound* b = (Bound*)o; gc_mark_value(vm, b->self); gc_mark_value(vm, b->func); break;
    }
    case T_WRAPPER: {
      Wrapper* w = (Wrapper*)o; gc_mark_value(vm, w->a); gc_mark_value(vm, w->b); break;
    }
    case T_UPVAL: {
      Upvalue* u = (Upvalue*)o;
      gc_mark_value(vm, u->closed);
      if (u->slot) gc_mark_value(vm, *u->slot);  // open 值在栈上（栈同为根）
      break;
    }
    case T_TYPE: {
      Type* t = (Type*)o;
      gc_mark_value(vm, v_ptrv(t->name));
      if (t->dict) gc_mark_value(vm, v_ptrv(t->dict));
      for (uint32_t i = 0; i < t->nmro; i++) gc_mark_value(vm, v_ptrv(t->mro[i]));
      break;
    }
    case T_INSTANCE: {
      Instance* in = (Instance*)o;
      gc_mark_value(vm, v_ptrv(in->type));
      if (in->attrs) gc_mark_value(vm, v_ptrv(in->attrs));
      break;
    }
    case T_MODULE: {
      Module* m = (Module*)o;
      gc_mark_value(vm, v_ptrv(m->name));
      if (m->globals) gc_mark_value(vm, v_ptrv(m->globals));
      break;
    }
    case T_COROUTINE: {
      Coroutine* co = (Coroutine*)o;
      for (uint32_t i = 0; i < co->stack_top && i < co->stacksize; i++)
        gc_mark_value(vm, co->stack[i]);
      if (co->gen_func) gc_mark_value(vm, co->gen_func);
      if (co->gen_args) gc_mark_value(vm, v_ptrv(co->gen_args));
      gc_mark_value(vm, co->resume_arg);
      gc_mark_value(vm, co->yield_value);
      gc_mark_value(vm, co->pending_exc);
      break;
    }
    case T_ITER: gc_mark_value(vm, ((Iter*)o)->src); break;
    case T_SET: gc_mark_value(vm, v_ptrv(((Set*)o)->items)); break;
    case T_REGEX: gc_mark_value(vm, v_ptrv(((Regex*)o)->pattern)); break;
    case T_DICTVIEW: gc_mark_value(vm, v_ptrv(((DictView*)o)->d)); break;
    case T_REMATCH: {
      ReMatch* m = (ReMatch*)o;
      gc_mark_value(vm, v_ptrv(m->subject));
      gc_mark_value(vm, v_ptrv(m->re));
      break;
    }
    case T_SUPER: {
      Super* sp = (Super*)o;
      gc_mark_value(vm, v_ptrv(sp->cls));
      gc_mark_value(vm, sp->obj);
      break;
    }
    default: break;  // T_STR/T_BYTES/T_BYTEARRAY(裸缓冲)/T_INT64/T_BIGINT/T_RANGE/T_SLICE 无子引用
  }
}

// ---------------- 根枚举 ----------------
static void gc_mark_roots(VM& vm, bool minor) {
#ifdef PYL_VM_TRACE
  {
    char tb[160];
    int tn = snprintf(tb, sizeof(tb),
                      "[gc] roots: co=%p(main=%d) top=%u s0=%llx s1=%llx s2=%llx\n",
                      (void*)vm.co, (int)(vm.co == &vm.main_co), vm.main_co.stack_top,
                      vm.main_co.stack_top > 0 ? (unsigned long long)vm.main_co.stack[0] : 0ull,
                      vm.main_co.stack_top > 1 ? (unsigned long long)vm.main_co.stack[1] : 0ull,
                      vm.main_co.stack_top > 2 ? (unsigned long long)vm.main_co.stack[2] : 0ull);
    if (tn > 0) _write(2, tb, (unsigned)tn);
  }
#endif
  for (uint32_t i = 0; i < vm.main_co.stack_top && i < vm.main_co.stacksize; i++)
    gc_mark_value(vm, vm.main_co.stack[i]);
  if (minor) {
    // 分代 minor：执行链协程强制 traverse（OLD 协程栈上的幼年对象仍活）
    for (Coroutine* c = vm.co; c && c != &vm.main_co; c = c->prev)
      traverse_obj(vm, (GCObject*)c, false);
    // 其余协程（挂起生成器）同理：OLD 协程的幼年栈对象活
    for (GCObject* o = vm.gc.objects; o; o = o->next)
      if (o->tt == T_COROUTINE && !(o->marked & GC_OLD))
        mark_obj_gray(vm, o);
  } else {
    // major：全部协程对象保守作根（含挂起生成器；避免 C 栈裸引用的误回收）
    for (GCObject* o = vm.gc.objects; o; o = o->next)
      if (o->tt == T_COROUTINE) mark_obj_gray(vm, o);
  }
  if (vm.builtins) gc_mark_value(vm, v_ptrv(vm.builtins));
  if (vm.modules) gc_mark_value(vm, v_ptrv(vm.modules));
  for (int i = 0; i < PK_MAX; i++) {
    if (vm.prim_types[i]) gc_mark_value(vm, v_ptrv(vm.prim_types[i]));
    if (vm.method_tables[i]) gc_mark_value(vm, v_ptrv(vm.method_tables[i]));
  }
  for (int i = 0; i < EXC_KIND_COUNT; i++)
    if (vm.exc_types[i]) gc_mark_value(vm, v_ptrv(vm.exc_types[i]));
  for (Upvalue* u = vm.open_upvals; u; u = u->next_open) mark_obj_gray(vm, (GCObject*)u);
  for (uint32_t i = 0; i < vm.strtab_cap; i++)
    if (vm.strtab[i]) mark_obj_gray(vm, (GCObject*)vm.strtab[i]);
  gc_mark_value(vm, vm.err);
#ifdef PYL_VM_TRACE
  {
    char tb[200];
    int off = snprintf(tb, sizeof(tb), "[gc] frames(main top=%u):", vm.main_co.stack_top);
    for (CallInfo* c = vm.main_co.ci; c && c != &vm.main_co.base_ci && off < 180; c = c->prev)
      off += snprintf(tb + off, sizeof(tb) - (size_t)off, " p=%p", (void*)c->proto);
    snprintf(tb + off, sizeof(tb) - (size_t)off, "\n");
    _write(2, tb, (unsigned)strlen(tb));
  }
#endif
}

static void propagate_all(VM& vm, bool minor) {
  GC& g = vm.gc;
  while (g.gray_n > 0) {
    GCObject* o = g.gray[--g.gray_n];
    o->marked = (o->marked & ~0x3) | GC_BLACK;
    traverse_obj(vm, o, minor);
  }
}

// ---------------- 回收 ----------------
// v1 策略（技术方案 §4.3 允许）：STW 全量三色 Mark-Sweep，无白位翻转协议
//（翻转是增量 GC 的机制，STW 下徒增边角复杂度）；分代/增量列为 M5 优化项。
// [实验 B] 释放前反向扫描：谁还引用着待死对象？（直接指认漏标链条）
static void report_still_referenced(VM& vm, GCObject* victim) {
  auto refs_value = [&](Value v) -> bool {
    return v_is_ptr(v) && v_ptr(v) == victim;
  };
  for (GCObject* o = vm.gc.objects; o; o = o->next) {
    if (o == victim) continue;
    bool hit = false;
    switch (o->tt) {
      case T_LIST: {
        List* l = (List*)o;
        for (uint32_t i = 0; i < l->size && !hit; i++) hit = refs_value(l->items[i]);
        break;
      }
      case T_DICT: {
        Dict* d = (Dict*)o;
        for (uint32_t i = 0; i < d->esize && !hit; i++) {
          if (d->entries[i].k == VAL_UNDEF) continue;
          hit = refs_value(d->entries[i].k) || refs_value(d->entries[i].v);
        }
        break;
      }
      case T_TUPLE: {
        Tuple* t = (Tuple*)o;
        for (uint32_t i = 0; i < t->len && !hit; i++) hit = refs_value(t->items[i]);
        break;
      }
      case T_INSTANCE: hit = refs_value(v_ptrv(((Instance*)o)->type)); break;
      case T_TYPE: {
        Type* t = (Type*)o;
        for (uint32_t i = 0; i < t->nmro && !hit; i++) hit = refs_value(v_ptrv(t->mro[i]));
        break;
      }
      case T_FUNCTION: {
        Function* f = (Function*)o;
        hit = refs_value(v_ptrv(f->p));
        break;
      }
      case T_BOUND: {
        Bound* b = (Bound*)o;
        hit = refs_value(b->self) || refs_value(b->func);
        break;
      }
      case T_UPVAL: {
        Upvalue* u = (Upvalue*)o;
        hit = refs_value(u->closed) || (u->slot && refs_value(*u->slot));
        break;
      }
      default: break;
    }
    if (hit && (o->marked & 3) != GC_WHITE0) {  // 活 holder（黑/灰）引用白 victim = 真漏标；死→死级联不报
      char tb[128];
      int tn = snprintf(tb, sizeof(tb),
                        "[gc] LEAK-PATH: victim(tt=%u,o=%p) referenced by live tt=%u o=%p marked=%u\n",
                        (unsigned)victim->tt, (void*)victim, (unsigned)o->tt, (void*)o,
                        (unsigned)(o->marked & 3));
      if (tn > 0) _write(2, tb, (unsigned)tn);
    }
  }
}

static void sweep_full(VM& vm, bool minor) {
  GC& g = vm.gc;
  GCObject** link = &g.objects;
  g.total_bytes = 0;
  while (*link) {
    GCObject* o = *link;
    bool is_old = (o->marked & GC_OLD) != 0;
    bool dead = (o->marked & 0x3) == GC_WHITE0;  // 仅纯白判死
    if (minor && is_old) dead = false;           // 分代：OLD 只交 major
    if (dead) {
#ifdef PYL_VM_TRACE
      {  // [实验 C] 死对象 × VM 栈反扫：实锤漏标并指认栈槽位（含 top 之上）
        Coroutine* co = vm.co;
        for (uint32_t i = 0; i < co->stacksize; i++) {
          if (i >= co->stack_top && !v_is_ptr(co->stack[i])) continue;
          if (co->stack[i] == v_ptrv(o)) {
            char tb[200];
            int tn = snprintf(tb, sizeof(tb),
                "[gc] LEAK-STACK: victim tt=%u o=%p still in stack[%u]%s top=%u\n",
                (unsigned)o->tt, (void*)o, i,
                (i >= co->stack_top) ? " (ABOVE TOP!)" : "", co->stack_top);
            if (tn > 0) _write(2, tb, (unsigned)tn);
            CallInfo* lci = co->ci;
            if (lci && lci->proto)
              tn = snprintf(tb, sizeof(tb),
                  "[gc]   cur frame: p=%p maxstack=%u frame_top=%u slot_rel_base=%d\n",
                  (void*)lci->proto, (unsigned)lci->proto->maxstack, lci->frame_top,
                  (int)(lci->base ? (long)(co->stack + i - lci->base) : -999));
            else
              tn = snprintf(tb, sizeof(tb),
                  "[gc]   cur frame: base_ci? frame_top=%u slot_abs=%u\n",
                  lci ? lci->frame_top : 0u, i);
            if (tn > 0) _write(2, tb, (unsigned)tn);
          }
        }
      }
      report_still_referenced(vm, o);  // [实验 C] 全类型反扫：活容器引用判死对象 = 漏标实锤
      {
        const char* nm = "?";
        if (o->tt == T_TYPE && ((Type*)o)->name) nm = ((Type*)o)->name->data;
        if (o->tt == T_FUNCTION && ((Function*)o)->p && ((Function*)o)->p->name)
          nm = ((Function*)o)->p->name->data;
        char tb[96];
        int tn = snprintf(tb, sizeof(tb), "[gc#%u] FREE tt=%u o=%p name=%s\n",
                          vm.gc.minor_count + 1, (unsigned)o->tt, (void*)o, nm);
        if (tn > 0) _write(2, tb, (unsigned)tn);
      }
#endif
      if (o->tt == T_STR && (o->marked & GC_INTERNED)) strtab_remove(vm, (Str*)o);
      if (o->tt == T_UPVAL) {
        // 开放 upvalue 链摘除（防 find_open_upval 走到悬空节点造成错误共享）
        Upvalue** ul = &vm.open_upvals;
        while (*ul) {
          if (*ul == (Upvalue*)o) {
            *ul = (*ul)->next_open;
            break;
          }
          ul = &(*ul)->next_open;
        }
      }
      *link = o->next;
#ifdef PYL_VM_TRACE
      if (o->tt == T_DICT) {  // [实验 D] 指令级哨兵：记录 T_DICT 尸体，vm 每指令查栈引用
        extern uintptr_t pyl_dbg_dead_ptrs[512];
        extern unsigned pyl_dbg_dead_n;
        pyl_dbg_dead_ptrs[pyl_dbg_dead_n % 512] = (uintptr_t)o;
        pyl_dbg_dead_n++;
      }
#endif
      gc_free_payload(vm, o);
      vm.alloc_fn(vm.alloc_ud, o, o->size, 0);
    } else {
      if (minor && !is_old) {
        o->marked |= GC_OLD;             // 幼年幸存 → 晋升
        o->marked &= (uint8_t)~0x3u;     // 色位复位白（full 轮自行重标）
      }
      g.total_bytes += o->size;
      link = &o->next;
    }
  }
}

void gc_full(VM& vm) {
  GC& g = vm.gc;
  if (g.freeze) return;
#ifdef PYL_VM_TRACE
  {
    char tb[64];
    int tn = snprintf(tb, sizeof(tb), "[gc#%u] full begin\n", g.minor_count + 1);
    if (tn > 0) _write(2, tb, (unsigned)tn);
  }
#endif
  // 1) 全对象清白
  for (GCObject* o = g.objects; o; o = o->next) o->marked &= (uint8_t)~0x3u;
#ifdef PYL_VM_TRACE
  for (GCObject* o = g.objects; o; o = o->next) {
    if ((o->marked & 0x3) != GC_WHITE0) {
      char tb[80];
      int tn = snprintf(tb, sizeof(tb), "[gc] PRECLEAR FAIL tt=%u o=%p c=%u\n",
                        (unsigned)o->tt, (void*)o, (unsigned)(o->marked & 0x3));
      if (tn > 0) _write(2, tb, (unsigned)tn);
    }
  }
#endif
  // 2) 根标记 + 传播（灰→黑）
  g.gray_n = 0;
  gc_mark_roots(vm, false);
  propagate_all(vm, false);
  // 3) 清扫
  sweep_full(vm, false);
#ifdef PYL_VM_TRACE
  gc_debug_validate(vm);
#endif
  g.young_bytes = 0;
  g.minor_count++;
  g.live_bytes_last_major = g.total_bytes;
}

// 分代 minor：只回收幼年代。OLD 子图经记忆集（写屏障登记的 OLD→幼年边）保持存活。
void gc_minor(VM& vm) {
  GC& g = vm.gc;
  if (g.freeze) return;
  g.in_minor = 1;
  // 1) 清白（&3 全 0；OLD 判定靠 GC_OLD 位，不受影响）
  for (GCObject* o = g.objects; o; o = o->next) o->marked &= (uint8_t)~0x3u;
  // 2) 幼年根标记 + 记忆集（OLD 容器的幼年子代）
  g.gray_n = 0;
  gc_mark_roots(vm, true);
  for (uint32_t i = 0; i < g.rem_n; i++)
    traverse_obj(vm, g.remembered[i], false);
  propagate_all(vm, true);
  // 3) 清扫幼年代（幸存晋升 OLD）
  sweep_full(vm, true);
  g.in_minor = 0;
#ifdef PYL_VM_TRACE
  gc_debug_validate(vm);
#endif
  g.rem_n = 0;
  for (GCObject* o = g.objects; o; o = o->next) o->marked &= (uint8_t)~GC_REMEMBERED;
  g.young_bytes = 0;
  g.minor_count++;
}

void gc_check(VM& vm) {
  GC& g = vm.gc;
  if (g.freeze) return;
  if (g.stress) {
    gc_full(vm);  // 压测：安全点做完整回收
    return;
  }
  size_t young_threshold = g.total_bytes / 4;
  if (young_threshold < 256 * 1024) young_threshold = 256 * 1024;
  if (g.young_bytes > young_threshold) {
    gc_minor(vm);
    // major 触发：存活量翻倍或 minor 累计达阈值
    if (g.total_bytes > g.live_bytes_last_major * 2 ||
        (g.minor_count >= 16 && g.total_bytes > 1024 * 1024)) {
      gc_full(vm);
    }
  }
}

void gc_barrier(VM& vm, GCObject* holder, Value v) {
  if (!v_is_ptr(v)) return;
  GC& g = vm.gc;
  GCObject* child = v_ptr(v);
  if ((holder->marked & GC_OLD) && !(child->marked & GC_OLD)) {
    if (!(holder->marked & GC_REMEMBERED)) {
      holder->marked |= GC_REMEMBERED;
      if (g.rem_n == g.rem_cap) {
        g.rem_cap = g.rem_cap ? g.rem_cap * 2 : 64;
        g.remembered = (GCObject**)realloc(g.remembered, g.rem_cap * sizeof(GCObject*));
      }
      g.remembered[g.rem_n++] = holder;
    }
  }
}

// 压测调 试：验证堆内引用完整性（对象字段指向的对象仍在对象链上）
void gc_debug_validate(VM& vm) {
  auto in_list = [&](GCObject* o) {
    for (GCObject* x = vm.gc.objects; x; x = x->next)
      if (x == o) return true;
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
    } else if (o->tt == T_DICT) {
      Dict* d = (Dict*)o;
      for (uint32_t i = 0; i < d->esize && !bad; i++) {
        if (d->entries[i].k == VAL_UNDEF) continue;
        if (v_is_ptr(d->entries[i].k)) bad = !in_list(v_ptr(d->entries[i].k));
        if (!bad && v_is_ptr(d->entries[i].v)) bad = !in_list(v_ptr(d->entries[i].v));
      }
      why = "dict entry dangling";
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
      return;
    }
  }
}

// ---------------- 分配 ----------------
void* gc_alloc(VM& vm, TypeTag tt, size_t size) {
  // 注意：stress 回收不在此处触发——gc_alloc 处于"对象构造中"的不一致窗口，
  // 回收一律经 gc_check() 在指令安全点执行（Lua luaC_checkGC 同型）。
  GC& g = vm.gc;
  GCObject* o = (GCObject*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, size);
  if (!o) { fprintf(stderr, "pylua: out of memory\n"); abort(); }
#ifdef PYL_VM_TRACE
  {  // [实验 D] 地址复用：新对象落在哨兵集合的尸体地址上 → 摘除（防误报）
    extern uintptr_t pyl_dbg_dead_ptrs[512];
    extern unsigned pyl_dbg_dead_n;
    for (unsigned di = 0; di < 512 && pyl_dbg_dead_n; di++)
      if (pyl_dbg_dead_ptrs[di] == (uintptr_t)o) pyl_dbg_dead_ptrs[di] = 0;
  }
#endif
  uintptr_t a = (uintptr_t)o;
  if (a >= (1ull << 48)) {  // LA57 防线（技术方案 §14）
    fprintf(stderr, "pylua: allocator returned >48-bit address, NaN-Boxing invariant broken\n");
    abort();
  }
  o->next = g.objects;
  g.objects = o;
  o->size = (uint32_t)size;
  o->tt = (uint8_t)tt;
  o->marked = g_white(vm);
  g.total_bytes += size;
  g.young_bytes += size;
  return o;
}

void gc_free_all(VM& vm) {
  GCObject* o = vm.gc.objects;
  while (o) {
    GCObject* n = o->next;
    gc_free_payload(vm, o);
    vm.alloc_fn(vm.alloc_ud, o, o->size, 0);
    o = n;
  }
  vm.gc.objects = nullptr;
}

void gc_free_payload(VM& vm, GCObject* o) {
  auto free1 = [&](void* p) { if (p) vm.alloc_fn(vm.alloc_ud, p, 0, 0); };
  switch (o->tt) {
    case T_LIST: free1(((List*)o)->items); break;
    case T_DICT: {
      Dict* d = (Dict*)o; free1(d->entries); free1(d->index); break;
    }
    case T_PROTO: {
      Proto* p = (Proto*)o;
      free1(p->code); free1(p->lines); free1(p->cols); free1(p->k); free1(p->protos);
      free1(p->upvals); free1(p->param_names); free1(p->kwonly_names); free1(p->tryb); free1(p->ics);
      break;
    }
    case T_FUNCTION: break;  // upvals 数组内联于对象尾部，不单独释放
    case T_TYPE: break;      // mro 数组内联于对象尾部，不单独释放
    case T_COROUTINE: {
      Coroutine* co = (Coroutine*)o;
      // 先关闭指向本协程栈的所有 open upvalue：栈即将释放，若闭包仍存活
      // （Upvalue 对象被引用），其 slot 会变成悬挂指针——后续 GC 遍历即 UAF
      if (co->stack) {
        Value* lo = co->stack;
        Value* hi = co->stack + co->stacksize;
        Upvalue** link = &vm.open_upvals;
        while (*link) {
          Upvalue* u = *link;
          if (u->slot && u->slot >= lo && u->slot < hi) {
            u->closed = *u->slot;
            u->slot = &u->closed;
            *link = u->next_open;
          } else {
            link = &u->next_open;
          }
        }
      }
      free1(co->stack);
      free1(co->gen_args);
      CallInfo* ci = co->base_ci.next;
      while (ci) { CallInfo* n = ci->next; ci->next = vm.free_cis; vm.free_cis = ci; ci = n; }
      break;
    }
    case T_FILE:
      // 文件对象回收兜底：未显式 close 则关闭（防句柄泄漏）
      if (((File*)o)->fp && !((File*)o)->closed) {
        fclose(((File*)o)->fp);
        ((File*)o)->fp = nullptr;
      }
      break;
    case T_REGEX:
      re_free_prog(((Regex*)o)->prog);  // C++ 编译产物（regex.cpp 导出，类型不外泄）
      break;
    case T_BYTEARRAY:  // 可变字节缓冲（v0.10；Bytes 为内联柔性数组无需释放）
      free1(((ByteArray*)o)->data);
      break;
    case T_CHANNEL:  // threads（v0.10）：句柄式——实体在 native 注册表，减引用
      pyl_channel_unref(((Channel*)o)->cid);
      break;
    case T_THREAD:
      pyl_thread_unref(((ThreadH*)o)->tid);
      break;
    default: break;
  }
}

}  // namespace pyl

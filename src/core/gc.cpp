// gc.cpp — 三色标记 + 分代 GC（技术方案 §4.3）。
// 白位协议（Lua 同型）：分配即 current-white；回收开始时翻转 current_white，
// 幸存对象在 sweep 末重置为 current-white → 下一轮自动成为 other-white（可回收候选）。
// sweep 释放 other-white（本轮未被标记的旧对象）。
// v1 策略：minor STW（幼年分代 + 写屏障记忆集），major STW 全量；
// 压测模式每次分配做完整回收。M5+ 预留 major 增量化。
// v0.12 P1-P4（对标 Lua 5.4）：AGE 龄化两轮晋升 + minor 分区清扫（幼年=链头段，
// 幸存分区重链）+ co_roots 协程弱枚举（2026-11-28 回收轮：可达才重扫，仿 Lua
// grayagain；运行链 vm.co/prev 显式根）+ 步进参数化
// （minor_frac_pct/stepmul_pct，gc.set_threshold）+ __del__ 终结（无复活语义）。

#include "../pyl.h"
#ifdef _WIN32
#include <io.h>           // _write（调试输出）
#else
#include <unistd.h>
#define _write write      // POSIX：原先无条件包含 <io.h>，g++ 下编不过（2026-11-26 实测）
#endif
#include <algorithm>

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

// GC 内部数组扩容（2026-11-25 重做；P2-1 的"失败打印+abort"退役）：全部走 vm.alloc_fn
//（自定义分配器覆盖全部 VM 内存、故障注入可达）。mid-GC **不抛**的原设计保留（抛错
// 穿越半态标记链），改为逐数组降级——各数组的失败处置见其调用点注释：
//   gray               → 灰栈溢出：gray_overflow；propagate 排空后扫堆补标残留
//   remembered/2       → rem_overflow：下一次 minor 改做全量标记
//   finals/weak_pending → 不入队，对象保活，下一轮重试
//   co_roots           → 不在 GC 周期内：pyl_realloc_checked 直接抛预置 MemoryError 单例
// arr_flags 位定义（占 GC 结构体对齐填充）
enum : uint8_t { GC_F_GRAY_OVERFLOW = 1, GC_F_REM_OVERFLOW = 2 };

// 灰栈扩容（冷路径，不内联——gray_push 保持精简）。失败置溢出标志、旧块与容量不变
__attribute__((noinline)) static bool gray_grow(VM& vm) {
  GC& g = vm.gc;
  uint32_t ncap = g.gray_cap ? g.gray_cap * 2 : 256;
  GCObject** q = (GCObject**)vm.alloc_fn(vm.alloc_ud, g.gray,
      (size_t)g.gray_cap * sizeof(GCObject*), (size_t)ncap * sizeof(GCObject*));
  if (!q) {
    g.arr_flags |= GC_F_GRAY_OVERFLOW;
    return false;
  }
  g.gray = q;
  g.gray_cap = ncap;
  return true;
}

// 入栈。false=溢出未入栈：对象已被置灰（mark_obj_gray 先染色后入栈），是"灰色但不在
// 栈上"的残留，由 propagate_all 排空后的扫堆补标
static bool gray_push(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  if (g.gray_n == g.gray_cap && !gray_grow(vm)) return false;
  g.gray[g.gray_n++] = o;
  return true;
}

// 周期开始前的灰栈最小容量保证（首配 256 项；之后只增不减）：拿不到则本次回收整体
// 跳过——必须排在翻白 / in_minor / 记忆集消费之前，届时什么都还没动
static bool gc_gray_ready(VM& vm) {
  if (vm.gc.gray_cap > 0) return true;  // 首配之后只增不减
  if (gray_grow(vm)) return true;
  vm.gc.arr_flags &= (uint8_t)~GC_F_GRAY_OVERFLOW;  // 周期未启动：不留溢出标志
  return false;
}

static void gc_mark_value(VM& vm, Value v);
static void traverse_obj(VM& vm, GCObject* o, bool minor_skip_old);
static void gc_guard_snapshot(VM& vm);      // v0.11 护栏（定义近 free_payload，前置供 sweep 用）
static void gc_pf_free(VM& vm, void* p, GCObject* owner);
static void gc_ensure_registry();           // v0.11 ③档注册表惰性初始化（定义近文件尾）
static void report_still_referenced(VM& vm, GCObject* victim);  // 法证反扫（定义近 sweep）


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
          case T_INSTANCE: { Instance* in2 = (Instance*)h; if (v_is_ptr(v_ptrv(in2->type)) && v_ptr(v_ptrv(in2->type)) == o) fld = "type"; else if (in2->attrs == (Dict*)o) fld = "attrs"; else if (v_is_ptr(in2->payload) && v_ptr(in2->payload) == o) fld = "payload"; break; }
          case T_MODULE: { Module* m2 = (Module*)h; if (m2->globals == (Dict*)o) fld = "globals"; break; }
          case T_ITER: { Iter* it2 = (Iter*)h; if (v_is_ptr(it2->src) && v_ptr(it2->src) == o) fld = "src"; break; }
          case T_NATITER: { NatIter* ni2 = (NatIter*)h; if (v_is_ptr(ni2->fn) && v_ptr(ni2->fn) == o) fld = "fn"; else if (v_is_ptr(ni2->sentinel) && v_ptr(ni2->sentinel) == o) fld = "sentinel"; else { Value* its2 = ni_its(ni2); for (int32_t i2 = 0; i2 < ni2->n; i2++) if (v_is_ptr(its2[i2]) && v_ptr(its2[i2]) == o) { fld = "its"; break; } } break; }
          case T_DICTVIEW: { DictView* dv = (DictView*)h; if (v_ptr(v_ptrv(dv->d)) == o) fld = "d"; break; }
          case T_MAPPINGPROXY: { MappingProxy* mp = (MappingProxy*)h; if (v_ptr(v_ptrv(mp->d)) == o) fld = "d"; break; }
      case T_MEMVIEW: { MemView* mv = (MemView*)h; if (v_is_ptr(mv->owner) && v_ptr(mv->owner) == o) fld = "owner"; break; }
          case T_PROTO: { Proto* p2 = (Proto*)h; if ((GCObject*)p2->name == o) fld = "name"; else if ((GCObject*)p2->source == o) fld = "source"; else if ((GCObject*)p2->module_name == o) fld = "module_name"; else if ((GCObject*)p2->doc == o) fld = "doc"; else if ((GCObject*)p2->qualname == o) fld = "qualname"; else if ((GCObject*)p2->annot == o) fld = "annot"; for (uint32_t i2 = 0; i2 < p2->nk && !fld; i2++) if (v_is_ptr(p2->k[i2]) && v_ptr(p2->k[i2]) == o) fld = "k"; if (!fld && p2->ics) for (uint32_t i2 = 0; i2 < p2->ncode && !fld; i2++) if (p2->ics[i2].valid && v_is_ptr(p2->ics[i2].val) && v_ptr(p2->ics[i2].val) == o) fld = "ic.val"; if (!fld) for (uint32_t i2 = 0; i2 < p2->nprotos && !fld; i2++) if ((GCObject*)p2->protos[i2] == o) fld = "protos"; break; }
          case T_FUNCTION: { Function* f2 = (Function*)h; if ((GCObject*)f2->p == o) fld = "p"; else if (f2->defaults && (GCObject*)f2->defaults == o) fld = "defaults"; else if (f2->kw_defaults && (GCObject*)f2->kw_defaults == o) fld = "kw_defaults"; else if (f2->attrs && (GCObject*)f2->attrs == o) fld = "attrs"; else if (f2->slots && (GCObject*)f2->slots == o) fld = "slots"; else for (uint32_t i2 = 0; i2 < f2->nupvals && !fld; i2++) if ((GCObject*)f2->upvals[i2] == o) fld = "upvals"; break; }
          case T_TYPE: { Type* t3 = (Type*)h; if ((GCObject*)t3->dict == o) fld = "dict"; else if ((GCObject*)t3->name == o) fld = "name"; else if (t3->meta == (Type*)o) fld = "meta"; else if ((GCObject*)t3->qualname == o) fld = "qualname"; else { for (uint32_t i2 = 0; i2 < t3->nmro && !fld; i2++) if ((GCObject*)t3->mro[i2] == o) fld = "mro"; for (uint32_t i2 = 0; t3->bases && i2 < t3->nbases && !fld; i2++) if ((GCObject*)t3->bases[i2] == o) fld = "bases"; } break; }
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
  if (vm.gc.in_minor && gc_is_old(o)) return;  // 分代 minor：OLD/TOUCHED 子图不追（记忆集另行）
  uint16_t c = o->marked & 0x3;
  if (c == GC_GRAY || c == GC_BLACK) return;
  o->marked = (o->marked & ~(uint16_t)0x3u) | GC_GRAY;
  gray_push(vm, o);
}
static void gc_mark_value(VM& vm, Value v) {
  if (v_is_ptr(v)) mark_obj_gray(vm, v_ptr(v));
}

// ---------------- TypeTag 注册表（v0.11 ③档）----------------
// traverse/free_payload 按类型注册表分派：每个 TypeTag 必须显式注册（标量/无资源
// 类型注册共享 no-op——"无子引用/无裸资源"从 switch 隐式 default 变显式声明）；
// 分派点遇未注册 tag 或 tt 越界（腐坏防线）即 abort 指认——新增类型漏注册从
// free 侧 default:break 静默吞漏（漏资源释放/漏标）变即时红灯。表为进程级：
// 函数指针无状态，多 universe（threads 每线程一 VM）共享安全；gc_alloc 入口
// 惰性初始化（magic static，C++11 线程安全）。gc_register_type 公开——宿主/
// 属主 TU 后续可自注册（须先于该类型首次分配）。
static GcTraverseFn g_gc_trav[T_COUNT];
static GcFreeFn     g_gc_free[T_COUNT];
static const char*  g_gc_names[T_COUNT];

[[noreturn]] static void gc_registry_abort(const char* kind, uint8_t tt, const char* why) {
  const char* nm = (tt < T_COUNT && g_gc_names[tt]) ? g_gc_names[tt] : "?";
  fprintf(stderr, "pylua: GC %s dispatch failed: tt=%u name=%s (%s) — aborting\n",
          kind, (unsigned)tt, nm, why);
  abort();
}

// 法证（PYLUA_GC_POISON/GC 注册表越界触警时）：反扫持有者 + 帧链定位
// （abort 路径内执行，常态零开销；16:500 孤例定因工具）
[[noreturn]] static void gc_registry_abort_forensic(VM& vm, GCObject* o, const char* kind,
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

void gc_register_type(TypeTag tt, const char* name, GcTraverseFn trav, GcFreeFn fre) {
  if ((unsigned)tt >= (unsigned)T_COUNT) {
    fprintf(stderr, "pylua: gc_register_type tag %d out of range — aborting\n", (int)tt);
    abort();
  }
  g_gc_trav[tt] = trav;
  g_gc_free[tt] = fre;
  g_gc_names[tt] = name;
}

int gc_registry_missing(char* buf, int cap) {
  gc_ensure_registry();
  int n = 0, off = 0;
  for (int t = 0; t < (int)T_COUNT; t++)
    if (!g_gc_trav[t] || !g_gc_free[t]) {
      n++;
      if (buf && off < cap - 1)
        off += snprintf(buf + off, (size_t)(cap - off), "%s%d", n > 1 ? " " : "", t);
    }
  return n;
}

// ---- traverse 小函数（自 switch case 体逐字抽取；③档集中式裁定：留在 gc.cpp）----
static void gc_trav_none(VM&, GCObject*) {}
static void gc_trav_list(VM& vm, GCObject* o) {
  List* l = (List*)o;
  for (uint32_t i = 0; i < l->size; i++) gc_mark_value(vm, l->items[i]);
}
static void gc_trav_dict(VM& vm, GCObject* o) {
  Dict* d = (Dict*)o;
  for (uint32_t i = 0; i < d->esize; i++) {
    if (d->entries[i].k == VAL_UNDEF) continue;
    gc_mark_value(vm, d->entries[i].k);
    gc_mark_value(vm, d->entries[i].v);
  }
}
static void gc_trav_tuple(VM& vm, GCObject* o) {
  Tuple* t = (Tuple*)o;
  for (uint32_t i = 0; i < t->len; i++) gc_mark_value(vm, t->items[i]);
}
static void gc_trav_proto(VM& vm, GCObject* o) {
  Proto* p = (Proto*)o;
  if (p->annot) gc_mark_value(vm, v_ptrv(p->annot));  // v0.12 注解串
  if (p->name) gc_mark_value(vm, v_ptrv(p->name));
  if (p->source) gc_mark_value(vm, v_ptrv(p->source));
  if (p->module_name) gc_mark_value(vm, v_ptrv(p->module_name));
  if (p->doc) gc_mark_value(vm, v_ptrv(p->doc));
  if (p->qualname) gc_mark_value(vm, v_ptrv(p->qualname));
  // 五个数组判空（2026-11-26，审核报告致命 18）：分配失败留下的"计数非零、指针为空"的
  // 半建 Proto 不得在遍历时取下标——与 gc_trav_function 同型；构造点已改成成对写入，这是兜底
  if (p->k)
    for (uint32_t i = 0; i < p->nk; i++) gc_mark_value(vm, p->k[i]);
  if (p->protos)
    for (uint32_t i = 0; i < p->nprotos; i++)
      if (p->protos[i]) gc_mark_value(vm, v_ptrv(p->protos[i]));  // 槽可为空：v_ptrv(nullptr) 会解引用
  if (p->upvals)
    for (uint32_t i = 0; i < p->nupvals; i++)
      if (p->upvals[i].name) gc_mark_value(vm, v_ptrv(p->upvals[i].name));
  // param_names（2026-11-22 批2 法证补）：bind_args 的 kw 匹配读此裸 Str** 数组
  //（vm.cpp "unexpected keyword argument" 路径）——strtab 撤根前靠驻留恒活隐形，
  // 撤根后不挂根即被扫（suite 243/247/254/280/286-288 族 kw 全线崩）
  if (p->param_names)
    for (uint32_t i = 0; i < p->nparam_names; i++)
      if (p->param_names[i]) gc_mark_value(vm, v_ptrv(p->param_names[i]));
  if (p->kwonly_names)
    for (uint32_t i = 0; i < p->nkwonly; i++)
      if (p->kwonly_names[i]) gc_mark_value(vm, v_ptrv(p->kwonly_names[i]));
  if (p->ics)  // 内联缓存槽的 val 是 GC 引用
    for (uint32_t i = 0; i < p->ncode; i++)
      if (p->ics[i].valid) gc_mark_value(vm, p->ics[i].val);
}
static void gc_trav_function(VM& vm, GCObject* o) {
  Function* f = (Function*)o;
  // 判空化（2026-11-23 NTH 收口轮）：v_ptrv(nullptr) 带 0x7FFC 标签=mark 解引用
  // null——半建对象（gc_alloc 不清零+字段后置赋值窗）被回收扫到时曾 AV（N=775
  // mark_obj_gray 实证，emergency 回收时期）；与构造点先清字段双层防御
  if (f->p) gc_mark_value(vm, v_ptrv(f->p));
  for (uint32_t i = 0; i < f->nupvals; i++)
    if (f->upvals[i]) gc_mark_value(vm, v_ptrv(f->upvals[i]));
  if (f->defaults) gc_mark_value(vm, v_ptrv(f->defaults));
  if (f->kw_defaults) gc_mark_value(vm, v_ptrv(f->kw_defaults));
  if (f->attrs) gc_mark_value(vm, v_ptrv(f->attrs));
  if (f->slots) gc_mark_value(vm, v_ptrv(f->slots));
}
static void gc_trav_native(VM& vm, GCObject* o) {
  if (((Native*)o)->name) gc_mark_value(vm, v_ptrv(((Native*)o)->name));  // 判空化（2026-11-23，半建窗）
}
static void gc_trav_file(VM& vm, GCObject* o) {  // v0.11：文本 I/O 编码态挂根（enc/errs 可为 nullptr）
  File* f2 = (File*)o;
  if (f2->enc) gc_mark_value(vm, v_ptrv(f2->enc));
  if (f2->errs) gc_mark_value(vm, v_ptrv(f2->errs));
  if (f2->name) gc_mark_value(vm, v_ptrv(f2->name));     // v0.12：.name/.mode 属性
  if (f2->mode_s) gc_mark_value(vm, v_ptrv(f2->mode_s));
}
static void gc_trav_bound(VM& vm, GCObject* o) {
  Bound* b = (Bound*)o; gc_mark_value(vm, b->self); gc_mark_value(vm, b->func);
}
static void gc_trav_wrapper(VM& vm, GCObject* o) {
  Wrapper* w = (Wrapper*)o; gc_mark_value(vm, w->a); gc_mark_value(vm, w->b);
}
static void gc_trav_upval(VM& vm, GCObject* o) {
  Upvalue* u = (Upvalue*)o;
  gc_mark_value(vm, u->closed);
  if (u->slot) gc_mark_value(vm, *u->slot);  // open 值在栈上（栈同为根）
}
static void gc_trav_type(VM& vm, GCObject* o) {
  Type* t = (Type*)o;
  if (t->name) gc_mark_value(vm, v_ptrv(t->name));  // 判空化（2026-11-23，半建窗）
  if (t->dict) gc_mark_value(vm, v_ptrv(t->dict));
  for (uint32_t i = 0; i < t->nmro; i++)
    if (t->mro[i]) gc_mark_value(vm, v_ptrv(t->mro[i]));
  if (t->meta) gc_mark_value(vm, v_ptrv(t->meta));
  if (t->qualname) gc_mark_value(vm, v_ptrv(t->qualname));
  for (uint32_t i = 0; i < t->nbases && t->bases; i++)
    if (t->bases[i]) gc_mark_value(vm, v_ptrv(t->bases[i]));
  // M-4：子类弱引用表——强标 List 与 WeakRef 对象本身（WeakRef.trav 不追 referent，
  // 弱语义保持：死子类可回收）
  if (t->subclasses_wrefs) gc_mark_value(vm, v_ptrv(t->subclasses_wrefs));
}
static void gc_trav_instance(VM& vm, GCObject* o) {
  Instance* in = (Instance*)o;
  if (in->type) gc_mark_value(vm, v_ptrv(in->type));  // 判空化（2026-11-23，半建窗）
  if (in->attrs) gc_mark_value(vm, v_ptrv(in->attrs));
  if (v_is_ptr(in->payload)) gc_mark_value(vm, in->payload);  // VAL_UNDEF/立即数载荷非指针
}
static void gc_trav_module(VM& vm, GCObject* o) {
  Module* m = (Module*)o;
  if (m->name) gc_mark_value(vm, v_ptrv(m->name));  // 判空化（2026-11-23，半建窗）
  if (m->globals) gc_mark_value(vm, v_ptrv(m->globals));
}
static void gc_trav_coroutine(VM& vm, GCObject* o) {
  Coroutine* co = (Coroutine*)o;
  for (uint32_t i = 0; i < co->stack_top && i < co->stacksize; i++)
    gc_mark_value(vm, co->stack[i]);
  if (co->gen_func) gc_mark_value(vm, co->gen_func);
  if (co->gen_args) gc_mark_value(vm, v_ptrv(co->gen_args));
  gc_mark_value(vm, co->resume_arg);
  gc_mark_value(vm, co->yield_value);
  gc_mark_value(vm, co->pending_exc);
}
static void gc_trav_iter(VM& vm, GCObject* o) { gc_mark_value(vm, ((Iter*)o)->src); }
// 惰性原生迭代器（2026-11-28 迭代器语义轮）：fn/sentinel/its[] 全是 Value——逐个挂根
static void gc_trav_natiter(VM& vm, GCObject* o) {
  NatIter* it = (NatIter*)o;
  gc_mark_value(vm, it->fn);
  gc_mark_value(vm, it->sentinel);
  Value* its = ni_its(it);
  for (int32_t i = 0; i < it->n; i++) gc_mark_value(vm, its[i]);
}
// Lua 5.4 lgc.c traversethread GCSatomic 分支同型（"clear dead stack slice"）：
// 每轮 GC 收尾把各协程 [stack_top, stacksize) 死区清 VAL_NONE。sweep 释放对象后
// 死区残值不回清，则任何未清写的 top 抬升（调用暂存残留再入窗等）都会把陈旧
// 指针圈回 [0, stack_top) 根扫描窗 → mark 已释放对象（poison 必响）。清死区后
// 一切后续抬升只能拉进 nil——栈残留家族（16:500 / poison×294 形态）的构造性
// 防御。安全前提：GC 安全点处 top 之上无合法活值（实参"先写后抬"两步间无分配
// 点；GC 只在安全点触发）；open upvalue 指向恒低于所属协程 top（帧几何），
// TRACE 版带断言核验
static void gc_clear_dead_stack_slices(VM& vm) {
#ifdef PYL_VM_TRACE
  for (Upvalue* u = vm.open_upvals; u; u = u->next_open) {
    Value* s = u->slot;
    Coroutine* owner = nullptr;
    if (s >= vm.main_co.stack && s < vm.main_co.stack + vm.main_co.stacksize)
      owner = &vm.main_co;
    else
      for (uint32_t k = 0; k < vm.gc.co_roots_n && !owner; k++) {
        Coroutine* c = (Coroutine*)vm.gc.co_roots[k];
        if (s >= c->stack && s < c->stack + c->stacksize) owner = c;
      }
    if (owner && (uint32_t)(s - owner->stack) >= owner->stack_top) {
      char tb[160];
      int tn = snprintf(tb, sizeof(tb),
                        "[gc] DEAD-SLICE-CLEAR: open upvalue slot=%u >= top=%u — ABORT\n",
                        (uint32_t)(s - owner->stack), owner->stack_top);
      if (tn > 0) _write(2, tb, (unsigned)tn);
      abort();
    }
  }
#endif
  // 增量清写（缓解阶梯③）：不变式 [dead_wm, stacksize) 恒 NONE——只清自上次
  // 清写以来 top 曾触及的 [stack_top, dead_wm)，重复清写 O(增量) 而非 O(容量)
  Coroutine* m = &vm.main_co;
  uint32_t mwm = m->dead_wm < m->stacksize ? m->dead_wm : m->stacksize;
  for (uint32_t i = m->stack_top; i < mwm; i++) m->stack[i] = VAL_NONE;
  m->dead_wm = m->stack_top;
  for (uint32_t k = 0; k < vm.gc.co_roots_n; k++) {
    Coroutine* c = (Coroutine*)vm.gc.co_roots[k];
    uint32_t wm = c->dead_wm < c->stacksize ? c->dead_wm : c->stacksize;
    for (uint32_t i = c->stack_top; i < wm; i++) c->stack[i] = VAL_NONE;
    c->dead_wm = c->stack_top;
  }
#ifdef PYLUA_APICHECK
  {  // 栈协议 APICHECK：①清水位不变式 wm≥top；②死区抽查恒 NONE（步采样≤64 槽）；
     // ③open upvalue 链全局降序（🔴1 回归网）；④活窗 tag 有效性（裸垃圾高 位必炸）
    auto chk = [](const char* tag, Coroutine* c) {
      if (c->dead_wm < c->stack_top) {
        fprintf(stderr, "[apicheck] %s: dead_wm %u < top %u\n", tag, c->dead_wm, c->stack_top);
        abort();
      }
      uint32_t step = (c->stacksize - c->dead_wm) / 64 + 1;
      for (uint32_t i = c->dead_wm; i < c->stacksize; i += step)
        if (c->stack[i] != VAL_NONE) {
          fprintf(stderr, "[apicheck] %s: 死区槽 %u 非 NONE（wm 不变式破）\n", tag, i);
          abort();
        }
      for (uint32_t i = 0; i < c->stack_top; i++) {
        Value v = c->stack[i];
        if (!v_is_double(v) && !v_is_tagged(v)) {
          fprintf(stderr, "[apicheck] %s: 活窗槽 %u 非法 tag %llx\n", tag, i,
                  (unsigned long long)v);
          abort();
        }
      }
    };
    chk("main", &vm.main_co);
    for (uint32_t k = 0; k < vm.gc.co_roots_n; k++) chk("co", (Coroutine*)vm.gc.co_roots[k]);
    for (Upvalue* u = vm.open_upvals; u && u->next_open; u = u->next_open)
      if (u->slot && u->next_open->slot && u->slot < u->next_open->slot) {
        fprintf(stderr, "[apicheck] upvalue 链降序破：%p < %p\n", (void*)u->slot,
                (void*)u->next_open->slot);
        abort();
      }
  }
#endif
  // Lua ⑤（2026-11-22）：死区清写后按帧水位缩栈（>3× 用量→2×，滞回防抖）——
  // 深递归退栈/生成器高水位滞留的栈内存就此归还；与 grow 同为安全点内搬迁
  // Lua ⑤ luaD_shrinkstack 移植【2026-11-22 挂起待启用】：机制已就绪（stack_shrink_
  // memory + translate 整块保留），但启用条件未满足——缩运行中协程=自搬脚下（C++
  // 缓存 base/raw 指针族未收口：本轮实踩链=① translate 按 top 截断丢 top 之上
  // "先写后抬"实参（"bases must be tuple" 全 suite 崩，已修=整块保留）；② 指令层
  // REBASE 缺口 9 处实踩（值串位，已修）；③ 执行链生成器被缩→巨量垃圾 fi
  // （GROW 128→131072）；④ asyncio/生成器交织域仍有一族持有者（Task._done 被
  // None 化——待独立法证轮）。启用前置=REBASE/raw-pointer 全族收口 + ④定位；
  // 届时放开此处调用（建议先限非执行链协程）
}
static void gc_trav_set(VM& vm, GCObject* o) {
  // 判空化（2026-11-23，半建窗）：pyl_new_set 先清 items 再建内层 dict——半建 Set
  //（items==nullptr、内层 dict 未建）被回收扫到时这里会遇到空指针
  if (((Set*)o)->items) gc_mark_value(vm, v_ptrv(((Set*)o)->items));
}
static void gc_trav_regex(VM& vm, GCObject* o) {
  gc_mark_value(vm, ((Regex*)o)->pattern);  // Value（str|bytes）
}
// decimal Context（v0.15）：flags/traps 两个 Set + with 暂存槽。半建窗判空
//（dec_ctx_new 先清三字段再逐个建——半建期被回收扫到也安全）
static void gc_trav_decctx(VM& vm, GCObject* o) {
  DecCtx* c = (DecCtx*)o;
  if (c->flags) gc_mark_value(vm, v_ptrv(c->flags));
  if (c->traps) gc_mark_value(vm, v_ptrv(c->traps));
  gc_mark_value(vm, c->saved);  // Value（VAL_NONE/零值常态，mark 自判）
}
static void gc_trav_dictview(VM& vm, GCObject* o) { gc_mark_value(vm, v_ptrv(((DictView*)o)->d)); }
static void gc_trav_mappingproxy(VM& vm, GCObject* o) { gc_mark_value(vm, v_ptrv(((MappingProxy*)o)->d)); }
// memoryview（本次轮）：owner 挂根——视图活着 ⇒ 基对象必活（释放钩子据此才可归还导出计数）
static void gc_trav_memview(VM& vm, GCObject* o) { gc_mark_value(vm, ((MemView*)o)->owner); }
static void gc_trav_rematch(VM& vm, GCObject* o) {
  ReMatch* m = (ReMatch*)o;
  gc_mark_value(vm, m->subject);  // Value（str|bytes，v0.11）
  gc_mark_value(vm, v_ptrv(m->re));
}
static void gc_trav_super(VM& vm, GCObject* o) {
  Super* sp = (Super*)o;
  gc_mark_value(vm, v_ptrv(sp->cls));
  gc_mark_value(vm, sp->obj);
  if (v_is_ptr(sp->bind)) gc_mark_value(vm, sp->bind);  // 元类方法里 = 被实例化的类
}
// _csv（2026-11-24 csv 轮）：三对象脚本引用。半建窗判空/零值自判（构造点先清再逐个
// 赋值；reader.fields 行产出后 VAL_NONE 转移态；Value mark 对 NONE/零值自判）
static void gc_trav_csvdialect(VM& vm, GCObject* o) {
  CsvDialect* d = (CsvDialect*)o;
  if (d->lineterminator) gc_mark_value(vm, v_ptrv(d->lineterminator));
}
static void gc_trav_csvreader(VM& vm, GCObject* o) {
  CsvReader* r = (CsvReader*)o;
  gc_mark_value(vm, r->input_iter);
  gc_mark_value(vm, r->dialect);
  gc_mark_value(vm, r->fields);
}
static void gc_trav_csvwriter(VM& vm, GCObject* o) {
  CsvWriter* w = (CsvWriter*)o;
  gc_mark_value(vm, w->write);
  gc_mark_value(vm, w->dialect);
}

// 遍历对象子引用；minor 模式 skip_old：OLD/TOUCHED 对象子代不追（记忆集路径另行处理）
static void traverse_obj(VM& vm, GCObject* o, bool minor_skip_old) {
  if (minor_skip_old && gc_is_old(o)) return;
  if (o->tt >= T_COUNT)
    gc_registry_abort_forensic(vm, o, "traverse", o->tt, "tt out of range: corrupt object");
  GcTraverseFn f = g_gc_trav[o->tt];
  if (!f) gc_registry_abort_forensic(vm, o, "traverse", o->tt, "type not registered");
  f(vm, o);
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
  // ============ 运行链显式根（2026-11-28 协程回收轮）============
  // vm.co 与 co->prev 恢复链此前不是任何 GC 边（rf.caller 是 C 栈局部、prev 不入
  // trav），存活全靠旧结构规则"co_roots 全员每轮标活"。co_roots 改弱枚举后，这里
  // 是运行中/挂起在恢复链上的协程的结构保证——被恢复方的 Value 虽按"可达性链
  // 不变式"钉在恢复者栈槽（MSELF/ARG/R(A)/pin），恢复者自身的存活从此处闭环。
  // main_co 非堆对象（栈已直扫），链上遇到即止。
  if (vm.co && vm.co != &vm.main_co) {
    mark_obj_gray(vm, (GCObject*)vm.co);
    for (Coroutine* p = vm.co->prev; p && p != &vm.main_co; p = p->prev)
      mark_obj_gray(vm, (GCObject*)p);
  }
  if (vm.builtins) gc_mark_value(vm, v_ptrv(vm.builtins));
  for (uint32_t i = 0; i < vm.compile_roots_n; i++)  // 编译期常量挂根（NK_Bytes 窗口）
    gc_mark_value(vm, vm.compile_roots[i]);
  if (vm.modules) gc_mark_value(vm, v_ptrv(vm.modules));
  for (int i = 0; i < PK_MAX; i++) {
    if (vm.prim_types[i]) gc_mark_value(vm, v_ptrv(vm.prim_types[i]));
    if (vm.method_tables[i]) gc_mark_value(vm, v_ptrv(vm.method_tables[i]));
  }
  // frozenset 的类型对象直接挂根（2026-11-25，审核报告"高危 8"）：它与其它内建类型一样是
  // VM 级单例，唯一的引用却只有 builtins["frozenset"]——那一键被删（宿主层可以）之后
  // type(fs) 用的裸指针就悬空。脚本层没有删除通道，所以此前没有暴露
  if (vm.frozenset_type) gc_mark_value(vm, v_ptrv(vm.frozenset_type));
  for (int i = 0; i < EXC_KIND_COUNT; i++)
    if (vm.exc_types[i]) gc_mark_value(vm, v_ptrv(vm.exc_types[i]));
  // decimal（v0.15）：当前 Context + 脚本注册的信号类（calloc 零值非 VAL_NONE——
  // 守卫式判 T_DECCTX/T_TYPE，未初始化即跳过）
  if (v_is_decctx(vm.dec_ctx)) gc_mark_value(vm, vm.dec_ctx);
  for (int i = 0; i < 9; i++)
    if (v_is_ptr(vm.dec_exc[i]) && v_ptr(vm.dec_exc[i])->tt == T_TYPE)
      gc_mark_value(vm, vm.dec_exc[i]);
  for (Upvalue* u = vm.open_upvals; u; u = u->next_open) mark_obj_gray(vm, (GCObject*)u);
  // 驻留串可回收（2026-11-22，Lua 5.4 string table 同型）：strtab 不再全量挂根
  // ——未被引用的驻留串随 sweep 正常回收（sweep_release→strtab_remove 摘表，
  // Knuth R 反迁移已在位），消除永生串与 O(cap) 根扫描。安全面：
  // ①表内活串恒为该内容唯一实例（intern 先查表），str_eq 的 memcmp 回退覆盖
  // 驻留/非驻留混比，dict 键径走 pyl_eq→str_eq 无指针裸比；②编译全管线
  //（lex→parse→codegen→deser）freeze 窗内 GC 被挡（gc_check/gc_full 入口验
  // freeze；分配点本身也不是 GC 点），裸 Str* token/节点无暴露。风险面=依赖
  // "strtab 根 ⇒ 驻留串恒活"的裸 Str* 缓存，逐一改显式根：
  if (vm.gc.del_str)  // "__del__" 预解析缓存（B1 预扫零分配契约——悬垂即 UAF）
    mark_obj_gray(vm, (GCObject*)vm.gc.del_str);
  if (vm.diag_cache_path)  // 诊断回显路径缓存（借自 Proto.source；str_eq 读悬垂即 UAF）
    mark_obj_gray(vm, (GCObject*)vm.diag_cache_path);
  for (int i = 0; i < 8208; i++)  // str(i) 整数缓存（-16..8191；槽稀疏 null 跳过，幂等早退出）
    if (vm.small_int_strs[i]) mark_obj_gray(vm, (GCObject*)vm.small_int_strs[i]);
  gc_mark_value(vm, vm.err);
  // 预置 MemoryError 单例（2026-11-24）：分配失败零分配直抛的异常对象——常驻根
  if (v_is_ptr(vm.mem_err)) gc_mark_value(vm, vm.mem_err);
  // NotImplemented 单例（2026-11-26）：prelude 脚本实例，协议判定每每解引用——常驻根
  if (v_is_ptr(vm.not_impl)) gc_mark_value(vm, vm.not_impl);
  // 元类 __call__ 默认实现的一次性跳过标记（typing 轮 3c）：存活期持有被实例化的类——常驻根
  if (v_is_ptr(vm.meta_call_skip)) gc_mark_value(vm, vm.meta_call_skip);
  // weak_pending/finals 队根挂（审核轮存量洞修复）：gc_clear_weakrefs 在 sweep 前
  // 排队 (cb, referent)——队列此前非根，同轮 sweep 可释放回调闭包（其唯一引用者
  // WeakRef 已清空 callback 字段），下轮 drain 即执行悬垂闭包（stress+poison 下
  // GETUPVAL 崩真因；finals 侧对象经预扫复活本已存活，此处一并挂根去次序脆弱性）
  for (uint32_t i = 0; i < vm.weak_pending_n * 2; i++)
    gc_mark_value(vm, vm.weak_pending[i]);
  for (uint32_t i = 0; i < vm.gc.finals_n; i++)
    gc_mark_value(vm, vm.gc.finals[i]);
  // 保活表（2026-11-25 自动挂根）：创建即入表、还没被指令尾截断的对象——与栈槽同等的根。
  // minor / major 原子阶段重扫 / full 都经本函数，三条回收路径一次覆盖
  for (uint32_t i = 0; i < vm.keep_n; i++)
    gc_mark_value(vm, v_ptrv(vm.keep[i]));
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

// 灰栈溢出残留补标（冷路径）。调用前提：灰栈已排空——此刻堆上仍为灰色的对象就是
// 扩容失败期间"置了灰却没入栈"的残留（灰色对象要么在栈上、要么是残留，没有第三种：
// 各相位进入 propagate 前不留灰）。重新入栈；中途再溢出即停，其余留给下一轮。
// minor 下 OLD 对象不会被置灰（mark_obj_gray 早退），扫全链也只命中幼年残留
__attribute__((noinline)) static void gc_gray_rescan(VM& vm) {
  for (GCObject* o = vm.gc.objects; o; o = o->next)
    if ((o->marked & 0x3) == GC_GRAY && !gray_push(vm, o)) return;
}

// 排空灰栈。溢出过（gray_overflow）：排空后扫堆把残留捞回来再来一轮，直到扫不出
// 残留——sweep 只认黑，进入 sweep 前这里必须收敛。容量 ≥256 保证每轮有进展
static void propagate_all(VM& vm, bool minor) {
  GC& g = vm.gc;
  for (;;) {
    while (g.gray_n > 0) {
      GCObject* o = g.gray[--g.gray_n];
      o->marked = (o->marked & ~(uint16_t)0x3u) | GC_BLACK;
      traverse_obj(vm, o, minor);
    }
    if (!(g.arr_flags & GC_F_GRAY_OVERFLOW)) return;
    g.arr_flags &= (uint8_t)~GC_F_GRAY_OVERFLOW;
    gc_gray_rescan(vm);      // 残留重新入栈（可能再次溢出 → 标志重新置位）
    if (g.gray_n == 0) return;  // 扫不到残留：收敛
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
      case T_INSTANCE: hit = refs_value(v_ptrv(((Instance*)o)->type))
                         || (GCObject*)((Instance*)o)->attrs == victim  // 2026-11-23 扩 attrs
                         || (v_is_ptr(((Instance*)o)->payload) && v_ptr(((Instance*)o)->payload) == victim); break;
      case T_MODULE: hit = (GCObject*)((Module*)o)->globals == victim
                         || refs_value(v_ptrv(((Module*)o)->name)); break;  // 2026-11-23 扩
      case T_TYPE: {
        Type* t = (Type*)o;
        hit = (GCObject*)t->dict == victim || refs_value(v_ptrv(t->name));  // 2026-11-23 扩
        for (uint32_t i = 0; i < t->nmro && !hit; i++) hit = refs_value(v_ptrv(t->mro[i]));
        if (!hit && t->meta) hit = refs_value(v_ptrv(t->meta));
        if (!hit && t->qualname) hit = refs_value(v_ptrv(t->qualname));
        for (uint32_t i = 0; !hit && t->bases && i < t->nbases; i++) hit = refs_value(v_ptrv(t->bases[i]));
        break;
      }
      case T_FUNCTION: {
        Function* f = (Function*)o;
        hit = refs_value(v_ptrv(f->p)) || (GCObject*)f->defaults == victim
            || (GCObject*)f->kw_defaults == victim  // 2026-11-23 扩
            || (GCObject*)f->attrs == victim
            || (GCObject*)f->slots == victim;
        for (uint32_t i = 0; i < f->nupvals && !hit; i++) hit = (GCObject*)f->upvals[i] == victim;
        break;
      }
      case T_PROTO: {  // 2026-11-23 扩：k/protos/ics/name/source（prelude 编译窗）
        Proto* p2 = (Proto*)o;
        hit = refs_value(v_ptrv(p2->name)) || refs_value(v_ptrv(p2->source))
            || refs_value(v_ptrv(p2->module_name)) || refs_value(v_ptrv(p2->annot))
            || (p2->doc && refs_value(v_ptrv(p2->doc)))
            || (p2->qualname && refs_value(v_ptrv(p2->qualname)));
        for (uint32_t i = 0; !hit && i < p2->nk; i++) hit = refs_value(p2->k[i]);
        for (uint32_t i = 0; !hit && i < p2->nprotos; i++) hit = (GCObject*)p2->protos[i] == victim;
        for (uint32_t i = 0; !hit && i < p2->nparam_names; i++) hit = refs_value(v_ptrv(p2->param_names[i]));
        for (uint32_t i = 0; !hit && i < p2->nkwonly; i++) hit = refs_value(v_ptrv(p2->kwonly_names[i]));
        if (!hit && p2->ics)
          for (uint32_t i = 0; !hit && i < p2->ncode; i++)
            if (p2->ics[i].valid) hit = refs_value(p2->ics[i].val);
        break;
      }
      case T_WRAPPER: hit = refs_value(((Wrapper*)o)->a) || refs_value(((Wrapper*)o)->b); break;  // 2026-11-23 扩
      case T_SET: hit = (GCObject*)((Set*)o)->items == victim; break;  // 2026-11-23 扩
      case T_FILE: {  // 2026-11-23 扩：enc/errs/name/mode_s
        File* f2 = (File*)o;
        hit = refs_value(v_ptrv(f2->name)) || refs_value(v_ptrv(f2->mode_s))
            || refs_value(v_ptrv(f2->enc)) || refs_value(v_ptrv(f2->errs));
        break;
      }
      case T_SUPER: hit = (GCObject*)((Super*)o)->cls == victim || refs_value(((Super*)o)->obj)
                           || (v_is_ptr(((Super*)o)->bind) && v_ptr(((Super*)o)->bind) == victim); break;  // 2026-11-23 扩；bind 字段 typing 轮 3c
      case T_REGEX: hit = refs_value(((Regex*)o)->pattern); break;  // 2026-11-23 扩
      case T_REMATCH: hit = refs_value(((ReMatch*)o)->subject)
                          || (GCObject*)((ReMatch*)o)->re == victim; break;  // 2026-11-23 扩
      case T_NATIVE: hit = refs_value(v_ptrv(((Native*)o)->name)); break;  // 2026-11-23 扩
      case T_ITER: hit = refs_value(((Iter*)o)->src); break;  // 2026-11-23 扩
      case T_NATITER: {  // 2026-11-28 迭代器语义轮：fn/sentinel/its 任一引用即命中
        NatIter* ni = (NatIter*)o;
        hit = refs_value(ni->fn) || refs_value(ni->sentinel);
        if (!hit) { Value* its = ni_its(ni); for (int32_t i = 0; i < ni->n && !hit; i++) hit = refs_value(its[i]); }
        break;
      }
      case T_DICTVIEW: hit = (GCObject*)((DictView*)o)->d == victim; break;  // 2026-11-23 扩
      case T_MAPPINGPROXY: hit = (GCObject*)((MappingProxy*)o)->d == victim; break;  // typing 轮 3d-2
      case T_MEMVIEW: hit = v_is_ptr(((MemView*)o)->owner) && v_ptr(((MemView*)o)->owner) == victim; break;  // 本次轮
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

// ---------------- 清扫（单对象核；整程与增量分片共用）----------------
// 判死（白位协议，v0.10）：
//   major：色 == 旧白（翻转前已在堆上的未标对象）；当前白=周期内新分配、黑=已标
//   minor：非 OLD 且非黑即死（minor 不翻白；PAUSE 态全堆当前白，标黑即活）
// 幸存者统一重置为当前白（下一轮死候选）并顺带清 GC_REMEMBERED 位
//（记忆集在本轮标记中已消费；增量 major 期间条目可能被释放——rem_n 于收尾清零）
// sweep 死亡判定（weakref 清理共用同一谓词——两处独立实现会漂移，v0.12 提取）
static inline bool gc_is_dying(VM& vm, GCObject* o, bool minor) {
  bool dead = minor ? ((o->marked & 0x3) != GC_BLACK)
                    : ((o->marked & 0x3) == g_other(vm));
  if (minor && gc_is_old(o)) dead = false;  // 分代：OLD/TOUCHED 只交 major
  return dead;
}

// ============ 协程弱枚举重扫（2026-11-28 回收轮，Lua 5.4 grayagain 语义）============
// 承袭 2026-11-22 永续重扫的 235 保证、把"全员"收窄为"活者"：协程栈无写屏障
// → 凡活着的协程每轮直接遍历栈、与龄/色解耦（去龄/滞留/黑残留不再影响正确性
// ——235 族根因的免疫面）。co_roots 自此是**弱枚举**：不再标活任何成员，协程
// 本体活性交常规可达性标记；不可达协程（挂起即弃/死/OLD）随 sweep 回收
//（gc_free_coroutine 关 open upvalue→放栈→CallInfo 归池），此前"永不成回收"
// 是有意取舍、就此作废（用户裁定 2026-11-28：仿 Lua 可达才重扫）。
// 相位义务三档（与 weakref 判活同构——propagate 后、sweep 前用 gc_is_dying）：
//   gc_minor（atomic=false）：全量 traverse 但**不标本体**——OLD 本体 minor 判死
//     谓词本不成立（收不走，无需标），幼年本体由常规标记覆盖（引用边可见）；
//     标本体反而会把不可达协程标黑，致盲 major atomic 的过滤（minor 与增量
//     major 交错运行，gc.cpp:1104 状态机注释）。栈上幼年值的保护不靠本体标记
//     而靠 traverse——235 保证等价保留。
//   major_start：不枚举（正常传播建立可达性；增量窗口内 resume/栈写的收敛点
//     在 atomic）。
//   major_atomic（atomic=true）：灰栈已空、标记完备。!gc_is_dying 才 mark+traverse
//     ——活协程栈的收敛重扫（235 收敛点原位保留）；dying 者保持旧白，交
//     sweep_full 收走。CO_DEAD 三档全跳：死亡即清字段（提交 72cf981）后无可
//     保护内容，本体活性交常规标记（被引用则活）。
// 未引用挂起生成器回收时**静默释放**（不跑 finally/GeneratorExit，用户裁定
// 2026-11-28——仿 Lua；与 CPython close-on-collect 的偏差记档已知问题.md）。
static void gc_rescan_coroutines(VM& vm, bool atomic) {
  for (uint32_t i = 0; i < vm.gc.co_roots_n; i++) {
    Coroutine* co = (Coroutine*)vm.gc.co_roots[i];
    if (co->status == CO_DEAD) continue;
    if (atomic && gc_is_dying(vm, (GCObject*)co, false)) continue;
    if (atomic) mark_obj_gray(vm, (GCObject*)co);  // 幂等早退=已安全
    traverse_obj(vm, (GCObject*)co, false);  // 栈内容：直接重扫（龄/色无关）
  }
}

// ---- v0.12 P4：__del__ 终结（无复活语义）----
// 队（alloc_fn 托管；drain 前 GC 不运行——gc 入口先 drain，无回收窗口）
// 返回 false=扩容拿不到内存、未入队（旧块完好）。调用方据此不终结：对象保活、下轮重试
static bool finals_push(VM& vm, Value v) {
  GC& g = vm.gc;
  if (g.finals_n == g.finals_cap) {
    uint32_t ncap = g.finals_cap ? g.finals_cap * 2 : 16;
    Value* q = (Value*)vm.alloc_fn(vm.alloc_ud, g.finals, (size_t)g.finals_cap * sizeof(Value),
                                   (size_t)ncap * sizeof(Value));
    if (!q) return false;
    g.finals = q;
    g.finals_cap = ncap;
  }
  g.finals[g.finals_n++] = v;
  return true;
}
// 判死实例含 __del__ 且未终结过 → 可终结候选。入队 + FINALIZED 位由调用方配对完成
//（B1：复活动作由 sweep 前的 gc_prepare_finalizers 整批执行——mark+propagate 令子图
// 同活）。再死即真死（不二次终结）。__del__ 内即便存活 self 引用，对象死后 FINALIZED
// 位恒在——不提供 Lua tobefnz 的复活保证
static bool gc_obj_finalize_candidate(VM& vm, GCObject* o) {
  if (o->tt != T_INSTANCE || (o->marked & GC_FINALIZED)) return false;
  Instance* in = (Instance*)o;
  if (!in->type) return false;
  Value del = type_find_attr(vm, in->type, vm.gc.del_str);  // 预解析（零分配）
  return del != VAL_UNDEF;
}

// "__del__" 预解析（gc_check/gc_full 入口——安全点外无回收窗口）。strtab 撤根后
// 驻留串可回收（2026-11-22）——本缓存改 gc_mark_roots 显式挂根，仍缓存一次终身
// 有效；per-VM 字段（threads 每 universe 独立 strtab）
static void gc_ensure_del_str(VM& vm) {
  if (!vm.gc.del_str) vm.gc.del_str = pyl_str_c(vm, "__del__");
}

// 复活收尾（sweep 前）：本轮中途被复活的子图里可能有弱引用 w——w 现在活着，它指的对象
// 却仍是将死（弱语义不保活 referent），sweep 释放后 w() 交出尸体。两个复活口都会造出
// 这种 w：① 带回调弱引用复活 referent（gc_clear_weakrefs），② gc_prepare_finalizers 复活
// __del__ 实例及其子图。第一遍扫描时 w 自己还是垃圾（按 (a) 跳过），或排在复活源之前
//（2026-11-25 审核报告坐实并复现：带 __del__ 的实例持有 weakref.ref(B)，三者同轮不可达
// ——__del__ 里 self.w() 读到已释放的 B）。这里把"自己活着、referent 将死"的弱引用清空：
// 回调不发（垃圾弱引用的回调本就不发，(a) 同口径）；w() 得 None（CPython 3.4+ 同口径：
// 先把可终结对象连同强引用子图挪回可达，再清指向不可达对象的全部弱引用）。
// 只在本轮确有复活时调用（无复活则第一遍已覆盖全部情况）
static void gc_clear_revived_weakrefs(VM& vm, bool minor) {
  for (WeakRef* w = vm.weak_head; w; w = w->next) {
    if (gc_is_dying(vm, (GCObject*)w, minor)) continue;
    Value ref = w->referent;
    if (!v_is_ptr(ref)) continue;  // 已清/恒 None
    if (!gc_is_dying(vm, v_ptr(ref), minor)) continue;
    w->referent = VAL_NONE;
    w->callback = VAL_NONE;
  }
}

// B1：__del__ 终结预扫（propagate 后 sweep 前，与 gc_clear_weakrefs 同位）。
// 原 defer 发生在 sweep 内且只复活实例本体——同轮 sweep 照常释放其 attrs/子对象，
// drain 的 __del__ 读 self.x 即 UAF（stress 必现）。此处对将死实例 mark+propagate
//（子图同活），sweep 见其非死走正常幸存/龄化路径（龄化语义一并与 weakref 路径
// 对齐）。零 GC 对象分配（del_str 预解析；finals_push 走 alloc_fn 原始数组，失败则
// 不终结——见循环内注释）
static void gc_prepare_finalizers(VM& vm, bool minor) {
  GC& g = vm.gc;
  bool resurrected = false;
  GCObject* end = nullptr;  // major 走全链
  if (minor) {
    end = g.objects;
    while (end && !gc_is_old(end)) end = end->next;  // minor 只扫幼年段（sweep_young 同界）
  }
  for (GCObject* o = g.objects; o != end; o = o->next) {
    if (!gc_is_dying(vm, o, minor)) continue;
    if (!gc_obj_finalize_candidate(vm, o)) continue;
    // 入队与 FINALIZED 位配对：入队成功才置位（置了位却没入队=该实例永不终结）。入队
    // 失败（队列扩容拿不到内存）则不终结——对象照旧复活保活，下一轮重试
    if (finals_push(vm, v_ptrv(o))) o->marked |= GC_FINALIZED;
    mark_obj_gray(vm, o);
    resurrected = true;
  }
  if (resurrected) {
    propagate_all(vm, minor);
    gc_clear_revived_weakrefs(vm, minor);  // 复活子图里的弱引用：referent 仍将死者清空
  }
}

// 释放核（strtab 摘除 / open upvalue 摘链 / co_roots 摘除 / payload / 投毒 / 归还）
static void sweep_release(VM& vm, GCObject* o) {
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
      // 开放 upvalue 链摘除（防 find_open_upval 走到悬空节点造成错误共享）。
      // 降序链早退（2026-11-22）：节点 slot 低于死者 slot 即已过位（slot 唯一）
      Upvalue** ul = &vm.open_upvals;
      while (*ul) {
        if (*ul == (Upvalue*)o) {
          *ul = (*ul)->next_open;
          break;
        }
        if (!(*ul)->slot) { ul = &(*ul)->next_open; continue; }  // 空防御
        if ((*ul)->slot < ((Upvalue*)o)->slot) break;
        ul = &(*ul)->next_open;
      }
      }
  if (o->tt == T_COROUTINE) {  // P1-4：协程根链摘除（swap-remove；协程量级小）
#ifdef PYLUA_APICHECK
    {  // 2026-11-28 回收轮：运行链协程永不可回收——vm.co/prev 链是结构根（gc_mark_roots）
      Coroutine* dying = (Coroutine*)o;
      for (Coroutine* p = vm.co; p; p = (p == &vm.main_co) ? nullptr : p->prev) {
        if (p == dying) {
          fprintf(stderr,
                  "[apicheck] sweep_release: 运行链协程被回收 co=%p status=%u\n",
                  (void*)o, (unsigned)((Coroutine*)o)->status);
          abort();
        }
      }
    }
#endif
    GC& g = vm.gc;
    for (uint32_t i = 0; i < g.co_roots_n; i++)
      if (g.co_roots[i] == o) { g.co_roots[i] = g.co_roots[--g.co_roots_n]; break; }
  }
#ifdef PYL_VM_TRACE
  if (o->tt == T_DICT) {  // [实验 D] 指令级哨兵：记录 T_DICT 尸体，vm 每指令查栈引用
    extern uintptr_t pyl_dbg_dead_ptrs[512];
    extern unsigned pyl_dbg_dead_n;
    pyl_dbg_dead_ptrs[pyl_dbg_dead_n % 512] = (uintptr_t)o;
    pyl_dbg_dead_n++;
  }
#endif
  gc_free_payload(vm, o);
  if (vm.gc.poison) o->tt = 0xFF;  // 法证投毒（PYLUA_GC_POISON=1）：滞后标记必响
  vm.alloc_fn(vm.alloc_ud, o, o->size, 0);
}

// major 幸存者收尾：统一升 OLD（整程幸存即老年代——Lua fullgc 后同型；此后新分配
// 才是 NEW）、色重置当前白、old_bytes 记账
static inline void sweep_survive_major(VM& vm, GCObject* o) {
  // 龄位连同记忆集在列位一起清：major 收尾会把两个缓冲整体丢弃（条目对象届时可能已
  // 释放，不能回去挨个清位），每个幸存对象的在列位只能在这里清——否则它此后再收幼年
  // 值时，写屏障见位以为是重复登记而不登记，漏扫（2026-11-25）
  o->marked = (uint16_t)((o->marked & ~(GC_AGE_MASK | GC_REM_T1)) | AGE_OLD);
  o->marked = (uint16_t)((o->marked & ~(uint16_t)0x3u) | g_white(vm));
  vm.gc.total_bytes += o->size;
  vm.gc.old_bytes += o->size;
}

// 整程清扫（major 专用；link 指针走全链）。__del__ 实例已在 sweep 前
// gc_prepare_finalizers 复活（非死），此处将死者一律直释
static bool sweep_one(VM& vm, GCObject** link) {
  GCObject* o = *link;
  if (gc_is_dying(vm, o, false)) {
    *link = o->next;
    sweep_release(vm, o);
    return true;  // 已摘除（*link 现指后继）
  }
  sweep_survive_major(vm, o);
  return false;
}

static void sweep_full(VM& vm) {
  GC& g = vm.gc;
  gc_guard_snapshot(vm);  // v0.11：护栏周期快照（guard 开时；仅选择性回收场景——
                          // 部分死部分活，越权 free 活对象才致命）
  GCObject** link = &g.objects;
  g.total_bytes = 0;
  g.old_bytes = 0;
  while (*link) {
    if (sweep_one(vm, link)) continue;  // 摘除：link 已指后继
    link = &(*link)->next;
  }
}

// minor 分区清扫（v0.12 P1 尾段化，Lua sweepgen 同型）：分配头插 → 幼年=链头段
// [head, 第一个 OLD/TOUCHED)。幸存者分区重链（幼年'（NEW→SURVIVAL）→ 晋升'
// （SURVIVAL→OLD）→ 旧区）——首个 OLD 即新幼年界，下轮 minor 免走旧区；
// 记忆集登记（t1=remembered / t2=remembered2 共用）。扩容拿不到内存时置 rem_overflow、
// 返回 false，旧块与计数不变。漏登记的 OLD→幼年边不会丢：下一次 gc_minor 见标志改做
// 全量标记（gc_minor 入口分流）；major 周期本身全量标记，major_finish 清标志
__attribute__((noinline)) static bool rem_grow(VM& vm, GCObject*** arr, uint32_t* cap) {
  GC& g = vm.gc;
  uint32_t ncap = *cap ? *cap * 2 : 64;
  GCObject** q = (GCObject**)vm.alloc_fn(vm.alloc_ud, *arr, (size_t)*cap * sizeof(GCObject*),
                                         (size_t)ncap * sizeof(GCObject*));
  if (!q) {
    g.arr_flags |= GC_F_REM_OVERFLOW;
    return false;
  }
  *arr = q;
  *cap = ncap;
  return true;
}
static bool rem_push(VM& vm, GCObject*** arr, uint32_t* n, uint32_t* cap, GCObject* o) {
  if (*n == *cap && !rem_grow(vm, arr, cap)) return false;
  (*arr)[(*n)++] = o;
  return true;
}

// old_bytes 增量记账（整程 sweep_full 全量重算兜底漂移）
static void sweep_young(VM& vm) {
  GC& g = vm.gc;
  gc_guard_snapshot(vm);
  GCObject* b = g.objects;
  while (b && !gc_is_old(b)) b = b->next;
  GCObject* yh = nullptr, **yt = &yh;  // 幸存·幼年（NEW→SURVIVAL）
  GCObject* oh = nullptr, **ot = &oh;  // 幸存·晋升（→OLD）
  g.total_bytes = g.old_bytes;
  GCObject* o = g.objects;
  while (o != b) {
    GCObject* nxt = o->next;
    if (gc_is_dying(vm, o, true)) {  // __del__ 实例已由 gc_prepare_finalizers 预先复活
      sweep_release(vm, o);
      o = nxt;
      continue;
    }
    uint16_t age = o->marked & GC_AGE_MASK;
    if (age == AGE_NEW) {
      o->marked = (o->marked & ~GC_AGE_MASK) | AGE_SURVIVAL;
      *yt = o; yt = &o->next;
    } else {  // SURVIVAL → OLD（P4 转幸存的终结实例同样龄化；含挂起/新建协程
              // ——B3 特例已退役，安全性由 gc_mark_roots 永续重扫结构规则保证）
      o->marked = (o->marked & ~GC_AGE_MASK) | AGE_OLD;
      // 🔴 晋升窗口补登记（2026-11-23 防线轮法证实锤，270_tco 'wrap' 悬垂）：容器
      // 在 SURVIVAL 期收的幼年子对象（插入时容器未老——分代屏障 no-op）随容器晋升
      // 失去下轮 minor 的遍历（OLD 跳过）→ 子对象以 SURVIVAL 龄被扫（模块 globals
      // dict 的 def 值悬垂；apicheck validate 实证 tt=0xFF 投毒位 + 死龄 SURVIVAL）。
      // Lua 5.4 G_OLD0 过渡龄+grayagain 同型：晋升容器补扫至子对象齐龄。
      // trav_none（str/int/range/slice 标量）无引用免登记；协程登记冗余但无害
      //（roots 本就永续重扫）
      if (g_gc_trav[o->tt] != gc_trav_none) {
        o->marked = (o->marked & ~GC_AGE_MASK) | AGE_TOUCHED;
        // 失败→rem_overflow：下轮 minor 改全量。登记成功才置在列位（失败时它不在缓冲里）
        if (rem_push(vm, &g.remembered, &g.rem_n, &g.rem_cap, o)) o->marked |= GC_REM_T1;
      }
      g.old_bytes += o->size;
      *ot = o; ot = &o->next;
    }
    o->marked = (uint16_t)((o->marked & ~(uint16_t)0x3u) | g_white(vm));
    g.total_bytes += o->size;
    o = nxt;
  }
  *yt = oh ? oh : b;
  *ot = b;
  g.objects = yh ? yh : (oh ? oh : b);
}

// ---------------- 增量 major 状态机（v0.10）----------------
// PAUSE →（触发）major_start：翻白 + 根入灰 → PROPAGATE 分片掏灰栈（gc_check
// 按分配债步进）→ 灰空 → major_atomic（原子收尾，短 STW）：重扫根（收敛增量窗口
// 内栈/根变更——栈无屏障）+ 掏空灰栈 + 整程清扫 + 收尾。v1 交错策略：周期进行中
// 不嵌 minor（色彩互斥）；清扫不分片（增量清扫需完整跨游标写屏障纪律，实测
// 前向屏障仍漏边——单趟清扫无遍历、代价线性小，原子收尾可接受）
static void major_finish(VM& vm);

// 返回 false=灰栈拿不到最小容量、周期未启动（什么都不动——翻白排在容量保证之后）。
// 调用方（gc_full/gc_check）据此跳过本次回收，下个安全点重试
static bool major_start(VM& vm) {
  GC& g = vm.gc;
  if (!gc_gray_ready(vm)) return false;
  g.current_white ^= 1;  // 白位翻转：堆上全部对象（旧白）成为本轮死候选
  g.gray_n = 0;
  gc_mark_roots(vm, false);
  g.phase = GCS_PROPAGATE;
  return true;
}

static void major_atomic(VM& vm) {
  gc_mark_roots(vm, false);  // 重扫根：增量窗口内被栈新引用的对象补灰
  gc_rescan_coroutines(vm, true);  // 弱枚举收敛点：活协程重扫，不可达者交 sweep_full
  propagate_all(vm, false);
  gc_clear_dead_stack_slices(vm);  // Lua ② atomic 死区清写（sweep 释放后残值不再可被圈回活窗）
  gc_clear_weakrefs(vm, false);  // v0.12 weakref：本轮将死 referent 清空（sweep 前）
  gc_prepare_finalizers(vm, false);  // B1：__del__ 将死实例复活（子图同活；sweep 前）
  sweep_full(vm);
  major_finish(vm);
}

static void major_finish(VM& vm) {
  GC& g = vm.gc;
  g.phase = GCS_PAUSE;
  g.rem_n = 0;   // 记忆集作废（major 已全量标记；条目对象可能已释放——双缓冲同清）
  g.rem2_n = 0;
  // 登记失败遗留的 OLD→幼年边已被本轮全量标记覆盖，溢出标志一并作废
  g.arr_flags &= (uint8_t)~GC_F_REM_OVERFLOW;
  g.young_bytes = 0;
  g.young_seen = 0;
  g.step_debt = 0;
  g.minor_count++;
  g.live_bytes_last_major = g.total_bytes;
}

static void major_step(VM& vm, size_t budget) {
  GC& g = vm.gc;
  if (g.phase != GCS_PROPAGATE) return;
  while (g.gray_n && budget--) {
    GCObject* o = g.gray[--g.gray_n];
    o->marked = (uint16_t)((o->marked & ~(uint16_t)0x3u) | GC_BLACK);
    traverse_obj(vm, o, false);
  }
  if (!g.gray_n) major_atomic(vm);  // 灰空 → 原子收尾（含整程清扫）
}

// 完整 major 周期（一步到位）：stress / gc.collect() 语义
void gc_full(VM& vm) {
  GC& g = vm.gc;
  gc_keep_host_flush(vm);         // 纯宿主层：保活表里只可能是宿主层自己建的对象，先清（内存管理 §5.7）
  if (g.freeze) return;
  vm.reentry_seq++;              // 传不钉契约：回收入口即重入点（APICHECK 断言用）
  gc_ensure_del_str(vm);        // B1：终结预扫零分配前提
  gc_drain_weak_callbacks(vm);  // v0.12：先 drain（复活 referent 交回调后才允许再回收）
  gc_drain_finalizers(vm);      // v0.12 P4：__del__ drain（weak 回调之后）
  // 灰栈拿不到最小容量：本次回收整体跳过（周期未启动，状态未动）。oom_pending 不清——
  // 下个安全点重试；drain 仍照常做完（不依赖灰栈，且回调可能释放内存）
  if (!gc_gray_ready(vm)) return;
  g.oom_pending = 0;  // 显式全量回收同样兑现"OOM 后补回收"——回收真正做得成才兑现
#ifdef PYL_VM_TRACE
  {
    char tb[64];
    int tn = snprintf(tb, sizeof(tb), "[gc#%u] full begin\n", g.minor_count + 1);
    if (tn > 0) _write(2, tb, (unsigned)tn);
  }
#endif
  // 🔴 增量周期进行中（PROPAGATE）：先把这一轮按正常路径走完，再从 PAUSE 起新的整程。
  // 不能直接 major_start 重来（2026-11-25，审核报告坐实并复现）：它会再翻一次白、丢掉灰栈
  //（gray_n = 0），而 mark_obj_gray 见灰 / 黑就返回——中断那一刻已入灰栈未遍历（灰）和
  // 已遍历（黑）的对象都不再被遍历；二次翻白后清扫判死认的"另一白"又恰是本轮开始之后
  // 新分配的对象。只经它们可达的新对象没人标，被整程清扫放掉：往灰着的老容器里存一个
  // 新对象再 gc.collect()，容器里留下悬垂指针。触发口不止脚本——os.remove / os.rename、
  // native 直调、OOM 补救（gc_check 入口）都会在标记途中调到这里。
  // 下面两步就是 major_step 见灰栈空时做的那两步（Lua 5.3 luaC_fullgc"先完成当前周期"同型）
  if (g.phase != GCS_PAUSE) {
    propagate_all(vm, false);
    major_atomic(vm);
  }
  major_start(vm);
  propagate_all(vm, false);
  major_atomic(vm);  // 根重扫 + 掏灰 + 整程清扫 + 收尾（一步到位）
  // 🔴 emergency 整程晋升窗补登记（2026-11-23 N=757 定谳）：sweep_survive_major
  // 将全部幸存者统一升 OLD——区别于 sweep_young 晋升路径（有补登记），整程晋升
  // 不经记忆集，且 major_finish 清空 rem。gc_alloc 的 emergency 重试对象在其后
  // 诞生（NEW），落入 OLD 持有者字段（new_module 的 m->globals 实证）= 无登记
  // OLD→幼年边——下轮 minor 跳过 OLD 子图，重生对象以 AGE_NEW 被误扫（os 模块
  // globals 悬垂、318 尸体级联、[swp] age=0 minor=1 实测）。补法：全量回收后
  // 将全部容器型幸存者 TOUCHED+入列，下个 minor 全堆重扫一遍——emergency 罕见，
  // 一次性代价可接受（Lua grayagain 多重挂同型；trav_none 标量无引用免登记）
  {
    for (GCObject* o = g.objects; o; o = o->next) {
      if (g_gc_trav[o->tt] == gc_trav_none) continue;
      o->marked = (o->marked & ~GC_AGE_MASK) | AGE_TOUCHED;
      // 登记失败即停（免得逐个对象去撞分配）：rem_overflow 让下轮 minor 再做一次
      // 全量——与本登记要达到的效果等价。登记成功才置在列位
      if (!rem_push(vm, &g.remembered, &g.rem_n, &g.rem_cap, o)) break;
      o->marked |= GC_REM_T1;
    }
  }
  // 2026-11-22 终结器时序对齐（Lua GCScallfin 同位）：周期末尾 drain 本轮新分离的
  // weak 回调与 __del__——单次 gc.collect() 即执行本轮死者的终结器（此前 lag 一轮：
  // 入口只 drain 旧队，测试被迫 gc.collect()×2）。drain 序 = 入口序（weak 前、
  // __del__ 后，CPython 同口径）；freeze 守卫在 drain 内部
  gc_drain_weak_callbacks(vm);
  gc_drain_finalizers(vm);
#if defined(PYL_VM_TRACE) || defined(PYLUA_APICHECK)
  gc_debug_validate(vm);  // full 尾同挂（法证定位：区分回收发生在 minor 还是 full）
#endif
}

// 分代 minor（STW）：只回收幼年代。白位协议下无需清色——PAUSE 态全堆当前白，
// 标黑即活；OLD 子图经记忆集（写屏障登记的 OLD→幼年边）保持存活。
void gc_minor(VM& vm) {
  GC& g = vm.gc;
  gc_keep_host_flush(vm);                  // 纯宿主层先清保活表（同 gc_full）
  if (g.freeze || g.user_pause) return;  // 冻结/关键区禁用：自动回收不运行
  vm.reentry_seq++;                      // 传不钉契约：回收入口即重入点（APICHECK 断言用）
  // 记忆集登记失败遗留过 OLD→幼年边：分代假设不完整，本轮不做 minor、改全量标记
  //（gc_full：整程 + 收尾 drain；全量后记忆集作废，标志由 major_finish 清）
  if (g.arr_flags & GC_F_REM_OVERFLOW) {
    gc_full(vm);
    return;
  }
  // 灰栈拿不到最小容量：本次跳过（young_bytes 不清 → 阈值仍超 → 下个安全点重试）
  if (!gc_gray_ready(vm)) return;
  // 【2026-11-22 结构化退役】原 APICHECK"off-chain 协程不得 OLD"断言块删除：其
  // 巡检的枚举义务（去龄事件制）随永续重扫结构规则（gc_mark_roots 每轮直接
  // 遍历全部协程栈，龄/色无关）与 B3 退役而消失
  g.in_minor = 1;
  g.gray_n = 0;
  gc_mark_roots(vm, true);
  gc_rescan_coroutines(vm, false);  // 弱枚举：全量 traverse 保栈上幼年值，不标本体（防致盲 atomic 过滤）
  // TOUCHED 双缓冲（v0.12 P1 补丁，Lua touched1/touched2 同型）：t1=本轮新触碰、
  // t2=上轮触碰。OLD 容器新写入的 SURVIVAL 子对象须连续两轮重扫（至其晋升 OLD），
  // 单轮重扫会令其在 TOUCH 消费后的下一个 minor 裸奔——被误收（weakref r 悬空真因）
  for (uint32_t i = 0; i < g.rem2_n; i++) {  // t2：第二轮重扫 → 回归 OLD
    GCObject* h = g.remembered2[i];
    traverse_obj(vm, h, false);
    if ((h->marked & GC_AGE_MASK) == AGE_TOUCHED)
      h->marked = (h->marked & ~GC_AGE_MASK) | AGE_OLD;
  }
  g.rem2_n = 0;  // t2 已消费——承接本轮 t1
  bool t2_open = true;  // t2 登记通道：扩容失败即关——本轮**仍逐个重扫**（漏扫即误收），
                        // 漏登记的条目由 rem_overflow 兜底（下轮 minor 改全量）
  for (uint32_t i = 0; i < g.rem_n; i++) {  // t1：第一轮重扫 → 转入 t2
    GCObject* h = g.remembered[i];
#ifdef PYLUA_APICHECK
    if (!(h->marked & GC_REM_T1)) {  // 在第一轮缓冲里却没有在列位——写屏障的去重会漏掉它的重新登记
      fprintf(stderr, "[apicheck] gc_minor: 记忆集条目 %p 不带 GC_REM_T1（不变式破）\n", (void*)h);
      abort();
    }
#endif
    h->marked = (uint16_t)(h->marked & ~GC_REM_T1);  // 出第一轮缓冲
    traverse_obj(vm, h, false);
    if (t2_open) t2_open = rem_push(vm, &g.remembered2, &g.rem2_n, &g.rem2_cap, h);
  }
  g.rem_n = 0;
  propagate_all(vm, true);
  gc_clear_dead_stack_slices(vm);  // Lua ② atomic 死区清写（与 major_atomic 同位）
  gc_clear_weakrefs(vm, true);  // v0.12 weakref：幼年将死 referent 清空（sweep 前）
  gc_prepare_finalizers(vm, true);  // B1：__del__ 将死实例复活（子图同活；sweep 前）
  sweep_young(vm);  // v0.12 P1：分区清扫（幸存 NEW→SURVIVAL→OLD；旧区免走）
  g.in_minor = 0;
#if defined(PYL_VM_TRACE) || defined(PYLUA_APICHECK)
  gc_debug_validate(vm);  // 堆引用完整性执法：apicheck 档起每 minor 尾常驻（2026-11-23）
#endif
  g.young_bytes = 0;
  g.young_seen = 0;
  g.minor_count++;
  // 2026-11-22 终结器时序对齐（与 gc_full 末尾同位）：minor 分离的 weak 回调/__del__
  // 即刻 drain（此前等下一 gc_check 入口）；drain 序与入口一致（weak 前、__del__ 后）
  gc_drain_weak_callbacks(vm);
  gc_drain_finalizers(vm);
}

// OOM 后的内存补救（2026-11-24 移除 emergency GC）：分配失败不再就地回收，推迟到
// 下一个安全点做一次全量回收——脚本捕获 MemoryError 后重试可成功。冷路径（OOM 后
// 仅一次）：拆出不内联，gc_check 保持每次调用都走的热路径精简。
// oom_pending 由 gc_full 在回收真正做得成时清（灰栈拿不到最小容量而跳过则保留→重试）
__attribute__((noinline)) static void gc_oom_recover(VM& vm) {
  gc_full(vm);
}

void gc_check(VM& vm) {
  GC& g = vm.gc;
  gc_keep_host_flush(vm);                  // 纯宿主层先清保活表（同 gc_full）
  if (g.freeze || g.user_pause) return;  // 冻结/关键区禁用：自动回收不运行（显式 gc_full 不受 user_pause 影响）
  vm.reentry_seq++;                      // 传不钉契约：安全点即重入点（drain 回调可跑脚本）
  if (g.oom_pending) gc_oom_recover(vm);
  gc_ensure_del_str(vm);        // B1：终结预扫零分配前提（安全点外预解析）
  gc_drain_weak_callbacks(vm);  // v0.12：待 drain 期间无回收窗口（复活 referent 存活至回调）
  gc_drain_finalizers(vm);      // v0.12 P4：__del__（weak 之后）
  prof_sample(vm);              // v0.12 cProfile：安全点采样（enabled 时轻量；freeze 期跳过）
  if (g.stress) {
    gc_full(vm);  // 压测：安全点做完整回收
    return;
  }
  if (g.phase != GCS_PAUSE) {
    // 周期进行中：按分配债步进（债 = 自上次步进的分配字节 + 基线；
    // 预算 = 债×stepmul%（P3 参数化，默认 50 即债/2）——分配越快步进越多，周期长度自限）
    g.step_debt += (g.young_bytes - g.young_seen) + 1024;
    g.young_seen = g.young_bytes;
    size_t budget = g.step_debt * g.stepmul_pct / 100 + 16;
    g.step_debt = 0;
    major_step(vm, budget);
    if (g.phase == GCS_PAUSE) {  // 周期刚完成：补跑被推迟的 minor（若有）
      size_t th = g.total_bytes * g.minor_frac_pct / 100;
      if (th < 256 * 1024) th = 256 * 1024;
      if (g.young_bytes > th) gc_minor(vm);
    }
    return;
  }
  size_t young_threshold = g.total_bytes * g.minor_frac_pct / 100;
  if (young_threshold < 256 * 1024) young_threshold = 256 * 1024;
  if (g.young_bytes > young_threshold) {
    gc_minor(vm);
    // major 触发：存活量翻倍或 minor 累计达阈值 → 启动增量周期（非整程 STW）
    if (g.total_bytes > g.live_bytes_last_major * 2 ||
        (g.minor_count >= 16 && g.total_bytes > 1024 * 1024)) {
      major_start(vm);
    }
  }
}

void gc_barrier(VM& vm, GCObject* holder, Value v) {
  if (!v_is_ptr(v)) return;
  GC& g = vm.gc;
  GCObject* child = v_ptr(v);
  // 三色不变量（增量 major 进行中）——PROPAGATE：黑持**任意白**子 → 把子对象标灰
  //（2026-11-25 改；原先是把 holder 重灰、重遍历）。"黑不指白"由子对象变灰来恢复：子对象
  // 进了灰栈，之后会被遍历，holder 不必再扫。原先的做法在"黑容器不断收新对象"时是平方级：
  // 容器每收一个新对象就被重灰一次、下一个步进把它整遍历一遍——增量标记期间往列表里放
  // 100 万个字符串，重灰 5102 次、遍历 15.5 秒（实测）。标灰是惰性的（只入灰栈），所以
  // 这里的代价是常数。
  // 双白位判定（2026-11-22 审计修正，Lua lgc.c iswhite 同型）——两种白都要标，不能只标旧白：
  //   旧白=本轮死候选：黑容器在窗口期移入仅经此边可达的旧白对象，不标即 sweep 释放 → 悬垂；
  //   当前白=周期内新分配（本清扫不判死）：它自己不会死，但它可能装着旧白对象（新建的
  //   列表里放了一个旧对象，再把列表放进黑容器）——不标它就没人遍历它，里面的旧白对象被收。
  // SWEEP：清扫原子化（major_atomic 同步完成）——无跨相位窗口，无需前向屏障
  if (g.phase == GCS_PROPAGATE && (holder->marked & 0x3) == GC_BLACK &&
      (child->marked & 0x3) <= GC_WHITE1) {
    mark_obj_gray(vm, child);
  }
  // 分代屏障（v0.12 P1）：老年代（OLD/TOUCHED）持幼年引用 → 触碰入记忆集
  //（TOUCHED 龄即"在列"标记，取代旧 GC_OLD/GC_REMEMBERED 双位）
  if (gc_is_old(holder) && !gc_is_old(child)) {
    // 2026-11-23 撤销 TOUCHED 去重：t2 待消费期（最后一轮重扫已排定）的容器再收
    // 新幼年值时，去重令其只余一次重扫——子对象 NEW→SURVIVAL 后被弃，下轮裸奔被
    // 误收。改无条件重登记延伸窗口。重复重扫对正确性幂等，代价却不是：记忆集里全是
    // 同一个容器，每次 minor 把它整遍历几万遍（2026-11-25 实测：往列表里追加 5 万个
    // 字符串，4.4 万项里 99.98% 是同一个列表，遍历 14.8 亿次）。所以去重照做，只是换了
    // 判据——按 GC_REM_T1（"在第一轮缓冲里"）而不是 TOUCHED：在 t2 里等待最后一轮的
    // 容器没有这个位，再收新对象照旧进第一轮（2026-11-23 要保的正是这一点）
    if (holder->marked & GC_REM_T1) return;
    holder->marked = (holder->marked & ~GC_AGE_MASK) | AGE_TOUCHED;
    // 登记失败（扩容拿不到内存）→ rem_overflow：这条 OLD→幼年边由下轮 minor 改做的
    // 全量标记兜住。holder 已置 TOUCHED 无碍（全量不看龄）；位不置——它没进缓冲
    if (g.rem_n == g.rem_cap && !rem_grow(vm, &g.remembered, &g.rem_cap)) return;
    g.remembered[g.rem_n++] = holder;
    holder->marked |= GC_REM_T1;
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

// ---------------- 分配 ----------------
// 不入保活表的分配（2026-11-25 自动挂根）：产物立即写回栈槽 / 容器、其间没有 GC 点的位置
// 用它（调度循环的指令体与直调 helper，各 *_tmp 构造函数）。其余一律走下面的 gc_alloc
void* gc_alloc_tmp(VM& vm, TypeTag tt, size_t size) {
  // 注意：stress 回收不在此处触发——gc_alloc 处于"对象构造中"的不一致窗口，
  // 回收一律经 gc_check() 在指令安全点执行（Lua luaC_checkGC 同型）。
  gc_ensure_registry();  // ③档：对象必经之路——首次分配前注册表就绪（进程一次，幂等）
  GC& g = vm.gc;
  GCObject* o = (GCObject*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, size);
  if (!o) {
    // 分配失败直抛预置 MemoryError 单例（pyl_throw_oom，零分配）。不再就地全量回收
    //（2026-11-24 移除 emergency GC，用户裁定）：就地回收让每个分配点都成了 GC 点
    //（native/指令体内的 fresh 对象须"建即钉"）。现不变式：**GC 只在安全点发生**，
    // 分配点不是 GC 点；内存补救=下一个安全点的全量回收（oom_pending，gc_check 消费）。
    // 单例未建的启动窗口回退与 gc.oom 防递归位见 pyl_throw_oom
    g.oom_pending = 1;
    pyl_throw_oom(vm, size);
  }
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
  o->marked = g_white(vm) | AGE_NEW;  // v0.12 P1：新对象幼年 NEW（头插——幼年恒为链头段）
  g.total_bytes += size;
  g.young_bytes += size;
  return o;
}

// 保活表留位（内存管理 §5.7）：容量不足则倍增，起步 64。调用点在对象分配之前——留位失败时
// 对象还不存在，不产生半建对象；失败与分配失败同口径（置 oom_pending、抛预置 MemoryError）
static void gc_keep_reserve(VM& vm) {
  if (vm.keep_n < vm.keep_cap) return;
  uint32_t ncap = vm.keep_cap ? vm.keep_cap * 2 : 64;
  GCObject** p = (GCObject**)vm.alloc_fn(vm.alloc_ud, vm.keep,
                                         (size_t)vm.keep_cap * sizeof(GCObject*),
                                         (size_t)ncap * sizeof(GCObject*));
  if (!p) {
    vm.gc.oom_pending = 1;
    pyl_throw_oom(vm, (size_t)ncap * sizeof(GCObject*));
  }
  vm.keep = p;
  vm.keep_cap = ncap;
}
// 入表（*_tmp 构造函数的原名包装、pyl_call_kw / pyl_resume 的返回值收养也走这里）
void gc_keep_push(VM& vm, GCObject* o) {
  gc_keep_reserve(vm);
  vm.keep[vm.keep_n++] = o;
}
void* gc_alloc(VM& vm, TypeTag tt, size_t size) {
  gc_keep_reserve(vm);                      // 先留位（见上）
  GCObject* o = (GCObject*)gc_alloc_tmp(vm, tt, size);
  vm.keep[vm.keep_n++] = o;                 // 创建即入保活表
  return o;
}

// 检查型 realloc（2026-11-22，项2）：容器载荷热路径统一入口——失败抛预置 MemoryError
// 单例（pyl_throw_oom，零分配）。realloc 语义保证失败时旧块完好（调用方状态不损）；
// 此前五处热路径（list/dict×2/bytearray/StrBuf）直接覆写指针=失败即丢旧缓冲+崩。
// 2026-11-24 起不再 emergency 回收重试（用户裁定移除）：分配点不是 GC 点，见 gc_alloc
void* pyl_realloc_checked(VM& vm, void* p, size_t oldsz, size_t newsz) {
  void* q = vm.alloc_fn(vm.alloc_ud, p, oldsz, newsz);
  if (!q) {
    vm.gc.oom_pending = 1;  // 下一个安全点补一次全量回收
    pyl_throw_oom(vm, newsz);
  }
  return q;
}

// ---- 关键区禁 GC（2026-11-24，用户指令；CPython gc.disable/enable 同名同口径）----
// user_pause 为嵌套计数：内层 enable 不结束外层的禁用区。只拦自动回收（gc_check/
// gc_minor 入口），显式 gc_full 不受影响。零分配、不抛——可在任何上下文调用。
// 2026-11-25：计数是 uint8，加到 255 封顶——回绕成 0 等于在禁用区里把 GC 打开
void pyl_gc_disable(VM& vm) { if (vm.gc.user_pause != 0xFF) vm.gc.user_pause++; }
void pyl_gc_enable(VM& vm) { if (vm.gc.user_pause) vm.gc.user_pause--; }
bool pyl_gc_is_disabled(const VM& vm) { return vm.gc.user_pause != 0; }

// ---- 禁 GC 守卫的登记栈（2026-11-25，GcPause；内存管理 §9）----
// 登记项放在 VM 自己的数组里，不放守卫对象里：longjmp 落点恢复时只读这里，不读已经被抛弃的栈帧。
// 每项记"入栈时的计数"；出栈与落点恢复都把计数设回这个值——窗口内脚本自己调的 gc.disable() /
// gc.enable() 不保留。数组按需分配，走 vm.alloc_fn；扩容失败走 pyl_throw_oom（此时还没有登记，
// 不留半截状态）。三个函数都不重入
uint32_t pyl_gc_pause_enter(VM& vm) {
  if (vm.pause_n == vm.pause_cap) {
    uint32_t ncap = vm.pause_cap ? vm.pause_cap * 2 : 16;
    GcPauseRec* p = (GcPauseRec*)vm.alloc_fn(vm.alloc_ud, vm.pauses,
                                             (size_t)vm.pause_cap * sizeof(GcPauseRec),
                                             (size_t)ncap * sizeof(GcPauseRec));
    if (!p) {
      vm.gc.oom_pending = 1;
      pyl_throw_oom(vm, (size_t)ncap * sizeof(GcPauseRec));
    }
    vm.pauses = p;
    vm.pause_cap = ncap;
  }
  GcPauseRec& r = vm.pauses[vm.pause_n];
  r.owner = vm.recover;
  r.pause0 = vm.gc.user_pause;
  if (vm.gc.user_pause != 0xFF) vm.gc.user_pause++;
  return vm.pause_n++;
}
void pyl_gc_pause_leave(VM& vm, uint32_t idx) {
#ifdef PYLUA_APICHECK
  if (idx + 1 != vm.pause_n) {  // 守卫只能按栈序出栈：被拷贝、构造在堆上，或某个落点多弹 / 少弹
    fprintf(stderr, "[apicheck] GcPause 析构: 登记下标 %u 不是栈顶 %u\n", idx, vm.pause_n);
    abort();
  }
#endif
  if (idx < vm.pause_n) {
    vm.gc.user_pause = (uint8_t)vm.pauses[idx].pause0;
    vm.pause_n = idx;
  }
}
void pyl_gc_pause_land(VM& vm, uint32_t depth) {
  if (vm.pause_n > depth) {
    // 被弹的最外层那项入栈前的计数 = 落点所在帧进入守卫之前的计数
    vm.gc.user_pause = (uint8_t)vm.pauses[depth].pause0;
    vm.pause_n = depth;
  }
}

void gc_free_all(VM& vm) {
  // 全清场景（vm_destroy）：一切对象合法死亡，护栏无意义且会读运行期过期快照
  // 产生假阳性——屏蔽之（snap_n 清零后 gc_pf_free 的断言直接跳过）
  vm.gc.guard_snap_n = 0;
  GCObject* o = vm.gc.objects;
  while (o) {
    GCObject* n = o->next;
    vm.gc.objects = n;  // 先摘头再回收（v0.11：guard 护栏遍历链表时，已 free 块
                        // 不得滞留链上——否则 next 读取即 UAF；sweep 路径本就先摘链）
    gc_free_payload(vm, o);
    if (vm.gc.poison) o->tt = 0xFF;  // 法证投毒（同 sweep_one）
    vm.alloc_fn(vm.alloc_ud, o, o->size, 0);
    o = n;
  }
  vm.gc.objects = nullptr;
  vm.gc.co_roots_n = 0;  // 数组本体 vm_destroy 释放（全清路径不逐个摘除）
  vm.gc.finals_n = 0;
  vm.gc.old_bytes = 0;
}

// ---- free_payload 释放通道（v0.11 ②档护栏）----
// 契约：free_payload 只准释放 alloc_fn 产的【裸资源】（items/entries/code 数组、FILE*、
// 注册表引用等）；禁止解引用/free 任何 GCObject*——GC 托管对象由 sweep 统一回收，
// 手 free 即双重释放/悬空（存量教训：free1(gen_args) 越权释放 GC List，v0.11 移除）。
// PYLUA_GC_GUARD=1 启用：每回收周期入口对全链地址做一次快照（O(n)/周期），
// free1 经 gc_pf_free 二分查快照（O(log n)/次）——命中即 abort；命中后再扫活链
// 区分"活对象越权 free"（最危险，打印 tt/size）与"死地址 double-free"。
// 快照含死者地址是有意设计（先违规悬空才可能命中复用地址）。默认 0 零开销。
// ③档：释放动作本身已注册表化（gc_free_payload 查 g_gc_free 分派）——本碑契约
// 对注册的 free 函数同等生效。
static void gc_guard_snapshot(VM& vm) {
  if (!vm.gc.guard) return;
  // 计数→容量→填充→排序（裸数组，alloc_fn 托管；手写排序/二分——内核风格，
  // 亦规避标准库模板在此环境的内联疑点）
  uint32_t n = 0;
  for (GCObject* o = vm.gc.objects; o; o = o->next) n++;
  if (n > vm.gc.guard_snap_cap) {
    if (vm.gc.guard_snap) {
      vm.alloc_fn(vm.alloc_ud, (void*)vm.gc.guard_snap, 0, 0);
      vm.gc.guard_snap = nullptr;
    }
    vm.gc.guard_snap_cap = n * 2;
    vm.gc.guard_snap = (const GCObject**)vm.alloc_fn(vm.alloc_ud, nullptr, 0,
                                                     vm.gc.guard_snap_cap * sizeof(void*));
    if (!vm.gc.guard_snap) {
      // 护栏是诊断设施：快照拿不到内存就关掉它、回收照常（2026-11-25；此前 abort）。
      // 留一行提示，免得以为护栏还在。查询侧见 n==0 即直通
      fprintf(stderr, "pylua: GC guard snapshot alloc failed (%llu bytes) — guard disabled\n",
              (unsigned long long)(vm.gc.guard_snap_cap * sizeof(void*)));
      vm.gc.guard = 0;
      vm.gc.guard_snap_cap = 0;
      vm.gc.guard_snap_n = 0;
      return;
    }
  }
  uint32_t i = 0;
  for (GCObject* o = vm.gc.objects; o; o = o->next) vm.gc.guard_snap[i++] = o;
  vm.gc.guard_snap_n = n;
  for (uint32_t a = 1; a < n; a++) {  // 插入排序（链表本近有序，实际 O(n) 摊销）
    const GCObject* k = vm.gc.guard_snap[a];
    uint32_t b = a;
    while (b > 0 && vm.gc.guard_snap[b - 1] > k) {
      vm.gc.guard_snap[b] = vm.gc.guard_snap[b - 1];
      b--;
    }
    vm.gc.guard_snap[b] = k;
  }
}
static void gc_assert_not_managed(VM& vm, void* p, GCObject* owner) {
  const GCObject* const* s = vm.gc.guard_snap;
  uint32_t lo = 0, hi = vm.gc.guard_snap_n;  // 手写二分
  bool hit = false;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    if ((const void*)s[mid] == p) { hit = true; break; }
    if ((const void*)s[mid] < p) lo = mid + 1; else hi = mid;
  }
  if (!hit) return;
  // 命中：不遍历链表（若链已损，遍历自身即崩）——直接指认再 abort
  bool live = false;
  for (GCObject* o = vm.gc.objects; o; o = o->next)
    if ((void*)o == p) { live = true; break; }
  fprintf(stderr,
          "PYLUA_GC_GUARD hit: freeing %p matches GC-object address "
          "(owner tt=%u, %s) — aborting\n",
          p, (unsigned)owner->tt, live ? "LIVE object: dangling hazard"
                                       : "dead address: double-free hazard");
  abort();
}
static inline void gc_pf_free(VM& vm, void* p, GCObject* owner) {
  if (!p) return;
  if (vm.gc.guard) gc_assert_not_managed(vm, p, owner);
  vm.alloc_fn(vm.alloc_ud, p, 0, 0);
}

// ---- free_payload 小函数（自 switch case 体逐字抽取；free1 lambda → gc_pf_free 直调）----
static void gc_free_none(VM&, GCObject*) {}
static void gc_free_list(VM& vm, GCObject* o) { gc_pf_free(vm, ((List*)o)->items, o); }
static void gc_free_dict(VM& vm, GCObject* o) {
  Dict* d = (Dict*)o; gc_pf_free(vm, d->entries, o); gc_pf_free(vm, d->index, o);
}
static void gc_free_proto(VM& vm, GCObject* o) {
  Proto* p = (Proto*)o;
  gc_pf_free(vm, p->code, o); gc_pf_free(vm, p->lines, o); gc_pf_free(vm, p->cols, o);
  gc_pf_free(vm, p->k, o); gc_pf_free(vm, p->protos, o); gc_pf_free(vm, p->upvals, o);
  gc_pf_free(vm, p->param_names, o); gc_pf_free(vm, p->kwonly_names, o);
  gc_pf_free(vm, p->tryb, o); gc_pf_free(vm, p->ics, o);
}
// T_FUNCTION/T_TYPE：upvals/mro 数组内联于对象尾部，不单独释放（gc_free_none）
static void gc_free_coroutine(VM& vm, GCObject* o) {
  Coroutine* co = (Coroutine*)o;
  // 先关闭指向本协程栈的所有 open upvalue：栈即将释放，若闭包仍存活
  // （Upvalue 对象被引用），其 slot 会变成悬挂指针——后续 GC 遍历即 UAF
    if (co->stack) {
      Value* lo = co->stack;
      Value* hi = co->stack + co->stacksize;
      Upvalue** link = &vm.open_upvals;
      while (*link) {
        Upvalue* u = *link;
        if (!u->slot) { link = &u->next_open; continue; }  // 空防御（不变量下不可达）
        if (u->slot < lo) break;  // 降序链尾部早退（2026-11-22）
        if (u->slot >= lo && u->slot < hi) {
          // 这里写 u->closed 不需要写屏障（2026-11-25，审核报告"致命 3"核实为不可达，断言钉住
          // 前提）：Upvalue 晚于其所在协程创建，两者每轮 minor 同步龄化 ⇒ u 不比 co 老。co 幼年
          // 将死时 u 要么同轮将死，要么幼年、本轮已被遍历（gc_trav_upval 标 *slot 之值）；
          // major 整程清扫时存活者全黑。u 已老而 co 幼年 = 龄不变式破，那时才需要屏障
#ifdef PYLUA_APICHECK
          if (vm.gc.in_minor && gc_is_old((GCObject*)u)) {
            fprintf(stderr, "[apicheck] gc_free_coroutine: 幼年协程栈上有已老的 open upvalue（龄不变式破）\n");
            abort();
          }
#endif
          u->closed = *u->slot;
          u->slot = &u->closed;
          *link = u->next_open;
        } else {
          link = &u->next_open;
        }
      }
    }
  gc_pf_free(vm, co->stack, o);
  // gen_args 是 GC 托管 List——由 sweep 统一回收，此处手 free 即越权双重释放
  //（v0.11 ①档移除存量隐患；曾靠"首启置 null"的生命周期巧合遮蔽）
  CallInfo* ci = co->base_ci.next;
  while (ci) { CallInfo* n = ci->next; ci->next = vm.free_cis; vm.free_cis = ci; ci = n; }
}
static void gc_free_file(VM&, GCObject* o) {
  // 文件对象回收兜底：未显式 close 则关闭（防句柄泄漏）
  // v0.12：sys.stdout/stderr（std=1/2）fp 恒 nullptr，实流归进程所有——不在此关
  File* f = (File*)o;
  if (f->fp && !f->closed) {
    fclose(f->fp);
    f->fp = nullptr;
  }
}
static void gc_free_regex(VM&, GCObject* o) {
  re_free_prog(((Regex*)o)->prog);  // C++ 编译产物（regex.cpp 导出，类型不外泄）
}
static void gc_free_decimal(VM&, GCObject* o) {
  dec_free_mpd(((Decimal*)o)->d);  // mpd_t（core/decimal.cpp 导出；mpd_del；禁碰 VM）
}
static void gc_free_bytearray(VM& vm, GCObject* o) {
  gc_pf_free(vm, ((ByteArray*)o)->data, o);  // 可变字节缓冲（v0.10；Bytes 为内联柔性数组无需释放）
}
// memoryview（本次轮）：归还基对象的导出计数。🔴链序不变式：视图必后建于基对象（视图持有
// owner 引用，不存在反序构造），objects 链按分配序排列且各清扫路径（minor 分区重链/major
// 原地摘除/gc_free_all）都保序 → 死亡视图先于基对象释放。投毒档（PYLUA_GC_POISON）下若
// 不变式破，基对象 tt 已是 0xFF ≠ T_BYTEARRAY，此处 fail-closed 跳过（与 gc_free_coroutine
// 关闭 upvalue 的同类不变式同型，apicheck 断言见 traverse 侧）
static void gc_free_memview(VM& vm, GCObject* o) {
  MemView* m = (MemView*)o;
  // 已显式 release 的视图在 m_mv_release 里递减过 exports 并清了 owner/data——
  // 此处再减即双重递减（下溢锁死 bytearray / 提前清零放行 resize 致存活视图悬垂）
  if (m->released || !v_is_ptr(m->owner)) return;
  GCObject* own = v_ptr(m->owner);
  if (own->tt == T_BYTEARRAY) ((ByteArray*)own)->exports--;
}
static void gc_free_csvreader(VM& vm, GCObject* o) {
  gc_pf_free(vm, ((CsvReader*)o)->field, o);  // _csv 字段缓冲（2026-11-24；gc_free_bytearray 同型）
}
static void gc_free_channel(VM&, GCObject* o) {
  pyl_channel_unref(((Channel*)o)->cid);  // threads（v0.10）：句柄式——实体在 native 注册表，减引用
}
static void gc_free_thread(VM&, GCObject* o) {
  pyl_thread_unref(((ThreadH*)o)->tid);
}

// T_PLUGIN（loadlib，v0.12）：句柄式——trav 无子引用（self 禁持脚本值——契约，
// 见 host/pylua_ext.h）；free 钩子在 sweep 期调用，只许释放插件自身 C 资源、
// 禁碰 VM（与 gc_free_regex 的 prog delete 同纪律）
static void gc_trav_plugin(VM&, GCObject*) {}
static void gc_free_plugin(VM&, GCObject* o) {
  PluginObj* po = (PluginObj*)o;
  if (po->hooks && po->hooks->free) po->hooks->free(po->self);
}

// ---- weakref（v0.12）----
// 弱语义本体：referent 不追（trav 缺席即不保活——本类型 traverse 只标 callback）
static void gc_trav_weakref(VM& vm, GCObject* o) {
  WeakRef* w = (WeakRef*)o;
  if (w->callback != VAL_NONE) gc_mark_value(vm, w->callback);
}
static void gc_free_weakref(VM& vm, GCObject* o) {
  WeakRef* w = (WeakRef*)o;  // 摘 per-VM 挂链（单链扫除——弱引用量级小）
  WeakRef** link = &vm.weak_head;
  while (*link) {
    if (*link == w) {
      *link = w->next;
      return;
    }
    link = &(*link)->next;
  }
}
// 待 drain 的 (cb, referent) 对入队（alloc_fn 手工管理——VM 禁 vector 纪律）
// 返回 false=扩容拿不到内存、未入队（旧队完好）。调用方据此不清弱引用、不摘回调
static bool weak_pending_push(VM& vm, Value cb, Value ref) {
  if (vm.weak_pending_n == vm.weak_pending_cap) {
    uint32_t nc = vm.weak_pending_cap ? vm.weak_pending_cap * 2 : 8;
    Value* np = (Value*)vm.alloc_fn(vm.alloc_ud, nullptr, 0,
                                    (size_t)nc * 2 * sizeof(Value));
    if (!np) return false;  // 2026-11-25：此前 gc_arr_grow_abort（打印+abort）
    if (vm.weak_pending_n)
      memcpy(np, vm.weak_pending, (size_t)vm.weak_pending_n * 2 * sizeof(Value));
    if (vm.weak_pending)
      vm.alloc_fn(vm.alloc_ud, vm.weak_pending, 0, 0);
    vm.weak_pending = np;
    vm.weak_pending_cap = nc;
  }
  vm.weak_pending[vm.weak_pending_n * 2] = cb;
  vm.weak_pending[vm.weak_pending_n * 2 + 1] = ref;
  vm.weak_pending_n++;
  return true;
}
// 清除点（gc_minor / major_atomic：propagate 后 sweep 前调用）。谓词与 sweep_one
// 共享 gc_is_dying——本轮将死者清空弱引用；带回调者复活一轮（mark_obj_gray +
// 末尾再 propagate，子图同活——cb 需活对象），cb(referent) 延迟 drain
void gc_clear_weakrefs(VM& vm, bool minor) {
  if (!vm.weak_head) return;
  bool resurrected = false;
  for (WeakRef* w = vm.weak_head; w; w = w->next) {
    if (gc_is_dying(vm, (GCObject*)w, minor)) continue;  // (a) 垃圾 weakref：回调不触发（CPython gc 同口径）
    Value ref = w->referent;
    if (!v_is_ptr(ref)) continue;  // 已清/恒 None
    if (!gc_is_dying(vm, v_ptr(ref), minor)) continue;
    if (w->callback == VAL_NONE) {  // 无回调：直接清空
      w->referent = VAL_NONE;
      continue;
    }
    // 带回调：先入队后清——清了却没入队=回调丢失。入队失败（扩容拿不到内存）则本轮
    // 不处理这条：引用与回调原样保留，referent 复活保活，下一轮重试
    if (!weak_pending_push(vm, w->callback, ref)) {
      mark_obj_gray(vm, v_ptr(ref));
      resurrected = true;
      continue;
    }
    w->referent = VAL_NONE;
    mark_obj_gray(vm, v_ptr(ref));
    if (v_is_ptr(w->callback)) mark_obj_gray(vm, v_ptr(w->callback));  // (b) cb 同轮标活
    w->callback = VAL_NONE;  // 单次语义（CPython 同）
    resurrected = true;
  }
  if (resurrected) {
    propagate_all(vm, minor);
    gc_clear_revived_weakrefs(vm, minor);  // 排在本条之前、当时还是垃圾的弱引用：补清
  }
}
// drain（gc_check / gc_full 入口）：cb(referent)。freeze 守卫——编译/序列化等 freeze
// 窗内不跑回调（窗内不该出现用户代码；队中未 drain 的对因此无回收窗口），队列延迟至
// 下个 gc_check。pyl_pcall 吞错（CPython 同口径：回调异常不外传）。先清零计数防重入双跑
void gc_drain_weak_callbacks(VM& vm) {
  if (!vm.weak_pending_n || vm.gc.freeze) return;
  // 窗外先备好栈容量：栈只增不减，备好后窗内每轮 pcall 调用帧恒走快路径；扩容若
  // 失败落在 freeze 窗之外，是普通 OOM 路径（窗内已不设 pin——见下方循环）
  stack_ensure(vm, vm.co, vm.co->stack_top + 2);
  vm.gc.freeze++;
  uint32_t n = vm.weak_pending_n;
  Value* q = vm.weak_pending;
  vm.weak_pending_n = 0;
  vm.weak_pending = nullptr;  // drain 中新入队（不可能——回调内 GC 被 freeze 屏蔽）转下轮
  vm.weak_pending_cap = 0;
  for (uint32_t i = 0; i < n; i++) {
    Value cb = q[i * 2], ref = q[i * 2 + 1];
    if (!v_is_ptr(cb) || v_ptr(cb)->tt >= T_COUNT) continue;  // [隔离D2] 僵尸cb跳过
    // 传不钉（2026-11-25）：cb/ref 只作为实参传给 pyl_pcall（入口先压栈成根），之后
    // 不再解引用——无需 pin（freeze 窗内本就没有回收）
    Value out;
    pyl_pcall(vm, cb, &ref, 1, &out);
  }
  vm.alloc_fn(vm.alloc_ud, q, 0, 0);
  q = nullptr;  // R12：规范 §8 释放后置空
  vm.gc.freeze--;
}

// ---- v0.12 P1/P2/P4 新入口 ----
// P1-4 协程根链登记（pyl_new_coroutine 调用；释放侧 sweep_release 摘除）
void gc_track_coroutine(VM& vm, GCObject* co) {
  GC& g = vm.gc;
  if (g.co_roots_n == g.co_roots_cap) {
    uint32_t ncap = g.co_roots_cap ? g.co_roots_cap * 2 : 16;
    // 调用点在 pyl_new_coroutine——不在 GC 周期内，失败直接抛预置 MemoryError 单例
    //（2026-11-25；此前 gc_realloc_fatal 打印+abort）。半建协程已整体清零，可被安全回收
    g.co_roots = (GCObject**)pyl_realloc_checked(vm, g.co_roots,
        (size_t)g.co_roots_cap * sizeof(GCObject*), (size_t)ncap * sizeof(GCObject*));
    g.co_roots_cap = ncap;
  }
  g.co_roots[g.co_roots_n++] = co;
}

// 【2026-11-22 结构化退役】gc_resume_touch/gc_suspend_touch 整体删除：去龄部分
// ——龄不再门控重扫（gc_mark_roots 永续重扫结构规则，Lua grayagain 同型），失去
// 存在意义；重灰部分——atomic 根重扫已全覆盖增量窗口内的 resume/栈写。235 族
// 三重补偿（本对函数 + B3 + 黑亦强制重灰）至此全部退役。

// P4 __del__ drain（gc_check/gc_full 入口，weak 回调之后）：pyl_pcall 吞错
//（CPython 同口径：终结器异常不外传不打印）。freeze 守卫（同 weak drain——freeze
// 窗内不跑用户代码）防重入；先清零计数
//（drain 中新入队转下轮——回调内 GC 被 freeze 屏蔽，实际不可能）
// 窗内零可抛点（2026-11-25）：① "__del__" 用预解析 del_str——窗内 pyl_str_c 会 intern，
//    strtab 扩容失败抛错即越过 freeze--；② 栈容量在 freeze++ 之前备好（同 weak drain）
void gc_drain_finalizers(VM& vm) {
  if (!vm.gc.finals_n || vm.gc.freeze) return;
  gc_ensure_del_str(vm);
  stack_ensure(vm, vm.co, vm.co->stack_top + 2);
  vm.gc.freeze++;
  uint32_t n = vm.gc.finals_n;
  Value* q = vm.gc.finals;
  vm.gc.finals_n = 0;
  vm.gc.finals = nullptr;
  vm.gc.finals_cap = 0;
  for (uint32_t i = 0; i < n; i++) {
    Value inst = q[i];
    if (!v_is_ptr(inst) || v_ptr(inst)->tt != T_INSTANCE) continue;
    Instance* in = (Instance*)v_ptr(inst);
    if (!in->type) continue;
    Value del = type_find_attr(vm, in->type, vm.gc.del_str);  // 预解析（入口已确保非空）
    if (del == VAL_UNDEF || !v_is_ptr(del)) continue;
    // 传不钉（2026-11-25）：inst/del 只作为实参传给 pyl_pcall（入口先压栈成根）——无需 pin
    Value out;
    pyl_pcall(vm, del, &inst, 1, &out);
  }
  vm.alloc_fn(vm.alloc_ud, q, 0, 0);  // 队列数组走 alloc_fn（2026-11-25 起与 finals_push 配对）
  q = nullptr;  // R12：规范 §8 释放后置空
  vm.gc.freeze--;
}

void gc_free_payload(VM& vm, GCObject* o) {
  if (o->tt >= T_COUNT)
    gc_registry_abort_forensic(vm, o, "free_payload", o->tt, "tt out of range: corrupt object");
  GcFreeFn f = g_gc_free[o->tt];
  if (!f) gc_registry_abort_forensic(vm, o, "free_payload", o->tt, "type not registered");
  f(vm, o);
}

// ---- 内置类型注册（③档集中式裁定：全部 29 tag 显式注册，枚举序；漏注册在分派点 abort）----
static void gc_register_builtins() {
  gc_register_type(T_STR,       "str",       gc_trav_none, gc_free_none);  // 柔性数组；驻留摘除走 sweep 特判
  gc_register_type(T_LIST,      "list",      gc_trav_list, gc_free_list);
  gc_register_type(T_DICT,      "dict",      gc_trav_dict, gc_free_dict);
  gc_register_type(T_TUPLE,     "tuple",     gc_trav_tuple, gc_free_none);  // items 内联于对象尾部
  gc_register_type(T_INT64,     "int64",     gc_trav_none, gc_free_none);  // 标量：无子引用/无裸资源
  gc_register_type(T_RANGE,     "range",     gc_trav_none, gc_free_none);  // 标量（三元组）
  gc_register_type(T_SLICE,     "slice",     gc_trav_none, gc_free_none);  // 标量
  gc_register_type(T_PROTO,     "proto",     gc_trav_proto, gc_free_proto);
  gc_register_type(T_FUNCTION,  "function",  gc_trav_function, gc_free_none);  // upvals 数组内联于对象尾部
  gc_register_type(T_NATIVE,    "native",    gc_trav_native, gc_free_none);
  gc_register_type(T_BOUND,     "bound",     gc_trav_bound, gc_free_none);
  gc_register_type(T_WRAPPER,   "wrapper",   gc_trav_wrapper, gc_free_none);
  gc_register_type(T_UPVAL,     "upvalue",   gc_trav_upval, gc_free_none);
  gc_register_type(T_TYPE,      "type",      gc_trav_type, gc_free_none);  // mro 数组内联于对象尾部
  gc_register_type(T_INSTANCE,  "instance",  gc_trav_instance, gc_free_none);
  gc_register_type(T_MODULE,    "module",    gc_trav_module, gc_free_none);
  gc_register_type(T_COROUTINE, "coroutine", gc_trav_coroutine, gc_free_coroutine);
  gc_register_type(T_ITER,      "iter",      gc_trav_iter, gc_free_none);
  gc_register_type(T_NATITER,   "natiter",   gc_trav_natiter, gc_free_none);  // 2026-11-28 迭代器语义轮
  gc_register_type(T_SUPER,     "super",     gc_trav_super, gc_free_none);
  gc_register_type(T_SET,       "set",       gc_trav_set, gc_free_none);
  gc_register_type(T_FILE,      "file",      gc_trav_file, gc_free_file);
  gc_register_type(T_REGEX,     "regex",     gc_trav_regex, gc_free_regex);
  gc_register_type(T_REMATCH,   "rematch",   gc_trav_rematch, gc_free_none);
  gc_register_type(T_DICTVIEW,  "dictview",  gc_trav_dictview, gc_free_none);
  gc_register_type(T_BIGINT,    "bigint",    gc_trav_none, gc_free_none);  // 肢柔性数组
  gc_register_type(T_BYTES,     "bytes",     gc_trav_none, gc_free_none);  // 内联柔性数组
  gc_register_type(T_BYTEARRAY, "bytearray", gc_trav_none, gc_free_bytearray);
  gc_register_type(T_CHANNEL,   "channel",   gc_trav_none, gc_free_channel);  // 句柄式：实体在 native 注册表
  gc_register_type(T_THREAD,    "thread",    gc_trav_none, gc_free_thread);
  gc_register_type(T_WEAKREF,   "weakref",   gc_trav_weakref, gc_free_weakref);  // v0.12
  gc_register_type(T_PLUGIN,    "plugin",    gc_trav_plugin, gc_free_plugin);   // loadlib v0.12：句柄式
  gc_register_type(T_DECIMAL,   "decimal",   gc_trav_none, gc_free_decimal);    // v0.15：系数在 mpd_t 内
  gc_register_type(T_DECCTX,    "decctx",    gc_trav_decctx, gc_free_none);     // v0.15：参数标量直存
  gc_register_type(T_U32STR,    "u32str",    gc_trav_none, gc_free_none);      // 2026-11-24 u32str 轮：内联 uint32 柔性数组
  gc_register_type(T_CSVDIALECT, "csvdialect", gc_trav_csvdialect, gc_free_none);  // 2026-11-24 csv 轮
  gc_register_type(T_CSVREADER,  "csvreader",  gc_trav_csvreader, gc_free_csvreader);
  gc_register_type(T_CSVWRITER,  "csvwriter",  gc_trav_csvwriter, gc_free_none);   // 拼行缓冲=局部 StrBuf（SbGuard），无裸资源
  gc_register_type(T_MAPPINGPROXY, "mappingproxy", gc_trav_mappingproxy, gc_free_none);  // typing 轮 3d-2：类 __dict__ 只读视图
  gc_register_type(T_MEMVIEW, "memview", gc_trav_memview, gc_free_memview);  // 本次轮：owner 挂根 + 导出计数归还
}

static void gc_ensure_registry() {
  // 进程级一次（C++11 magic static：多 universe 并发首调互斥；init 纯赋值不抛）
  static const bool done = (gc_register_builtins(), true);
  (void)done;
}

}  // namespace pyl


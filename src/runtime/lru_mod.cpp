// lru_mod.cpp — functools.lru_cache 原生内核（2026-11-28 批次5B-B8）。
// 真 LRU（对齐 CPython _functools._lru_cache_wrapper，用户裁定 2026-11-29）：命中 O(1)
// 摘挂重排到尾、有界淘汰摘头。键 = args 元组（有 kw 时追加排序后的 (名,值) 对、typed 时
// 追加实参类型）——与旧脚本版 _LruWrapper 的键构造逐点等价（差分对拍依据）。
// 调用路径：precall 的 T_LRU 分派进 lru_call（被调者仍是栈上 func_idx 槽——栈即根，
// map 插入/槽扩容的分配窗不悬垂）。方法面：cache_info / cache_clear / __wrapped__。

#include "../pyl.h"
#include "../nat_args.h"

namespace pyl {

namespace {

// 槽位数组扩容（×2，起 16）：vm.alloc_fn 托管（gc_free 同型释放）；Value 是位型 memcpy 安全
//（非搬移 GC；扩容点不是 GC 点）。失败抛 MemoryError，旧块完好
void lru_slots_grow(VM& vm, LruCache* c) {
  uint32_t nc = c->cap ? c->cap * 2 : 16;
  LruSlot* ns = (LruSlot*)pyl_realloc_checked(vm, c->slots, (size_t)c->cap * sizeof(LruSlot),
                                              (size_t)nc * sizeof(LruSlot));
  for (uint32_t i = c->cap; i < nc; i++) {  // 新段串进 free 链（头插；prev/next 是槽下标）
    ns[i].key = ns[i].val = VAL_UNDEF;
    ns[i].prev = -1;
    ns[i].next = c->free_head;
    if (c->free_head >= 0) ns[c->free_head].prev = (int32_t)i;
    c->free_head = (int32_t)i;
  }
  c->slots = ns;
  c->cap = nc;
}

// 摘挂：unlink(s) + 追加到尾。纯指针操作，无分配
void lru_unlink(LruCache* c, int32_t s) {
  LruSlot* S = &c->slots[s];
  if (S->prev >= 0) c->slots[S->prev].next = S->next; else c->head = S->next;
  if (S->next >= 0) c->slots[S->next].prev = S->prev; else c->tail = S->prev;
  S->prev = S->next = -2;  // -2 = 在用但未链接（瞬态）
}
void lru_link_tail(LruCache* c, int32_t s) {
  LruSlot* S = &c->slots[s];
  S->prev = c->tail;
  S->next = -1;
  if (c->tail >= 0) c->slots[c->tail].next = s; else c->head = s;
  c->tail = s;
}

// 键构造（调用方已确保 key 元组入保活表——跨 map 插入的分配窗）：
//   位置实参 [ + 排序后的 (名, 值) 对 ] [ + typed: 每实参的类型对象 ]
// kw 排序按键名字典序（strcmp；名字唯一无并列）
Value lru_make_key(VM& vm, uint32_t args_base, int nargs, Dict* kw, bool typed) {
  uint32_t nkw = (kw && kw->elive) ? kw->elive : 0;
  uint32_t extra = typed ? (uint32_t)nargs + nkw : 0;  // CPython：args 与 kw 值的类型都入键
  uint32_t klen = (uint32_t)nargs + (nkw ? 1 + 2 * nkw : 0) + extra;
  Tuple* t = (Tuple*)gc_alloc(vm, T_TUPLE, sizeof(Tuple) + (size_t)klen * sizeof(Value));
  t->len = klen;
  t->hash_ok = 0;
  t->hash = 0;
  VM& v = vm;
  Coroutine* co = v.co;
  for (int i = 0; i < nargs; i++) t->items[i] = co->stack[args_base + (uint32_t)i];
  if (nkw) {
    // CPython 3.15 C 内核同型（_functoolsmodule.c make_key）：kwargs 按 dict 插入序平铺
    //（不排序——旧纯 Python make_key 才排序；3.15 实测 g(1,k=9,m=8) 与 g(1,m=8,k=9)
    // 是两个条目），前置 kwd_mark 哨兵分隔 args 与 kwargs（防 (a,b) 撞 (a,kwd,b)）。
    // 哨兵 = VAL_UNDEF——用户值域不含内部未定义单例
    t->items[nargs] = VAL_UNDEF;  // kwd_mark
    uint32_t m = 0;
    for (uint32_t ei = 0; ei < kw->esize; ei++) {
      Entry& e = kw->entries[ei];
      if (e.k == VAL_UNDEF) continue;
      t->items[nargs + 1 + m * 2] = e.k;
      t->items[nargs + 2 + m * 2] = e.v;
      m++;
    }
  }
  if (typed) {  // CPython 同型：先 args 类型后 kw 值类型（dict 序）
    uint32_t w = nargs + (nkw ? 1 + 2 * nkw : 0);
    for (int i = 0; i < nargs; i++) t->items[w + (uint32_t)i] = pyl_type_of(vm, t->items[i]);
    if (!kw) return v_ptrv(t);  // typed 但无 kw（kw 可为 nullptr——空指针守卫）
    for (uint32_t ei = 0; ei < kw->esize; ei++) {
      Entry& e = kw->entries[ei];
      if (e.k == VAL_UNDEF) continue;
      t->items[w++] = pyl_type_of(vm, e.v);
    }
  }
  return v_ptrv(t);
}

}  // namespace

// precall 的 T_LRU 分派目标：func_idx 槽 = wrapper（栈根），实参自 func_idx+1
Value lru_call(VM& vm, uint32_t func_idx, int nargs, Dict* kw) {
  LruCache* c = (LruCache*)v_ptr(vm.co->stack[func_idx]);
  Value key = lru_make_key(vm, func_idx + 1, nargs, kw, c->typed != 0);
  gc_keep_push(vm, v_ptr(key));  // 键元组跨 map 插入分配窗（实例键 __hash__ 可重入）
  KeepRelease kr(vm);            // 本调用收尾放掉键（wrapper 自身经栈根）
  Value out;
  if (dict_get(vm, c->map, key, &out)) {
    int64_t slot;
    if (v_as_int64(vm, out, &slot) && slot >= 0 && (uint32_t)slot < c->cap &&
        c->slots[slot].key != VAL_UNDEF) {
      lru_unlink(c, (int32_t)slot);
      lru_link_tail(c, (int32_t)slot);  // 真 LRU：命中重排到尾
      c->hits++;
      return c->slots[slot].val;
    }
  }
  c->misses++;
  Value r = pyl_call_kw(vm, c->fn, vm.co->stack + func_idx + 1, (uint32_t)nargs, kw);
  if (v_is_ptr(r)) gc_keep_push(vm, v_ptr(r));  // 结果跨下方 map 插入窗
  // 淘汰（有界且满）：摘头 + map 删键。dict_del 可重入（实例键 __eq__）——淘汰槽的 key
  // 先入保活表再删
  if (c->maxsize >= 0 && c->count >= (uint64_t)c->maxsize && c->head >= 0) {
    int32_t victim = c->head;
    Value vkey = c->slots[victim].key;
    if (v_is_ptr(vkey)) gc_keep_push(vm, v_ptr(vkey));
    lru_unlink(c, victim);
    dict_del(vm, c->map, vkey);
    c->slots[victim].key = c->slots[victim].val = VAL_UNDEF;
    c->slots[victim].prev = -1;
    c->slots[victim].next = c->free_head;
    if (c->free_head >= 0) c->slots[c->free_head].prev = victim;
    c->free_head = victim;
    c->count--;
  }
  // 取空槽（无则扩容）
  int32_t slot = c->free_head;
  if (slot < 0) {
    lru_slots_grow(vm, c);
    slot = c->free_head;
  }
  c->free_head = c->slots[slot].next;
  if (c->free_head >= 0) c->slots[c->free_head].prev = -1;
  c->slots[slot].key = key;
  c->slots[slot].val = r;
  lru_link_tail(c, slot);
  c->count++;
  dict_set(vm, c->map, key, v_int48(slot));  // 槽下标恒 < 2^31（扩容 ×2 起 16，2^31 槽不可能）
  return r;
}

// ---- 模块工厂：_functools.lru_cache(fn, maxsize=128, typed=False) ----
static Value n_lru_make(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (nargs < 1) pyl_error(vm, EXC_TYPE, "lru_cache expects a function");
  int64_t maxsize = 128;
  if (nargs >= 2) {
    if (vm.co->stack[args_base + 1] == VAL_NONE) maxsize = -1;  // None = 无界（先于整型判定）
    else if (!v_as_int64(vm, vm.co->stack[args_base + 1], &maxsize))
      pyl_error(vm, EXC_TYPE, "maxsize must be an int or None");
  }
  bool typed = false;
  if (nargs >= 3) typed = pyl_truthy(vm, vm.co->stack[args_base + 2]);
  LruCache* c = (LruCache*)gc_alloc(vm, T_LRU, sizeof(LruCache));
  c->fn = vm.co->stack[args_base];
  c->maxsize = maxsize;
  c->typed = typed ? 1 : 0;
  c->hits = c->misses = 0;
  c->map = pyl_new_dict(vm);
  c->slots = nullptr;
  c->cap = c->count = 0;
  c->head = c->tail = c->free_head = -1;
  return v_ptrv(c);
}

static Value m_lru_cache_info(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base;
  (void)nargs;
  LruCache* c = (LruCache*)v_ptr(MSELF);
  Value kv[4] = {pyl_int(vm, (int64_t)c->hits), pyl_int(vm, (int64_t)c->misses),
                 pyl_int(vm, (int64_t)c->count), pyl_int(vm, c->maxsize)};
  return v_ptrv(pyl_new_tuple(vm, kv, 4));
}

static Value m_lru_cache_clear(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base;
  (void)nargs;
  LruCache* c = (LruCache*)v_ptr(MSELF);
  dict_clear(vm, c->map);
  for (uint32_t i = 0; i < c->cap; i++) {  // 全槽归还 free 链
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

void rt_register_lru(VM& vm) {
  reg_method(vm, PK_LRU, "cache_info", m_lru_cache_info);
  reg_method(vm, PK_LRU, "cache_clear", m_lru_cache_clear);
  // 类型对象在 runtime.cpp 建（new_prim_type 是那里的 static）；lru_cache 工厂挂
  // _functools 模块（模块本体在 stdlib.cpp 建于先——经 pyl_reg_native 补挂）
  Value fmv;
  if (dict_get_str(vm, vm.modules, pyl_str_c(vm, "_functools"), &fmv) && v_is_ptr(fmv) &&
      v_ptr(fmv)->tt == T_MODULE)
    pyl_reg_native(vm, ((Module*)v_ptr(fmv))->globals, "lru_cache", n_lru_make);
}

}  // namespace pyl

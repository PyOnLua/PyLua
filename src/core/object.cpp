// object.cpp — 对象构造器与值语义：容器、hash/eq/cmp、属性/下标/迭代协议。

#include "../pyl.h"
#include "strfind.h"
#include "thread_shared.h"
#include <vector>
#ifdef _WIN32
#include <io.h>           // _write（诊断输出）
#else
#include <unistd.h>
#define _write write
#endif

namespace pyl {

// 类对象上的 getset 属性与"静态类型"判定——定义在 pyl_getattr 之前
static bool type_getset_attr(VM& vm, Type* t, Str* name, Value* out);
static bool type_is_static(VM& vm, Type* t);

// 双下划线名粗筛：函数/类对象上的合成属性全是 dunder 名（最短 7 字节：__doc__、__mro__）。
static inline bool dunder_name(const Str* n, uint32_t minlen) {
  uint32_t need = minlen < 2 ? 2 : minlen;
  return n->len >= need && n->data[0] == '_' && n->data[1] == '_' &&
         n->data[n->len - 1] == '_' && n->data[n->len - 2] == '_';
}

static uint64_t mix64(uint64_t x) {  // splitmix64 finalizer
  x ^= x >> 30; x *= 0xBF58476D1CE4E5B9ull;
  x ^= x >> 27; x *= 0x94D049BB133111EBull;
  x ^= x >> 31;
  return x;
}

// ---------------- 数值 ----
Value pyl_int(VM& vm, int64_t i) {
  if (i_fits48(i)) return v_int48(i);
  Int64* o = (Int64*)gc_alloc(vm, T_INT64, sizeof(Int64));
  o->v = i;
  return v_ptrv(o);
}
Value pyl_float(VM& vm, double d) { (void)vm; return v_dblv(d); }

bool v_as_int64(VM& vm, Value v, int64_t* out) {
  (void)vm;
  if (v_is_int(v)) { *out = v_int(v); return true; }
  if (v == VAL_TRUE) { *out = 1; return true; }
  if (v == VAL_FALSE) { *out = 0; return true; }
  if (v_is_ptr(v) && v_ptr(v)->tt == T_INT64) { *out = ((Int64*)v_ptr(v))->v; return true; }
  return false;
}
bool v_is_int_kind(VM& vm, Value v) {
  if (v_is_bigint(v)) return true;
  int64_t t;
  return v_as_int64(vm, v, &t);
}
double v_as_double(VM& vm, Value v) {
  if (v_is_double(v)) return v_dbl(v);
  int64_t i;
  if (v_as_int64(vm, v, &i)) return (double)i;
  if (v_is_bigint(v)) return bi_to_double(vm, (BigInt*)v_ptr(v));  // 超界抛 OverflowError
  return 0.0;
}
// 受检版：非数值返回 false、不写 out。
bool v_as_double_chk(VM& vm, Value v, double* out) {
  if (v_is_double(v)) { *out = v_dbl(v); return true; }
  int64_t i;
  if (v_as_int64(vm, v, &i)) { *out = (double)i; return true; }
  if (v_is_bigint(v)) { *out = bi_to_double(vm, (BigInt*)v_ptr(v)); return true; }  // 超界抛 OverflowError
  return false;
}
static bool v_is_num(Value v) {
  if (v_is_double(v) || v_is_int(v) || v == VAL_TRUE || v == VAL_FALSE) return true;
  if (!v_is_ptr(v)) return false;
  return v_ptr(v)->tt == T_INT64 || v_ptr(v)->tt == T_BIGINT;
}

// ---------------- UTF-8 ----
// 唯一容错实现见 pyl.h: pyl_utf8_decode_tolerant（与 codec.cpp:utf8_get 共用）。
static inline uint32_t utf8_decode(const char* p, const char* end, uint32_t* adv) {
  return pyl_utf8_decode_tolerant(p, end, adv);
}
static uint32_t str_cplen_slow(Str* s) {
  if (s->h.marked & GC_ASCII) return s->len;  // 建串时已判位：全 ASCII → 字节数==码点数
  // ASCII 快路径：无高位字节时字节数即码点数（常见热点）
  uint32_t n = s->len;
  const char* p = s->data;
  for (uint32_t i = 0; i < n; i++)
    if ((unsigned char)p[i] >= 0x80) goto slow;
  return n;
slow:
  {
    uint32_t cnt = 0;
    const char* q = s->data, * e = s->data + s->len;
    while (q < e) {
      uint32_t adv;
      utf8_decode(q, e, &adv);
      q += adv;
      cnt++;
    }
    return cnt;
  }
}

// ---------------- str 码点位置侧表（_enable_side_table 显式 opt-in） ----------------
// 开放寻址表（键 = Str*；空 = nullptr，墓碑 = (Str*)1），模式同 gc uid 侧表。
// 非 GC 根：条目在 Str 死亡时由 gc_note_dead -> pyl_str_pos_erase 删除；
// 表与 offs 都经 vm.alloc_fn 分配；offs 计入 vm.gc.payload_bytes。
static constexpr uintptr_t STR_POS_TOMB = 1;
static inline uint64_t str_pos_hash(const Str* s) {
  uint64_t h = (uint64_t)((uintptr_t)s >> 4) * 0x9E3779B97F4A7C15ull;
  h ^= h >> 29;
  return h;
}
static inline size_t str_pos_offs_bytes(uint32_t cplen) {
  return ((size_t)cplen + 1) * sizeof(uint32_t);
}
static StrPosEnt* str_pos_slot(VM& vm, Str* s, bool* found) {
  *found = false;
  if (!vm.str_pos || !vm.str_pos_cap) return nullptr;
  const uint32_t cap = vm.str_pos_cap;
  if ((cap & (cap - 1u)) != 0 || cap > (1u << 28)) return nullptr;
  const uint32_t mask = cap - 1;
  uint32_t i = (uint32_t)(str_pos_hash(s) & mask);
  StrPosEnt* tomb = nullptr;
  for (uint32_t steps = 0; steps < cap; steps++) {
    StrPosEnt* e = &vm.str_pos[i];
    if (!e->s) return tomb ? tomb : e;
    if ((uintptr_t)e->s == STR_POS_TOMB) {
      if (!tomb) tomb = e;
    } else if (e->s == s) {
      *found = true;
      return e;
    }
    i = (i + 1) & mask;
  }
  *found = false;
  return tomb;
}
__attribute__((noinline)) static bool str_pos_rehash_to(VM& vm, uint32_t ncap) {
  StrPosEnt* ne = (StrPosEnt*)vm.alloc_fn(vm.alloc_ud, nullptr, 0,
                                          (size_t)ncap * sizeof(StrPosEnt));
  if (!ne) return false;
  memset(ne, 0, (size_t)ncap * sizeof(StrPosEnt));
  const uint32_t mask = ncap - 1;
  for (uint32_t i = 0; i < vm.str_pos_cap; i++) {
    StrPosEnt& old = vm.str_pos[i];
    if (!old.s || (uintptr_t)old.s == STR_POS_TOMB) continue;
    uint32_t j = (uint32_t)(str_pos_hash(old.s) & mask);
    while (ne[j].s) j = (j + 1) & mask;
    ne[j] = old;
  }
  if (vm.str_pos) {
    vm.alloc_fn(vm.alloc_ud, vm.str_pos,
                (size_t)vm.str_pos_cap * sizeof(StrPosEnt), 0);
  }
  vm.str_pos = ne;
  vm.str_pos_cap = ncap;
  vm.str_pos_tomb = 0;
  return true;
}
// 预留 1 个可插入槽，保证插入阶段不分配、不失败。
static bool str_pos_make_room(VM& vm, uint32_t add) {
  const uint64_t used = (uint64_t)vm.str_pos_n + vm.str_pos_tomb + add;
  if (vm.str_pos_cap && used * 2 <= (uint64_t)vm.str_pos_cap) return true;
  const uint64_t live = (uint64_t)vm.str_pos_n + add;
  if (vm.str_pos_cap && vm.str_pos_tomb && live * 2 <= (uint64_t)vm.str_pos_cap)
    return str_pos_rehash_to(vm, vm.str_pos_cap);  // 墓碑主导：同容量重哈希
  uint32_t ncap = vm.str_pos_cap ? vm.str_pos_cap : 64;
  while (live * 2 > (uint64_t)ncap) {
    if (ncap >= 0x40000000u) return false;
    ncap *= 2;
  }
  if (ncap >= 0x40000000u && live * 2 > (uint64_t)ncap) return false;
  return str_pos_rehash_to(vm, ncap);
}
static bool str_pos_insert(VM& vm, Str* s, uint64_t uid, uint32_t cplen, uint32_t* offs) {
  bool found = false;
  StrPosEnt* e = str_pos_slot(vm, s, &found);
  if (!e) {
    vm.alloc_fn(vm.alloc_ud, offs, str_pos_offs_bytes(cplen), 0);
    return false;
  }
  if (found) {
    // 同地址旧条目（理论上死亡时已删；防御地址复用残留）：释放旧 offs 后替换
    if (e->offs) {
      const size_t oldb = str_pos_offs_bytes(e->cplen);
      gc_payload_sub(vm, oldb);
      if (vm.str_pos_bytes >= oldb) vm.str_pos_bytes -= oldb; else vm.str_pos_bytes = 0;
      vm.alloc_fn(vm.alloc_ud, e->offs, oldb, 0);
    }
    e->uid = uid;
    e->cplen = cplen;
    e->offs = offs;
    return true;
  }
  if ((uintptr_t)e->s == STR_POS_TOMB) vm.str_pos_tomb--;
  e->s = s;
  e->uid = uid;
  e->cplen = cplen;
  e->offs = offs;
  vm.str_pos_n++;
  return true;
}

bool pyl_str_pos_enable(VM& vm, Str* s) {
  if (!s) return false;
  if (s->h.marked & GC_STR_SIDE) return true;  // 幂等
  if (s->h.marked & GC_ASCII) return false;
  if (s->len < STR_POS_MIN_BYTES) return false;
  if (str_bytes_are_ascii(s->data, s->len)) return false;

  const uint32_t cplen = str_cplen_slow(s);
  const size_t bytes = str_pos_offs_bytes(cplen);
  if (bytes / sizeof(uint32_t) != (size_t)cplen + 1) {
    vm.gc.oom_pending = 1;
    pyl_throw_oom(vm, bytes);
  }
  const uint64_t uid = gc_obj_uid(vm, (GCObject*)s);
  if (!str_pos_make_room(vm, 1)) {
    vm.gc.oom_pending = 1;
    pyl_throw_oom(vm, sizeof(StrPosEnt));
  }
  uint32_t* offs = (uint32_t*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, bytes);
  if (!offs) {
    vm.gc.oom_pending = 1;
    pyl_throw_oom(vm, bytes);
  }
  const char* p = s->data;
  const char* end = s->data + s->len;
  for (uint32_t i = 0; i < cplen; i++) {
    offs[i] = (uint32_t)(p - s->data);
    uint32_t adv;
    utf8_decode(p, end, &adv);
    p += adv;
  }
  offs[cplen] = s->len;
  if (!str_pos_insert(vm, s, uid, cplen, offs)) {
    vm.gc.oom_pending = 1;
    pyl_throw_oom(vm, bytes);  // insert 内部已释放 offs；不置位
  }
  s->h.marked |= GC_STR_SIDE;
  // 侧表键是 Str* 地址：可搬年轻串启用侧表后固定地址（不迁移侧表，复杂度低且收益低）。
  if (vm.gc.heap) vm.gc.heap->pin_forever((GCObject*)s);
  gc_payload_add(vm, bytes);
  vm.str_pos_bytes += bytes;
  return true;
}

void pyl_str_pos_erase(VM& vm, Str* s) {
  if (!vm.str_pos || !vm.str_pos_cap || !s) return;
  bool found = false;
  StrPosEnt* e = str_pos_slot(vm, s, &found);
  if (!found || !e) return;
  if (e->offs) {
    const size_t bytes = str_pos_offs_bytes(e->cplen);
    gc_payload_sub(vm, bytes);
    if (vm.str_pos_bytes >= bytes) vm.str_pos_bytes -= bytes; else vm.str_pos_bytes = 0;
    vm.alloc_fn(vm.alloc_ud, e->offs, bytes, 0);
    e->offs = nullptr;
  }
  e->s = (Str*)STR_POS_TOMB;
  e->uid = 0;
  e->cplen = 0;
  if (vm.str_pos_n) vm.str_pos_n--;
  vm.str_pos_tomb++;
}

void pyl_str_pos_clear(VM& vm) {
  if (vm.str_pos) {
    for (uint32_t i = 0; i < vm.str_pos_cap; i++) {
      StrPosEnt& e = vm.str_pos[i];
      if (!e.s || (uintptr_t)e.s == STR_POS_TOMB) continue;
      if (e.offs) {
        const size_t bytes = str_pos_offs_bytes(e.cplen);
        gc_payload_sub(vm, bytes);
        vm.alloc_fn(vm.alloc_ud, e.offs, bytes, 0);
        e.offs = nullptr;
      }
    }
    vm.alloc_fn(vm.alloc_ud, vm.str_pos,
                (size_t)vm.str_pos_cap * sizeof(StrPosEnt), 0);
  }
  vm.str_pos = nullptr;
  vm.str_pos_cap = 0;
  vm.str_pos_n = 0;
  vm.str_pos_tomb = 0;
  vm.str_pos_bytes = 0;
}

const uint32_t* pyl_str_pos_offsets(VM& vm, Str* s) {
  if (!s || !(s->h.marked & GC_STR_SIDE)) return nullptr;
  bool found = false;
  StrPosEnt* e = str_pos_slot(vm, s, &found);
  return (found && e) ? e->offs : nullptr;
}

uint32_t pyl_str_cplen_vm(VM& vm, Str* s) {
  if (!(s->h.marked & GC_STR_SIDE)) return str_cplen_slow(s);
  bool found = false;
  StrPosEnt* e = str_pos_slot(vm, s, &found);
  if (found && e) return e->cplen;
#ifdef PYLUA_APICHECK
  fprintf(stderr, "[apicheck] str_pos: GC_STR_SIDE set but entry missing for %p\n", (void*)s);
  abort();
#endif
  return str_cplen_slow(s);  // release 防御性回退
}

uint32_t pyl_str_cp_to_byte_vm(VM& vm, Str* s, uint32_t cps) {
  if (s->h.marked & GC_STR_SIDE) {
    bool found = false;
    StrPosEnt* e = str_pos_slot(vm, s, &found);
    if (found && e && e->offs) return cps < e->cplen ? e->offs[cps] : s->len;
  }
  return pyl_str_cp_to_byte(s, cps);
}

void pyl_str_pos_check(VM& vm) {
#ifdef PYLUA_APICHECK
  auto fail = [](const char* what, const void* p) {
    fprintf(stderr, "[apicheck] str_pos check failed: %s (%p)\n", what, p);
    abort();
  };
  const uint32_t cap = vm.str_pos_cap;
  if (!cap) {
    if (vm.str_pos || vm.str_pos_n || vm.str_pos_tomb || vm.str_pos_bytes)
      fail("empty table with nonzero state", nullptr);
    return;
  }
  if (!vm.str_pos) fail("cap nonzero but table null", nullptr);
  if ((cap & (cap - 1u)) != 0 || cap > (1u << 28)) fail("cap not power of two", nullptr);
  if ((uint64_t)(vm.str_pos_n + vm.str_pos_tomb) * 2 > (uint64_t)cap)
    fail("load > 50%", nullptr);
  uint32_t live = 0, tomb = 0;
  size_t bytes = 0;
  for (uint32_t i = 0; i < cap; i++) {
    StrPosEnt& e = vm.str_pos[i];
    if (!e.s) continue;
    if ((uintptr_t)e.s == STR_POS_TOMB) { tomb++; continue; }
    live++;
    Str* s = e.s;
    if (s->h.tt != T_STR) fail("entry key not str", s);
    if (!(s->h.marked & GC_STR_SIDE)) fail("entry key flag clear", s);
    if (!e.offs) fail("entry offs null", s);
    if (e.uid == 0) fail("entry uid zero", s);
    if (e.uid != gc_obj_uid_peek(vm, (GCObject*)s)) fail("entry uid mismatch", s);
    if (e.cplen != str_cplen_slow(s)) fail("entry cplen mismatch", s);
    if (e.offs[0] != 0) fail("offs[0] != 0", s);
    if (e.offs[e.cplen] != s->len) fail("offs[cplen] != len", s);
    const char* p = s->data, * end = s->data + s->len;
    for (uint32_t k = 0; k < e.cplen; k++) {
      uint32_t adv;
      utf8_decode(p, end, &adv);
      if (e.offs[k] != (uint32_t)(p - s->data) || e.offs[k + 1] <= e.offs[k] ||
          e.offs[k + 1] - e.offs[k] != adv)
        fail("offs invalid / not boundary", s);
      p += adv;
    }
    if (p != end) fail("offs did not cover data", s);
    bytes += str_pos_offs_bytes(e.cplen);
  }
  if (live != vm.str_pos_n) fail("n mismatch", nullptr);
  if (tomb != vm.str_pos_tomb) fail("tomb mismatch", nullptr);
  if (bytes != vm.str_pos_bytes) fail("str_pos_bytes mismatch", nullptr);
  struct CheckCtx { VM* vm; uint32_t flagged; bool bad; };
  CheckCtx ctx{&vm, 0, false};
  if (vm.gc.heap) {
    vm.gc.heap->for_each_object(
        [](void* p, GCObject* o) {
          CheckCtx* c = (CheckCtx*)p;
          if (!o || o->tt != T_STR) return;
          Str* s = (Str*)o;
          if (!(s->h.marked & GC_STR_SIDE)) return;
          c->flagged++;
          bool found = false;
          StrPosEnt* e = str_pos_slot(*c->vm, s, &found);
          if (!found || !e || e->s != s) c->bad = true;
        },
        &ctx);
  }
  if (ctx.bad) fail("flagged Str without entry", nullptr);
  if (ctx.flagged != live) fail("flagged count != entries", nullptr);
#else
  (void)vm;
#endif
}

// ---------------- 容器构造 ----
static inline bool list_items_inline(const List* l) {
  return l->items == (const Value*)l->inline_items;
}
// 扩容统一入口：内联缓冲不能 realloc——新块 + 拷贝；否则常规 realloc。
static void list_grow(VM& vm, List* l, uint32_t nc) {
  if (nc <= l->cap) return;
  size_t old_b = list_items_inline(l) ? 0 : (size_t)l->cap * sizeof(Value);
  Value* nb = nullptr;
  if (list_items_inline(l)) {
    nb = (Value*)gc_block_alloc_checked(vm, (size_t)nc * sizeof(Value));
    if (l->size) memcpy(nb, l->inline_items, (size_t)l->size * sizeof(Value));
  } else {
    nb = (Value*)gc_block_grow_checked(vm, l->items, (size_t)l->cap * sizeof(Value),
                                       (size_t)nc * sizeof(Value));
  }
  l->items = nb;
  l->cap = nc;
  gc_payload_add(vm, (size_t)nc * sizeof(Value) - old_b);
}
List* pyl_new_list_tmp(VM& vm) {
  List* l = (List*)gc_alloc_tmp(vm, T_LIST, sizeof(List));
  l->items = l->inline_items; l->size = 0; l->cap = 4;
  return l;
}
List* pyl_new_list(VM& vm) {
  // 精确根：返回未根对象；调用方写入扫描区/RootScope 后才能跨 safepoint。
  return pyl_new_list_tmp(vm);
}

// ---------------- Instance 扩展块（payload/host/host_type 惰性外置） ----------------
InstanceExt* inst_ensure_ext(VM& vm, Instance* in) {
  if (inst_has_ext(in)) return in->ext;
  InstanceExt* e = (InstanceExt*)gc_block_alloc(vm, sizeof(InstanceExt));
  if (!e) {
    vm.gc.oom_pending = 1;
    pyl_throw_oom(vm, sizeof(InstanceExt));
  }
  e->payload = VAL_UNDEF;
  e->host = nullptr;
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
void inst_set_payload(VM& vm, Instance* in, Value v) {
  InstanceExt* e = inst_ensure_ext(vm, in);
  e->payload = v;
  gc_barrier(vm, (GCObject*)in, v);
}
void inst_set_host_type(VM& vm, Instance* in, Type* t) {
  InstanceExt* e = inst_ensure_ext(vm, in);
  e->host_type = t;
  if (t) gc_barrier(vm, (GCObject*)in, v_ptrv(t));
}
bool pyl_has_lazy_traceback(const Instance* in) {
  return in && inst_has_ext(in) && in->ext && in->ext->tb_lazy;
}
void pyl_discard_lazy_traceback(VM& vm, Instance* in) {
  if (!in || !inst_has_ext(in) || !in->ext) return;
  InstanceExt* e = in->ext;
  if (e->tb_frames) {
    vm.alloc_fn(vm.alloc_ud, e->tb_frames, (size_t)e->tb_n * sizeof(TbFrame), 0);
    e->tb_frames = nullptr;
  }
  e->tb_n = 0;
  e->tb_lazy = 0;
  e->tb_prefix = VAL_NONE;
}
void inst_free_ext(VM& vm, Instance* in) {
  if (!inst_has_ext(in)) return;
  pyl_discard_lazy_traceback(vm, in);
  gc_payload_sub(vm, sizeof(InstanceExt));
  gc_block_free(vm, in->ext, sizeof(InstanceExt));
  in->ext = nullptr;
  in->slot_cap &= ~INST_EXT_BIT;
}
// shape 槽扩容：首次从 inline_slots 开始（cap=4），超过 4 才外置；内联段不计 payload/不走池。
void inst_slots_reserve(VM& vm, Instance* in, uint32_t need) {
  uint32_t cap = inst_cap(in);
  if (in->slots && need <= cap) return;
  if (!in->slots) {  // 首次：用内联槽（未写槽必须是 VAL_UNDEF，否则物化/读取会看到垃圾）
    for (uint32_t i = 0; i < 4; i++) in->inline_slots[i] = VAL_UNDEF;
    in->slots = in->inline_slots;
    inst_set_cap(in, 4);
    cap = 4;
    if (need <= 4) return;
  }
  bool was_inline = inst_slots_inline(in);
  uint32_t ncap = cap ? cap : 4;
  while (ncap < need) ncap *= 2;
  Value* ns = nullptr;
  if (was_inline) {
    ns = (Value*)gc_block_alloc_checked(vm, (size_t)ncap * sizeof(Value));
    for (uint32_t i = 0; i < cap; i++) ns[i] = in->inline_slots[i];
  } else {
    ns = (Value*)gc_block_grow_checked(vm, in->slots, (size_t)cap * sizeof(Value),
                                       (size_t)ncap * sizeof(Value));
  }
  for (uint32_t i = cap; i < ncap; i++) ns[i] = VAL_UNDEF;
  in->slots = ns;
  inst_set_cap(in, ncap);
  gc_payload_add(vm, (size_t)(was_inline ? ncap : (ncap - cap)) * sizeof(Value));
}
void list_push(VM& vm, List* l, Value v) {
  if (l->size == l->cap) {
    if (l->cap >= 0x40000000u) pyl_error(vm, EXC_OVERFLOW, "list capacity overflow");
    uint32_t nc = l->cap ? l->cap * 2 : 8;
    list_grow(vm, l, nc);
  }
  l->items[l->size++] = v;
  gc_barrier_chunk(vm, (GCObject*)l, (l->size - 1u) >> 6, v);
}
void list_reserve(VM& vm, List* l, uint32_t need) {
  list_grow(vm, l, need);
}
// 原位批量追加（l += list/tuple、extend(list/tuple)、[*y]）
void list_extend_bulk(VM& vm, List* l, Value src) {
  GCObject* so = v_ptr(src);
  auto src_of = [&]() -> const Value* {
    return so->tt == T_LIST ? ((List*)so)->items : ((Tuple*)so)->items;
  };
  uint32_t n = so->tt == T_LIST ? ((List*)so)->size : ((Tuple*)so)->len;
  if (!n) return;
  if ((uint64_t)l->size + n > 0x7FFFFFFFu)
    pyl_error(vm, EXC_OVERFLOW, "list extend overflow");
  uint32_t need = l->size + n;
  if (need > l->cap) {  // 倍增：循环 l += [x] 不能每轮精确 realloc 退化成 O(N^2)
    uint32_t nc = l->cap ? l->cap : 8;
    while (nc < need && nc < 0x40000000u) nc *= 2;
    if (nc < need) nc = need;
    list_reserve(vm, l, nc);
  }
  const Value* sp = src_of();
  const uint32_t base = l->size;
  Value* dst = l->items + base;
  memcpy(dst, sp, (size_t)n * sizeof(Value));
  l->size = base + n;
  for (uint32_t i = 0; i < n; i++)
    gc_barrier_chunk(vm, (GCObject*)l, (base + i) >> 6, dst[i]);
}
Tuple* pyl_new_tuple(VM& vm, const Value* items, uint32_t n) {
  if (n == 0 && vm.empty_tuple) return vm.empty_tuple;  // 全局只读单例（CPython 同型）
  Tuple* t = (Tuple*)gc_alloc(vm, T_TUPLE, sizeof(Tuple) + n * sizeof(Value));
  t->len = n; t->hash_ok = 0; t->hash = 0;
  if (n) {
    memcpy(t->items, items, n * sizeof(Value));
    // 元组可能以 OLD 出生（GCS_SWEEP/禁搬窗/超大）：拷贝后补 OLD→幼年屏障（审计-11 C2）
    if (!gc_is_young_object(vm, (GCObject*)t))
      for (uint32_t i = 0; i < n; i++) gc_barrier(vm, (GCObject*)t, t->items[i]);
  }
  return t;
}
// 半建元组（deserialize 用）：len=0 返回，调用方逐项填 items 后再置 len=n。
// 半建窗内 len=0，traverse 不会读到未初始化槽；分配失败/异常由入口 gc.freeze 收口。
Tuple* pyl_new_tuple_n(VM& vm, uint32_t n) {
  if (n == 0 && vm.empty_tuple) return vm.empty_tuple;
  Tuple* t = (Tuple*)gc_alloc(vm, T_TUPLE, sizeof(Tuple) + (size_t)n * sizeof(Value));
  t->len = 0;
  t->hash_ok = 0;
  t->hash = 0;
  return t;
}
Dict* pyl_new_dict_tmp(VM& vm) {
  Dict* d = (Dict*)gc_alloc_tmp(vm, T_DICT, sizeof(Dict));
  d->entries = nullptr; d->index = nullptr;
  d->ecap = d->esize = d->elive = d->icap = d->dead = 0;
  d->head = 0;
  d->gen = 0;
  d->version = 0;
  d->generic = 0;
  d->key_bloom = 0;
  return d;
}
Dict* pyl_new_dict(VM& vm) {
  // 精确根：返回未根对象（见 pyl_new_list）。
  return pyl_new_dict_tmp(vm);
}
// 非移动老年代 dict：宿主/引擎长期裸 Dict* 缓存（Engine::env_/roots_ 等）。
Dict* pyl_new_dict_old(VM& vm) {
  Dict* d = (Dict*)gc_alloc_old(vm, T_DICT, sizeof(Dict));
  d->entries = nullptr; d->index = nullptr;
  d->ecap = d->esize = d->elive = d->icap = d->dead = 0;
  d->head = 0;
  d->gen = 0;
  d->version = 0;
  d->generic = 0;
  d->key_bloom = 0;
  return d;
}
Range* pyl_new_range(VM& vm, int64_t a, int64_t b, int64_t step) {
  if (step == 0) pyl_error(vm, EXC_VALUE, "range() arg 3 must not be zero");
  Range* r = (Range*)gc_alloc(vm, T_RANGE, sizeof(Range));
  r->start = a; r->stop = b; r->step = step;
  return r;
}
static uint64_t range_count(Range* r) {
  // 跨度与元素数按 128 位算
  __int128 span = r->step > 0 ? (__int128)r->stop - r->start : (__int128)r->start - r->stop;
  if (span <= 0) return 0;
  __int128 d = r->step > 0 ? r->step : -(__int128)r->step;
  return (uint64_t)((span + d - 1) / d);
}
// 长度是 uint64（range 可到 2^64）：放得下 i64 给 int，否则升 bigint——不再强转成负数
Value pyl_len_val(VM& vm, uint64_t n) {
  return n <= (uint64_t)INT64_MAX ? pyl_int(vm, (int64_t)n) : v_ptrv(bi_from_u64(vm, n));
}
Slice* pyl_new_slice(VM& vm, Value start, Value stop, Value step) {
  Slice* s = (Slice*)gc_alloc(vm, T_SLICE, sizeof(Slice));
  s->start = start; s->stop = stop; s->step = step;
  // Slice 可搬：GCS_SWEEP/禁搬窗以 OLD 出生时，三分量（任意脚本值）须补屏障
  gc_barrier(vm, (GCObject*)s, start);
  gc_barrier(vm, (GCObject*)s, stop);
  gc_barrier(vm, (GCObject*)s, step);
  return s;
}

// ---------------- set / frozenset ----
// 条目复用 Dict 键空间（值恒 None）：保插入序、迭代失效语义与 dict 一致
Set* pyl_new_set_tmp(VM& vm, bool frozen) {
  Set* s = (Set*)gc_alloc_tmp(vm, T_SET, sizeof(Set));
  s->items = nullptr;
  s->frozen = frozen ? 1 : 0;
  s->items = pyl_new_dict_tmp(vm);  // 内部条目块经 s 可达，不单独入根
  // Set 可搬：GCS_SWEEP/禁搬窗以 OLD 出生时，条目字典为幼年 → 补 OLD→幼年屏障
  gc_barrier(vm, (GCObject*)s, v_ptrv(s->items));
  return s;
}
Set* pyl_new_set(VM& vm, bool frozen) {
  // 精确根：返回未根对象（见 pyl_new_list）。
  return pyl_new_set_tmp(vm, frozen);
}
bool set_add(VM& vm, Handle<Set> hs, Value v) {
  if (hs->frozen)
    pyl_error(vm, EXC_ATTRIBUTE, "'frozenset' object has no attribute 'add'");
  return dict_add_if_absent(vm, ::pyl::root_arg(vm, hs->items), v, VAL_NONE);
}
bool set_has(VM& vm, Handle<Set> hs, Value v) {
  Value out;
  return dict_get(vm, ::pyl::root_arg(vm, hs->items), v, &out);
}
File* pyl_new_file(VM& vm, FILE* fp, bool writable, bool binary, Str* enc, Str* errs,
                   Str* name, Str* mode_s) {
  File* f = (File*)gc_alloc(vm, T_FILE, sizeof(File));
  f->fp = fp;
  f->writable = writable ? 1 : 0;
  f->closed = 0;
  f->binary = binary ? 1 : 0;
  f->enc = enc;
  f->errs = errs;  // GC 引用（gc.cpp mark T_FILE 挂根）
  f->std = 0;
  f->name = name;
  f->mode_s = mode_s;
  f->rbuf_on = 0;
  f->rbuf_len = 0;
  f->rbuf_pos = 0;
  return f;
}

FILE* file_stream(VM& vm, File* f) {
  if (f->std == 1) return vm.out;
  if (f->std == 2) return vm.errout;
  if (f->std == 3) return vm.in ? vm.in : stdin;
  return f->fp;
}

DictView* pyl_new_dictview(VM& vm, Dict* d, uint8_t kind) {
  DictView* v = (DictView*)gc_alloc(vm, T_DICTVIEW, sizeof(DictView));
  v->d = d;
  v->kind = kind;
  gc_barrier(vm, (GCObject*)v, v_ptrv(d));  // OLD 视图 → 幼年源字典（审计-11 C2）
  return v;
}

// 类 __dict__ 的只读视图（typing 轮 3d-2）。
MappingProxy* pyl_new_mappingproxy(VM& vm, Dict* d) {
  MappingProxy* m = (MappingProxy*)gc_alloc(vm, T_MAPPINGPROXY, sizeof(MappingProxy));
  m->d = d;
  gc_barrier(vm, (GCObject*)m, v_ptrv(d));  // 同上
  return m;
}

// ---------------- memoryview（本次轮） ----
// 1 维 'B' 视图。
MemView* pyl_new_memview(VM& vm, Value owner) {
  GCObject* o = v_ptr(owner);
  const uint8_t* d = nullptr;  // R12
  uint32_t n;
  uint8_t ro;
  uint32_t itemsize = 1;
  uint8_t fmt = 'B';
  if (o->tt == T_BYTES) {
    Bytes* b = (Bytes*)o;
    d = (const uint8_t*)b->data;
    n = b->len;
    ro = 1;
    // 视图 data 指针指向 bytes 内联数据：可搬年轻 bytes 被借出期间固定地址。
    if (vm.gc.heap) vm.gc.heap->pin_forever(o);
  } else if (o->tt == T_ARRAY) {
    Array* a = (Array*)o;
    d = a->data;
    n = a->size;
    ro = 0;
    itemsize = arr_itemsize(a);
    fmt = (uint8_t)arr_typecode_char(a);
  } else if (o->tt == T_SHARED) {
    SharedObj* s = (SharedObj*)o;
    if (s->kind == SHARED_KIND_QUEUE)
      pyl_error(vm, EXC_TYPE, "memoryview() does not accept a Queue block; use reserve()/acquire()");
    if (s->kind == SHARED_KIND_MAP)
      pyl_error(vm, EXC_TYPE, "memoryview() does not accept a SharedMap block");
    d = s->data;
    n = s->len;
    ro = 0;
    if (s->kind == SHARED_KIND_ARRAY) {
      itemsize = mv_itemsize_of(s->tc);
      fmt = s->tc;
    }
  } else {
    ByteArray* b = (ByteArray*)o;
    if (b->data == b->inline_data) {
      // 内联缓冲随 ByteArray 搬迁，导出前先外置到稳定堆块（视图 data 指针必须地址恒定）
      uint32_t nc = b->cap ? b->cap : BYTEARRAY_INLINE_CAP;
      uint8_t* nb = (uint8_t*)gc_block_alloc_checked(vm, nc);
      if (b->size) memcpy(nb, b->inline_data, b->size);
      b->data = nb;
      b->cap = nc;
      gc_payload_add(vm, nc);
    }
    d = b->data;
    n = b->size;
    ro = 0;
  }
  MemView* m = (MemView*)gc_alloc(vm, T_MEMVIEW, sizeof(MemView) + 2 * sizeof(int64_t));
  m->owner = owner;
  // 视图可能以 OLD 出生（GCS_SWEEP/禁搬窗）：owner 为幼年 ByteArray/Array 时须入记忆集
  gc_barrier(vm, (GCObject*)m, owner);
  m->data = d;
  m->hash = 0;
  m->len = n;
  m->itemsize = itemsize;
  m->ndim = 1;
  m->fmt = fmt;
  m->at_prefix = 0;
  m->readonly = ro;
  m->released = 0;
  m->hash_ok = 0;
  m->contig = 3;  // C|F（1 维 stride==itemsize 判据恒真，空视图同）
  mv_shape(m)[0] = (int64_t)n;
  mv_strides(m)[0] = (int64_t)itemsize;
  if (o->tt == T_BYTEARRAY) ((ByteArray*)o)->exports++;
  else if (o->tt == T_ARRAY) ((Array*)o)->exports++;
  return m;
}

// thread_shared：memoryview 零拷贝视图（owner=SharedObj 保活；region 定长不搬不移）
static Value shared_make_view(VM& vm, Value block, const uint8_t* data, uint32_t count,
                              uint32_t itemsize, uint8_t fmt, int64_t step, uint8_t readonly) {
  __int128 sst = (__int128)step * (__int128)itemsize;
  if (sst > INT64_MAX || sst < INT64_MIN)
    pyl_error(vm, EXC_OVERFLOW, "thread_shared view stride overflow");
  MemView* m = (MemView*)gc_alloc(vm, T_MEMVIEW, sizeof(MemView) + 2 * sizeof(int64_t));
  m->owner = block;
  gc_barrier(vm, (GCObject*)m, block);
  m->data = data;
  m->hash = 0;
  m->len = count;
  m->itemsize = itemsize;
  m->ndim = 1;
  m->fmt = fmt;
  m->at_prefix = 0;
  m->readonly = readonly;
  m->released = 0;
  m->hash_ok = 0;
  int64_t shape[1] = {(int64_t)count};
  int64_t strides[1] = {(int64_t)sst};
  m->contig = mv_contig_of(1, itemsize, shape, strides);
  mv_shape(m)[0] = shape[0];
  mv_strides(m)[0] = strides[0];
  return v_ptrv(m);
}

Value pyl_new_shared_view(VM& vm, Value block, uint32_t offset, uint32_t count,
                          int64_t step, uint8_t readonly) {
  if (!(v_is_ptr(block) && v_ptr(block)->tt == T_SHARED))
    pyl_error(vm, EXC_TYPE, "shared view requires a Block");
  SharedObj* s = (SharedObj*)v_ptr(block);
  if (s->kind == SHARED_KIND_QUEUE)
    pyl_error(vm, EXC_TYPE, "Queue block view must be obtained via reserve()/acquire()");
  if (s->kind == SHARED_KIND_MAP)
    pyl_error(vm, EXC_TYPE, "SharedMap block has no memoryview view");
  uint32_t itemsize = 1;
  uint8_t fmt = 'B';
  if (s->kind == SHARED_KIND_ARRAY) {
    itemsize = mv_itemsize_of(s->tc);
    fmt = s->tc;
  }
  if (offset > s->len)
    pyl_error(vm, EXC_VALUE, "shared view range out of bounds");
  if (count > 0) {
    if (offset >= s->len) pyl_error(vm, EXC_VALUE, "shared view range out of bounds");
    __int128 last = (__int128)offset + (__int128)(count - 1) * (__int128)step;
    if (last < 0 || last >= (__int128)s->len)
      pyl_error(vm, EXC_VALUE, "shared view range out of bounds");
  }
  const uint8_t* data = s->data + (size_t)offset * (size_t)itemsize;
  return shared_make_view(vm, block, data, count, itemsize, fmt, step, readonly);
}

Value pyl_new_shared_byte_view(VM& vm, Value block, uint64_t byte_off, uint32_t count,
                               uint8_t readonly) {
  if (!(v_is_ptr(block) && v_ptr(block)->tt == T_SHARED))
    pyl_error(vm, EXC_TYPE, "shared view requires a Block");
  SharedObj* s = (SharedObj*)v_ptr(block);
  if (!s->region) pyl_error(vm, EXC_VALUE, "shared block is detached");
  ThreadSharedRegion* r = (ThreadSharedRegion*)s->region;
  if (r->magic != TS_REGION_MAGIC) pyl_error(vm, EXC_VALUE, "shared block is detached");
  if (byte_off > r->data_bytes || (uint64_t)count > r->data_bytes - byte_off)
    pyl_error(vm, EXC_VALUE, "shared view range out of bounds");
  return shared_make_view(vm, block, s->data + (size_t)byte_off, count, 1, 'B', 1, readonly);
}

// 原生格式码 → 元素字节数（Windows x64 LLP64：l/L=4、n/N=8；CPython _struct native_table 同）。
uint32_t mv_itemsize_of(uint8_t fmt) {
  switch (fmt) {
    case 'B': case 'b': case 'c': case '?': return 1;
    case 'h': case 'H': case 'e': return 2;
    case 'i': case 'I': case 'l': case 'L': case 'f': return 4;
    case 'q': case 'Q': case 'n': case 'N': case 'd': case 'P': return 8;
    default: return 0;
  }
}

// IEEE binary16 ↔ double（'e' 格式；CPython PyFloat_Pack2/Unpack2 同型）
static double mv_half_to_double(uint16_t h) {
  uint32_t sign = h >> 15, ex = (h >> 10) & 0x1F, fr = h & 0x3FF;
  double v;
  if (ex == 0) v = ldexp((double)fr, -24);                       // 非规约（含 ±0）
  else if (ex == 31) v = fr ? (double)NAN : (double)HUGE_VAL;    // inf/NaN
  else v = ldexp((double)(fr | 0x400), ex - 25);
  return sign ? -v : v;
}
static uint16_t mv_double_to_half(double d, bool* overflow) {
  *overflow = false;
  if (d != d) return 0x7E00;  // NaN → quiet NaN（CPython 同）
  uint32_t sign = (d < 0 || (d == 0 && std::signbit(d))) ? 0x8000u : 0;
  double a = fabs(d);
  if (a == 0) return (uint16_t)sign;
  int e;
  (void)frexp(a, &e);  // a = m * 2^e, m ∈ [0.5, 1)；仅取指数
  if (e > 16) { *overflow = true; return 0; }  // ≥ 2^17 越界（进位窗在下方二次判）
  if (e < -24) return (uint16_t)sign;
  if (e < -13) {                               // 非规约域：按 2^-24 格点直接取整
    double s = ldexp(a, 24);
    uint32_t q = (uint32_t)s;
    double rem = s - (double)q;
    if (rem > 0.5 || (rem == 0.5 && (q & 1))) q++;
    if (q >= 0x400) return (uint16_t)(sign | (1u << 10));  // 舍入升入规约最小值 2^-14
    return (uint16_t)(sign | q);
  }
  double s = ldexp(a, 11 - e);
  uint32_t q = (uint32_t)s;
  double rem = s - (double)q;
  if (rem > 0.5 || (rem == 0.5 && (q & 1))) q++;
  if (q == 0x800) { q = 0x400; e++; }          // 尾数进位归一（65520.0 → 溢出例）
  if (e > 16) { *overflow = true; return 0; }
  return (uint16_t)(sign | ((uint32_t)(e + 14) << 10) | (q & 0x3FF));
}

// 整型族按小端读 size 字节（宿主恒 x64 小端；显式逐字节与平台无关）
static int64_t mv_load_int(const uint8_t* p, uint32_t size, bool is_signed) {
  uint64_t u = 0;
  for (uint32_t i = 0; i < size; i++) u |= (uint64_t)p[i] << (8 * i);
  if (!is_signed) return (int64_t)(size == 8 ? u : (u & ((1ull << (8 * size)) - 1)));
  if (size == 8) return (int64_t)u;
  uint64_t s = 1ull << (8 * size - 1);
  return (int64_t)((u ^ s) - s);
}
static void mv_store_int(uint8_t* p, uint32_t size, uint64_t u) {
  for (uint32_t i = 0; i < size; i++) p[i] = (uint8_t)(u >> (8 * i));
}

Value mv_unpack_one(VM& vm, const uint8_t* p, uint8_t fmt, uint32_t itemsize) {
  switch (fmt) {
    case 'B': return pyl_int(vm, mv_load_int(p, itemsize, false));
    case 'b': case 'h': case 'i': case 'l': case 'q': case 'n':
      return pyl_int(vm, mv_load_int(p, itemsize, true));
    case 'H': case 'I': case 'L':
      return pyl_int(vm, mv_load_int(p, itemsize, false));
    case 'Q': case 'N': case 'P': {
      uint64_t u = (uint64_t)mv_load_int(p, itemsize, false);
      return u <= (uint64_t)INT64_MAX ? pyl_int(vm, (int64_t)u) : v_ptrv(bi_from_u64(vm, u));
    }
    case '?': return *p ? VAL_TRUE : VAL_FALSE;
    case 'c': return v_ptrv(pyl_new_bytes(vm, p, 1));
    case 'f': { float f; memcpy(&f, p, 4); return pyl_float(vm, (double)f); }
    case 'd': { double v; memcpy(&v, p, 8); return pyl_float(vm, v); }
    case 'e': { uint16_t h; memcpy(&h, p, 2); return pyl_float(vm, mv_half_to_double(h)); }
    default:  // 'Zf'/'Zd'（无 complex）与 x/s/p：CPython unpack_single 同款文案
      pyl_error(vm, EXC_NOT_IMPL, "memoryview: format %c not supported", (char)fmt);
  }
}

// 有符号整型族取值并判界：v_as_int64 快路径；BigInt 走精确比较 + bi_canonical 降级
static int64_t mv_pack_int(VM& vm, Value v, uint8_t fmt, int64_t lo, int64_t hi) {
  int64_t x;
  if (v_as_int64(vm, v, &x)) {
    if (x < lo || x > hi)
      pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format '%c'", (char)fmt);
    return x;
  }
  if (v_is_bigint(v)) {
    BigInt* b = (BigInt*)v_ptr(v);
    if (bi_cmp_i64(b, lo) < 0 || bi_cmp_i64(b, hi) > 0)
      pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format '%c'", (char)fmt);
    Value canon = bi_canonical(vm, b);  // 已判在 i64 界内 → 必产 int48/Int64
    if (!v_as_int64(vm, canon, &x))
      pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format '%c'", (char)fmt);
    return x;
  }
  pyl_error(vm, EXC_TYPE, "memoryview: invalid type for format '%c'", (char)fmt);
}

void mv_pack_one(VM& vm, uint8_t* p, uint8_t fmt, uint32_t itemsize, Value v) {
  // 下标写专用入口见 mv_setitem_pack：'?' 的 pyl_truthy 会跑用户 __bool__（真重入）
  switch (fmt) {
    case 'b': case 'h': case 'i': case 'l': case 'q': case 'n': {
      int64_t lo = fmt == 'b' ? -128 : fmt == 'h' ? -32768
                 : (fmt == 'i' || fmt == 'l') ? (int64_t)-0x80000000ll : (int64_t)0x8000000000000000ull;
      int64_t hi = fmt == 'b' ? 127 : fmt == 'h' ? 32767
                 : (fmt == 'i' || fmt == 'l') ? (int64_t)0x7FFFFFFFll : (int64_t)0x7FFFFFFFFFFFFFFFull;
      mv_store_int(p, itemsize, (uint64_t)mv_pack_int(vm, v, fmt, lo, hi));
      return;
    }
    case 'B': case 'H': case 'I': case 'L': {
      uint32_t sz = fmt == 'B' ? 1 : fmt == 'H' ? 2 : 4;
      uint64_t u;
      int64_t x;
      if (v_as_int64(vm, v, &x)) {
        if (x < 0 || (sz == 8 ? false : x > (int64_t)((1ull << (8 * sz)) - 1)))
          pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format '%c'", (char)fmt);
        u = (uint64_t)x;
      } else if (v_is_bigint(v)) {
        BigInt* b = (BigInt*)v_ptr(v);
        if (!bi_as_u64(b, &u) || (sz == 4 && u > 0xFFFFFFFFull) || (sz == 2 && u > 0xFFFFull) ||
            (sz == 1 && u > 0xFFull))
          pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format '%c'", (char)fmt);
      } else {
        pyl_error(vm, EXC_TYPE, "memoryview: invalid type for format '%c'", (char)fmt);
      }
      mv_store_int(p, sz, u);
      return;
    }
    case 'Q': case 'N': {  // 8 字节无符号：i64 快路径 + BigInt 正域读回
      uint64_t u;
      int64_t x;
      if (v_as_int64(vm, v, &x)) {
        if (x < 0) pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format '%c'", (char)fmt);
        u = (uint64_t)x;
      } else if (v_is_bigint(v)) {
        BigInt* b = (BigInt*)v_ptr(v);
        if (!bi_as_u64(b, &u))
          pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format '%c'", (char)fmt);
      } else {
        pyl_error(vm, EXC_TYPE, "memoryview: invalid type for format '%c'", (char)fmt);
      }
      mv_store_int(p, 8, u);
      return;
    }
    case 'P': {
      int64_t x;
      if (!v_as_int64(vm, v, &x))
        pyl_error(vm, EXC_TYPE, "memoryview: invalid type for format 'P'");
      mv_store_int(p, 8, (uint64_t)x);
      return;
    }
    case '?': *p = pyl_truthy(vm, v) ? 1 : 0; return;
    case 'c': {
      if (!(v_is_ptr(v) && v_ptr(v)->tt == T_BYTES))
        pyl_error(vm, EXC_TYPE, "memoryview: invalid type for format 'c'");
      Bytes* b = (Bytes*)v_ptr(v);
      if (b->len != 1)
        pyl_error(vm, EXC_VALUE, "memoryview: invalid value for format 'c'");
      *p = (uint8_t)b->data[0];
      return;
    }
    case 'f': case 'd': {
      double d;
      if (!v_as_double_chk(vm, v, &d))
        pyl_error(vm, EXC_TYPE, "memoryview: invalid type for format '%c'", (char)fmt);
      if (fmt == 'd') memcpy(p, &d, 8);
      else { float f = (float)d; memcpy(p, &f, 4); }
      return;
    }
    case 'e': {
      double d;
      if (!v_as_double_chk(vm, v, &d))
        pyl_error(vm, EXC_TYPE, "memoryview: invalid type for format 'e'");
      bool ovf;
      uint16_t h = mv_double_to_half(d, &ovf);
      if (ovf) pyl_error(vm, EXC_OVERFLOW, "float too large to pack with e format");
      memcpy(p, &h, 2);
      return;
    }
    default:
      pyl_error(vm, EXC_NOT_IMPL, "memoryview: format %c not supported", (char)fmt);
  }
}

// memoryview 下标写收口
static void mv_setitem_pack(VM& vm, Value mv_val, ptrdiff_t off, Value v) {
  MemView* m = (MemView*)v_ptr(mv_val);
  if (m->fmt == '?') {
    Root<Value> lpm(RootLocalTag{}, vm, mv_val);
    bool b = pyl_truthy(vm, v);
    m = (MemView*)v_ptr(mv_val);
    mv_check_live(vm, m);
    *((uint8_t*)m->data + off) = b ? 1 : 0;
    return;
  }
  // 非 '?' 格式的值转换（__index__/__float__）同样会重入脚本并触发搬迁/释放。
  // 先写进栈上临时区，转换完成后再重取 m 并校验，避免沿旧 data 指针写已释放缓冲。
  Root<Value> lpm(RootLocalTag{}, vm, mv_val);
  alignas(16) uint8_t tmp[16] = {};
  mv_pack_one(vm, tmp, m->fmt, m->itemsize, v);
  m = (MemView*)v_ptr(mv_val);
  mv_check_live(vm, m);
  memcpy((uint8_t*)m->data + off, tmp, m->itemsize);
}

// 消费端统一解包：bytes|bytearray|memoryview → 数据指针 + 字节数。
bool pyl_buffer_view(VM& vm, Value v, const uint8_t** data, uint32_t* len) {
  if (!v_is_ptr(v)) return false;
  uint8_t tt = v_ptr(v)->tt;
  if (tt == T_BYTES) {
    *data = (const uint8_t*)((Bytes*)v_ptr(v))->data;
    *len = ((Bytes*)v_ptr(v))->len;
    return true;
  }
  if (tt == T_BYTEARRAY) {
    *data = ((ByteArray*)v_ptr(v))->data;
    *len = ((ByteArray*)v_ptr(v))->size;
    return true;
  }
  if (tt == T_MEMVIEW) {
    MemView* m = (MemView*)v_ptr(v);
    if (mv_is_released(m))
      pyl_error(vm, EXC_VALUE, "operation forbidden on released memoryview object");
    if (!(m->contig & 1))
      pyl_error(vm, EXC_BUFFER, "memoryview: underlying buffer is not C-contiguous");
    *data = m->data;
    uint64_t bl = (uint64_t)m->len * m->itemsize;  // 32 位相乘会回绕（审计-11 L3）
    if (bl > 0xFFFFFFFFu) pyl_error(vm, EXC_OVERFLOW, "memoryview: byte length overflow");
    *len = (uint32_t)bl;
    return true;
  }
  if (tt == T_ARRAY) {
    Array* a = (Array*)v_ptr(v);
    *data = a->data;
    uint64_t bl = (uint64_t)a->size * arr_itemsize(a);
    if (bl > 0xFFFFFFFFu) pyl_error(vm, EXC_OVERFLOW, "array: byte length overflow");
    *len = (uint32_t)bl;
    return true;
  }
  return false;
}

// ---------------- memoryview 咽喉点共用（本次轮） ----
static inline MemView* mv_of(Value v) { return (MemView*)v_ptr(v); }
void mv_check_live(VM& vm, MemView* m) {  // 非 static：methods.cpp 方法族共用（pyl.h 声明）
  if (mv_is_released(m))
    pyl_error(vm, EXC_VALUE, "operation forbidden on released memoryview object");
}
// CPython init_flags 同型：0 维=全置（含标量位）
uint8_t mv_contig_of(uint8_t ndim, uint32_t itemsize, const int64_t* shape,
                            const int64_t* strides) {
  if (ndim == 0) return 1 | 2 | 4;
  if (ndim == 1)
    return (shape[0] == 1 || strides[0] == (int64_t)itemsize) ? (uint8_t)(1 | 2) : (uint8_t)0;
  for (uint32_t i = 0; i < ndim; i++)
    if (shape[i] == 0) return 1 | 2;
  bool c = true, f = true;
  int64_t csuf = itemsize, fpref = itemsize;
  for (int i = (int)ndim - 1; i >= 0; i--) {
    if (strides[i] != csuf) c = false;
    csuf *= shape[i];
  }
  for (uint32_t i = 0; i < ndim; i++) {
    if (strides[i] != fpref) f = false;
    fpref *= shape[i];
  }
  return (uint8_t)((c ? 1 : 0) | (f ? 2 : 0));
}
// 派生视图（切片/cast/toreadonly/memoryview(mv) 共用）：共享同一基对象、重算连续位
Value mv_derive(VM& vm, MemView* m, const uint8_t* data, uint32_t len, uint8_t readonly,
                       const int64_t* shape, const int64_t* strides) {
  MemView* nm = (MemView*)gc_alloc(vm, T_MEMVIEW, sizeof(MemView) + 2 * sizeof(int64_t) * m->ndim);
  // H-37：Queue 槽视图及链上派生视图的 owner 指向父视图（父 release 后整链失效）；
  // 普通 bytes/bytearray/array/shared 非 Queue 视图保持直接 owner 基对象。
  bool chain = v_is_ptr(m->owner) &&
               (v_ptr(m->owner)->tt == T_MEMVIEW ||
                (v_ptr(m->owner)->tt == T_SHARED &&
                 ((SharedObj*)v_ptr(m->owner))->kind == SHARED_KIND_QUEUE));
  nm->owner = chain ? v_ptrv(m) : m->owner;
  // 派生视图可能以 OLD 出生（GCS_SWEEP/禁搬窗）：owner 为幼年时须入记忆集（审计-11 C2）
  gc_barrier(vm, (GCObject*)nm, nm->owner);
  nm->data = data;
  nm->hash = 0;
  nm->len = len;
  nm->itemsize = m->itemsize;
  nm->ndim = m->ndim;
  nm->fmt = m->fmt;
  nm->at_prefix = m->at_prefix;
  nm->readonly = readonly;
  nm->released = 0;
  nm->hash_ok = 0;
  nm->contig = mv_contig_of(m->ndim, m->itemsize, shape, strides);
  memcpy(mv_shape(nm), shape, sizeof(int64_t) * m->ndim);
  memcpy(mv_strides(nm), strides, sizeof(int64_t) * m->ndim);
  if (v_is_ptr(m->owner)) {
    GCObject* own = v_ptr(m->owner);
    if (own->tt == T_BYTEARRAY) ((ByteArray*)own)->exports++;
    else if (own->tt == T_ARRAY) ((Array*)own)->exports++;
  }
  return v_ptrv(nm);
}
// dim 维负回绕 + 越界检查 → 元素地址（CPython lookup_dimension 同型；维号 1 基）
static const uint8_t* mv_elem_ptr(VM& vm, MemView* m, int64_t idx, int dim) {
  int64_t n = mv_shape(m)[dim];
  if (idx < 0) idx += n;
  if (idx < 0 || idx >= n)
    pyl_error(vm, EXC_INDEX, "index out of bounds on dimension %d", dim + 1);
  return m->data + mv_strides(m)[dim] * idx;
}
// 同上但返回单维字节偏移：多维元组下标须逐维累加偏移——每维从 data 重算会只剩末维（mv[1,2] 读成 ba[2] 的丢偏移缺陷）
static ptrdiff_t mv_dim_offset(VM& vm, MemView* m, int64_t idx, int dim) {
  int64_t n = mv_shape(m)[dim];
  if (idx < 0) idx += n;
  if (idx < 0 || idx >= n)
    pyl_error(vm, EXC_INDEX, "index out of bounds on dimension %d", dim + 1);
  return (ptrdiff_t)(mv_strides(m)[dim] * idx);
}
// 逻辑 C 序第 k 个元素的地址（1 维；k 已在 [0,len)）——迭代/哈希/tobytes 共用
const uint8_t* mv_elem1(MemView* m, int64_t k) {  // 非 static：methods.cpp 共用
  return m->data + mv_strides(m)[0] * k;
}
// 视图 C 序拉平后的字节哈希（连续=整段 str_hash；跨步=逐字节 FNV 同常数折叠——结果 == 同内容 bytes 的哈希，CPython Py_HashBuffer 同型）
const uint8_t* mv_flat_addr(MemView* m, int64_t k);  // 定义见下（多维 C 序寻址）
static uint32_t mv_hash_bytes(MemView* m) {
  uint32_t isz = m->itemsize, n = m->len;
  if (m->contig & 1) return str_hash((const char*)m->data, n * isz);
  uint64_t h = 1469598103934665603ull;
  for (uint32_t i = 0; i < n; i++) {
    // 多维非连续视图须按 C 序拉平寻址；mv_elem1 只对 1 维成立（旧版越界读）
    const uint8_t* p = mv_flat_addr(m, (int64_t)i);
    for (uint32_t j = 0; j < isz; j++) { h ^= p[j]; h *= 1099511628211ull; }
  }
  return (uint32_t)(h ^ (h >> 32));
}
// `...` 判定（0 维视图索引用）：内建单例 Ellipsis 的同一性
static bool mv_is_ellipsis(VM& vm, Value key) {
  Value ev;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "Ellipsis"), &ev)) return false;
  return key == ev;
}
// C 序扁平下标 k → 元素地址（ND 逐维取商余；1 维直算）
const uint8_t* mv_flat_addr(MemView* m, int64_t k) {  // 非 static：methods.cpp 共用
  if (m->ndim == 1) return m->data + mv_strides(m)[0] * k;
  int64_t rest = m->len;
  const uint8_t* p = m->data;
  for (int d = 0; d < m->ndim; d++) {
    rest /= mv_shape(m)[d];
    int64_t idx = k / rest;
    k -= idx * rest;
    p += mv_strides(m)[d] * idx;
  }
  return p;
}
// 视图×视图按元素比较（released 恒等语义由调用方处理）：结构（ndim+各维）不等 → False
static bool mv_eq_impl(VM& vm, Handle<MemView> hx, Handle<MemView> hy) {
  Root<MemView> x(vm, hx.value());
  Root<MemView> y(vm, hy.value());
  if (x->ndim != y->ndim) return false;
  for (uint32_t i = 0; i < x->ndim; i++)
    if (mv_shape(x)[i] != mv_shape(y)[i]) return false;
  if (x->len == 0) return true;
  bool fast = x->fmt == y->fmt && x->itemsize == y->itemsize && x->fmt != '?' &&
              x->fmt != 'f' && x->fmt != 'd' && x->fmt != 'e' && (x->contig & 1) && (y->contig & 1);
  if (fast) return memcmp(x->data, y->data, (size_t)x->len * x->itemsize) == 0;
  for (uint32_t i = 0; i < x->len; i++) {  // nogc: 逐元素比较只产出布尔；unpack 产纯值
                                            // （int/bytes/float/bool），pyl_eq 不重入用户代码
    Value ea = mv_unpack_one(vm, mv_flat_addr(x, (int64_t)i), x->fmt, x->itemsize);
    Value eb = mv_unpack_one(vm, mv_flat_addr(y, (int64_t)i), y->fmt, y->itemsize);
    if (!pyl_eq(vm, ea, eb)) return false;
  }
  return true;
}
// 视图 × bytes/bytearray
static bool mv_eq_buffer(VM& vm, Handle<MemView> hx, Value other) {
  Root<MemView> x(vm, hx.value());
  uint32_t n = v_bl_len(other);
  if (x->ndim != 1 || x->fmt != 'B' || x->itemsize != 1 || (uint64_t)mv_shape(x)[0] != n)
    return false;
  if (x->len == 0) return true;
  if (x->contig & 1) return memcmp(x->data, v_bl_data(other), n) == 0;
  for (uint32_t i = 0; i < x->len; i++) {  // nogc: 逐元素比较只产出布尔（同 mv_eq_impl）
    Value ea = mv_unpack_one(vm, mv_elem1(x, (int64_t)i), x->fmt, x->itemsize);
    if (!pyl_eq(vm, ea, pyl_int(vm, v_bl_data(other)[i]))) return false;
  }
  return true;
}
// 数据属性 getset 读（obj/nbytes/itemsize/format/readonly/ndim/shape/strides/suboffsets/ c_contiguous/f_contiguous/contiguous）：命中写 *out 返回 true；未命中 false（落方法表）。released 后一律 ValueError（CPython getset 前置 CHECK_RELEASED 同款；pyl_trygetattr 的吞错名单只有 AttributeError，ValueError 自然上抛——hasattr 行为同 CPython）
static bool mv_getset(VM& vm, MemView* m, Str* name, Value* out) {
  if (mv_is_released(m))
    pyl_error(vm, EXC_VALUE, "operation forbidden on released memoryview object");
  if (str_eq(name, pyl_str_c(vm, "obj"))) { *out = m->owner; return true; }
  if (str_eq(name, pyl_str_c(vm, "nbytes"))) {
    *out = pyl_int(vm, (int64_t)m->len * (int64_t)m->itemsize);
    return true;
  }
  if (str_eq(name, pyl_str_c(vm, "itemsize"))) { *out = pyl_int(vm, m->itemsize); return true; }
  if (str_eq(name, pyl_str_c(vm, "format"))) {
    char f[2] = {(char)m->fmt, 0};
    *out = m->at_prefix ? v_ptrv(pyl_str_fmt(vm, "@%s", f))
                        : v_ptrv(pyl_str_new(vm, f, 1, false));
    return true;
  }
  if (str_eq(name, pyl_str_c(vm, "readonly"))) { *out = m->readonly ? VAL_TRUE : VAL_FALSE; return true; }
  if (str_eq(name, pyl_str_c(vm, "ndim"))) { *out = pyl_int(vm, m->ndim); return true; }
  if (str_eq(name, pyl_str_c(vm, "shape")) || str_eq(name, pyl_str_c(vm, "strides"))) {
    const int64_t* arr = str_eq(name, pyl_str_c(vm, "shape")) ? mv_shape(m) : mv_strides(m);
    Value elems[64];
    for (uint32_t i = 0; i < m->ndim; i++) elems[i] = pyl_int(vm, arr[i]);
    *out = v_ptrv(pyl_new_tuple(vm, elems, m->ndim));
    return true;
  }
  if (str_eq(name, pyl_str_c(vm, "suboffsets"))) {
    Value dummy[1];
    *out = v_ptrv(pyl_new_tuple(vm, dummy, 0));  // 恒空元组（本引擎无 PIL 导出者）
    return true;
  }
  if (str_eq(name, pyl_str_c(vm, "c_contiguous"))) { *out = (m->contig & 1) ? VAL_TRUE : VAL_FALSE; return true; }
  if (str_eq(name, pyl_str_c(vm, "f_contiguous"))) { *out = (m->contig & 2) ? VAL_TRUE : VAL_FALSE; return true; }
  if (str_eq(name, pyl_str_c(vm, "contiguous"))) { *out = (m->contig & 7) ? VAL_TRUE : VAL_FALSE; return true; }
  return false;
}

static const char* MAPPINGPROXY_RO_MSG = "'mappingproxy' object does not support item assignment";

// mappingproxy 的读操作全部转发给底层字典
static inline Value mp_unwrap(Value v) {
  return (v_is_ptr(v) && v_ptr(v)->tt == T_MAPPINGPROXY) ? v_ptrv(((MappingProxy*)v_ptr(v))->d) : v;
}
static inline bool v_is_mappingproxy(Value v) {
  return v_is_ptr(v) && v_ptr(v)->tt == T_MAPPINGPROXY;
}

// 二进制读软件缓冲的填充：rbuf 空时 fread 一块。EOF 后 len 恒 0（幂等）
static void file_rbuf_fill(VM& vm, File* f) {
  if (f->rbuf_pos < f->rbuf_len) return;
  FILE* fp = file_stream(vm, f);
  f->rbuf_len = fp ? (uint32_t)fread(f->rbuf, 1, sizeof f->rbuf, fp) : 0;
  f->rbuf_pos = 0;
}

// 块读一行：软件缓冲内 memchr 定位'\n'，余量留缓冲由后续 read 族排空——永不 fseek 回退。
static bool file_readline_block(VM& vm, File* f, StrBuf& sb) {
  if (!f->binary || f->std) return false;
  f->rbuf_on = 1;  // 激活：此后 read/seek/tell 走缓冲协同路径
  while (true) {
    if (f->rbuf_pos < f->rbuf_len) {
      char* base = f->rbuf + f->rbuf_pos;
      uint32_t avail = f->rbuf_len - f->rbuf_pos;
      void* nl = memchr(base, '\n', avail);
      if (nl) {
        uint32_t n = (uint32_t)((char*)nl - base) + 1;  // 含换行
        sb.put(vm, base, n);
        f->rbuf_pos += n;
        return true;
      }
      sb.put(vm, base, avail);  // 本块无换行：全量带走，继续填
      f->rbuf_pos = f->rbuf_len = 0;
    }
    file_rbuf_fill(vm, f);
    if (f->rbuf_len == 0) return true;  // EOF
  }
}

// 按模式产 str|bytes 的统一读行（'b' 模式 → bytes；EOF → VAL_UNDEF）v0.11 非 UTF-8 文本
static bool enc_utf_xm(Str* e) {  // utf-16/utf-32 家族（归一小写比对）
  if (!e) return false;
  char buf[8];
  uint32_t n = e->len < 7 ? e->len : 7;
  for (uint32_t i = 0; i < n; i++) {
    char c = e->data[i];
    if (c >= 'A' && c <= 'Z') c += 32;
    if (c == '_') c = '-';
    buf[i] = c;
  }
  buf[n] = 0;
  return strncmp(buf, "utf-16", 6) == 0 || strncmp(buf, "utf-32", 6) == 0;
}
Value file_readline_value(VM& vm, File* f) {
  if (f->closed || !file_stream(vm, f)) return VAL_UNDEF;
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);
  FILE* fp = file_stream(vm, f);
  if (!file_readline_block(vm, f, sb)) {
    int c;
    while ((c = fgetc(fp)) != EOF) {
      sb.putc1(vm, (char)c);
      if (c == '\n') break;
    }
  }
  if (sb.len == 0) {
    sb.free_buf(vm);
    return VAL_UNDEF;
  }
  if (f->binary) {
    Bytes* b = pyl_new_bytes(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return v_ptrv(b);
  }
  if (f->enc) {
    if (enc_utf_xm(f->enc))
      pyl_error(vm, EXC_VALUE, "text line reading is not supported for '%.*s' "
                               "(use read() instead)", (int)f->enc->len, f->enc->data);
    Str* s = pyl_codec_decode(vm, (const uint8_t*)sb.p, sb.len, f->enc, f->errs);
    sb.free_buf(vm);
    return v_ptrv(s);
  }
  Value r = v_ptrv(sb.finish(vm, false));
  return r;
}

// ---------------- bytes / bytearray ----
Bytes* pyl_new_bytes(VM& vm, const void* p, uint32_t n) {
  Bytes* b = (Bytes*)gc_alloc(vm, T_BYTES, sizeof(Bytes) + n);
  b->hash = 0;
  b->len = n;
  if (n) memcpy(b->data, p, n);
  return b;
}

Bytes* pyl_bytes_concat(VM& vm, const void* a, uint32_t an,
                        const void* b, uint32_t bn) {
  uint64_t n64 = (uint64_t)an + bn;
  if (n64 > 0x3FFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "bytes too large");
  uint32_t n = (uint32_t)n64;
  Bytes* out = (Bytes*)gc_alloc(vm, T_BYTES, sizeof(Bytes) + n);
  if (an) memcpy(out->data, a, an);
  if (bn) memcpy(out->data + an, b, bn);
  out->len = n;
  out->hash = 0;
  return out;
}

void bytearray_reserve(VM& vm, ByteArray* b, uint32_t need) {
  if (need <= b->cap) return;
  if (need > 0x7FFFFFFFu) pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
  if (!b->data && need <= BYTEARRAY_INLINE_CAP) {
    b->data = b->inline_data;
    b->cap = BYTEARRAY_INLINE_CAP;
    return;
  }
  const bool was_inline = b->data && b->data == b->inline_data;
  uint32_t nc = b->cap ? b->cap : 8;
  while (nc < need) nc *= 2;
  if (was_inline) {
    uint8_t* nb = (uint8_t*)gc_block_alloc_checked(vm, nc);
    if (b->size) memcpy(nb, b->inline_data, b->size);
    b->data = nb;
    b->cap = nc;
    gc_payload_add(vm, nc);  // 内联字节不计 payload，外置后计全量
    return;
  }
  b->data = (uint8_t*)gc_block_grow_checked(vm, b->data, b->cap, nc);
  gc_payload_add(vm, (size_t)nc - b->cap);
  b->cap = nc;
}

void bytearray_check_resize(VM& vm, const ByteArray* b) {
  if (b->exports)
    pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
}

void bytearray_push(VM& vm, ByteArray* b, uint8_t c) {
  if (b->exports)  // append 恒变长——导出期直接禁（fresh/临时对象 exports=0 不受影响）
    bytearray_check_resize(vm, b);
  bytearray_reserve(vm, b, b->size + 1);
  b->data[b->size++] = c;
}

ByteArray* pyl_new_bytearray(VM& vm, const void* p, uint32_t n) {
  ByteArray* b = (ByteArray*)gc_alloc(vm, T_BYTEARRAY, sizeof(ByteArray));
  b->data = nullptr;
  b->size = b->cap = 0;
  b->exports = 0;  // 导出计数（本次轮 memoryview；gc_alloc 不清零）——唯一创建点
  if (n) {
    bytearray_reserve(vm, b, n);
    memcpy(b->data, p, n);
    b->size = n;
  }
  return b;
}

// 内容访问统一走 pyl.h 的 v_bl_data/v_bl_len
static bool bytes_content_eq(Value a, Value b) {
  uint32_t an = v_bl_len(a), bn = v_bl_len(b);
  if (an != bn) return false;
  return an == 0 || memcmp(v_bl_data(a), v_bl_data(b), an) == 0;
}
static int bytes_content_cmp(Value a, Value b) {
  uint32_t an = v_bl_len(a), bn = v_bl_len(b);
  uint32_t mn = an < bn ? an : bn;
  int c = mn ? memcmp(v_bl_data(a), v_bl_data(b), mn) : 0;
  if (c) return c < 0 ? -1 : 1;
  return an < bn ? -1 : an > bn ? 1 : 0;
}

// ---------------- Dict：紧凑条目 + 开放寻址索引（保插入序） ----
constexpr uint32_t DICT_TOMB = 0xFFFFFFFF;  // 索引表墓碑

// 【哈希备注，2026-11-25】键分两类。
static inline bool key_needs_memo(Value k) {
  if (!v_is_ptr(k)) return false;
  uint8_t t = v_ptr(k)->tt;
  return t == T_INSTANCE || t == T_TUPLE || t == T_SET || t == T_DECIMAL ||
         t == T_SLICE;  // slice 三槽位可为任意值（3.12+ 不收窄）——分量 __hash__ 可能跑用户代码
}
static inline uint64_t* dict_memo(Dict* d) {  // nullptr=无备注区
  return d->generic ? (uint64_t*)(d->entries + d->ecap) : nullptr;
}
static inline size_t dict_entries_bytes(uint32_t ecap, bool generic) {
  return (size_t)ecap * (sizeof(Entry) + (generic ? sizeof(uint64_t) : 0));
}

// 整值 double 且 |d| ≥ 2^63：按与 T_BIGINT 完全相同的肢字节 FNV 计算（不构造 BigInt）。
// 用于 float/int 同值等价的哈希契约：hash(2.0**100) == hash(2**100)。
// BigInt 肢基是 10^9（BI_BASE），先把 IEEE 有效数的二进制位精确落成 2^32 肢，再逐次除 10^9 转成
// 十进制肢（≤35 肢 × ≤33 轮，纯定长栈数组）。
static uint32_t hash_int_double_big(double d) {
  uint64_t bits = __builtin_bit_cast(uint64_t, d);
  bool neg = (bits >> 63) != 0;
  uint32_t expo = (uint32_t)((bits >> 52) & 0x7FF);
  uint64_t sig = (bits & ((1ull << 52) - 1)) | (1ull << 52);  // 53 位有效数
  uint32_t shift = expo - 1075;  // 整值且 |d| ≥ 2^63 ⇒ shift ≥ 11；≤ 971
  uint32_t bin[33] = {0};
  uint32_t limb = shift / 32, off = shift % 32;
  bin[limb] |= (uint32_t)(sig << off);
  if (off) {
    bin[limb + 1] |= (uint32_t)(sig >> (32 - off));
    bin[limb + 2] |= (uint32_t)(sig >> (64 - off));
  } else {
    bin[limb + 1] |= (uint32_t)(sig >> 32);
  }
  uint32_t nbin = (53 + shift + 31) / 32;
  constexpr uint32_t DEC_BASE = 1000000000u;  // BigInt BI_BASE
  uint32_t dec[40];
  uint32_t ndec = 0;
  while (nbin > 0) {
    uint64_t rem = 0;
    for (uint32_t i = nbin; i-- > 0;) {
      uint64_t cur = (rem << 32) | bin[i];  // rem < 1e9（30 位）+ 32 位 → 62 位，不溢出
      bin[i] = (uint32_t)(cur / DEC_BASE);
      rem = cur % DEC_BASE;
    }
    dec[ndec++] = (uint32_t)rem;
    while (nbin > 0 && bin[nbin - 1] == 0) nbin--;
  }
  uint64_t h = 1469598103934665603ull ^ (uint64_t)neg;
  for (uint32_t i = 0; i < ndec; i++)
    for (int q = 0; q < 4; q++) {
      h ^= (dec[i] >> (q * 8)) & 0xFF;
      h *= 1099511628211ull;
    }
  return (uint32_t)(h ^ (h >> 32));
}

// 不跑用户代码的那部分哈希（备注键之外的全部类型）。
static uint64_t hash_plain(VM& vm, Value v) {
  if (v_is_int(v)) return mix64((uint64_t)v_int(v));
  if (v == VAL_TRUE) return mix64(1);
  if (v == VAL_FALSE) return mix64(0);
  if (v == VAL_NONE) return mix64(0x9E3779B97F4A7C15ull);
  if (v_is_double(v)) {
    double d = v_dbl(v);
    if (d != d) return mix64(0x7FF8ull);
    if (d == 0.0) d = 0.0;  // -0.0 归一
    // 整值 double 一律按同值 int 哈希：|d|<2^63 → mix64(int64)；|d|≥2^63 → 按 IEEE754 位模式
    // 展开出整数的肢做与 BigInt 键相同的 FNV（不构造 BigInt；审计-11 M7 哈希/相等契约）。
    const double I63 = 9223372036854775808.0;  // 2^63
    if (__builtin_isinf(d)) return mix64(__builtin_bit_cast(uint64_t, d));  // 无对应 BigInt
    if (d == trunc(d)) {
      if (fabs(d) < I63) return mix64((uint64_t)(int64_t)d);
      if (d == -I63) return mix64((uint64_t)INT64_MIN);  // int64 域里唯一的 ±2^63 负值
      return hash_int_double_big(d);
    }
    // 非整值：位模式哈希
    return mix64(__builtin_bit_cast(uint64_t, d) & ~0x8000000000000000ull);
  }
  if (!v_is_ptr(v)) return mix64(v);
  GCObject* o = v_ptr(v);
  switch (o->tt) {
    case T_STR: return str_hash_lazy((Str*)o);
    case T_INT64: return mix64((uint64_t)((Int64*)o)->v);
    case T_BIGINT: {  // 肢字节 FNV-1a + 符号（表示域互斥 → 无跨表示一致哈希要求）
      BigInt* b = (BigInt*)o;
      uint64_t h = 1469598103934665603ull ^ (uint64_t)b->neg;
      for (uint32_t i = 0; i < b->len; i++)
        for (int q = 0; q < 4; q++) {
          h ^= (b->limbs[i] >> (q * 8)) & 0xFF;
          h *= 1099511628211ull;
        }
      return (uint32_t)(h ^ (h >> 32));
    }
    case T_RANGE: {  // 值 hash（与 tuple 同型 FNV）
      Range* r = (Range*)o;
      uint64_t h = 1469598103934665603ull;
      int64_t xs[3] = {r->start, r->stop, r->step};
      for (int i = 0; i < 3; i++) {
        h ^= mix64((uint64_t)xs[i]);
        h *= 1099511628211ull;
      }
      return (uint32_t)(h ^ (h >> 32));
    }
    case T_BYTES: return bytes_hash_lazy((Bytes*)o);
    case T_MEMVIEW: return ((MemView*)o)->hash;
    case T_U32STR: return ((U32Str*)o)->hash;  // 同文本 str 同值（键/元素互通）
    default: return mix64(gc_obj_uid(vm, o));  // 函数/原生/模块等：惰性稳定身份号（跨搬迁不变）
  }
}

// 32 位容量上限：翻倍/`new_ecap*2` 在 >2^30 时回绕成 0 → 死循环（审计-11 M6）。
// 5.4 亿条目（条目块 ≥4GB）实际必先 OOM；此上限只保证回绕不可达。
static constexpr uint32_t DICT_MAX_ECAP = 0x20000000u;

// 扩容/压缩：重建条目块与索引表。不跑用户代码（见哈希备注注）；新块建好才释放旧块——分配失败抛错时字典原样
static inline bool dict_entries_inline(const Dict* d) {
  return d->entries == d->inline_entries;
}
static inline bool dict_index_inline(const Dict* d) {
  return d->index == d->inline_index;
}
static void dict_rehash(VM& vm, Dict* d, uint32_t new_ecap) {
  if (new_ecap > DICT_MAX_ECAP) pyl_error(vm, EXC_MEMORY, "dict too large");
  if (d->elive >= DICT_MAX_ECAP) pyl_error(vm, EXC_MEMORY, "dict too large");
  // 容量只需覆盖存活条目（压实后 esize=elive）；按 esize 判会因尾部存活墓碑而多余翻倍
  while (new_ecap <= d->elive) {
    if (new_ecap >= DICT_MAX_ECAP / 2) {
      new_ecap = DICT_MAX_ECAP;
      break;
    }
    new_ecap *= 2;
  }
  Entry* oe = d->entries;
  const uint32_t old_ecap = d->ecap;
  const uint32_t old_icap = d->icap;
  uint32_t* oi = d->index;
  const bool old_e_inline = oe && oe == d->inline_entries;
  const bool old_i_inline = oi && oi == d->inline_index;
  uint64_t* om = dict_memo(d);
  uint32_t nicap = 8;
  // uint64 比较：避免 new_ecap*2 在 uint32 域回绕（H15）
  const uint64_t nicap_need = (uint64_t)new_ecap * 2;
  while ((uint64_t)nicap < nicap_need) nicap <<= 1;
  const size_t ne_bytes = dict_entries_bytes(new_ecap, d->generic != 0);
  const size_t ni_bytes = (size_t)nicap * sizeof(uint32_t);
  const bool new_inline = !d->generic && new_ecap <= DICT_INLINE_ECAP && nicap <= DICT_INLINE_ICAP;
  Entry* ne = nullptr;
  uint32_t* ni = nullptr;
  if (new_inline) {
    ne = d->inline_entries;
    ni = d->inline_index;
  } else {
    ne = (Entry*)gc_block_alloc(vm, ne_bytes);
    ni = (uint32_t*)gc_block_alloc(vm, ni_bytes);
    if (!ne || !ni) {
      gc_block_free(vm, ne, ne_bytes);
      gc_block_free(vm, ni, ni_bytes);
      ne = nullptr;  // R12：规范 §8 释放后置空
      ni = nullptr;  // R12
      vm.gc.oom_pending = 1;  // 下一个安全点补一次全量回收（同 pyl_realloc_checked）
      pyl_throw_oom(vm, ne_bytes);
    }
  }
  uint64_t* nm = d->generic ? (uint64_t*)(ne + new_ecap) : nullptr;
  memset(ni, 0, ni_bytes);
  uint32_t n = 0;
  uint64_t kb = 0;
  for (uint32_t i = 0; i < d->esize; i++) {
    Entry ent = oe ? oe[i] : Entry{VAL_UNDEF, VAL_UNDEF};
    if (ent.k == VAL_UNDEF) continue;
    ne[n] = ent;
    uint64_t h = key_needs_memo(ent.k) ? (om ? om[i] : 0) : hash_plain(vm, ent.k);
    kb |= dict_key_bloom_bit((uint32_t)h);
    if (nm) nm[n] = h;
    uint32_t j = (uint32_t)h & (nicap - 1);
    while (ni[j]) j = (j + 1) & (nicap - 1);
    ni[j] = n + 1;
    n++;
  }
  const size_t old_e_b = (oe && !old_e_inline) ? dict_entries_bytes(old_ecap, d->generic != 0) : 0;
  const size_t old_i_b = (oi && !old_i_inline) ? (size_t)old_icap * sizeof(uint32_t) : 0;
  const size_t old_b = old_e_b + old_i_b;
  if (oe && !old_e_inline && oe != ne) gc_block_free(vm, oe, old_e_b);
  if (oi && !old_i_inline && oi != ni) gc_block_free(vm, oi, old_i_b);
  oe = nullptr;  // R12：释放后置空（om 是同一块里的备注区，一并作废）
  om = nullptr;
  d->entries = ne; d->ecap = new_ecap; d->esize = n; d->elive = n;
  d->index = ni; d->icap = nicap; d->dead = 0;
  d->head = 0;    // 条目已压实：[0, esize) 全存活
  d->key_bloom = kb;
  d->gen++;
  // Rehash 重排条目索引：既有幼年子对象可能换块，脏块位图整体失效 → 整容器标脏。
  if (vm.gc.heap && (d->h.marked & GC_OLD))
    vm.gc.heap->write_barrier_holder((GCObject*)d);
  gc_payload_sub(vm, old_b);
  gc_payload_add(vm, new_inline ? 0 : (ne_bytes + ni_bytes));
}

// 预置容量（P0-4：dict/set 字面量已知元素数）：一次分配 entries+index，后续插入不再触发 rehash。
// n 只做上界提示；实际容量按倍增对齐。不跑用户代码（空表/既有条目哈希要么走备注区要么纯哈希）。
void dict_reserve(VM& vm, Handle<Dict> hd, uint32_t n) {
  Dict* d = nullptr;
  {
    NoGCGuard ng(vm);
    d = hd.raw(ng);
  }
  if (n <= d->ecap) return;
  if (n > DICT_MAX_ECAP) pyl_error(vm, EXC_MEMORY, "dict too large");
  uint32_t cap = d->ecap ? d->ecap : DICT_INLINE_ECAP;
  while (cap < n && cap < DICT_MAX_ECAP) cap *= 2;
  if (cap < n) cap = n;
  dict_rehash(vm, d, cap);
}

void dict_clear(VM& vm, Handle<Dict> hd) {
  NoGCGuard ng(vm);
  Dict* d = hd.raw(ng);
  const bool e_inline = d->entries && dict_entries_inline(d);
  const bool i_inline = d->index && dict_index_inline(d);
  const size_t eb = (d->entries && !e_inline) ? dict_entries_bytes(d->ecap, d->generic != 0) : 0;
  const size_t ib = (d->index && !i_inline) ? (size_t)d->icap * sizeof(uint32_t) : 0;
  gc_payload_sub(vm, eb + ib);
  if (d->entries && !e_inline) gc_block_free(vm, d->entries, eb);
  d->entries = nullptr;  // R12：释放后置空
  if (d->index && !i_inline) gc_block_free(vm, d->index, ib);
  d->index = nullptr;
  d->ecap = d->esize = d->elive = d->icap = d->dead = 0;
  d->head = 0;
  d->generic = 0;
  d->key_bloom = 0;
  d->gen++;      // 结构变化：进行中的迭代器失效
  d->version++;  // 内容变化：内联缓存失效
}

// 下标删时定位索引槽。
constexpr uint32_t DICT_TOMB_SCAN_ICAP = 128;
static bool dict_tomb_slot(VM& vm, Dict* d, uint32_t ei) {
  if (d->icap <= DICT_TOMB_SCAN_ICAP) {
    for (uint32_t j = 0; j < d->icap; j++)
      if (d->index[j] == ei + 1) { d->index[j] = DICT_TOMB; return true; }
    return false;
  }
  Value k = d->entries[ei].k;
  uint64_t h = (d->generic && key_needs_memo(k)) ? dict_memo(d)[ei] : hash_plain(vm, k);
  const uint32_t mask = d->icap - 1;
  uint32_t j = (uint32_t)h & mask;
  for (uint32_t n = 0; n < d->icap; n++) {
    uint32_t s = d->index[j];
    if (s == ei + 1) { d->index[j] = DICT_TOMB; return true; }
    if (!s) break;
    j = (j + 1) & mask;
  }
  for (j = 0; j < d->icap; j++)  // 兜底：全表找指向本条目的索引槽
    if (d->index[j] == ei + 1) { d->index[j] = DICT_TOMB; return true; }
  return false;
}

static inline void dict_trim_tail(Dict* d) {
  while (d->esize > d->head && d->entries[d->esize - 1].k == VAL_UNDEF) d->esize--;
}

// 删除后的整理（dict_del / dict_del_at / dict_del_str 三处删除点共用；ei=刚删的条目下标）。
static inline void dict_after_delete(VM& vm, Dict* d, uint32_t ei) {
  if (ei == d->head)
    while (d->head < d->esize && d->entries[d->head].k == VAL_UNDEF) d->head++;
  dict_trim_tail(d);
  if ((d->dead > d->elive && d->dead > 8) || d->elive + d->dead > d->icap / 2)
    dict_rehash(vm, d, d->ecap);
}

// 插入前的墓碑守护（dict_set / dict_set_str）：同一不变式 elive+dead ≤ icap/2 的另一半。
static inline void dict_guard_tombs(VM& vm, Dict* d) {
  if (d->dead && d->elive + d->dead >= d->icap / 2) dict_rehash(vm, d, d->ecap);
}

// 按条目下标删除。dict.pop / set.pop 原先"先 dict_get 定位、再 dict_del 重新查找"
void dict_del_at(VM& vm, Handle<Dict> hd, uint32_t ei) {
  Root<Dict> d(vm, hd.value());
  if (ei >= d->esize || d->entries[ei].k == VAL_UNDEF) return;
  dict_tomb_slot(vm, d, ei);
  d->entries[ei].k = VAL_UNDEF;  // 死槽（迭代时跳过；rehash 时压缩）
  d->elive--;
  d->dead++;
  d->gen++;
  d->version++;
  dict_after_delete(vm, d, ei);
}

// 条目块转成带备注区的布局（既有序量都不是备注键——它们的备注位留 0 不读）。只在分配成功后才改动 d：失败抛错时字典原样
static void dict_make_generic(VM& vm, Dict* d) {
  size_t ne_bytes = dict_entries_bytes(d->ecap, true);
  bool e_inline = d->entries && dict_entries_inline(d);
  size_t oe_bytes = (d->entries && !e_inline) ? dict_entries_bytes(d->ecap, false) : 0;
  Entry* ne = (Entry*)gc_block_alloc_checked(vm, ne_bytes);
  if (d->entries && d->esize) memcpy(ne, d->entries, (size_t)d->esize * sizeof(Entry));
  if (d->entries && !e_inline) gc_block_free(vm, d->entries, oe_bytes);
  d->entries = ne;
  d->generic = 1;
  gc_payload_sub(vm, oe_bytes);
  gc_payload_add(vm, ne_bytes);  // 内联→外置时计全块；外置→外置时净增备注区
}

// 【审计 P1 2026-11-22·重入防御】pyl_eq 可跑用户 __eq__
bool dict_get_slow(VM& vm, Handle<Dict> hd, Value k, Value* out) {
  Dict* d = nullptr;
  RootScope rs(vm);
  auto sd = rs.slot(hd.value());
  auto sk = rs.slot(k);
  auto D = [&]() -> Dict* { return (Dict*)v_ptr(rs.get(sd)); };
  auto K = [&]() { return rs.get(sk); };
  d = D();
  if (d->elive == 0) return false;
  uint64_t h = pyl_hash(vm, K());
  uint32_t tries = 0;

restart:
  if (++tries > 64) pyl_error(vm, EXC_RUNTIME, "dictionary mutated during lookup");
  d = D();
  k = K();
  if (d->elive == 0) return false;  // 键的 __hash__ / 探测中的 __eq__ 把表清空了（dict_clear 释放索引表）
  const uint64_t gen0 = d->gen;  // 探测期间结构是否被 __eq__ 改动（64 位不截断）
  uint32_t j = (uint32_t)h & (d->icap - 1);
  while (d->index[j]) {  // pyl_eq 可重入并搬迁：每轮后重取 d/k
    if (d->index[j] != DICT_TOMB) {
      uint32_t ei = d->index[j] - 1;
      Value ek = d->entries[ei].k;
      if (ek != VAL_UNDEF) {
        Root<Value> lpek(RootLocalTag{}, vm, ek);
        // 先判同一 Value（identity）：NaN 等自不相等键靠同一对象命中（CPython dict 同型；
        // 审计-11 M7）。pyl_eq 仍可在 identity 为假时重入。
        if (ek == K() || pyl_eq(vm, ek, K())) {
          d = D();
          // 先校验 d->gen == gen0（与 d->index 非空）：__eq__ 调 d.clear 返回 True 时 index 已置空
          if (d->gen == gen0 && d->index && j < d->icap &&
              d->index[j] == ei + 1 && d->entries[ei].k == ek) {
            *out = d->entries[ei].v;
            return true;
          }
          goto restart;  // __eq__ 再入改了结构——按现态重探
        }
      }
    }
    // pyl_eq 返回 false 也可能改了结构（rehash 换了 index 数组 / 容量变了）
    d = D();
    k = K();
    if (d->gen != gen0) goto restart;
    j = (j + 1) & (d->icap - 1);
  }
  return false;
}
// 查找即插入。set.add 原形是 dict_get + dict_set：对同一个键算两遍pyl_hash、探两遍索引表（对象键的 __hash__ 还得现查类型槽）。
bool dict_add_if_absent_slow(VM& vm, Handle<Dict> hd, Value k, Value v) {
  Dict* d = nullptr;
  RootScope rs(vm);
  auto sd = rs.slot(hd.value());
  auto sk = rs.slot(k);
  auto sv = rs.slot(v);
  auto D = [&]() -> Dict* { return (Dict*)v_ptr(rs.get(sd)); };
  auto K = [&]() { return rs.get(sk); };
  auto V = [&]() { return rs.get(sv); };
  d = D();
  if (d->ecap == 0) dict_rehash(vm, d, DICT_INLINE_ECAP);
  uint64_t h = pyl_hash(vm, K());
  uint32_t tries = 0;

restart:
  // 重探计数（同 dict_set）：__eq__ 每次调用都改表时重探无法收敛——上限处报错
  if (++tries > 64) pyl_error(vm, EXC_RUNTIME, "dictionary mutated during lookup");
  d = D();
  k = K();
  v = V();
  if (d->icap == 0) dict_rehash(vm, d, DICT_INLINE_ECAP);  // 键的 __hash__ / 探测中的 __eq__ 把表清空了：重建
  dict_guard_tombs(vm, d);  // 非空槽将达半表先压缩（墓碑不变式的插入半边）
  const uint64_t gen0 = d->gen;  // 探测期间结构是否被 __eq__ 改动（64 位不截断）
  uint32_t j = (uint32_t)h & (d->icap - 1);
  while (d->index[j]) {  // pyl_eq 可重入并搬迁
    if (d->index[j] != DICT_TOMB) {
      uint32_t ei = d->index[j] - 1;
      Value ek = d->entries[ei].k;
      if (ek != VAL_UNDEF) {
        Root<Value> lpek(RootLocalTag{}, vm, ek);
        if (ek == K() || pyl_eq(vm, ek, K())) {
          d = D();
          if (d->gen == gen0 && d->index && j < d->icap &&
              d->index[j] == ei + 1 && d->entries[ei].k == ek)
            return false;  // 已存在（值不动）
          goto restart;    // __eq__ 再入改了结构——按现态重探
        }
      }
    }
    d = D();
    k = K();
    v = V();
    if (d->gen != gen0) goto restart;
    j = (j + 1) & (d->icap - 1);
  }
  d = D();
  k = K();
  v = V();
  if (d->esize == d->ecap) {
    dict_rehash(vm, d, d->ecap * 2);
    j = (uint32_t)h & (d->icap - 1);
    while (d->index[j]) j = (j + 1) & (d->icap - 1);
  }
  // 备注键首次入表：条目块转成带备注区的布局（失败抛错时 d 未动）
  if (key_needs_memo(k) && !d->generic) dict_make_generic(vm, d);
  d->entries[d->esize] = {k, v};
  if (d->generic) dict_memo(d)[d->esize] = h;  // 备注键：记下入表时的哈希（非备注键的位不读）
  d->index[j] = d->esize + 1;
  d->esize++; d->elive++;
  d->key_bloom |= dict_key_bloom_bit((uint32_t)h);
  d->gen++;    // 新键 = 尺寸变化：进行中的迭代器失效（Python RuntimeError 语义）
  d->version++;
  gc_barrier(vm, (GCObject*)d, k);
  gc_barrier(vm, (GCObject*)d, v);
  return true;
}
void dict_set_slow(VM& vm, Handle<Dict> hd, Value k, Value v) {
  // v8 搬迁：d/k/v 都能在 pyl_hash/pyl_eq 里被搬走。RootScope 槽是唯一真相，
  // 每次回调后从槽重新取址；本函数返回后调用方也必须重取（见 dict_set 调用点纪律）。
  Dict* d = nullptr;
  RootScope rs(vm);
  auto sd = rs.slot(hd.value());
  auto sk = rs.slot(k);
  auto sv = rs.slot(v);
  auto D = [&]() -> Dict* { return (Dict*)v_ptr(rs.get(sd)); };
  auto K = [&]() { return rs.get(sk); };
  auto V = [&]() { return rs.get(sv); };
  d = D();
  if (d->ecap == 0) dict_rehash(vm, d, DICT_INLINE_ECAP);
  uint64_t h = pyl_hash(vm, K());
  uint32_t tries = 0;

restart:
  if (++tries > 64) pyl_error(vm, EXC_RUNTIME, "dictionary mutated during lookup");
  d = D();
  k = K();
  v = V();
  if (d->icap == 0) dict_rehash(vm, d, DICT_INLINE_ECAP);  // 键的 __hash__ / 探测中的 __eq__ 把表清空了：重建（空的）索引表
  dict_guard_tombs(vm, d);  // 非空槽将达半表先压缩（墓碑不变式的插入半边，见其头注）
  const uint64_t gen0 = d->gen;  // 探测期间结构是否被 __eq__ 改动（64 位不截断）
  uint32_t j = (uint32_t)h & (d->icap - 1);
  while (d->index[j]) {  // pyl_eq 可重入并搬迁：每轮后重取 d/k/v
    if (d->index[j] != DICT_TOMB) {
      uint32_t ei = d->index[j] - 1;
      Value ek = d->entries[ei].k;
      if (ek != VAL_UNDEF) {
        Root<Value> lpek(RootLocalTag{}, vm, ek);
        if (ek == K() || pyl_eq(vm, ek, K())) {
          d = D();
          k = K();
          v = V();
          if (d->gen == gen0 && d->index && j < d->icap &&
              d->index[j] == ei + 1 && d->entries[ei].k == ek) {
            d->entries[ei].v = v;
            d->version++;  // 内容变更：IC 失效
            gc_barrier(vm, (GCObject*)d, v);
            return;
          }
          goto restart;  // __eq__ 再入改了结构——重探（未命中则走下方插入，语义正确）
        }
      }
    }
    // pyl_eq 返回 false 也可能改了结构（rehash 换了 index 数组 / 容量变了）
    d = D();
    k = K();
    v = V();
    if (d->gen != gen0) goto restart;
    j = (j + 1) & (d->icap - 1);
  }
  d = D();
  k = K();
  v = V();
  if (d->esize == d->ecap) {
    dict_rehash(vm, d, d->ecap * 2);
    j = (uint32_t)h & (d->icap - 1);
    while (d->index[j]) j = (j + 1) & (d->icap - 1);
  }
  // 备注键首次入表：条目块转成带备注区的布局（失败抛错时 d 未动）
  if (key_needs_memo(k) && !d->generic) dict_make_generic(vm, d);
  d->entries[d->esize] = {k, v};
  if (d->generic) dict_memo(d)[d->esize] = h;  // 备注键：记下入表时的哈希（非备注键的位不读）
  d->index[j] = d->esize + 1;
  d->esize++; d->elive++;
  d->key_bloom |= dict_key_bloom_bit((uint32_t)h);
  d->gen++;    // 新键 = 尺寸变化：进行中的迭代器失效（Python RuntimeError 语义）
  d->version++;
  gc_barrier(vm, (GCObject*)d, k);
  gc_barrier(vm, (GCObject*)d, v);
}
// entries 下标定位。
int32_t dict_find_index_slow(VM& vm, Handle<Dict> hd, Value k) {
  Dict* d = nullptr;
  RootScope rs(vm);
  auto sd = rs.slot(hd.value());
  auto sk = rs.slot(k);
  auto D = [&]() -> Dict* { return (Dict*)v_ptr(rs.get(sd)); };
  auto K = [&]() { return rs.get(sk); };
  d = D();
  if (d->elive == 0) return -1;
  uint64_t h = pyl_hash(vm, K());
  uint32_t tries = 0;

restart:
  if (++tries > 64) pyl_error(vm, EXC_RUNTIME, "dictionary mutated during lookup");
  d = D();
  k = K();
  if (d->elive == 0) return -1;  // 键的 __hash__ / 探测中的 __eq__ 把表清空了
  const uint64_t gen0 = d->gen;  // 探测期间结构是否被 __eq__ 改动（64 位不截断）
  uint32_t j = (uint32_t)h & (d->icap - 1);
  while (d->index[j]) {  // pyl_eq 可重入并搬迁
    if (d->index[j] != DICT_TOMB) {
      uint32_t ei = d->index[j] - 1;
      Value ek = d->entries[ei].k;
      if (ek != VAL_UNDEF) {
        Root<Value> lpek(RootLocalTag{}, vm, ek);
        if (ek == K() || pyl_eq(vm, ek, K())) {
          d = D();
          if (d->gen == gen0 && d->index && j < d->icap &&
              d->index[j] == ei + 1 && d->entries[ei].k == ek) return (int32_t)ei;
          goto restart;
        }
      }
    }
    d = D();
    k = K();
    if (d->gen != gen0) goto restart;
    j = (j + 1) & (d->icap - 1);
  }
  return -1;
}

bool dict_del_slow(VM& vm, Handle<Dict> hd, Value k) {
  Dict* d = nullptr;
  RootScope rs(vm);
  auto sd = rs.slot(hd.value());
  auto sk = rs.slot(k);
  auto D = [&]() -> Dict* { return (Dict*)v_ptr(rs.get(sd)); };
  auto K = [&]() { return rs.get(sk); };
  d = D();
  if (d->elive == 0) return false;
  uint64_t h = pyl_hash(vm, K());
  uint32_t tries = 0;

restart:
  if (++tries > 64) pyl_error(vm, EXC_RUNTIME, "dictionary mutated during lookup");
  d = D();
  k = K();
  if (d->elive == 0) return false;  // 键的 __hash__ / 探测中的 __eq__ 把表清空了
  const uint64_t gen0 = d->gen;  // 探测期间结构是否被 __eq__ 改动（64 位不截断）
  uint32_t j = (uint32_t)h & (d->icap - 1);
  while (d->index[j]) {  // pyl_eq 可重入并搬迁
    if (d->index[j] != DICT_TOMB) {
      uint32_t ei = d->index[j] - 1;
      Value ek = d->entries[ei].k;
      if (ek != VAL_UNDEF) {
        Root<Value> lpek(RootLocalTag{}, vm, ek);
        if (ek == K() || pyl_eq(vm, ek, K())) {
          d = D();
          if (!(d->gen == gen0 && d->index && j < d->icap &&
                d->index[j] == ei + 1 && d->entries[ei].k == ek)) goto restart;
          d->entries[ei].k = VAL_UNDEF;  // 死槽（迭代时跳过；rehash 时压缩）
          d->index[j] = DICT_TOMB;
          d->elive--; d->dead++;
          d->gen++;
          d->version++;
          dict_after_delete(vm, d, ei);
          return true;
        }
      }
    }
    d = D();
    k = K();
    if (d->gen != gen0) goto restart;
    j = (j + 1) & (d->icap - 1);
  }
  return false;
}

// ---- 非重入键快路径（P1-1） ----
// 适用条件：dict 从未收过备注键（!generic：条目键全是 hash_plain / pyl_eq 不跑用户代码的类型），
// 且查询键本身也非重入（排除 instance/tuple/set/decimal/slice/plugin）。
// 无重入门控后探测期间 d 与条目块不可能被搬移/改动：去掉 RootScope/pin/gen/restart 开销。
static inline bool dict_key_plain(Value k) {
  if (!v_is_ptr(k)) return true;
  uint8_t t = v_ptr(k)->tt;
  return !(t == T_INSTANCE || t == T_TUPLE || t == T_SET || t == T_DECIMAL ||
           t == T_SLICE || t == T_PLUGIN);
}

static bool dict_get_plain(VM& vm, Handle<Dict> hd, Value k, Value* out, bool* applied) {
  NoGCGuard ng(vm);
  Dict* d = hd.raw(ng);
  if (d->elive == 0 || d->icap == 0) { *applied = true; return false; }
  uint64_t h = pyl_hash(vm, k);  // 可抛 TypeError（不可哈希），与慢路径同口径
  uint32_t mask = d->icap - 1, j = (uint32_t)h & mask;
  for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
    uint32_t s = d->index[j];
    if (!s) { *applied = true; return false; }
    if (s == DICT_TOMB) continue;
    uint32_t ei = s - 1;
    Value ek = d->entries[ei].k;
    if (ek == VAL_UNDEF) continue;
    if (!dict_key_plain(ek)) { *applied = false; return false; }
    if (ek == k || pyl_eq(vm, ek, k)) { *out = d->entries[ei].v; *applied = true; return true; }
  }
  *applied = true;
  return false;
}

// 插入或覆盖；overwrite=false 时命中不动值（dict_add_if_absent 语义）。返回 true=新插入。
static bool dict_upsert_plain(VM& vm, Handle<Dict> hd, Value k, Value v, bool overwrite, bool* applied) {
  NoGCGuard ng(vm);
  Dict* d = hd.raw(ng);
  if (d->ecap == 0) dict_rehash(vm, d, DICT_INLINE_ECAP);
  dict_guard_tombs(vm, d);
  uint64_t h = pyl_hash(vm, k);
  uint32_t mask = d->icap - 1, j = (uint32_t)h & mask;
  for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
    uint32_t s = d->index[j];
    if (!s) break;
    if (s == DICT_TOMB) continue;
    uint32_t ei = s - 1;
    Value ek = d->entries[ei].k;
    if (ek == VAL_UNDEF) continue;
    if (!dict_key_plain(ek)) { *applied = false; return false; }
    if (ek == k || pyl_eq(vm, ek, k)) {
      if (overwrite) {
        d->entries[ei].v = v;
        d->version++;
        gc_barrier(vm, (GCObject*)d, v);
      }
      *applied = true;
      return false;
    }
  }
  if (d->esize == d->ecap) {
    dict_rehash(vm, d, d->ecap * 2);
    mask = d->icap - 1;
    j = (uint32_t)h & mask;
    while (d->index[j]) j = (j + 1) & mask;
  }
  d->entries[d->esize] = {k, v};
  d->index[j] = d->esize + 1;
  d->esize++; d->elive++;
  d->key_bloom |= dict_key_bloom_bit((uint32_t)h);
  d->gen++;
  d->version++;
  gc_barrier(vm, (GCObject*)d, k);
  gc_barrier(vm, (GCObject*)d, v);
  *applied = true;
  return true;
}

static int32_t dict_find_index_plain(VM& vm, Handle<Dict> hd, Value k, bool* applied) {
  NoGCGuard ng(vm);
  Dict* d = hd.raw(ng);
  if (d->elive == 0 || d->icap == 0) { *applied = true; return -1; }
  uint64_t h = pyl_hash(vm, k);
  uint32_t mask = d->icap - 1, j = (uint32_t)h & mask;
  for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
    uint32_t s = d->index[j];
    if (!s) { *applied = true; return -1; }
    if (s == DICT_TOMB) continue;
    uint32_t ei = s - 1;
    Value ek = d->entries[ei].k;
    if (ek == VAL_UNDEF) continue;
    if (!dict_key_plain(ek)) { *applied = false; return -1; }
    if (ek == k || pyl_eq(vm, ek, k)) { *applied = true; return (int32_t)ei; }
  }
  *applied = true;
  return -1;
}

static bool dict_del_plain(VM& vm, Handle<Dict> hd, Value k, bool* applied) {
  NoGCGuard ng(vm);
  Dict* d = hd.raw(ng);
  if (d->elive == 0 || d->icap == 0) { *applied = true; return false; }
  uint64_t h = pyl_hash(vm, k);
  uint32_t mask = d->icap - 1, j = (uint32_t)h & mask;
  for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
    uint32_t s = d->index[j];
    if (!s) { *applied = true; return false; }
    if (s == DICT_TOMB) continue;
    uint32_t ei = s - 1;
    Value ek = d->entries[ei].k;
    if (ek == VAL_UNDEF) continue;
    if (!dict_key_plain(ek)) { *applied = false; return false; }
    if (ek == k || pyl_eq(vm, ek, k)) {
      d->entries[ei].k = VAL_UNDEF;
      d->index[j] = DICT_TOMB;
      d->elive--; d->dead++;
      d->gen++;
      d->version++;
      dict_after_delete(vm, d, ei);
      *applied = true;
      return true;
    }
  }
  *applied = true;
  return false;
}

// 公共入口：非 generic 表 + 非重入键走快路径；字符串键直接走专用变体。
bool dict_get(VM& vm, Handle<Dict> hd, Value k, Value* out) {
  if (!hd->generic) {
    if (v_is_ptr(k) && v_ptr(k)->tt == T_STR)
      return dict_get_str(vm, hd, (Str*)v_ptr(k), out);
    if (dict_key_plain(k)) {
      bool applied = false;
      bool r = dict_get_plain(vm, hd, k, out, &applied);
      if (applied) return r;
    }
  }
  return dict_get_slow(vm, hd, k, out);
}
bool dict_add_if_absent(VM& vm, Handle<Dict> hd, Value k, Value v) {
  if (!hd->generic && dict_key_plain(k)) {
    bool applied = false;
    bool inserted = dict_upsert_plain(vm, hd, k, v, false, &applied);
    if (applied) return inserted;
  }
  return dict_add_if_absent_slow(vm, hd, k, v);
}
void dict_set(VM& vm, Handle<Dict> hd, Value k, Value v) {
  if (!hd->generic) {
    if (v_is_ptr(k) && v_ptr(k)->tt == T_STR) { dict_set_str(vm, hd, (Str*)v_ptr(k), v); return; }
    if (dict_key_plain(k)) {
      bool applied = false;
      dict_upsert_plain(vm, hd, k, v, true, &applied);
      if (applied) return;
    }
  }
  dict_set_slow(vm, hd, k, v);
}
int32_t dict_find_index(VM& vm, Handle<Dict> hd, Value k) {
  if (!hd->generic) {
    if (v_is_ptr(k) && v_ptr(k)->tt == T_STR)
      return dict_find_index_str(vm, hd, (Str*)v_ptr(k));
    if (dict_key_plain(k)) {
      bool applied = false;
      int32_t ei = dict_find_index_plain(vm, hd, k, &applied);
      if (applied) return ei;
    }
  }
  return dict_find_index_slow(vm, hd, k);
}
bool dict_del(VM& vm, Handle<Dict> hd, Value k) {
  if (!hd->generic) {
    if (v_is_ptr(k) && v_ptr(k)->tt == T_STR) return dict_del_str(vm, hd, (Str*)v_ptr(k));
    if (dict_key_plain(k)) {
      bool applied = false;
      bool r = dict_del_plain(vm, hd, k, &applied);
      if (applied) return r;
    }
  }
  return dict_del_slow(vm, hd, k);
}

// ---- 字符串键专用变体 ----
// 探测核：哈希取 k->hash（= pyl_hash(T_STR)；u32str 同文本同哈希）
static int32_t dict_probe_str(VM& vm, Dict* d, Str* k, uint32_t* slot) {
  if (d->elive == 0) return -1;
  uint32_t j = str_hash_lazy(k) & (d->icap - 1);
  while (d->index[j]) {
    if (d->index[j] != DICT_TOMB) {
      uint32_t ei = d->index[j] - 1;
      Value ek = d->entries[ei].k;
      if (v_is_ptr(ek)) {
        GCObject* o = v_ptr(ek);
        if ((o->tt == T_STR && str_eq((Str*)o, k)) ||
            (o->tt == T_U32STR && u32str_eq_str(vm, (U32Str*)o, k))) {
          *slot = j;
          return (int32_t)ei;
        }
      }
    }
    j = (j + 1) & (d->icap - 1);
  }
  return -1;
}
bool dict_get_str(VM& vm, Handle<Dict> hd, Str* k, Value* out) {
  if (hd->generic) return dict_get(vm, hd, v_ptrv(k), out);
  NoGCGuard ng(vm);
  Dict* d = hd.raw(ng);
  uint32_t slot;
  int32_t ei = dict_probe_str(vm, d, k, &slot);
  if (ei < 0) return false;
  *out = d->entries[ei].v;
  return true;
}
// VM 内部元数据/属性读：即使表因用户塞入非 str 键而置 generic，也只按 str 键探测，
// 不走 dict_get_slow 的 __hash__/__eq__。异常 __context__/__traceback__ 等路径必须用它。
bool dict_get_str_internal(VM& vm, Handle<Dict> hd, Str* k, Value* out) {
  NoGCGuard ng(vm);
  Dict* d = hd.raw(ng);
  uint32_t slot;
  int32_t ei = dict_probe_str(vm, d, k, &slot);
  if (ei < 0) return false;
  *out = d->entries[ei].v;
  return true;
}
// 无临时 Str 的字符串键查找：按 <a><sep><b> 字节流直接 FNV 探测（sep 插入由 has_sep 控制）。
// 只匹配 T_STR 键（类注册表/显式 classes 表键均为 Str；U32Str 键不在该调用域）。
static bool dict_probe_str_parts(Dict* d, const char* a, uint32_t an, bool has_sep, char sep,
                                 const char* b, uint32_t bn, Value* out) {
  if (!d || d->elive == 0 || !d->index) return false;
  uint64_t h = 1469598103934665603ull;
  auto put = [&](const char* p, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
      h ^= (uint8_t)p[i];
      h *= 1099511628211ull;
    }
  };
  put(a, an);
  if (has_sep) {
    h ^= (uint8_t)sep;
    h *= 1099511628211ull;
  }
  put(b, bn);
  uint32_t hv = (uint32_t)(h ^ (h >> 32));
  uint32_t mask = d->icap - 1;
  uint32_t j = hv & mask;
  uint64_t total = (uint64_t)an + (has_sep ? 1 : 0) + bn;
  while (d->index[j]) {
    if (d->index[j] != DICT_TOMB) {
      Entry& e = d->entries[d->index[j] - 1];
      if (v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR) {
        Str* key = (Str*)v_ptr(e.k);
        if ((uint64_t)key->len == total) {
          uint32_t off = 0;
          bool ok = an == 0 || memcmp(key->data, a, an) == 0;
          off = an;
          if (ok && has_sep) {
            if (key->data[off] != sep) ok = false;
            off++;
          }
          if (ok && bn && memcmp(key->data + off, b, bn) != 0) ok = false;
          if (ok) {
            *out = e.v;
            return true;
          }
        }
      }
    }
    j = (j + 1) & mask;
  }
  return false;
}
bool dict_get_str_join_view(VM& vm, Handle<Dict> hd, const char* a, uint32_t an, char sep,
                            const char* b, uint32_t bn, Value* out) {
  NoGCGuard ng(vm);
  return dict_probe_str_parts(hd.raw(ng), a, an, true, sep, b, bn, out);
}
bool dict_get_str_view(VM& vm, Handle<Dict> hd, const char* p, uint32_t n, Value* out) {
  NoGCGuard ng(vm);
  return dict_probe_str_parts(hd.raw(ng), p, n, false, 0, nullptr, 0, out);
}
int32_t dict_find_index_str(VM& vm, Handle<Dict> hd, Str* k) {
  if (hd->generic) return dict_find_index(vm, hd, v_ptrv(k));
  NoGCGuard ng(vm);
  Dict* d = hd.raw(ng);
  uint32_t slot;
  return dict_probe_str(vm, d, k, &slot);
}
static void dict_set_str_impl(VM& vm, Handle<Dict> hd, Str* k, Value v) {
  NoGCGuard ng(vm);
  Dict* d = hd.raw(ng);
  if (d->ecap == 0) dict_rehash(vm, d, DICT_INLINE_ECAP);
  dict_guard_tombs(vm, d);  // 本路径落位可复用墓碑、不靠条目数组满来重建——守护尤须在探测之前
  uint32_t slot;
  int32_t ei = dict_probe_str(vm, d, k, &slot);
  Value kv = v_ptrv(k);
  if (ei >= 0) {
    d->entries[ei].v = v;
    d->version++;  // 内容变更：IC 失效
    gc_barrier(vm, (GCObject*)d, v);
    return;
  }
  if (d->esize == d->ecap) dict_rehash(vm, d, d->ecap * 2);
  // 落位：探测环上第一个空槽或墓碑（探测核未命中 ⇒ 环上必有）
  uint32_t j = str_hash_lazy(k) & (d->icap - 1);
  while (d->index[j] && d->index[j] != DICT_TOMB) j = (j + 1) & (d->icap - 1);
  // 复用墓碑槽：dead 自批次5A-A2 起计"索引表墓碑数"（见 dict_after_delete）
  if (d->index[j]) d->dead--;
  d->entries[d->esize] = {kv, v};  // 键是 str：非备注键，不写备注区
  d->index[j] = d->esize + 1;
  d->esize++; d->elive++;
  d->key_bloom |= dict_key_bloom_bit(str_hash_lazy(k));
  d->gen++;    // 新键 = 尺寸变化：进行中的迭代器失效（Python RuntimeError 语义）
  d->version++;
  gc_barrier(vm, (GCObject*)d, kv);
  gc_barrier(vm, (GCObject*)d, v);
}
void dict_set_str(VM& vm, Handle<Dict> hd, Str* k, Value v) {
  if (hd->generic) { dict_set(vm, hd, v_ptrv(k), v); return; }
  dict_set_str_impl(vm, hd, k, v);
}
// 内部 str 键写：generic 表也只走字符串探测/落位，不调用用户 __hash__/__eq__。
// 仅用于 VM 自有的内部属性（异常 __context__/__traceback__、类元数据等）。
void dict_set_str_internal(VM& vm, Handle<Dict> hd, Str* k, Value v) {
  dict_set_str_impl(vm, hd, k, v);
}
bool dict_del_str(VM& vm, Handle<Dict> hd, Str* k) {
  if (hd->generic) return dict_del(vm, hd, v_ptrv(k));
  NoGCGuard ng(vm);
  Dict* d = hd.raw(ng);
  uint32_t slot = 0;
  int32_t ei = dict_probe_str(vm, d, k, &slot);
  if (ei < 0) return false;
  d->entries[ei].k = VAL_UNDEF;  // 死槽（迭代时跳过；rehash 时压缩）
  d->index[slot] = DICT_TOMB;
  d->elive--; d->dead++;
  d->gen++;
  d->version++;
  dict_after_delete(vm, d, (uint32_t)ei);
  return true;
}
// 清扫窗口/析构路径专用：删 int 键但【不做删除后整理】——dict_after_delete 的 rehash 会
// 分配，OOM 异常会打断 sweep。墓碑按正常语义保留，后续插入/删除的守护会整理。
// 键恒为 int（Python 侧 int48 立即数）时哈希是纯计算，无用户代码、无分配。
bool dict_del_int_no_rehash(VM& vm, Handle<Dict> hd, int64_t k) {
  Value kv = pyl_int(vm, k);
  if (hd->generic || hd->icap == 0 || hd->elive == 0) return dict_del(vm, hd, kv);
  NoGCGuard ng(vm);
  Dict* d = hd.raw(ng);
  uint64_t h = hash_plain(vm, kv);
  uint32_t mask = d->icap - 1, j = (uint32_t)h & mask;
  for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
    uint32_t s = d->index[j];
    if (!s) return false;
    if (s == DICT_TOMB) continue;
    uint32_t ei = s - 1;
    Value ek = d->entries[ei].k;
    if (ek == VAL_UNDEF) continue;
    if (!dict_key_plain(ek)) return dict_del(vm, hd, kv);  // 罕见：保守走原路径
    if (pyl_eq(vm, ek, kv)) {
      d->entries[ei].k = VAL_UNDEF;
      d->index[j] = DICT_TOMB;
      d->elive--; d->dead++;
      d->gen++;
      d->version++;
      return true;
    }
  }
  return false;
}
bool set_add_str(VM& vm, Handle<Set> hs, Str* k) {
  Root<Set> s(vm, hs.value());
  if (s->frozen)
    pyl_error(vm, EXC_ATTRIBUTE, "'frozenset' object has no attribute 'add'");
  // 一条 dict_add_if_absent：查找与插入共用一次哈希/探测。泛型表的 __eq__ 可搬迁 Set，
  // Rooted 根槽跨调用保持最新地址。
  return dict_add_if_absent(vm, ::pyl::root_arg(vm, s->items), v_ptrv(k), VAL_NONE);
}
// ---------------- hash / eq / cmp ----
// 容器递归深度护栏（异常时经 CxxGuard 自动减回，防自引用或深层嵌套 C 栈溢出）
struct CmpDepthGuard {
  uint32_t* p = nullptr;
  ~CmpDepthGuard() { if (p) (*p)--; }
};
static inline CmpDepthGuard cmp_depth_enter(VM& vm) {
  if (vm.cmp_depth >= 500)
    pyl_error(vm, EXC_RUNTIME, "maximum recursion depth exceeded in comparison");
  vm.cmp_depth++;
  return CmpDepthGuard{&vm.cmp_depth};
}

// 备注键的哈希（实例 / 元组 / frozenset / decimal——可能跑用户代码）
// object.__hash__ 槽入口：身份哈希（CPython PyObject_GenericHash 同型），绝不回派用户 __hash__。
uint64_t pyl_identity_hash(VM& vm, Value v) {
  PYL_APICHECK_VALUE(vm, v, "pyl_identity_hash");
  if (!v_is_ptr(v)) return hash_plain(vm, v);
  return mix64(gc_obj_uid(vm, v_ptr(v)));
}

uint64_t pyl_hash(VM& vm, Value v) {
  PYL_APICHECK_VALUE(vm, v, "pyl_hash");
  if (!v_is_ptr(v)) return hash_plain(vm, v);
  GCObject* o = v_ptr(v);
  switch (o->tt) {
    case T_TUPLE: {
      Tuple* t = (Tuple*)o;
      if (!t->hash_ok) {
        CmpDepthGuard dg = cmp_depth_enter(vm);
        Root<Value> pt(vm, v);  // 嵌套元组元素 __hash__ 可能清空外层容器并 GC（元组也可能被搬迁）
        uint64_t h = 1469598103934665603ull;
        for (uint32_t i = 0;; i++) {  // nogc: 逐元素递归求哈希，只产出整数
          t = (Tuple*)v_ptr(pt.get());
          if (i >= t->len) break;
          h ^= pyl_hash(vm, t->items[i]);
          h *= 1099511628211ull;
        }
        t = (Tuple*)v_ptr(pt.get());
        t->hash = (uint32_t)(h ^ (h >> 32));
        t->hash_ok = 1;
      }
      return t->hash;
    }
    case T_INSTANCE: {
      Instance* in = (Instance*)o;
      uint64_t iuid = gc_obj_uid(vm, o);  // 跨 __hash__ 回调搬迁后仍稳定的身份号（先取值再用）
      Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_HASH));
      if (f == VAL_NONE)  // __hash__ = None：类不可哈希（CPython 惯用法；先于载荷判定）
        pyl_error(vm, EXC_TYPE, "unhashable type: '%s'",
                  in->type->name ? in->type->name->data : "?");
      // 内建载荷：不可变标量/元组子类取载荷哈希——与等值裸值同哈希（相等比较按载荷）
      Value pl = inst_payload(in);
      if (pl != VAL_UNDEF && !(v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION)) {
        uint8_t pk = in->type->payload_kind;
        if (pk == PK_TUPLE || pk == PK_STR || pk == PK_BYTES || pk == PK_INT || pk == PK_FLOAT)
          return pyl_hash(vm, pl);
        pyl_error(vm, EXC_TYPE, "unhashable type: '%s'",
                  in->type->name ? in->type->name->data : "?");
      }
      if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
        // 传不钉：v 只作为实参传给 pyl_call（入口先压栈成根），调用后不再解引用——无需 pin
        Value r = pyl_call(vm, f, &v, 1);
        int64_t i;
        if (v_as_int64(vm, r, &i)) return mix64((uint64_t)i);
        if (v_is_bigint(r)) return mix64(hash_plain(vm, r));
        pyl_error(vm, EXC_TYPE, "__hash__ method should return an integer");
      }
      return mix64(iuid);  // 默认 identity hash
    }
    case T_SET: {
      Set* s = (Set*)o;
      if (!s->frozen)
        pyl_error(vm, EXC_TYPE, "unhashable type: 'set'");  // frozenset 可哈希（元素无序和）
      CmpDepthGuard dg = cmp_depth_enter(vm);
      Root<Value> ps(vm, v);  // 嵌套 frozenset 元素 __hash__ 可能清空外层容器并 GC（集合也可能被搬迁）
      uint64_t h = 0;
      for (uint32_t i = 0;; i++) {  // nogc: 逐元素递归求哈希，只产出整数
        s = (Set*)v_ptr(ps.get());
        if (i >= s->items->esize) break;
        if (s->items->entries[i].k == VAL_UNDEF) continue;
        h += pyl_hash(vm, s->items->entries[i].k);  // 加法交换群：与迭代次序无关
      }
      return mix64(h);
    }
    case T_DECIMAL:
      return dec_hash(vm, (Decimal*)o);
    case T_BYTEARRAY:
      pyl_error(vm, EXC_TYPE, "unhashable type: 'bytearray'");  // 可变容器（同 list/set）
    case T_ARRAY:
      pyl_error(vm, EXC_TYPE, "unhashable type: 'array'");
    case T_LIST:
      pyl_error(vm, EXC_TYPE, "unhashable type: 'list'");
    case T_DICT:
      pyl_error(vm, EXC_TYPE, "unhashable type: 'dict'");
    case T_DICTVIEW: {
      DictView* dv = (DictView*)o;
      const char* n = dv->kind == 0 ? "dict_keys" : (dv->kind == 1 ? "dict_values" : "dict_items");
      pyl_error(vm, EXC_TYPE, "unhashable type: '%s'", n);
    }
    case T_MAPPINGPROXY:
      pyl_error(vm, EXC_TYPE, "unhashable type: 'mappingproxy'");
    case T_MEMVIEW: {  // memoryview（本次轮）：CPython memory_hash 同款
      MemView* m = (MemView*)o;
      if (m->hash_ok) return m->hash;
      mv_check_live(vm, m);
      if (!m->readonly)
        pyl_error(vm, EXC_VALUE, "cannot hash writable memoryview object");
      if (m->fmt != 'B' && m->fmt != 'b' && m->fmt != 'c')
        pyl_error(vm, EXC_VALUE, "memoryview: hashing is restricted to formats 'B', 'b' or 'c'");
      m->hash = mv_hash_bytes(m);
      m->hash_ok = 1;
      return m->hash;
    }
    case T_SLICE: {  // 三分量哈希（CPython 3.12+ 可哈希；槽位任意值——分量可能跑用户 __hash__）
      CmpDepthGuard dg = cmp_depth_enter(vm);
      Root<Value> ps(RootLocalTag{}, vm, v);  // 分量 __hash__ 可能清空持有容器并 GC
      uint64_t h = 1469598103934665603ull;
      for (int i = 0; i < 3; i++) {  // nogc: 逐分量递归求哈希，只产出整数（tuple 同型 FNV）
        Slice* s = (Slice*)v_ptr(v);
        Value c = i == 0 ? s->start : (i == 1 ? s->stop : s->step);
        h ^= pyl_hash(vm, c);
        h *= 1099511628211ull;
      }
      return (uint32_t)(h ^ (h >> 32));
    }
    default: return hash_plain(vm, v);  // str/int64/bigint/range/bytes/u32str + identity 族
  }
}

// int64 与 double 的精确比较（x86 下 long double 有 64 位尾数，i64 精确）
static int cmp_i64_dbl(int64_t i, double d) {
  if (d != d) return 2;  // NaN 无序
  if (d >= 9223372036854775808.0) return -1;
  if (d < -9223372036854775808.0) return 1;
  long double li = (long double)i, ld = (long double)d;
  if (li < ld) return -1;
  if (li > ld) return 1;
  return 0;
}

// 视图物化为临时 set（keys/items 的集合运算与相等比较用；挂根由调用方负责）L3 守卫化（余量迁移轮②）
Set* pyl_dictview_as_set(VM& vm, Handle<DictView> hv) {
  Root<DictView> v(vm, hv.value());
  Root<Set> s(vm, pyl_new_set(vm, false));
  Root<DictView> rv(vm, v);
  Root<Value> eg(vm, VAL_NONE);  // 元组建中临时根（items 路径）
  for (uint32_t i = 0; ; i++) {  // nogc: 每轮只调 dict_set，本轮不产出对象
    DictView* dv = rv.get();
    if (!dv->d->entries || i >= dv->d->esize) break;
    if (dv->d->entries[i].k == VAL_UNDEF) continue;
    Value elem;
    if (dv->kind == 0) {
      elem = dv->d->entries[i].k;
    } else {
      Value kv[2] = {dv->d->entries[i].k, dv->d->entries[i].v};
      elem = v_ptrv(pyl_new_tuple(vm, kv, 2));
    }
    // keys 分支的 elem 是源 dict 的借用引用：__hash__ 重入删键并 GC 后可能失根。
    // 两分支统一 rebind，保持与仓库其它借用元素路径同纪律。
    eg.rebind(elem);
    dict_set(vm, ::pyl::root_arg(vm, s->items), elem, VAL_NONE);
    eg.rebind(VAL_NONE);
  }
  return s;
}

// __ne__ 优先（CPython 语义：!= 先查 __ne__，未定义回落 !__eq__；左实例先、右实例反射）
bool pyl_ne(VM& vm, Value a, Value b) {
  PYL_APICHECK_VALUE(vm, a, "pyl_ne.a");
  PYL_APICHECK_VALUE(vm, b, "pyl_ne.b");
  Root<Value> pa(RootLocalTag{}, vm, a), pb(RootLocalTag{}, vm, b);
  for (int i = 0; i < 2; i++) {  // nogc: 至多 2 轮（两侧操作数），只取布尔结果
    Value lhs = i ? b : a;
    if (v_is_ptr(lhs) && v_ptr(lhs)->tt == T_INSTANCE) {
      Value f = type_find_attr(vm, ((Instance*)v_ptr(lhs))->type, pyl_rstr(vm, RID_NE));
      if (f != VAL_UNDEF) {
        Value args[2] = {lhs, i ? a : b};
        Value r = pyl_call(vm, f, args, 2);
        // NotImplemented：本侧未实现——试对侧 __ne__，再回落 !__eq__（CPython 同）
        if (!v_is_notimpl(vm, r)) return v_truthy_raw(r);
      }
    }
  }
  return !pyl_eq(vm, a, b);
}

// 相等比较用的操作数：带内建载荷、且类 MRO 上没有脚本 __eq__ 的实例 → 载荷
static inline Value payload_for_eq(VM& vm, Value v) {
  if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
    Instance* in = (Instance*)v_ptr(v);
    Value pl = inst_payload(in);
    if (pl != VAL_UNDEF) {
      Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_EQ));
      if (!(v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION)) return pl;
    }
  }
  return v;
}

// BigInt 与 double 非抛错比较：-1/0/1，NaN 返回 2（避免 10**400 == 1.0 抛 OverflowError）
static int bi_cmp_double_nothrow(BigInt* x, double d) {
  if (d != d) return 2;
  if (std::isinf(d)) return d > 0 ? -1 : 1;
  if (x->len > 35) return x->neg ? -1 : 1;  // 10^(9*35)=1e315 > DBL_MAX
  double dx = 0.0;
  for (uint32_t i = x->len; i-- > 0;) dx = dx * 1e9 + (double)x->limbs[i];
  if (x->neg) dx = -dx;
  if (std::isinf(dx)) return x->neg ? -1 : 1;
  return dx < d ? -1 : dx > d ? 1 : 0;
}

bool pyl_eq(VM& vm, Value a, Value b) {
  PYL_APICHECK_VALUE(vm, a, "pyl_eq.a");
  PYL_APICHECK_VALUE(vm, b, "pyl_eq.b");
  // decimal 数值相等：置于 a==b 捷径之前（NaN 自等亦 False——CPython 语义）
  if (v_is_decimal(a) || v_is_decimal(b)) {
    Value o = v_is_decimal(a) ? b : a;
    if (v_is_decimal(o) || v_is_int_kind(vm, o) || v_is_bigint(o) || v_is_double(o))
      return dec_eq_values(vm, a, b);
    return false;
  }
  // mappingproxy 按字典内容比较
  if (v_is_mappingproxy(a) || v_is_mappingproxy(b)) {
    a = mp_unwrap(a);
    b = mp_unwrap(b);
  }
  if (a == b) {
    if (v_is_double(a)) return v_dbl(a) == v_dbl(b);  // NaN!=NaN；0.0==-0.0 由位模式不同进入数值比较
    return true;
  }
  // 内建载荷：先换成裸值再做数值/容器快路（脚本 __eq__ 存在时保留实例）
  a = payload_for_eq(vm, a);
  b = payload_for_eq(vm, b);
  bool an = v_is_num(a), bn = v_is_num(b);
  if (an && bn) {
    int64_t ia, ib;
    if (v_is_double(a) && v_is_double(b)) return v_dbl(a) == v_dbl(b);
    if (v_is_bigint(a) || v_is_bigint(b)) {
      // 表示域互斥：bigint 与 i64 值永不相等；bigint 与 float 经 double（精度受限）
      if (v_is_bigint(a) && v_is_bigint(b)) {
        BigInt* x = (BigInt*)v_ptr(a);
        BigInt* y = (BigInt*)v_ptr(b);
        return x->neg == y->neg && x->len == y->len &&
               memcmp(x->limbs, y->limbs, x->len * sizeof(uint32_t)) == 0;
      }
      if (v_is_bigint(a)) {  // bigint vs int48/Int64/double
        if (v_is_double(b)) return bi_cmp_double_nothrow((BigInt*)v_ptr(a), v_dbl(b)) == 0;
        return false;  // 域互斥
      }
      if (v_is_double(a)) return bi_cmp_double_nothrow((BigInt*)v_ptr(b), v_dbl(a)) == 0;
      return false;
    }
    if (v_is_double(a)) { v_as_int64(vm, b, &ib); return cmp_i64_dbl(ib, v_dbl(a)) == 0; }
    if (v_is_double(b)) { v_as_int64(vm, a, &ia); return cmp_i64_dbl(ia, v_dbl(b)) == 0; }
    v_as_int64(vm, a, &ia); v_as_int64(vm, b, &ib);
    return ia == ib;
  }
  // 内建载荷：类 MRO 上没有脚本定义的 __eq__ 时按载荷内容比较——上面的
  // payload_for_eq 已换好载荷，这里直接走同标签容器比较（勿重复调用：MRO 查找有成本）。
  if (!v_is_ptr(a) || !v_is_ptr(b)) {
    // 实例与其他：调用 __eq__（左侧优先，右侧反射兜底）
    auto try_eq = [&](Value lhs, Value rhs) -> bool {
      if (v_is_ptr(lhs) && v_ptr(lhs)->tt == T_INSTANCE) {
        Instance* in = (Instance*)v_ptr(lhs);
        Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_EQ));
        if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
          Value args[2] = {lhs, rhs};
          // 传不钉：双侧操作数只作为实参传出（入口压栈成根），调用后不再解引用——无需 pin；rhs 为调用方 fresh 容器时同样成立
          Value r = pyl_call(vm, f, args, 2);
          // NotImplemented：本侧未实现——视同假，交反射/恒等兜底
          return !v_is_notimpl(vm, r) && v_truthy_raw(r);
        }
      }
      return false;
    };
    if (try_eq(a, b)) return true;
    if (v_is_ptr(b) && v_ptr(b)->tt == T_INSTANCE && (!v_is_ptr(a) || v_ptr(a)->tt != T_INSTANCE))
      return try_eq(b, a);  // 右侧实例反射
    return false;
  }
  GCObject* oa = v_ptr(a), * ob = v_ptr(b);
  if (oa->tt != ob->tt) {
    // 左侧实例 __eq__ 优先，失败后右侧实例反射（Python 反射协议近似）
    auto try_eq_one = [&](Value lhs, Value rhs) -> bool {
      if (v_is_ptr(lhs) && v_ptr(lhs)->tt == T_INSTANCE) {
        Instance* in = (Instance*)v_ptr(lhs);
        Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_EQ));
        if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
          Value args[2] = {lhs, rhs};
          Value r = pyl_call(vm, f, args, 2);  // 传不钉：同 try_eq
          return !v_is_notimpl(vm, r) && v_truthy_raw(r);  // NotImplemented：同 try_eq
        }
      }
      return false;
    };
    Root<Value> lpa(RootLocalTag{}, vm, a), lpb(RootLocalTag{}, vm, b);
    if (try_eq_one(a, b)) return true;
    oa = v_ptr(a);
    ob = v_ptr(b);
    // bytes/bytearray 跨类型按内容相等（CPython：b'a' == bytearray(b'a') 为 True）
    if (v_is_byteslike(a) && v_is_byteslike(b)) return bytes_content_eq(a, b);
    // u32str ↔ str 文本等价：同文本即相等（零分配，hash 同值）
    if (v_is_u32str(a) || v_is_u32str(b)) {
      Value u = v_is_u32str(a) ? a : b, s = v_is_u32str(a) ? b : a;
      if (v_is_ptr(s) && v_ptr(s)->tt == T_STR)
        return u32str_eq_str(vm, (U32Str*)v_ptr(u), (Str*)v_ptr(s));
    }
    // dict keys/items 视图与 set/frozenset 跨类型相等（集合语义）
    if (oa->tt == T_DICTVIEW && ((DictView*)oa)->kind != 1 &&
        v_is_ptr(b) && v_ptr(b)->tt == T_SET) {
      Set* sa = pyl_dictview_as_set(vm, ::pyl::root_arg(vm, (DictView*)oa));
      a = v_ptrv(sa);
      return pyl_eq(vm, a, b);
    }
    if (ob->tt == T_DICTVIEW && ((DictView*)ob)->kind != 1 &&
        v_is_ptr(a) && v_ptr(a)->tt == T_SET) {
      Set* sb = pyl_dictview_as_set(vm, ::pyl::root_arg(vm, (DictView*)ob));
      b = v_ptrv(sb);
      return pyl_eq(vm, a, b);
    }
      // memoryview ↔ bytes 族 / 视图 ↔ 视图（跨标签时另一侧必为 bytes 族）
      if (oa->tt == T_MEMVIEW || ob->tt == T_MEMVIEW) {
        if (oa->tt == T_MEMVIEW && ob->tt == T_MEMVIEW) {
          MemView* x = (MemView*)oa, * y = (MemView*)ob;
          if (mv_is_released(x) || mv_is_released(y)) return a == b;  // 恒等（CPython 同）
          return mv_eq_impl(vm, ::pyl::root_arg(vm, x), ::pyl::root_arg(vm, y));
        }
        MemView* x = oa->tt == T_MEMVIEW ? (MemView*)oa : (MemView*)ob;
        Value other = oa->tt == T_MEMVIEW ? b : a;
        if (mv_is_released(x)) return false;
        // 视图只与 bytes/bytearray 按内容比较；其余类型回落反射（旧版未校验即按 ByteArray 解包 → 越界读/崩溃）
        if (v_is_byteslike(other)) return mv_eq_buffer(vm, ::pyl::root_arg(vm, x), other);
        return try_eq_one(b, a);
      }
      return try_eq_one(b, a);
    }
  switch (oa->tt) {
    case T_STR: return str_eq((Str*)oa, (Str*)ob);
    case T_U32STR: {
      U32Str* x = (U32Str*)oa, * y = (U32Str*)ob;
      return x->len == y->len && (x->len == 0 || memcmp(x->data, y->data, (size_t)x->len * 4) == 0);
    }
    case T_BYTES: case T_BYTEARRAY:
      return bytes_content_eq(a, b);  // 跨型已在上文 556 行处理，cmp 侧本就覆盖
    case T_MEMVIEW: {  // 视图×视图（released 恒等——CPython 同）
      MemView* x = (MemView*)oa, * y = (MemView*)ob;
      if (mv_is_released(x) || mv_is_released(y)) return a == b;
      return mv_eq_impl(vm, ::pyl::root_arg(vm, x), ::pyl::root_arg(vm, y));
    }
    case T_RANGE: {
      Range* x = (Range*)oa, * y = (Range*)ob;
      return x->start == y->start && x->stop == y->stop && x->step == y->step;
    }
    case T_SLICE: {  // 三分量逐一 ==（CPython slice_richcompare 打包 (start,stop,step) 元组同型；
                     // 非 slice 恒 False——槽位任意值，分量相等可跑用户 __eq__）
      if (ob->tt != T_SLICE) return false;
      CmpDepthGuard dg = cmp_depth_enter(vm);
      Slice* x = (Slice*)oa, * y = (Slice*)ob;
      Root<Value> pa(RootLocalTag{}, vm, a), pb(RootLocalTag{}, vm, b);
      auto SX = [&]() -> Slice* { return (Slice*)v_ptr(pa.get()); };
      auto SY = [&]() -> Slice* { return (Slice*)v_ptr(pb.get()); };
      if (!pyl_eq(vm, x->start, y->start)) return false;
      x = SX(); y = SY();  // 分量 __eq__ 可重入 GC：重取两侧 slice
      if (!pyl_eq(vm, x->stop, y->stop)) return false;
      x = SX(); y = SY();
      return pyl_eq(vm, x->step, y->step);
    }
    case T_ARRAY: {
      if (ob->tt != T_ARRAY) return false;  // array == 非 array 恒 False（CPython 同）
      Root<Value> pa(vm, a), pb(vm, b);  // 元素装箱 arr_get_elem 可递归入 __eq__/GC
      return arr_eq(vm, ::pyl::root_arg<Array>(vm, (Array*)oa), ::pyl::root_arg<Array>(vm, (Array*)ob));
    }
    case T_LIST: {
      List* la = (List*)oa, * lb = (List*)ob;
      if (la->size != lb->size) return false;
      CmpDepthGuard dg = cmp_depth_enter(vm);
      Root<Value> pa(vm, a), pb(vm, b);
      Root<Value> pea(vm, VAL_NONE), peb(vm, VAL_NONE);
      for (uint32_t i = 0;; i++) {  // nogc: 每轮只产出布尔（pyl_eq），本轮不产根
        // 元素先按位拷出并钉住；每轮从根槽重取两表——pyl_eq 里用户 __eq__ 可能清空外层或本表并 GC/搬迁
        la = (List*)v_ptr(pa.get());
        lb = (List*)v_ptr(pb.get());
        if (i >= lb->size || i >= la->size) break;
        Value ea = la->items[i], eb = lb->items[i];
        pea.rebind(ea);
        peb.rebind(eb);
        if (!pyl_eq(vm, ea, eb)) return false;
      }
      la = (List*)v_ptr(pa.get());
      lb = (List*)v_ptr(pb.get());
      return la->size == lb->size;  // 比较期间长度变了 → 不等
    }
    case T_TUPLE: {
      Tuple* ta = (Tuple*)oa, * tb = (Tuple*)ob;
      if (ta->len != tb->len) return false;
      CmpDepthGuard dg = cmp_depth_enter(vm);
      Root<Value> pa(vm, a), pb(vm, b);
      for (uint32_t i = 0;; i++) {  // nogc: 同上
        ta = (Tuple*)v_ptr(pa.get());
        tb = (Tuple*)v_ptr(pb.get());
        if (i >= ta->len) break;
        if (!pyl_eq(vm, ta->items[i], tb->items[i])) return false;
      }
      return true;
    }
    case T_DICT: {
      Dict* da = (Dict*)oa, * db = (Dict*)ob;
      if (da->elive != db->elive) return false;
      CmpDepthGuard dg = cmp_depth_enter(vm);
      Root<Value> pa(vm, a), pb(vm, b);
      Root<Value> pk(vm, VAL_NONE), pv(vm, VAL_NONE), po(vm, VAL_NONE);
      for (uint32_t i = 0;; i++) {  // nogc: 逐元素比较，只取布尔结果
        da = (Dict*)v_ptr(pa.get());  // __hash__/__eq__ 可能 clear 并搬迁两侧
        db = (Dict*)v_ptr(pb.get());
        if (!da->entries || i >= da->esize) break;
        if (da->entries[i].k == VAL_UNDEF) continue;
        // 先拷出 k/v 并钉住再调 dict_get：__hash__/__eq__ 可能 clear da 使 da->entries 置空并 GC
        Value k = da->entries[i].k;
        Value v = da->entries[i].v;
        pk.rebind(k);
        pv.rebind(v);
        Value out;
        if (!dict_get(vm, ::pyl::root_arg(vm, db), k, &out)) return false;
        po.rebind(out);
        if (!pyl_eq(vm, pv.get(), po.get())) return false;
      }
      return ((Dict*)v_ptr(pa.get()))->elive == ((Dict*)v_ptr(pb.get()))->elive;
    }
    case T_INSTANCE: {
      Root<Value> pa(RootLocalTag{}, vm, a), pb(RootLocalTag{}, vm, b);  // 搬迁后 a/b 自动更新，反射调用不再用旧局部
      auto try_eq_inst = [&](Value lhs, Value rhs) -> bool {
        Instance* in = (Instance*)v_ptr(lhs);
        Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_EQ));
        if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
          Value args[2] = {lhs, rhs};
          Value r = pyl_call(vm, f, args, 2);
          return !v_is_notimpl(vm, r) && v_truthy_raw(r);  // NotImplemented：视同假
        }
        return false;
      };
      if (try_eq_inst(a, b)) return true;
      return try_eq_inst(b, a);  // 右侧反射（同类不同类均可定义 __eq__）
    }
    case T_SET: {  // set/frozenset 混比相等（与 Python 一致，frozen 不参与）
      Set* sa = (Set*)oa, * sb = (Set*)ob;
      if (sa->items->elive != sb->items->elive) return false;
      CmpDepthGuard dg = cmp_depth_enter(vm);
      Root<Value> pa(vm, a), pb(vm, b);
      Root<Value> pk(vm, VAL_NONE);
      Value out;
      for (uint32_t i = 0;; i++) {  // nogc: 逐元素比较，只取布尔结果
        Set* sa2 = (Set*)v_ptr(pa.get());  // dict_get 里的 __eq__ 可能搬迁两个集合
        if (i >= sa2->items->esize || !sa2->items->entries) break;
        Value k = sa2->items->entries[i].k;
        if (k == VAL_UNDEF) continue;
        pk.rebind(k);
        if (!dict_get(vm, ::pyl::root_arg(vm, ((Set*)v_ptr(pb.get()))->items), k, &out)) return false;
      }
      return ((Set*)v_ptr(pa.get()))->items->elive == ((Set*)v_ptr(pb.get()))->items->elive;
    }
    case T_DICTVIEW: {  // keys/items 与集合类比相等；values 按 CPython 恒等（无 __eq__）
      DictView* va = (DictView*)oa;
      if (va->kind == 1) return a == b;  // CPython：dict_values 不定义 __eq__ → 恒等
      if (!(v_is_ptr(b) && (v_ptr(b)->tt == T_SET || v_ptr(b)->tt == T_DICTVIEW)))
        return false;
      if (v_ptr(b)->tt == T_DICTVIEW && ((DictView*)v_ptr(b))->kind == 1)
        return false;  // 右操作数 dict_values：永不与 keys/items 集合相等（M17）
      Root<Value> pa(RootLocalTag{}, vm, a), pb(RootLocalTag{}, vm, b);
      Set* sa = pyl_dictview_as_set(vm, ::pyl::root_arg(vm, va));
      a = v_ptrv(sa);
      Set* sb = nullptr;  // R12：规范 §8 创建即 nullptr
      if (v_ptr(b)->tt == T_SET) sb = (Set*)v_ptr(b);
      else sb = pyl_dictview_as_set(vm, ::pyl::root_arg(vm, (DictView*)v_ptr(b)));
      b = v_ptrv(sb);
      return pyl_eq(vm, a, b);
    }
    default: return false;  // 其余按 identity（a==b 已处理）
  }
}

// 内建载荷：kind 种载荷的子类实例 → 载荷
Value pyl_payload(VM& vm, Value v, uint8_t kind) {
  (void)vm;
  if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
    Instance* in = (Instance*)v_ptr(v);
    Value pl = inst_payload(in);
    if (pl != VAL_UNDEF && (kind == 0xFF || in->type->payload_kind == kind)) return pl;
  }
  return v;
}

// 有序比较用的操作数：内建载荷实例
static inline Value payload_for_order(VM& vm, Value v, bool sets) {
  if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
    Instance* in = (Instance*)v_ptr(v);
    uint8_t pk = in->type->payload_kind;
    bool want = sets ? pk == PK_SET
                     : (pk == PK_LIST || pk == PK_TUPLE || pk == PK_STR ||
                        pk == PK_BYTES || pk == PK_BYTEARRAY || pk == PK_INT || pk == PK_FLOAT);
    if (want && inst_payload(in) != VAL_UNDEF) {
      for (Rid rid : {RID_LT, RID_LE, RID_GT, RID_GE}) {
        Value f = type_find_attr(vm, in->type, pyl_rstr(vm, rid));
        if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) return v;
      }
      return inst_payload(in);
    }
  }
  return v;
}

// a ⊆ b（集合偏序；裸集合与 set 子类共用）。
bool pyl_set_subset(VM& vm, Value a, Value b) {
  CmpDepthGuard dg = cmp_depth_enter(vm);
  Root<Value> pa(vm, a), pb(vm, b), pk(vm, VAL_NONE);
  Value vo;
  for (uint32_t i = 0;; i++) {  // nogc: 每轮只调 dict_get，本轮不产出对象
    Set* sa = (Set*)v_ptr(pa.get());  // dict_get 里的 __eq__ 可能搬迁两个集合
    if (i >= sa->items->esize || !sa->items->entries) break;
    Value k = sa->items->entries[i].k;
    if (k == VAL_UNDEF) continue;
    pk.rebind(k);
    if (!dict_get(vm, ::pyl::root_arg(vm, ((Set*)v_ptr(pb.get()))->items), k, &vo)) return false;
  }
  return true;
}

// 实例富比较链：__lt__ → __gt__ → 反射(__lt__/__gt__) → __le__ → __ge__（__eq__ 收尾判等）→ 无钩子TypeError（CPython "'<' not supported between instances of 'A' and 'B'"——原先无钩子恒返回 0（视同全等），enum 成员/dataclass(eq only) 的排序被静默放行成"相等"）。钩子返回假期间可能清空外层容器并触发 GC，后续钩子仍解引用 a/b —— 入口钉住两者。handled=false = 双方都不是实例（调用方继续走容器/u32str/尾路径）
static int instance_cmp_chain(VM& vm, Value a, Value b, uint8_t cmpop, bool* handled) {
  *handled = (v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE) ||
             (v_is_ptr(b) && v_ptr(b)->tt == T_INSTANCE);
  if (!*handled) return 0;
  Root<Value> pa(vm, a), pb(vm, b);
  auto A = [&]() { return pa.get(); };  // 钩子回调可能搬迁两侧实例
  auto B = [&]() { return pb.get(); };
  auto try_dunder = [&](Value self, Value other, Rid rid, Value* rv) -> bool {
    if (!(v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE)) return false;  // 反射侧可能是裸值
    Instance* i2 = (Instance*)v_ptr(self);
    Value f = type_find_attr(vm, i2->type, pyl_rstr(vm, rid));
    if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
      Value args[2] = {self, other};
      *rv = pyl_call(vm, f, args, 2);
      return !v_is_notimpl(vm, *rv);
    }
    return false;
  };
  Value r;
  auto op = [&](Value self, Value other, Rid rid) -> int {  // 1=真, 0=假, -1=未处理
    if (!try_dunder(self, other, rid, &r)) return -1;
    return v_truthy_raw(r) ? 1 : 0;
  };
  // 仅有 __lt__ 的类也可算 <=/>/>=（本仓既有扩展）：op 专用 dunder 未定义时回落到三值链。
  auto three_way = [&]() -> int {
    Value rr;
    auto t3 = [&](Value x, Value y, Rid rid) -> int {
      if (!try_dunder(x, y, rid, &rr)) return -1;
      return v_truthy_raw(rr) ? 1 : 0;
    };
    bool any_ltgt = false;
    int t = t3(A(), B(), RID_LT);
    if (t >= 0) any_ltgt = true;
    if (t == 1) return -1;
    t = t3(A(), B(), RID_GT);
    if (t >= 0) any_ltgt = true;
    if (t == 1) return 1;
    t = t3(B(), A(), RID_LT);
    if (t >= 0) any_ltgt = true;
    if (t == 1) return 1;
    t = t3(B(), A(), RID_GT);
    if (t >= 0) any_ltgt = true;
    if (t == 1) return -1;
    // 两个方向都“不小于”且至少一个 < / > 钩子有定义 ⇒ 视作相等（排序稳定）。
    if (any_ltgt) return 0;
    t = t3(A(), B(), RID_LE);
    if (t >= 0) {
      if (!t) return 1;
      Value ee;
      bool he = try_dunder(A(), B(), RID_EQ, &ee);
      return (he && v_truthy_raw(ee)) ? 0 : -1;
    }
    t = t3(A(), B(), RID_GE);
    if (t >= 0) {
      if (!t) return -1;
      Value ee;
      bool he = try_dunder(A(), B(), RID_EQ, &ee);
      return (he && v_truthy_raw(ee)) ? 0 : 1;
    }
    return -1000000;  // 无任何比较钩子
  };
  switch (cmpop) {
    case 0: {  // <：排序入口，false 时仍须用反射 < 得到方向
      int t = op(A(), B(), RID_LT);
      if (t == 1) return -1;
      t = op(B(), A(), RID_GT);  // 反射：a<b ⇔ b>a
      if (t == 1) return -1;
      t = three_way();
      if (t != -1000000) return t;
      break;
    }
    case 1: {  // <=
      int t = op(A(), B(), RID_LE);
      if (t < 0) t = op(B(), A(), RID_GE);  // 反射：a<=b ⇔ b>=a
      if (t >= 0) return t ? 0 : 1;
      t = three_way();
      if (t != -1000000) return t;
      break;
    }
    case 2: {  // >
      int t = op(A(), B(), RID_GT);
      if (t < 0) t = op(B(), A(), RID_LT);  // 反射：a>b ⇔ b<a
      if (t >= 0) return t ? 1 : 2;
      t = three_way();
      if (t != -1000000) return t;
      break;
    }
    case 3: {  // >=
      int t = op(A(), B(), RID_GE);
      if (t < 0) t = op(B(), A(), RID_LE);  // 反射：a>=b ⇔ b<=a
      if (t >= 0) return t ? 0 : -1;
      t = three_way();
      if (t != -1000000) return t;
      break;
    }
  }
  static const char* CMP_OPS[] = {"<", "<=", ">", ">="};
  pyl_error(vm, EXC_TYPE, "'%s' not supported between instances of '%s' and '%s'",
            CMP_OPS[cmpop < 4 ? cmpop : 0], pyl_type_name(vm, A()), pyl_type_name(vm, B()));
}

int pyl_cmp(VM& vm, Value a, Value b, uint8_t cmpop) {
  // 返回值约定：-1/0/1
  if (v_is_decimal(a) || v_is_decimal(b)) {
    Value o = v_is_decimal(a) ? b : a;
    if (v_is_decimal(o) || v_is_int_kind(vm, o) || v_is_bigint(o) || v_is_double(o))
      return dec_cmp_values(vm, a, b);
  }
  // 内建载荷：先换成裸值再做数值/字节/字符串快路（类 MRO 上有脚本比较 dunder 时保留实例）
  a = payload_for_order(vm, a, false);
  b = payload_for_order(vm, b, false);
  // 集合偏序（sort/bisect 走本 4 参入口；运算符路径在 5 参 pyl_cmp 已处理）。
  if (v_is_ptr(a) && v_is_ptr(b) && v_ptr(a)->tt == T_SET && v_ptr(b)->tt == T_SET) {
    Root<Value> lpa(RootLocalTag{}, vm, a), lpb(RootLocalTag{}, vm, b);
    bool sub = pyl_set_subset(vm, a, b), sup = pyl_set_subset(vm, b, a);
    return (sub && !sup) ? -1 : (sup && !sub) ? 1 : 0;  // 不可比按等序（稳定排序）
  }
  bool an = v_is_num(a), bn = v_is_num(b);
  if (an && bn) {
    if (v_is_double(a) && v_is_double(b)) {
      double da = v_dbl(a), db = v_dbl(b);
      if (da != da || db != db) return 2;  // NaN 与任何数无序：</<=/>/>= 均为 False
      return da < db ? -1 : da > db ? 1 : 0;
    }
    if (v_is_bigint(a) || v_is_bigint(b)) {
      if (v_is_bigint(a) && v_is_bigint(b)) {
        BigInt* x = (BigInt*)v_ptr(a);
        BigInt* y = (BigInt*)v_ptr(b);
        if (x->neg != y->neg) return x->neg ? -1 : 1;
        int c = 0;
        if (x->len != y->len) c = x->len < y->len ? -1 : 1;
        else
          for (uint32_t i = x->len; i-- > 0;)
            if (x->limbs[i] != y->limbs[i]) { c = x->limbs[i] < y->limbs[i] ? -1 : 1; break; }
        return x->neg ? -c : c;
      }
      if (v_is_bigint(a)) {
        BigInt* x = (BigInt*)v_ptr(a);
        if (v_is_double(b)) return bi_cmp_double_nothrow(x, v_dbl(b));
        int64_t ib;
        v_as_int64(vm, b, &ib);
        return bi_cmp_i64(x, ib);
      }
      BigInt* y = (BigInt*)v_ptr(b);
      if (v_is_double(a)) {
        int r = bi_cmp_double_nothrow(y, v_dbl(a));
        return r == 2 ? 2 : -r;
      }
      int64_t ia;
      v_as_int64(vm, a, &ia);
      return -bi_cmp_i64(y, ia);
    }
    double da = v_as_double(vm, a), db = v_as_double(vm, b);
    int64_t ia, ib;
    if (v_is_double(a)) {  // a=float, b=int：比较 (double)a 与 (int)b
      v_as_int64(vm, b, &ib);
      int r = cmp_i64_dbl(ib, da);
      return r == 2 ? 2 : -r;  // cmp_i64_dbl 以 int 为左，方向取反
    }
    if (v_is_double(b)) {  // a=int, b=float
      v_as_int64(vm, a, &ia);
      int r = cmp_i64_dbl(ia, db);
      return r == 2 ? 2 : r;
    }
    v_as_int64(vm, a, &ia); v_as_int64(vm, b, &ib);
    return ia < ib ? -1 : ia > ib ? 1 : 0;
  }
  // bytes/bytearray 全序（跨类型可比，CPython 一致）；与 str 不可比 → 落到下方 TypeError
  if (v_is_byteslike(a) && v_is_byteslike(b)) return bytes_content_cmp(a, b);
  if (v_is_ptr(a) && v_is_ptr(b) && v_ptr(a)->tt == v_ptr(b)->tt) {
    switch (v_ptr(a)->tt) {
      case T_STR: {
        Str* sa = (Str*)v_ptr(a), * sb = (Str*)v_ptr(b);
        uint32_t mn = sa->len < sb->len ? sa->len : sb->len;
        int c = memcmp(sa->data, sb->data, mn);
        if (c) return c < 0 ? -1 : 1;
        return sa->len < sb->len ? -1 : sa->len > sb->len ? 1 : 0;
      }
      case T_U32STR: return u32str_cmp((U32Str*)v_ptr(a), (U32Str*)v_ptr(b));
      case T_LIST: case T_TUPLE: {
        CmpDepthGuard dg = cmp_depth_enter(vm);
        // 按各自的类型取长度与元素（tuple 不可变；list 每轮重取）
        auto len_of = [](Value v) -> uint32_t {
          return v_ptr(v)->tt == T_LIST ? ((List*)v_ptr(v))->size : ((Tuple*)v_ptr(v))->len;
        };
        auto item_of = [](Value v, uint32_t i) -> Value {
          return v_ptr(v)->tt == T_LIST ? ((List*)v_ptr(v))->items[i] : ((Tuple*)v_ptr(v))->items[i];
        };
        Root<Value> pa(vm, a), pb(vm, b);
        Root<Value> pea(vm, VAL_NONE), peb(vm, VAL_NONE);
        uint32_t na = len_of(pa.get()), nb = len_of(pb.get());
        uint32_t mn = na < nb ? na : nb;
        for (uint32_t i = 0; i < mn; i++) {  // nogc: 逐元素比较，只取布尔结果
          if (i >= len_of(pa.get()) || i >= len_of(pb.get())) break;  // 比较期间被缩短：按当前长度分出结果
          Value ea = item_of(pa.get(), i), eb = item_of(pb.get(), i);  // 先按位拷出并钉住，再跨 pyl_eq/pyl_cmp 使用
          pea.rebind(ea);
          peb.rebind(eb);
          if (!pyl_eq(vm, ea, eb)) return pyl_cmp(vm, pea.get(), peb.get());
        }
        na = len_of(pa.get());
        nb = len_of(pb.get());
        return na < nb ? -1 : na > nb ? 1 : 0;
      }
      case T_SLICE: {  // (start, stop, step) 分量元组字典序（CPython slice_richcompare 打包元组同型；
                       // 分量可跑用户 __eq__/比较 dunder——先拷出钉住）
        CmpDepthGuard dg = cmp_depth_enter(vm);
        Root<Value> pa(RootLocalTag{}, vm, a), pb(RootLocalTag{}, vm, b);
        for (int i = 0; i < 3; i++) {  // nogc: 逐分量比较，只取结果
          Slice* sa = (Slice*)v_ptr(a), * sb = (Slice*)v_ptr(b);
          Value ca = i == 0 ? sa->start : (i == 1 ? sa->stop : sa->step);
          Value cb = i == 0 ? sb->start : (i == 1 ? sb->stop : sb->step);
          Root<Value> lca(RootLocalTag{}, vm, ca), lcb(RootLocalTag{}, vm, cb);
          if (!pyl_eq(vm, ca, cb)) return pyl_cmp(vm, ca, cb);
        }
        return 0;
      }
      default: break;
    }
  }
  {
    bool handled = false;
    int c = instance_cmp_chain(vm, a, b, cmpop, &handled);
    if (handled) return c;
  }
  // u32str ↔ str 跨类型码点序。置于此处：合法比较路径零成本——只在即将报 TypeError 时判一次
  if (v_is_ptr(a) && v_is_ptr(b) && (v_is_u32str(a) || v_is_u32str(b))) {
    bool ua = v_is_u32str(a);
    Value s = ua ? b : a;
    if (v_ptr(s)->tt == T_STR) {
      int c = u32str_cmp_str((U32Str*)v_ptr(ua ? a : b), (Str*)v_ptr(s));
      return ua ? c : -c;
    }
  }
  pyl_error(vm, EXC_TYPE, "'<' not supported between instances of '%s' and '%s'",
            pyl_type_name(vm, a), pyl_type_name(vm, b));
}

// ---------------- 类型名 ----
static PrimKind prim_kind(VM& vm, Value v) {
  (void)vm;
  if (v == VAL_NONE) return PK_NONE;
  if (v_is_bool(v)) return PK_BOOL;
  if (v_is_int(v)) return PK_INT;
  if (v_is_double(v)) return PK_FLOAT;
  if (!v_is_ptr(v)) return PK_NONE;
  switch (v_ptr(v)->tt) {
    case T_STR: return PK_STR;
    case T_LIST: return PK_LIST;
    case T_DICT: return PK_DICT;
    case T_TUPLE: return PK_TUPLE;
    case T_RANGE: return PK_RANGE;
    case T_ARRAY: return PK_ARRAY;
    case T_SHARED: return PK_SHARED;
    case T_LRU: return PK_LRU;
    case T_FRAME: return PK_FRAME;
    case T_INT64: return PK_INT;
    case T_BIGINT: return PK_INT;  // 语义上是 int（type/isinstance 报 int）
    case T_FUNCTION: return PK_FUNCTION;
    case T_NATIVE: return PK_NATIVEFN;
    case T_BOUND: {  // 脚本函数的绑定方法是 method；内建函数的是 builtin_function_or_method
      Value f = ((Bound*)v_ptr(v))->func;
      return (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) ? PK_METHOD : PK_BOUND;
    }
    case T_COROUTINE: return PK_GENERATOR;
    case T_TYPE: return PK_TYPE;
    case T_MODULE: return PK_MODULE;
    case T_ITER: return PK_ITER;
    case T_SET: return PK_SET;
    case T_FILE: return PK_FILE;
    case T_REGEX: return PK_REGEX;
    case T_REMATCH: return PK_REMATCH;
    case T_SLICE: return PK_SLICE;
    case T_SUPER: return PK_SUPER;
    case T_WEAKREF: return PK_WEAKREF;
    case T_WRAPPER: {
      uint8_t wk = ((Wrapper*)v_ptr(v))->kind;
      return wk == W_PROPERTY ? PK_PROPERTY : wk == W_CLASSMETHOD ? PK_CLASSMETHOD : PK_STATICMETHOD;
    }
    case T_DICTVIEW: {
      uint8_t dk = ((DictView*)v_ptr(v))->kind;
      return dk == 1 ? PK_DICTVALUES : dk == 2 ? PK_DICTITEMS : PK_DICTVIEW;
    }
    case T_MAPPINGPROXY: return PK_MAPPINGPROXY;
    case T_MEMVIEW: return PK_MEMVIEW;  // memoryview（本次轮）
    case T_NATITER: {
      switch (((NatIter*)v_ptr(v))->kind) {
        case 1: return PK_MAP;
        case 2: return PK_FILTER;
        case 3: return PK_ZIP;
        default: return PK_CALLABLEITER;
      }
    }
    case T_BYTES: return PK_BYTES;
    case T_BYTEARRAY: return PK_BYTEARRAY;
    case T_CHANNEL: return PK_CHANNEL;
    case T_THREAD: return PK_THREAD;
    case T_PLUGIN: return PK_PLUGIN;
    case T_DECIMAL: return PK_DECIMAL;
    case T_DECCTX: return PK_DECCTX;
    case T_U32STR: return PK_U32STR;
    case T_CSVDIALECT: return PK_CSVDIALECT;
    case T_CSVREADER: return PK_CSVREADER;
    case T_CSVWRITER: return PK_CSVWRITER;
    default: return PK_NONE;
  }
}
PrimKind pyl_prim_kind(VM& vm, Value v) { return prim_kind(vm, v); }

const char* pyl_type_name(VM& vm, Value v) {
  if (!v_is_ptr(v)) {
    PrimKind k = prim_kind(vm, v);
    switch (k) {
      case PK_NONE: return "NoneType";
      case PK_BOOL: return "bool";
      case PK_INT: return "int";
      case PK_FLOAT: return "float";
      default: return "?";
    }
  }
  GCObject* o = v_ptr(v);
  char* buf = vm.scratch[vm.scratch_i];
  vm.scratch_i ^= 1;
  switch (o->tt) {
    case T_STR: return "str";
    case T_LIST: return "list";
    case T_DICT: return "dict";
    case T_TUPLE: return "tuple";
    case T_RANGE: return "range";
    case T_ARRAY: return "array";
    case T_INT64: return "int";
    case T_BIGINT: return "int";
    case T_DECIMAL: return "Decimal";
    case T_DECCTX: return "Context";
    case T_FUNCTION: return "function";
    case T_NATIVE: return "builtin_function_or_method";
    case T_BOUND: {  // 脚本函数的绑定方法是 method（CPython 同）
      Value f = ((Bound*)o)->func;
      return (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) ? "method" : "builtin_function_or_method";
    }
    case T_COROUTINE: return "generator";
    case T_TYPE: return "type";
    case T_MODULE: {
      Module* m = (Module*)o;
      snprintf(buf, 96, "module '%s'", m->name ? m->name->data : "?");
      return buf;
    }
    case T_INSTANCE: {
      Instance* in = (Instance*)o;
      snprintf(buf, 96, "%s", in->type && in->type->name ? in->type->name->data : "object");
      return buf;
    }
    case T_PLUGIN: {  // v5：类型名取插件类型（无类型的旧对象回落 hooks 显示名）
      PluginObj* po = (PluginObj*)o;
      if (po->type && po->type->name) return po->type->name->data;
      return po->hooks && po->hooks->type_name ? po->hooks->type_name : "plugin";
    }
    case T_ITER: return "iterator";
    case T_WRAPPER:  // property / classmethod / staticmethod 对象各是其类型名
      return ((Wrapper*)o)->kind == W_PROPERTY ? "property"
             : ((Wrapper*)o)->kind == W_CLASSMETHOD ? "classmethod" : "staticmethod";
    case T_SLICE: return "slice";
    case T_SET: return ((Set*)o)->frozen ? "frozenset" : "set";
    case T_FILE: return "file";
    case T_BYTES: return "bytes";
    case T_BYTEARRAY: return "bytearray";
    case T_U32STR: return "u32str";
    case T_CSVDIALECT: return "Dialect";
    case T_CSVREADER: return "reader";
    case T_CSVWRITER: return "writer";
    case T_CHANNEL: return "threads.Channel";
    case T_THREAD: return "threads.Thread";
    case T_REGEX: return "re.Pattern";
    case T_REMATCH: return "re.Match";
    case T_DICTVIEW:
      return ((DictView*)o)->kind == 0 ? "dict_keys"
                                       : ((DictView*)o)->kind == 1 ? "dict_values" : "dict_items";
    case T_MAPPINGPROXY: return "mappingproxy";
    case T_MEMVIEW: return "memoryview";  // 本次轮
    case T_SHARED: return "Block";
    case T_NATITER:
      switch (((NatIter*)o)->kind) {
        case 1: return "map";
        case 2: return "filter";
        case 3: return "zip";
        case 5: return "enumerate";
        case 6: case 7: return "reversed";
        default: return "callable_iterator";
      }
    default: return "object";
  }
}

// ---------------- 类属性查找 ----
// per-Type 直接映射缓存（pyl.h TypeAttrCacheEntry）：name 指针 + type_dict_epoch 双校验。
// 命中/负缓存都省掉 MRO 逐类 dict_get_str；epoch 由 type_setattr_default/type_delattr_default/
// __annotations__ 缓存点全局递增，任何类字典变动都会让全部槽自然作废（无需逐 Type 清理）。
// 注意：str_hash_lazy 只算字符串哈希，不跑用户代码——缓存填充无重入风险。
static inline TypeAttrCacheEntry* type_attr_slot(Type* t, Str* name) {
  return &t->attr_cache[str_hash_lazy(name) & (TYPE_ATTR_CACHE_SLOTS - 1)];
}

static Value type_find_attr_cached(VM& vm, Type* t, Str* name, Type** owner_out) {
  uint32_t ep = vm.type_dict_epoch;
  TypeAttrCacheEntry* ce = type_attr_slot(t, name);
  if (ep && ce->name == name && ce->epoch == ep) {  // 命中（含负缓存 value==VAL_UNDEF）
#ifdef PYLUA_APICHECK
    gc_apicheck_value(vm, ce->value, "type_find_attr.cache", &ce->value);
#endif
    if (owner_out) *owner_out = ce->owner;
    return ce->value;
  }
  Value out = VAL_UNDEF;
  Type* owner = nullptr;
  for (uint32_t i = 0; i < t->nmro; i++) {
    Dict* d = t->mro[i]->dict;
    if (!d) continue;
    if (dict_get_str(vm, ::pyl::root_arg(vm, d), name, &out)) { owner = t->mro[i]; break; }
  }
#ifdef PYLUA_APICHECK
  gc_apicheck_value(vm, out, "type_find_attr.dict", &out);
#endif
  if (ep) {  // epoch 0 = 启动窗（类型字典还在直写）：不落缓存，防无 bump 的陈旧项
    ce->name = name;
    ce->value = out;
    ce->owner = owner;
    ce->epoch = ep;
    gc_barrier(vm, (GCObject*)t, v_ptrv(name));
    gc_barrier(vm, (GCObject*)t, out);  // 缓存持有 GC 引用（值本已在类字典里可达，纯防御）
    if (owner) gc_barrier(vm, (GCObject*)t, v_ptrv(owner));
  }
  if (owner_out) *owner_out = owner;
  return out;
}

Value type_find_attr(VM& vm, Type* t, Str* name) {
  return type_find_attr_cached(vm, t, name, nullptr);
}

// 带"定义者类"的 MRO 属性查找：owner 收命中类——实例级 __setattr__/__delattr__ 分派以
// "owner == object_type" 判定自带原生（通用语义）与用户自定义的边界（见 pyl_type_custom_hook）
static Value type_find_attr_owner(VM& vm, Type* t, Str* name, Type** owner) {
  return type_find_attr_cached(vm, t, name, owner);
}

// 类型 MRO 上是否自定义了具名实例钩子（__setattr__/__delattr__）：
// object 自带的原生 = 通用语义，不算自定义（分派层据此回落 generic、属性写 IC 据此放行缓存）
bool pyl_type_custom_hook(VM& vm, Type* t, Str* name) {
  Type* owner = nullptr;
  Value hook = type_find_attr_owner(vm, t, name, &owner);
  return hook != VAL_UNDEF && owner && owner != vm.object_type;
}
static void type_refresh_hooks(VM& vm, Type* t) {
  uint32_t ep = vm.type_dict_epoch ? vm.type_dict_epoch : 1u;
  if (t->hook_epoch == ep && t->hook_epoch != 0) return;
  uint32_t f = t->vm_flags & ~(TF_CUSTOM_SETATTR | TF_CUSTOM_DELATTR | TF_CUSTOM_GETATTRIBUTE);
  if (pyl_type_custom_hook(vm, t, pyl_str_c(vm, "__setattr__"))) f |= TF_CUSTOM_SETATTR;
  if (pyl_type_custom_hook(vm, t, pyl_str_c(vm, "__delattr__"))) f |= TF_CUSTOM_DELATTR;
  if (pyl_type_custom_hook(vm, t, pyl_str_c(vm, "__getattribute__"))) f |= TF_CUSTOM_GETATTRIBUTE;
  t->vm_flags = f;
  t->hook_epoch = ep;
}
bool pyl_type_has_custom_setattr(VM& vm, Type* t) {
  type_refresh_hooks(vm, t);
  return (t->vm_flags & TF_CUSTOM_SETATTR) != 0;
}
bool pyl_type_has_custom_delattr(VM& vm, Type* t) {
  type_refresh_hooks(vm, t);
  return (t->vm_flags & TF_CUSTOM_DELATTR) != 0;
}
bool pyl_type_has_custom_getattribute(VM& vm, Type* t) {
  type_refresh_hooks(vm, t);
  return (t->vm_flags & TF_CUSTOM_GETATTRIBUTE) != 0;
}
static bool dict_has_str_readonly(const Dict* d, Str* name, uint32_t kh) {
  if (!d || d->elive == 0 || !d->entries) return false;
  if (!d->generic && d->index && d->icap > 0) {
    uint32_t mask = d->icap - 1;
    uint32_t j = kh & mask;
    while (d->index[j]) {
      if (d->index[j] != DICT_TOMB) {
        const Entry& e = d->entries[d->index[j] - 1];
        if (v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR) {
          Str* key = (Str*)v_ptr(e.k);
          if (key == name ||
              (key->len == name->len && str_hash_lazy(key) == kh &&
               (name->len == 0 || memcmp(key->data, name->data, name->len) == 0))) {
            return e.v != VAL_UNDEF;
          }
        }
      }
      j = (j + 1) & mask;
    }
    return false;
  }
  for (uint32_t i = 0; i < d->esize; i++) {
    const Entry& e = d->entries[i];
    if (e.k == VAL_UNDEF || e.v == VAL_UNDEF) continue;
    if (v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR) {
      Str* key = (Str*)v_ptr(e.k);
      if (key == name ||
          (key->len == name->len && str_hash_lazy(key) == kh &&
           (name->len == 0 || memcmp(key->data, name->data, name->len) == 0))) {
        return true;
      }
    }
  }
  return false;
}
bool pyl_type_has_finalizer(VM& vm, Type* t) {
  // GC 终结预扫专用：零分配、零加根、零写屏障（不触碰 attr_cache 与 root_arg）。
  // 必须在 GC 入口 gc_ensure_del_str 之后调用（gc_minor/gc_full/gc_check 均先确保）。
  uint32_t ep = vm.type_dict_epoch ? vm.type_dict_epoch : 1u;
  if (t->del_epoch == ep && t->del_epoch != 0)
    return (t->vm_flags & TF_HAS_DEL) != 0;
  uint32_t f = t->vm_flags & ~TF_HAS_DEL;
  if (vm.gc.del_str) {
    uint32_t kh = str_hash_lazy(vm.gc.del_str);
    Type* owner = nullptr;
    for (uint32_t i = 0; i < t->nmro; i++) {
      Type* mt = t->mro[i];
      if (!mt) continue;
      if (dict_has_str_readonly(mt->dict, vm.gc.del_str, kh)) {
        owner = mt;
        break;
      }
    }
    if (owner && owner != vm.object_type) f |= TF_HAS_DEL;
  }
  t->vm_flags = f;
  t->del_epoch = ep;
  return (f & TF_HAS_DEL) != 0;
}

// ---------------- 属性协议 ----
static Value bind_method(VM& vm, Value self, Value func) {
  Bound* b = (Bound*)gc_alloc(vm, T_BOUND, sizeof(Bound));
  b->self = self; b->func = func;
  // Bound 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：self/func 可为幼年引用（审计-11 C2）
  gc_barrier(vm, (GCObject*)b, self);
  gc_barrier(vm, (GCObject*)b, func);
  return v_ptrv(b);
}

// ---------------- 通用描述符协议（ORM 兼容轮 / P4 统一）----------------
// 前置声明：本段在 super_getattr / inst_attr_get 定义之前，描述符回落与实例字典读取复用既有实现。
static bool try_call_swallows(VM& vm, Value f, Value* args, uint32_t nargs,
                              uint32_t n_kinds, const ExcKind* kinds, Value* out);
static bool inst_attr_get(VM& vm, Handle<Instance> in, Str* name, Value* out);

// 描述符能力位挂在“值对象的类型”上（该类型的实例是否有 __get__/__set__/__delete__/__set_name__），
// 与 hook_epoch 同型按 vm.type_dict_epoch 惰性重算：类字典任何写/删都会 ++epoch，旧缓存自然作废。
// MRO 查找限定类字典（硬不变式：非 generic），不会跑用户 __eq__/__hash__，无重入。
static void type_refresh_descr_flags(VM& vm, Type* t) {
  uint32_t ep = vm.type_dict_epoch ? vm.type_dict_epoch : 1u;
  if (t->descr_epoch == ep && t->descr_epoch != 0) return;
  uint32_t f = t->vm_flags & ~(TF_HAS_GET | TF_HAS_SET | TF_HAS_DELETE | TF_HAS_SET_NAME);
  static const char* const NAMES[4] = {"__get__", "__set__", "__delete__", "__set_name__"};
  static const uint32_t BITS[4] = {TF_HAS_GET, TF_HAS_SET, TF_HAS_DELETE, TF_HAS_SET_NAME};
  for (int i = 0; i < 4; i++) {
    if (type_find_attr(vm, t, pyl_str_c(vm, NAMES[i])) != VAL_UNDEF) f |= BITS[i];
  }
  t->vm_flags = f;
  t->descr_epoch = ep;
}

uint32_t pyl_descr_kind(VM& vm, Value v) {
  if (!v_is_ptr(v)) return 0;
  GCObject* o = v_ptr(v);
  if (o->tt == T_WRAPPER) {  // 原生三件套 = 原生描述符实现（P4 起不再走特殊分派）
    Wrapper* w = (Wrapper*)o;
    return w->kind == W_PROPERTY ? (TF_HAS_GET | TF_HAS_SET | TF_HAS_DELETE) : TF_HAS_GET;
  }
  if (o->tt != T_INSTANCE) return 0;
  // 脚本描述符（含 property/classmethod/staticmethod 的脚本子类：其 MRO 里有原生 dunder）
  Type* t = ((Instance*)o)->type;
  type_refresh_descr_flags(vm, t);
  return t->vm_flags & (TF_HAS_GET | TF_HAS_SET | TF_HAS_DELETE);
}

// 原生描述符载荷（T_WRAPPER 或三类型脚本子类实例的载荷）：不属于分派，仅服务 getset 字段读取。
static Value descr_native_payload(VM& vm, Value obj) {
  if (!v_is_ptr(obj)) return VAL_UNDEF;
  GCObject* o = v_ptr(obj);
  if (o->tt == T_WRAPPER) return obj;
  if (o->tt != T_INSTANCE) return VAL_UNDEF;
  uint8_t pk = ((Instance*)o)->type->payload_kind;
  if (pk == PK_PROPERTY || pk == PK_CLASSMETHOD || pk == PK_STATICMETHOD) {
    Value p = pyl_payload(vm, obj, pk);
    if (v_is_ptr(p) && v_ptr(p)->tt == T_WRAPPER) return p;
  }
  return VAL_UNDEF;
}

// getset 字段读取（CPython property.fget/fset/fdel/__doc__、classmethod/staticmethod.__func__、
// 三者 __isabstractmethod__）：原生载荷直读，不绑定（数据描述符语义）。
// 载荷 T_WRAPPER 可搬且函数 attrs 可为 generic 字典：键 __hash__/__eq__ 可重入搬迁，
// 跨 dict_get_str 不得复用入口裸 Wrapper*（每次从 Root<Value> 重取）。
static bool descr_field_get(VM& vm, Value obj, Str* name, Value* out) {
  Root<Value> pobj(vm, obj);
  Value wv = descr_native_payload(vm, pobj.get());
  if (wv == VAL_UNDEF) return false;
  Root<Value> pw(vm, wv);
  auto W = [&]() -> Wrapper* { return (Wrapper*)v_ptr(pw.get()); };
  if (W()->kind == W_PROPERTY) {
    if (str_eq(name, pyl_str_c(vm, "fget"))) { *out = W()->a; return true; }
    if (str_eq(name, pyl_str_c(vm, "fset"))) { *out = W()->b; return true; }
    if (str_eq(name, pyl_str_c(vm, "fdel"))) { *out = W()->c; return true; }
    if (str_eq(name, pyl_str_c(vm, "__doc__"))) { *out = W()->d; return true; }
  } else if (str_eq(name, pyl_str_c(vm, "__func__"))) {
    *out = W()->a;
    return true;
  }
  if (str_eq(name, pyl_str_c(vm, "__isabstractmethod__"))) {
    Str* abl = pyl_str_c(vm, "__isabstractmethod__");  // 先驻留：分配后可搬迁 Wrapper
    int ncheck = W()->kind == W_PROPERTY ? 3 : 1;
    for (int i = 0; i < ncheck; i++) {  // nogc: 只产出布尔，本轮不产根
      Value f = i == 0 ? W()->a : i == 1 ? W()->b : W()->c;
      if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION && ((Function*)v_ptr(f))->attrs) {
        Root<Value> lpf(RootLocalTag{}, vm, f);
        Function* fn = (Function*)v_ptr(lpf.get());
        Value av;
        if (dict_get_str(vm, ::pyl::root_arg(vm, fn->attrs), abl, &av) && v_truthy_raw(av)) {
          *out = VAL_TRUE;
          return true;
        }
      }
    }
    *out = VAL_FALSE;
    return true;
  }
  return false;
}

// 描述符 dunder 目标：T_WRAPPER 取对应原生类型字典里的 __get__/__set__/__delete__；
// T_INSTANCE 沿其类型 MRO 查找（子类覆写自然生效）。类字典非 generic，无用户代码。
static Value descr_dunder(VM& vm, Value descr, const char* name) {
  if (!v_is_ptr(descr)) return VAL_UNDEF;
  GCObject* o = v_ptr(descr);
  if (o->tt == T_WRAPPER) {
    Wrapper* w = (Wrapper*)o;
    uint8_t pk = w->kind == W_PROPERTY ? PK_PROPERTY
               : w->kind == W_CLASSMETHOD ? PK_CLASSMETHOD : PK_STATICMETHOD;
    Type* pt = vm.prim_types[pk];
    Value out;
    if (pt && pt->dict && dict_get_str(vm, ::pyl::root_arg(vm, pt->dict), pyl_str_c(vm, name), &out)) return out;
    return VAL_UNDEF;
  }
  if (o->tt != T_INSTANCE) return VAL_UNDEF;
  return type_find_attr(vm, ((Instance*)o)->type, pyl_str_c(vm, name));
}

// (owner type, name) 的描述符目标缓存：ORM 热路径（GETFIELD IC）命中后直取 descr/get_fn。
// 失效口径同 attr_cache：vm.type_dict_epoch 变即整槽作废；GC 只遍历当代 Value。
bool pyl_descr_cache_get(VM& vm, Type* t, Str* name, Value* descr_out, Value* get_out,
                         Value* set_out, Value* del_out, uint32_t* kind_out) {
  uint32_t ep = vm.type_dict_epoch;
  DescrCacheEntry* ce =
      &t->descr_cache[str_hash_lazy(name) & (TYPE_DESCR_CACHE_SLOTS - 1)];
  if (ep && ce->name == name && ce->epoch == ep) {
    if (!ce->kind) return false;
    *descr_out = ce->descr;
    *get_out = ce->get_fn;
    *set_out = ce->set_fn;
    *del_out = ce->del_fn;
    *kind_out = ce->kind;
    return true;
  }
  Value cv = type_find_attr(vm, t, name);
  uint32_t dk = v_is_ptr(cv) ? pyl_descr_kind(vm, cv) : 0;
  if (!v_is_ptr(cv) || !dk) {
    // 负缓存：当前 epoch 内该类无此描述符；类字典变更会递增 type_dict_epoch 使槽失效
    if (ep) {
      ce->name = name;
      ce->descr = VAL_UNDEF;
      ce->get_fn = VAL_UNDEF;
      ce->set_fn = VAL_UNDEF;
      ce->del_fn = VAL_UNDEF;
      ce->epoch = ep;
      ce->kind = 0;
      gc_barrier(vm, (GCObject*)t, v_ptrv(name));
    }
    return false;
  }
  cv = type_find_attr(vm, t, name);  // 能力位刷新可能驻留名字：按现地址重取
  if (!v_is_ptr(cv)) return false;
  Root<Value> pcv(RootLocalTag{}, vm, cv);
  Value g = VAL_UNDEF, s = VAL_UNDEF, d = VAL_UNDEF;
  if (dk & TF_HAS_GET) g = descr_dunder(vm, pcv.get(), "__get__");
  if (dk & TF_HAS_SET) s = descr_dunder(vm, pcv.get(), "__set__");
  if (dk & TF_HAS_DELETE) d = descr_dunder(vm, pcv.get(), "__delete__");
  cv = pcv.get();
  ce->name = name;
  ce->descr = cv;
  ce->get_fn = g;
  ce->set_fn = s;
  ce->del_fn = d;
  ce->epoch = ep;
  ce->kind = dk;
  if (ep) {  // epoch 0 = 启动窗（类字典还在直写）：不进 GC 遍历口径
    gc_barrier(vm, (GCObject*)t, v_ptrv(name));
    gc_barrier(vm, (GCObject*)t, cv);
    if (g != VAL_UNDEF) gc_barrier(vm, (GCObject*)t, g);
    if (s != VAL_UNDEF) gc_barrier(vm, (GCObject*)t, s);
    if (d != VAL_UNDEF) gc_barrier(vm, (GCObject*)t, d);
  }
  *descr_out = cv;
  *get_out = g;
  *set_out = s;
  *del_out = d;
  *kind_out = dk;
  return true;
}

// 调 __get__(descr, obj, objtype)：1=已取值（*out）；0=无 __get__；-1=抛 AttributeError（*exc），
// 其余异常原样上抛。显式传 self，避免构造 T_BOUND；descr 可搬 → Root<Value> + 调用后按槽重取。
static int descr_get_call(VM& vm, Value descr, Value obj, Value objtype, Value* out, Value* exc) {
  ReentryGuard reentry_guard(vm, "descr_get_call");
  Root<Value> pd(vm, descr);
  Value fn = descr_dunder(vm, pd.get(), "__get__");
  if (fn == VAL_UNDEF) return 0;
  Root<Value> pf(vm, fn);
  Value args[3] = {pd.get(), obj, objtype};
  Value r;
  if (pyl_pcall(vm, pf.get(), args, 3, &r) == 0) {
    *out = r;
    return 1;
  }
  if (!exc_is(vm, r, EXC_ATTRIBUTE)) pyl_throw(vm, r);
  *exc = r;
  return -1;
}

Value pyl_lookup_special(VM& vm, Value self, Str* name) {
  Root<Value> pself(vm, self);
  Root<Value> pname(vm, v_ptrv(name));
  Value tv = pyl_type_of(vm, pself.get());
  if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_TYPE)) return VAL_UNDEF;
  Root<Value> ptv(vm, tv);
  Value raw = type_find_attr(vm, (Type*)v_ptr(ptv.get()), (Str*)v_ptr(pname.get()));
  if (raw == VAL_UNDEF) return VAL_UNDEF;
  Root<Value> praw(vm, raw);
  Value rv = praw.get();
  if (v_is_ptr(rv) && v_ptr(rv)->tt == T_FUNCTION)
    return bind_method(vm, pself.get(), rv);
  uint32_t dk = pyl_descr_kind(vm, rv);
  if (dk & TF_HAS_GET) {
    Value out = VAL_UNDEF, exc = VAL_UNDEF;
    int rc = descr_get_call(vm, praw.get(), pself.get(), ptv.get(), &out, &exc);
    if (rc > 0) return out;
    if (rc < 0) pyl_throw(vm, exc);
    return praw.get();
  }
  return praw.get();
}

static void descr_set_call(VM& vm, Value descr, Value obj, Value v) {
  ReentryGuard reentry_guard(vm, "descr_set_call");
  Root<Value> pd(vm, descr);
  Value fn = descr_dunder(vm, pd.get(), "__set__");
  if (fn == VAL_UNDEF) pyl_error(vm, EXC_ATTRIBUTE, "__set__");
  Root<Value> pf(vm, fn), pv(vm, v);
  Value args[3] = {pd.get(), obj, pv.get()};
  pyl_call(vm, pf.get(), args, 3);  // 返回值丢弃（CPython 同）
}

// 已从 Type.descr_cache 取到 __set__/__delete__ 目标的快速入口（省一次类字典查找）。
void pyl_descr_set_call_fn(VM& vm, Value descr, Value fn, Value obj, Value v) {
  ReentryGuard reentry_guard(vm, "pyl_descr_set_call_fn");
  Root<Value> pd(vm, descr), pf(vm, fn), pv(vm, v);
  Value args[3] = {pd.get(), obj, pv.get()};
  pyl_call(vm, pf.get(), args, 3);
}

static void descr_del_call_fn(VM& vm, Value descr, Value fn, Value obj) {
  ReentryGuard reentry_guard(vm, "descr_del_call_fn");
  Root<Value> pd(vm, descr), pf(vm, fn);
  Value args[2] = {pd.get(), obj};
  pyl_call(vm, pf.get(), args, 2);
}

static void descr_del_call(VM& vm, Value descr, Value obj) {
  ReentryGuard reentry_guard(vm, "descr_del_call");
  Root<Value> pd(vm, descr);
  Value fn = descr_dunder(vm, pd.get(), "__delete__");
  if (fn == VAL_UNDEF) pyl_error(vm, EXC_ATTRIBUTE, "__delete__");
  Root<Value> pf(vm, fn);
  Value args[2] = {pd.get(), obj};
  pyl_call(vm, pf.get(), args, 2);  // 返回值丢弃（CPython 同）
}

// 实例访问的通用描述符分支（CPython object.__getattribute__ 状态机）：
// 数据描述符先于实例字典；非数据描述符在实例字典之后。返回 0 = 不是通用描述符，调用方走旧路径；
// 1 = 已产出（*out）；-1 = swallow_attr 模式下 __get__ 抛 AttributeError（三参 getattr 视同未命中）。
static int descr_instance_get(VM& vm, Value obj, Str* name, Value cv, Value* out, bool swallow_attr,
                              bool use_getattr) {
  if (!v_is_ptr(cv)) return 0;
  Root<Value> pobj(vm, obj);
  Root<Value> pname(vm, v_ptrv(name));  // 慢路径跨回调未挂根 name 可被 Major GC 回收（L3）
  Root<Value> pcv(RootLocalTag{}, vm, cv);  // pyl_descr_kind 首次刷新可能驻留名字（分配搬迁）：先钉住
  uint32_t dk = pyl_descr_kind(vm, pcv.get());
  if (!dk) return 0;
  auto IN = [&]() -> Instance* { return (Instance*)v_ptr(pobj.get()); };
  auto attr_fallback = [&](Value* excp, Value* res) -> int {
    // __get__ 抛 AttributeError：有 __getattr__ 则回落调用（CPython slot_tp_getattr_hook），否则按模式处理
    Root<Value> pexc(vm, *excp);
    Value ga = VAL_UNDEF;
    if (use_getattr) ga = type_find_attr(vm, IN()->type, pyl_rstr(vm, RID_GETATTR));
    if (ga != VAL_UNDEF) {
      Root<Value> pga(vm, ga);
      Value gargs[2] = {pobj.get(), v_ptrv(name)};
      if (swallow_attr) {
        static const ExcKind ATTRK[] = {EXC_ATTRIBUTE};
        return try_call_swallows(vm, pga.get(), gargs, 2, 1, ATTRK, res) ? 1 : -1;
      }
      *res = pyl_call(vm, pga.get(), gargs, 2);
      return 1;
    }
    if (swallow_attr) return -1;
    pyl_throw(vm, pexc.get());
    return 0;  // 不可达（pyl_throw 不返回），仅为编译器的返回路径完整性
  };
  if (dk & (TF_HAS_SET | TF_HAS_DELETE)) {  // 数据描述符
    if (!(dk & TF_HAS_GET)) {  // 只有 __set__/__delete__：返回描述符对象本身（同文档口径）
      *out = pcv.get();
      return 1;
    }
    Value exc;
    int rc = descr_get_call(vm, pcv.get(), pobj.get(), v_ptrv(IN()->type), out, &exc);
    if (rc > 0) return 1;
    if (rc < 0) return attr_fallback(&exc, out);
    *out = pcv.get();  // HAS_GET 与 __get__ 不一致（类字典并发修改的防御）：按对象本身
    return 1;
  }
  Value iv;
  if (inst_attr_get(vm, ::pyl::root_arg(vm, IN()), name, &iv)) {  // 非数据描述符：实例字典优先
    *out = iv;
    return 1;
  }
  Value exc;
  int rc = descr_get_call(vm, pcv.get(), pobj.get(), v_ptrv(IN()->type), out, &exc);
  if (rc > 0) return 1;
  if (rc < 0) return attr_fallback(&exc, out);
  *out = pcv.get();
  return 1;
}

// 类访问（C.x）：脚本描述符以 (obj, objtype) 调 __get__——类字典属性 obj=None、objtype=C；
// 元类属性 obj=C、objtype=meta（CPython type_getattro 的两段分支）。
// 返回 false = 非通用描述符，调用方走旧特判；true 时 *out 已产出。
static bool descr_class_get(VM& vm, Value cv, Value obj, Value objtype, Value* out) {
  if (!v_is_ptr(cv)) return false;
  Root<Value> pcv(RootLocalTag{}, vm, cv);  // 同上：刷新可能驻留名字，先钉住
  uint32_t dk = pyl_descr_kind(vm, pcv.get());
  if (!dk) return false;
  if (!(dk & TF_HAS_GET)) {  // 数据描述符无 __get__：类访问返回描述符对象本身
    *out = pcv.get();
    return true;
  }
  Value exc;
  int rc = descr_get_call(vm, pcv.get(), obj, objtype, out, &exc);
  if (rc > 0) return true;
  if (rc < 0) pyl_throw(vm, exc);
  *out = pcv.get();
  return true;
}

// 元类数据描述符优先（CPython type_getattro 第一阶段）：类对象属性查找先看
// type(C) 的 MRO 上是否有数据描述符（__set__/__delete__），有则先于 C 自身类字典调用。
// 返回 1=*out 已产出；-1=__get__ 抛 AttributeError（*exc 带异常）；0=无数据描述符。
static int meta_data_descr_get(VM& vm, Type* t, Value obj, Str* name, Value* out, Value* exc) {
  Type* mt = t->meta;
  if (!mt || mt == t || mt == vm.prim_types[PK_TYPE]) return 0;
  Value mv = type_find_attr(vm, mt, name);
  if (mv == VAL_UNDEF || !v_is_ptr(mv)) return 0;
  Root<Value> lpmv(RootLocalTag{}, vm, mv);
  uint32_t dk = pyl_descr_kind(vm, lpmv.get());
  if (!(dk & (TF_HAS_SET | TF_HAS_DELETE))) return 0;
  if (!(dk & TF_HAS_GET)) {  // 仅 __set__/__delete__：描述符对象本身
    *out = lpmv.get();
    return 1;
  }
  Value mtype_v = v_ptrv(mt);
  int rc = descr_get_call(vm, lpmv.get(), obj, mtype_v, out, exc);
  if (rc > 0) return 1;
  if (rc < 0) return -1;
  *out = lpmv.get();  // HAS_GET 与 __get__ 不一致（并发修改类字典的防御）
  return 1;
}

// 属性解析产物（内联缓存消费，技术方案 §5.3）

// 内建值的类字典回落：方法表未命中后由下方三处属性路径回落。
static bool builtin_clsdict_lookup(VM& vm, PrimKind k, Str* name, Value* raw) {
  Type* t = vm.prim_types[k];
  return t && t->dict && dict_get_str(vm, ::pyl::root_arg(vm, t->dict), name, raw);
}

// 内建值的类字典属性解析：描述符统一走 __get__（原生三件套含在内），普通函数绑 self。
static Value builtin_clsdict_resolve(VM& vm, PrimKind k, Value obj, Value cv) {
  if (v_is_ptr(cv) && pyl_descr_kind(vm, cv) != 0) {
    Value out, exc;
    int rc = descr_get_call(vm, cv, obj, v_ptrv(vm.prim_types[k]), &out, &exc);
    if (rc > 0) return out;
    if (rc < 0) pyl_throw(vm, exc);
    return cv;  // 无 __get__ 的数据描述符：对象本身
  }
  if (v_is_ptr(cv) && (v_ptr(cv)->tt == T_FUNCTION || v_ptr(cv)->tt == T_NATIVE))
    return bind_method(vm, obj, cv);
  return cv;
}

// 实例属性读取的唯一咽喉点：字典模式走 attrs；shape 快速模式走槽数组。
static bool attrs_name_traceback(const Str* n) {
  return n && n->len == 13 && memcmp(n->data, "__traceback__", 13) == 0;
}
static bool attrs_name_dict(const Str* n) {
  return n && n->len == 8 && memcmp(n->data, "__dict__", 8) == 0;
}
static bool inst_attr_get(VM& vm, Handle<Instance> hin, Str* name, Value* out) {
  // 延迟 traceback：首次读取 __traceback__ 才物化文本（避免展开期读盘/格式化）。
  if (attrs_name_traceback(name)) pyl_materialize_lazy_traceback(vm, hin.value());
  Root<Instance> in(vm, hin.value());
  if (in->attrs) return dict_get_str(vm, ::pyl::root_arg(vm, in->attrs), name, out);
  if (!in->shape) return false;
  int32_t sl = shape_find_slot(in->shape, name);
  if (sl < 0) return false;
  Value v = (in->slots && (uint32_t)sl < inst_cap(in)) ? in->slots[sl] : VAL_UNDEF;
  if (v == VAL_UNDEF) return false;
  *out = v;
  return true;
}
// 宿主/VM 内部读实例自身属性（不经描述符/__getattr__）：字典模式或 shape 槽。
bool pyl_inst_attr_get(VM& vm, Value obj, Str* name, Value* out) {
  if (!v_is_ptr(obj) || v_ptr(obj)->tt != T_INSTANCE) return false;
  return inst_attr_get(vm, ::pyl::root_arg(vm, (Instance*)v_ptr(obj)), name, out);
}
// 内部元数据读：attrs 只按 str 键探测，不跑用户 __hash__/__eq__（异常打印/链接专用）。
bool pyl_inst_attr_get_internal(VM& vm, Value obj, Str* name, Value* out) {
  if (!v_is_ptr(obj) || v_ptr(obj)->tt != T_INSTANCE) return false;
  Instance* in = (Instance*)v_ptr(obj);
  if (in->attrs) return dict_get_str_internal(vm, ::pyl::root_arg(vm, in->attrs), name, out);
  if (!in->shape) return false;
  int32_t sl = shape_find_slot(in->shape, name);
  if (sl < 0) return false;
  Value v = (in->slots && (uint32_t)sl < inst_cap(in)) ? in->slots[sl] : VAL_UNDEF;
  if (v == VAL_UNDEF) return false;
  *out = v;
  return true;
}

int pyl_lookup_attr(VM& vm, Value obj, Str* name, Value* raw) {
  if (v_is_ptr(obj)) {
    GCObject* o = v_ptr(obj);
    if (o->tt == T_INSTANCE) {
      // 实例字典/类字典查找可重入键 __eq__（generic 表）与分配：typed 根，每次从根槽重取。
      Root<Instance> robj(vm, (Instance*)o);
      auto IN = [&]() -> Instance* {
        NoGCGuard nogc(vm);
        return robj.raw(nogc);
      };
      Instance* in = IN();
      // 实例级 __getattribute__ 覆写：所有名字（含 __class__/__dict__）都必须走用户钩子，IC 让路。
      if (pyl_type_has_custom_getattribute(vm, in->type)) return 3;
      in = IN();  // 钩子判定可能驻留名字
      if (dunder_name(name, 8) &&
          (str_eq(name, pyl_rstr(vm, RID_CLASS)) || str_eq(name, pyl_rstr(vm, RID_DICT))))
        return 3;  // __class__ / __dict__ 与 pyl_getattr 同序，不走 attrs 遮蔽
      in = IN();  // pyl_rstr 首用可分配搬迁
      // 描述符三类型实例（真类型化轮）：getset 字段直读在 pyl_getattr——类字典原生一律慢路径
      if (in->type->payload_kind == PK_PROPERTY || in->type->payload_kind == PK_CLASSMETHOD ||
          in->type->payload_kind == PK_STATICMETHOD)
        return 3;
      Value cv = type_find_attr(vm, in->type, name);
      // 类字典 MRO 遍历可重入键 __eq__：实例可能已搬迁，后续 inst_attr_get 必须用现地址
      in = IN();
      if (cv != VAL_UNDEF) {
        Root<Value> lpcv(RootLocalTag{}, vm, cv);  // inst_attr_get 可重入搬迁：cv 随槽更新，未命中回填时不悬垂
        if (pyl_descr_kind(vm, lpcv.get()) != 0) return 3;  // property/class/static（含三类型子类实例）
                                                           // 与脚本通用描述符：慢路径（kind2 值缓存按
                                                           // tt<<8 键会跨实例串值，且必须走 __get__）
        Value out;
        if (inst_attr_get(vm, ::pyl::root_arg(vm, in), name, &out)) {
          *raw = out;
          return 2;
        }
        // inst_attr_get 可重入（generic attrs 键 __eq__）删除类属性：不得缓存/返回已删的旧 cv，
        // 按未命中交慢路径回落 __getattr__/AttributeError（H17）。
        cv = type_find_attr(vm, IN()->type, name);
        if (cv == VAL_UNDEF) return 3;
        if (v_is_ptr(cv) && (v_ptr(cv)->tt == T_FUNCTION || v_ptr(cv)->tt == T_NATIVE ||
                             v_ptr(cv)->tt == T_LRU)) {
          *raw = cv;
          return 1;
        }
        *raw = cv;
        return 2;
      }
      Value out;
      if (inst_attr_get(vm, ::pyl::root_arg(vm, in), name, &out)) {
        *raw = out;
        return 2;
      }
      return 3;  // __getattr__ / AttributeError 慢路径
    }
    if (o->tt == T_TYPE || o->tt == T_MODULE || o->tt == T_FUNCTION || o->tt == T_PLUGIN) return 3;
    if (o->tt == T_WRAPPER) return 3;  // 描述符三类型（真类型化轮）：getset 字段直读与方法绑定
                                       // 全走 pyl_getattr 慢路径——类型字典原生不得在此按方法绑
    if (o->tt == T_LRU) return 3;      // 含 __wrapped__ 等实例异质属性，走慢路径
    if (o->tt == T_ARRAY) {
      // 名字比较要 intern（可分配搬迁）：本分支内钉住 array，prim_kind 再取现态
      Root<Value> lpobj(RootLocalTag{}, vm, obj);
      if (str_eq(name, pyl_str_c(vm, "typecode")) || str_eq(name, pyl_str_c(vm, "itemsize")))
        return 3;  // 同上：各 array 实例 typecode/itemsize 不同，不能按 tt<<8 缓存
    }
    PrimKind k = prim_kind(vm, obj);
    if (vm.method_tables[k]) {
      Value out;
      if (dict_get_str(vm, ::pyl::root_arg(vm, vm.method_tables[k]), name, &out)) {
        *raw = out;
        return 1;  // bind self=obj
      }
    }
    {
      Value cv;
      if (builtin_clsdict_lookup(vm, k, name, &cv)) {
        if (pyl_descr_kind(vm, cv) != 0) return 3;
        *raw = cv;
        return (v_is_ptr(cv) && (v_ptr(cv)->tt == T_FUNCTION || v_ptr(cv)->tt == T_NATIVE)) ? 1 : 2;
      }
    }
    return 3;
  }
  return 3;
}

// super 代理属性查找：沿 obj 实际类型 MRO 中 cls 之后的区间
static Value super_getattr(VM& vm, Handle<Super> hsp, Str* name) {
  Root<Super> sp(vm, hsp.value());
  // 内省属性（CPython 同）：__thisclass__ = 起点类
  if (str_eq(name, pyl_str_c(vm, "__thisclass__"))) return v_ptrv(sp->cls);
  if (str_eq(name, pyl_str_c(vm, "__self__"))) return v_is_ptr(sp->bind) ? sp->bind : sp->obj;
  // 沿 obj 的类型的 MRO
  Type* t = nullptr;
  if (v_is_ptr(sp->obj) && v_ptr(sp->obj)->tt == T_INSTANCE) t = ((Instance*)v_ptr(sp->obj))->type;
  else if (v_is_ptr(sp->obj) && v_ptr(sp->obj)->tt == T_TYPE) t = (Type*)v_ptr(sp->obj);
  if (!t)
    pyl_error(vm, EXC_TYPE, "super(cls, obj): obj is not an instance of cls");
  Value out = VAL_UNDEF;
  uint32_t from = 0;                        // 起点类在 MRO 里的下标 + 1；不在则 0
  for (uint32_t i = 0; i < t->nmro; i++)
    if (t->mro[i] == sp->cls) { from = i + 1; break; }
  // 取到的方法绑定到谁：常规是 obj；元类方法里的 super.__call__ 绑定到首参 cls
  Value self_v = v_is_ptr(sp->bind) ? sp->bind : sp->obj;
  for (uint32_t j = from; j < t->nmro; j++) {  // nogc: 命中即返回，至多产出一个绑定方法
    Dict* d = t->mro[j]->dict;
    if (!(d && dict_get_str(vm, ::pyl::root_arg(vm, d), name, &out))) continue;
    // 描述符统一协议（P4）：沿 MRO 取到即调 __get__(descr, self, type(self))；
    // 数据描述符无 __get__ 时返回对象本身（CPython super 同型）。三件套/脚本描述符同一路径。
    if (v_is_ptr(out)) {
      Root<Value> lpout(RootLocalTag{}, vm, out);  // 刷新/回调可搬迁
      uint32_t dk = pyl_descr_kind(vm, lpout.get());
      if (dk != 0) {
        if (dk & TF_HAS_GET) {
          Root<Value> lpsv(RootLocalTag{}, vm, self_v);
          Value objtype = v_is_ptr(lpsv.get()) && v_ptr(lpsv.get())->tt == T_INSTANCE
                              ? v_ptrv(((Instance*)v_ptr(lpsv.get()))->type)
                              : lpsv.get();
          Value dv, exc;
          int rc = descr_get_call(vm, lpout.get(), lpsv.get(), objtype, &dv, &exc);
          if (rc > 0) return dv;
          if (rc < 0) pyl_throw(vm, exc);
        }
        return lpout.get();  // 无 __get__ 的数据描述符：对象本身
      }
      out = lpout.get();
    }
    if (v_is_ptr(out) && (v_ptr(out)->tt == T_FUNCTION || v_ptr(out)->tt == T_NATIVE)) {
      // 绑定 self（脚本/native 方法）或原值
      Bound* b = (Bound*)gc_alloc(vm, T_BOUND, sizeof(Bound));
      b->self = self_v;
      b->func = out;
      // Bound 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：self/func 可为幼年引用（审计-11 C2）
      gc_barrier(vm, (GCObject*)b, b->self);
      gc_barrier(vm, (GCObject*)b, b->func);
      return v_ptrv(b);
    }
    return out;
  }
  // object.__init__ 空实现落点
  if (str_eq(name, pyl_rstr(vm, RID_INIT))) {
    Value f;
    if (dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__object_init__"), &f)) {
      Bound* b = (Bound*)gc_alloc(vm, T_BOUND, sizeof(Bound));
      b->self = sp->obj;
      b->func = f;
      gc_barrier(vm, (GCObject*)b, b->self);  // OLD Bound → 幼年 self/func
      gc_barrier(vm, (GCObject*)b, b->func);
      return v_ptrv(b);
    }
  }
  // super.__init_subclass__(**kw) 同型：MRO 中 cls 之后无人定义时的落点（object 的空实现）。
  if (str_eq(name, pyl_str_c(vm, "__init_subclass__"))) {
    Value f;
    if (dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__object_init_subclass__"), &f)) {
      Bound* b = (Bound*)gc_alloc(vm, T_BOUND, sizeof(Bound));
      b->self = v_is_ptr(sp->bind) ? sp->bind : sp->obj;
      b->func = f;
      gc_barrier(vm, (GCObject*)b, b->self);  // OLD Bound → 幼年 self/func
      gc_barrier(vm, (GCObject*)b, b->func);
      return v_ptrv(b);
    }
  }
  pyl_error(vm, EXC_ATTRIBUTE, "super() has no attribute '%s'", name->data);
}

// ---------------- 全吞读取（??. / getattr 三参） ----
// pcall 辅助：执行可能抛错的查找回调
static bool try_call_swallows(VM& vm, Value f, Value* args, uint32_t nargs,
                              uint32_t n_kinds, const ExcKind* kinds, Value* out) {
  Value r;
  if (pyl_pcall(vm, f, args, nargs, &r) == 0) {
    *out = r;
    return true;
  }
  for (uint32_t i = 0; i < n_kinds; i++)
    if (exc_is(vm, r, kinds[i])) return false;
  pyl_throw(vm, r);
}

static Value module_annotations(VM& vm, Module* m);  // 定义在后（注解模型一节）

bool pyl_trygetattr(VM& vm, Value obj, Str* name, Value* out) {
  Root<Value> pname(vm, v_ptrv(name));  // 慢路径跨回调未挂根 name 可被 Major GC 回收（L3）
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_FRAME) {
    if (mon_frame_getattr(vm, (FrameObj*)v_ptr(obj), name, out)) return true;
    return false;
  }
  static const ExcKind ATTR[] = {EXC_ATTRIBUTE};
  if (v_is_ptr(obj)) {
    GCObject* o = v_ptr(obj);
    if (o->tt == T_SUPER) {  // 罕见路径：pcall 包 getattr 精确捕获
      Value getattr_fn;
      if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "getattr"), &getattr_fn))
        return false;
      Value gargs[2] = {obj, v_ptrv(name)};
      return try_call_swallows(vm, getattr_fn, gargs, 2, 1, ATTR, out);
    }
    if (o->tt == T_INSTANCE) {
      // 实例可搬 + attrs 字典的键 __eq__ 可重入（generic 实例字典）：typed 根，
      // obj/in 都在每次潜在重入后从根槽重取。
      Root<Instance> robj(vm, (Instance*)o);
      auto IN = [&]() -> Instance* {
        NoGCGuard nogc(vm);
        return robj.raw(nogc);
      };
      Instance* in = IN();
      // 实例级 __getattribute__：hasattr/三参 getattr 同走用户钩子；AttributeError 视同未命中。
      if (pyl_type_has_custom_getattribute(vm, in->type)) {
        Type* owner = nullptr;
        Value hook = type_find_attr_owner(vm, in->type, pyl_str_c(vm, "__getattribute__"), &owner);
        if (hook != VAL_UNDEF && owner && owner != vm.object_type) {
          Value r;
          Value hargs[2] = {robj.value(), v_ptrv(name)};
          if (pyl_pcall(vm, hook, hargs, 2, &r) == 0) { *out = r; return true; }
          if (!exc_is(vm, r, EXC_ATTRIBUTE)) pyl_throw(vm, r);
          Value ga = type_find_attr(vm, IN()->type, pyl_rstr(vm, RID_GETATTR));
          if (ga != VAL_UNDEF) {
            Value gargs[2] = {robj.value(), v_ptrv(name)};
            return try_call_swallows(vm, ga, gargs, 2, 1, ATTR, out);
          }
          return false;
        }
      }
      in = IN();  // 钩子判定可搬迁
      if (dunder_name(name, 9) && str_eq(name, pyl_rstr(vm, RID_CLASS))) { *out = v_ptrv(in->type); return true; }
      if (dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) {  // 实例属性字典（同 pyl_getattr）
        pyl_materialize_lazy_traceback(vm, robj.value());
        pyl_inst_materialize(vm, robj.value());  // shape 快速模式 → 字典模式（幂等）
        *out = v_ptrv(IN()->attrs);
        return true;
      }
      {  // getset 字段（p.fget / cm.__func__ 等）：原生载荷直读，先于实例字典
        Value fv;
        if (descr_field_get(vm, robj.value(), name, &fv)) { *out = fv; return true; }
        in = IN();
      }
      Value av;
      Value cv = type_find_attr(vm, in->type, name);
      in = IN();  // 防御：类字典遍历期间的分配/搬迁
      if (cv != VAL_UNDEF) {
        Root<Value> lpcv(RootLocalTag{}, vm, cv);  // inst_attr_get 可重入：cv 随根槽更新
        // 通用描述符：__get__ 抛 AttributeError 视同未命中（三参 getattr/hasattr 语义）
        Value gv;
        int gst = descr_instance_get(vm, robj.value(), name, cv, &gv, true, true);
        if (gst > 0) { *out = gv; return true; }
        if (gst < 0) return false;
        cv = lpcv.get();
        if (inst_attr_get(vm, ::pyl::root_arg(vm, in), name, &av)) { *out = av; return true; }
        cv = lpcv.get();
        if (v_is_ptr(cv) && (v_ptr(cv)->tt == T_FUNCTION || v_ptr(cv)->tt == T_NATIVE)) {
          *out = bind_method(vm, robj.value(), cv);
          return true;
        }
        *out = cv;
        return true;
      }
      if (inst_attr_get(vm, ::pyl::root_arg(vm, in), name, &av)) { *out = av; return true; }
      in = IN();
      Value ga = type_find_attr(vm, in->type, pyl_rstr(vm, RID_GETATTR));
      if (ga != VAL_UNDEF) {
        Value gargs[2] = {robj.value(), v_ptrv(name)};  // 未绑定函数：显式传 self
        return try_call_swallows(vm, ga, gargs, 2, 1, ATTR, out);
      }
      return false;
    }
    if (o->tt == T_PLUGIN) {  // v5：与 pyl_getattr 的 T_PLUGIN 分支同序（hasattr/三参 getattr 可探）
      PluginObj* po = (PluginObj*)o;
      const pyl_obj_hooks* hk = po->hooks;
      if (dunder_name(name, 9) && str_eq(name, pyl_rstr(vm, RID_CLASS)) && po->type) {
        *out = v_ptrv(po->type);
        return true;
      }
      if (plugin_allows_attrs(hk) && dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) {
        if (!po->attrs) {
          po->attrs = pyl_new_dict(vm);
          gc_barrier(vm, o, v_ptrv(po->attrs));
        }
        *out = v_ptrv(po->attrs);
        return true;
      }
      if (po->type) {  // ① 类型字典
        Value cv = type_find_attr(vm, po->type, name);
        if (cv != VAL_UNDEF) {
          Root<Value> lpcv(RootLocalTag{}, vm, cv);
          uint32_t dk = pyl_descr_kind(vm, cv);
          if (dk) {
            Value outv, exc;
            int rc = descr_get_call(vm, cv, obj, v_ptrv(po->type), &outv, &exc);
            if (rc > 0) { *out = outv; return true; }
            if (rc < 0) return false;  // AttributeError 视同未命中（与实例路径同律）
            *out = cv;  // 无 __get__ 的数据描述符：对象本身
            return true;
          }
          cv = lpcv.get();
          if (v_is_ptr(cv) && (v_ptr(cv)->tt == T_FUNCTION || v_ptr(cv)->tt == T_NATIVE)) {
            *out = bind_method(vm, obj, cv);
            return true;
          }
          *out = cv;
          return true;
        }
      }
      if (hk && hk->getattr) {  // ② 钩子（err=1 视同未命中）
        int err = 0;
        Value r = pyl_ext_hook_getattr(vm, po, name, &err);
        if (!err) { *out = r; return true; }
      }
      if (po->attrs) {  // ③ 脚本属性字典
        Value av;
        if (dict_get_str(vm, ::pyl::root_arg(vm, po->attrs), name, &av)) { *out = av; return true; }
      }
      return false;
    }
    if (o->tt == T_FUNCTION) {  // 函数属性（与 pyl_getattr 的 T_FUNCTION 分支同序；未命中落方法表）
      // 函数 attrs（= __dict__）可被用户写入非 str 键而变 generic：dict_get_str 会跑
      // 用户 __hash__/__eq__ 并搬迁 fn。先钉住（槽随 GC 更新）。
      Root<Value> pfn(vm, obj);
      Function* fn = (Function*)v_ptr(pfn.get());
      Value fav;
      if (fn->slots && dict_get_str(vm, ::pyl::root_arg(vm, fn->slots), name, &fav)) { *out = fav; return true; }
      fn = (Function*)v_ptr(pfn.get());  // 查找可重入（generic 字典键 __eq__/__hash__）→ 重取
      if (dunder_name(name, 7) &&
          (str_eq(name, pyl_str_c(vm, "__globals__")) || str_eq(name, pyl_rstr(vm, RID_MODULE)) ||
           str_eq(name, pyl_str_c(vm, "__code__")))) {
        *out = pyl_getattr(vm, pfn.get(), name);  // 数据描述符：先于 __dict__（同 pyl_getattr）
        return true;
      }
      if (fn->attrs && dict_get_str(vm, ::pyl::root_arg(vm, fn->attrs), name, &fav)) { *out = fav; return true; }
      fn = (Function*)v_ptr(pfn.get());  // 同上：attrs 查找可重入
      if (fn->p->name && str_eq(name, pyl_rstr(vm, RID_NAME))) { *out = v_ptrv(fn->p->name); return true; }
      if (str_eq(name, pyl_str_c(vm, "__annotations__")) || str_eq(name, pyl_str_c(vm, "__annotate__")) ||
          str_eq(name, pyl_str_c(vm, "__type_params__")) ||
          str_eq(name, pyl_str_c(vm, "__defaults__")) ||
          str_eq(name, pyl_str_c(vm, "__kwdefaults__")) ||
          str_eq(name, pyl_rstr(vm, RID_DICT)) ||
          str_eq(name, pyl_str_c(vm, "__doc__")) || str_eq(name, pyl_str_c(vm, "__qualname__"))) {
        *out = pyl_getattr(vm, pfn.get(), name);  // 前面的 dict_get 可重入搬迁：用根槽真相
        return true;
      }
      // 未命中继续落方法表/prim_kind：同步根槽真相，避免后续使用已搬迁的旧 obj/o。
      o = v_ptr(obj = pfn.get());  // pinlocal: 赋值同步根槽（非重入后读取旧 obj）
    }
    if (o->tt == T_TYPE) {
      Type* t = (Type*)o;
      auto meta_getattr_swallow = [&](Value* res) -> bool {
        Type* mt = t->meta ? t->meta : vm.prim_types[PK_TYPE];
        if (mt == vm.prim_types[PK_TYPE]) return false;
        Value hf = type_find_attr(vm, mt, pyl_rstr(vm, RID_GETATTR));
        if (v_is_ptr(hf) && (v_ptr(hf)->tt == T_FUNCTION || v_ptr(hf)->tt == T_NATIVE)) {
          Value hargs[2] = {obj, v_ptrv(name)};
          return try_call_swallows(vm, hf, hargs, 2, 1, ATTR, res);
        }
        return false;
      };
      // 元类覆盖 __getattribute__：与 pyl_getattr 同口径（先于默认类字典查找）。
      // AttributeError 回落元类 __getattr__（CPython slot_tp_getattro_hook）。
      Type* mt0 = t->meta ? t->meta : vm.prim_types[PK_TYPE];
      if (mt0 != vm.prim_types[PK_TYPE]) {
        Value gf = type_find_attr(vm, mt0, pyl_str_c(vm, "__getattribute__"));
        if (v_is_ptr(gf) && v_ptr(gf)->tt == T_FUNCTION) {
          Value gargs[2] = {obj, v_ptrv(name)};
          Value r;
          if (pyl_pcall(vm, gf, gargs, 2, &r) == 0) { *out = r; return true; }
          if (!exc_is(vm, r, EXC_ATTRIBUTE)) pyl_throw(vm, r);
          return meta_getattr_swallow(out);
        }
      }
      if (t->name && str_eq(name, pyl_rstr(vm, RID_NAME))) { *out = v_ptrv(t->name); return true; }
      {
        Value sv;
        if (type_getset_attr(vm, t, name, &sv)) { *out = sv; return true; }
      }
      // 元类数据描述符优先于类自身字典（CPython type_getattro）
      {
        Value mout, mex;
        int mrc = meta_data_descr_get(vm, t, obj, name, &mout, &mex);
        if (mrc > 0) { *out = mout; return true; }
        if (mrc < 0) return meta_getattr_swallow(out);
      }
      Value cv = type_find_attr(vm, t, name);
      if (cv == VAL_UNDEF && t->meta && t->meta != t) {
        // 类自身 MRO 未命中：回落到元类的 MRO（同 pyl_getattr——普通方法绑定到类，元类上的 classmethod 绑定到元类自己）
        Value mv = type_find_attr(vm, t->meta, name);
        if (mv != VAL_UNDEF) {
          // 通用描述符：元类属性以 (C, meta) 调 __get__；AttributeError 回落元类 __getattr__
          if (v_is_ptr(mv)) {
            Root<Value> lpmv(RootLocalTag{}, vm, mv);
            uint32_t dk = pyl_descr_kind(vm, lpmv.get());
            if (dk != 0) {
              if (dk & TF_HAS_GET) {
                Value exc;
                int rc = descr_get_call(vm, lpmv.get(), obj, v_ptrv(t->meta), out, &exc);
                if (rc > 0) return true;
                if (rc < 0) return meta_getattr_swallow(out);
              }
              *out = lpmv.get();
              return true;
            }
            mv = lpmv.get();
          }
          if (v_is_ptr(mv) && (v_ptr(mv)->tt == T_FUNCTION || v_ptr(mv)->tt == T_NATIVE)) {
            *out = bind_method(vm, obj, mv);
            return true;
          }
          *out = mv;
          return true;
        }
      }
      if (cv == VAL_UNDEF) {  // 合成槽位（同 pyl_getattr）
        if (str_eq(name, pyl_str_c(vm, "__qualname__"))) {
          *out = t->qualname ? v_ptrv(t->qualname) : (t->name ? v_ptrv(t->name) : VAL_NONE);
          return true;
        }
        if (str_eq(name, pyl_rstr(vm, RID_MODULE)) && type_is_static(vm, t)) {
          *out = v_ptrv(pyl_str_c(vm, "builtins"));
          return true;
        }
        // 元类 __getattr__：默认查找未命中时调用（与 pyl_getattr 同口径）
        return meta_getattr_swallow(out);
      }
      // 通用描述符：C.x 以 (None, C) 调 __get__；AttributeError 回落元类 __getattr__（三参 getattr 语义）
      if (v_is_ptr(cv)) {
        Root<Value> pcv(RootLocalTag{}, vm, cv);
        uint32_t dk = pyl_descr_kind(vm, pcv.get());
        if (dk != 0) {
          if (dk & TF_HAS_GET) {
            Value exc;
            int rc = descr_get_call(vm, pcv.get(), VAL_NONE, obj, out, &exc);
            if (rc > 0) return true;
            if (rc < 0) return meta_getattr_swallow(out);
          }
          *out = pcv.get();
          return true;
        }
        cv = pcv.get();
      }
      *out = cv;
      return true;
    }
    if (o->tt == T_MODULE) {
      Module* m = (Module*)o;
      if (dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) {  // 模块命名空间（CPython 同）
        *out = v_ptrv(m->globals);
        return true;
      }
      if (dunder_name(name, 7) && str_eq(name, pyl_str_c(vm, "__annotations__"))) {  // PEP 649：惰性
        *out = module_annotations(vm, m);
        return true;
      }
      Value mv;
      if (m->globals && dict_get_str(vm, ::pyl::root_arg(vm, m->globals), name, &mv)) { *out = mv; return true; }
      // PEP 562 模块级 __getattr__：未命中时以 (name,) 调用；AttributeError 吞成 false
      Value mg;
      if (m->globals && dict_get_str(vm, ::pyl::root_arg(vm, m->globals), pyl_rstr(vm, RID_GETATTR), &mg)) {
        Value gargs[1] = {v_ptrv(name)};
        return try_call_swallows(vm, mg, gargs, 1, 1, ATTR, out);
      }
      return false;
    }
    if (o->tt == T_MEMVIEW) {  // 数据 getset（本次轮；未命中落方法表）
      if (mv_getset(vm, (MemView*)o, name, out)) return true;
    }
    if (o->tt == T_SHARED) {
      if (pyl_thread_shared_getattr(vm, (SharedObj*)o, name, out)) return true;
    }
    if (o->tt == T_SLICE) {  // start / stop / step（槽位原样存）；其余名落方法表
      Slice* s = (Slice*)o;
      if (str_eq(name, pyl_str_c(vm, "start"))) { *out = s->start; return true; }
      if (str_eq(name, pyl_str_c(vm, "stop"))) { *out = s->stop; return true; }
      if (str_eq(name, pyl_str_c(vm, "step"))) { *out = s->step; return true; }
    }
    // T_WRAPPER：getset 字段直读；方法名落类型字典（尾部 builtin_clsdict_lookup 绑定）
    if (o->tt == T_WRAPPER) {
      Value fv;
      if (descr_field_get(vm, obj, name, &fv)) { *out = fv; return true; }
    }
    if (o->tt == T_NATIVE || o->tt == T_BOUND) {  // 内建函数 / 绑定方法的名字（与 pyl_getattr 同序）
      if (dunder_name(name, 7) &&
          (str_eq(name, pyl_rstr(vm, RID_NAME)) || str_eq(name, pyl_str_c(vm, "__qualname__")))) {
        Value fn = o->tt == T_NATIVE ? obj : ((Bound*)o)->func;
        if (v_is_ptr(fn) && v_ptr(fn)->tt == T_NATIVE && ((Native*)v_ptr(fn))->name) {
          *out = v_ptrv(((Native*)v_ptr(fn))->name);
          return true;
        }
      }
      if (o->tt == T_BOUND) {  // 绑定方法 / 绑定内建函数的内省属性
        if (str_eq(name, pyl_rstr(vm, RID_CLASS))) { *out = pyl_type_of(vm, obj); return true; }
        if (str_eq(name, pyl_str_c(vm, "__self__"))) { *out = ((Bound*)o)->self; return true; }
        // __func__ 仅脚本方法（method）有
        if (str_eq(name, pyl_str_c(vm, "__func__")) && v_is_ptr(((Bound*)o)->func) &&
            v_ptr(((Bound*)o)->func)->tt == T_FUNCTION) {
          *out = ((Bound*)o)->func;
          return true;
        }
        // 其余属性转发到被绑定的脚本函数（同 pyl_getattr；__class__/__dict__ 除外）
        Value fn = ((Bound*)o)->func;
        if (v_is_ptr(fn) && v_ptr(fn)->tt == T_FUNCTION &&
            !str_eq(name, pyl_str_c(vm, "__class__")) &&
            !str_eq(name, pyl_str_c(vm, "__dict__"))) {
          // P0/H-41：内层 pyl_trygetattr 可经函数 attrs 的 generic __eq__ 重入并搬迁 Bound；
          // obj 挂 Root<Value> 随 GC 更新，返回后重取 o，禁止继续使用入口裸指针。
          Root<Value> pobj(RootLocalTag{}, vm, obj);
          bool ok = pyl_trygetattr(vm, fn, name, out);
          obj = pobj.get();
          o = v_ptr(obj);
          if (ok) return true;
        }
      }
    }
    // 原生数据属性：与 pyl_getattr 同表（hasattr/3 参 getattr/??. 不得漏）
    if (o->tt == T_FILE) {
      File* f = (File*)o;
      if (str_eq(name, pyl_str_c(vm, "closed"))) { *out = f->closed ? VAL_TRUE : VAL_FALSE; return true; }
      if (str_eq(name, pyl_str_c(vm, "name"))) { *out = f->name ? v_ptrv(f->name) : VAL_NONE; return true; }
      if (str_eq(name, pyl_str_c(vm, "mode"))) { *out = f->mode_s ? v_ptrv(f->mode_s) : VAL_NONE; return true; }
      if (str_eq(name, pyl_str_c(vm, "encoding"))) {
        *out = (!f->binary && !f->enc) ? v_ptrv(pyl_str_c(vm, "utf-8"))
               : f->enc ? v_ptrv(f->enc) : VAL_NONE;
        return true;
      }
      if (str_eq(name, pyl_str_c(vm, "errors"))) {
        *out = f->errs ? v_ptrv(f->errs)
               : (f->binary ? VAL_NONE : v_ptrv(pyl_str_c(vm, "strict")));
        return true;
      }
    }
    if (o->tt == T_RANGE) {
      Range* r = (Range*)o;
      if (str_eq(name, pyl_str_c(vm, "start"))) { *out = pyl_int(vm, r->start); return true; }
      if (str_eq(name, pyl_str_c(vm, "stop"))) { *out = pyl_int(vm, r->stop); return true; }
      if (str_eq(name, pyl_str_c(vm, "step"))) { *out = pyl_int(vm, r->step); return true; }
    }
    if (o->tt == T_LRU) {
      if (str_eq(name, pyl_str_c(vm, "__wrapped__"))) { *out = ((LruCache*)o)->fn; return true; }
    }
    if (o->tt == T_ARRAY) {
      Array* a = (Array*)o;
      if (str_eq(name, pyl_str_c(vm, "typecode"))) {
        char c = arr_typecode_char(a);
        *out = v_ptrv(pyl_str_new(vm, &c, 1, true));
        return true;
      }
      if (str_eq(name, pyl_str_c(vm, "itemsize"))) { *out = pyl_int(vm, arr_itemsize(a)); return true; }
    }
    if (o->tt == T_DICTVIEW) {
      if (str_eq(name, pyl_str_c(vm, "mapping"))) {
        *out = v_ptrv(pyl_new_mappingproxy(vm, ((DictView*)o)->d));
        return true;
      }
    }
    if (o->tt == T_DECIMAL) {
      if (str_eq(name, pyl_str_c(vm, "real"))) { *out = obj; return true; }
      if (str_eq(name, pyl_str_c(vm, "imag"))) { *out = pyl_int(vm, 0); return true; }
    }
    if (o->tt == T_DECCTX && dec_ctx_getattr(vm, (DecCtx*)o, name, out)) return true;
  }
  // 原生方法表（含非对象接收者：int/str/list... 的方法）
  PrimKind k = prim_kind(vm, obj);
  if (vm.method_tables[k]) {
    Value mv;
    if (dict_get_str(vm, ::pyl::root_arg(vm, vm.method_tables[k]), name, &mv)) {
      *out = bind_method(vm, obj, mv);
      return true;
    }
  }
  {
    Value cv;
    if (builtin_clsdict_lookup(vm, k, name, &cv)) {
      *out = builtin_clsdict_resolve(vm, k, obj, cv);
      return true;
    }
  }
  return false;
}

bool pyl_trygetitem(VM& vm, Value obj, Value key, Value* out) {
  if (!v_is_ptr(obj)) return false;
  GCObject* o = v_ptr(obj);
  int64_t idx;
  switch (o->tt) {
    case T_DICT:
      return dict_get(vm, ::pyl::root_arg(vm, (Dict*)o), key, out);
    case T_MAPPINGPROXY:  // 只读视图：转发底层字典
      return dict_get(vm, ::pyl::root_arg(vm, ((MappingProxy*)o)->d), key, out);
    case T_LIST: {
      Root<Value> po(vm, obj);
      List* l = (List*)v_ptr(po.get());
      if (!v_as_int64(vm, key, &idx)) return false;
      l = (List*)v_ptr(po.get());  // __index__ 回调可能搬迁
      if (idx < 0) idx += l->size;
      if (idx < 0 || idx >= (int64_t)l->size) return false;
      *out = l->items[idx];
      return true;
    }
    case T_TUPLE: {
      Root<Value> po(vm, obj);
      Tuple* t = (Tuple*)v_ptr(po.get());
      if (!v_as_int64(vm, key, &idx)) return false;
      t = (Tuple*)v_ptr(po.get());  // __index__ 回调可能搬迁
      if (idx < 0) idx += t->len;
      if (idx < 0 || idx >= (int64_t)t->len) return false;
      *out = t->items[idx];
      return true;
    }
    case T_STR: {  // 码点索引
      Str* s = (Str*)o;
      if (!v_as_int64(vm, key, &idx)) return false;
      uint32_t cplen = pyl_str_cplen_vm(vm, s);
      if (idx < 0) idx += cplen;
      if (idx < 0 || idx >= (int64_t)cplen) return false;
      if (s->h.marked & GC_STR_SIDE) {
        if (const uint32_t* offs = pyl_str_pos_offsets(vm, s)) {
          uint32_t b0 = offs[(uint32_t)idx], b1 = offs[(uint32_t)idx + 1];
          *out = v_ptrv(pyl_str_new(vm, s->data + b0, b1 - b0, false));
          return true;
        }
      }
      if (s->h.marked & GC_ASCII) {  // 码点下标==字节偏移：免整串 UTF-8 扫描
        *out = v_ptrv(pyl_str_new(vm, s->data + idx, 1, false));
        return true;
      }
      const char* p = s->data, * e = s->data + s->len;
      int64_t i = 0;
      while (p < e) {
        uint32_t adv;
        utf8_decode(p, e, &adv);
        if (i == idx) { *out = v_ptrv(pyl_str_new(vm, p, adv, false)); return true; }
        p += adv;
        i++;
      }
      return false;
    }
    case T_U32STR: {
      U32Str* u = (U32Str*)o;
      if (!v_as_int64(vm, key, &idx)) return false;
      if (idx < 0) idx += u->len;
      if (idx < 0 || idx >= (int64_t)u->len) return false;
      *out = v_ptrv(pyl_u32str_char(vm, u->data[idx]));  // 0..127 走缓存
      return true;
    }
    case T_BYTES: case T_BYTEARRAY: {  // 字节索引（全吞：非整/越界 → false）
      uint32_t n = v_bl_len(obj);
      if (!v_as_int64(vm, key, &idx)) return false;
      if (idx < 0) idx += (int64_t)n;
      if (idx < 0 || idx >= (int64_t)n) return false;
      *out = pyl_int(vm, v_bl_data(obj)[idx]);
      return true;
    }
    case T_MEMVIEW: {
      MemView* m = (MemView*)o;
      if (mv_is_released(m) || m->ndim != 1) return false;
      if (!v_as_int64(vm, key, &idx)) return false;
      int64_t n = mv_shape(m)[0];
      if (idx < 0) idx += n;
      if (idx < 0 || idx >= n) return false;
      *out = mv_unpack_one(vm, mv_elem1(m, idx), m->fmt, m->itemsize);
      return true;
    }
    case T_RANGE: {
      Range* r = (Range*)o;
      if (!v_as_int64(vm, key, &idx)) return false;
      uint64_t cnt = range_count(r);
      __int128 pos = idx;
      if (pos < 0) pos += (__int128)cnt;
      if (pos < 0 || pos >= (__int128)cnt) return false;
      *out = pyl_int(vm, (int64_t)((__int128)r->start + pos * (__int128)r->step));
      return true;
    }
    case T_PLUGIN: {  // v5：插件 getitem 钩子；err=1 → 未命中（全吞语义）
      PluginObj* po = (PluginObj*)o;
      const pyl_obj_hooks* hk = po->hooks;
      if (!hk || !PYL_OBJ_HAS(hk, getitem) || !hk->getitem) return false;
      int err = 0;
      Value r = pyl_ext_hook_getitem(vm, po, key, &err);
      if (err) return false;
      *out = r;
      return true;
    }
    case T_INSTANCE: {
      Instance* in = (Instance*)o;
      Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_GETITEM));
      if (f == VAL_UNDEF) return false;
      static const ExcKind IDX[] = {EXC_KEY, EXC_INDEX};
      Value gargs[2] = {obj, key};
      return try_call_swallows(vm, f, gargs, 2, 2, IDX, out);
    }
    case T_TYPE: {  // 类下标（同 pyl_getitem 的 T_TYPE 分支；未定义 __class_getitem__ → 按缺失处理）
      Type* t = (Type*)o;
      Value f = type_find_attr(vm, t, pyl_str_c(vm, "__class_getitem__"));
      if (f == VAL_UNDEF) return false;
      static const ExcKind IDX[] = {EXC_KEY, EXC_INDEX};
      Value gargs[2] = {obj, key};
      if (v_is_ptr(f) && v_ptr(f)->tt == T_WRAPPER) {
        Wrapper* w = (Wrapper*)v_ptr(f);
        bool sm = w->kind == W_STATICMETHOD;
        return try_call_swallows(vm, w->a, gargs + (sm ? 1 : 0), sm ? 1 : 2, 2, IDX, out);
      }
      return try_call_swallows(vm, f, gargs, 2, 2, IDX, out);
    }
    default:
      return false;  // 不可下标（全吞语义：深链中的类型意外按缺失处理）
  }
}

// 函数的槽位属性：CPython 里是函数对象上的 getset 槽位（__name__/__qualname__/__doc__/ __module__/__code__），写入不进 __dict__——本 VM 存进 Function.slots
static bool func_slot_attr(VM& vm, Str* name) {
  return str_eq(name, pyl_rstr(vm, RID_NAME)) || str_eq(name, pyl_str_c(vm, "__qualname__")) ||
         str_eq(name, pyl_str_c(vm, "__doc__")) || str_eq(name, pyl_rstr(vm, RID_MODULE)) ||
         str_eq(name, pyl_str_c(vm, "__code__")) || str_eq(name, pyl_str_c(vm, "__annotate__")) ||
         str_eq(name, pyl_str_c(vm, "__annotations__")) || str_eq(name, pyl_str_c(vm, "__type_params__"));
}

// ---- 注解模型 ----
// 编译器给每条注解生成 thunk 并登记进所属作用域的 __annotate__(format)（见 _prelude.pyl 的 __ann_add__）

// 函数槽位表取值：无表 / 无此条目 → dflt
static Value func_slot_value(VM& vm, Handle<Function> hf, const char* name, Value dflt) {
  Root<Function> f(vm, hf.value());
  Value v = VAL_UNDEF;
  if (f->slots) dict_get_str(vm, ::pyl::root_arg(vm, f->slots), pyl_str_c(vm, name), &v);
  return v == VAL_UNDEF ? dflt : v;
}

// __annotate__(Format.VALUE) → 注解字典。
static Value call_annotate(VM& vm, Value ann) {
  if (!v_is_ptr(ann)) return v_ptrv(pyl_new_dict(vm));
  Value fmt = pyl_int(vm, 1);
  Value d = pyl_call(vm, ann, &fmt, 1);
  if (!(v_is_ptr(d) && v_ptr(d)->tt == T_DICT))
    pyl_error(vm, EXC_TYPE, "__annotate__ must return a dict, not %s", pyl_type_name(vm, d));
  return d;
}

// 函数的 __annotations__：槽位表里有（算过或被赋值）就返回它
static Value func_annotations(VM& vm, GCObject* o, Handle<Function> hf, bool create) {
  Root<Function> f(vm, hf.value());
  Root<Value> po(vm, v_ptrv(o));  // call_annotate 可重入（用户 __annotate__）→ f->slots 重取前须保活宿主
  Value d = func_slot_value(vm, ::pyl::root_arg(vm, f), "__annotations__", VAL_UNDEF);
  if (d != VAL_UNDEF || !create) return d;
  d = call_annotate(vm, func_slot_value(vm, ::pyl::root_arg(vm, f), "__annotate__", VAL_NONE));
  Root<Value> pd(RootLocalTag{}, vm, d);  // 跨建槽表/dict_set 的键 __eq__ 重入（审计-11 H9）
  
  if (!f->slots) {  // 槽位表先建后写：新字典到手即进已挂根的容器；首建边屏障（同 B2）
    f->slots = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject*)f.get(), v_ptrv(f->slots));
  }
  dict_set_str(vm, ::pyl::root_arg(vm, f->slots), pyl_str_c(vm, "__annotations__"), pd.get());
  return pd.get();
}

// 类的 __annotations__：类字典里有（算过或被赋值）就返回它
static Value type_annotations(VM& vm, Type* t) {
  Root<Value> pt(vm, v_ptrv(t));  // call_annotate 可重入 → t->dict 重取前须保活类对象
  Str* kann = pyl_str_c(vm, "__annotations__");
  Value d = VAL_UNDEF;
  if (t->dict) dict_get_str(vm, ::pyl::root_arg(vm, t->dict), kann, &d);
  if (d != VAL_UNDEF) return d;
  Value ann = VAL_NONE;
  if (t->dict) dict_get_str(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "__annotate__"), &ann);
  d = call_annotate(vm, ann);
  Root<Value> pd(RootLocalTag{}, vm, d);  // 跨建类字典/dict_set 的键 __eq__ 重入（审计-11 H9）
  t = (Type*)v_ptr(pt.get());
  if (!t->dict) {
    t->dict = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject*)t, v_ptrv(t->dict));
  }
  dict_set_str(vm, ::pyl::root_arg(vm, t->dict), kann, pd.get());
  vm.type_dict_epoch++;  // 类字典新增 __annotations__：令子类实例属性 IC 失效
  return pd.get();
}

// 模块的 __annotations__：模块全局表里有（算过或被赋值）就返回它
static Value module_annotations(VM& vm, Module* m) {
  Root<Value> pm(vm, v_ptrv(m));  // call_annotate 可重入 → m->globals 重取前须保活模块
  Str* kann = pyl_str_c(vm, "__annotations__");
  if (!m->globals) return v_ptrv(pyl_new_dict(vm));
  Value d = VAL_UNDEF;
  dict_get_str(vm, ::pyl::root_arg(vm, m->globals), kann, &d);
  if (d != VAL_UNDEF) return d;
  Value ann = VAL_NONE;
  dict_get_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__annotate__"), &ann);
  Root<Value> pann(RootLocalTag{}, vm, ann);  // pyl_setattr 可重入（用户 __setattr__/GC 搬迁；审计-11 H9）
  if (v_is_ptr(ann) && v_ptr(ann)->tt == T_FUNCTION)  // 所属对象 = 这个模块（随 ForwardRef 走）
    pyl_setattr(vm, ann, pyl_str_c(vm, "__ann_owner__"), v_ptrv(m));
  d = call_annotate(vm, pann.get());
  Root<Value> pd(RootLocalTag{}, vm, d);  // 跨 dict_set 的键 __eq__ 重入
  m = (Module*)v_ptr(pm.get());
  dict_set_str(vm, ::pyl::root_arg(vm, m->globals), kann, pd.get());
  return pd.get();
}

// 类对象上的 getset 属性（CPython：type 上的数据描述符，先于类字典）：__mro__/__bases__/ __base__/__dict__。
static bool type_getset_attr(VM& vm, Type* t, Str* name, Value* out) {
  if (!dunder_name(name, 7)) return false;  // 普通属性名：免掉下面几次名字比较
  if (str_eq(name, pyl_str_c(vm, "__annotate__"))) {  // 只看类自己的字典（不继承：子类得 None，CPython 同）
    Value av = VAL_NONE;
    if (t->dict) dict_get_str(vm, ::pyl::root_arg(vm, t->dict), name, &av);
    *out = av;
    return true;
  }
  if (str_eq(name, pyl_str_c(vm, "__annotations__"))) {  // PEP 649：惰性求值、缓存进类字典
    *out = type_annotations(vm, t);
    return true;
  }
  if (str_eq(name, pyl_str_c(vm, "__type_params__"))) {  // PEP 695：只看类自己的字典（不继承）；没有 → 空元组
    Value tv = VAL_UNDEF;
    if (t->dict) dict_get_str(vm, ::pyl::root_arg(vm, t->dict), name, &tv);
    if (tv == VAL_UNDEF) tv = v_ptrv(pyl_new_tuple(vm, nullptr, 0));
    *out = tv;
    return true;
  }
  if (str_eq(name, pyl_rstr(vm, RID_CLASS))) {  // 类的类型 = 它的元类
    *out = v_ptrv(t->meta ? t->meta : vm.prim_types[PK_TYPE]);
    return true;
  }
  if (str_eq(name, pyl_str_c(vm, "__flags__"))) {  // Py_TPFLAGS 位集（类型标志轮；CPython 逐位同值）
    *out = pyl_int(vm, (int64_t)t->tp_flags);
    return true;
  }
  if (str_eq(name, pyl_rstr(vm, RID_DICT))) {
    // 类 __dict__ 是只读视图（CPython mappingproxy）
    if (!t->dict) {
      t->dict = pyl_new_dict(vm);
      gc_barrier(vm, (GCObject*)t, v_ptrv(t->dict));
    }
    *out = v_ptrv(pyl_new_mappingproxy(vm, t->dict));
    return true;
  }
  bool is_mro = str_eq(name, pyl_str_c(vm, "__mro__"));
  bool is_bases = str_eq(name, pyl_str_c(vm, "__bases__"));
  bool is_base = str_eq(name, pyl_str_c(vm, "__base__"));
  if (!is_mro && !is_bases && !is_base) return false;
  std::vector<Value> vs;
  if (is_mro) {
    for (uint32_t i = 0; i < t->nmro; i++) vs.push_back(v_ptrv(t->mro[i]));
  } else if (t->bases && t->nbases) {
    for (uint32_t i = 0; i < t->nbases; i++) vs.push_back(v_ptrv(t->bases[i]));
  } else {
    uint32_t end = t->nmro;
    if (t->nmro > 2 && t->mro[t->nmro - 1] == vm.object_type) end--;  // 尾部的 object 不算直接基类
    for (uint32_t i = 1; i < end; i++) vs.push_back(v_ptrv(t->mro[i]));
  }
  if (is_base) { *out = vs.empty() ? VAL_NONE : vs[0]; return true; }
  *out = v_ptrv(pyl_new_tuple(vm, vs.data(), (uint32_t)vs.size()));
  return true;
}

// 静态（内建）类型：CPython 里不是堆类型——repr 只印类名、__module__ 恒 'builtins'
static bool type_is_static(VM& vm, Type* t) {
  return t->prim_kind != 0xFF || t == vm.object_type;
}

// 类对象上由 getset 承载的名字（CPython 里是 type 上的数据描述符）：写的拒绝规则，文案同 CPython 3.15。
static bool type_slot_write(VM& vm, Value obj, Str* name, Value v) {
  if (!dunder_name(name, 7)) return false;
  Type* t = (Type*)v_ptr(obj);
  const char* tname = t->name ? t->name->data : "?";
  if (str_eq(name, pyl_rstr(vm, RID_DICT)) || str_eq(name, pyl_str_c(vm, "__mro__")))
    pyl_error(vm, EXC_ATTRIBUTE, "attribute '%s' of 'type' objects is not writable", name->data);
  if (str_eq(name, pyl_str_c(vm, "__base__"))) pyl_error(vm, EXC_ATTRIBUTE, "readonly attribute");
  if (str_eq(name, pyl_str_c(vm, "__bases__"))) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TUPLE))
      pyl_error(vm, EXC_TYPE, "can only assign tuple to %s.__bases__, not %s", tname, pyl_type_name(vm, v));
    Tuple* nt = (Tuple*)v_ptr(v);
    if (nt->len == 0)
      pyl_error(vm, EXC_TYPE, "can only assign non-empty tuple to %s.__bases__, not ()", tname);
    uint32_t nb;
    if (t->bases && t->nbases) {
      nb = t->nbases;
    } else {
      nb = t->nmro;
      if (t->nmro > 2 && t->mro[t->nmro - 1] == vm.object_type) nb--;  // 尾部的 object 不算直接基类
      nb -= 1;  // mro[0] 是自身
    }
    bool same = nt->len == nb;
    for (uint32_t i = 0; same && i < nb; i++) {
      Type* b = (t->bases && t->nbases) ? t->bases[i] : t->mro[1 + i];
      if (!(v_is_ptr(nt->items[i]) && v_ptr(nt->items[i])->tt == T_TYPE &&
            (Type*)v_ptr(nt->items[i]) == b))
        same = false;
    }
    if (same) return true;
    pyl_error(vm, EXC_TYPE, "assignment to %s.__bases__ is not supported", tname);
  }
  if (str_eq(name, pyl_rstr(vm, RID_CLASS))) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TYPE))
      pyl_error(vm, EXC_TYPE, "__class__ must be set to a class, not '%s' object", pyl_type_name(vm, v));
    pyl_error(vm, EXC_TYPE, "__class__ assignment to a class object is not supported");
  }
  return false;
}

// type.__delattr__(cls, name) 的默认实现：类字典里有就删，没有报 AttributeError。
void type_delattr_default(VM& vm, Value obj, Str* name) {
  vm.type_dict_epoch++;
  Type* t = (Type*)v_ptr(obj);
  // IMMUTABLETYPE（类型标志轮）：静态内建类型不可删属性。CPython 文案恒用 "cannot set"
  if ((t->tp_flags & TFC_IMMUTABLETYPE) && !(t->tp_flags & TFC_HEAPTYPE))
    pyl_error(vm, EXC_TYPE, "cannot set '%s' attribute of immutable type '%s'",
              name->data, t->name ? t->name->data : "?");
  if (dunder_name(name, 7)) {
    if (str_eq(name, pyl_rstr(vm, RID_DICT)) || str_eq(name, pyl_str_c(vm, "__mro__")))
      pyl_error(vm, EXC_ATTRIBUTE, "attribute '%s' of 'type' objects is not writable", name->data);
    if (str_eq(name, pyl_str_c(vm, "__base__"))) pyl_error(vm, EXC_ATTRIBUTE, "readonly attribute");
    if (str_eq(name, pyl_rstr(vm, RID_CLASS))) pyl_error(vm, EXC_TYPE, "can't delete __class__ attribute");
    if (str_eq(name, pyl_str_c(vm, "__annotations__"))) {  // PEP 649：删缓存，同时摘掉 __annotate__
      // （此后得空字典）。还没缓存过 → 没东西可删（CPython 同：AttributeError: __annotations__）
      if (!(t->dict && dict_del_str(vm, ::pyl::root_arg(vm, t->dict), name)))
        pyl_error(vm, EXC_ATTRIBUTE, "__annotations__");
      dict_del_str(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "__annotate__"));
      return;
    }
    static const char* const NODEL[] = {"__name__", "__qualname__", "__bases__", "__module__",
                                        "__doc__", "__type_params__"};
    for (const char* dn : NODEL)
      if (str_eq(name, pyl_str_c(vm, dn)))
        pyl_error(vm, EXC_TYPE, "cannot delete '%s' attribute of type '%s'", name->data,
                  t->name ? t->name->data : "?");
  }
  if (t->dict && dict_del_str(vm, ::pyl::root_arg(vm, t->dict), name)) return;
  pyl_error(vm, EXC_ATTRIBUTE, "type object '%s' has no attribute '%s'",
            t->name ? t->name->data : "?", name->data);
}

// type.__setattr__(cls, name, value) 的默认实现：直写类字典。
void type_setattr_default(VM& vm, Value obj, Str* name, Value v) {
  vm.type_dict_epoch++;
  Type* t = (Type*)v_ptr(obj);
  Root<Value> pname(vm, v_ptrv(name));  // type_slot_write 可跑描述符/property setter；名字跨调用
  // IMMUTABLETYPE（类型标志轮）
  if ((t->tp_flags & TFC_IMMUTABLETYPE) && !(t->tp_flags & TFC_HEAPTYPE))
    pyl_error(vm, EXC_TYPE, "cannot set '%s' attribute of immutable type '%s'",
              name->data, t->name ? t->name->data : "?");
  bool is_name = str_eq(name, pyl_rstr(vm, RID_NAME));
  bool is_qual = !is_name && str_eq(name, pyl_str_c(vm, "__qualname__"));
  if (is_name || is_qual) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
      pyl_error(vm, EXC_TYPE, "can only assign string to %s.%s, not '%s'",
                t->name ? t->name->data : "?", is_name ? "__name__" : "__qualname__",
                pyl_type_name(vm, v));
    Str* s = (Str*)v_ptr(v);
    if (is_name) t->name = s; else t->qualname = s;
    gc_barrier(vm, (GCObject*)t, v);  // 老年代类挂幼年串：无屏障则下次小回收收走、槽位悬空
    return;
  }
  if (str_eq(name, pyl_str_c(vm, "__annotations__"))) {  // 赋值即缓存；__annotate__ 置 None（CPython 同）
    if (!t->dict) {
      t->dict = pyl_new_dict(vm);
      gc_barrier(vm, (GCObject*)t, v_ptrv(t->dict));
    }
    dict_set_str(vm, ::pyl::root_arg(vm, t->dict), name, v);
    dict_set_str(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "__annotate__"), VAL_NONE);
    return;
  }
  if (type_slot_write(vm, obj, name, v)) return;
  // 后挂数据描述符不再强制升级 TF_MODEL_LIKE：mro_stamp/type_dict_epoch 使旧 shape IC 失效，
  // 读写仍先走数据描述符（与建类判定同理）；实例访问 __dict__ 时才物化升级。
  if (!t->dict) {
    t->dict = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject*)t, v_ptrv(t->dict));
  }
  dict_set_str(vm, ::pyl::root_arg(vm, t->dict), name, v);
  // 运行期新增/替换 __del__：既存实例可能未带 OBJ_FINALIZABLE，补登记老年代候选。
  if (vm.gc.heap && name->len == 7 && memcmp(name->data, "__del__", 7) == 0)
    vm.gc.heap->scan_old_finalizable_candidates();
}

// type.__getattribute__ 的默认实现
Value type_getattr_default(VM& vm, Value obj, Str* name) {
      Type* t = (Type*)v_ptr(obj);
      if (name == pyl_rstr(vm, RID_NAME) || str_eq(name, pyl_rstr(vm, RID_NAME))) {
        if (t->name) return v_ptrv(t->name);
      }
      {  // __mro__/__bases__/__base__/__dict__：type 上的 getset（先于类字典）
        Value sv;
        if (type_getset_attr(vm, t, name, &sv)) return sv;
      }
      {  // 元类数据描述符优先于类自身字典（CPython type_getattro）
        Value mv, mex;
        int mrc = meta_data_descr_get(vm, t, obj, name, &mv, &mex);
        if (mrc > 0) return mv;
        if (mrc < 0) pyl_throw(vm, mex);
      }
      Value cv = type_find_attr(vm, t, name);
      if (cv != VAL_UNDEF) {
        Root<Value> lpcv(RootLocalTag{}, vm, cv);  // 描述符 __get__ 可重入搬迁
        // 通用脚本描述符（ORM 兼容轮）：C.x 以 (None, C) 调 __get__（CPython type_getattro 类字典分支）
        Value gv;
        if (descr_class_get(vm, lpcv.get(), VAL_NONE, obj, &gv)) return gv;
        return lpcv.get();  // 非描述符：类字典值原样
      }
      // 合成槽位：__qualname__（CPython 3.13+ 类对象槽位，不在类字典；类字典里若有同名条目上面已返回——赋值 C.__qualname__ = ... 现落在类字典，读取仍动态生效）；内建类型的 __module__ 恒 'builtins'
      if (str_eq(name, pyl_str_c(vm, "__qualname__")))
        return t->qualname ? v_ptrv(t->qualname) : (t->name ? v_ptrv(t->name) : VAL_NONE);
      if (str_eq(name, pyl_rstr(vm, RID_MODULE)) && type_is_static(vm, t))
        return v_ptrv(pyl_str_c(vm, "builtins"));
      // __doc__ 也是 type 上的 getset
      if (str_eq(name, pyl_str_c(vm, "__doc__"))) return VAL_NONE;
      // 类自身 MRO 未命中：回落到元类的 MRO（CPython 同型——类是元类的实例，元类属性经类可见；类自己的属性优先）。
      if (t->meta && t->meta != t) {
        Value mv = type_find_attr(vm, t->meta, name);
        if (mv != VAL_UNDEF) {
          Root<Value> lpmv(RootLocalTag{}, vm, mv);
          // 通用脚本描述符：元类属性以 (C, meta) 调 __get__（CPython type_getattro 元类分支）
          Value gv;
          if (descr_class_get(vm, lpmv.get(), obj, v_ptrv(t->meta), &gv)) return gv;
          mv = lpmv.get();
          if (v_is_ptr(mv) && (v_ptr(mv)->tt == T_FUNCTION || v_ptr(mv)->tt == T_NATIVE))
            return bind_method(vm, obj, mv);
          return mv;
        }
      }
  pyl_error(vm, EXC_ATTRIBUTE, "type object '%s' has no attribute '%s'",
            t->name ? t->name->data : "?", name->data);
}

// type_getattr_default 的回调形态
struct TypeDefaultArgs { Value cls; Str* name; Value out; };
static void type_getattr_default_cb(VM& vm, void* ud) {
  TypeDefaultArgs* a = (TypeDefaultArgs*)ud;
  a->out = type_getattr_default(vm, a->cls, a->name);
}
// pyl_pcall_native 的回调不直接返回值：成功结果在 ud->out，这里把它搬到调用的出口
static Value type_getattr_default_protected(VM& vm, Value cls, Str* name, int* rc) {
  TypeDefaultArgs da{cls, name, VAL_UNDEF};
  Value out = VAL_UNDEF;
  *rc = pyl_pcall_native(vm, type_getattr_default_cb, &da, &out);
  return *rc == 0 ? da.out : out;   // 成功取 da.out；失败 out 是异常对象
}

// 代码对象构造（函数 __code__ 与监控事件共用）：code 类来自 prelude 的 __code_type__，
// payload 指向 Proto（GC 已遍历 Instance payload）——监控 set_local_events 据此反解。
Value pyl_code_from_proto(VM& vm, Proto* p) {
  if (!p) return VAL_NONE;
  Value cv;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__code_type__"), &cv)) return VAL_NONE;
  RootScope scope(vm);  // 以下临时 tuple 全部挂根，防 pyl_call 期间被回收
  Root<Value> pp(vm, v_ptrv(p));
  // co_varnames：形参 → 仅关键字 → *args → **kwargs → 其余局部（CPython 顺序）
  std::vector<Value> names;
  std::vector<Value> runs;
  if (p->varnames && p->nvarnames) {
    uint32_t i = 0;
    for (; i < p->nparam_names && i < p->nvarnames; i++) names.push_back(v_ptrv(p->varnames[i]));
    uint32_t va = p->nparam_names;
    uint32_t kw = va + (p->is_vararg ? 1 : 0);
    uint32_t ko = kw + (p->has_kwargs ? 1 : 0);
    for (uint32_t j = 0; j < p->nkwonly && ko + j < p->nvarnames; j++)
      names.push_back(v_ptrv(p->varnames[ko + j]));
    if (p->is_vararg && va < p->nvarnames) names.push_back(v_ptrv(p->varnames[va]));
    if (p->has_kwargs && kw < p->nvarnames) names.push_back(v_ptrv(p->varnames[kw]));
    uint32_t rest = ko + p->nkwonly;
    for (; rest < p->nvarnames; rest++) names.push_back(v_ptrv(p->varnames[rest]));
  } else {
    for (uint32_t i = 0; i < p->nparam_names; i++) names.push_back(v_ptrv(p->param_names[i]));
    for (uint32_t i = 0; i < p->nkwonly; i++) names.push_back(v_ptrv(p->kwonly_names[i]));
    if (p->is_vararg) names.push_back(v_ptrv(pyl_str_c(vm, "args")));
    if (p->has_kwargs) names.push_back(v_ptrv(pyl_str_c(vm, "kwargs")));
  }
  Value vtuple = v_ptrv(pyl_new_tuple(vm, names.data(), (uint32_t)names.size()));
  scope.pin(vtuple);
  // co_lines()：按行号变化压缩成 (start, end, line) 三元组序列
  if (p->lines) {
    for (uint32_t i = 0; i < p->ncode;) {
      uint32_t ln = p->lines[i], j = i + 1;
      while (j < p->ncode && p->lines[j] == ln) j++;
      Value t3[3] = {pyl_int(vm, (int64_t)i), pyl_int(vm, (int64_t)j), pyl_int(vm, (int64_t)ln)};
      Value tv = v_ptrv(pyl_new_tuple(vm, t3, 3));
      scope.pin(tv);
      runs.push_back(tv);
      i = j;
    }
  }
  Value ltuple = v_ptrv(pyl_new_tuple(vm, runs.data(), (uint32_t)runs.size()));
  scope.pin(ltuple);
  Value cargs[11];
  cargs[0] = p->name ? v_ptrv(p->name) : VAL_NONE;
  cargs[1] = p->qualname ? v_ptrv(p->qualname) : cargs[0];
  cargs[2] = p->source ? v_ptrv(p->source) : VAL_NONE;  // Proto.source 存的是文件名（回溯同源）
  cargs[3] = pyl_int(vm, (int64_t)p->first_line);
  cargs[4] = pyl_int(vm, (int64_t)p->numparams);
  cargs[5] = vtuple;
  cargs[6] = pyl_int(vm, (int64_t)p->nposonly);
  cargs[7] = pyl_int(vm, (int64_t)p->nkwonly);
  uint32_t co_flags = 0;
  if (p->is_vararg) co_flags |= 0x04;   // CO_VARARGS
  if (p->has_kwargs) co_flags |= 0x08;  // CO_VARKEYWORDS
  if (p->flags & PF_GENERATOR) co_flags |= 0x20;  // CO_GENERATOR
  if (p->flags & PF_ASYNC) {
    if (p->flags & PF_ASYNCGEN) co_flags |= 0x200;  // CO_ASYNC_GENERATOR
    else co_flags |= 0x080;                         // CO_COROUTINE
  }
  cargs[8] = pyl_int(vm, (int64_t)co_flags);
  cargs[9] = pyl_int(vm, (int64_t)names.size());
  cargs[10] = ltuple;
  Value code = pyl_call(vm, cv, cargs, 11);
  if (v_is_ptr(code) && v_ptr(code)->tt == T_INSTANCE) {
    inst_set_payload(vm, (Instance*)v_ptr(code), v_ptrv(p));  // 扩展块惰性建 + 写屏障
  }
  return code;
}

// pyl_getattr 的实现体：use_getattr=false 时不回落 __getattr__（object.__getattribute__ 默认语义，
// CPython PyObject_GenericGetAttr 同型；描述符/property 的 AttributeError 原样上抛）。
static Value pyl_getattr_impl(VM& vm, Value obj, Str* name, bool use_getattr, bool use_getattribute) {
  PYL_APICHECK_VALUE(vm, obj, "pyl_getattr.obj");
  Root<Value> pname(vm, v_ptrv(name));  // 慢路径跨回调未挂根 name 可被 Major/Minor GC 回收或搬迁（L3/W6b）
  auto NAME = [&]() -> Str* { return (Str*)v_ptr(pname.get()); };
  // super 代理
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_SUPER)
    return super_getattr(vm, ::pyl::root_arg(vm, (Super*)v_ptr(obj)), name);
  if (v_is_ptr(obj)) {
    GCObject* o = v_ptr(obj);
    if (o->tt == T_INSTANCE) {
      Instance* in = (Instance*)o;
      Root<Value> po(vm, obj);  // 实例可搬：每次回调后从根槽重取
      auto IN = [&]() -> Instance* { return (Instance*)v_ptr(po.get()); };
      // 实例级 __getattribute__（CPython slot_tp_getattro）：先于 __class__/__dict__ 与默认状态机；
      // object.__getattribute__ 显式调用走 use_getattribute=false，不会再次进入钩子。
      if (use_getattribute && pyl_type_has_custom_getattribute(vm, in->type)) {
        Type* owner = nullptr;
        Value hook = type_find_attr_owner(vm, in->type, pyl_str_c(vm, "__getattribute__"), &owner);
        if (hook != VAL_UNDEF && owner && owner != vm.object_type) {
          Value r;
          Value hargs[2] = {po.get(), pname.get()};
          if (pyl_pcall(vm, hook, hargs, 2, &r) == 0) return r;
          name = NAME();
          if (!exc_is(vm, r, EXC_ATTRIBUTE)) pyl_throw(vm, r);
          // 钩子抛 AttributeError：有 __getattr__ 则回落（与默认查找同律）
          if (use_getattr) {
            Value ga = type_find_attr(vm, IN()->type, pyl_rstr(vm, RID_GETATTR));
            if (ga != VAL_UNDEF) {
              Value gargs[2] = {po.get(), pname.get()};
              return pyl_call(vm, ga, gargs, 2);
            }
          }
          pyl_throw(vm, r);
        }
      }
      in = IN();  // 钩子判定/调用可搬迁
      name = NAME();
      // __class__：类型上的 getset 描述符（CPython 里优先于实例字典）——实例的类型。
      if (dunder_name(name, 9) && str_eq(name, pyl_rstr(vm, RID_CLASS))) return v_ptrv(in->type);
      // __dict__：实例属性字典（CPython 同：恒直返 attrs 字典，不经 __getattr__——typing 的_BaseGenericAlias.__getattr__ 用 `'__origin__' in self.__dict__`，落到 __getattr__ 即无限递归）
      if (dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) {
        pyl_materialize_lazy_traceback(vm, po.get());
        pyl_inst_materialize(vm, po.get());  // shape 快速模式 → 字典模式（幂等）
        return v_ptrv(IN()->attrs);
      }
      {  // getset 字段（p.fget / cm.__func__ 等）：原生载荷直读，先于实例字典
        Value fv;
        if (descr_field_get(vm, po.get(), name, &fv)) return fv;
        in = IN();
        name = NAME();
      }
      Value out;
      Value cv = type_find_attr(vm, in->type, name);
      bool class_attr_lost = false;
      if (cv != VAL_UNDEF) {
        Root<Value> lpcv(RootLocalTag{}, vm, cv);  // inst_attr_get 可重入搬迁：类属性值/描述符随根槽更新
        // 通用脚本描述符（ORM 兼容轮）：数据描述符先于实例字典、非数据描述符在后；
        // __get__ 抛 AttributeError 视同未命中回落 __getattr__（同 property 分支）。
        Value gv;
        if (descr_instance_get(vm, po.get(), name, cv, &gv, false, use_getattr) > 0) return gv;
        cv = lpcv.get();
        name = NAME();
        // 实例 attrs 先于类方法 bind
        if (inst_attr_get(vm, ::pyl::root_arg(vm, IN()), name, &out)) return out;
        name = NAME();
        Value cv2 = type_find_attr(vm, IN()->type, name);
        if (cv2 != VAL_UNDEF) {
          if (v_is_ptr(cv2) && (v_ptr(cv2)->tt == T_FUNCTION || v_ptr(cv2)->tt == T_NATIVE))
            return bind_method(vm, po.get(), cv2);
          return cv2;
        }
        // 重入删除类属性（__eq__/__hash__ 中 del C.x）：不得把 VAL_UNDEF 当属性值返回，
        // 按未命中继续回落 __getattr__ / AttributeError（H17）。
        class_attr_lost = true;
      }
      if (!class_attr_lost && inst_attr_get(vm, ::pyl::root_arg(vm, IN()), name, &out)) return out;
      name = NAME();
      if (use_getattr) {
        Value ga = type_find_attr(vm, IN()->type, pyl_rstr(vm, RID_GETATTR));
        if (ga != VAL_UNDEF) {
          Value gargs[2] = {po.get(), pname.get()};  // 未绑定函数：显式传 self
          return pyl_call(vm, ga, gargs, 2);
        }
      }
#ifdef PYL_VM_TRACE
      in = IN();
      {
        char tb[160];
        int tn = snprintf(tb, sizeof(tb),
                          "[attr] miss: gc#%u inst=%p type=%p(%s) dict=%p elive=%u name=%s\n",
                          vm.gc.heap ? vm.gc.heap->stats().minor_count : 0u, (void*)in, (void*)in->type,
                          in->type && in->type->name ? in->type->name->data : "?",
                          (void*)in->type->dict,
                          in->type->dict ? in->type->dict->elive : 0u, name->data);
        if (tn > 0) _write(2, tb, (unsigned)tn);
      }
#endif
      pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'",
                pyl_type_name(vm, po.get()), name->data);
    }
    if (o->tt == T_FUNCTION) {
      // 同 pyl_trygetattr：函数 __dict__ 可成 generic，查找键 __eq__ 可重入搬迁。
      Root<Value> pfn(vm, obj);
      Function* f = (Function*)v_ptr(pfn.get());
      Value fav;
      if (f->slots && dict_get_str(vm, ::pyl::root_arg(vm, f->slots), name, &fav)) return fav;
      f = (Function*)v_ptr(pfn.get());  // 查找可重入（generic 字典键 __eq__/__hash__）→ 重取
      // 合成属性全是 dunder 名：非 dunder 名直接落到 attrs → 方法表，不做名字比较
      if (dunder_name(name, 7) &&
          (str_eq(name, pyl_str_c(vm, "__globals__")) || str_eq(name, pyl_rstr(vm, RID_MODULE)))) {
        Value ev = f->nupvals > 0 && f->upvals[0] ? *f->upvals[0]->slot : VAL_NONE;
        if (str_eq(name, pyl_str_c(vm, "__globals__"))) return v_is_ptr(ev) ? ev : VAL_NONE;
        if (v_is_ptr(ev) && v_ptr(ev)->tt == T_DICT) {
          Value mn;
          if (dict_get_str(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(ev)), pyl_rstr(vm, RID_NAME), &mn)) return mn;
        }
        return VAL_NONE;
      }
      if (dunder_name(name, 7) && str_eq(name, pyl_str_c(vm, "__code__"))) {
        Root<Value> pf(vm, v_ptrv(f));  // 构造 code 对象的 pyl_call 可重入 → f->slots 重取前须保活
        Root<Value> pname(vm, v_ptrv(name));  // code 构造可跑 prelude 脚本/GC：名字跨调用
        Value code = pyl_code_from_proto(vm, f->p);
        if (!v_is_ptr(code))
          pyl_error(vm, EXC_ATTRIBUTE, "'function' object has no attribute '__code__'");
        f = (Function*)v_ptr(pf.get());
        if (!f->slots) {
          f->slots = pyl_new_dict(vm);
          gc_barrier(vm, (GCObject*)f, v_ptrv(f->slots));  // 首建边屏障（同实例 attrs 的 B2）
        }
        dict_set_str(vm, ::pyl::root_arg(vm, f->slots), (Str*)v_ptr(pname.get()), code);
        return code;
      }
      if (f->attrs && dict_get_str(vm, ::pyl::root_arg(vm, f->attrs), name, &fav)) return fav;
      f = (Function*)v_ptr(pfn.get());  // attrs 查找可重入（generic 键哈希）→ 重取
      if (dunder_name(name, 7)) {
      if (str_eq(name, pyl_rstr(vm, RID_DICT))) {
        if (!f->attrs) {
          f->attrs = pyl_new_dict(vm);
          gc_barrier(vm, (GCObject*)f, v_ptrv(f->attrs));  // 首建边屏障（同实例 attrs 的 B2）
        }
        return v_ptrv(f->attrs);
      }
      if (f->p->name && str_eq(name, pyl_rstr(vm, RID_NAME)))
        return v_ptrv(f->p->name);
      if (str_eq(name, pyl_str_c(vm, "__doc__")))
        return f->p->doc ? v_ptrv(f->p->doc) : VAL_NONE;  // 无文档串=None（CPython 同）
      if (str_eq(name, pyl_str_c(vm, "__qualname__")))
        return f->p->qualname ? v_ptrv(f->p->qualname)
                              : (f->p->name ? v_ptrv(f->p->name) : VAL_NONE);
      if (str_eq(name, pyl_str_c(vm, "__annotate__")))  // 槽位表里的值（没挂 → None，CPython 同）
        return func_slot_value(vm, ::pyl::root_arg(vm, f), "__annotate__", VAL_NONE);
      if (str_eq(name, pyl_str_c(vm, "__type_params__")))  // PEP 695：带类型参数的 def 才有；其余空元组
        return func_slot_value(vm, ::pyl::root_arg(vm, f), "__type_params__", v_ptrv(pyl_new_tuple(vm, nullptr, 0)));
      if (str_eq(name, pyl_str_c(vm, "__annotations__"))) {
        f = (Function*)v_ptr(pfn.get());  // 前面的 slot/str 查找亦可能重入
        return func_annotations(vm, (GCObject*)f, ::pyl::root_arg(vm, f), true);
      }
      if (str_eq(name, pyl_str_c(vm, "__defaults__"))) {  // Phase C：位置形参默认值
        if (!f->defaults || f->defaults->size == 0) return VAL_NONE;
        return v_ptrv(pyl_new_tuple(vm, f->defaults->items, f->defaults->size));
      }
      if (str_eq(name, pyl_str_c(vm, "__kwdefaults__"))) {  // Phase C：仅关键字默认值
        if (!f->kw_defaults || f->p->nkwonly == 0) return VAL_NONE;
        // 布局与 bind_args 同：items[0]=位掩码(int 或 bytes 位图)，其后仅存"有默认值"的 kwonly 值
        if (f->kw_defaults->size == 0) return VAL_NONE;
        Value mask_val = f->kw_defaults->items[0];
        auto has_kwdef = [&](uint32_t j) -> bool {
          int64_t m = 0;
          if (v_as_int64(vm, mask_val, &m))
            return j < 32 && ((((uint32_t)m) >> j) & 1u) != 0;
          if (v_is_ptr(mask_val) && v_ptr(mask_val)->tt == T_BYTES) {
            Bytes* b = (Bytes*)v_ptr(mask_val);
            return (j >> 3) < b->len && ((((uint8_t)b->data[j >> 3]) >> (j & 7)) & 1u) != 0;
          }
          return false;
        };
        Dict* kd = pyl_new_dict(vm);
        uint32_t dpos = 1;
        bool any = false;
        for (uint32_t j = 0; j < f->p->nkwonly; j++) {
          if (!has_kwdef(j)) continue;
          Value dv = dpos < f->kw_defaults->size ? f->kw_defaults->items[dpos] : VAL_NONE;
          dpos++;
          // 默认值为 None 也必须出现在 __kwdefaults__（掩码位才是"是否有默认"的唯一判据）
          dict_set_str(vm, ::pyl::root_arg(vm, kd), f->p->kwonly_names[j], dv);
          any = true;
        }
        return any ? v_ptrv(kd) : VAL_NONE;
      }
      }
      // 未命中继续落方法表/prim_kind：同步根槽真相，避免后续使用已搬迁的旧 obj/o。
      o = v_ptr(obj = pfn.get());  // pinlocal: 赋值同步根槽（非重入后读取旧 obj）
    }
    if (o->tt == T_FILE) {
      File* f = (File*)o;
      if (str_eq(name, pyl_str_c(vm, "closed")))
        return f->closed ? VAL_TRUE : VAL_FALSE;
      if (str_eq(name, pyl_str_c(vm, "name")))
        return f->name ? v_ptrv(f->name) : VAL_NONE;
      if (str_eq(name, pyl_str_c(vm, "mode")))
        return f->mode_s ? v_ptrv(f->mode_s) : VAL_NONE;
      if (str_eq(name, pyl_str_c(vm, "encoding")))  // 文本恒 UTF-8（语言不变量）；binary None
        return (!f->binary && !f->enc) ? v_ptrv(pyl_str_c(vm, "utf-8"))
               : f->enc ? v_ptrv(f->enc) : VAL_NONE;
      if (str_eq(name, pyl_str_c(vm, "errors")))
        return f->errs ? v_ptrv(f->errs)
               : (f->binary ? VAL_NONE : v_ptrv(pyl_str_c(vm, "strict")));
    }
    if (o->tt == T_RANGE) {
      Range* r = (Range*)o;
      if (str_eq(name, pyl_str_c(vm, "start"))) return pyl_int(vm, r->start);
      if (str_eq(name, pyl_str_c(vm, "stop"))) return pyl_int(vm, r->stop);
      if (str_eq(name, pyl_str_c(vm, "step"))) return pyl_int(vm, r->step);
      pyl_error(vm, EXC_ATTRIBUTE, "'range' object has no attribute '%s'", name->data);
    }
    if (o->tt == T_LRU) {
      if (str_eq(name, pyl_str_c(vm, "__wrapped__"))) return ((LruCache*)o)->fn;
    }
    if (o->tt == T_ARRAY) {
      Array* a = (Array*)o;
      if (str_eq(name, pyl_str_c(vm, "typecode"))) {
        char c = arr_typecode_char(a);
        return v_ptrv(pyl_str_new(vm, &c, 1, true));
      }
      if (str_eq(name, pyl_str_c(vm, "itemsize"))) return pyl_int(vm, arr_itemsize(a));
    }
    if (o->tt == T_TYPE) {
      // 元类覆盖了 __getattribute__：以它为准（CPython：C.x 调 type(C).__getattribute__(C, x)）。
      // object.__getattribute__(C, x) 是默认查找语义（use_getattribute=false），必须绕过元类钩子；
      // 否则元类钩子内调 object.__getattribute__ 会再次进入钩子形成无限递归（F-06）。
      Type* t = (Type*)o;
      Type* mt = t->meta ? t->meta : vm.prim_types[PK_TYPE];
      if (use_getattribute && mt != vm.prim_types[PK_TYPE]) {
        Value gf = type_find_attr(vm, mt, pyl_str_c(vm, "__getattribute__"));
        if (v_is_ptr(gf) && v_ptr(gf)->tt == T_FUNCTION) {
          Value gargs[2] = {obj, pname.get()};
          Value r;
          if (pyl_pcall(vm, gf, gargs, 2, &r) == 0) return r;
          name = NAME();
          if (!exc_is(vm, r, EXC_ATTRIBUTE)) pyl_throw(vm, r);
          // 元类 __getattribute__ 抛 AttributeError：回落元类 __getattr__（CPython slot_tp_getattro_hook）
          Value hf = use_getattr ? type_find_attr(vm, mt, pyl_rstr(vm, RID_GETATTR)) : VAL_UNDEF;
          if (v_is_ptr(hf) && (v_ptr(hf)->tt == T_FUNCTION || v_ptr(hf)->tt == T_NATIVE)) {
            Value hargs[2] = {obj, pname.get()};
            return pyl_call(vm, hf, hargs, 2);
          }
          pyl_throw(vm, r);
        }
        // 元类覆盖了 __getattr__：默认查找未命中（AttributeError）时才调它——同实例的 __getattr__。
        // object.__getattribute__ 默认语义不回落 __getattr__。
        Value hf = use_getattr ? type_find_attr(vm, mt, pyl_rstr(vm, RID_GETATTR)) : VAL_UNDEF;
        if (v_is_ptr(hf) && v_ptr(hf)->tt == T_FUNCTION) {
          // T_FUNCTION 已可搬：默认查找（可跑描述符 __get__）之后从根槽重取
          RootScope scope(vm);
          RootScope::Slot pin_hf = scope.slot(hf);
          int rc;
          Value dv = type_getattr_default_protected(vm, obj, name, &rc);
          name = NAME();
          if (rc == 0) return dv;
          if (!exc_is(vm, dv, EXC_ATTRIBUTE)) pyl_throw(vm, dv);
          Value hargs[2] = {obj, pname.get()};
          return pyl_call(vm, scope.get(pin_hf), hargs, 2);
        }
      }
      return type_getattr_default(vm, obj, name);  // 默认实现（未命中抛 AttributeError）
    }
    if (o->tt == T_MODULE) {
      Module* m = (Module*)o;
      if (dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT)))  // 模块命名空间（CPython 同）
        return v_ptrv(m->globals);
      if (dunder_name(name, 7) && str_eq(name, pyl_str_c(vm, "__annotations__")))  // PEP 649：惰性
        return module_annotations(vm, m);
      Value out;
      if (m->globals && dict_get_str(vm, ::pyl::root_arg(vm, m->globals), name, &out)) return out;
      // PEP 562 模块级 __getattr__：未命中时以 (name,) 调用（CPython module_getattro 同型；
      // object.__getattribute__ 默认语义不回落）
      Value mg = VAL_UNDEF;
      if (use_getattr && m->globals) dict_get_str(vm, ::pyl::root_arg(vm, m->globals), pyl_rstr(vm, RID_GETATTR), &mg);
      if (mg != VAL_UNDEF) {
        Value gargs[1] = {v_ptrv(name)};
        return pyl_call(vm, mg, gargs, 1);
      }
      pyl_error(vm, EXC_ATTRIBUTE, "module '%s' has no attribute '%s'",
                m->name ? m->name->data : "?", name->data);
    }
    if (o->tt == T_DICTVIEW) {
      if (str_eq(name, pyl_str_c(vm, "mapping")))  // 是源字典的只读视图，不是字典本身（CPython 同）
        return v_ptrv(pyl_new_mappingproxy(vm, ((DictView*)o)->d));
    }
    if (o->tt == T_MEMVIEW) {  // 数据 getset（本次轮；未命中落方法表——tobytes 等）
      Value gv;
      if (mv_getset(vm, (MemView*)o, name, &gv)) return gv;
    }
    if (o->tt == T_SHARED) {
      Value gv;
      if (pyl_thread_shared_getattr(vm, (SharedObj*)o, name, &gv)) return gv;
    }
    if (o->tt == T_PLUGIN) {
      PluginObj* po = (PluginObj*)o;
      const pyl_obj_hooks* hk = po->hooks;
      Root<Value> pname(vm, v_ptrv(name));  // getattr 钩子可经 api 分配/GC；名字跨钩子
      const char* tn = hk && hk->type_name ? hk->type_name
                        : (po->type && po->type->name ? po->type->name->data : "plugin");
      // __class__ / __dict__（v5；__dict__ 仅 ALLOW_ATTRS 时可用）
      if (dunder_name(name, 9) && str_eq(name, pyl_rstr(vm, RID_CLASS)) && po->type)
        return v_ptrv(po->type);
      if (plugin_allows_attrs(hk) && dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) {
        if (!po->attrs) {
          po->attrs = pyl_new_dict(vm);
          gc_barrier(vm, o, v_ptrv(po->attrs));  // 首建边屏障
        }
        return v_ptrv(po->attrs);
      }
      // ① 插件类型字典（类属性 / 脚本挂到类型上的方法）
      if (po->type) {
        Value cv = type_find_attr(vm, po->type, name);
        if (cv != VAL_UNDEF) {
          Root<Value> lpcv(RootLocalTag{}, vm, cv);
          uint32_t dk = pyl_descr_kind(vm, cv);
          if (dk != 0) {
            Value outv, exc;
            int rc = descr_get_call(vm, cv, obj, v_ptrv(po->type), &outv, &exc);
            if (rc > 0) return outv;
            if (rc < 0) pyl_throw(vm, exc);
            return cv;  // 无 __get__ 的数据描述符：对象本身
          }
          cv = lpcv.get();
          if (v_is_ptr(cv) && (v_ptr(cv)->tt == T_FUNCTION || v_ptr(cv)->tt == T_NATIVE))
            return bind_method(vm, obj, cv);
          return cv;
        }
      }
      // ② 插件 getattr 钩子
      if (hk && hk->getattr) {
        int err = 0;
        Value r = pyl_ext_hook_getattr(vm, po, name, &err);
        name = NAME();
        if (!err) return r;  // err=1 统一按"无此属性"（钩子内其它报错亦然——契约）
      }
      // ③ 脚本属性字典（仅 ALLOW_ATTRS 可达）
      if (po->attrs) {
        Value out;
        if (dict_get_str(vm, ::pyl::root_arg(vm, po->attrs), name, &out)) return out;
      }
      pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'", tn, name->data);
    }
    if (o->tt == T_SLICE) {  // slice 的 start / stop / step（槽位原样存——3.12+ 不收窄）；
                             // 其余名不在此报错，落方法表（indices 等）/ 尾部 AttributeError
      Slice* s = (Slice*)o;
      if (str_eq(name, pyl_str_c(vm, "start"))) return s->start;
      if (str_eq(name, pyl_str_c(vm, "stop"))) return s->stop;
      if (str_eq(name, pyl_str_c(vm, "step"))) return s->step;
    }
    // T_WRAPPER：getset 字段直读；方法名落类型字典（尾部 builtin_clsdict_lookup 绑定）
    if (o->tt == T_WRAPPER) {
      Value fv;
      if (descr_field_get(vm, obj, name, &fv)) return fv;
    }
    if (o->tt == T_NATIVE || o->tt == T_BOUND) {
      // __name__ / __qualname__：内建函数的名字（绑定方法取被绑定函数的；无名 native 不提供）
      if (dunder_name(name, 7) &&
          (str_eq(name, pyl_rstr(vm, RID_NAME)) || str_eq(name, pyl_str_c(vm, "__qualname__")))) {
        Value fn = o->tt == T_NATIVE ? obj : ((Bound*)o)->func;
        if (v_is_ptr(fn) && v_ptr(fn)->tt == T_NATIVE && ((Native*)v_ptr(fn))->name)
          return v_ptrv(((Native*)v_ptr(fn))->name);
      }
      if (str_eq(name, pyl_str_c(vm, "__doc__"))) {
        Value fn = o->tt == T_NATIVE ? obj : ((Bound*)o)->func;
        Value slf = o->tt == T_NATIVE ? VAL_UNDEF : ((Bound*)o)->self;
        if (v_is_ptr(fn) && v_ptr(fn)->tt == T_NATIVE) {
          Str* fname = ((Native*)v_ptr(fn))->name;
          const char* owner = nullptr;
          if (slf != VAL_UNDEF && !v_is_none(slf)) owner = pyl_type_name(vm, slf);
          if (const char* d = pyl_native_doc(owner, fname ? fname->data : ""))
            return v_ptrv(pyl_str_c(vm, d));
        }
      }
      // 绑定方法的内省属性（typing 轮 3c-2）：__self__ = 绑定的对象（实例 / 类——类方法与元类方法绑定到类）
      if (o->tt == T_BOUND) {
        if (str_eq(name, pyl_rstr(vm, RID_CLASS))) return pyl_type_of(vm, obj);
        if (str_eq(name, pyl_str_c(vm, "__self__"))) return ((Bound*)o)->self;
        // __func__ 仅脚本方法有（builtin_function_or_method 无——CPython 同；裸 T_NATIVE绕过分发器类型保证会段错误；getattr 与 trygetattr 两路同改）
        if (str_eq(name, pyl_str_c(vm, "__func__")) && v_is_ptr(((Bound*)o)->func) &&
            v_ptr(((Bound*)o)->func)->tt == T_FUNCTION)
          return ((Bound*)o)->func;
        // 其余属性转发到被绑定的脚本函数（CPython method 对象同型：m.__doc__/__name__/自定义属性）；
        // __class__/__dict__ 是对象自身机制，不能转发到函数。
        Value fn = ((Bound*)o)->func;
        if (v_is_ptr(fn) && v_ptr(fn)->tt == T_FUNCTION &&
            !str_eq(name, pyl_str_c(vm, "__class__")) &&
            !str_eq(name, pyl_str_c(vm, "__dict__")))
          return pyl_getattr(vm, fn, name);
      }
    }
  }
  // decimal Context 属性
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_DECCTX) {
    Value av;
    if (dec_ctx_getattr(vm, (DecCtx*)v_ptr(obj), name, &av)) return av;
  }
  // decimal 值 real/imag 属性
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_DECIMAL) {
    if (str_eq(name, pyl_str_c(vm, "real"))) return obj;
    if (str_eq(name, pyl_str_c(vm, "imag"))) return pyl_int(vm, 0);
  }
  // _csv 三对象数据属性：Dialect 八参只读（csv_mod 拦截）+ reader.dialect/line_num + writer.dialect（未命中落方法表 writerow/writerows）
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_CSVDIALECT) {
    Value av;
    if (csv_dialect_getattr(vm, (CsvDialect*)v_ptr(obj), name, &av)) return av;
  }
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_CSVREADER) {
    CsvReader* r = (CsvReader*)v_ptr(obj);
    if (str_eq(name, pyl_str_c(vm, "dialect"))) return r->dialect;
    if (str_eq(name, pyl_str_c(vm, "line_num"))) return pyl_int(vm, (int64_t)r->line_num);
  }
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_CSVWRITER) {
    if (str_eq(name, pyl_str_c(vm, "dialect")))
      return ((CsvWriter*)v_ptr(obj))->dialect;
  }
  // 调试帧对象属性（f_back/f_code/f_globals/f_locals/f_lineno/…）
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_FRAME) {
    Value out;
    if (mon_frame_getattr(vm, (FrameObj*)v_ptr(obj), name, &out)) return out;
  }
  // 原生类型方法表
  PrimKind k = prim_kind(vm, obj);
  if (vm.method_tables[k]) {
    Value out;
    if (dict_get_str(vm, ::pyl::root_arg(vm, vm.method_tables[k]), name, &out)) return bind_method(vm, obj, out);
  }
  {
    Value cv;
    if (builtin_clsdict_lookup(vm, k, name, &cv)) return builtin_clsdict_resolve(vm, k, obj, cv);
  }
  pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'",
            pyl_type_name(vm, obj), NAME()->data);
}

Value pyl_getattr(VM& vm, Value obj, Str* name) {
  return pyl_getattr_impl(vm, obj, name, true, true);
}
// object.__getattribute__(obj, name) 的默认语义：完整描述符协议，但不回落 __getattr__。
Value pyl_getattr_default(VM& vm, Value obj, Str* name) {
  return pyl_getattr_impl(vm, obj, name, false, false);
}

// ---- v0.13 台账轮：native 方法 doc 旁表（裁定：静态 doc 表 + getattr 分支） ----
// 单位语义与编码契约的脚本面说明（'x'.find.__doc__ / help('x'.find)）
static const struct NativeDocEntry { const char* key; const char* doc; } NATIVE_DOCS[] = {
  {"str.find",
   "S.find(sub[, start[, end]]) -> int\n"
   "返回 sub 首次出现的码点下标——与 len(s)/s[i]/s[a:b] 同单位（v0.13 起统一码点，\n"
   "此前返回字节偏移）。start/end 为码点单位、切片钳位语义（负值 +len(s)）。\n"
   "未找到返回 -1；查抛版本见 index()。"},
  {"str.rfind",
   "S.rfind(sub[, start[, end]]) -> int\n"
   "返回 sub 最后出现的码点下标（v0.13 起统一码点单位）；start/end 同 find 的\n"
   "钳位语义。未找到返回 -1。"},
  {"str.index",
   "S.index(sub[, start[, end]]) -> int\n"
   "同 find 但未找到抛 ValueError（码点下标，v0.13 起统一）。"},
  {"str.rindex",
   "S.rindex(sub[, start[, end]]) -> int\n"
   "同 rfind 但未找到抛 ValueError（码点下标，v0.13 起统一）。"},
  {"str.count",
   "S.count(sub[, start[, end]]) -> int\n"
   "窗 [start:end)（码点单位钳位）内 sub 的非重叠出现次数；空 sub 返回窗内\n"
   "码点数+1（v0.13 起随 len(s) 码点口径）。"},
  {"str.startswith",
   "S.startswith(prefix[, start[, end]]) -> bool\n"
   "窗 [start:end)（码点单位）内判断前缀；prefix 可为 str 或 str 元组（任一命中）。"},
  {"str.endswith",
   "S.endswith(suffix[, start[, end]]) -> bool\n"
   "窗 [start:end)（码点单位）内判断后缀；suffix 可为 str 或 str 元组（任一命中）。"},
  {"u32str.find",
   "U.find(sub[, start[, end]]) -> int\n"
   "返回 sub 首次出现的码点下标——u32str 恒码点单位（与 len(U)/U[i]/U[a:b] 同单位）。\n"
   "sub 可为 str 或 u32str；start/end 为码点单位、切片钳位语义（负值 +len(U)）。\n"
   "未找到返回 -1；查抛版本见 index()。"},
  {"u32str.rfind",
   "U.rfind(sub[, start[, end]]) -> int\n"
   "返回 sub 最后出现的码点下标；start/end 同 find 的钳位语义。未找到返回 -1。"},
  {"u32str.index",
   "U.index(sub[, start[, end]]) -> int\n"
   "同 find 但未找到抛 ValueError（码点下标）。"},
  {"u32str.rindex",
   "U.rindex(sub[, start[, end]]) -> int\n"
   "同 rfind 但未找到抛 ValueError（码点下标）。"},
  {"u32str.count",
   "U.count(sub[, start[, end]]) -> int\n"
   "窗 [start:end)（码点单位钳位）内 sub 的非重叠出现次数；空 sub 返回窗内\n"
   "码点数+1（CPython 同）。"},
  {"u32str.startswith",
   "U.startswith(prefix[, start[, end]]) -> bool\n"
   "窗 [start:end)（码点单位）内判断前缀；prefix 可为 str、u32str 或其元组（任一命中）。"},
  {"u32str.endswith",
   "U.endswith(suffix[, start[, end]]) -> bool\n"
   "窗 [start:end)（码点单位）内判断后缀；suffix 可为 str、u32str 或其元组（任一命中）。"},
  {"bytes.find",
   "B.find(sub[, start[, end]]) -> int\n"
   "返回 sub 首次出现的字节偏移（bytes 恒字节单位，与 len(B)/B[i] 同口径；\n"
   "v0.13 补齐）。sub 可为 bytes-like 或 0..255 整数（单字节）。未找到返回 -1。"},
  {"bytes.rfind",
   "B.rfind(sub[, start[, end]]) -> int\n"
   "返回 sub 最后出现的字节偏移（v0.13 补齐）；start/end 字节单位钳位。未找到 -1。"},
  {"bytes.index",
   "B.index(sub[, start[, end]]) -> int\n"
   "同 bytes.find 但未找到抛 ValueError（v0.13 补齐）。"},
  {"bytes.rindex",
   "B.rindex(sub[, start[, end]]) -> int\n"
   "同 bytes.rfind 但未找到抛 ValueError（v0.13 补齐）。"},
  {"bytes.count",
   "B.count(sub[, start[, end]]) -> int\n"
   "窗（字节单位）内非重叠计数；空 sub 返回窗内字节数+1（v0.13 补齐）。"},
  {"getenv",
   "os.getenv(name) -> str | None\n"
   "取进程环境变量（实时读，未设置返回 None）。返回值经系统首选编码\n"
   "（locale.getpreferredencoding()，如中文 Windows 的 cp936）转码为 UTF-8 str——\n"
   "v0.13 起生效；此前 CRT 的 ACP 字节被原样当 UTF-8 返回（中文 Windows 缺陷）。"},
  {"getpreferredencoding",
   "locale.getpreferredencoding() -> str\n"
   "系统首选编码名（进程级缓存，系统值进程内不变）：Windows 报 GetACP 的\n"
   "\"cp936\" 形态，POSIX 报 nl_langinfo(CODESET)（空值兜底 \"UTF-8\"）。\n"
   "本仓边界编码契约：文件名/环境变量按该编码与内部 UTF-8 互转（归口 codec）。"},
};
const char* pyl_native_doc(const char* owner, const char* name) {
  if (owner && *owner && name && *name) {
    char buf[64];
    snprintf(buf, sizeof buf, "%s.%s", owner, name);
    for (auto& d : NATIVE_DOCS)
      if (strcmp(d.key, buf) == 0) return d.doc;
  }
  if (name)
    for (auto& d : NATIVE_DOCS)
      if (strcmp(d.key, name) == 0) return d.doc;
  return nullptr;
}

static bool descr_readonly_field(VM& vm, uint8_t pk, Str* name) {
  if (pk == PK_PROPERTY) {
    return str_eq(name, pyl_str_c(vm, "fget")) || str_eq(name, pyl_str_c(vm, "fset")) ||
           str_eq(name, pyl_str_c(vm, "fdel")) ||
           str_eq(name, pyl_str_c(vm, "__isabstractmethod__"));
  }
  if (pk == PK_CLASSMETHOD || pk == PK_STATICMETHOD) {
    return str_eq(name, pyl_str_c(vm, "__func__")) ||
           str_eq(name, pyl_str_c(vm, "__isabstractmethod__"));
  }
  return false;
}

// 实例通用属性写（property setter / __dict__ 整体替换 / attrs 落表）——CPython
// PyObject_GenericSetAttr 同序；object.__setattr__ 与无自定义 __setattr__ 时的公共落点。
void pyl_inst_setattr_generic(VM& vm, Value obj, Str* name, Value v) {
  Root<Instance> robj(vm, (Instance*)v_ptr(obj));  // typed 根：探测里的 __eq__ 可能触发 GC
  Root<Value> lpv(RootLocalTag{}, vm, v);  // 值也跨 type_find_attr / property setter 重入（早于全部使用点）
  auto IN = [&]() -> Instance* {
    NoGCGuard nogc(vm);
    return robj.raw(nogc);  // 每次从根槽重读最新地址
  };
  Instance* in = IN();
  if (attrs_name_traceback(name) || attrs_name_dict(name))
    pyl_discard_lazy_traceback(vm, in);  // 显式覆盖/替换 __traceback__/__dict__ 丢弃惰性帧
  if (descr_readonly_field(vm, in->type->payload_kind, name))
    pyl_error(vm, EXC_ATTRIBUTE, "attribute '%s' of '%s' objects is not writable",
              name->data, in->type->name ? in->type->name->data : "?");
  // 数据描述符优先（P4 统一：property/classmethod/staticmethod 与脚本描述符同一协议；
  // 原生 property setter 的文案由 m_prop_du_set 承接）。目标经 Type.descr_cache 直取。
  {
    Value descr, gfn, sfn, dfn;
    uint32_t dk;
    if (pyl_descr_cache_get(vm, in->type, name, &descr, &gfn, &sfn, &dfn, &dk)) {
      if (dk & (TF_HAS_SET | TF_HAS_DELETE)) {
        if (dk & TF_HAS_SET) {
          if (sfn == VAL_UNDEF) descr_set_call(vm, descr, robj.value(), lpv.get());
          else pyl_descr_set_call_fn(vm, descr, sfn, robj.value(), lpv.get());
          return;
        }
        pyl_error(vm, EXC_ATTRIBUTE, "__set__");
      }
      // 非数据描述符（只有 __get__）：按普通实例属性写
    }
    in = IN();  // cache_get 可能刷新名字驻留/搬迁实例
  }
  // __dict__ 赋值：整体替换属性字典（须真 dict——引擎 Instance.attrs 是裸 Dict*，dict 子类实例
  // 不收，CPython 收——记入已知偏差）。替换后旧字典独立存活（CPython 同）
  if (dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_DICT))
      pyl_error(vm, EXC_TYPE, "__dict__ must be set to a dictionary, not a '%s'", pyl_type_name(vm, v));
    // shape 快速模式：丢弃槽布局，整体换成给定字典（CPython：旧字典独立存活）
    if (in->slots && !inst_slots_inline(in)) {
      gc_payload_sub(vm, (size_t)inst_cap(in) * sizeof(Value));
      gc_block_free(vm, in->slots, (size_t)inst_cap(in) * sizeof(Value));
    }
    in->slots = nullptr;
    inst_set_cap(in, 0);
    in->shape = nullptr;
    in->attrs = (Dict*)v_ptr(v);
    gc_barrier(vm, (GCObject*)in, v);
    in->attrs_version++;  // 形状变化：迭代器/IC 失效
    return;
  }
  // shape 快速模式（item 2）：已在布局中 → 直写槽；新键 → 转移 + 扩容。
  // 超限（shape.cpp 的槽/边上限）则物化回字典模式，继续走下方既有路径。
  // TF_MODEL_LIKE 类型（声明式模型/数据描述符类）直接走字典模式，不建 shape。
  if (!in->attrs && !vm.gc.shape_off && !(in->type->vm_flags & TF_MODEL_LIKE)) {
    Shape* base = in->shape ? in->shape : shape_root_for(vm, in->type);
    int32_t sl = shape_find_slot(base, name);
    if (sl < 0) {
      uint32_t nslot = 0;
      Shape* child = shape_child(vm, base, name, &nslot);
      if (!child) {
        Value ov = robj.value();
        pyl_inst_materialize(vm, ov);  // 超限：物化（幂等），随后走字典路径
        in = (Instance*)v_ptr(ov);
      } else {
        if (child->nslots > inst_cap(in) || !in->slots) {
          inst_slots_reserve(vm, in, child->nslots);
        }
        in->shape = child;  // 扩容成功后才提交布局（OOM 时实例保持原状）
        gc_barrier(vm, (GCObject*)in, v_ptrv(child));  // 🔴 OLD 实例 → 幼年 shape：minor 记忆集
        sl = (int32_t)nslot;
        in->attrs_version++;
      }
    }
    if (!in->attrs) {  // 仍是快速模式
      in->slots[sl] = v;
      in->attrs_version++;  // 内容/形状变化：kind2 值缓存失效（与 dict->version 同义）
      gc_barrier(vm, (GCObject*)in, v);
      return;
    }
  }
  // 运行期升级为 TF_MODEL_LIKE 的既有 shape 实例：先按布局物化（保住已有值），再走字典路径。
  if (!in->attrs && in->shape && (in->type->vm_flags & TF_MODEL_LIKE)) {
    pyl_inst_materialize(vm, robj.value());
    in = IN();
  }
  // attrs 是裸 Dict*：dict_find_index_str 在 generic 字典上会跑用户 __eq__，期间脚本可
  // 把 __dict__ 整体替换。旧实现拿旧下标直接写 in->attrs，新字典可能 entries==nullptr。
  // 这里 pin 住探测时的字典，探测后复核仍是同一字典/同一条目；变化则重试或走原子 set。
  for (uint32_t tries = 0; tries < 64; tries++) {
    in = IN();
    if (!in->attrs) {
      in->attrs = pyl_new_dict(vm);
      // 首建边无屏障——OLD 实例惰性建表（如 self.cache={}）时新生 dict下轮 minor 无人标记即被回收
      gc_barrier(vm, (GCObject*)in, v_ptrv(in->attrs));
    }
    Dict* d0 = in->attrs;
    Root<Value> pd(vm, v_ptrv(d0));
    int32_t ei = dict_find_index_str(vm, ::pyl::root_arg(vm, d0), name);
    in = IN();
    Dict* dnow = (Dict*)v_ptr(pd.get());  // 探测期间 attrs 字典也可能被搬迁
    if (in->attrs != dnow) continue;  // __eq__ 期间 __dict__ 被替换：以新字典重试
    if (ei >= 0 && (uint32_t)ei < dnow->esize && dnow->entries[ei].k == v_ptrv(name)) {
      dnow->entries[ei].v = v;
      dnow->version++;
      // 🔴holder 须为直接容器 attrs dict：记忆集重扫traverse_obj(holder)
      gc_barrier(vm, (GCObject*)dnow, v);
      return;
    }
    dict_set_str(vm, ::pyl::root_arg(vm, dnow), name, v);
    in = IN();
    dnow = (Dict*)v_ptr(pd.get());
    if (in->attrs == dnow) {
      in->attrs_version++;  // 形状变化（新键插入）：IC/迭代器失效
      return;
    }
  }
  pyl_error(vm, EXC_RUNTIME, "instance attributes mutated during setattr");
}

// 实例 setattro 钩子的绑定规约（CPython slot_tp_setattro：查到的特殊方法先过描述符
// __get__，再以 (name[, value]) 调）：函数/内建函数绑 self；classmethod 绑类；
// staticmethod 解包；property 以 getter(self) 的产物为被调体；其余可调用对象（无
// __get__ 形态）不前置 self——CPython 同。
static Value bind_setattro_hook(VM& vm, Value obj, Handle<Instance> hin, Value hook) {
  Root<Instance> in(vm, hin.value());
  if (!v_is_ptr(hook)) return hook;
  uint32_t dk = pyl_descr_kind(vm, hook);
  if (dk & TF_HAS_GET) {
    Value out, exc;
    int rc = descr_get_call(vm, hook, obj, v_ptrv(in->type), &out, &exc);
    if (rc > 0) return out;
    if (rc < 0) pyl_throw(vm, exc);
  }
  if (dk) return hook;  // 数据描述符无 __get__：被调体即对象本身
  switch (v_ptr(hook)->tt) {
    case T_FUNCTION: case T_NATIVE:
      return bind_method(vm, obj, hook);
    default:
      return hook;
  }
}

void pyl_setattr(VM& vm, Value obj, Str* name, Value v) {
  PYL_APICHECK_VALUE(vm, obj, "pyl_setattr.obj");
  PYL_APICHECK_VALUE(vm, v, "pyl_setattr.v");
  if (v_is_ptr(obj)) {
    GCObject* o = v_ptr(obj);
    if (o->tt == T_FRAME) {
      if (mon_frame_setattr(vm, (FrameObj*)o, name, v)) return;
      pyl_error(vm, EXC_ATTRIBUTE, "'frame' object attribute '%s' is read-only", name->data);
    }
    if (o->tt == T_DECCTX) {
      dec_ctx_setattr(vm, (DecCtx*)o, name, v);
      return;
    }
    if (o->tt == T_SLICE) {  // start / stop / step 只读 getset（CPython 同文案）；其余名落尾部报错
      if (str_eq(name, pyl_str_c(vm, "start")) || str_eq(name, pyl_str_c(vm, "stop")) ||
          str_eq(name, pyl_str_c(vm, "step")))
        pyl_error(vm, EXC_ATTRIBUTE, "readonly attribute");
    }
    if (o->tt == T_INSTANCE) {
      Instance* in = (Instance*)o;
      // 实例级 __setattr__（CPython slot_tp_setattro 写侧）：按 hook_epoch 缓存 O(1) 判定。
      if (pyl_type_has_custom_setattr(vm, in->type)) {
        Value namev = v_ptrv(name);
        Root<Value> lpname(RootLocalTag{}, vm, namev);  // bind_setattro_hook 可跑用户 __get__/GC（M20）
        Type* owner = nullptr;
        Value hook = type_find_attr_owner(vm, in->type, pyl_str_c(vm, "__setattr__"), &owner);
        if (owner && owner != vm.object_type) {
          Root<Value> lpv(RootLocalTag{}, vm, v);
          Value bound_hook = bind_setattro_hook(vm, obj, ::pyl::root_arg(vm, in), hook);
          Value args[2] = {v_ptrv(name), v};
          pyl_call(vm, bound_hook, args, 2);  // 返回值忽略；pyl_call 入口即挂根，nopin
          return;
        }
      }
      pyl_inst_setattr_generic(vm, obj, name, v);
      return;
    }
    if (o->tt == T_FUNCTION) {  // 函数属性：槽位属性进 slots，其余进 attrs（= __dict__）
      // generic attrs 的 dict_set_str 会跑用户 __hash__/__eq__：函数可能被搬迁。
      Root<Value> pfn(vm, obj);
      Function* fn = (Function*)v_ptr(pfn.get());
      Dict** slotp = func_slot_attr(vm, name) ? &fn->slots : &fn->attrs;
      if (!*slotp) {
        *slotp = pyl_new_dict(vm);
        gc_barrier(vm, o, v_ptrv(*slotp));  // 首建边屏障（同实例 attrs 的 B2）
      }
      dict_set_str(vm, ::pyl::root_arg(vm, *slotp), name, v);
      if (str_eq(name, pyl_str_c(vm, "__annotations__"))) {  // 赋值即缓存；__annotate__ 置 None（CPython 同）
        Function* fn2 = (Function*)v_ptr(pfn.get());  // dict_set_str 可重入（generic 键哈希）→ 重取
        dict_set_str(vm, ::pyl::root_arg(vm, fn2->slots), pyl_str_c(vm, "__annotate__"), VAL_NONE);
      }
      return;
    }
    if (o->tt == T_MODULE) {
      Module* m = (Module*)o;
      if (!m->globals) {
        m->globals = pyl_new_dict(vm);
        gc_barrier(vm, (GCObject*)m, v_ptrv(m->globals));
      }
      dict_set_str(vm, ::pyl::root_arg(vm, m->globals), name, v);
      if (str_eq(name, pyl_str_c(vm, "__annotations__")))  // 赋值即缓存；__annotate__ 置 None（CPython 同）
        dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__annotate__"), VAL_NONE);
      return;
    }
    if (o->tt == T_PLUGIN) {
      PluginObj* po = (PluginObj*)o;
      const pyl_obj_hooks* hk = po->hooks;
      Root<Value> pname(vm, v_ptrv(name));  // setattr 钩子可经 api 分配/GC；名字跨钩子
      Root<Value> pval(vm, v);              // 值可搬：钩子返回后回落到属性字典时须取搬迁后地址
      const char* tn = hk && hk->type_name ? hk->type_name
                        : (po->type && po->type->name ? po->type->name->data : "plugin");
      bool attrs_ok = plugin_allows_attrs(hk);
      if (hk && hk->setattr) {
        int rc = pyl_ext_hook_setattr(vm, po, name, v);
        if (rc == 0) return;
        if (!(rc == -1 && attrs_ok))  // -1 = 回落脚本属性字典（仅 ALLOW_ATTRS）
          pyl_error(vm, EXC_ATTRIBUTE, "cannot set attribute '%s' on '%s' object",
                    name->data, tn);
      }
      // 无钩子（或钩子回落）且允许属性 → 宿主托管的属性字典；否则保持 v4 只读
      if (!attrs_ok)
        pyl_error(vm, EXC_ATTRIBUTE, "'%s' object does not support attribute assignment", tn);
      if (!po->attrs) {
        po->attrs = pyl_new_dict(vm);
        gc_barrier(vm, o, v_ptrv(po->attrs));  // 首建边屏障
      }
      dict_set_str(vm, ::pyl::root_arg(vm, po->attrs), name, pval.get());
      return;
    }
    if (o->tt == T_TYPE) {
      // 元类覆盖了 __setattr__
      Type* meta = ((Type*)o)->meta ? ((Type*)o)->meta : vm.prim_types[PK_TYPE];
      if (meta != vm.prim_types[PK_TYPE]) {
        Value f = type_find_attr(vm, meta, pyl_str_c(vm, "__setattr__"));
        if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
          Value sargs[3] = {obj, v_ptrv(name), v};
          pyl_call(vm, f, sargs, 3);  // 返回值忽略（CPython：__setattr__ 的返回值被丢弃）
          return;
        }
      }
      type_setattr_default(vm, obj, name, v);
      return;
    }
  }
  pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'",
            pyl_type_name(vm, obj), name->data);
}

// 实例通用属性删（__dict__ 清空 / __class__ 与 property 拦截 / attrs 落表）——
// object.__delattr__ 与类型 MRO 上无自定义 __delattr__ 时的公共落点。
void pyl_inst_delattr_generic(VM& vm, Value obj, Str* name) {
  Root<Instance> robj(vm, (Instance*)v_ptr(obj));
  auto IN = [&]() -> Instance* {
    NoGCGuard nogc(vm);
    return robj.raw(nogc);
  };
  Instance* in = IN();
  if (attrs_name_traceback(name) && pyl_has_lazy_traceback(in)) {
    // 删除 __traceback__：先物化再走正常删属性（保持“异常捕获后该属性存在”语义）。
    pyl_materialize_lazy_traceback(vm, robj.value());
    in = IN();
  } else if (attrs_name_dict(name)) {
    pyl_discard_lazy_traceback(vm, in);  // 删除/替换 __dict__ 丢弃未物化惰性帧
  }
  if (descr_readonly_field(vm, in->type->payload_kind, name))
    pyl_error(vm, EXC_ATTRIBUTE, "cannot delete attribute '%s' of '%s' objects",
              name->data, in->type->name ? in->type->name->data : "?");
  // __dict__：换新空属性字典（旧字典独立存活——CPython 同）
  if (dunder_name(name, 8) && str_eq(name, pyl_rstr(vm, RID_DICT))) {
    if (in->slots && !inst_slots_inline(in)) {
      gc_payload_sub(vm, (size_t)inst_cap(in) * sizeof(Value));
      gc_block_free(vm, in->slots, (size_t)inst_cap(in) * sizeof(Value));
    }
    in->slots = nullptr;
    inst_set_cap(in, 0);
    in->shape = nullptr;
    in->attrs = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject*)in, v_ptrv(in->attrs));
    in->attrs_version++;  // 形状变化：IC/迭代器失效
    return;
  }
  if (dunder_name(name, 9) && str_eq(name, pyl_rstr(vm, RID_CLASS)))
    pyl_error(vm, EXC_TYPE, "can't delete __class__ attribute");
  // 数据描述符删除（P4 统一：property/脚本描述符同一协议）：__delete__ 优先；
  // 数据描述符无 __delete__ 不可删（只有 __set__ 亦然——CPython object.__delattr__ 同律）。
  {
    Value descr, gfn, sfn, dfn;
    uint32_t dk;
    if (pyl_descr_cache_get(vm, in->type, name, &descr, &gfn, &sfn, &dfn, &dk)) {
      if (dk & (TF_HAS_SET | TF_HAS_DELETE)) {
        if (dk & TF_HAS_DELETE) {
          if (dfn == VAL_UNDEF) descr_del_call(vm, descr, robj.value());
          else descr_del_call_fn(vm, descr, dfn, robj.value());
          return;
        }
        pyl_error(vm, EXC_ATTRIBUTE, "__delete__");
      }
    }
    in = IN();  // cache_get 可能刷新名字驻留/搬迁实例
  }
  // 同 setattr：generic attrs 的 __eq__ 可替换 __dict__；pin 住探测字典并复核。
  // shape 快速模式的删除一律先物化（删除是冷路径；复用字典删除的完整语义）。
  if (!in->attrs && in->shape) pyl_inst_materialize(vm, robj.value());
  for (uint32_t tries = 0; tries < 64; tries++) {
    in = IN();
    if (!in->attrs) break;
    Dict* d0 = in->attrs;
    Root<Value> pd(vm, v_ptrv(d0));
    bool deleted = dict_del_str(vm, ::pyl::root_arg(vm, d0), name);
    in = IN();
    d0 = (Dict*)v_ptr(pd.get());
    if (in->attrs != d0) continue;
    if (deleted) {
      in->attrs_version++;  // 形状变化（删除）：IC/迭代器失效
      return;
    }
    break;
  }
  pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'",
            pyl_type_name(vm, robj.value()), name->data);
}

// 属性删除的兜底入口：实例（__delattr__ 分派 / 通用删）、类对象（问元类）、函数与模块的
// 属性字典（自内建 delattr 迁入——object.__delattr__ 同用此路）。
void pyl_delattr(VM& vm, Value obj, Str* name) {
  if (v_is_ptr(obj)) {
    GCObject* o = v_ptr(obj);
    if (o->tt == T_SLICE) {  // 同 set 侧：start / stop / step 只读 getset（CPython 同文案）
      if (str_eq(name, pyl_str_c(vm, "start")) || str_eq(name, pyl_str_c(vm, "stop")) ||
          str_eq(name, pyl_str_c(vm, "step")))
        pyl_error(vm, EXC_ATTRIBUTE, "readonly attribute");
    }
    if (o->tt == T_INSTANCE) {
      Instance* in = (Instance*)o;
      // 实例级 __delattr__（CPython slot_tp_setattro 删侧）：按 hook_epoch 缓存 O(1) 判定
      if (pyl_type_has_custom_delattr(vm, in->type)) {
        Value namev = v_ptrv(name);
        Root<Value> lpname(RootLocalTag{}, vm, namev);  // bind_setattro_hook 可跑用户 __get__/GC（M20）
        Type* owner = nullptr;
        Value hook = type_find_attr_owner(vm, in->type, pyl_str_c(vm, "__delattr__"), &owner);
        if (owner && owner != vm.object_type) {
          Value args[1] = {v_ptrv(name)};
          pyl_call(vm, bind_setattro_hook(vm, obj, ::pyl::root_arg(vm, in), hook), args, 1);  // 返回值忽略；pyl_call 入口即挂根，nopin
          return;
        }
      }
      pyl_inst_delattr_generic(vm, obj, name);
      return;
    }
    if (o->tt == T_FUNCTION) {  // 函数属性字典（无该属性报错，CPython 同）
      // T_FUNCTION 可搬：generic 属性字典的 __eq__ 可重入 GC，两次删除之间须从根槽重取 fn
      Root<Value> pf(vm, obj);
      Function* fn = (Function*)v_ptr(pf.get());
      bool deleted = fn->attrs && dict_del_str(vm, ::pyl::root_arg(vm, fn->attrs), name);
      fn = (Function*)v_ptr(pf.get());
      if (!deleted && fn->slots) deleted = dict_del_str(vm, ::pyl::root_arg(vm, fn->slots), name);
      if (!deleted)
        pyl_error(vm, EXC_ATTRIBUTE, "function has no attribute '%s'", name->data);
      return;
    }
    if (o->tt == T_MODULE) {  // 模块 globals；缺失属性报 AttributeError（旧版静默吞——CPython 同文案）
      Module* m = (Module*)o;
      if (!m->globals || !dict_del_str(vm, ::pyl::root_arg(vm, m->globals), name))
        pyl_error(vm, EXC_ATTRIBUTE, "'module' object has no attribute '%s'", name->data);
      return;
    }
    if (o->tt == T_PLUGIN) {  // v5：仅 ALLOW_ATTRS 时脚本属性可删；其余保持 v4 语义
      PluginObj* po = (PluginObj*)o;
      const pyl_obj_hooks* hk = po->hooks;
      if (plugin_allows_attrs(hk)) {
        if (po->attrs && dict_del_str(vm, ::pyl::root_arg(vm, po->attrs), name)) return;
        const char* tn = hk && hk->type_name ? hk->type_name
                          : (po->type && po->type->name ? po->type->name->data : "plugin");
        pyl_error(vm, EXC_ATTRIBUTE, "'%s' object has no attribute '%s'", tn, name->data);
      }
    }
    if (o->tt == T_TYPE) {
      Type* t = (Type*)o;
      Type* meta = t->meta ? t->meta : vm.prim_types[PK_TYPE];
      if (meta != vm.prim_types[PK_TYPE]) {
        Value f = type_find_attr(vm, meta, pyl_str_c(vm, "__delattr__"));
        if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
          Value args[2] = {obj, v_ptrv(name)};
          pyl_call(vm, f, args, 2);
          return;
        }
      }
      type_delattr_default(vm, obj, name);
      return;
    }
  }
  if (v_is_mappingproxy(obj))
    pyl_error(vm, EXC_ATTRIBUTE, "'mappingproxy' object has no attribute '%s'", name->data);
  pyl_error(vm, EXC_ATTRIBUTE, "cannot delete attribute");
}

// ---------------- 切片规约 ----
// 槽位解包（CPython _PyEval_SliceIndex 同口径）：None=方向缺省；其余须 int（v_as_int64——
// int48/bool/T_INT64；float 恒拒——CPython 走 __index__ 亦拒，BigInt 为文档化偏差）；
// step 0 使用期报 ValueError（构造不拦——3.12+ 槽位原样存）。所有切片消费方都经此处解包。
static void slice_bounds(VM& vm, int64_t len, Handle<Slice> hs, int64_t* out_lo, int64_t* out_hi, int64_t* out_st) {
  Root<Slice> s(vm, hs.value());
  static const char* MUST_INT = "slice indices must be integers or have an __index__ method";
  Root<Value> ps(vm, v_ptrv(s));  // 分量 __index__ 可跑用户代码：Slice 自身可能被搬迁
  int64_t step = 1;
  if (!v_is_none(s->step)) {
    if (!v_as_int64(vm, s->step, &step)) pyl_error(vm, EXC_TYPE, "%s", MUST_INT);
    
    if (step == 0) pyl_error(vm, EXC_VALUE, "slice step cannot be zero");
  }
  int64_t lo, hi;
  if (v_is_none(s->start)) {
    lo = (step > 0) ? 0 : len - 1;
  } else {
    if (!v_as_int64(vm, s->start, &lo)) pyl_error(vm, EXC_TYPE, "%s", MUST_INT);
    
    if (lo < 0) lo += len;
  }
  if (v_is_none(s->stop)) {
    hi = (step > 0) ? len : -1;
  } else {
    if (!v_as_int64(vm, s->stop, &hi)) pyl_error(vm, EXC_TYPE, "%s", MUST_INT);
    
    if (hi < 0) hi += len;
  }
  if (step > 0) {
    if (lo < 0) lo = 0;
    if (lo > len) lo = len;
    if (hi < 0) hi = 0;
    if (hi > len) hi = len;
  } else {
    if (lo < -1) lo = -1;
    if (lo > len - 1) lo = len - 1;
    if (hi < -1) hi = -1;
    if (hi > len - 1) hi = len - 1;
  }
  *out_lo = lo; *out_hi = hi; *out_st = step;
}

// slice.indices(length)（CPython slice.indices 同型）：复用上方钳位规约，返回 (start, stop, step)。
// 调用方已校验 length 为非负 int。
Value pyl_slice_indices(VM& vm, Handle<Slice> hs, int64_t len) {
  Root<Slice> s(vm, hs.value());
  int64_t lo, hi, st;
  slice_bounds(vm, len, ::pyl::root_arg(vm, s), &lo, &hi, &st);
  Value items[3] = {pyl_int(vm, lo), pyl_int(vm, hi), pyl_int(vm, st)};
  return v_ptrv(pyl_new_tuple(vm, items, 3));
}

// 切片元素个数
static uint32_t slice_count(int64_t lo, int64_t hi, int64_t st) {
  if (st > 0) {
    if (lo >= hi) return 0;
    return (uint32_t)(((uint64_t)(hi - lo) - 1) / (uint64_t)st + 1);
  }
  if (lo <= hi) return 0;
  uint64_t ast = (uint64_t)(-(st + 1)) + 1;
  return (uint32_t)(((uint64_t)(lo - hi) - 1) / ast + 1);
}

// slice_container 的 UTF-8 偏移表属主：栈上 RAII 析构确定性释放（经 vm.alloc_fn，兼容自定义分配器）
struct bslab_release_guard {
  VM& vm; char* p;
  bslab_release_guard(VM& v, char* q) : vm(v), p(q) {}
  ~bslab_release_guard() { if (p) vm.alloc_fn(vm.alloc_ud, p, 0, 0); }
  void release() { p = nullptr; }
  bslab_release_guard(const bslab_release_guard&) = delete;
  bslab_release_guard& operator=(const bslab_release_guard&) = delete;
};

static Value slice_container(VM& vm, Value obj, Slice* sl) {
  // 切片边界转换会跑 __index__：期间 obj 不得搬迁（items/n 在下面按值使用）
  MoveFreeze mf(vm);
  if (v_is_byteslike(obj)) {  // 字节级切片（无码点表）→ 同型返回；先计数一次分配
    uint32_t n = v_bl_len(obj);
    int64_t lo, hi, st;
    slice_bounds(vm, (int64_t)n, ::pyl::root_arg(vm, sl), &lo, &hi, &st);
    uint32_t cnt = slice_count(lo, hi, st);
    const uint8_t* src = v_bl_data(obj);
    if (v_ptr(obj)->tt == T_BYTES) {
      Bytes* out = (Bytes*)gc_alloc(vm, T_BYTES, sizeof(Bytes) + cnt);
      uint32_t w = 0;
      for (uint32_t k = 0; k < cnt; k++) {
        int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
        if (i >= 0 && i < (int64_t)n) out->data[w++] = (char)src[i];
      }
      out->len = w;
      out->hash = 0;
      return v_ptrv(out);
    }
    ByteArray* out = pyl_new_bytearray(vm, nullptr, 0);
    bytearray_reserve(vm, out, cnt ? cnt : 1);
    for (uint32_t k = 0; k < cnt; k++) {
      int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
      if (i >= 0 && i < (int64_t)n) out->data[out->size++] = src[i];
    }
    return v_ptrv(out);
  }
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_U32STR) {
    U32Str* u = (U32Str*)v_ptr(obj);
    int64_t lo, hi, st;
    slice_bounds(vm, (int64_t)u->len, ::pyl::root_arg(vm, sl), &lo, &hi, &st);
    return v_ptrv(pyl_u32str_slice(vm, u, lo, hi, st));
  }
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_STR) {
    Str* s = (Str*)v_ptr(obj);
    uint32_t cplen = pyl_str_cplen_vm(vm, s);
    int64_t lo, hi, st;
    slice_bounds(vm, (int64_t)cplen, ::pyl::root_arg(vm, sl), &lo, &hi, &st);
    if (st == 1) {
      // 连续正向切片：只分配结果（旧版对整串解码并分配 12*len 的偏移表——长串单次切片即巨量内存）
      if (hi <= lo) return v_ptrv(pyl_str_new(vm, "", 0, false));  // b[5:2]：lo>hi 时 hi-lo 为负，直接空串
      if (s->h.marked & GC_STR_SIDE) {
        if (const uint32_t* offs = pyl_str_pos_offsets(vm, s))
          return v_ptrv(pyl_str_new(vm, s->data + offs[(uint32_t)lo],
                                    offs[(uint32_t)hi] - offs[(uint32_t)lo], false));
      }
      if (cplen == s->len)  // 纯 ASCII：字节 == 码点，直达
        return v_ptrv(pyl_str_new(vm, s->data + (size_t)lo, (uint32_t)(hi - lo), false));
      const char* p = s->data, * e = s->data + s->len;
      uint32_t cp = 0;
      while (cp < (uint32_t)lo && p < e) { uint32_t adv; utf8_decode(p, e, &adv); p += adv; cp++; }
      const char* b0 = p;
      while (cp < (uint32_t)hi && p < e) { uint32_t adv; utf8_decode(p, e, &adv); p += adv; cp++; }
      return v_ptrv(pyl_str_new(vm, b0, (uint32_t)(p - b0), false));
    }
    if (s->h.marked & GC_STR_SIDE) {
      const uint32_t* offs = pyl_str_pos_offsets(vm, s);
      if (offs) {
        uint32_t scnt = slice_count(lo, hi, st);
        if (!scnt) return v_ptrv(pyl_str_new(vm, "", 0, false));
        size_t total = 0;
        for (uint32_t k = 0; k < scnt; k++) {
          int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
          if (i < 0 || i >= (int64_t)cplen) break;
          total += (size_t)(offs[(uint32_t)i + 1] - offs[(uint32_t)i]);
        }
        if (total > 0x7FFFFFFFu) pyl_error(vm, EXC_MEMORY, "string too large");
        if (total == 1 && lo >= 0 && lo < (int64_t)cplen)  // 单字节结果走统一入口：保持 ASCII 单字符常驻单例
          return v_ptrv(pyl_str_new(vm, s->data + offs[(uint32_t)lo], 1, false));
        Str* out = (Str*)gc_alloc(vm, T_STR, sizeof(Str) + total + 1);
        out->hash = 0;
        out->len = (uint32_t)total;
        uint32_t w = 0;
        for (uint32_t k = 0; k < scnt; k++) {
          int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
          if (i < 0 || i >= (int64_t)cplen) break;
          uint32_t b0 = offs[(uint32_t)i], b1 = offs[(uint32_t)i + 1];
          if (b1 > b0) memcpy(out->data + w, s->data + b0, b1 - b0);
          w += b1 - b0;
        }
        out->data[w] = 0;
        if (str_bytes_are_ascii(out->data, w)) out->h.marked |= GC_ASCII;
        return v_ptrv(out);
      }
    }
    uint32_t scnt = slice_count(lo, hi, st);
    uint32_t cnt = cplen ? cplen : 1;
    size_t blk_bytes = (size_t)cnt * (sizeof(const char*) + sizeof(uint32_t));
    char* blk = (char*)pyl_realloc_checked(vm, nullptr, 0, blk_bytes);
    // 下方 sb.put/finish 可 OOM：偏移表由 RAII 属主确定性释放（经 vm.alloc_fn，兼容自定义分配器）
    bslab_release_guard bguard(vm, blk);
    const char** offs = (const char**)blk;
    uint32_t* advs = (uint32_t*)(blk + (size_t)cnt * sizeof(const char*));
    const char* p = s->data, * e = s->data + s->len;
    for (uint32_t i = 0; i < cplen; i++) {
      offs[i] = p;
      uint32_t adv;
      utf8_decode(p, e, &adv);
      advs[i] = adv;
      p += adv;
    }
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    for (uint32_t k = 0; k < scnt; k++) {
      int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
      if (i < 0 || i >= (int64_t)cplen) break;
      sb.put(vm, offs[i], advs[i]);
    }
    Value r = v_ptrv(sb.finish(vm, false));
    vm.alloc_fn(vm.alloc_ud, blk, blk_bytes, 0);
    blk = nullptr;
    bguard.release();  // 已手工释放，析构不再二次释放
    return r;
  }
  Value* items = nullptr;  // R12：规范 §8 创建即 nullptr
  uint32_t n;
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_LIST) {
    List* l = (List*)v_ptr(obj); items = l->items; n = l->size;
  } else if (v_is_ptr(obj) && v_ptr(obj)->tt == T_TUPLE) {
    Tuple* t = (Tuple*)v_ptr(obj); items = t->items; n = t->len;
  } else {
    pyl_error(vm, EXC_TYPE, "'%s' object is not sliceable", pyl_type_name(vm, obj));
  }
  int64_t lo, hi, st;
  slice_bounds(vm, (int64_t)n, ::pyl::root_arg(vm, sl), &lo, &hi, &st);
  uint32_t scnt = slice_count(lo, hi, st);
  List* out = pyl_new_list(vm);
  for (uint32_t k = 0; k < scnt; k++) {
    int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
    if (i < 0 || i >= (int64_t)n) break;
    list_push(vm, out, items[i]);
  }
  if (v_is_ptr(obj) && v_ptr(obj)->tt == T_TUPLE)
    return v_ptrv(pyl_new_tuple(vm, out->items, out->size));
  return v_ptrv(out);
}

// ---------------- 切片赋值/删除（list） ----
static void list_assign_slice(VM& vm, List* l, Slice* sl, Value val) {
  // 跨迭代/切片转换的裸指针窗口：本段只收集不搬迁（值物化与 __index__ 都可能 GC）
  MoveFreeze mf(vm);
  // sl 可能只被宿主的临时 Value 持有：迭代器回调里 gc.collect() 仍可回收（MoveFreeze 只禁
  // 搬迁不禁回收），故挂根；同族 bytearray_assign_slice / arr_assign_slice_impl 同款。
  Root<Slice> rsl(vm, sl);
  // 值物化为列表（可迭代；跨迭代挂根）
  Root<List> vals(vm, pyl_new_list(vm));
  {
    IterGuard ig(vm, val);
    Value out;
    while (true) {
      if (!ig.next(&out)) break;
      list_push(vm, vals, out);
    }
  }
  int64_t lo, hi, st;
  slice_bounds(vm, (int64_t)l->size, ::pyl::root_arg(vm, rsl.get()), &lo, &hi, &st);
  if (st == 1 && hi < lo) hi = lo;  // CPython：ihigh < ilow 归一为 ilow（空正向区间=在 lo 处插入）
  uint32_t n = l->size;
  if (st == 1) {  // 连续区间替换：长度可变
    uint64_t keep_tail = n > (uint64_t)hi ? n - (uint64_t)hi : 0;
    uint64_t new_size = (uint64_t)lo + vals->size + keep_tail;
    if (new_size > 0x7FFFFFFFu) pyl_error(vm, EXC_OVERFLOW, "list too large");
    uint32_t need = (uint32_t)new_size;
    if (need > l->cap) {  // 扩容（与 list_push 同倍增策略）
      uint32_t nc = l->cap ? l->cap : 8;
      while (nc < need) nc *= 2;
      list_grow(vm, l, nc);
    }
    if (keep_tail)  // 尾段左/右移到新位置
      memmove(l->items + lo + vals->size, l->items + hi, keep_tail * sizeof(Value));
    for (uint32_t i = 0; i < vals->size; i++) l->items[lo + i] = vals->items[i];
    l->size = need;
    gc_barrier_holder(vm, (GCObject*)l);  // 尾段移位/整表重排：全块标脏
    return;
  }
  // 步长切片：被替换槽位数必须与值数一致（Python 语义）区间为空（起止与方向矛盾，如 a[5:2:2]、a[2:5:-1]）时槽数为 0
  uint64_t slots = slice_count(lo, hi, st);
  if (slots != vals->size)
    pyl_error(vm, EXC_VALUE, "attempt to assign sequence of size %u to extended slice of size %llu",
              vals->size, (unsigned long long)slots);
  for (uint64_t k = 0; k < slots; k++) {
    int64_t idx = lo + (int64_t)((__int128)k * (__int128)st);
    l->items[idx] = vals->items[k];
    gc_barrier_chunk(vm, (GCObject*)l, (uint32_t)idx >> 6, vals->items[k]);
  }
}

static void list_del_slice(VM& vm, List* l, Slice* sl) {
  MoveFreeze mf(vm);  // slice_bounds 的 __index__ 可能 GC：本段只收集不搬迁
  int64_t lo, hi, st;
  slice_bounds(vm, (int64_t)l->size, ::pyl::root_arg(vm, sl), &lo, &hi, &st);
  uint32_t n = l->size;
  if (st == 1) {  // 连续区间删除
    if (lo >= hi) return;
    memmove(l->items + lo, l->items + hi, (n - (uint32_t)hi) * sizeof(Value));
    l->size = (uint32_t)(n - (uint32_t)(hi - lo));
    gc_barrier_holder(vm, (GCObject*)l);  // 尾段移位：全块标脏
    return;
  }
  // 步长删除：标记后压缩
  bool* drop = (bool*)pyl_realloc_checked(vm, nullptr, 0, n ? n : 1);
  memset(drop, 0, n ? n : 1);
  uint32_t scnt = slice_count(lo, hi, st);
  for (uint32_t k = 0; k < scnt; k++) {
    int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
    if (i >= 0 && i < (int64_t)n) drop[i] = true;
  }
  uint32_t w = 0;
  for (uint32_t i = 0; i < n; i++) {
    if (!drop[i]) l->items[w++] = l->items[i];
  }
  l->size = w;
  gc_barrier_holder(vm, (GCObject*)l);  // 步长删除压缩移位：全块标脏
  vm.alloc_fn(vm.alloc_ud, drop, n ? n : 1, 0);
}

// ---------------- bytearray 切片赋值/删除 ----
// 赋值源：bytes 族整段快路径 / int 迭代（元素 0..255；跨迭代挂根）
static void bytearray_assign_slice(VM& vm, Value selfv, Handle<Slice> hsl, Value val) {
  Root<Slice> sl(vm, hsl.value());
  Root<Value> pb(vm, selfv);  // bytearray 可搬：迭代/取值回调里会跑 GC
  Root<Slice> rsl(vm, sl);
  auto B = [&]() -> ByteArray* { return (ByteArray*)v_ptr(pb.get()); };
  uint32_t vlen;
  ByteArray* tmp = nullptr;  // 迭代物化（bytes 族路径为 null，直读源）
  Root<Value> pin(vm, VAL_NONE);
  if (v_is_byteslike(val) && !(v_is_ptr(val) && v_ptr(val) == (GCObject*)B())) {
    vlen = v_bl_len(val);
  } else {
    if (v_is_byteslike(val)) {
      tmp = pyl_new_bytearray(vm, B()->data, B()->size);
      pin.rebind(v_ptrv(tmp));
    } else {
      tmp = pyl_new_bytearray(vm, nullptr, 0);
      pin.rebind(v_ptrv(tmp));
      IterGuard ig(vm, val);
      Value out;
      while (true) {
        if (!ig.next(&out)) break;
        int64_t bv;
        if (!v_as_int64(vm, out, &bv) || bv < 0 || bv > 255)
          pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
        bytearray_push(vm, (ByteArray*)v_ptr(pin.get()), (uint8_t)bv);
      }
    }
    vlen = ((ByteArray*)v_ptr(pin.get()))->size;
  }
  // 区间在右值物化之后按目标当前长度计算（同 list_assign_slice）：生成器回调里改了目标，不能再按陈旧的 lo/hi 写回
  int64_t lo, hi, st;
  slice_bounds(vm, (int64_t)B()->size, ::pyl::root_arg(vm, rsl.get()), &lo, &hi, &st);
  if (st == 1 && hi < lo) hi = lo;  // 同 list_assign_slice：空正向区间按插入处理
  if (st == 1) {  // 连续区间替换：长度可变
    uint32_t n = B()->size;
    uint64_t keep_tail = n > (uint64_t)hi ? n - (uint64_t)hi : 0;
    uint64_t new_size = (uint64_t)lo + vlen + keep_tail;
    if (new_size > 0x3FFFFFFF) pyl_error(vm, EXC_OVERFLOW, "bytearray too large");
    uint32_t need = (uint32_t)new_size;
    if (need != n) bytearray_check_resize(vm, B());  // 本轮：同长赋值放行（CPython growth==0 同）
    bytearray_reserve(vm, B(), need ? need : 1);
    if (keep_tail) memmove(B()->data + lo + vlen, B()->data + hi, (size_t)keep_tail);
    const uint8_t* src = tmp ? ((ByteArray*)v_ptr(pin.get()))->data : v_bl_data(val);
    if (vlen) memcpy(B()->data + lo, src, vlen);
    B()->size = need;
    return;
  }
  // 步长切片：槽数必须与值数一致；空区间槽数为 0（同 list_assign_slice）
  uint64_t slots = slice_count(lo, hi, st);
  if (slots != vlen)
    pyl_error(vm, EXC_VALUE,
              "attempt to assign bytes of size %u to extended slice of size %llu",
              vlen, (unsigned long long)slots);
  const uint8_t* src = tmp ? ((ByteArray*)v_ptr(pin.get()))->data : v_bl_data(val);
  for (uint64_t k = 0; k < slots; k++)
    B()->data[lo + (int64_t)((__int128)k * (__int128)st)] = src[k];
}

static void bytearray_del_slice(VM& vm, Value selfv, Slice* sl) {
  Root<Value> pb(vm, selfv);  // bytearray 可搬：slice_bounds 的 __index__ 可搬走接收者
  auto B = [&]() -> ByteArray* { return (ByteArray*)v_ptr(pb.get()); };
  int64_t lo, hi, st;
  slice_bounds(vm, (int64_t)B()->size, ::pyl::root_arg(vm, sl), &lo, &hi, &st);
  uint32_t n = B()->size;
  if (st == 1) {  // 连续区间删除
    if (lo >= hi) return;
    bytearray_check_resize(vm, B());  // 本轮：删非空区间=变长（导出期禁）
    memmove(B()->data + lo, B()->data + hi, (size_t)(n - (uint32_t)hi));
    B()->size = n - (uint32_t)(hi - lo);
    return;
  }
  // 步长路径：先数在界内将被删的槽数，有删才设门禁（全越界=无变化，放行）
  uint32_t scnt0 = slice_count(lo, hi, st);
  uint32_t hit0 = 0;
  for (uint32_t k = 0; k < scnt0; k++) {
    int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
    if (i >= 0 && i < (int64_t)n) hit0++;
  }
  if (hit0) bytearray_check_resize(vm, B());
  bool* drop = (bool*)pyl_realloc_checked(vm, nullptr, 0, n ? n : 1);
  memset(drop, 0, n ? n : 1);
  uint32_t scnt = slice_count(lo, hi, st);
  for (uint32_t k = 0; k < scnt; k++) {
    int64_t i = lo + (int64_t)((__int128)k * (__int128)st);
    if (i >= 0 && i < (int64_t)n) drop[i] = true;
  }
  uint32_t w = 0;
  for (uint32_t i = 0; i < n; i++)
    if (!drop[i]) B()->data[w++] = B()->data[i];
  B()->size = w;
  vm.alloc_fn(vm.alloc_ud, drop, n ? n : 1, 0);
}

// ---------------- 下标协议 ----
Value pyl_getitem(VM& vm, Value obj, Value key) {
  PYL_APICHECK_VALUE(vm, obj, "pyl_getitem.obj");
  PYL_APICHECK_VALUE(vm, key, "pyl_getitem.key");
  int64_t idx;
  if (v_is_ptr(obj)) {
    GCObject* o = v_ptr(obj);
    switch (o->tt) {
      case T_LIST: {
        Root<Value> po(vm, obj);
        List* l = (List*)v_ptr(po.get());
        if (v_as_int64(vm, key, &idx)) {
          l = (List*)v_ptr(po.get());  // __index__ 回调可能搬迁
          if (idx < 0) idx += l->size;
          if (idx < 0 || idx >= (int64_t)l->size)
            pyl_error(vm, EXC_INDEX, "list index out of range");
          return l->items[idx];
        }
        if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE)
          return slice_container(vm, po.get(), (Slice*)v_ptr(key));
        pyl_error(vm, EXC_TYPE, "list indices must be integers or slices, not %s", pyl_type_name(vm, key));
      }
      case T_TUPLE: {
        Root<Value> po(vm, obj);
        Tuple* t = (Tuple*)v_ptr(po.get());
        if (v_as_int64(vm, key, &idx)) {
          t = (Tuple*)v_ptr(po.get());  // __index__ 回调可能搬迁
          if (idx < 0) idx += t->len;
          if (idx < 0 || idx >= (int64_t)t->len)
            pyl_error(vm, EXC_INDEX, "tuple index out of range");
          return t->items[idx];
        }
        if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE)
          return slice_container(vm, po.get(), (Slice*)v_ptr(key));
        pyl_error(vm, EXC_TYPE, "tuple indices must be integers or slices, not %s", pyl_type_name(vm, key));
      }
      case T_DICT: {
        Root<Value> lpk(RootLocalTag{}, vm, key);
        Value out;
        if (dict_get(vm, ::pyl::root_arg(vm, (Dict*)o), key, &out)) return out;
        Str* r = pyl_repr(vm, key);
        pyl_error(vm, EXC_KEY, "%s", r->data);
      }
      case T_MAPPINGPROXY: {  // 只读视图：下标读转发底层字典（语义同 T_DICT）
        Root<Value> lpk(RootLocalTag{}, vm, key);
        Value out;
        if (dict_get(vm, ::pyl::root_arg(vm, ((MappingProxy*)o)->d), key, &out)) return out;
        Str* r = pyl_repr(vm, key);
        pyl_error(vm, EXC_KEY, "%s", r->data);
      }
      case T_STR: {
        Str* s = (Str*)o;
        if (v_as_int64(vm, key, &idx)) {
          uint32_t cplen = pyl_str_cplen_vm(vm, s);
          if (idx < 0) idx += cplen;
          if (idx < 0 || idx >= (int64_t)cplen)
            pyl_error(vm, EXC_INDEX, "string index out of range");
          if (s->h.marked & GC_STR_SIDE) {
            if (const uint32_t* offs = pyl_str_pos_offsets(vm, s)) {
              uint32_t b0 = offs[(uint32_t)idx], b1 = offs[(uint32_t)idx + 1];
              return v_ptrv(pyl_str_new(vm, s->data + b0, b1 - b0, false));
            }
          }
          if (s->h.marked & GC_ASCII)  // 码点下标==字节偏移：免整串 UTF-8 扫描
            return v_ptrv(pyl_str_new(vm, s->data + idx, 1, false));
          const char* p = s->data, * e = s->data + s->len;
          int64_t i = 0;
          while (p < e) {
            uint32_t adv; utf8_decode(p, e, &adv);
            if (i == idx) return v_ptrv(pyl_str_new(vm, p, adv, false));
            p += adv; i++;
          }
          pyl_error(vm, EXC_INDEX, "string index out of range");
        }
        if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE)
          return slice_container(vm, obj, (Slice*)v_ptr(key));
        pyl_error(vm, EXC_TYPE, "string indices must be integers, not %s", pyl_type_name(vm, key));
      }
      case T_U32STR: {
        U32Str* u = (U32Str*)o;
        if (v_as_int64(vm, key, &idx)) {
          if (idx < 0) idx += u->len;
          if (idx < 0 || idx >= (int64_t)u->len)
            pyl_error(vm, EXC_INDEX, "string index out of range");
          return v_ptrv(pyl_u32str_char(vm, u->data[idx]));  // 0..127 走缓存（同迭代路径）
        }
        if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE)
          return slice_container(vm, obj, (Slice*)v_ptr(key));
        pyl_error(vm, EXC_TYPE, "string indices must be integers, not %s", pyl_type_name(vm, key));
      }
      case T_RANGE: {
        Range* r = (Range*)o;
        if (v_as_int64(vm, key, &idx)) {
          uint64_t cnt = range_count(r);
          __int128 pos = idx;
          if (pos < 0) pos += (__int128)cnt;
          if (pos < 0 || pos >= (__int128)cnt)
            pyl_error(vm, EXC_INDEX, "range object index out of range");
          return pyl_int(vm, (int64_t)((__int128)r->start + pos * (__int128)r->step));
        }
        pyl_error(vm, EXC_TYPE, "range indices must be integers, not %s", pyl_type_name(vm, key));
      }
      case T_ARRAY: {
        Array* a = (Array*)o;
        if (v_as_int64(vm, key, &idx)) {
          if (idx < 0) idx += a->size;
          if (idx < 0 || idx >= (int64_t)a->size)
            pyl_error(vm, EXC_INDEX, "array index out of range");
          return arr_get_elem(vm, a, (uint32_t)idx);
        }
        if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
          int64_t lo, hi, st;
          slice_bounds(vm, (int64_t)a->size, ::pyl::root_arg(vm, (Slice*)v_ptr(key)), &lo, &hi, &st);
          return v_ptrv(arr_slice(vm, a, lo, hi, st));
        }
        pyl_error(vm, EXC_TYPE, "array indices must be integers, not %s", pyl_type_name(vm, key));
      }
      case T_SHARED: {
        SharedObj* s = (SharedObj*)o;
        if (s->kind == SHARED_KIND_MAP)
          return pyl_thread_shared_map_get(vm, obj, key, VAL_NONE, false);
        if (s->kind == SHARED_KIND_QUEUE)
          pyl_error(vm, EXC_TYPE, "thread_shared.Queue block is not subscriptable");
        uint32_t itemsize = 1;
        uint8_t fmt = 'B';
        if (s->kind == SHARED_KIND_ARRAY) {
          itemsize = mv_itemsize_of(s->tc);
          fmt = s->tc;
        }
        if (v_as_int64(vm, key, &idx)) {
          if (idx < 0) idx += s->len;
          if (idx < 0 || idx >= (int64_t)s->len)
            pyl_error(vm, EXC_INDEX, "shared block index out of range");
          return mv_unpack_one(vm, s->data + (size_t)idx * itemsize, fmt, itemsize);
        }
        if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
          int64_t lo, hi, st;
          slice_bounds(vm, (int64_t)s->len, ::pyl::root_arg(vm, (Slice*)v_ptr(key)), &lo, &hi, &st);
          uint32_t cnt = slice_count(lo, hi, st);
          uint32_t offset = cnt ? (uint32_t)lo : 0;
          return pyl_new_shared_view(vm, obj, offset, cnt, st, 0);
        }
        pyl_error(vm, EXC_TYPE, "Block indices must be integers or slices, not %s",
                  pyl_type_name(vm, key));
      }
      case T_BYTES: case T_BYTEARRAY: {  // 字节级索引：int → 0..255；slice → 同型
        if (v_as_int64(vm, key, &idx)) {
          uint32_t n = v_bl_len(obj);
          if (idx < 0) idx += (int64_t)n;
          if (idx < 0 || idx >= (int64_t)n)
            pyl_error(vm, EXC_INDEX, "index out of range");
          return pyl_int(vm, v_bl_data(obj)[idx]);
        }
        if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE)
          return slice_container(vm, obj, (Slice*)v_ptr(key));
        pyl_error(vm, EXC_TYPE, "%s indices must be integers or slices, not %s",
                  pyl_type_name(vm, obj), pyl_type_name(vm, key));
      }
      case T_MEMVIEW: {  // memoryview（本次轮）：CPython memory_item 同型
        MemView* m = mv_of(obj);
        mv_check_live(vm, m);
        if (m->ndim == 0) {  // 0 维： → 元素；... → 自身；其余 TypeError
          if (v_is_ptr(key) && v_ptr(key)->tt == T_TUPLE && ((Tuple*)v_ptr(key))->len == 0)
            return mv_unpack_one(vm, m->data, m->fmt, m->itemsize);
          if (mv_is_ellipsis(vm, key)) return obj;
          pyl_error(vm, EXC_TYPE, "invalid indexing of 0-dim memory");
        }
        if (v_as_int64(vm, key, &idx)) {
          if (m->ndim != 1)
            pyl_error(vm, EXC_NOT_IMPL, "multi-dimensional sub-views are not implemented");
          const uint8_t* p = mv_elem_ptr(vm, m, idx, 0);
          return mv_unpack_one(vm, p, m->fmt, m->itemsize);
        }
        if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
          // dim 0 切片 → 派生视图共享基（offset/stride 调整；ND 只动 dim 0——CPython init_slice 同）
          Slice* sl = (Slice*)v_ptr(key);
          int64_t lo, hi, st;
          slice_bounds(vm, (int64_t)mv_shape(m)[0], ::pyl::root_arg(vm, sl), &lo, &hi, &st);
          int64_t cnt = slice_count(lo, hi, st);
          int64_t shape64[64], strides64[64];
          int64_t rest = 1;
          for (int i = 0; i < m->ndim; i++) {
            shape64[i] = mv_shape(m)[i];
            strides64[i] = mv_strides(m)[i];
            if (i > 0) rest *= mv_shape(m)[i];
          }
          shape64[0] = cnt;
          // L-1：cnt==0（如 memoryview(b'')[::-1] 算出 lo=-1）不得按 lo 偏移——data-1 是越界指针算术 UB
          {
            int64_t sd = mv_strides(m)[0];
            __int128 ns = (__int128)sd * (__int128)st;
            if (ns > INT64_MAX || ns < INT64_MIN)
              pyl_error(vm, EXC_OVERFLOW, "memoryview slice stride overflow");
            strides64[0] = (int64_t)ns;
            const uint8_t* base = m->data;
            if (cnt != 0) {
              __int128 off = (__int128)sd * (__int128)lo;
              if (off > INT64_MAX || off < INT64_MIN)
                pyl_error(vm, EXC_OVERFLOW, "memoryview slice offset overflow");
              base += (int64_t)off;
            }
            return mv_derive(vm, m, base, (uint32_t)(cnt * rest), m->readonly, shape64, strides64);
          }
        }
        if (v_is_ptr(key) && v_ptr(key)->tt == T_TUPLE) {
          Tuple* tk = (Tuple*)v_ptr(key);
          bool all_int = true, any_slice = false;
          for (uint32_t i = 0; i < tk->len; i++) {
            if (v_is_ptr(tk->items[i]) && v_ptr(tk->items[i])->tt == T_SLICE) {
              any_slice = true;
              all_int = false;
            } else if (!v_is_int_kind(vm, tk->items[i])) {
              all_int = false;
            }
          }
          if (any_slice)
            pyl_error(vm, EXC_NOT_IMPL, "multi-dimensional slicing is not implemented");
          if (all_int) {
            if (tk->len < m->ndim)
              pyl_error(vm, EXC_NOT_IMPL, "sub-views are not implemented");
            if (tk->len > m->ndim)
              pyl_error(vm, EXC_TYPE, "cannot index %d-dimension view with %u-element tuple",
                        (int)m->ndim, tk->len);
            const uint8_t* p = m->data;
            for (uint32_t i = 0; i < tk->len; i++) {
              int64_t di;
              if (!v_as_int64(vm, tk->items[i], &di))
                pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
              p += mv_dim_offset(vm, m, di, (int)i);
            }
            return mv_unpack_one(vm, p, m->fmt, m->itemsize);
          }
          pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
        }
        pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
      }
      case T_PLUGIN: {  // v5：插件 getitem 钩子；*err=1 → KeyError（同 dict 文案）
        PluginObj* po = (PluginObj*)o;
        const pyl_obj_hooks* hk = po->hooks;
        if (!hk || !PYL_OBJ_HAS(hk, getitem) || !hk->getitem)
          pyl_error(vm, EXC_TYPE, "'%s' object is not subscriptable", pyl_type_name(vm, obj));
        Root<Value> lpk(RootLocalTag{}, vm, key);
        int err = 0;
        Value r = pyl_ext_hook_getitem(vm, po, key, &err);
        if (err) {
          Str* kr = pyl_repr(vm, key);
          pyl_error(vm, EXC_KEY, "%s", kr->data);
        }
        return r;
      }
      case T_INSTANCE: {
        Instance* in = (Instance*)o;
        Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_GETITEM));
        if (f == VAL_UNDEF)
          pyl_error(vm, EXC_TYPE, "'%s' object is not subscriptable", pyl_type_name(vm, obj));
        Value args[2] = {obj, key};
        return pyl_call(vm, f, args, 2);
      }
      case T_TYPE: {
        // 元类覆盖了 __getitem__
        {
          Type* mt = ((Type*)o)->meta ? ((Type*)o)->meta : vm.prim_types[PK_TYPE];
          if (mt != vm.prim_types[PK_TYPE]) {
            Value mf = type_find_attr(vm, mt, pyl_rstr(vm, RID_GETITEM));
            if (v_is_ptr(mf) && v_ptr(mf)->tt == T_FUNCTION) {
              Value margs[2] = {obj, key};
              return pyl_call(vm, mf, margs, 2);
            }
          }
        }
        // 类下标 C[key]：CPython 的 type.__getitem__ → 查类自身的 __class_getitem__（隐式类方法，类体里按普通函数定义、以 cls 为首参）。未定义报 "type 'C' is not subscriptable"（同文案）；内建类型（list[int] 等）的下标在 types 模块落地后由各自的原生 __class_getitem__ 接入
        Type* t = (Type*)o;
        Value f = type_find_attr(vm, t, pyl_str_c(vm, "__class_getitem__"));
        if (f == VAL_UNDEF)
          pyl_error(vm, EXC_TYPE, "type '%s' is not subscriptable", t->name ? t->name->data : "?");
        Value cargs[2] = {obj, key};
        if (v_is_ptr(f) && v_ptr(f)->tt == T_WRAPPER) {
          Wrapper* w = (Wrapper*)v_ptr(f);
          // 建类时普通函数已自动包成 classmethod（CPython 同）；classmethod 显式传 cls，staticmethod 不传
          return pyl_call(vm, w->a, cargs + (w->kind == W_STATICMETHOD ? 1 : 0), w->kind == W_STATICMETHOD ? 1 : 2);
        }
        return pyl_call(vm, f, cargs, 2);
      }
      default:
        pyl_error(vm, EXC_TYPE, "'%s' object is not subscriptable", pyl_type_name(vm, obj));
    }
  }
  pyl_error(vm, EXC_TYPE, "'%s' object is not subscriptable", pyl_type_name(vm, obj));
}

static void arr_assign_slice_impl(VM& vm, Value selfv, Slice* sl, Value val) {
  Root<Value> pa(vm, selfv);  // array 可搬：迭代/编码回调里会跑 GC，裸指针每轮重取
  Root<Slice> rsl(vm, sl);
  auto A = [&]() -> Array* { return (Array*)v_ptr(pa.get()); };
  uint8_t isz = arr_itemsize(A());
  if (!(v_is_ptr(val) && v_ptr(val)->tt == T_ARRAY && ((Array*)v_ptr(val))->tc == A()->tc)) {
    // 非 array 源：先物化——迭代器可重入（__iter__/__next__ 清空或改动 a），
    // 边界必须在物化后按当前长度重算，否则 (size - hi) 下溢成巨量 memmove。
    Root<List> src(vm, pyl_new_list(vm));
    IterGuard ig(vm, val);
    Value out;
    while (true) {
      if (!ig.next(&out)) break;
      list_push(vm, src, out);
    }
    int64_t lo, hi, st;
    slice_bounds(vm, (int64_t)A()->size, ::pyl::root_arg(vm, rsl.get()), &lo, &hi, &st);
    if (st == 1 && hi < lo) hi = lo;  // 同 list_assign_slice：空正向区间按插入处理
    if (st == 1) {
      int64_t n_old = hi - lo;
      int64_t need = (int64_t)A()->size - n_old + (int64_t)src->size;
      if (need < 0 || need > 0x7FFFFFFF) pyl_error(vm, EXC_OVERFLOW, "array size overflow");
      // 导出门禁：变长即拒绝（等长替换可过——与 resize 判定同口径）
      if (A()->exports && need != (int64_t)A()->size)
        pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
      arr_reserve(vm, A(), (uint32_t)need);
      memmove(A()->data + (size_t)(lo + (int64_t)src->size) * isz, A()->data + (size_t)hi * isz,
              (size_t)((int64_t)A()->size - hi) * isz);
      A()->size = (uint32_t)need;
      for (uint32_t i = 0; i < src->size; i++)
        arr_set_elem(vm, A(), (uint32_t)lo + i, src->items[i]);
      return;
    }
    // 步长切片：等长替换
    int64_t n = (int64_t)slice_count(lo, hi, st);
    if ((int64_t)src->size != n)
      pyl_error(vm, EXC_VALUE, "attempt to assign array of size %d to extended slice of size %d",
                (int)src->size, (int)n);
    for (int64_t k = 0; k < n; k++) {
      int64_t idx = lo + (int64_t)((__int128)k * (__int128)st);
      arr_set_elem(vm, A(), (uint32_t)idx, src->items[k]);
    }
    return;
  }
  // 同型 array 源：无用户代码，边界可先算
  Array* src = (Array*)v_ptr(val);
  int64_t lo, hi, st;
  slice_bounds(vm, (int64_t)A()->size, ::pyl::root_arg(vm, sl), &lo, &hi, &st);
  if (st == 1 && hi < lo) hi = lo;  // 同 list_assign_slice：空正向区间按插入处理
  if (st == 1) {
    int64_t n_old = hi - lo;
    int64_t need = (int64_t)A()->size - n_old + (int64_t)src->size;
    if (need < 0 || need > 0x7FFFFFFF) pyl_error(vm, EXC_OVERFLOW, "array size overflow");
    if (A()->exports && need != (int64_t)A()->size)
      pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
    arr_reserve(vm, A(), (uint32_t)need);
    memmove(A()->data + (size_t)(lo + (int64_t)src->size) * isz, A()->data + (size_t)hi * isz,
            (size_t)((int64_t)A()->size - hi) * isz);
    memmove(A()->data + (size_t)lo * isz, src->data, (size_t)src->size * isz);  // memmove：src==a 自赋值重叠安全
    A()->size = (uint32_t)need;
    return;
  }
  // 步长切片：等长替换（src==a 时先物化，否则边写边读会污染尚未读取的源元素）
  int64_t n = (int64_t)slice_count(lo, hi, st);
  if ((int64_t)src->size != n)
    pyl_error(vm, EXC_VALUE, "attempt to assign array of size %d to extended slice of size %d",
              (int)src->size, (int)n);
  if (src == A()) {
    // 自赋值物化：本作用域无 GC 安全点（arr_get_elem 只装箱数值、list_push 只扩容），无需挂根
    List* tmp = pyl_new_list(vm);
    for (uint32_t i = 0; i < src->size; i++) list_push(vm, tmp, arr_get_elem(vm, A(), i));
    for (int64_t k = 0; k < n; k++) {
      int64_t idx = lo + (int64_t)((__int128)k * (__int128)st);
      arr_set_elem(vm, A(), (uint32_t)idx, tmp->items[k]);
    }
    return;
  }
  for (int64_t k = 0; k < n; k++) {
    int64_t idx = lo + (int64_t)((__int128)k * (__int128)st);
    arr_set_elem(vm, A(), (uint32_t)idx, arr_get_elem(vm, src, (uint32_t)k));
  }
}

static void arr_del_slice_impl(VM& vm, Value selfv, Slice* sl) {
  Root<Value> pa(vm, selfv);  // array 可搬：slice_bounds 的 __index__ 可搬走接收者
  auto A = [&]() -> Array* { return (Array*)v_ptr(pa.get()); };
  int64_t lo, hi, st;
  slice_bounds(vm, (int64_t)A()->size, ::pyl::root_arg(vm, sl), &lo, &hi, &st);
  if (st == 1 && hi < lo) hi = lo;  // 空正向区间：无删除（否则 size -= (hi-lo) 反而变大）
  if (A()->exports)
    pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
  uint8_t isz = arr_itemsize(A());
  if (st == 1) {
    memmove(A()->data + (size_t)lo * isz, A()->data + (size_t)hi * isz,
            (size_t)((int64_t)A()->size - hi) * isz);
    A()->size = (uint32_t)((int64_t)A()->size - (hi - lo));
    return;
  }
  // 步长绝对值取无符号域：st == INT64_MIN 时 -st 是有符号溢出 UB；st > 0 时禁止 st + 1 溢出
  uint64_t ast = (st < 0) ? ((uint64_t)(-(st + 1)) + 1) : (uint64_t)st;
  uint32_t w = 0;
  for (int64_t i = 0; i < (int64_t)A()->size; i++) {
    bool sel = (st > 0) ? (i >= lo && i < hi && (i - lo) % st == 0)
                        : (i > hi && i <= lo && (uint64_t)(lo - i) % ast == 0);
    if (!sel) {
      if (w != (uint32_t)i)
        memcpy(A()->data + (size_t)w * isz, A()->data + (size_t)i * isz, isz);
      w++;
    }
  }
  A()->size = w;
}

void pyl_setitem(VM& vm, Value obj, Value key, Value v) {
  PYL_APICHECK_VALUE(vm, obj, "pyl_setitem.obj");
  PYL_APICHECK_VALUE(vm, key, "pyl_setitem.key");
  PYL_APICHECK_VALUE(vm, v, "pyl_setitem.v");
  if (v_is_mappingproxy(obj))
    pyl_error(vm, EXC_TYPE, "%s", MAPPINGPROXY_RO_MSG);  // 只读视图：不解包（解包即变成可写）
  if (v_is_ptr(obj)) {
    GCObject* o = v_ptr(obj);
    int64_t idx;
    if (o->tt == T_LIST) {
      Root<Value> po(vm, obj);
      List* l = (List*)v_ptr(po.get());
      if (v_as_int64(vm, key, &idx)) {
        l = (List*)v_ptr(po.get());  // __index__ 回调可能搬迁
        if (idx < 0) idx += l->size;
        if (idx < 0 || idx >= (int64_t)l->size)
          pyl_error(vm, EXC_INDEX, "list assignment index out of range");
        l->items[idx] = v;
        gc_barrier_chunk(vm, (GCObject*)l, (uint32_t)idx >> 6, v);
        return;
      }
      if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
        list_assign_slice(vm, (List*)v_ptr(po.get()), (Slice*)v_ptr(key), v);
        return;
      }
      pyl_error(vm, EXC_TYPE, "list indices must be integers, not %s", pyl_type_name(vm, key));
    }
    if (o->tt == T_ARRAY) {
      Root<Value> po(vm, obj);
      auto A = [&]() -> Array* { return (Array*)v_ptr(po.get()); };
      if (v_as_int64(vm, key, &idx)) {
        Array* a = A();  // __index__ 回调可能搬迁
        if (idx < 0) idx += a->size;
        if (idx < 0 || idx >= (int64_t)a->size)
          pyl_error(vm, EXC_INDEX, "array assignment index out of range");
        arr_set_elem(vm, A(), (uint32_t)idx, v);
        return;
      }
      if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
        arr_assign_slice_impl(vm, obj, (Slice*)v_ptr(key), v);
        return;
      }
      pyl_error(vm, EXC_TYPE, "array indices must be integers, not %s", pyl_type_name(vm, key));
    }
    if (o->tt == T_SHARED) {
      SharedObj* s = (SharedObj*)o;
      if (s->kind == SHARED_KIND_MAP) {
        pyl_thread_shared_map_set(vm, obj, key, v);
        return;
      }
      if (s->kind == SHARED_KIND_QUEUE)
        pyl_error(vm, EXC_TYPE, "thread_shared.Queue block is not subscriptable");
      Root<Value> lpk(RootLocalTag{}, vm, key), lpv(RootLocalTag{}, vm, v);
      if (v_as_int64(vm, key, &idx)) {
        if (idx < 0) idx += s->len;
        if (idx < 0 || idx >= (int64_t)s->len)
          pyl_error(vm, EXC_INDEX, "shared block assignment index out of range");
        if (s->kind == SHARED_KIND_BUFFER) {
          int64_t val;
          if (!v_as_int64(vm, v, &val))
            pyl_error(vm, EXC_TYPE, "an integer is required (got %s)", pyl_type_name(vm, v));
          if (val < 0 || val > 255)
            pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
          s->data[idx] = (uint8_t)val;
          return;
        }
        uint32_t itemsize = mv_itemsize_of(s->tc);
        mv_pack_one(vm, s->data + (size_t)idx * itemsize, s->tc, itemsize, v);
        return;
      }
      if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE && s->kind == SHARED_KIND_BUFFER) {
        int64_t lo, hi, st;
        slice_bounds(vm, (int64_t)s->len, ::pyl::root_arg(vm, (Slice*)v_ptr(key)), &lo, &hi, &st);
        uint32_t cnt = slice_count(lo, hi, st);
        const uint8_t* rdata = nullptr;
        uint32_t rlen = 0;
        if (!pyl_buffer_view(vm, v, &rdata, &rlen))
          pyl_error(vm, EXC_TYPE, "a bytes-like object is required, not '%s'",
                    pyl_type_name(vm, v));
        if (rlen != cnt)
          pyl_error(vm, EXC_VALUE, "shared buffer slice assignment size mismatch");
        if (st == 1)
          memmove(s->data + lo, rdata, (size_t)cnt);
        else {
          // 非单位步长时源/目标可重叠（如 buf[::-1] = buf.view()）：先拷快照再写入（M6）
          std::vector<uint8_t> snap(rdata, rdata + cnt);
          for (uint32_t i = 0; i < cnt; i++)
            s->data[lo + (int64_t)i * st] = snap[i];
        }
        return;
      }
      pyl_error(vm, EXC_TYPE, "'%s' object does not support item assignment",
                pyl_type_name(vm, obj));
    }
    if (o->tt == T_DICT) {
      dict_set(vm, ::pyl::root_arg(vm, (Dict*)o), key, v);
      return;
    }
    if (o->tt == T_BYTEARRAY) {
      Root<Value> po(vm, obj);
      if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
        bytearray_assign_slice(vm, obj, ::pyl::root_arg(vm, (Slice*)v_ptr(key)), v);
        return;
      }
      int64_t idx, val;  // int 下标写：值须 0..255（CPython 语义）
      if (v_as_int64(vm, key, &idx) && v_as_int64(vm, v, &val)) {
        ByteArray* bn = (ByteArray*)v_ptr(po.get());  // 两次 __index__ 都可能搬迁
        if (idx < 0) idx += bn->size;
        if (idx < 0 || idx >= (int64_t)bn->size)
          pyl_error(vm, EXC_INDEX, "bytearray index out of range");
        if (val < 0 || val > 255)
          pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
        bn->data[idx] = (uint8_t)val;
        return;
      }
      pyl_error(vm, EXC_TYPE, "'%s' object does not support item assignment",
                pyl_type_name(vm, obj));
    }
    if (o->tt == T_MEMVIEW) {  // memoryview（本次轮）：CPython memory_ass_sub 同型（检查顺序同）
      Root<Value> lpv(RootLocalTag{}, vm, v);  // 值/键的 __index__ 可重入并搬迁被写值
      MemView* m = (MemView*)o;
      mv_check_live(vm, m);
      if (m->readonly)  // 先于值检查（CPython 同序）
        pyl_error(vm, EXC_TYPE, "cannot modify read-only memory");
      if (m->ndim == 0) {  // 0 维：... 或 → 写单元素
        if (mv_is_ellipsis(vm, key) ||
            (v_is_ptr(key) && v_ptr(key)->tt == T_TUPLE && ((Tuple*)v_ptr(key))->len == 0)) {
          mv_setitem_pack(vm, obj, 0, v);
          return;
        }
        pyl_error(vm, EXC_TYPE, "invalid indexing of 0-dim memory");
      }
      if (v_is_ptr(key) && v_ptr(key)->tt == T_TUPLE) {
        Tuple* tk = (Tuple*)v_ptr(key);
        bool all_int = true, any_slice = false;
        for (uint32_t i = 0; i < tk->len; i++) {
          if (v_is_ptr(tk->items[i]) && v_ptr(tk->items[i])->tt == T_SLICE) {
            any_slice = true;
            all_int = false;
          } else if (!v_is_int_kind(vm, tk->items[i])) {
            all_int = false;
          }
        }
        if (any_slice)
          pyl_error(vm, EXC_NOT_IMPL,
                    "memoryview slice assignments are currently restricted to ndim = 1");
        if (all_int) {
          if (tk->len < m->ndim)
            pyl_error(vm, EXC_NOT_IMPL, "sub-views are not implemented");
          if (tk->len > m->ndim)
            pyl_error(vm, EXC_TYPE, "cannot index %d-dimension view with %u-element tuple",
                      (int)m->ndim, tk->len);
          Root<Value> lpm(RootLocalTag{}, vm, obj), lpk(RootLocalTag{}, vm, key);
          ptrdiff_t off = 0;
          for (uint32_t i = 0; i < ((Tuple*)v_ptr(key))->len; i++) {
            int64_t di;
            if (!v_as_int64(vm, ((Tuple*)v_ptr(key))->items[i], &di))
              pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
            off += mv_dim_offset(vm, (MemView*)v_ptr(obj), di, (int)i);
          }
          mv_setitem_pack(vm, obj, off, v);
          return;
        }
        pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
      }
      {
        Root<Value> lpm(RootLocalTag{}, vm, obj);  // key 的 __index__ 可搬迁视图
        if (v_as_int64(vm, key, &idx)) {
          m = (MemView*)v_ptr(obj);
          mv_check_live(vm, m);
          if (m->ndim != 1)
            pyl_error(vm, EXC_NOT_IMPL, "sub-views are not implemented");
          uint8_t* p = (uint8_t*)mv_elem_ptr(vm, m, idx, 0);
          mv_setitem_pack(vm, obj, p - m->data, v);
          return;
        }
      }
      if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE && m->ndim == 1) {
        // 1 维切片赋值：rvalue 须 buffer 且结构等价（格式/itemsize/ndim/shape[0]）
        Root<Value> lpm(RootLocalTag{}, vm, obj);  // slice 分量 __index__ 可搬迁视图
        Slice* sl = (Slice*)v_ptr(key);
        int64_t lo, hi, st;
        slice_bounds(vm, (int64_t)mv_shape(m)[0], ::pyl::root_arg(vm, sl), &lo, &hi, &st);
        m = (MemView*)v_ptr(obj);  // slice_bounds 内可搬迁
        mv_check_live(vm, m);
        int64_t cnt = slice_count(lo, hi, st);
        const uint8_t* rdata = nullptr;  // R12
        uint32_t rlen;
        int64_t rstride = 1;
        if (v_is_memview(v)) {
          MemView* rm = mv_of(v);
          mv_check_live(vm, rm);
          if (!(rm->contig & 1))
            pyl_error(vm, EXC_BUFFER, "memoryview: underlying buffer is not C-contiguous");
          if (rm->fmt != m->fmt || rm->itemsize != m->itemsize || rm->ndim != m->ndim ||
              mv_shape(rm)[0] != cnt)
            pyl_error(vm, EXC_VALUE,
                      "memoryview assignment: lvalue and rvalue have different structures");
          if (v_is_ptr(rm->owner) && rm->owner == m->owner) {  // 同基：先物化（防自拷覆盖）。
            // 物化后到拷贝循环之间无收集点（memcpy/报错异常）——无需 pin（R14 核实）
            uint64_t total = (uint64_t)rm->len * rm->itemsize;
            if (total > 0xFFFFFFFFull)
              pyl_error(vm, EXC_OVERFLOW, "memoryview assignment too large");
            Bytes* tb = (Bytes*)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (size_t)total);
            for (uint32_t i2 = 0; i2 < rm->len; i2++)
              memcpy(tb->data + (size_t)i2 * rm->itemsize, mv_elem1(rm, (int64_t)i2), rm->itemsize);
            tb->len = (uint32_t)total;
            tb->hash = 0;
            rdata = (const uint8_t*)tb->data;
            rstride = rm->itemsize;  // 物化区按元素紧排：跨步 = itemsize（旧版恒 1 → 多字节型错位读）
          } else {
            rdata = rm->data;
            rstride = mv_strides(rm)[0];
          }
          rlen = rm->len;
        } else if (v_is_byteslike(v)) {
          rlen = v_bl_len(v);
          rdata = v_bl_data(v);
          if (m->fmt != 'B' || m->itemsize != 1 || rlen != (uint32_t)cnt)
            pyl_error(vm, EXC_VALUE,
                      "memoryview assignment: lvalue and rvalue have different structures");
          if (v == m->owner && (st != 1 || mv_strides(m)[0] != 1)) {  // 同基 bytearray 跨步/倒序赋值：先物化防自拷覆盖
            Bytes* tb = (Bytes*)gc_alloc(vm, T_BYTES, sizeof(Bytes) + rlen);
            memcpy(tb->data, rdata, rlen);
            tb->len = rlen;
            tb->hash = 0;
            rdata = (const uint8_t*)tb->data;
          }
        } else {
          pyl_error(vm, EXC_TYPE, "a bytes-like object is required, not '%s'",
                    pyl_type_name(vm, v));
        }
        (void)rlen;
        if (st == 1 && m->itemsize == 1 && rstride == 1 && (m->contig & 1) &&
            mv_strides(m)[0] == 1) {  // 双侧连续且正向：整段 memmove（重叠安全）
          memmove((uint8_t*)m->data + lo, rdata, (size_t)cnt);
        } else {
          for (int64_t i = 0; i < cnt; i++)
            memcpy((uint8_t*)m->data + mv_strides(m)[0] * (lo + i * st), rdata + rstride * i,
                   m->itemsize);
        }
        return;
      }
      if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE && m->ndim != 1)
        pyl_error(vm, EXC_NOT_IMPL,
                  "memoryview slice assignments are currently restricted to ndim = 1");
      pyl_error(vm, EXC_TYPE, "memoryview: invalid slice key");
    }
    if (o->tt == T_INSTANCE) {
      Instance* in = (Instance*)o;
      Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_SETITEM));
      if (f == VAL_UNDEF)
        pyl_error(vm, EXC_TYPE, "'%s' object does not support item assignment", pyl_type_name(vm, obj));
      Value args[3] = {obj, key, v};
      pyl_call(vm, f, args, 3);
      return;
    }
  }
  pyl_error(vm, EXC_TYPE, "'%s' object does not support item assignment", pyl_type_name(vm, obj));
}

void pyl_delitem(VM& vm, Value obj, Value key) {
  if (v_is_mappingproxy(obj))
    pyl_error(vm, EXC_TYPE, "%s", "'mappingproxy' object does not support item deletion");
  if (v_is_ptr(obj)) {
    GCObject* o = v_ptr(obj);
    if (o->tt == T_LIST) {
      Root<Value> po(vm, obj);
      List* l = (List*)v_ptr(po.get());
      int64_t idx;
      if (v_as_int64(vm, key, &idx)) {
        l = (List*)v_ptr(po.get());  // __index__ 回调可能搬迁
        if (idx < 0) idx += l->size;
        if (idx < 0 || idx >= (int64_t)l->size)
          pyl_error(vm, EXC_INDEX, "list assignment index out of range");
        memmove(l->items + idx, l->items + idx + 1, (l->size - (uint32_t)idx - 1) * sizeof(Value));
        l->size--;
        gc_barrier_holder(vm, (GCObject*)l);  // 尾段移位：全块标脏
        return;
      }
      if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
        list_del_slice(vm, (List*)v_ptr(po.get()), (Slice*)v_ptr(key));
        return;
      }
      pyl_error(vm, EXC_TYPE, "list indices must be integers, not %s", pyl_type_name(vm, key));
    }
    if (o->tt == T_BYTEARRAY) {
      Root<Value> po(vm, obj);  // bytearray 可搬：v_as_int64 可跑 __index__
      ByteArray* b = (ByteArray*)v_ptr(po.get());
      int64_t idx;
      if (v_as_int64(vm, key, &idx)) {
        b = (ByteArray*)v_ptr(po.get());  // __index__ 回调可能搬迁
        if (idx < 0) idx += b->size;
        if (idx < 0 || idx >= (int64_t)b->size)
          pyl_error(vm, EXC_INDEX, "bytearray index out of range");
        bytearray_check_resize(vm, b);  // 本轮：删一字节=变长（导出期禁）
        memmove(b->data + idx, b->data + idx + 1, b->size - (uint32_t)idx - 1);
        b->size--;
        return;
      }
      if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
        bytearray_del_slice(vm, obj, (Slice*)v_ptr(key));
        return;
      }
      pyl_error(vm, EXC_TYPE, "bytearray indices must be integers, not %s",
                pyl_type_name(vm, key));
    }
    if (o->tt == T_ARRAY) {
      Root<Value> po(vm, obj);  // array 可搬：v_as_int64 可跑 __index__
      auto A = [&]() -> Array* { return (Array*)v_ptr(po.get()); };
      int64_t idx;
      if (v_as_int64(vm, key, &idx)) {
        Array* a = A();
        if (idx < 0) idx += a->size;
        if (idx < 0 || idx >= (int64_t)a->size)
          pyl_error(vm, EXC_INDEX, "array index out of range");
        if (a->exports)
          pyl_error(vm, EXC_BUFFER, "Existing exports of data: object cannot be re-sized");
        uint8_t isz = arr_itemsize(a);
        memmove(a->data + (size_t)idx * isz, a->data + (size_t)(idx + 1) * isz,
                (size_t)((int64_t)a->size - idx - 1) * isz);
        a->size--;
        return;
      }
      if (v_is_ptr(key) && v_ptr(key)->tt == T_SLICE) {
        arr_del_slice_impl(vm, obj, (Slice*)v_ptr(key));
        return;
      }
      pyl_error(vm, EXC_TYPE, "array indices must be integers, not %s", pyl_type_name(vm, key));
    }
    if (o->tt == T_SHARED) {
      SharedObj* s = (SharedObj*)o;
      if (s->kind == SHARED_KIND_MAP) {
        if (!pyl_thread_shared_map_del(vm, obj, key)) {
          Str* r = pyl_repr(vm, key);
          pyl_error(vm, EXC_KEY, "%s", r->data);
        }
        return;
      }
      pyl_error(vm, EXC_TYPE, "cannot delete from a non-map Block");
    }
    if (o->tt == T_MEMVIEW)  // 视图不可删元素（CPython memory_ass_sub 同款文案）
      pyl_error(vm, EXC_TYPE, "cannot delete memory");
    if (o->tt == T_DICT) {
      Root<Value> lpk(RootLocalTag{}, vm, key);
      if (dict_del(vm, ::pyl::root_arg(vm, (Dict*)o), key)) return;
      Str* r = pyl_repr(vm, key);
      pyl_error(vm, EXC_KEY, "%s", r->data);
    }
    if (o->tt == T_INSTANCE) {
      Instance* in = (Instance*)o;
      Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_DELITEM));
      if (f != VAL_UNDEF) {
        Value args[2] = {obj, key};
        pyl_call(vm, f, args, 2);
        return;
      }
    }
  }
  pyl_error(vm, EXC_TYPE, "'%s' object doesn't support item deletion", pyl_type_name(vm, obj));
}

// ---------------- truthy / len / contains ----
bool pyl_truthy(VM& vm, Value v) {
  if (!v_is_ptr(v)) return v_truthy_raw(v);
  GCObject* o = v_ptr(v);
  switch (o->tt) {
    case T_LIST: return ((List*)o)->size != 0;
    case T_DICT: return ((Dict*)o)->elive != 0;
    case T_SET: return ((Set*)o)->items->elive != 0;
    case T_RANGE: return range_count((Range*)o) != 0;
    case T_DICTVIEW: return ((DictView*)o)->d->elive != 0;
    case T_MAPPINGPROXY: return ((MappingProxy*)o)->d->elive != 0;
    case T_TUPLE: return ((Tuple*)o)->len != 0;
    case T_STR: return ((Str*)o)->len != 0;
    case T_BYTES: return ((Bytes*)o)->len != 0;
    case T_U32STR: return ((U32Str*)o)->len != 0;
    case T_BYTEARRAY: return ((ByteArray*)o)->size != 0;
    case T_ARRAY: return ((Array*)o)->size != 0;
    case T_SHARED: {
      SharedObj* s = (SharedObj*)o;
      if (s->kind == SHARED_KIND_MAP) return pyl_thread_shared_map_count(s) != 0;
      return s->len != 0;
    }
    case T_MEMVIEW: {
      MemView* m = (MemView*)o;
      mv_check_live(vm, m);
      if (m->ndim == 0) pyl_error(vm, EXC_TYPE, "0-dim memory has no length");
      return mv_shape(m)[0] != 0;
    }
    case T_DECIMAL: return dec_truthy((Decimal*)o);
    case T_PLUGIN: {  // v5：有 len 钩子 → len != 0；无钩子 → 恒真（v4 行为）
      PluginObj* po = (PluginObj*)o;
      const pyl_obj_hooks* hk = po->hooks;
      if (hk && PYL_OBJ_HAS(hk, len) && hk->len) {
        int err = 0;
        int64_t n = pyl_ext_hook_len(vm, po, &err);
        if (err) pyl_error(vm, EXC_TYPE, "object of type '%s' has no len()", pyl_type_name(vm, v));
        return n != 0;
      }
      return true;
    }
    case T_INSTANCE: {
      Instance* in = (Instance*)o;
      Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_BOOL));
      if (f != VAL_UNDEF) {
        // 传不钉：v 只作为实参传出，调用后不再解引用——无需 pin
        return v_truthy_raw(pyl_call(vm, f, &v, 1));
      }
      f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_LEN));
      if (f != VAL_UNDEF) {
        Value r = pyl_call(vm, f, &v, 1);  // 传不钉：同上
        int64_t n;
        if (v_as_int64(vm, r, &n)) {
          if (n < 0) pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
          return n != 0;
        }
        if (v_is_bigint(r)) {
          if (((BigInt*)v_ptr(r))->neg) pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
          pyl_error(vm, EXC_OVERFLOW, "cannot fit 'int' into an index-sized integer");
        }
        pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer",
                  pyl_type_name(vm, r));
      }
      return true;
    }
    default: return true;
  }
}

uint64_t pyl_len(VM& vm, Value v) {
  if (v_is_ptr(v)) {
    GCObject* o = v_ptr(v);
    switch (o->tt) {
      case T_STR: return pyl_str_cplen_vm(vm, (Str*)o);
      case T_U32STR: return ((U32Str*)o)->len;
      case T_BYTES: return ((Bytes*)o)->len;      // 字节数（str 为码点数——语义域分离）
      case T_BYTEARRAY: return ((ByteArray*)o)->size;
      case T_ARRAY: return ((Array*)o)->size;
      case T_SHARED: {
        SharedObj* s = (SharedObj*)o;
        if (s->kind == SHARED_KIND_MAP) return pyl_thread_shared_map_count(s);
        return s->len;
      }
      case T_LIST: return ((List*)o)->size;
      case T_DICT: return ((Dict*)o)->elive;
      case T_TUPLE: return ((Tuple*)o)->len;
      case T_RANGE: return range_count((Range*)o);
      case T_SET: return ((Set*)o)->items->elive;
      case T_DICTVIEW: return ((DictView*)o)->d->elive;
      case T_MAPPINGPROXY: return ((MappingProxy*)o)->d->elive;  // 转发底层字典
      case T_MEMVIEW: {  // shape[0]（ND 也不报错——CPython memory_length 同）
        MemView* m = (MemView*)o;
        mv_check_live(vm, m);
        if (m->ndim == 0) pyl_error(vm, EXC_TYPE, "0-dim memory has no length");
        return (uint64_t)mv_shape(m)[0];
      }
      case T_PLUGIN: {  // v5：len 钩子；无钩子 → 落尾部 TypeError
        PluginObj* po = (PluginObj*)o;
        const pyl_obj_hooks* hk = po->hooks;
        if (hk && PYL_OBJ_HAS(hk, len) && hk->len) {
          int err = 0;
          int64_t n = pyl_ext_hook_len(vm, po, &err);
          if (!err) {
            if (n < 0) pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
            return (uint64_t)n;
          }
        }
        break;
      }
      case T_TYPE: {
        // len(类) 走 type(类).__len__ 同型（EnumMeta.__len__ 计成员数）
        Type* t = (Type*)o;
        if (t->meta && t->meta != t) {
          Value f = type_find_attr(vm, t->meta, pyl_rstr(vm, RID_LEN));
          if (f != VAL_UNDEF) {
            Value args[1] = {v};  // 传不钉：v 只作实参传出
            Value r = pyl_call(vm, f, args, 1);
            int64_t n;
            if (v_as_int64(vm, r, &n)) {
              if (n < 0) pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
              return (uint64_t)n;
            }
            if (v_is_bigint(r)) {
              if (((BigInt*)v_ptr(r))->neg) pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
              pyl_error(vm, EXC_OVERFLOW, "cannot fit 'int' into an index-sized integer");
            }
            pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, r));
          }
        }
        break;
      }
      case T_INSTANCE: {
        Instance* in = (Instance*)o;
        Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_LEN));
        if (f != VAL_UNDEF) {
          // 传不钉：v 只作为实参传出
          Value r = pyl_call(vm, f, &v, 1);
          int64_t n;
          if (v_as_int64(vm, r, &n)) {
            if (n < 0) pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
            return (uint64_t)n;
          }
          if (v_is_bigint(r)) {
            if (((BigInt*)v_ptr(r))->neg) pyl_error(vm, EXC_VALUE, "__len__() should return >= 0");
            pyl_error(vm, EXC_OVERFLOW, "cannot fit 'int' into an index-sized integer");
          }
          pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer", pyl_type_name(vm, r));
        }
        break;
      }
      default: break;
    }
  }
  pyl_error(vm, EXC_TYPE, "object of type '%s' has no len()", pyl_type_name(vm, v));
}

bool pyl_contains(VM& vm, Value item, Value container) {
  PYL_APICHECK_VALUE(vm, item, "pyl_contains.item");
  PYL_APICHECK_VALUE(vm, container, "pyl_contains.container");
  Root<Value> lp_item(RootLocalTag{}, vm, item), lp_cont(RootLocalTag{}, vm, container);
  if (v_is_ptr(container)) {
    GCObject* o = v_ptr(container);
    switch (o->tt) {
      case T_SHARED: {
        SharedObj* s = (SharedObj*)o;
        if (s->kind == SHARED_KIND_MAP)
          return pyl_thread_shared_map_contains(vm, container, item);
        break;
      }
      case T_DICT: {
        Value out;
        return dict_get(vm, ::pyl::root_arg(vm, (Dict*)o), item, &out);
      }
      case T_SET:
        return set_has(vm, ::pyl::root_arg(vm, (Set*)o), item);
      case T_MAPPINGPROXY: {  // 键含：同 T_DICT
        Value out;
        return dict_get(vm, ::pyl::root_arg(vm, ((MappingProxy*)o)->d), item, &out);
      }
      case T_DICTVIEW: {
        // keys: 键含；values/items: 值/对 相等线性扫
        DictView* v = (DictView*)o;
        if (v->kind == 0) {
          Value out;
          return dict_get(vm, ::pyl::root_arg(vm, v->d), item, &out);
        }
        if (v->kind == 1) {
          Root<Value> pe(vm, VAL_NONE);
          for (uint32_t i = 0; ; i++) {
            v = (DictView*)v_ptr(container);
            if (!v->d->entries || i >= v->d->esize) break;
            if (v->d->entries[i].k == VAL_UNDEF) continue;
            Value ev = v->d->entries[i].v;
            pe.rebind(ev);
            if (pyl_eq(vm, ev, item)) return true;
          }
          return false;
        }
        // items：item 需为 (k, v) 二元组；按键 O(1) 查找后比值（旧版线性扫全表 → O(N)）
        if (!(v_is_ptr(item) && v_ptr(item)->tt == T_TUPLE && ((Tuple*)v_ptr(item))->len == 2))
          return false;
        Tuple* t = (Tuple*)v_ptr(item);
        Value out;
        if (!dict_get(vm, ::pyl::root_arg(vm, v->d), t->items[0], &out)) return false;
        Root<Value> po(vm, out);
        t = (Tuple*)v_ptr(item);
        return pyl_eq(vm, po.get(), t->items[1]);
      }
      case T_LIST: {
        List* l = (List*)o;
        // pyl_eq 可跑用户 __eq__（可能 clear 本表并触发 GC）：元素先拷出钉住再比较；
        // 容器本身也可能被搬迁，每轮从根槽重取。
        Root<Value> pc(vm, container), pe(vm, VAL_NONE);
        for (uint32_t i = 0;; i++) {  // nogc: 每轮只产出布尔（pyl_eq），本轮不产根
          l = (List*)v_ptr(pc.get());
          if (i >= l->size) break;
          Value e = l->items[i];
          pe.rebind(e);
          if (pyl_eq(vm, e, item)) return true;
        }
        return false;
      }
      case T_TUPLE: {
        Root<Value> pc(vm, container);
        for (uint32_t i = 0;; i++) {  // nogc: 同上
          Tuple* t = (Tuple*)v_ptr(pc.get());
          if (i >= t->len) break;
          if (pyl_eq(vm, t->items[i], item)) return true;
        }
        return false;
      }
      case T_STR: {
        if (v_is_u32str(item))
          return u32str_in_str((Str*)o, (U32Str*)v_ptr(item));
        if (!(v_is_ptr(item) && v_ptr(item)->tt == T_STR))
          pyl_error(vm, EXC_TYPE, "'in <string>' requires string as left operand, not %s", pyl_type_name(vm, item));
        Str* hay = (Str*)o, * ne = (Str*)v_ptr(item);
        if (ne->len == 0) return true;
        if (ne->len > hay->len) return false;
        return strfind::fastsearch(hay->data, (int64_t)hay->len, ne->data,
                                   (int64_t)ne->len, INT64_MAX,
                                   strfind::FAST_SEARCH) >= 0;
      }
      case T_U32STR: {
        U32Str* hay = (U32Str*)o;
        if (v_is_ptr(item) && v_ptr(item)->tt == T_STR)
          return u32str_contains_strneedle(vm, hay, (Str*)v_ptr(item));
        if (v_is_u32str(item))
          return u32str_contains(hay, ((U32Str*)v_ptr(item))->data, ((U32Str*)v_ptr(item))->len);
        pyl_error(vm, EXC_TYPE, "'in <u32str>' requires str or u32str as left operand, not %s",
                  pyl_type_name(vm, item));
      }
      case T_BYTES: case T_BYTEARRAY: {  // bytes 族：int=字节值成员 / bytes 族=子序列
        if (v_is_int_kind(vm, item)) {
          // 范围校验：此前 v_as_int64 的返回值被忽略——item 是BigInt 时 bv 未初始化就被读
          int64_t bv;
          if (!v_as_int64(vm, item, &bv) || bv < 0 || bv > 255)
            pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
          uint8_t needle = (uint8_t)bv;
          return strfind::find_char((const char*)v_bl_data(container),
                                    (int64_t)v_bl_len(container), (char)needle) >= 0;
        }
        if (!v_is_byteslike(item))
          pyl_error(vm, EXC_TYPE, "'in <bytes>' requires bytes-like object as left operand, not %s",
                    pyl_type_name(vm, item));
        uint32_t hn = v_bl_len(container);
        uint32_t nn = v_bl_len(item);
        if (nn == 0) return true;
        if (nn > hn) return false;
        return strfind::fastsearch((const char*)v_bl_data(container), (int64_t)hn,
                                   (const char*)v_bl_data(item), (int64_t)nn, INT64_MAX,
                                   strfind::FAST_SEARCH) >= 0;
      }
      case T_RANGE: {
        int64_t i;
        if (!v_as_int64(vm, item, &i))
          pyl_error(vm, EXC_TYPE, "'in <range>' requires integer as left operand, not %s", pyl_type_name(vm, item));
        Range* r = (Range*)v_ptr(container);  // item 的 __index__ 可搬迁 Range
        if (r->step > 0) {
          if (i < r->start || i >= r->stop) return false;
          return ((__int128)i - (__int128)r->start) % (__int128)r->step == 0;
        }
        if (i > r->start || i <= r->stop) return false;
        return ((__int128)r->start - (__int128)i) % (-(__int128)r->step) == 0;
      }
      case T_ARRAY: {
        for (uint32_t i = 0; ; i++) {
          Array* a = (Array*)v_ptr(container);
          if (i >= a->size) break;
          if (arr_elem_eq(vm, ::pyl::root_arg<Array>(vm, a), i, item)) return true;
        }
        return false;
      }
      case T_TYPE: {
        // CPython (cls, member) 同型；NotImplemented/无钩子回落迭代（经元类 __iter__）
        Type* t = (Type*)o;
        if (t->meta && t->meta != t) {
          Value f = type_find_attr(vm, t->meta, pyl_rstr(vm, RID_CONTAINS));
          if (f != VAL_UNDEF) {
            Value args[2] = {container, item};  // 传不钉：双侧只作实参传出
            Value r = pyl_call(vm, f, args, 2);
            if (!v_is_notimpl(vm, r)) return v_truthy_raw(r);
          }
        }
        break;  // 回落到迭代
      }
      case T_PLUGIN: {  // v5：contains 钩子；无钩子回落迭代（同实例语义）
        PluginObj* po = (PluginObj*)o;
        const pyl_obj_hooks* hk = po->hooks;
        if (hk && PYL_OBJ_HAS(hk, contains) && hk->contains) {
          int err = 0;
          int r = pyl_ext_hook_contains(vm, po, item, &err);
          if (err)
            pyl_error(vm, EXC_TYPE, "argument of type '%s' is not iterable", pyl_type_name(vm, container));
          return r != 0;
        }
        break;  // 回落到迭代
      }
      case T_INSTANCE: {
        Instance* in = (Instance*)o;
        Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_CONTAINS));
        if (f != VAL_UNDEF) {
          Value args[2] = {container, item};
          // 传不钉：双侧操作数只作为实参传出，调用后不再解引用——无需 pin
          Value r = pyl_call(vm, f, args, 2);
          if (!v_is_notimpl(vm, r)) return v_truthy_raw(r);  // NotImplemented：回落迭代（CPython 同）
        }
        break;  // 回退到迭代
      }
      default: break;
    }
  }
  // 回退：迭代逐个比较（迭代器与元素跨 pyl_eq/__eq__ 脚本调用，挂根防回收）L3 守卫化（余量迁移轮②）：IterGuard 双根（元素槽逐迭代刷新）
  IterGuard ig(vm, container);
  Value out;
  while (true) {
    if (!ig.next(&out)) break;
    if (pyl_eq(vm, out, item)) return true;
  }
  return false;
}

// ---------------- 迭代协议 ----
Value pyl_getiter(VM& vm, Value v) {
  PYL_APICHECK_VALUE(vm, v, "pyl_getiter");
  // mappingproxy 迭代 = 迭代底层字典的键：迭代器直接持字典（src 是 GC 标记的根，迭代期间字典存活；gen 取字典的，增删失效语义与 dict 一致）
  if (v_is_mappingproxy(v)) v = mp_unwrap(v);
  if (v_is_ptr(v)) {
    GCObject* o = v_ptr(v);
    switch (o->tt) {
      case T_ITER: return v;
      case T_NATITER: return v;
      case T_LIST: case T_TUPLE: case T_DICT: case T_STR: case T_RANGE:
      case T_BYTES: case T_BYTEARRAY: case T_U32STR: {  // bytes 族迭代产 int（0..255，CPython 语义）
        Iter* it = (Iter*)gc_alloc(vm, T_ITER, sizeof(Iter));
        it->src = v; it->pos = 0;
        it->gen = (o->tt == T_DICT) ? ((Dict*)o)->gen : 0;
        gc_barrier(vm, (GCObject*)it, it->src);  // OLD 迭代器 → 幼年源容器（审计-11 C2）
        return v_ptrv(it);
      }
      case T_ARRAY: {
        Iter* it = (Iter*)gc_alloc(vm, T_ITER, sizeof(Iter));
        it->src = v; it->pos = 0;
        it->gen = 0;
        gc_barrier(vm, (GCObject*)it, it->src);
        return v_ptrv(it);
      }
      case T_SET: {  // 直接迭代内部键表：与 dict 迭代失效语义一致（增删即失效）
        Set* s = (Set*)o;
        Iter* it = (Iter*)gc_alloc(vm, T_ITER, sizeof(Iter));
        it->src = v_ptrv(s->items);
        it->pos = 0;
        it->gen = s->items->gen;
        gc_barrier(vm, (GCObject*)it, it->src);
        return v_ptrv(it);
      }
      case T_DICTVIEW: {  // 视图迭代：持视图（GC 经视图标记源字典）
        DictView* v = (DictView*)o;
        Iter* it = (Iter*)gc_alloc(vm, T_ITER, sizeof(Iter));
        it->src = v_ptrv(v);
        it->pos = 0;
        it->gen = v->d->gen;
        gc_barrier(vm, (GCObject*)it, it->src);
        return v_ptrv(it);
      }
      case T_FILE:    // 文件即自身迭代器（耗尽语义同 Python）
      case T_COROUTINE: return v;  // 生成器即迭代器
      case T_CSVREADER: return v;
      case T_MEMVIEW: {  // 视图迭代（本次轮）：released/0 维/ND/不支持格式 → iter 时报
        MemView* m = (MemView*)v_ptr(v);
        mv_check_live(vm, m);
        if (m->ndim == 0) pyl_error(vm, EXC_TYPE, "invalid indexing of 0-dim memory");
        if (m->ndim > 1)
          pyl_error(vm, EXC_NOT_IMPL, "multi-dimensional sub-views are not implemented");
        if (!mv_itemsize_of(m->fmt))
          pyl_error(vm, EXC_NOT_IMPL, "memoryview: unsupported format %c", (char)m->fmt);
        Iter* it = (Iter*)gc_alloc(vm, T_ITER, sizeof(Iter));
        it->src = v;  // 持视图值（GC 经 Iter 标记视图 → 视图标记基对象）
        it->pos = 0;
        it->gen = 0;
        gc_barrier(vm, (GCObject*)it, it->src);  // OLD 迭代器 → 幼年视图
        return v_ptrv(it);
      }
      case T_INSTANCE: {
        Instance* in = (Instance*)o;
        Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_ITER));
        if (f != VAL_UNDEF) {
          // 传不钉：v 只作为实参传出，调用后只看返回值 r——无需 pin（v 仅存调用方 C 局部的宿主直调面同样成立；容器支线零开销）
          Value r = pyl_call(vm, f, &v, 1);
          if (v_is_ptr(r)) {
            uint8_t rt = v_ptr(r)->tt;
            // 与 T_TYPE 分支统一迭代器判定（M19）：natiter/file/csvreader/memview 均合法；
            // T_INSTANCE/T_MEMVIEW 的 __next__ 校验交给 pyl_iternext。
            if (rt == T_ITER || rt == T_NATITER || rt == T_COROUTINE || rt == T_FILE ||
                rt == T_CSVREADER || rt == T_INSTANCE || rt == T_MEMVIEW)
              return r;
          }
          pyl_error(vm, EXC_TYPE, "__iter__ returned non-iterator of type '%s'", pyl_type_name(vm, r));
        }
        // 无 __iter__ 但有 __next__：自身即迭代器（宽松处理）
        Value n = type_find_attr(vm, in->type, pyl_rstr(vm, RID_NEXT));
        if (n != VAL_UNDEF) return v;
        break;
      }
      case T_PLUGIN: {  // v5：iter 钩子——1/*out 为迭代器值（PYL_UNDEF → 自身即迭代器）；0 → 自身
        PluginObj* po = (PluginObj*)o;
        const pyl_obj_hooks* hk = po->hooks;
        if (!hk || !PYL_OBJ_HAS(hk, iter) || !hk->iter) break;  // → 不可迭代
        Value itv = VAL_UNDEF;
        int rc = pyl_ext_hook_iter(vm, po, &itv);
        if (rc == 0 || itv == VAL_UNDEF) return v;
        return itv;
      }
      case T_TYPE: {
        // iter(类) 走 type(类).__iter__ 同型
        Type* t = (Type*)o;
        if (t->meta && t->meta != t) {
          Value f = type_find_attr(vm, t->meta, pyl_rstr(vm, RID_ITER));
          if (f != VAL_UNDEF) {
            Value args[1] = {v};
            Value r = pyl_call(vm, f, args, 1);  // 传不钉：v 只作实参传出
            bool ok = false;
            if (v_is_ptr(r)) {
              uint8_t rt = v_ptr(r)->tt;
              if (rt == T_ITER || rt == T_NATITER || rt == T_COROUTINE || rt == T_FILE ||
                  rt == T_CSVREADER || rt == T_INSTANCE || rt == T_MEMVIEW)
                ok = true;
            }
            if (ok) return r;
            pyl_error(vm, EXC_TYPE, "__iter__ returned non-iterator of type '%s'", pyl_type_name(vm, r));
          }
        }
        pyl_error(vm, EXC_TYPE, "'%s' object is not iterable", pyl_type_name(vm, v));
      }
      default: break;
    }
  }
  pyl_error(vm, EXC_TYPE, "'%s' object is not iterable", pyl_type_name(vm, v));
}

// 内建迭代器前进（list/tuple/str/dict/range）
static bool iter_builtin_next(VM& vm, Iter* it, Value* out) {
  if (!v_is_ptr(it->src)) return false;
  GCObject* o = v_ptr(it->src);
  switch (o->tt) {
    case T_LIST: {
      List* l = (List*)o;
      if (it->pos >= (int64_t)l->size) return false;
      *out = l->items[it->pos++];
      return true;
    }
    case T_TUPLE: {
      Tuple* t = (Tuple*)o;
      if (it->pos >= (int64_t)t->len) return false;
      *out = t->items[it->pos++];
      return true;
    }
    case T_STR: {
      Str* s = (Str*)o;
      if (it->pos >= (int64_t)s->len) return false;
      const char* p = s->data + it->pos, * e = s->data + s->len;
      uint32_t adv;
      utf8_decode(p, e, &adv);
      *out = v_ptrv(pyl_str_new(vm, p, adv, false));
      it->pos += adv;
      return true;
    }
    case T_U32STR: {
      U32Str* u = (U32Str*)o;
      if (it->pos >= (int64_t)u->len) return false;
      *out = v_ptrv(pyl_u32str_char(vm, u->data[it->pos]));  // 0..127 走缓存
      it->pos += 1;
      return true;
    }
    case T_BYTES: case T_BYTEARRAY: {  // 逐字节产 int
      uint32_t n = v_bl_len(it->src);
      if (it->pos >= (int64_t)n) return false;
      *out = pyl_int(vm, v_bl_data(it->src)[it->pos++]);
      return true;
    }
    case T_MEMVIEW: {  // 视图逐元素（按 fmt 解包；release 后下一轮 ValueError——CPython 同）
      MemView* m = (MemView*)v_ptr(it->src);
      mv_check_live(vm, m);
      if (it->pos >= (int64_t)m->len) return false;
      *out = mv_unpack_one(vm, mv_elem1(m, it->pos), m->fmt, m->itemsize);
      it->pos++;
      return true;
    }
    case T_DICT: {
      Dict* d = (Dict*)o;
      if (d->gen != it->gen)
        pyl_error(vm, EXC_RUNTIME, "dictionary changed size during iteration");
      while (it->pos < (int64_t)d->esize) {
        Entry& e = d->entries[it->pos++];
        if (e.k != VAL_UNDEF) { *out = e.k; return true; }
      }
      return false;
    }
    case T_DICTVIEW: {  // 视图迭代（keys/values/items）；src 即视图对象
      DictView* v = (DictView*)v_ptr(it->src);
      Dict* d = v->d;
      if (d->gen != it->gen)
        pyl_error(vm, EXC_RUNTIME, "dictionary changed size during iteration");
      while (it->pos < (int64_t)d->esize) {
        Entry& e = d->entries[it->pos++];
        if (e.k == VAL_UNDEF) continue;
        if (v->kind == 0) {
          *out = e.k;
        } else if (v->kind == 1) {
          *out = e.v;
        } else {
          Value kv[2] = {e.k, e.v};
          *out = v_ptrv(pyl_new_tuple(vm, kv, 2));
        }
        return true;
      }
      return false;
    }
    case T_RANGE: {
      Range* r = (Range*)o;
      uint64_t cnt = range_count(r);
      if ((uint64_t)it->pos >= cnt) return false;
      // pos*step 的中间积可越 int64（元素本身仍在 [start, stop) 内）——同 pyl_getitem 的 T_RANGE 走 __int128
      *out = pyl_int(vm, (int64_t)((__int128)r->start + (__int128)it->pos * (__int128)r->step));
      it->pos += 1;
      return true;
    }
    case T_ARRAY: {
      Array* a = (Array*)o;
      if (it->pos >= (int64_t)a->size) return false;
      *out = arr_get_elem(vm, a, (uint32_t)it->pos);
      it->pos += 1;
      return true;
    }
    default: return false;
  }
}

enum class IterNextStatus : uint8_t { Got, Exhausted, Error };
// 无二次 throw 内核：协程/实例 __next__ 的 Python 异常返回 Error 状态（不在此抛），由公开
// pyl_iternext 边界统一转抛一次；其它分支（原生迭代器/插件钩子等）既有抛出行为原样传播。
static IterNextStatus iternext_status(VM& vm, Value iter, Value* out, Value* exc_out) {
  PYL_APICHECK_VALUE(vm, iter, "pyl_iternext.iter");
  if (!v_is_ptr(iter)) pyl_error(vm, EXC_TYPE, "'%s' object is not an iterator", pyl_type_name(vm, iter));
  GCObject* o = v_ptr(iter);
  if (o->tt == T_ITER) return iter_builtin_next(vm, (Iter*)o, out) ? IterNextStatus::Got
                                                                   : IterNextStatus::Exhausted;
  if (o->tt == T_NATITER) {
    // 本体跨多次重入（fn/谓词/子迭代器 __next__ 都跑用户代码）——Root<Value> 钉住
    Root<Value> pi(vm, iter);
    return natiter_next(vm, iter, out) ? IterNextStatus::Got : IterNextStatus::Exhausted;
  }
  if (o->tt == T_FILE) {
    Value line = file_readline_value(vm, (File*)o);  // 按模式版——binary 产 bytes、enc 解码
    if (line == VAL_UNDEF) return IterNextStatus::Exhausted;
    *out = line;
    return IterNextStatus::Got;
  }
  if (o->tt == T_COROUTINE) {
    // 本分支不设 Root<Value>：resume 期间协程即 vm.co——gc_mark_roots 的运行链显式根保活
    Coroutine* co = (Coroutine*)o;
    if (co->status == CO_DEAD) return IterNextStatus::Exhausted;
    bool errored = false;
    Value r = pyl_resume(vm, co, VAL_NONE, &errored);
    if (errored) {
      if (exc_is(vm, r, EXC_STOPITER)) return IterNextStatus::Exhausted;  // StopIteration → 耗尽
      *exc_out = r;
      return IterNextStatus::Error;
    }
    if (co->status == CO_DEAD) return IterNextStatus::Exhausted;  // 正常 return → 耗尽
    *out = r;
    return IterNextStatus::Got;
  }
  if (o->tt == T_CSVREADER) {
    // reader 跨 csv_reader_next 内部的多次重入（输入迭代器 __next__ 等）保活——不是"只传不留"（被调方在重入之间持续使用它），根保留
    Root<Value> pi(vm, iter);
    return csv_reader_next(vm, iter, out) ? IterNextStatus::Got : IterNextStatus::Exhausted;
  }
  if (o->tt == T_PLUGIN) {  // v5：next 钩子——1=产出，0=耗尽；错误经 raise_exception 抛出
    PluginObj* po = (PluginObj*)o;
    const pyl_obj_hooks* hk = po->hooks;
    if (!hk || !PYL_OBJ_HAS(hk, next) || !hk->next)
      pyl_error(vm, EXC_TYPE, "'%s' object is not an iterator", pyl_type_name(vm, iter));
    Value outv = VAL_NONE;
    int rc = pyl_ext_hook_next(vm, po, &outv);
    if (rc == 0) return IterNextStatus::Exhausted;
    *out = outv;
    return IterNextStatus::Got;
  }
  if (o->tt == T_INSTANCE) {
    Instance* in = (Instance*)o;
    Value f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_NEXT));
    if (f == VAL_UNDEF) pyl_error(vm, EXC_TYPE, "'%s' object is not an iterator", pyl_type_name(vm, iter));
    // 传不钉：iter 只作为实参传给 pyl_pcall（入口先压栈成根），之后不再解引用——iter 仅存调用方 C 局部同样成立
    Value r;
    int rc = pyl_pcall(vm, f, &iter, 1, &r);
    if (rc == 0) { *out = r; return IterNextStatus::Got; }
    if (exc_is(vm, r, EXC_STOPITER)) return IterNextStatus::Exhausted;
    *exc_out = r;
    return IterNextStatus::Error;
  }
  if (o->tt == T_STR || o->tt == T_LIST || o->tt == T_TUPLE || o->tt == T_DICT || o->tt == T_RANGE) {
    // 可迭代对象本身重复迭代：每次从头（宽松；for 循环已由 GETITER 包裹）
    Iter tmp;
    tmp.h.tt = T_ITER;
    tmp.src = iter; tmp.pos = 0;
    tmp.gen = (o->tt == T_DICT) ? ((Dict*)o)->gen : 0;
    return iter_builtin_next(vm, &tmp, out) ? IterNextStatus::Got : IterNextStatus::Exhausted;
  }
  pyl_error(vm, EXC_TYPE, "'%s' object is not an iterator", pyl_type_name(vm, iter));
}

bool pyl_iternext(VM& vm, Value iter, Value* out) {
  Value exc = VAL_NONE;
  IterNextStatus st = iternext_status(vm, iter, out, &exc);
  if (st == IterNextStatus::Got) return true;
  if (st == IterNextStatus::Exhausted) return false;
  pyl_throw(vm, exc);  // 边界仅一次 throw
}

bool exc_is(VM& vm, Value exc, ExcKind kind) {
  Type* t = vm.exc_types[kind];
  if (!t || !v_is_ptr(exc) || v_ptr(exc)->tt != T_INSTANCE) return false;
  Instance* in = (Instance*)v_ptr(exc);
  for (uint32_t i = 0; i < in->type->nmro; i++)
    if (in->type->mro[i] == t) return true;
  return false;
}

// ============ B 轨 dst 重载：算毕经恒稳 ci 写回 ============
// 核心体（__eq__/__ne__/__lt__/__bool__/__len__/__contains__/property/__getitem__/ __iter__/__next__ 等用户代码重入可搬栈）零改动；重载体单点写回覆盖一切窗口
bool pyl_eq(VM& vm, Value a, Value b, uint32_t dst) {
  bool r = pyl_eq(vm, a, b);
  PYL_WB(vm, dst, r ? VAL_TRUE : VAL_FALSE);
  return r;
}
bool pyl_ne(VM& vm, Value a, Value b, uint32_t dst) {
  bool r = pyl_ne(vm, a, b);
  PYL_WB(vm, dst, r ? VAL_TRUE : VAL_FALSE);
  return r;
}
int pyl_cmp(VM& vm, Value a, Value b, uint32_t dst, uint8_t cmpop) {
  // 集合偏序（CPython set_richcompare）：< / <= / > / >= = 真子集 / 子集 / 真超集 / 超集。
  {
    Value x = payload_for_order(vm, a, true), y = payload_for_order(vm, b, true);
    if (v_is_ptr(x) && v_is_ptr(y) && v_ptr(x)->tt == T_SET && v_ptr(y)->tt == T_SET) {
      Root<Value> lpx(RootLocalTag{}, vm, x), lpy(RootLocalTag{}, vm, y);
      bool sub = pyl_set_subset(vm, x, y), sup = pyl_set_subset(vm, y, x);
      bool t = cmpop == 0 ? sub && !sup : cmpop == 1 ? sub : cmpop == 2 ? sup && !sub : sup;
      PYL_WB(vm, dst, t ? VAL_TRUE : VAL_FALSE);
      return t ? 1 : 0;
    }
  }
  int c = pyl_cmp(vm, a, b, cmpop);  // 不可比较抛错时不写（与 OP 旧行为一致：异常直通）
  bool t = cmpop == 0 ? c < 0
         : cmpop == 1 ? (c <= 0 && c != 2)
         : cmpop == 2 ? (c > 0 && c != 2)
         :               (c >= 0 && c != 2);
  PYL_WB(vm, dst, t ? VAL_TRUE : VAL_FALSE);
  return c;
}
bool pyl_contains(VM& vm, Value item, Value container, uint32_t dst) {
  bool r = pyl_contains(vm, item, container);
  PYL_WB(vm, dst, r ? VAL_TRUE : VAL_FALSE);
  return r;
}
bool pyl_truthy(VM& vm, Value v, uint32_t dst, bool invert) {
  bool t = pyl_truthy(vm, v);
  PYL_WB(vm, dst, (t != invert) ? VAL_TRUE : VAL_FALSE);
  return t;
}
uint64_t pyl_len(VM& vm, Value v, uint32_t dst) {
  uint64_t n = pyl_len(vm, v);
  PYL_WB(vm, dst, pyl_len_val(vm, n));  // len 结果物化后写回（超 i64 域的 range 升 bigint）
  return n;
}
Value pyl_getattr(VM& vm, Value obj, Str* name, uint32_t dst) {
  Value r = pyl_getattr(vm, obj, name);
  PYL_WB(vm, dst, r);
  return r;
}
Value pyl_getitem(VM& vm, Value obj, Value key, uint32_t dst) {
  Value r = pyl_getitem(vm, obj, key);
  PYL_WB(vm, dst, r);
  return r;
}
bool pyl_trygetattr(VM& vm, Value obj, Str* name, Value* out, uint32_t dst) {
  bool ok = pyl_trygetattr(vm, obj, name, out);
  PYL_WB(vm, dst, ok ? *out : VAL_NONE);  // 全吞语义：缺失写 None（??. 契约）
  return ok;
}
bool pyl_trygetitem(VM& vm, Value obj, Value key, Value* out, uint32_t dst) {
  bool ok = pyl_trygetitem(vm, obj, key, out);
  PYL_WB(vm, dst, ok ? *out : VAL_NONE);
  return ok;
}
Value pyl_getiter(VM& vm, Value v, uint32_t dst) {
  Value r = pyl_getiter(vm, v);
  PYL_WB(vm, dst, r);
  return r;
}
bool pyl_iternext(VM& vm, Value iter, Value* out, uint32_t dst) {
  bool ok = pyl_iternext(vm, iter, out);
  if (ok) PYL_WB(vm, dst, *out);  // 耗尽不写（OP 沿用 JMP exit 路径）
  return ok;
}

}  // namespace pyl

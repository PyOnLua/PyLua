// gc.cpp — 三色标记 + 分代 GC（技术方案 §4.3）。

#include "../pyl.h"
#include "gc_internal.h"
#include "mm/conservative.h"
#include "mm/immix.h"
#ifdef _WIN32
#include <io.h>           // _write（调试输出）
#else
#include <unistd.h>
#define _write write
#endif
#include <algorithm>
#include <new>

namespace pyl {
#ifdef PYL_VM_TRACE
thread_local uintptr_t pyl_dbg_dead_ptrs[512];
thread_local unsigned pyl_dbg_dead_n = 0;
#endif
void re_free_prog(void* prog);   // regex.cpp：释放编译产物
}

namespace pyl {

// 白位直接用色值 0/1（GC_WHITE0/GC_WHITE1）——不得用位掩码（会与 GC_GRAY=2 撞色）
static uint8_t g_white(VM& vm) { return vm.gc.current_white & 1; }
static uint8_t g_other(VM& vm) { return (vm.gc.current_white ^ 1) & 1; }

// GC 内部数组的统一扩容（冷路径，一律不内联）：容量倍增（0 → seed），走 vm.alloc_fn realloc。
__attribute__((noinline)) static void* gc_arr_grow(VM& vm, void* arr, uint32_t cap,
                                                   uint32_t* ncap_out, size_t elemsz,
                                                   uint32_t seed) {
  if (cap >= 0x40000000u) return nullptr;  // 防 uint32_t 倍增溢出回绕 0 误释放活跃数组
  uint32_t ncap = cap ? cap * 2 : seed;
  void* q = vm.alloc_fn(vm.alloc_ud, arr, (size_t)cap * elemsz, (size_t)ncap * elemsz);
  *ncap_out = ncap;
  return q;
}

// 灰栈扩容（冷路径，不内联——gray_push 保持精简）。失败置溢出标志、旧块与容量不变
__attribute__((noinline)) static bool gray_grow(VM& vm) {
  GC& g = vm.gc;
  uint32_t ncap;
  GCObject** q = (GCObject**)gc_arr_grow(vm, g.gray, g.gray_cap, &ncap,
                                         sizeof(GCObject*), 256);
  if (!q) {
    g.arr_flags |= GC_F_GRAY_OVERFLOW;
    return false;
  }
  g.gray = q;
  g.gray_cap = ncap;
  return true;
}

// 入栈。false=溢出未入栈：对象已被置灰（mark_obj_gray 先染色后入栈），是"灰色但不在栈上"的残留，由 propagate_all 排空后的扫堆补标
static bool gray_push(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  if (g.gray_n == g.gray_cap && !gray_grow(vm)) return false;
  g.gray[g.gray_n++] = o;
  return true;
}

// 周期开始前的灰栈最小容量保证（首配 256 项；之后只增不减）：拿不到则本次回收整体跳过——必须排在翻白 / in_minor / 记忆集消费之前，届时什么都还没动
static bool gc_gray_ready(VM& vm) {
  if (vm.gc.gray_cap > 0) return true;  // 首配之后只增不减
  if (gray_grow(vm)) return true;
  vm.gc.arr_flags &= (uint8_t)~GC_F_GRAY_OVERFLOW;  // 周期未启动：不留溢出标志
  return false;
}

// ---------------- semispace 年轻代（搬迁阶段） ----------------
static void* gc_pool_alloc(VM& vm, size_t size);  // 定义见「分配」段

static inline bool gc_in_nursery_from(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  uint8_t* p = (uint8_t*)o;
  // 收集期用 nrs_from/to 视图：to 可能指向 pending 块，不能假设 active^1。
  if (g.nrs_from) return p >= g.nrs_from && p < g.nrs_from + g.nrs_from_used;
  if (!g.nrs[0]) return false;
  uint8_t* b = g.nrs[g.nrs_active];
  return p >= b && p < b + g.nrs_used[g.nrs_active];
}
static inline bool gc_in_nursery_to(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  uint8_t* p = (uint8_t*)o;
  if (g.nrs_to) return p >= g.nrs_to && p < g.nrs_to + g.nrs_to_used;
  if (!g.nrs[0]) return false;
  uint8_t t = g.nrs_active ^ 1;
  return p >= g.nrs[t] && p < g.nrs[t] + g.nrs_used[t];
}
// 宿主屏障判定见 pyl.h 的 inline gc_is_nursery_object（与上面两函数同判）。

// ---------------- nursery 侧表（minor 收 O(live)） ----------------
// 目的：minor 收尾不再对 from-space 做三趟全扫（终结预扫 / 死亡视图断开 / 死对象 payload 释放）。
// 登记点只在“nursery 出生 + 首次需要”：
//  - payload：List 离开 inline_items / Dict 首次 rehash / Instance 首次分配 slots /
//    ByteArray·Array 首次分配 data。GC_NRS_TRACKED 位去重（可重复调用）。
//  - views：MemView 在 nursery 出生（gc_alloc_tmp 的 bump 分支统一登记）。
//  - finals：类型含 __del__ 的实例在 nursery 出生；type_dict_epoch 变化时保守全扫并重建表
//    （类可能在实例创建后才挂上 __del__）。
// 表项在复制式 minor 中按转发地址重建（o->next），晋升/死亡即出表。表只在当前 nursery 内
// 持有裸指针（不是 GC 根：对象保活仍由栈/根扫描负责）。APICHECK 下用 from-space 全扫对拍。
static bool nrs_table_push(VM& vm, GCObject*** tbl, uint32_t* n, uint32_t* cap, GCObject* o,
                           uint8_t oflag) {
  if (*n == *cap) {
    uint32_t nc = 0;
    GCObject** q = (GCObject**)gc_arr_grow(vm, *tbl, *cap, &nc, sizeof(GCObject*), 64);
    if (!q) {
      // 侧表不再可信：置溢出位，由消费点改全扫 from-space（payload/__del__/视图收口）
      vm.gc.arr_flags |= oflag;
      return false;
    }
    *tbl = q;
    *cap = nc;
  }
  (*tbl)[(*n)++] = o;
  return true;
}
void gc_nrs_track_payload(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  if (o->marked & GC_NRS_TRACKED) return;
  if (!g.nrs[0]) return;                  // nursery 未启用：对象在 objects 链，走原清扫
  if (!gc_in_nursery_from(vm, o)) return;  // 老年代出生/已晋升
  if (!nrs_table_push(vm, &g.nrs_payload, &g.nrs_payload_n, &g.nrs_payload_cap, o,
                      GC_F_NRS_PAYLOAD)) return;
  o->marked |= GC_NRS_TRACKED;
}
void gc_nrs_track_finalizer(VM& vm, Instance* in) {
  GC& g = vm.gc;
  if (!in || !in->type) return;
  if (!vm.gc.del_str) return;  // "__del__" 预解析未就绪：首个 minor 的 epoch 全扫会补登
  if (!pyl_type_has_finalizer(vm, in->type)) return;
  if (!g.nrs[0]) return;
  if (!gc_in_nursery_from(vm, (GCObject*)in)) return;
  nrs_table_push(vm, &g.nrs_finals, &g.nrs_finals_n, &g.nrs_finals_cap, (GCObject*)in,
                 GC_F_NRS_FINALS);
}

#ifdef PYLUA_APICHECK
// 死半区判定：落在任一半区块内、但已不在该块当前 used 区间 → 陈旧/未使用地址。
// 交换后旧 active 块 used 归零但 hwm 保留；此时该块内任何对象地址都是死的。
static inline bool gc_in_nursery_dead(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  if (!g.nrs[0]) return false;
  uint8_t* p = (uint8_t*)o;
  for (int s = 0; s < 2; s++) {
    uint8_t* b = g.nrs[s];
    if (!b) continue;
    if (p >= b && p < b + g.nrs_cap) {
      return p >= b + g.nrs_used[s];  // used 内合法；其余（含 hwm 之后）一律死
    }
  }
  return false;
}
static thread_local const void* g_apicheck_caller = nullptr;
void gc_apicheck_note_caller(const void* p) { g_apicheck_caller = p; }
const void* gc_apicheck_last_caller() { return g_apicheck_caller; }
void gc_apicheck_value(VM& vm, Value v, const char* where, const void* slot) {
  if (!vm.gc.move_check) return;
  if (!v_is_ptr(v)) return;
  GCObject* o = v_ptr(v);
  if (!o) {
    fprintf(stderr, "[apicheck] %s: null pointer Value\n", where);
    abort();
  }
  GC& g = vm.gc;
  if (g.nrs[0]) {
    uint8_t* p = (uint8_t*)o;
    // 收集期活动视图：from/to 两段 used 内的地址本轮恒合法（from 对象会被转发或复制，
    // to-space 对象是本轮已复制产物；raw nrs_used[] 要到收口才提交）。不豁免会对
    // “已复制到 to-space 的槽”误报（MOVE_CHECK 在 minor 中的假阳性）。
    if (g.nrs_from || g.nrs_to) {
      if (g.nrs_from && p >= g.nrs_from && p < g.nrs_from + g.nrs_from_used) return;
      if (g.nrs_to && p >= g.nrs_to && p < g.nrs_to + g.nrs_to_used) return;
    }
    for (int s = 0; s < 2; s++) {
      uint8_t* b = g.nrs[s];
      if (!b) continue;
      if (p >= b && p < b + g.nrs_cap) {
        if (p >= b + g.nrs_used[s]) {
          Coroutine* co = vm.co;
          const Value* vs = (const Value*)slot;
          if (vs && co) {
            if (vs >= co->stack && vs < co->stack + co->stacksize) {
              fprintf(stderr, "[apicheck]   slot is co->stack[%u]\n",
                      (unsigned)(vs - co->stack));
              CallInfo* ci = co->ci;
              if (ci && ci->proto) {
                uint32_t off = ci->saved_pc && ci->proto->code &&
                                       ci->saved_pc >= ci->proto->code
                                   ? (uint32_t)(ci->saved_pc - ci->proto->code)
                                   : 0;
                fprintf(stderr, "[apicheck]   frame fn=%s pc=%u base=%u top=%u\n",
                        ci->proto->name ? ci->proto->name->data : "?",
                        off,
                        ci->base ? (unsigned)(ci->base - co->stack) : 0u,
                        co->stack_top);
              }
            }
            else if (vs >= co->roots && vs < co->roots + co->roots_cap)
              fprintf(stderr, "[apicheck]   slot is co->roots[%u]\n",
                      (unsigned)(vs - co->roots));
            else {
              bool lp_hit = false;
              for (PinNode* lp = vm.local_pins; lp; lp = lp->next)
                if (lp->p == vs) {
                  fprintf(stderr, "[apicheck]   slot is LocalPin local %p\n", (void*)vs);
                  lp_hit = true;
                  break;
                }
              if (!lp_hit) fprintf(stderr, "[apicheck]   slot is object field/local %p\n", slot);
            }
          }
          fprintf(stderr,
                  "[apicheck] %s: stale nursery ptr %p (block %d used=%llu hwm=%llu "
                  "active=%u phase=%u minor=%u tt=%u slot=%p)\n",
                  where, (void*)o, s,
                  (unsigned long long)g.nrs_used[s],
                  (unsigned long long)g.nrs_hwm[s],
                  (unsigned)g.nrs_active, (unsigned)g.phase, g.minor_count,
                  (unsigned)o->tt, slot);
          {
            CallInfo* ci = vm.co ? vm.co->ci : nullptr;
            Proto* pr = ci ? ci->proto : nullptr;
            uint32_t off = (pr && pr->code && ci->saved_pc && ci->saved_pc >= pr->code &&
                            ci->saved_pc < pr->code + pr->ncode)
                               ? (uint32_t)(ci->saved_pc - pr->code) : 0xFFFFFFFFu;
            fprintf(stderr, "[apicheck]   frame fn=%s src=%s line=%u pc#%u\n",
                    pr && pr->name ? pr->name->data : "?",
                    pr && pr->source ? pr->source->data : "?",
                    (pr && pr->lines && off < pr->ncode) ? pr->lines[off] : 0u,
                    (unsigned)off);
          }
          fprintf(stderr, "[apicheck]   caller=%p anchor=%p (静态锚见 nm: gc_apicheck_value)\n",
                  g_apicheck_caller, (void*)&gc_apicheck_value);
          abort();
        }
        break;
      }
    }
  }
  if (o->tt >= T_COUNT || o->tt == 0xFF) {
    fprintf(stderr, "[apicheck] %s: invalid tt=%u ptr=%p (poison/corrupt)\n",
            where, (unsigned)o->tt, (void*)o);
    abort();
  }
}
#endif
// ---------------- 惰性 uid 侧表 ----------------
// GCObject 头不再内联 uid（16B）。id()/默认 hash/LRU/插件身份键首次请求时插入
// (对象地址 -> uid)；对象搬迁时 gc_copy_nursery 调 gc_uid_move 改键，对象释放时
// sweep_release / nursery 收口 / free_all 删除——漏删会让新对象继承旧 uid（IC 假命中/身份串味）。
// 开放寻址 + 墓碑：负载（活+墓碑）> 50% 扩容，保证 GC 期 move 的删+插永不失败在容量上。
static constexpr uintptr_t GC_UID_TOMB = 1;  // 墓碑哨兵（真实对象地址不可能为 1）
static inline uint64_t gc_uid_hash(uintptr_t p) {
  return (uint64_t)(p >> 4) * 0x9E3779B97F4A7C15ull;
}
// 查找槽：命中返回项；未命中返回可写槽（首个墓碑优先，否则首个空槽）。cap==0 返回 nullptr。
// 探测步数上界=cap：表若被墓碑/活项填满（不变式破或异常构造），也必须返回而非死循环；
// 返回 nullptr 时调用方按"无空槽"走扩容/重哈希。
static GC::UidEnt* gc_uid_slot(VM& vm, GCObject* o, bool* found) {
  GC& g = vm.gc;
  if (!g.uids_cap) { *found = false; return nullptr; }
  uint32_t mask = g.uids_cap - 1;
  uint32_t i = (uint32_t)(gc_uid_hash((uintptr_t)o) & mask);
  GC::UidEnt* tomb = nullptr;
  for (uint32_t steps = 0; steps < g.uids_cap; steps++) {
    GC::UidEnt* e = &g.uids[i];
    if (!e->o) { *found = false; return tomb ? tomb : e; }
    if ((uintptr_t)e->o == GC_UID_TOMB) {
      if (!tomb) tomb = e;
    } else if (e->o == o) {
      *found = true;
      return e;
    }
    i = (i + 1) & mask;
  }
  *found = false;
  return tomb;  // 无空槽：有墓碑返回它（可复用），全活返回 nullptr（调用方扩容）
}
// 重建到 ncap（ncap 为 2 的幂，且 >= 当前活项数的 2 倍）：只搬活键值。
// 成功时墓碑计数归零（旧表的墓碑不进入新表）。
__attribute__((noinline)) static bool gc_uid_rehash_to(VM& vm, uint32_t ncap) {
  GC& g = vm.gc;
  GC::UidEnt* ne = (GC::UidEnt*)vm.alloc_fn(vm.alloc_ud, nullptr, 0,
                                            (size_t)ncap * sizeof(GC::UidEnt));
  if (!ne) return false;
  memset(ne, 0, (size_t)ncap * sizeof(GC::UidEnt));
  uint32_t mask = ncap - 1;
  for (uint32_t i = 0; i < g.uids_cap; i++) {
    GCObject* k = g.uids[i].o;
    if (!k || (uintptr_t)k == GC_UID_TOMB) continue;
    uint32_t j = (uint32_t)(gc_uid_hash((uintptr_t)k) & mask);
    while (ne[j].o) j = (j + 1) & mask;
    ne[j] = g.uids[i];
  }
  if (g.uids)
    vm.alloc_fn(vm.alloc_ud, g.uids, (size_t)g.uids_cap * sizeof(GC::UidEnt), 0);
  g.uids = ne;
  g.uids_cap = ncap;
  g.uids_tomb = 0;
  return true;
}
// 扩容并重建（GC 期也可能被 move 触发：只搬键值，不依赖任何 GC 状态）
__attribute__((noinline)) static bool gc_uid_grow(VM& vm) {
  GC& g = vm.gc;
  // 溢出守卫：cap 已是 2^30 时再倍增会回绕成 0（随后按 -1 掩码越界写）。
  if (g.uids_cap >= 0x40000000u) return false;
  uint32_t ncap = g.uids_cap ? g.uids_cap * 2 : 64;
  return gc_uid_rehash_to(vm, ncap);
}
// 容量不足时整理：活项不足 1/4 ⇒ 同容量重哈希（只清墓碑，不涨内存）；否则倍增。
static bool gc_uid_make_room(VM& vm) {
  GC& g = vm.gc;
  uint32_t cap = g.uids_cap ? g.uids_cap : 64;
  if (g.uids_cap && (uint64_t)(g.uids_n + 1) * 4 <= (uint64_t)cap)
    return gc_uid_rehash_to(vm, cap);
  return gc_uid_grow(vm);
}
// 内部：已知 uid 的插入（move 用）。容量由 50% 负载保证——move 是"删+插"，
// 若不在这里检查负载，多轮 minor 搬同一个对象会不断累积墓碑，直到探测环里
// 既无空槽也无墓碑，后续任何未命中查找都死循环。
static void gc_uid_insert_raw(VM& vm, GCObject* o, uint64_t uid) {
  GC& g = vm.gc;
  bool found = false;
  GC::UidEnt* e = gc_uid_slot(vm, o, &found);
  if (found) { e->uid = uid; return; }
  // 活+墓碑超过 50% 或探测无空槽：先整理/扩容
  if (!e || (uint64_t)(g.uids_n + g.uids_tomb + 1) * 2 >= (uint64_t)g.uids_cap) {
    if (!gc_uid_make_room(vm)) {
      fprintf(stderr, "pylua: fatal: out of memory growing uid side table (GC)\n");
      abort();
    }
    bool f2 = false;
    e = gc_uid_slot(vm, o, &f2);
    if (f2) { e->uid = uid; return; }
    if (!e) {
      fprintf(stderr, "pylua: fatal: uid side table full after growth (GC)\n");
      abort();
    }
  }
  if ((uintptr_t)e->o == GC_UID_TOMB) g.uids_tomb--;
  e->o = o;
  e->uid = uid;
  g.uids_n++;
}
// 搬迁改键：把 from 的 uid 转给新地址 to（无登记则无操作，快路径只看 uids_n）
static void gc_uid_move(VM& vm, GCObject* from, GCObject* to) {
  GC& g = vm.gc;
  if (!g.uids_n) return;
  bool found = false;
  GC::UidEnt* e = gc_uid_slot(vm, from, &found);
  if (!found) return;
  uint64_t uid = e->uid;
  e->o = (GCObject*)GC_UID_TOMB;
  g.uids_n--;
  g.uids_tomb++;
  gc_uid_insert_raw(vm, to, uid);
}
// 释放删除（幂等；未登记对象短路）
static void gc_uid_erase(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  if (!g.uids_n) return;
  bool found = false;
  GC::UidEnt* e = gc_uid_slot(vm, o, &found);
  if (!found) return;
  e->o = (GCObject*)GC_UID_TOMB;
  g.uids_n--;
  g.uids_tomb++;
}
// nursery 收口：from-space 中未转发的对象已死——清掉残留登记（存活项已在 gc_copy_nursery 改键）
static void gc_uid_purge_range(VM& vm, uint8_t* lo, size_t len) {
  GC& g = vm.gc;
  if (!g.uids_n || !lo || !len) return;
  uint8_t* hi = lo + len;
  for (uint32_t i = 0; i < g.uids_cap; i++) {
    GCObject* k = g.uids[i].o;
    if (!k || (uintptr_t)k == GC_UID_TOMB) continue;
    uint8_t* p = (uint8_t*)k;
    if (p >= lo && p < hi) {
      g.uids[i].o = (GCObject*)GC_UID_TOMB;
      g.uids_n--;
      g.uids_tomb++;
    }
  }
}
static void gc_uid_clear(VM& vm) {
  GC& g = vm.gc;
  if (g.uids)
    vm.alloc_fn(vm.alloc_ud, g.uids, (size_t)g.uids_cap * sizeof(GC::UidEnt), 0);
  g.uids = nullptr;
  g.uids_cap = 0;
  g.uids_n = 0;
  g.uids_tomb = 0;
}
// 只读身份查询：不分配、不重入、不登记（C++ 回滚/清理析构等 pyl_cxx_unwind 路径专用）。
// 未登记返回 0。调用方须自行区分"0 = 无身份"与真实 uid。
uint64_t gc_obj_uid_peek(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  if (!o || !g.uids_n) return 0;
  bool found = false;
  GC::UidEnt* e = gc_uid_slot(vm, o, &found);
  return (found && e) ? e->uid : 0;
}
uint64_t gc_obj_uid(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  if (!o) return 0;
  bool found = false;
  GC::UidEnt* e = gc_uid_slot(vm, o, &found);
  if (found) return e->uid;
  // 负载控制：活+墓碑超过 50% 即整理（墓碑主导时同容量重哈希，否则倍增）
  if (!e || (uint64_t)(g.uids_n + g.uids_tomb + 1) * 2 >= (uint64_t)g.uids_cap) {
    if (!gc_uid_make_room(vm))
      pyl_error(vm, EXC_MEMORY, "out of memory growing uid side table");
    e = gc_uid_slot(vm, o, &found);
    if (found) return e->uid;
  }
  if (!e) pyl_error(vm, EXC_MEMORY, "uid side table has no free slot");
  if ((uintptr_t)e->o == GC_UID_TOMB) g.uids_tomb--;
  e->o = o;
  e->uid = ++g.next_uid;
  g.uids_n++;
  return e->uid;
}
// GCS_SWEEP 期间驻留串复活（pyl_str_new 从 strtab 命中）：清扫只认"黑 + 本轮 epoch"，
// 原地标黑即让 gc_sweep_step 把它当幸存者重新挂回主链；字符串不搬，无其他动作。
// 非清扫相位无需处理：STR 是非搬类型，增量标记/根重扫会按正常路径保活。
void gc_revive_interned_str(VM& vm, Str* s) {
  GC& g = vm.gc;
  if (g.phase != GCS_SWEEP) return;
  uint16_t ep = (uint16_t)((g.mark_epoch & 3u) << GC_EPOCH_SHIFT);
  if ((s->h.marked & 0x3) == GC_BLACK && (s->h.marked & GC_EPOCH_MASK) == ep) return;
  s->h.marked = (uint16_t)((s->h.marked & ~(uint16_t)(0x3u | GC_EPOCH_MASK)) | GC_BLACK | ep);
}
#ifdef PYLUA_APICHECK
// 对拍：uid 侧表不得残留已死对象（漏删会让新对象继承旧 uid → IC 假命中/身份串味）。
// 每轮回收收口调用；O(身份对象数 × 活对象链)，仅 APICHECK 档。
static void gc_uid_check_live(VM& vm) {
  GC& g = vm.gc;
  if (!g.uids_n) return;
  for (uint32_t i = 0; i < g.uids_cap; i++) {
    GCObject* k = g.uids[i].o;
    if (!k || (uintptr_t)k == GC_UID_TOMB) continue;
    bool live = false;
    if (k->tt < T_COUNT && k->tt != 0xFF && !gc_in_nursery_dead(vm, k)) {
      for (GCObject* o = g.objects; o && !live; o = o->next) live = (o == k);
      for (GCObject* o = g.sweep_list; o && !live; o = o->next) live = (o == k);
      if (!live && g.nrs[0]) {
        uint8_t* p = (uint8_t*)k;
        for (int s = 0; s < 2 && !live; s++) {
          uint8_t* b = g.nrs[s];
          if (b && p >= b && p < b + g.nrs_used[s]) live = true;
        }
      }
      // Immix 对象不在链/半区：仍在本轮 arena 里占着对象起始位即为存活。
      if (!live && g.immix && g.immix->object_start_for(k) == (mm::GCObject*)k) live = true;
    }
    if (!live) {
      fprintf(stderr, "[apicheck] uid 侧表残留死对象 %p tt=%u（漏删 → 新对象可继承旧 uid）\n",
              (void*)k, (unsigned)k->tt);
      abort();
    }
  }
}
#endif
// 老年代边界插入：保持 objects = 幼年前缀 + 老年代后缀
static inline void gc_link_old(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  GCObject** link = g.young_last ? &g.young_last->next : &g.objects;
  o->next = *link;
  *link = o;
  g.old_head = o;
}
static GCObject* gc_alloc_old_nothrow(VM& vm, TypeTag tt, size_t size) {
  GC& g = vm.gc;
  void* p = (size <= GC_POOL_MAX && !g.pool_off)
                ? gc_pool_alloc(vm, size)
                : vm.alloc_fn(vm.alloc_ud, nullptr, 0, size);
  if (!p) return nullptr;
  GCObject* o = (GCObject*)p;
  if ((uintptr_t)o >= (1ull << 48)) {
    fprintf(stderr, "pylua: allocator returned >48-bit address, NaN-Boxing invariant broken\n");
    abort();
  }
  memset(o, 0, size);
  o->size = (uint32_t)size;
  o->tt = (uint8_t)tt;
  o->marked = (uint16_t)(g_white(vm) | AGE_OLD);
    return o;
}
// 复制 from-space 对象：AGE_SURVIVAL 或晋升上下文 → 老年代；否则 → to-space。
static void mark_obj_gray(VM& vm, GCObject* o);
static void mark_obj_gray_force(VM& vm, GCObject* o);
static bool gc_immix_is_pinned(VM& vm, GCObject* o);
static GCObject* gc_copy_nursery(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  if (o->marked & GC_FORWARDED) return (GCObject*)o->next;

  if (g.immix && gc_immix_owns(vm, o)) {
    // 本轮已复制到 evac 块：同一 holder 被多趟遍历（根 + 记忆集 t1/t2）会二次遇到，
    // 不能再搬一次（否则同一对象出现两个存活副本，身份/hash 分裂）。
    if (g.immix->is_evac_address(o)) return o;
    // Immix：pinned / 禁搬轮原址标活；否则复制到 evac block 或晋升。
    const bool pinned = gc_immix_is_pinned(vm, o);
    if (!g.copy_allowed || g.immix_no_copy || pinned) {
      g.immix->mark_lines((mm::GCObject*)o);
      mark_obj_gray_force(vm, o);  // 子对象仍需扫描
      return o;
    }
    bool promote = g.nrs_promote_all || g.copy_promote ||
                   ((o->marked & GC_AGE_MASK) == AGE_SURVIVAL);
    GCObject* nw = nullptr;
    if (promote) {
      nw = gc_alloc_old_nothrow(vm, (TypeTag)o->tt, o->size);
      if (!nw) promote = false;
    }
    if (!nw) nw = (GCObject*)g.immix->allocate_evac((mm::TypeTag)o->tt, o->size);
    if (!nw) {
      promote = true;
      nw = gc_alloc_old_nothrow(vm, (TypeTag)o->tt, o->size);
    }
    if (!nw) {  // 彻底 OOM：原址钉住，保正确性
      g.immix->mark_lines((mm::GCObject*)o);
      mark_obj_gray_force(vm, o);
      return o;
    }
    memcpy(nw, o, o->size);
    nw->next = nullptr;
    nw->size = o->size;
    nw->tt = o->tt;
    uint16_t keep = (uint16_t)(o->marked &
        ~(uint16_t)(0x3u | GC_AGE_MASK | GC_FORWARDED | GC_REM_T1 | GC_COPY_PROMOTE |
                    GC_EPOCH_MASK));
    nw->marked = (uint16_t)(keep | (promote ? AGE_OLD : AGE_SURVIVAL) | GC_GRAY |
                            (promote ? GC_COPY_PROMOTE : 0));
    if (promote) {
      gc_link_old(vm, nw);
      g.old_bytes += nw->size;
      g.nrs_promoted++;
    } else {
      g.nrs_moved++;
      g.nrs_survivor_bytes += o->size;
    }
    if (o->tt == T_LIST) {
      List* l = (List*)nw;
      if (l->items == (Value*)((char*)o + offsetof(List, inline_items)))
        l->items = (Value*)((char*)nw + offsetof(List, inline_items));
    }
    if (o->tt == T_INSTANCE) {
      Instance* in = (Instance*)nw;
      if (in->slots == (Value*)((char*)o + offsetof(Instance, inline_slots)))
        in->slots = (Value*)((char*)nw + offsetof(Instance, inline_slots));
    }
    if (o->tt == T_FUNCTION) {
      Function* fn = (Function*)nw;
      if (fn->upvals == (Upvalue**)((char*)o + sizeof(Function)))
        fn->upvals = (Upvalue**)((char*)nw + sizeof(Function));
    }
    if (o->tt == T_UPVAL) {  // 已闭合 upvalue 的 slot 指向自身 closed：随对象搬迁按偏移重算
      Upvalue* u = (Upvalue*)nw;
      if (u->slot == &((Upvalue*)o)->closed) u->slot = &u->closed;
    }
    gc_uid_move(vm, o, nw);
    o->marked = (uint16_t)(o->marked | GC_FORWARDED);
    o->next = nw;
    gray_push(vm, nw);
    return nw;
  }

  bool promote = g.nrs_promote_all || g.copy_promote ||
                 ((o->marked & GC_AGE_MASK) == AGE_SURVIVAL);
  GCObject* nw = nullptr;
  if (promote) {
    nw = gc_alloc_old_nothrow(vm, (TypeTag)o->tt, o->size);
    if (!nw) promote = false;
  }
  if (!nw) {
    size_t need = ((size_t)o->size + 15u) & ~(size_t)15u;
    if (!g.nrs_to || g.nrs_to_used + need > g.nrs_to_cap) {
      promote = true;  // to-space 放不下：退回晋升（不丢对象）
      nw = gc_alloc_old_nothrow(vm, (TypeTag)o->tt, o->size);
      if (!nw) {
        fprintf(stderr, "pylua: fatal: out of memory during nursery collection\n");
        abort();
      }
    } else {
      nw = (GCObject*)(g.nrs_to + g.nrs_to_used);
      g.nrs_to_used += need;
      g.nrs_survivor_bytes += o->size;
    }
  }
  memcpy(nw, o, o->size);
  nw->next = nullptr;
  nw->size = o->size;
  nw->tt = o->tt;
  uint16_t keep = (uint16_t)(o->marked &
      ~(uint16_t)(0x3u | GC_AGE_MASK | GC_FORWARDED | GC_REM_T1 | GC_COPY_PROMOTE |
                  GC_EPOCH_MASK | GC_SEEN));
  nw->marked = (uint16_t)(keep | (promote ? AGE_OLD : AGE_SURVIVAL) | GC_GRAY |
                          (promote ? GC_COPY_PROMOTE : 0));
  if (promote) {
    gc_link_old(vm, nw);
    g.old_bytes += nw->size;
    g.nrs_promoted++;
  } else {
    g.nrs_moved++;
  }
  if (o->tt == T_LIST) {  // 内联 items 指针指向旧对象内部：按偏移重算
    List* l = (List*)nw;
    if (l->items == (Value*)((char*)o + offsetof(List, inline_items)))
      l->items = (Value*)((char*)nw + offsetof(List, inline_items));
  }
  if (o->tt == T_INSTANCE) {  // 内联 slots 指针同样按偏移重算（扩展块指针不变：非移动）
    Instance* in = (Instance*)nw;
    if (in->slots == (Value*)((char*)o + offsetof(Instance, inline_slots)))
      in->slots = (Value*)((char*)nw + offsetof(Instance, inline_slots));
  }
  if (o->tt == T_FUNCTION) {  // upvals 表内联在 Function 尾部（自相对指针）：随对象搬迁按偏移重算
    Function* fn = (Function*)nw;
    if (fn->upvals == (Upvalue**)((char*)o + sizeof(Function)))
      fn->upvals = (Upvalue**)((char*)nw + sizeof(Function));
  }
  if (o->tt == T_UPVAL) {  // 已闭合 upvalue 的 slot 指向自身 closed：随对象搬迁按偏移重算
    Upvalue* u = (Upvalue*)nw;
    if (u->slot == &((Upvalue*)o)->closed) u->slot = &u->closed;
  }
  gc_uid_move(vm, o, nw);  // 惰性身份随对象搬家（未登记对象在 uids_n==0/查找未命中时零成本）
  o->marked = (uint16_t)(o->marked | GC_FORWARDED);
  o->next = nw;
  gray_push(vm, nw);  // 溢出由 gc_gray_rescan 的 nursery/objects 扫描兜底
  return nw;
}

static void gc_mark_value(VM& vm, Value* slot);
static void gc_minor_impl(VM& vm, bool full);
static void gc_nursery_reset_colors(VM& vm);
static bool gc_immix_is_pinned(VM& vm, GCObject* o);
static void gc_immix_finish(VM& vm);
static void gc_immix_conservative_scan(VM& vm);
static void gc_immix_mark_all_cb(void* ctx, mm::GCObject* mo);
static void gc_immix_pin_all_cb(void* ctx, mm::GCObject* mo);
static void traverse_obj(VM& vm, GCObject* o, bool minor_skip_old);
static void gc_guard_snapshot(VM& vm);
static void gc_detach_dead_memviews(VM& vm, bool minor);
static void gc_free_memview(VM& vm, GCObject* o);  // 定义见「free_payload 小函数」段
static void gc_pf_free(VM& vm, void* p, GCObject* owner);
static void gc_ensure_registry();

static void mark_obj_gray(VM& vm, GCObject* o) {
#ifdef PYL_VM_TRACE
  gc_trace_mark_dead(vm, o);
#endif
  if (vm.gc.in_minor && gc_is_old(o)) return;  // 分代 minor：OLD/TOUCHED 子图不追（记忆集另行）
  bool major = vm.gc.phase != GCS_PAUSE;
  uint16_t ep = (uint16_t)((vm.gc.mark_epoch & 3u) << GC_EPOCH_SHIFT);
  uint16_t c = o->marked & 0x3;
  if (c == GC_GRAY || c == GC_BLACK) {
    // major 周期：上一 epoch 的灰/黑不算本轮已标记，必须重新入灰。
    if (!major || (o->marked & GC_EPOCH_MASK) == ep) return;
  }
  o->marked = (uint16_t)((o->marked & ~(uint16_t)(0x3u | GC_EPOCH_MASK)) | GC_GRAY |
                         (major ? ep : (o->marked & GC_EPOCH_MASK)));
  gray_push(vm, o);
}
// 原址保留路径（保守 pin / 禁搬轮 / 搬迁 OOM 回退）专用：对象本轮必然存活，必须强制
// 重扫其子图。不能用 mark_obj_gray：major 遗留的 BLACK 颜色在 minor 下会早退（epoch 不
// 参与 minor 判定），子对象漏标后在 sweep 中被回收，留下悬垂字段。
// ⚠ 必须幂等：借用 minor 的 epoch 标记“本轮已置灰/已遍历”。无条件置灰会在对象图有环
// （实例 ↔ 属性字典/键）时形成 灰→遍历→再置灰 的死循环。gc_minor 入口推进 mark_epoch，
// 因此 major 遗留黑（旧 epoch）仍会被强制重扫，本轮已扫过的黑（当前 epoch）直接跳过。
static void mark_obj_gray_force(VM& vm, GCObject* o) {
  uint16_t c = o->marked & 0x3;
  uint16_t ep = (uint16_t)((vm.gc.mark_epoch & 3u) << GC_EPOCH_SHIFT);
  if (c == GC_GRAY) return;  // 已在灰队列
  if (c == GC_BLACK && (o->marked & GC_EPOCH_MASK) == ep) return;  // 本轮已遍历
  o->marked = (uint16_t)((o->marked & ~(uint16_t)(0x3u | GC_EPOCH_MASK)) | GC_GRAY | ep);
  gray_push(vm, o);  // 溢出由 gc_gray_rescan（含 Immix）兜底
}
// 可写槽协议：GC 只接收字段地址，搬迁阶段就地写回转发/新地址。
static void gc_mark_value(VM& vm, Value* slot) {
#ifdef PYLUA_APICHECK
  gc_apicheck_value(vm, *slot, "gc_mark_value", slot);
#endif
  Value v = *slot;
  if (!v_is_ptr(v)) return;
  GCObject* o = v_ptr(v);
  if (vm.gc.in_minor) {
    if (vm.gc.immix && gc_immix_owns(vm, o)) {
      if (vm.gc.immix->is_evac_address(o)) {  // 本轮已复制的存活副本：不再二次搬迁
        vm.gc.young_child = 1;
        if (vm.gc.copy_promote) vm.gc.copy_need_rem = 1;
        return;
      }
      if (!vm.gc.copy_allowed || vm.gc.immix_no_copy) {
        vm.gc.young_child = 1;
        vm.gc.immix->mark_lines((mm::GCObject*)o);
        mark_obj_gray_force(vm, o);
        return;
      }
      GCObject* nw = gc_copy_nursery(vm, o);
      *slot = v_ptrv(nw);
      if (vm.gc.copy_promote && !gc_is_old(nw)) vm.gc.copy_need_rem = 1;
      if (!gc_is_old(nw)) vm.gc.young_child = 1;
      return;
    }
    if (gc_in_nursery_from(vm, o)) {
      if (!vm.gc.copy_allowed) {  // 禁搬周期：只标记，原址保留
        vm.gc.young_child = 1;
        mark_obj_gray(vm, o);
        return;
      }
      GCObject* nw = gc_copy_nursery(vm, o);
      *slot = v_ptrv(nw);
      if (vm.gc.copy_promote && !gc_is_old(nw)) vm.gc.copy_need_rem = 1;
      if (!gc_is_old(nw)) vm.gc.young_child = 1;
      return;
    }
    if (gc_in_nursery_to(vm, o)) {
      if (vm.gc.copy_promote) vm.gc.copy_need_rem = 1;
      vm.gc.young_child = 1;
      return;
    }
    if (gc_is_old(o)) return;
    vm.gc.young_child = 1;
    mark_obj_gray(vm, o);
    if (vm.gc.copy_promote) vm.gc.copy_need_rem = 1;  // 老→幼（不可搬幼年）
    return;
  }
  mark_obj_gray(vm, o);
}
// 裸对象指针字段（Str*/Proto*/Type*/Dict* ...）：搬迁阶段同样就地写回。
template <class T>
static inline void gc_mark_obj(VM& vm, T** slot) {
  T* p = *slot;
  if (!p) return;
#ifdef PYLUA_APICHECK
  gc_apicheck_value(vm, v_ptrv(p), "gc_mark_obj", slot);
#endif
  GCObject* o = (GCObject*)p;
  if (vm.gc.in_minor) {
    if (vm.gc.immix && gc_immix_owns(vm, o)) {
      if (vm.gc.immix->is_evac_address(o)) {  // 本轮已复制的存活副本：不再二次搬迁
        vm.gc.young_child = 1;
        if (vm.gc.copy_promote) vm.gc.copy_need_rem = 1;
        return;
      }
      if (!vm.gc.copy_allowed || vm.gc.immix_no_copy) {
        vm.gc.young_child = 1;
        vm.gc.immix->mark_lines((mm::GCObject*)o);
        mark_obj_gray_force(vm, o);
        return;
      }
      GCObject* nw = gc_copy_nursery(vm, o);
      *slot = (T*)nw;
      if (vm.gc.copy_promote && !gc_is_old(nw)) vm.gc.copy_need_rem = 1;
      if (!gc_is_old(nw)) vm.gc.young_child = 1;
      return;
    }
    if (gc_in_nursery_from(vm, o)) {
      if (!vm.gc.copy_allowed) {
        vm.gc.young_child = 1;
        mark_obj_gray(vm, o);
        return;
      }
      GCObject* nw = gc_copy_nursery(vm, o);
      *slot = (T*)nw;
      if (vm.gc.copy_promote && !gc_is_old(nw)) vm.gc.copy_need_rem = 1;
      if (!gc_is_old(nw)) vm.gc.young_child = 1;
      return;
    }
    if (gc_in_nursery_to(vm, o)) {
      if (vm.gc.copy_promote) vm.gc.copy_need_rem = 1;
      vm.gc.young_child = 1;
      return;
    }
    if (gc_is_old(o)) return;
    vm.gc.young_child = 1;
    mark_obj_gray(vm, o);
    if (vm.gc.copy_promote) vm.gc.copy_need_rem = 1;
    return;
  }
  mark_obj_gray(vm, o);
}

// ---------------- TypeTag 注册表 ----
// traverse/free_payload 按类型注册表分派
static void gc_free_none(VM&, GCObject*);  // 前置声明：注册表据此判"无外置载荷"
static GcTraverseFn g_gc_trav[T_COUNT];
static GcFreeFn     g_gc_free[T_COUNT];
static bool         g_gc_movable[T_COUNT];  // nursery 复制式年轻代白名单
static bool         g_immix_types[T_COUNT]; // M3 opt-in：先只把无外置载荷/无终结器的简单类型放 Immix
static bool         g_gc_has_payload[T_COUNT];  // false = 无外置载荷（扫尾整跳过 free 钩子调用）
const char*        g_gc_names[T_COUNT];  // 外部链接（gc_internal.h；法证输出用）

static inline void gc_set_movable(TypeTag tt, bool v) {
  if ((unsigned)tt < (unsigned)T_COUNT) g_gc_movable[tt] = v;
}

void gc_register_type(TypeTag tt, const char* name, GcTraverseFn trav, GcFreeFn fre) {
  if ((unsigned)tt >= (unsigned)T_COUNT) {
    fprintf(stderr, "pylua: gc_register_type tag %d out of range — aborting\n", (int)tt);
    abort();
  }
  g_gc_trav[tt] = trav;
  g_gc_free[tt] = fre;
  g_gc_has_payload[tt] = (fre != gc_free_none);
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

// ---- traverse 小函数 ----
static void gc_trav_none(VM&, GCObject*) {}
static void gc_trav_list(VM& vm, GCObject* o) {
  List* l = (List*)o;
  for (uint32_t i = 0; i < l->size; i++) gc_mark_value(vm, &l->items[i]);
}
static void gc_trav_dict(VM& vm, GCObject* o) {
  Dict* d = (Dict*)o;
  // [0, head) 是删除留下的死前缀（插入恒追加在 esize、不会回填），无需判空遍历
  for (uint32_t i = d->head; i < d->esize; i++) {
    if (d->entries[i].k == VAL_UNDEF) continue;
    gc_mark_value(vm, &d->entries[i].k);
    gc_mark_value(vm, &d->entries[i].v);
  }
}
static void gc_trav_tuple(VM& vm, GCObject* o) {
  Tuple* t = (Tuple*)o;
  for (uint32_t i = 0; i < t->len; i++) gc_mark_value(vm, &t->items[i]);
}
static void gc_trav_proto(VM& vm, GCObject* o) {
  Proto* p = (Proto*)o;
  gc_mark_obj(vm, &p->annot);
  gc_mark_obj(vm, &p->name);
  gc_mark_obj(vm, &p->source);
  gc_mark_obj(vm, &p->module_name);
  gc_mark_obj(vm, &p->doc);
  gc_mark_obj(vm, &p->qualname);
  // 五个数组判空：分配失败留下的"计数非零、指针为空"的半建 Proto 不得在遍历时取下标——与 gc_trav_function 同型
  if (p->k)
    for (uint32_t i = 0; i < p->nk; i++) gc_mark_value(vm, &p->k[i]);
  if (p->protos)
    for (uint32_t i = 0; i < p->nprotos; i++)
      gc_mark_obj(vm, &p->protos[i]);
  if (p->upvals)
    for (uint32_t i = 0; i < p->nupvals; i++)
      gc_mark_obj(vm, &p->upvals[i].name);
  // param_names：bind_args 的 kw 匹配读此裸 Str** 数组（vm.cpp "unexpected keyword argument" 路径）
  if (p->param_names)
    for (uint32_t i = 0; i < p->nparam_names; i++)
      gc_mark_obj(vm, &p->param_names[i]);
  if (p->kwonly_names)
    for (uint32_t i = 0; i < p->nkwonly; i++)
      gc_mark_obj(vm, &p->kwonly_names[i]);
  // v18 调试信息：唯一名表（localvars 只存下标，不持有引用）
  if (p->varnames)
    for (uint32_t i = 0; i < p->nvarnames; i++)
      gc_mark_obj(vm, &p->varnames[i]);
  if (p->ics)  // 内联缓存槽的 val 是 GC 引用（活槽即根；所有 kind 已 uid/稳定键化，不再看 addr）
    for (uint32_t i = 0; i < p->ic_n; i++) {
      ICSlot& ic = p->ics[i];
      if (ic.valid != vm.ic_epoch) continue;
      gc_mark_value(vm, &ic.val);
    }
}
// 帧对象：func/code/globals/trace 是脚本引用；ci/co/proto 为裸指针（生命周期由 cache 失效规则保证）
static void gc_trav_frame(VM& vm, GCObject* o) {
  FrameObj* f = (FrameObj*)o;
  gc_mark_value(vm, &f->func);
  gc_mark_value(vm, &f->code);
  gc_mark_value(vm, &f->globals);
  gc_mark_value(vm, &f->trace);
  gc_mark_obj(vm, &f->proto);  // 代码对象/局部变量调试信息的宿主
}
// 监控状态：回调、tool 名、单例、帧/代码缓存、settrace/setprofile 回调
static void gc_trav_monitor(VM& vm, GCObject* o) {
  MonitorState* m = (MonitorState*)o;
  for (int t = 0; t < MON_TOOL_COUNT; t++) {
    gc_mark_value(vm, &m->names[t]);
    for (int e = 0; e < MON_EV_COUNT; e++) gc_mark_value(vm, &m->cbs[t][e]);
  }
  gc_mark_value(vm, &m->missing);
  gc_mark_value(vm, &m->disable);
  gc_mark_value(vm, &m->trace_cb);
  gc_mark_value(vm, &m->profile_cb);
  gc_mark_obj(vm, &m->frame_cache);
  gc_mark_obj(vm, &m->code_cache);
}
static void gc_trav_function(VM& vm, GCObject* o) {  Function* f = (Function*)o;
  gc_mark_obj(vm, &f->p);
  for (uint32_t i = 0; i < f->nupvals; i++)
    gc_mark_obj(vm, &f->upvals[i]);
  gc_mark_obj(vm, &f->defaults);
  gc_mark_obj(vm, &f->kw_defaults);
  gc_mark_obj(vm, &f->attrs);
  gc_mark_obj(vm, &f->slots);
}
static void gc_trav_native(VM& vm, GCObject* o) {
  Native* n = (Native*)o;
  gc_mark_obj(vm, &n->name);
  gc_mark_value(vm, &n->owner);
}
static void gc_trav_file(VM& vm, GCObject* o) {
  File* f2 = (File*)o;
  gc_mark_obj(vm, &f2->enc);
  gc_mark_obj(vm, &f2->errs);
  gc_mark_obj(vm, &f2->name);
  gc_mark_obj(vm, &f2->mode_s);
}
static void gc_trav_bound(VM& vm, GCObject* o) {
  Bound* b = (Bound*)o; gc_mark_value(vm, &b->self); gc_mark_value(vm, &b->func);
}
static void gc_trav_wrapper(VM& vm, GCObject* o) {
  Wrapper* w = (Wrapper*)o;  // property: a-d 四脚本引用；class/static: a（b-d 构造点置 None）
  gc_mark_value(vm, &w->a); gc_mark_value(vm, &w->b);
  gc_mark_value(vm, &w->c); gc_mark_value(vm, &w->d);
}
static void gc_trav_slice(VM& vm, GCObject* o) {
  Slice* s = (Slice*)o;  // 三槽位原样存任意脚本值（3.12+ 不收窄）
  gc_mark_value(vm, &s->start); gc_mark_value(vm, &s->stop); gc_mark_value(vm, &s->step);
}
static void gc_trav_upval(VM& vm, GCObject* o) {
  Upvalue* u = (Upvalue*)o;
  gc_mark_value(vm, &u->closed);
  if (u->slot) gc_mark_value(vm, u->slot);  // open 值在栈上（栈同为根）
}
static void gc_trav_type(VM& vm, GCObject* o) {
  Type* t = (Type*)o;
  gc_mark_obj(vm, &t->name);
  gc_mark_obj(vm, &t->dict);
  for (uint32_t i = 0; i < t->nmro; i++)
    gc_mark_obj(vm, &t->mro[i]);
  gc_mark_obj(vm, &t->meta);
  gc_mark_obj(vm, &t->qualname);
  for (uint32_t i = 0; i < t->nbases && t->bases; i++)
    gc_mark_obj(vm, &t->bases[i]);
  // M-4：子类弱引用表——强标 List 与 WeakRef 对象本身（WeakRef.trav 不追 referent，弱语义保持：死子类可回收）
  gc_mark_obj(vm, &t->subclasses_wrefs);
  gc_mark_obj(vm, &t->shape_root);  // 布局根（item 2）
  // per-Type 属性缓存：name/value/owner 都是 GC 引用（负缓存 value VAL_UNDEF 非指针；槽本身按值内联）
  for (int i = 0; i < TYPE_ATTR_CACHE_SLOTS; i++) {
    TypeAttrCacheEntry& ce = t->attr_cache[i];
    gc_mark_obj(vm, &ce.name);
    // 值可能指向已搬迁对象：只有当前代际的缓存项才是有效 GC 引用。
    if (ce.epoch == vm.type_dict_epoch) gc_mark_value(vm, &ce.value);
    gc_mark_obj(vm, &ce.owner);
  }
}
static void gc_trav_instance(VM& vm, GCObject* o) {
  Instance* in = (Instance*)o;
  gc_mark_obj(vm, &in->type);
  gc_mark_obj(vm, &in->attrs);
  gc_mark_obj(vm, &in->shape);  // 两种布局互斥：非当前模式恒 nullptr
  if (InstanceExt* e = inst_ext(in)) {  // 重实例字段（payload/host_type 是 GC 引用）
    gc_mark_value(vm, &e->payload);
    gc_mark_obj(vm, &e->host_type);
  }
  // shape 布局：slots 是实例自有 Value 数组（内联或外置）
  if (in->slots) {
    uint32_t n = in->shape ? in->shape->nslots : 0;
    uint32_t cap = inst_cap(in);
    if (n > cap) n = cap;
    for (uint32_t i = 0; i < n; i++) gc_mark_value(vm, &in->slots[i]);
  }
}
static void gc_trav_shape(VM& vm, GCObject* o) {
  Shape* s = (Shape*)o;
  gc_mark_obj(vm, &s->parent);
  gc_mark_obj(vm, &s->key);
  for (ShapeEdge* e = s->edges; e; e = e->next) {
    gc_mark_obj(vm, &e->key);
    gc_mark_obj(vm, &e->child);
  }
}
static void gc_trav_module(VM& vm, GCObject* o) {
  Module* m = (Module*)o;
  gc_mark_obj(vm, &m->name);
  gc_mark_obj(vm, &m->globals);
}
static void gc_trav_coroutine(VM& vm, GCObject* o) {
  Coroutine* co = (Coroutine*)o;
  for (uint32_t i = 0; i < co->stack_top && i < co->stacksize; i++)
    gc_mark_value(vm, &co->stack[i]);
  // CI_INIT_RET 帧的 self 独立根：脚本可改写/覆盖 base[0]（self=…、*args、del self），
  // 只靠参数槽会漏根——GC 回收后 RETURN 返回悬垂实例。
  for (CallInfo* c = co->base_ci.next; c; c = c->next)
    if (ci_init_ret(c)) gc_mark_value(vm, &c->init_self);
  // 精确根：该协程当前所有活动 HandleScope 的根槽（索引稳定，GC 只扫 [0, roots_n)）。
  for (uint32_t i = 0; i < co->roots_n && i < co->roots_cap; i++)
    gc_mark_value(vm, &co->roots[i]);
  gc_mark_value(vm, &co->gen_func);
  gc_mark_obj(vm, &co->gen_args);
  gc_mark_value(vm, &co->resume_arg);
  gc_mark_value(vm, &co->yield_value);
  gc_mark_value(vm, &co->pending_exc);
}
static void gc_trav_iter(VM& vm, GCObject* o) { gc_mark_value(vm, &((Iter*)o)->src); }
// 惰性原生迭代器：fn/sentinel/its[] 全是 Value——逐个挂根
static void gc_trav_natiter(VM& vm, GCObject* o) {
  NatIter* it = (NatIter*)o;
  gc_mark_value(vm, &it->fn);
  gc_mark_value(vm, &it->sentinel);
  Value* its = ni_its(it);
  for (int32_t i = 0; i < it->n; i++) gc_mark_value(vm, &its[i]);
}
// Lua 5.4 lgc.c traversethread GCSatomic 分支同型（"clear dead stack slice"）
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
  // 增量清写（缓解阶梯③）：不变式 [dead_wm, stacksize) 恒 NONE——只清自上次清写以来 top 曾触及的 [stack_top, dead_wm)，重复清写 O(增量) 而非 O(容量)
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
  {  // 栈协议 APICHECK：①清水位不变式 wm≥top；②死区抽查恒 NONE（步采样≤64 槽）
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
      if (u->slot && u->next_open->slot &&
          (uintptr_t)u->slot < (uintptr_t)u->next_open->slot) {
        fprintf(stderr, "[apicheck] upvalue 链降序破：%p < %p\n", (void*)u->slot,
                (void*)u->next_open->slot);
        abort();
      }
  }
#endif
  // Lua ⑤：死区清写后按帧水位缩栈（>3× 用量→2×，滞回防抖）——深递归退栈/生成器高水位滞留的栈内存就此归还
}
static void gc_trav_set(VM& vm, GCObject* o) {
  // 判空化：pyl_new_set 先清 items 再建内层 dict——半建 Set（items==nullptr、内层 dict 未建）被回收扫到时这里会遇到空指针
  gc_mark_obj(vm, &((Set*)o)->items);
}
static void gc_trav_regex(VM& vm, GCObject* o) {
  gc_mark_value(vm, &((Regex*)o)->pattern);  // Value（str|bytes）
}
// decimal Context：flags/traps 两个 Set + with 暂存槽。
static void gc_trav_decctx(VM& vm, GCObject* o) {
  DecCtx* c = (DecCtx*)o;
  gc_mark_obj(vm, &c->flags);
  gc_mark_obj(vm, &c->traps);
  gc_mark_value(vm, &c->saved);  // Value（VAL_NONE/零值常态，mark 自判）
}
static void gc_trav_dictview(VM& vm, GCObject* o) { gc_mark_obj(vm, &((DictView*)o)->d); }
static void gc_trav_mappingproxy(VM& vm, GCObject* o) { gc_mark_obj(vm, &((MappingProxy*)o)->d); }
// memoryview（本次轮）：owner 挂根——视图活着 ⇒ 基对象必活（释放钩子据此才可归还导出计数）
static void gc_trav_memview(VM& vm, GCObject* o) { gc_mark_value(vm, &((MemView*)o)->owner); }
static void gc_trav_rematch(VM& vm, GCObject* o) {
  ReMatch* m = (ReMatch*)o;
  gc_mark_value(vm, &m->subject);
  gc_mark_obj(vm, &m->re);
}
static void gc_trav_super(VM& vm, GCObject* o) {
  Super* sp = (Super*)o;
  gc_mark_obj(vm, &sp->cls);
  gc_mark_value(vm, &sp->obj);
  gc_mark_value(vm, &sp->bind);  // 元类方法里 = 被实例化的类
}
// _csv：三对象脚本引用。
static void gc_trav_csvdialect(VM& vm, GCObject* o) {
  CsvDialect* d = (CsvDialect*)o;
  gc_mark_obj(vm, &d->lineterminator);
}
static void gc_trav_csvreader(VM& vm, GCObject* o) {
  CsvReader* r = (CsvReader*)o;
  gc_mark_value(vm, &r->input_iter);
  gc_mark_value(vm, &r->dialect);
  gc_mark_value(vm, &r->fields);
}
static void gc_trav_csvwriter(VM& vm, GCObject* o) {
  CsvWriter* w = (CsvWriter*)o;
  gc_mark_value(vm, &w->write);
  gc_mark_value(vm, &w->dialect);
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

// ---------------- 根枚举 ----
// aio_post 队列的 mark 回调（只置灰；禁分配、禁 VM api——GC 标记期持队列锁）
static void gc_mark_posts_cb(void* ud, Value* slot) {
  gc_mark_value(*(VM*)ud, slot);
}
void gc_mark_abi_handles(VM& vm) {
  for (uint32_t i = 0; i < vm.abi_temp_n; i++)
    if (vm.abi_temp[i].v != VAL_NONE) gc_mark_value(vm, &vm.abi_temp[i].v);
  for (uint32_t i = 0; i < vm.abi_perm_n; i++)
    if (vm.abi_perm[i].v != VAL_NONE) gc_mark_value(vm, &vm.abi_perm[i].v);
}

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
    gc_mark_value(vm, &vm.main_co.stack[i]);
  // main 协程的 CI_INIT_RET 帧 init_self（同 gc_trav_coroutine：脚本覆盖 base[0] 时仍须有根）
  for (CallInfo* c = vm.main_co.base_ci.next; c; c = c->next)
    if (ci_init_ret(c)) gc_mark_value(vm, &c->init_self);
  // ============ 运行链显式根============
  // vm.co 与 co->prev 恢复链此前不是任何 GC 边（rf.caller 是 C 栈局部、prev 不入trav）
  if (vm.co && vm.co != &vm.main_co) {
    mark_obj_gray(vm, (GCObject*)vm.co);
    for (Coroutine* p = vm.co->prev; p && p != &vm.main_co; p = p->prev)
      mark_obj_gray(vm, (GCObject*)p);
  }
  gc_mark_obj(vm, &vm.builtins);
  for (uint32_t i = 0; i < vm.compile_roots_n; i++)  // 编译期常量挂根（NK_Bytes 窗口）
    gc_mark_value(vm, &vm.compile_roots[i]);
  gc_mark_obj(vm, &vm.modules);
  for (int i = 0; i < PK_MAX; i++) {
    gc_mark_obj(vm, &vm.prim_types[i]);
    gc_mark_obj(vm, &vm.method_tables[i]);
  }
  gc_mark_obj(vm, &vm.object_type);
  gc_mark_obj(vm, &vm.frozenset_type);
  gc_mark_obj(vm, &vm.empty_tuple);  // 空元组单例（old 出生；major 需根）
  gc_mark_obj(vm, &vm.ext_self);
  gc_mark_obj(vm, &vm.ext_kw);
  for (int i = 0; i < EXC_KIND_COUNT; i++)
    gc_mark_obj(vm, &vm.exc_types[i]);
  // decimal：当前 Context + 脚本注册的信号类（calloc 零值非 VAL_NONE——守卫式判 T_DECCTX/T_TYPE，未初始化即跳过）
  if (v_is_decctx(vm.dec_ctx)) gc_mark_value(vm, &vm.dec_ctx);
  for (int i = 0; i < 9; i++)
    if (v_is_ptr(vm.dec_exc[i]) && v_ptr(vm.dec_exc[i])->tt == T_TYPE)
      gc_mark_value(vm, &vm.dec_exc[i]);
  for (Upvalue* u = vm.open_upvals; u; u = u->next_open) mark_obj_gray(vm, (GCObject*)u);
  // 驻留串可回收：strtab 不再全量挂根
  gc_mark_obj(vm, &vm.gc.del_str);  // "__del__" 预解析缓存（B1 预扫零分配契约——悬垂即 UAF）
  gc_mark_obj(vm, &vm.diag_cache_path);  // 诊断回显路径缓存（借自 Proto.source；str_eq 读悬垂即 UAF）
  for (uint32_t i = 0; i < vm.small_int_strs_hi; i++)  // 整数缓存已用上界（避免每轮固定扫 8208 槽）
    gc_mark_obj(vm, &vm.small_int_strs[i]);
  for (uint32_t i = 0; i < vm.small_cp_strs_hi; i++)  // 单码点 u32str 缓存（0..127，懒填上界）
    gc_mark_obj(vm, &vm.small_cp_strs[i]);
  for (uint32_t i = 0; i < vm.small_char_strs_hi; i++)  // ASCII 单字符常驻单例（0..127，不回收）
    gc_mark_obj(vm, &vm.small_char_strs[i]);
  for (int i = 0; i < RID_COUNT; i++)
    gc_mark_obj(vm, &vm.reserved[i]);
  gc_mark_value(vm, &vm.err);
  // 预置 MemoryError 单例：分配失败零分配直抛的异常对象——常驻根
  gc_mark_value(vm, &vm.mem_err);
  // NotImplemented 单例：prelude 脚本实例，协议判定每每解引用——常驻根
  gc_mark_value(vm, &vm.not_impl);
  gc_mark_value(vm, &vm.last_exc);  // 最近捕获异常（sys.exc_info 现状）
  // 监控状态：vm.mon 是裸指针根（sys.monitoring 的全部回调/缓存都在其内）
  gc_mark_obj(vm, &vm.mon);
  // 元类 __call__ 默认实现的一次性跳过标记（typing 轮 3c）：存活期持有被实例化的类——常驻根
  gc_mark_value(vm, &vm.meta_call_skip);
  // v5：插件类型缓存（per-VM 链；Type 本体随 GC 回收，节点是根登记处）
  for (PluginTypeNode* ptn = vm.plugin_types; ptn; ptn = ptn->next)
    gc_mark_obj(vm, &ptn->type);
  // weak_pending/finals 队根挂（审核轮存量洞修复）
  for (uint32_t i = 0; i < vm.weak_pending_n * 2; i++)
    gc_mark_value(vm, &vm.weak_pending[i]);
  for (uint32_t i = 0; i < vm.gc.finals_n; i++)
    gc_mark_value(vm, &vm.gc.finals[i]);
  // 精确根：main 协程的 HandleScope 根槽。keep 表已删除——分配默认不入根。
  for (uint32_t i = 0; i < vm.main_co.roots_n && i < vm.main_co.roots_cap; i++)
    gc_mark_value(vm, &vm.main_co.roots[i]);
  // ABI v8 句柄表：插件/宿主可见值的根。搬迁时 gc_mark_value 就地写回 AbiHandle::v。
  gc_mark_abi_handles(vm);
  // LocalPin：native/host 栈局部 Value 的自动搬迁根。单线程侵入链；gc_mark_value 直接
  // 写回局部变量，调用方无需 .get()。longjmp 落点已按水位摘除被抛弃帧的节点。
  for (PinNode* lp = vm.local_pins; lp; lp = lp->next)
    if (lp->p) gc_mark_value(vm, lp->p);
  // aio_post 跨线程队列：payload 由宿主队列自持有根（锁内纯枚举，回调只置灰）
  pyl_aio_mark_posts(vm, gc_mark_posts_cb, &vm);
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

// 灰栈溢出残留补标（冷路径）。
// Immix 侧：保守 pin / 禁搬轮 / 搬迁 OOM 回退会把对象强置灰；这些对象没有写进任何
// from-space 缓冲，必须全空间补扫（已转发的 from-space 对象跳过——存活副本在别处）。
static void gc_immix_rescan_cb(void* ctx, mm::GCObject* mo) {
  VM& vm = *static_cast<VM*>(ctx);
  GCObject* o = (GCObject*)mo;
  if (o->marked & GC_FORWARDED) return;
  bool major = vm.gc.phase != GCS_PAUSE;
  uint16_t ep = (uint16_t)((vm.gc.mark_epoch & 3u) << GC_EPOCH_SHIFT);
  if ((o->marked & 0x3) == GC_GRAY &&
      (!major || (o->marked & GC_EPOCH_MASK) == ep))
    gray_push(vm, o);
}
__attribute__((noinline)) static void gc_gray_rescan(VM& vm) {
  uint16_t ep = (uint16_t)((vm.gc.mark_epoch & 3u) << GC_EPOCH_SHIFT);
  bool major = vm.gc.phase != GCS_PAUSE;
  for (GCObject* o = vm.gc.objects; o; o = o->next)
    if ((o->marked & 0x3) == GC_GRAY &&
        (!major || (o->marked & GC_EPOCH_MASK) == ep) && !gray_push(vm, o))
      return;
  GC& g = vm.gc;
  if (g.immix) g.immix->for_each_object(&gc_immix_rescan_cb, &vm);
  auto scan_buf = [&](uint8_t* p, size_t used) -> bool {
    uint8_t* end = p + used;
    while (p < end) {
      GCObject* o = (GCObject*)p;
      uint32_t sz = o->size;
      if (sz < sizeof(GCObject)) return false;  // 链损坏：交给法证，避免死循环
      p += ((size_t)sz + 15u) & ~(size_t)15u;
      if (o->marked & GC_FORWARDED) continue;
      if ((o->marked & 0x3) == GC_GRAY &&
          (!major || (o->marked & GC_EPOCH_MASK) == ep) && !gray_push(vm, o))
        return false;
    }
    return true;
  };
  // 收集期：to-space（含 pending 块）尚未提交到 nrs_used，必须按 nrs_to/nrs_to_used 扫描；
  // 禁搬周期则扫描 nrs_from/nrs_from_used。
  if (g.nrs_to) {
    if (!scan_buf(g.nrs_to, g.nrs_to_used)) return;
  }
  if (g.nrs_from && !g.copy_allowed) {
    if (!scan_buf(g.nrs_from, g.nrs_from_used)) return;
  }
  if (!g.nrs[0]) return;
  // 常规态：major 期间 active 里的幼年对象也可能置灰。
  for (int s = 0; s < 2; s++) {
    if (!scan_buf(g.nrs[s], g.nrs_used[s])) return;
  }
}

// APICHECK：propagate 后不得残留 GRAY（未遍历却按“非死白”存活 → 子对象被误收）。
#ifdef PYLUA_APICHECK
struct ImmixGrayCtx { VM* vm; const char* where; };
static void gc_immix_gray_clean_cb(void* p, mm::GCObject* mo) {
  ImmixGrayCtx* c = static_cast<ImmixGrayCtx*>(p);
  GCObject* o = (GCObject*)mo;
  uint16_t cep = (uint16_t)((c->vm->gc.mark_epoch & 3u) << GC_EPOCH_SHIFT);
  bool cmajor = c->vm->gc.phase != GCS_PAUSE;
  if (o->marked & GC_FORWARDED) return;
  if ((o->marked & 0x3) == GC_GRAY &&
      (!cmajor || (o->marked & GC_EPOCH_MASK) == cep)) {
    fprintf(stderr, "[apicheck] %s: leftover immix GRAY tt=%u o=%p\n",
            c->where, (unsigned)o->tt, (void*)o);
    abort();
  }
}
#endif
static void gc_check_gray_clean(VM& vm, const char* where) {
#ifdef PYLUA_APICHECK
  if (vm.gc.gray_n) {
    fprintf(stderr, "[apicheck] %s: gray stack non-empty (%u)\n", where, vm.gc.gray_n);
    abort();
  }
  uint16_t cep = (uint16_t)((vm.gc.mark_epoch & 3u) << GC_EPOCH_SHIFT);
  bool cmajor = vm.gc.phase != GCS_PAUSE;
  for (GCObject* o = vm.gc.objects; o; o = o->next)
    if ((o->marked & 0x3) == GC_GRAY &&
        (!cmajor || (o->marked & GC_EPOCH_MASK) == cep)) {
      fprintf(stderr, "[apicheck] %s: leftover GRAY tt=%u o=%p\n",
              where, (unsigned)o->tt, (void*)o);
      abort();
    }
  auto chk_buf = [&](uint8_t* p, size_t used) {
    uint8_t* end = p + used;
    while (p < end) {
      GCObject* o = (GCObject*)p;
      uint32_t sz = o->size;
      if (sz < sizeof(GCObject)) break;
      p += ((size_t)sz + 15u) & ~(size_t)15u;
      if (o->marked & GC_FORWARDED) continue;
      if ((o->marked & 0x3) == GC_GRAY &&
          (!cmajor || (o->marked & GC_EPOCH_MASK) == cep)) {
        fprintf(stderr, "[apicheck] %s: leftover nursery GRAY tt=%u o=%p\n",
                where, (unsigned)o->tt, (void*)o);
        abort();
      }
    }
  };
  if (vm.gc.nrs_to) chk_buf(vm.gc.nrs_to, vm.gc.nrs_to_used);
  if (vm.gc.nrs_from && !vm.gc.copy_allowed) chk_buf(vm.gc.nrs_from, vm.gc.nrs_from_used);
  if (vm.gc.nrs[0]) {
    for (int s = 0; s < 2; s++) chk_buf(vm.gc.nrs[s], vm.gc.nrs_used[s]);
  }
  if (vm.gc.immix) {
    ImmixGrayCtx ctx{&vm, where};
    vm.gc.immix->for_each_object(&gc_immix_gray_clean_cb, &ctx);
  }
#else
  (void)vm; (void)where;
#endif
}

static bool rem_grow(VM& vm, GCObject*** arr, uint32_t* cap);static bool rem_push(VM& vm, GCObject*** arr, uint32_t* n, uint32_t* cap, GCObject* o);
// 晋升对象仍持幼年引用：加入记忆集（TOUCHED 双缓冲与 sweep_young 同型）。
static void gc_register_old_young(VM& vm, GCObject* holder) {
  if (!gc_is_old(holder)) return;
  GC& g = vm.gc;
  if (holder->marked & GC_REM_T1) return;
  holder->marked = (uint16_t)((holder->marked & ~GC_AGE_MASK) | AGE_TOUCHED);
  if (!rem_push(vm, &g.remembered, &g.rem_n, &g.rem_cap, holder)) return;
  holder->marked |= GC_REM_T1;
}

// 排空灰栈。溢出过（gray_overflow）：排空后扫堆把残留捞回来再来一轮，直到扫不出残留——sweep 只认黑，进入 sweep 前这里必须收敛。
static void propagate_all(VM& vm, bool minor) {
  GC& g = vm.gc;
  for (;;) {
    while (g.gray_n > 0) {
      GCObject* o = g.gray[--g.gray_n];
      o->marked = (o->marked & ~(uint16_t)0x3u) | GC_BLACK;
      bool pc = vm.gc.in_minor && (o->marked & GC_COPY_PROMOTE);
      bool saved = g.copy_promote;
      g.copy_promote = pc ? 1 : 0;
      g.copy_need_rem = 0;
      traverse_obj(vm, o, minor);
      if (pc && g.copy_need_rem) gc_register_old_young(vm, o);
      g.copy_promote = saved;
      o->marked &= (uint16_t)~GC_COPY_PROMOTE;
    }
    if (!(g.arr_flags & GC_F_GRAY_OVERFLOW)) return;
    g.arr_flags &= (uint8_t)~GC_F_GRAY_OVERFLOW;
    gc_gray_rescan(vm);      // 残留重新入栈（可能再次溢出 → 标志重新置位）
    if (g.gray_n == 0) return;  // 扫不到残留：收敛
  }
}

// ---------------- 回收 ----
// v1 策略（技术方案 §4.3 允许）：STW 全量三色 Mark-Sweep，无白位翻转协议

// ---------------- 清扫（单对象核；整程与增量分片共用） ----
static inline bool gc_is_dying(VM& vm, GCObject* o, bool minor) {
  if (o->marked & GC_FORWARDED) return false;  // from-space 原址已转发=存活（新址在 to-space/老年代）
  bool dead;
  if (minor) {
    dead = (o->marked & 0x3) != GC_BLACK;
    if (gc_is_old(o)) dead = false;  // 分代：OLD/TOUCHED 只交 major
  } else {
    uint16_t ep = (uint16_t)((vm.gc.mark_epoch & 3u) << GC_EPOCH_SHIFT);
    dead = !((o->marked & 0x3) == GC_BLACK && (o->marked & GC_EPOCH_MASK) == ep);
  }
  return dead;
}
// 弱引用/终结器口径的“语义死亡”：pin-only（GC_SEEN，仅被保守 C 栈字定位）视同死亡——
// 对象为裸指针原址保活，但不再算作被程序引用（否则寄存器残留会让 __del__/弱回调永不兑现）。
static inline bool gc_is_dying_semantic(VM& vm, GCObject* o, bool minor) {
  if (minor && (o->marked & GC_SEEN)) return true;
  return gc_is_dying(vm, o, minor);
}

// ============ 协程弱枚举重扫============
// P1-4：挂起协程的跳扫判据。may_young 为 0 表示"上次扫描后栈/roots/gen_* 字段均无幼年引用，
// 且此后未运行"——挂起期间这些位置不会变化，本轮无需重扫（OLD 协程的 trav 在 minor 被跳过，
// 正常情况下 rescan 是它唯一的栈扫描；跳扫只省掉"确定无幼年引用"的重复工作）。
// 幼年判定已并入 traverse（gc_mark_value/gc_mark_obj 置 young_child），不再单独预扫栈。

static void gc_rescan_coroutines(VM& vm, bool atomic) {
  GC& g = vm.gc;
  for (uint32_t i = 0; i < g.co_roots_n; i++) {
    Coroutine* co = (Coroutine*)g.co_roots[i];
    if (co->status == CO_DEAD) continue;
    // 翻白已下移到 atomic 尾部：此处 current_white 仍是本轮旧白，gc_is_dying 会把"未标记的
    // 旧白"（本轮垃圾）误判为活。存活判据改为"已黑/已灰"——mark_roots 之后未着色者即本轮死候选。
    GCObject* oc = (GCObject*)co;
    uint16_t ep = (uint16_t)((g.mark_epoch & 3u) << GC_EPOCH_SHIFT);
    if (atomic) {
      // 只扫本轮（mark_epoch）确实标到的协程：上一轮的 BLACK/GRAY 位在增量窗口里不会复位，
      // 仅凭颜色会把已不可达的挂起协程重新标灰，使其栈把死对象拖成全量回收的活口。
      if ((oc->marked & 0x3) != GC_BLACK && (oc->marked & 0x3) != GC_GRAY) continue;
      if ((oc->marked & GC_EPOCH_MASK) != ep) continue;
    }
    bool parked = co->status == CO_SUSPENDED || co->status == CO_NEW;
    // may_young 只描述"幼年引用"。全量收缩点（atomic）还承担补扫增量窗口内被写入的旧白对象，
    // 那些对象不是幼年、不会抬 may_young，跳扫会让它们逃过本轮 sweep_full（悬垂）。
    if (!atomic && parked && !co->may_young) { g.co_skipped++; continue; }
    // 一次遍历同时得到 may_young：gc_mark_value/gc_mark_obj 对幼年子对象置 young_child，
    // 与旧 gc_co_has_young 的栈/roots/gen_* 检查集合完全一致（省掉第二遍栈扫描）。
    uint8_t yc0 = g.young_child;
    g.young_child = 0;
    if (atomic) mark_obj_gray(vm, oc);  // 幂等早退=已安全
    traverse_obj(vm, oc, false);  // 栈内容：直接重扫（龄/色无关）
    bool young = g.young_child != 0;
    g.young_child = yc0;
    g.co_scanned++;
    // 只有 minor 扫描能测准 young_child（mark 层仅在 in_minor 时置位）。atomic 全量扫
    // 期间恒测不到幼年，若照旧回写会把仍持 nursery 对象的挂起协程清成 may_young=0，
    // 下轮 minor 跳扫 → 其栈上幼年对象无人转发被回收（审计-11 H2）。atomic 不改该标记。
    if (!atomic && parked) co->may_young = young ? 1 : 0;  // 下次挂起期可跳扫
  }
}

// P1-4：挂起协程的栈收缩（Lua luaD_shrinkstack 同型；只动非运行协程）。
// OS 预留栈只 decommit（base 稳定）；非 OS 栈经 stack_translate 平移（CallInfo/open upvalue 同步修正）。
static void gc_shrink_suspended_stacks(VM& vm) {
  for (uint32_t i = 0; i < vm.gc.co_roots_n; i++) {
    Coroutine* co = (Coroutine*)vm.gc.co_roots[i];
    if (co == vm.co) continue;
    if (co->status != CO_SUSPENDED && co->status != CO_NEW) continue;
    stack_shrink_memory(vm, co);
  }
}

// ---- v0.12 P4：__del__ 终结（无复活语义） ----
// 队（alloc_fn 托管；drain 前 GC 不运行——gc 入口先 drain，无回收窗口）返回 false=扩容拿不到内存、未入队（旧块完好）。
static bool finals_push(VM& vm, Value v) {
  GC& g = vm.gc;
  if (g.finals_n == g.finals_cap) {
    uint32_t ncap;
    Value* q = (Value*)gc_arr_grow(vm, g.finals, g.finals_cap, &ncap, sizeof(Value), 16);
    if (!q) return false;
    g.finals = q;
    g.finals_cap = ncap;
  }
  g.finals[g.finals_n++] = v;
  return true;
}
// 判死对象可终结：挂起生成器（执行 finally）或含 __del__ 的实例，且未终结过。
static bool gc_obj_finalize_candidate(VM& vm, GCObject* o) {
  if (o->marked & GC_FINALIZED) return false;
  if (o->tt == T_COROUTINE)
    return ((Coroutine*)o)->status == CO_SUSPENDED;  // 未启动/已死不终结
  if (o->tt != T_INSTANCE) return false;
  Instance* in = (Instance*)o;
  if (!in->type) return false;
  return pyl_type_has_finalizer(vm, in->type);  // O(1) 标志（hook_epoch 随类字典变更刷新）
}

// "__del__" 预解析（gc_check/gc_full 入口——安全点外无回收窗口）。
static void gc_ensure_del_str(VM& vm) {
  if (!vm.gc.del_str) vm.gc.del_str = pyl_str_c(vm, "__del__");
}

static void gc_fix_weakref_referents(VM& vm);
static void gc_clear_revived_weakrefs(VM& vm, bool minor) {
  for (WeakRef* w = vm.weak_head; w; w = w->next) {
    if (gc_is_dying(vm, (GCObject*)w, minor)) continue;
    Value ref = w->referent;
    if (!v_is_ptr(ref)) continue;  // 已清/恒 None
    GCObject* ro = v_ptr(ref);
    if (minor && vm.gc.copy_allowed && (ro->marked & GC_FORWARDED) &&
        (gc_in_nursery_from(vm, ro) || (vm.gc.immix && gc_immix_owns(vm, ro)))) {
      w->referent = v_ptrv((GCObject*)ro->next);
      continue;
    }
    if (!gc_is_dying_semantic(vm, ro, minor)) continue;
    w->referent = VAL_NONE;
    w->callback = VAL_NONE;
  }
}

// 复活一个即将被判死的值（弱引用 referent / 终结器实例）。搬迁式年轻代里"只标灰"
// 不够：from-space 对象即使变黑也会在 nursery 收口时被释放，必须复制到 to-space/老年代。
// 返回存活后的新 Value；非指针/非幼年返回原值并标灰。
static Value gc_resurrect_value(VM& vm, Value v) {
  if (!v_is_ptr(v)) return v;
  GCObject* o = v_ptr(v);
  if (vm.gc.in_minor && vm.gc.copy_allowed) {
    if (gc_in_nursery_from(vm, o)) return v_ptrv(gc_copy_nursery(vm, o));
    // Immix 原址集同理：死亡对象在 gc_immix_finish 会被 sweep，复活必须复制出去
    //（已转发的取转发地址；pinned 对象本轮存活，直接原址返回）。
    if (vm.gc.immix && gc_immix_owns(vm, o)) {
      if (o->marked & GC_FORWARDED) return v_ptrv((GCObject*)o->next);
      return v_ptrv(gc_copy_nursery(vm, o));
    }
  }
  mark_obj_gray(vm, o);
  return v;
}

// 侧表版终结预扫（nursery 部分）：返回 true = 有复活（调用方需 propagate_all）。
// 常规轮：遍历登记表，按转发地址重建；copy 轮未转发表项 = 本轮死亡，候选者复活入队。
// 类型系统代际变化（vm.type_dict_epoch != 快照）→ 保守全扫 from-space 并重建表
// （类可能在实例创建后才挂上 __del__，见 pyl_type_has_finalizer 的按 epoch 缓存）。
static bool gc_nrs_finalizers_pass(VM& vm) {
  GC& g = vm.gc;
  const bool copy = g.copy_allowed != 0;
  bool resurrected = false;
  auto consider = [&](GCObject* o) {
    bool pushed = finals_push(vm, v_ptrv(o));
    if (pushed) o->marked |= GC_FINALIZED;
    Value nv = gc_resurrect_value(vm, v_ptrv(o));
    if (pushed) g.finals[g.finals_n - 1] = nv;
    resurrected = true;
  };
  auto append_copy = [&](GCObject* o) {  // 复活产物：留在 to-space 且未入队才继续登记（重建分支用）
    if (!(o->marked & GC_FORWARDED)) return;
    GCObject* nw = (GCObject*)o->next;
    if (gc_in_nursery_to(vm, nw) && !(nw->marked & GC_FINALIZED))
      nrs_table_push(vm, &g.nrs_finals, &g.nrs_finals_n, &g.nrs_finals_cap, nw,
                     GC_F_NRS_FINALS);
  };
  bool nrs_overflow_scan = (g.arr_flags & GC_F_NRS_FINALS) != 0;
  if (nrs_overflow_scan) g.arr_flags &= (uint8_t)~GC_F_NRS_FINALS;  // 全扫仍失败时下面的 push 会重新置位
  if (nrs_overflow_scan || g.nrs_finals_epoch != vm.type_dict_epoch || g.nrs_finals_epoch == 0) {
    // 权威全扫：清表重建（旧表可能含已晋升/已死指针，全扫保证不漏）
    g.nrs_finals_n = 0;
    uint8_t* p = g.nrs[g.nrs_active];
    uint8_t* end = p + g.nrs_used[g.nrs_active];
    while (p < end) {
      GCObject* o = (GCObject*)p;
      uint32_t sz = o->size;
      if (sz < sizeof(GCObject)) break;
      p += ((size_t)sz + 15u) & ~(size_t)15u;
      GCObject* tgt = (o->marked & GC_FORWARDED) ? (GCObject*)o->next : o;
      if (tgt->tt != T_INSTANCE || (tgt->marked & GC_FINALIZED)) continue;
      Instance* in = (Instance*)tgt;
      if (!in->type || !pyl_type_has_finalizer(vm, in->type)) continue;
      if (o->marked & GC_FORWARDED) {
        if (gc_in_nursery_to(vm, tgt))
          nrs_table_push(vm, &g.nrs_finals, &g.nrs_finals_n, &g.nrs_finals_cap, tgt,
                         GC_F_NRS_FINALS);
      } else if (copy && gc_is_dying(vm, o, true)) {
        consider(o);
        append_copy(o);
      } else {
        nrs_table_push(vm, &g.nrs_finals, &g.nrs_finals_n, &g.nrs_finals_cap, o,
                       GC_F_NRS_FINALS);
      }
    }
    g.nrs_finals_epoch = vm.type_dict_epoch;
    return resurrected;
  }
#ifdef PYLUA_APICHECK
  {
    // 对拍：epoch 未变时 from-space 中每个未入队的候选实例都必须在表内。
    // 临时用 GC_SEEN（从未消费的调试位）标记表项，扫完清位。
    if (g.nrs[0] && g.nrs_used[g.nrs_active]) {
      for (uint32_t i = 0; i < g.nrs_finals_n; i++) {
        GCObject* o = g.nrs_finals[i];
        if (!gc_in_nursery_from(vm, o)) {
          fprintf(stderr, "[apicheck] nrs_finals 表项不在 from-space: %p tt=%u\n",
                  (void*)o, (unsigned)o->tt);
          abort();
        }
        if (o->marked & GC_SEEN) {
          fprintf(stderr, "[apicheck] nrs_finals 表项重复: %p\n", (void*)o);
          abort();
        }
        o->marked |= GC_SEEN;
      }
      uint8_t* p = g.nrs[g.nrs_active];
      uint8_t* end = p + g.nrs_used[g.nrs_active];
      while (p < end) {
        GCObject* o = (GCObject*)p;
        uint32_t sz = o->size;
        if (sz < sizeof(GCObject)) break;
        p += ((size_t)sz + 15u) & ~(size_t)15u;
        if (!(o->marked & GC_FORWARDED) && o->tt == T_INSTANCE &&
            !(o->marked & GC_FINALIZED) && !(o->marked & GC_SEEN)) {
          Instance* in = (Instance*)o;
          if (in->type && pyl_type_has_finalizer(vm, in->type)) {
            fprintf(stderr,
                    "[apicheck] nrs_finals 漏登: in=%p type=%s dying=%d copy=%u\n",
                    (void*)o, in->type->name ? in->type->name->data : "?",
                    (int)gc_is_dying(vm, o, true), (unsigned)g.copy_allowed);
            abort();
          }
        }
      }
      for (uint32_t i = 0; i < g.nrs_finals_n; i++)
        g.nrs_finals[i]->marked &= (uint16_t)~GC_SEEN;
    }
  }
#endif
  uint32_t w = 0;
  for (uint32_t i = 0; i < g.nrs_finals_n; i++) {
    GCObject* o = g.nrs_finals[i];
    if (o->marked & GC_FORWARDED) {
      GCObject* nw = (GCObject*)o->next;
      if (gc_in_nursery_to(vm, nw) && !(nw->marked & GC_FINALIZED)) g.nrs_finals[w++] = nw;
      continue;
    }
    if (!copy) {  // 未搬轮：对象原址保留，表项保留
      g.nrs_finals[w++] = o;
      continue;
    }
    // 复制轮未转发 = 本轮死亡：候选者复活入队；复活副本若仍在 to-space 且未入队则原位保留
    if (!gc_is_dying(vm, o, true) || !gc_obj_finalize_candidate(vm, o)) continue;
    consider(o);
    if (!(o->marked & GC_FORWARDED)) continue;  // 防御：未搬则原址保留（w 处就是 o）
    GCObject* nw = (GCObject*)o->next;
    if (gc_in_nursery_to(vm, nw) && !(nw->marked & GC_FINALIZED)) g.nrs_finals[w++] = nw;
  }
  g.nrs_finals_n = w;
  return resurrected;
}

// Immix 原址集终结预扫：未转发（本轮将死）且带 __del__ 的实例必须复活——它不在
// semispace from-space/nrs_finals 侧表里，只能按块全扫。pinned/禁搬轮对象已强制标黑，
// gc_is_dying 会跳过（本轮存活）。复活走 gc_resurrect_value → 复制到 evac/老年代。
struct ImmixFinalCtx { VM* vm; bool minor; bool resurrected; };
static void gc_immix_finalizer_cb(void* p, mm::GCObject* mo) {
  ImmixFinalCtx* c = static_cast<ImmixFinalCtx*>(p);
  VM& vm = *c->vm;
  GCObject* o = (GCObject*)mo;
  if (o->marked & GC_FORWARDED) return;
  // GC_SEEN = 仅被保守 C 栈字定位（pin-only，minor 独有）：本轮原址保活，但语义上不可达。
  // 可终结实例照常入队 __del__，不做复制（C 裸指针仍指向它，搬走即 UAF）。
  const bool pin_only = c->minor && (o->marked & GC_SEEN) != 0;
  if (!pin_only && !gc_is_dying(vm, o, c->minor)) return;
  if (!gc_obj_finalize_candidate(vm, o)) return;
  bool pushed = finals_push(vm, v_ptrv(o));
  if (pushed) o->marked |= GC_FINALIZED;
  if (!pin_only) {
    Value nv = gc_resurrect_value(vm, v_ptrv(o));
    if (pushed) vm.gc.finals[vm.gc.finals_n - 1] = nv;  // 队列持有搬迁后的地址
  }
  c->resurrected = true;
}
static bool gc_immix_prepare_finalizers(VM& vm, bool minor) {
  if (!vm.gc.immix) return false;
  ImmixFinalCtx c{&vm, minor, false};
  if (minor)
    vm.gc.immix->for_each_collect_object(&gc_immix_finalizer_cb, &c);
  else
    vm.gc.immix->for_each_object(&gc_immix_finalizer_cb, &c);
  return c.resurrected;
}

// 只需在 nursery 收口前抢救"可搬且带 __del__"的实例：非移动幼年/老年代由随后的
// major 预扫处理（提前加入会改变 __del__/close 的兑现时机，破坏生成器回收语义）。
static void gc_prepare_finalizers_nursery(VM& vm) {
  GC& g = vm.gc;
  if (!g.nrs[0] && !g.immix) return;
  bool resurrected = g.nrs[0] ? gc_nrs_finalizers_pass(vm) : false;
  if (g.immix && gc_immix_prepare_finalizers(vm, true)) resurrected = true;
  if (!resurrected) return;
  propagate_all(vm, false);
  if (g.copy_allowed) gc_fix_weakref_referents(vm);
  gc_clear_revived_weakrefs(vm, true);
}

// __del__ 终结预扫（propagate 后 sweep 前，与 gc_clear_weakrefs 同位）。
// 注意：可搬幼年对象走 semispace，不在 objects 链上——minor 阶段必须额外扫 from-space，
// 否则它们的 __del__ 永远发现不了（nursery 收口会直接释放其 payload）。
static void gc_prepare_finalizers(VM& vm, bool minor) {
  GC& g = vm.gc;
  bool resurrected = false;
  auto consider = [&](GCObject* o) {
    if (o->marked & GC_FORWARDED) return;  // 已复制：存活
    if (!gc_is_dying(vm, o, minor)) return;
    if (!gc_obj_finalize_candidate(vm, o)) return;
    // 入队与 FINALIZED 位配对：入队成功才置位（置了位却没入队=该实例永不终结）。
    bool pushed = finals_push(vm, v_ptrv(o));
    if (pushed) o->marked |= GC_FINALIZED;
    Value nv = gc_resurrect_value(vm, v_ptrv(o));
    if (pushed) g.finals[g.finals_n - 1] = nv;  // 队列持有搬迁后的地址
    resurrected = true;
  };
  for (GCObject* o = g.objects; o && (!minor || !gc_is_old(o)); o = o->next) consider(o);
  // semispace 驻留者：minor 阶段用侧表（gc_nrs_finalizers_pass，含类型代际变化的保守全扫）；
  // major 时 nursery 也可能非空（MoveFreeze/no_move 只复位颜色、原址保留），仍走全扫。
  if (minor) {
    if (g.nrs[0] && g.nrs_used[g.nrs_active] > 0 && gc_nrs_finalizers_pass(vm)) resurrected = true;
    if (g.immix && gc_immix_prepare_finalizers(vm, true)) resurrected = true;
  } else {
    if (g.nrs[0] && g.nrs_used[g.nrs_active] > 0) {
      uint8_t* p = g.nrs[g.nrs_active];
      uint8_t* end = p + g.nrs_used[g.nrs_active];
      while (p < end) {
        GCObject* o = (GCObject*)p;
        uint32_t sz = o->size;
        if (sz < sizeof(GCObject)) break;
        p += ((size_t)sz + 15u) & ~(size_t)15u;
        consider(o);
      }
    }
    // major（MoveFreeze 下 full minor 被跳过、Immix 原址保留）：按块全扫未标黑的带
    // __del__ 实例并入队。Immix 不被本轮 major 清扫，入队根保证它随后的存活。
    if (g.immix && gc_immix_prepare_finalizers(vm, false)) resurrected = true;
  }
  if (resurrected) {
    // 复活对象可能被晋升为 OLD：必须完整遍历其子图（minor_skip_old=false），
    // 否则 GC_COPY_PROMOTE 的幼年子对象不会复制、from-space 收口后即悬垂。
    propagate_all(vm, false);
    if (minor && g.copy_allowed) gc_fix_weakref_referents(vm);
    gc_clear_revived_weakrefs(vm, minor);  // 复活子图里的弱引用：referent 仍将死者清空
  }
}

// 释放核（strtab 摘除 / open upvalue 摘链 / co_roots 摘除 / payload / 投毒 / 归还）
static void gc_pool_free(VM& vm, GCObject* o);  // 小对象回 size-class 池（定义见「分配」段）
// 从记忆集双缓冲摘除（对象死亡时调用）：major 不再整体丢弃记忆集，死 holder 的条目若不摘除，
// 下一轮 minor 会遍历已释放内存。死 holder 的条目本就罕见（不可达对象仍在被写入），线性扫描
// 的实际成本近似为零；顺带清掉在列位，避免位残留挡住后续屏障登记。
static void gc_rem_erase(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  // 第一轮缓冲里的条目必有在列位；位未置时只需查第二轮（rem2 条目按设计不带该位）。
  bool in_rem1 = (o->marked & GC_REM_T1) != 0;
  o->marked &= (uint16_t)~GC_REM_T1;
  if (in_rem1 && g.rem_n) {
    uint32_t w = 0;
    for (uint32_t i = 0; i < g.rem_n; i++)
      if (g.remembered[i] != o) g.remembered[w++] = g.remembered[i];
    g.rem_n = w;
  }
  if (g.rem2_n) {
    uint32_t w = 0;
    for (uint32_t i = 0; i < g.rem2_n; i++)
      if (g.remembered2[i] != o) g.remembered2[w++] = g.remembered2[i];
    g.rem2_n = w;
  }
}
static inline void gc_object_free(VM& vm, GCObject* o) {
  if (!vm.gc.pool_off && o->size <= GC_POOL_MAX) gc_pool_free(vm, o);
  else vm.alloc_fn(vm.alloc_ud, o, o->size, 0);
}
static void sweep_release(VM& vm, GCObject* o) {
  gc_rem_erase(vm, o);  // 死 holder 不得留在记忆集（major 不再整体丢弃缓冲）
#ifdef PYL_VM_TRACE
      {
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
      report_still_referenced(vm, o);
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
      if (o->tt == T_UPVAL && ((Upvalue*)o)->slot != &((Upvalue*)o)->closed) {
      // 开放 upvalue 链摘除（已闭合 upvalue 不在 open_upvals 上，跳过 O(N) 扫描）。
      Upvalue** ul = &vm.open_upvals;
      while (*ul) {
        if (*ul == (Upvalue*)o) {
          *ul = (*ul)->next_open;
          break;
        }
        if (!(*ul)->slot) { ul = &(*ul)->next_open; continue; }  // 空防御
        if ((uintptr_t)(*ul)->slot < (uintptr_t)((Upvalue*)o)->slot) break;
        ul = &(*ul)->next_open;
      }
      }
  if (o->tt == T_COROUTINE) {  // P1-4：协程根链摘除（swap-remove；协程量级小）
#ifdef PYLUA_APICHECK
    {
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
  if (o->tt == T_DICT) {
    extern thread_local uintptr_t pyl_dbg_dead_ptrs[512];
    extern thread_local unsigned pyl_dbg_dead_n;
    pyl_dbg_dead_ptrs[pyl_dbg_dead_n % 512] = (uintptr_t)o;
    pyl_dbg_dead_n++;
  }
#endif
  if (g_gc_has_payload[o->tt]) gc_free_payload(vm, o);
  gc_uid_erase(vm, o);  // 惰性身份随对象死亡删除（地址复用不得继承旧 uid）
  if (vm.gc.poison) o->tt = 0xFF;  // 法证投毒（PYLUA_GC_POISON=1）：滞后标记必响
  gc_object_free(vm, o);
}

// major 幸存者收尾：统一升 OLD（整程幸存即老年代——Lua fullgc 后同型；此后新分配才是 NEW）、色重置当前白、old_bytes 记账。
// GC_REM_T1 必须保留：清扫窗口内写屏障登记的 OLD→幼年边要活到下一轮 minor（旧版在这里连同
// 记忆集一起清位，导致 major_finish 只能整堆重登记）。
static inline void sweep_survive_major(VM& vm, GCObject* o) {
  o->marked = (uint16_t)((o->marked & ~GC_AGE_MASK) | AGE_OLD);
  o->marked = (uint16_t)((o->marked & ~(uint16_t)0x3u) | g_white(vm));
  vm.gc.total_bytes += o->size;
  vm.gc.old_bytes += o->size;
}

// 整程清扫（major 专用；link 指针走全链）。
// 增量 SWEEP：见 gc_sweep_begin/gc_sweep_step（待扫链与主链分离，清扫期新分配不受影响）。

// 记忆集缓冲扩容（t1=remembered / t2=remembered2）：失败置 rem_overflow 并返回 false，漏登记边由下次全量标记兜底
__attribute__((noinline)) static bool rem_grow(VM& vm, GCObject*** arr, uint32_t* cap) {
  GC& g = vm.gc;
  uint32_t ncap;
  GCObject** q = (GCObject**)gc_arr_grow(vm, *arr, *cap, &ncap, sizeof(GCObject*), 64);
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
static void gc_bump_move_epoch(VM& vm);  // 地址键代际推进（释放/搬迁后调用）
static void sweep_young(VM& vm) {
  GC& g = vm.gc;
  gc_guard_snapshot(vm);
  GCObject* yh = nullptr, **yt = &yh;  // 幸存·幼年（NEW→SURVIVAL）
  GCObject* oh = nullptr, **ot = &oh;  // 幸存·晋升（→OLD）
  GCObject* ylast = nullptr;           // 幼年前缀尾（扫描重建边界）
  size_t young_sum = 0;                // 仍为幼年的存活字节（不含晋升）
  uint32_t released = 0;
  g.total_bytes = g.old_bytes;
  GCObject* o = g.objects;
  while (o && !gc_is_old(o)) {
    GCObject* nxt = o->next;
    if (gc_is_dying(vm, o, true)) {  // __del__ 实例已由 gc_prepare_finalizers 预先复活
      sweep_release(vm, o);
      released++;
      o = nxt;
      continue;
    }
    uint16_t age = o->marked & GC_AGE_MASK;
    if (age == AGE_NEW) {
      o->marked = (o->marked & ~GC_AGE_MASK) | AGE_SURVIVAL;
      *yt = o; yt = &o->next; ylast = o;
      young_sum += o->size;
    } else {
      o->marked = (o->marked & ~GC_AGE_MASK) | AGE_OLD;
      // 🔴 晋升窗口补登记：容器在 SURVIVAL 期收的幼年子对象（插入时容器未老——分代屏障 no-op）随容器晋升失去下轮 minor 的遍历（OLD 跳过）→ 子对象以 SURVIVAL 龄被扫（模块 globals dict 的 def 值悬垂；apicheck validate 实证 tt=0xFF 投毒位 + 死龄 SURVIVAL）。Lua 5.4 G_OLD0 过渡龄+grayagain 同型：晋升容器补扫至子对象齐龄。trav_none（str/int/range/slice 标量）无引用免登记；协程登记冗余但无害（roots 本就永续重扫）
      if (g_gc_trav[o->tt] != gc_trav_none) {
        o->marked = (o->marked & ~GC_AGE_MASK) | AGE_TOUCHED;
        // 失败→rem_overflow：下轮 minor 改全量。已在列（屏障已登记）则免重复入队。
        if (!(o->marked & GC_REM_T1) && rem_push(vm, &g.remembered, &g.rem_n, &g.rem_cap, o))
          o->marked |= GC_REM_T1;
      }
      g.old_bytes += o->size;
      *ot = o; ot = &o->next;
    }
    o->marked = (uint16_t)((o->marked & ~(uint16_t)0x3u) | g_white(vm));
    g.total_bytes += o->size;
    o = nxt;
  }
  GCObject* b = o;
  *yt = oh ? oh : b;
  *ot = b;
  g.objects = yh ? yh : (oh ? oh : b);
  g.young_last = ylast;
  g.old_head = oh ? oh : b;
  g.young_bytes = young_sum;
  // 幼年非搬对象释放回 size-class 池：地址会被后续分配复用。IC 的 key1 是裸地址，
  // 不推进代际的话新对象顶替旧地址会假命中旧槽（返回错值/错方法/写错槽）。
  if (released) gc_bump_move_epoch(vm);
}

// ---------------- 增量 major 状态机 ----
// PAUSE →（触发）major_start
static void major_finish(VM& vm);
static void gc_bump_move_epoch(VM& vm);  // 地址键代际推进（清扫释放后由 gc_sweep_step 调用）

// 返回 false=灰栈拿不到最小容量、周期未启动（什么都不动）。
// 翻白不在这里做：增量窗口内新分配对象若出生即为新白，本轮 sweep_full 会把它当活口晋升 OLD，
// 而它引用的旧白子图已在本轮被回收——浮垃圾带着悬垂子指针进入老年代（weakref/__del__ 可再触达）。
// 翻白下移到 major_atomic 的 propagate_all 之后：窗口内新对象出生为旧白，atomic 根重扫/写屏障
// 先把可达者标黑，再翻白把未着色的旧白统一判死，垃圾当轮收掉。
static void gc_immix_major_root_cb(void* ctx, mm::GCObject* mo) {
  mark_obj_gray_force(*static_cast<VM*>(ctx), (GCObject*)mo);
}
static bool major_start(VM& vm) {
  GC& g = vm.gc;
  // 增量 major 期间不再分配 nursery（见 gc_alloc），入口先把现存 nursery 晋升干净，
  // 否则 major 的 sweep_full 会把幼年 holder 提为 OLD 而留下未登记的 OLD→nursery 边。
  // MoveFreeze 下 copy_allowed=0，full minor 只复位颜色、nursery 原址保留（无可晋升）——
  // 跳过这次纯空转；紧随的 major 标记同样覆盖 nursery 可达对象，major_finish 负责补登记/复位颜色。
  // Immix 原址集也算 nursery 非空：immix-only 时同样要先收口（可达者晋升、死亡者 sweep），
  // 否则 major 清扫只认 objects 链，Immix 垃圾要拖到下一轮 minor。
  bool nursery_nonempty = (g.nrs[0] && g.nrs_used[g.nrs_active]) ||
                          (g.immix && g.immix->used_bytes() > 0);
  if (g.move_freeze == 0 && nursery_nonempty) {
    g.force_move++;
    gc_minor_impl(vm, true);
    g.force_move--;
  }
  if (!gc_gray_ready(vm)) return false;
  // 新 major 周期：epoch 递增，旧周期的黑/灰一律视为未标记；不需要 O(heap) 颜色复位。
  g.mark_epoch = (uint8_t)(g.mark_epoch % 3u + 1u);
  g.gray_n = 0;
  g.phase = GCS_PROPAGATE;
  gc_mark_roots(vm, false);
  return true;
}

// 增量 SWEEP（定义见 major_finish 之后）：原子收尾把整链摘下作为待扫链，之后由安全点
// 按预算步进；complete=true 时在同一次调用里扫完（显式 gc.collect / OOM 补救的 STW 语义）。
static void gc_sweep_begin(VM& vm);
static bool gc_sweep_step(VM& vm, size_t budget);
static void gc_sweep_complete(VM& vm);

static void major_atomic(VM& vm, bool complete) {
  gc_mark_roots(vm, false);  // 重扫根：增量窗口内被栈新引用的对象补灰
  gc_rescan_coroutines(vm, true);  // 弱枚举收敛点：活协程重扫，不可达者交清扫
  // 增量期开放 upvalue 可能已变黑而其宿主协程将死：显式重标 *u->slot 防清扫误收活值
  for (Upvalue* u = vm.open_upvals; u; u = u->next_open)
    if (u->slot) gc_mark_value(vm, u->slot);
  propagate_all(vm, false);
  gc_check_gray_clean(vm, "major_atomic");
  // 可达子图已全部标黑后翻白：此后 g_other 才是本轮死色。清扫依赖该顺序，
  // gc_clear_weakrefs / gc_prepare_finalizers 也必须在翻白之后才能正确判死。
  vm.gc.current_white ^= 1;
  gc_clear_dead_stack_slices(vm);  // Lua ② atomic 死区清写（sweep 释放后残值不再可被圈回活窗）
  gc_clear_weakrefs(vm, false);
  gc_prepare_finalizers(vm, false);
  gc_detach_dead_memviews(vm, false);
  // Immix 保活对象（保守 pin/禁搬轮原址保留者，不在任何精确根上）的老年代子图必须随
  // major 一起标活：major 只扫 objects 链，子对象若被清而 Immix 对象仍原址存活（pin-only/
  // no_copy 轮还会再遍历它），下一轮就沿悬垂槽写内存（665_raise_from_move：外层 List 仅
  // pin 保活 → 内层 List 被 major 收掉 → 复用的索引表被 GC 对象头踩写）。必须排在终结/
  // 弱引用/视图判死之后：提前染色会让语义已死的实例/视图逃过 __del__、弱回调与 detach。
  // 只根化 pin 表（=本轮被保留的对象），不整块遍历：否则临时容器把老年代子对象拖成活口，
  // 延迟回收（584/585 的插件 mark 统计口径）。
  if (vm.gc.immix) {
    if (vm.gc.immix_pin_overflow) {  // pin 表不完整：保守起见整块根化
      vm.gc.immix->for_each_object(&gc_immix_major_root_cb, &vm);
    } else {
      for (uint32_t i = 0; i < vm.gc.immix_pinned_n; i++)
        mark_obj_gray_force(vm, vm.gc.immix_pinned[i]);
    }
    propagate_all(vm, false);
  }
  gc_sweep_begin(vm);
  if (complete) gc_sweep_complete(vm);
}

// 冻结/禁搬（MoveFreeze、no_move 且未 force_move）下的全量回收收尾：nursery 无法晋升，
// 此刻仍存在 OLD→幼年边。"major 收尾丢记忆集"的前提（全堆已 AGE_OLD、无 OLD→幼年边）
// 不成立，整段重新登记（保守：两个缓冲都填，最多两轮 minor 全扫，非常态路径）。
static void gc_register_all_old(VM& vm) {
  GC& g = vm.gc;
  for (GCObject* o = g.objects; o; o = o->next) {
    // 覆盖"非 nursery 的全部容器"：老年代 + g.objects 上的年轻非搬对象（PROPAGATE 期新建/
    // 尚未晋升者）——OOM 重建时后者的精确边同样可能丢失。
    if (g_gc_trav[o->tt] == gc_trav_none) continue;
    if (gc_is_nursery_object(vm, o)) continue;
    if (o->marked & GC_REM_T1) continue;
    o->marked = (uint16_t)((o->marked & ~GC_AGE_MASK) | AGE_TOUCHED);
    if (rem_push(vm, &g.remembered, &g.rem_n, &g.rem_cap, o)) o->marked |= GC_REM_T1;
  }
}

// ---------------- payload 记账（P0-2） ----------------
// 活着对象的外置块字节数（与 GCObject::size 分开）。只覆盖引擎已知所有权的块；
// Proto 的编译期数组、协程栈等一次性/特殊内存不计（见审计报告 §2/P0-2 的范围说明）。
static size_t gc_payload_size_of(GCObject* o) {
  switch (o->tt) {
    case T_LIST: {
      List* l = (List*)o;
      return (l->items && l->items != l->inline_items)
                 ? (size_t)l->cap * sizeof(Value) : 0;
    }
    case T_DICT: {
      Dict* d = (Dict*)o;
      size_t eb = d->entries
                      ? (size_t)d->ecap * (sizeof(Entry) + (d->generic ? sizeof(uint64_t) : 0))
                      : 0;
      return eb + (size_t)d->icap * sizeof(uint32_t);
    }
    case T_BYTEARRAY: return ((ByteArray*)o)->cap;
    case T_ARRAY: {
      Array* a = (Array*)o;
      return (size_t)a->cap * arr_itemsize(a);
    }
    case T_INSTANCE: {
      Instance* in = (Instance*)o;
      size_t n = (in->slots && !inst_slots_inline(in))
                     ? (size_t)inst_cap(in) * sizeof(Value) : 0;
      if (inst_has_ext(in)) n += sizeof(InstanceExt);
      return n;
    }
    case T_SHAPE: {
      size_t n = 0;
      for (ShapeEdge* e = ((Shape*)o)->edges; e; e = e->next) n += sizeof(ShapeEdge);
      return n;
    }
    case T_LRU: {
      LruCache* c = (LruCache*)o;
      return c->slots ? (size_t)c->cap * sizeof(LruSlot) : 0;
    }
    default: return 0;
  }
}

// 存活对象重算（major_finish：抹平分配/释放点漏记或双记的漂移）。O(heap)，与 major 同量级。
struct PayloadCountCtx { size_t n; };
static void gc_payload_count_cb(void* p, mm::GCObject* mo) {
  static_cast<PayloadCountCtx*>(p)->n += gc_payload_size_of((GCObject*)mo);
}
static void gc_recount_payload(VM& vm) {
  GC& g = vm.gc;
  size_t n = 0;
  for (GCObject* o = g.objects; o; o = o->next) n += gc_payload_size_of(o);
  if (g.nrs[0]) {
    for (int s = 0; s < 2; s++) {
      uint8_t* p = g.nrs[s];
      uint8_t* end = p + g.nrs_used[s];
      while (p < end) {
        GCObject* o = (GCObject*)p;
        uint32_t sz = o->size;
        if (sz < sizeof(GCObject)) break;
        p += ((size_t)sz + 15u) & ~(size_t)15u;
        n += gc_payload_size_of(o);
      }
    }
  }
  if (g.immix) {
    PayloadCountCtx c{n};
    g.immix->for_each_object(&gc_payload_count_cb, &c);
    n = c.n;
  }
  g.payload_bytes = n;
  if (n > g.payload_peak) g.payload_peak = n;
}

// （gc_clear_rem_bits 已移除：记忆集不再在 major_finish 整体丢弃，见 gc_sweep_begin。）

static void major_finish(VM& vm) {
  GC& g = vm.gc;
  g.phase = GCS_PAUSE;
  g.sweep_list = nullptr;  // 清扫已完成：待扫链必空（防御性复位）
  g.sweep_cur = nullptr;
  g.sweep_link = nullptr;
  // 记忆集跨 major 保留：其中是真实的"非 nursery holder → 年轻子对象"精确边，下一轮
  // minor 仍要使用；本轮死亡 holder 的条目已在 sweep_release 摘除（gc_rem_erase）。
  // OOM 残留/禁搬期保留的 nursery 未入 objects 链：清扫开始前已存在的字节在 total 清零时被
  // 抹掉，收尾补记；清扫期新分配的 nursery 对象出生时已计 total，不能重复加（用 sweep_nrs0）。
  // 记下进入 SWEEP 时 nursery 是否非空：非空说明 major_start 因 MoveFreeze 跳过了晋升式
  // full minor。若冻结在增量窗口内解除，收尾的 move_freeze 判据会失灵而漏掉 gc_register_all_old
  // （nursery 里仍有对象、OLD→幼年边无人登记 → 下轮 minor 悬垂；审计-11 H1）。
  bool nrs_pre_sweep = g.sweep_nrs0 != 0;
  g.total_bytes += g.sweep_nrs0;
  g.sweep_nrs0 = 0;
  g.young_bytes = g.nrs_bytes;
  // 下列两种情形必须保守整堆重登记（O(heap) 罕见路径）：
  //  · 记忆集登记曾失败（OVERFLOW/PENDING）：原子标记只证明本轮可达性，下一轮 minor 仍需
  //    精确边——重建失败则标志保留，下次 full 再试；
  //  · 冻结/禁搬轮：nursery 原址保留且无复制晋升，边只能全量重建。
  bool rem_lost = (g.arr_flags & (GC_F_REM_OVERFLOW | GC_F_REM_PENDING)) != 0;
  bool nursery_kept = nrs_pre_sweep ||
                      (g.nrs[0] && g.nrs_used[g.nrs_active] &&
                       (g.move_freeze != 0 || (g.no_move && !g.force_move)));
  if (rem_lost || nursery_kept) {
    // 先清标志再重建：失败时 rem_grow 会重新置 GC_F_REM_OVERFLOW（下一轮 full 再试）。
    g.arr_flags &= (uint8_t)~(GC_F_REM_OVERFLOW | GC_F_REM_PENDING);
    gc_register_all_old(vm);
  }
  g.young_seen = 0;
  g.step_debt = 0;
  g.minor_count++;
  g.minor_since_major = 0;  // 阈值只数"上次 major 之后的 minor"：旧版用累计数 → ≥16 后每轮 minor 立即触发 major
  g.live_bytes_last_major = g.total_bytes;
  gc_recount_payload(vm);  // 抹平 payload 记账漂移（O(heap)，与 major 同量级）
  g.live_payload_last_major = g.payload_bytes;
  gc_pool_sweep(vm);       // 整类空闲的 size-class slab 归还（峰值后内存回落）
  if (g.old_limit_bytes)
    g.old_limit_armed = g.old_bytes <= g.old_limit_bytes - g.old_limit_bytes / 8;
  // MoveFreeze/no_move 下整程保留 nursery（无法晋升）：major 标记把存活对象染成 GC_BLACK，
  // 而 sweep_survive_major 只复位 objects 链；不复位 nursery 颜色，下一轮禁搬 minor 的
  // mark_obj_gray 会因黑色早退，漏标其间新增的子对象，sweep_young 将其回收后留下悬垂。
  if (g.nrs[0] && g.nrs_used[g.nrs_active]) gc_nursery_reset_colors(vm);
  gc_update_thresholds(vm);
#ifdef PYLUA_APICHECK
  gc_uid_check_live(vm);
#endif
}

// ---- 增量 SWEEP：待扫链与主链分离 ----
// 原子收尾（major_atomic）把整链摘下放进 sweep_list；此后清扫期间新分配（gc_link_old）
// 只进主链 g.objects，不会被本轮清扫判死/重复记账。幸存者边走边头插回 g.objects，
// 链完后两链自然合一（全部 AGE_OLD）。这样既消除了"清扫游标与新对象插入"的竞争，
// 也不需要把新对象强制染色——它们根本不参与本轮判定，下轮 major 由 epoch 递增复位。
static void gc_sweep_begin(VM& vm) {
  GC& g = vm.gc;
  gc_guard_snapshot(vm);
  // 记忆集不在 atomic 清空：其中可能含"老/非 nursery 年轻 holder → 年轻子对象"的精确边，
  // 下一轮 minor 仍需要（清空会让 g.objects 上的年轻非搬对象被老 holder 独占时失联）。
  // major_finish 也不再整堆重登记；清扫期新产生的边由写屏障追加。本轮死亡 holder 的
  // 条目在 sweep_release 里摘除（见 gc_rem_erase）。
  g.sweep_list = g.objects;
  g.objects = nullptr;
  g.young_last = nullptr;
  g.old_head = nullptr;
  g.total_bytes = 0;  // 幸存者在本轮清扫中重新记账（新分配对象出生时已记账）
  g.old_bytes = 0;
  g.sweep_nrs0 = g.nrs_bytes;  // 清扫期 nursery 可能继续增长：收尾只补记进入时已有的部分
  g.sweep_cur = g.sweep_list;
  g.sweep_link = nullptr;
  g.phase = GCS_SWEEP;
}
// 步进预算按对象数计；返回 true=清扫完成（已调用 major_finish）。
static bool gc_sweep_step(VM& vm, size_t budget) {
  GC& g = vm.gc;
  if (g.phase != GCS_SWEEP) return true;
  uint32_t released = 0;
  while (g.sweep_list && budget--) {
    GCObject* o = g.sweep_list;
    g.sweep_list = o->next;  // 先摘头（sweep_release 会释放 o）
    if (gc_is_dying(vm, o, false)) {
      sweep_release(vm, o);
      released++;
      continue;
    }
    // 幸存：头插回主链（清扫期 young_last 恒空；用边界式插入保持"幼年前缀在前"不变式）
    GCObject** link = g.young_last ? &g.young_last->next : &g.objects;
    o->next = *link;
    *link = o;
    g.old_head = o;
    sweep_survive_major(vm, o);
  }
  // 本轮释放了对象：地址可能被之后的分配复用——在返回解释器前推进地址键代际，
  // 使清扫前填入的 IC（key1=旧地址）整批失效（否则新对象顶替旧地址会假命中）。
  if (released) gc_bump_move_epoch(vm);
  g.sweep_cur = g.sweep_list;
  if (g.sweep_list) return false;  // 本轮预算用完，下个安全点继续
  g.sweep_list = nullptr;
  g.sweep_cur = nullptr;
  g.sweep_link = nullptr;
  g.young_last = nullptr;  // 整程后全部幸存者均为 OLD：幼年前缀消失，边界重置
  g.old_head = g.objects;
  major_finish(vm);
  return true;
}
static void gc_sweep_complete(VM& vm) {
  while (!gc_sweep_step(vm, (size_t)-1)) {
  }
}

static void major_step(VM& vm, size_t budget) {
  GC& g = vm.gc;
  if (g.phase != GCS_PROPAGATE) return;
  while (g.gray_n && budget--) {
    GCObject* o = g.gray[--g.gray_n];
    o->marked = (uint16_t)((o->marked & ~(uint16_t)0x3u) | GC_BLACK);
    traverse_obj(vm, o, false);
  }
  if (!g.gray_n) major_atomic(vm, false);  // 灰空 → 原子收尾（进入增量清扫）
}

// 死 MemView 的 owner 清理：必须在 sweep_young / sweep_full / nursery 重置前做，避免按释放顺序读到已释放的
// ByteArray/Array（nursery 的 bump 顺序是“先 owner 后 view”，与 objects 链的头插顺序相反）。
// 单个视图的 owner 修正（semispace/Immix owner 共用）：搬迁轮把 owner 指向存活副本；
// owner 本轮死亡则清空（死亡视图不再归还导出计数）；存活/pin/禁搬轮原样保留。
static void gc_memview_fix_owner(VM& vm, MemView* m, bool minor) {
  GC& g = vm.gc;
  if (m->released || !v_is_ptr(m->owner)) return;
  GCObject* ow = v_ptr(m->owner);
  if (!minor) {
    if (gc_is_dying(vm, ow, false)) m->owner = VAL_NONE;
    return;
  }
  if (g.immix && gc_immix_owns(vm, ow)) {
    // Immix owner：已转发 → 指向副本；pinned/禁搬轮（标黑）→ 本轮存活；其余本轮死亡。
    if (g.copy_allowed && (ow->marked & GC_FORWARDED)) {
      m->owner = v_ptrv((GCObject*)ow->next);
    } else if ((ow->marked & 0x3) == GC_BLACK) {
      return;
    } else if (!g.copy_allowed) {
      return;
    } else {
      m->owner = VAL_NONE;
    }
    return;
  }
  if (g.nrs[0] && gc_in_nursery_from(vm, ow)) {
    if (g.copy_allowed && (ow->marked & GC_FORWARDED)) {
      m->owner = v_ptrv((GCObject*)ow->next);
    } else if (!g.copy_allowed && (ow->marked & 0x3) == GC_BLACK) {
      return;
    } else {
      m->owner = VAL_NONE;  // 同轮死亡的 owner：不再归还导出计数
    }
    return;
  }
  if (g.nrs[0] && gc_in_nursery_to(vm, ow)) return;
  if (!gc_is_old(ow) && ((ow->marked & 0x3) != GC_BLACK)) m->owner = VAL_NONE;
}
struct MemViewFixCtx { VM* vm; bool minor; };
static void gc_immix_view_fix_cb(void* p, mm::GCObject* mo) {
  MemViewFixCtx* c = static_cast<MemViewFixCtx*>(p);
  GCObject* o = (GCObject*)mo;
  if (o->tt != T_MEMVIEW) return;
  gc_memview_fix_owner(*c->vm, (MemView*)o, c->minor);
}
static void gc_detach_dead_memviews(VM& vm, bool minor) {
  GC& g = vm.gc;
  auto fix = [&](MemView* m) { gc_memview_fix_owner(vm, m, minor); };
  if (minor && g.nrs[0]) {
#ifdef PYLUA_APICHECK
    // 对拍：from-space 中每个 MemView 都必须在侧表里（GC_SEEN 临时标记，扫完清位）。
    // 表已因扩容 OOM 置位时表项不完整，对拍必然误报——全扫恢复分支会重建（审计-11 H4）。
    if (g.nrs_used[g.nrs_active] && !(g.arr_flags & GC_F_NRS_VIEWS)) {
      for (uint32_t i = 0; i < g.nrs_views_n; i++) {
        GCObject* o = g.nrs_views[i];
        if (!gc_in_nursery_from(vm, o)) {
          fprintf(stderr, "[apicheck] nrs_views 表项不在 from-space: %p tt=%u\n",
                  (void*)o, (unsigned)o->tt);
          abort();
        }
        if (o->marked & GC_SEEN) {
          fprintf(stderr, "[apicheck] nrs_views 表项重复: %p\n", (void*)o);
          abort();
        }
        o->marked |= GC_SEEN;
      }
      uint8_t* p = g.nrs[g.nrs_active];
      uint8_t* end = p + g.nrs_used[g.nrs_active];
      while (p < end) {
        GCObject* o = (GCObject*)p;
        uint32_t sz = o->size;
        if (sz < sizeof(GCObject)) break;
        p += ((size_t)sz + 15u) & ~(size_t)15u;
        if (o->tt == T_MEMVIEW && !(o->marked & GC_SEEN)) {
          fprintf(stderr, "[apicheck] nrs_views 漏登: view=%p forwarded=%d\n",
                  (void*)o, (int)((o->marked & GC_FORWARDED) != 0));
          abort();
        }
      }
      for (uint32_t i = 0; i < g.nrs_views_n; i++)
        g.nrs_views[i]->marked &= (uint16_t)~GC_SEEN;
    }
#endif
    // 侧表：存活视图按转发地址重建；copy 轮未转发 = 本轮死亡 → fix（修正/清空 owner）后
    // 归还导出计数。未搬轮视图原址保留，只做 fix，表项不动。
    uint32_t w = 0;
    if (g.arr_flags & GC_F_NRS_VIEWS) {
      // 表扩容 OOM：表不再可信 → 全扫 from-space 重建（导出计数归还优先于省这一次扫描）
      g.arr_flags &= (uint8_t)~GC_F_NRS_VIEWS;
      g.nrs_views_n = 0;
      uint8_t* p = g.nrs[g.nrs_active];
      uint8_t* end = p + g.nrs_used[g.nrs_active];
      while (p < end) {
        GCObject* o = (GCObject*)p;
        uint32_t sz = o->size;
        if (sz < sizeof(GCObject)) break;
        p += ((size_t)sz + 15u) & ~(size_t)15u;
        if (o->tt != T_MEMVIEW) continue;
        if (o->marked & GC_FORWARDED) {
          GCObject* nw = (GCObject*)o->next;
          if (gc_in_nursery_to(vm, nw))
            nrs_table_push(vm, &g.nrs_views, &g.nrs_views_n, &g.nrs_views_cap, nw,
                           GC_F_NRS_VIEWS);
          continue;
        }
        fix((MemView*)o);
        if (g.copy_allowed) {
          gc_free_memview(vm, o);  // 导出计数归还（owner 已被 fix 指向存活副本或清空）
          o->marked &= (uint16_t)~GC_NRS_TRACKED;
        } else {
          nrs_table_push(vm, &g.nrs_views, &g.nrs_views_n, &g.nrs_views_cap, o,
                         GC_F_NRS_VIEWS);
        }
      }
    } else {
      for (uint32_t i = 0; i < g.nrs_views_n; i++) {
        GCObject* m = g.nrs_views[i];
        if (m->marked & GC_FORWARDED) {
          GCObject* nw = (GCObject*)m->next;
          if (gc_in_nursery_to(vm, nw)) g.nrs_views[w++] = nw;
          continue;
        }
        fix((MemView*)m);
        if (g.copy_allowed) {
          gc_free_memview(vm, m);  // 导出计数归还（owner 已被 fix 指向存活副本或清空）
          m->marked &= (uint16_t)~GC_NRS_TRACKED;
        } else {
          g.nrs_views[w++] = m;
        }
      }
      g.nrs_views_n = w;
    }
  } else if (!minor && g.nrs[0]) {
    // MoveFreeze 下 full minor 无法晋升，major 收尾时 nursery 仍在：views 可能引用即将
    // 被 sweep_full 释放的 objects 链 owner（反向顺序 UAF），同样要在 sweep 前断开。
    for (int s = 0; s < 2; s++) {
      uint8_t* p = g.nrs[s];
      uint8_t* end = p + g.nrs_used[s];
      while (p < end) {
        GCObject* o = (GCObject*)p;
        uint32_t sz = o->size;
        if (sz < sizeof(GCObject)) break;
        p += ((size_t)sz + 15u) & ~(size_t)15u;
        if (!(o->marked & GC_FORWARDED) && o->tt == T_MEMVIEW) fix((MemView*)o);
      }
    }
  }
  for (GCObject* o = g.objects; o && (!minor || !gc_is_old(o)); o = o->next)
    if (o->tt == T_MEMVIEW) fix((MemView*)o);
  // Immix 视图不在 nrs_views 侧表（每轮按块全扫即可）：owner 修正必须早于 gc_immix_finish
  // 的 sweep；死亡视图的导出计数归还在 keep_cb 里做（此时 owner 已指向存活副本或清空）。
  if (minor && g.immix) {
    MemViewFixCtx c{&vm, true};
    g.immix->for_each_collect_object(&gc_immix_view_fix_cb, &c);
  }
}

// 弱引用 referent 的搬迁修正：WeakRef.trav 有意不追 referent（弱语义），所以复制后
// 必须按转发表把指到 from-space 的 referent 改到新地址，否则 r() 会返回悬垂值。
static void gc_fix_weakref_referents(VM& vm) {
  if (!vm.gc.nrs[0] && !vm.gc.immix) return;
  for (WeakRef* w = vm.weak_head; w; w = w->next) {
    if (!v_is_ptr(w->referent)) continue;
    GCObject* r = v_ptr(w->referent);
    if (!(r->marked & GC_FORWARDED)) continue;
    if (gc_in_nursery_from(vm, r) || (vm.gc.immix && gc_immix_owns(vm, r)))
      w->referent = v_ptrv((GCObject*)r->next);
  }
}

// 大对象阈值随 semispace 尺寸联动：clamp(cap/16, 4 KiB, 16 KiB)。
static void gc_update_large_obj_max(GC& g) {
  size_t cap = g.nrs_cap ? g.nrs_cap : (g.nrs_target ? g.nrs_target : (256 * 1024));
  size_t v = cap / 16;
  if (v < 4 * 1024) v = 4 * 1024;
  if (v > 16 * 1024) v = 16 * 1024;
  g.large_obj_max = v;
}

static void gc_free_pending_pair(VM& vm) {
  GC& g = vm.gc;
  if (g.nrs_pending[0]) vm.alloc_fn(vm.alloc_ud, g.nrs_pending[0], g.nrs_pending_cap, 0);
  if (g.nrs_pending[1]) vm.alloc_fn(vm.alloc_ud, g.nrs_pending[1], g.nrs_pending_cap, 0);
  g.nrs_pending[0] = g.nrs_pending[1] = nullptr;
  g.nrs_pending_cap = 0;
}

// 安装预分配 pair：旧 pair 在复制完成后释放；used0 为 to-space 已复制字节。
static void gc_install_pending_pair(VM& vm, size_t used0) {
  GC& g = vm.gc;
  uint8_t* old0 = g.nrs[0];
  uint8_t* old1 = g.nrs[1];
  size_t oldcap = g.nrs_cap;
  g.nrs[0] = g.nrs_pending[0];
  g.nrs[1] = g.nrs_pending[1];
  g.nrs_cap = g.nrs_pending_cap;
  g.nrs_active = 0;
  g.nrs_used[0] = used0;
  g.nrs_used[1] = 0;
  g.nrs_hwm[0] = used0;
  g.nrs_hwm[1] = 0;
  g.nrs_pending[0] = g.nrs_pending[1] = nullptr;
  g.nrs_pending_cap = 0;
  g.nrs_pending_disable = 0;
  g.nrs_resize_status = GCRS_APPLIED;
  g.resize_count++;
  if (old0) vm.alloc_fn(vm.alloc_ud, old0, oldcap, 0);
  if (old1) vm.alloc_fn(vm.alloc_ud, old1, oldcap, 0);
  old0 = nullptr;
  old1 = nullptr;
  if (g.nrs_used[0] > g.nrs_peak) g.nrs_peak = g.nrs_used[0];
  gc_update_large_obj_max(g);
  gc_update_thresholds(vm);
}

// 关闭 nursery：仅在 active 片为空时调用。
static void gc_disable_nursery_now(VM& vm) {
  GC& g = vm.gc;
  if (g.nrs[0]) {
    if (g.nrs[0]) vm.alloc_fn(vm.alloc_ud, g.nrs[0], g.nrs_cap, 0);
    if (g.nrs[1]) vm.alloc_fn(vm.alloc_ud, g.nrs[1], g.nrs_cap, 0);
    g.nrs[0] = g.nrs[1] = nullptr;
  }
  g.nrs_cap = 0;
  g.nrs_active = 0;
  g.nrs_used[0] = g.nrs_used[1] = 0;
  g.nrs_hwm[0] = g.nrs_hwm[1] = 0;
  g.nrs_bytes = 0;
  g.nrs_off = 1;
  g.nrs_pending_disable = 0;
  g.nrs_resize_status = GCRS_APPLIED;
  g.nrs_resize_reason = GCRR_OFF;
  g.nrs_payload_n = 0;  // nursery 已空：侧表不应有条目（防御）
  g.nrs_views_n = 0;
  g.nrs_finals_n = 0;
  g.resize_count++;
  gc_update_thresholds(vm);
}

// from-space 收尾：释放未转发对象的 payload，交换 semispace，重置 to-space 幸存者头。
// nrs_to_is_pending 时 to 指向预分配的新 pair：复制完成后安装新 pair 并释放旧 pair。
static void gc_nursery_finish(VM& vm) {
  GC& g = vm.gc;
  if (!g.nrs[0] && !g.nrs_to_is_pending) { g.nrs_bytes = 0; return; }
  uint8_t* from = g.nrs_from;
  size_t from_used = g.nrs_from_used;
  uint8_t* to = g.nrs_to;
  size_t to_used = g.nrs_to_used;
  bool install_pending = g.nrs_to_is_pending != 0;
  if (!from) {
    from = g.nrs[g.nrs_active];
    from_used = g.nrs_used[g.nrs_active];
  }
  if (!to) {
    to = g.nrs[g.nrs_active ^ 1];
    to_used = 0;
  }
  size_t have = 0;
  // 死对象 payload 释放：侧表驱动（只处理"曾在 nursery 分配过外置载荷"的对象），
  // 替代 from-space 全量扫描。finish 只在 copy_allowed 轮调用：未转发 = 本轮死亡；
  // 存活项按转发地址重建（GC_NRS_TRACKED 位随复制保留），晋升项出表并清位。
  // MemView 的导出计数归还走 nrs_views/gc_detach_dead_memviews，不在本表。
#ifdef PYLUA_APICHECK
  // 表已因扩容 OOM 置位时表项本就不完整（失败登记的对象没有 GC_NRS_TRACKED），
  // 对拍必然误报——全扫恢复分支会重建，跳过此断言（审计-11 H4）。
  if (from && from_used && !(g.arr_flags & GC_F_NRS_PAYLOAD)) {
    // 对拍：from-space 中每个有外置载荷的对象都必须在表内（GC_SEEN 临时标记）
    for (uint32_t i = 0; i < g.nrs_payload_n; i++) {
      GCObject* o = g.nrs_payload[i];
      if (!gc_in_nursery_from(vm, o)) {
        fprintf(stderr, "[apicheck] nrs_payload 表项不在 from-space: %p tt=%u\n",
                (void*)o, (unsigned)o->tt);
        abort();
      }
      if (!(o->marked & GC_NRS_TRACKED) || (o->marked & GC_SEEN)) {
        fprintf(stderr, "[apicheck] nrs_payload 表项位异常: %p marked=0x%x\n",
                (void*)o, (unsigned)o->marked);
        abort();
      }
      o->marked |= GC_SEEN;
    }
    uint8_t* vp = from;
    uint8_t* vend = vp + from_used;
    while (vp < vend) {
      GCObject* o = (GCObject*)vp;
      uint32_t sz = o->size;
      if (sz < sizeof(GCObject)) break;
      vp += ((size_t)sz + 15u) & ~(size_t)15u;
      if (o->tt != T_MEMVIEW && gc_payload_size_of(o) != 0 && !(o->marked & GC_SEEN)) {
        fprintf(stderr, "[apicheck] nrs_payload 漏登: %p tt=%u payload=%zu\n",
                (void*)o, (unsigned)o->tt, gc_payload_size_of(o));
        abort();
      }
    }
    for (uint32_t i = 0; i < g.nrs_payload_n; i++)
      g.nrs_payload[i]->marked &= (uint16_t)~GC_SEEN;
  }
#endif
  if (g.arr_flags & GC_F_NRS_PAYLOAD) {
    // 表扩容 OOM：表缺项会让死亡 payload 泄漏（外置块永不释放）。改成全扫 from-space：
    // 未转发=死亡 → 释放 payload；已转发=存活 → 重建表项（仍有失败则位保持，下轮再全扫）。
    g.arr_flags &= (uint8_t)~GC_F_NRS_PAYLOAD;
    g.nrs_payload_n = 0;
    uint8_t* vp = from;
    uint8_t* vend = vp + from_used;
    while (vp < vend) {
      GCObject* o = (GCObject*)vp;
      uint32_t sz = o->size;
      if (sz < sizeof(GCObject)) break;
      vp += ((size_t)sz + 15u) & ~(size_t)15u;
      if (o->marked & GC_FORWARDED) {
        GCObject* nw = (GCObject*)o->next;
        if (gc_in_nursery_to(vm, nw)) {
          // 不能只重登带 GC_NRS_TRACKED 的对象：此前 nrs_table_push 因扩容 OOM 失败时
          // 该位未置，只按位过滤会让这类存活对象的 payload 永久泄漏（审计-11 H4）。
          // 按类型能力重建并补置追踪位；再次失败则 nrs_table_push 重新置标志、下轮再全扫。
          if (nw->tt != T_MEMVIEW && g_gc_has_payload[nw->tt]) {
            if (nrs_table_push(vm, &g.nrs_payload, &g.nrs_payload_n, &g.nrs_payload_cap,
                               nw, GC_F_NRS_PAYLOAD))
              nw->marked |= GC_NRS_TRACKED;
          }
        } else {
          nw->marked &= (uint16_t)~GC_NRS_TRACKED;  // 晋升：payload 归老年代对象
        }
        continue;
      }
      if (o->tt != T_MEMVIEW && g_gc_has_payload[o->tt]) gc_free_payload(vm, o);
      o->marked &= (uint16_t)~GC_NRS_TRACKED;
    }
  } else {
    uint32_t w = 0;
    for (uint32_t i = 0; i < g.nrs_payload_n; i++) {
      GCObject* o = g.nrs_payload[i];
      if (o->marked & GC_FORWARDED) {
        GCObject* nw = (GCObject*)o->next;
        if (gc_in_nursery_to(vm, nw)) {
          g.nrs_payload[w++] = nw;  // 存活：表项跟到新址，追踪位随复制保留
        } else {
          nw->marked &= (uint16_t)~GC_NRS_TRACKED;  // 晋升：出表（payload 归老年代对象，major 释放）
        }
        continue;
      }
      if (o->tt != T_MEMVIEW && g_gc_has_payload[o->tt])
        gc_free_payload(vm, o);  // 未转发 = 死亡（已转发：payload 归副本，上面重建表项）
      o->marked &= (uint16_t)~GC_NRS_TRACKED;
    }
    g.nrs_payload_n = w;
  }
  // 惰性 uid 侧表：from-space 里未转发（本轮死亡）对象的登记清除；存活项已在
  // gc_copy_nursery 改键到 to-space/老年代，这里剩下的 in-range 项一定是死对象。
  gc_uid_purge_range(vm, from, from_used);
  uint8_t* p = to;
  uint8_t* end = p + to_used;
  while (p < end) {
    GCObject* o = (GCObject*)p;
    uint32_t sz = o->size;
    if (sz < sizeof(GCObject)) break;
    p += ((size_t)sz + 15u) & ~(size_t)15u;
    have += sz;
    o->marked = (uint16_t)((o->marked &
        ~(uint16_t)(0x3u | GC_AGE_MASK | GC_REM_T1 | GC_COPY_PROMOTE | GC_FORWARDED)) |
        AGE_SURVIVAL | g_white(vm));
  }
  if (install_pending) {
    gc_install_pending_pair(vm, to_used);
    g.nrs_bytes = have;
  } else {
    uint8_t fi = g.nrs_active, ti = fi ^ 1;
    g.nrs_active = ti;
    if (g.nrs_used[fi] > g.nrs_hwm[fi]) g.nrs_hwm[fi] = g.nrs_used[fi];
    g.nrs_used[fi] = 0;
    g.nrs_used[ti] = to_used;
    if (to_used > g.nrs_hwm[ti]) g.nrs_hwm[ti] = to_used;
    g.nrs_bytes = have;
  }
  if (g.nrs_used[g.nrs_active] > g.nrs_peak) g.nrs_peak = g.nrs_used[g.nrs_active];
  gc_update_large_obj_max(g);
  g.nrs_from = nullptr;
  g.nrs_from_used = 0;
  g.nrs_to = nullptr;
  g.nrs_to_cap = 0;
  g.nrs_to_used = 0;
  g.nrs_to_is_pending = 0;
#ifdef PYLUA_APICHECK
  gc_uid_check_live(vm);  // 对拍：from-space 残留登记已清、存活项已改键
#endif
}

// 非搬迁周期：nursery 原址保留，只把标记色复位供下轮使用（死亡对象留在原地）。
static void gc_nursery_reset_colors(VM& vm) {
  GC& g = vm.gc;
  if (!g.nrs[0]) return;
  uint8_t* p = g.nrs[g.nrs_active];
  uint8_t* end = p + g.nrs_used[g.nrs_active];
  while (p < end) {
    GCObject* o = (GCObject*)p;
    uint32_t sz = o->size;
    if (sz < sizeof(GCObject)) break;
    p += ((size_t)sz + 15u) & ~(size_t)15u;
    o->marked = (uint16_t)((o->marked &
        ~(uint16_t)(0x3u | GC_COPY_PROMOTE | GC_REM_T1 | GC_FORWARDED)) | g_white(vm));
  }
  g.nrs_from = nullptr;
  g.nrs_from_used = 0;
  g.nrs_to = nullptr;
  g.nrs_to_cap = 0;
  g.nrs_to_used = 0;
  g.nrs_to_is_pending = 0;
}

// vm_destroy 全清：先断开所有 MemView.owner（避免跨片释放顺序），再释放 payload 与两片内存。
static void gc_immix_destroy_clearview_cb(void*, mm::GCObject* mo) {
  GCObject* o = (GCObject*)mo;
  if (o->tt == T_MEMVIEW && !((MemView*)o)->released) ((MemView*)o)->owner = VAL_NONE;
}
static void gc_immix_destroy_payload_cb(void* p, mm::GCObject* mo) {
  VM& vm = *static_cast<VM*>(p);
  GCObject* o = (GCObject*)mo;
  if (g_gc_has_payload[o->tt]) gc_free_payload(vm, o);
}
static void gc_nursery_destroy(VM& vm) {
  GC& g = vm.gc;
  if (g.immix) {
    // Immix 对象不在 objects 链/半区：析构前逐一清视图 owner（避免归还计数解引用已释放
    // owner）再释放 payload（List/Dict/Instance/ByteArray/Array/LRU）。
    g.immix->for_each_object(&gc_immix_destroy_clearview_cb, nullptr);
    g.immix->for_each_object(&gc_immix_destroy_payload_cb, &vm);
    delete g.immix;
    g.immix = nullptr;
  }
  if (g.immix_alloc) {
    delete g.immix_alloc;
    g.immix_alloc = nullptr;
  }
  if (g.immix_pinned) {
    vm.alloc_fn(vm.alloc_ud, g.immix_pinned,
                (size_t)g.immix_pinned_cap * sizeof(GCObject*), 0);
    g.immix_pinned = nullptr;
    g.immix_pinned_n = g.immix_pinned_cap = 0;
  }
  if (g.nrs_pending[0]) {
    if (g.nrs_pending[0]) vm.alloc_fn(vm.alloc_ud, g.nrs_pending[0], g.nrs_pending_cap, 0);
    if (g.nrs_pending[1]) vm.alloc_fn(vm.alloc_ud, g.nrs_pending[1], g.nrs_pending_cap, 0);
    g.nrs_pending[0] = g.nrs_pending[1] = nullptr;
  }
  g.nrs_pending_cap = 0;
  g.nrs_pending_disable = 0;
  g.nrs_from = nullptr;
  g.nrs_from_used = 0;
  g.nrs_to = nullptr;
  g.nrs_to_cap = 0;
  g.nrs_to_used = 0;
  g.nrs_to_is_pending = 0;
  // objects 链上的 view 也可能以其它待释放对象为 owner：全清前统一断开，避免释放顺序 UAF。
  for (GCObject* o = g.objects; o; o = o->next)
    if (o->tt == T_MEMVIEW && !((MemView*)o)->released)
      ((MemView*)o)->owner = VAL_NONE;
  if (!g.nrs[0]) return;
  for (int s = 0; s < 2; s++) {
    uint8_t* p = g.nrs[s];
    uint8_t* end = p + g.nrs_used[s];
    while (p < end) {
      GCObject* o = (GCObject*)p;
      uint32_t sz = o->size;
      if (sz < sizeof(GCObject)) break;
      p += ((size_t)sz + 15u) & ~(size_t)15u;
      if (o->tt == T_MEMVIEW && !((MemView*)o)->released) ((MemView*)o)->owner = VAL_NONE;
    }
  }
  for (int s = 0; s < 2; s++) {
    uint8_t* p = g.nrs[s];
    uint8_t* end = p + g.nrs_used[s];
    while (p < end) {
      GCObject* o = (GCObject*)p;
      uint32_t sz = o->size;
      if (sz < sizeof(GCObject)) break;
      p += ((size_t)sz + 15u) & ~(size_t)15u;
      if (!(o->marked & GC_FORWARDED) && g_gc_has_payload[o->tt]) gc_free_payload(vm, o);
    }
    vm.alloc_fn(vm.alloc_ud, g.nrs[s], g.nrs_cap, 0);
    g.nrs[s] = nullptr;
    g.nrs_used[s] = 0;
    g.nrs_hwm[s] = 0;
  }
  g.nrs_cap = 0;
  g.nrs_active = 0;
  g.nrs_bytes = 0;
  g.nrs_payload_n = 0;  // 两片内存即将释放：裸指针侧表整体作废（数组本体 vm_destroy 释放）
  g.nrs_views_n = 0;
  g.nrs_finals_n = 0;
}

static void gc_minor_impl(VM& vm, bool full);

// 地址键代际回绕（65535）时的整表清空：IC 的 key1 现在存对象地址，代际循环复用会让旧槽
// 假命中。清扫期间 Proto 可能在 sweep_list（未扫回主链），两条链都要走。
static void gc_clear_all_ics(VM& vm) {
  for (int pass = 0; pass < 2; pass++) {
    for (GCObject* o = pass == 0 ? vm.gc.objects : vm.gc.sweep_list; o; o = o->next)
      if (o->tt == T_PROTO) {
        Proto* p = (Proto*)o;
        if (p->ics)
          for (uint32_t i = 0; i < p->ic_n; i++) {
            p->ics[i].valid = 0;
            p->ics[i].addr = 0;
          }
      }
  }
}
static void gc_bump_move_epoch(VM& vm) {
  uint16_t ne = (uint16_t)(vm.ic_addr_epoch + 1);
  if (!ne) {  // 65535 回绕：清空全部 IC 槽，避免旧地址/旧代际假命中
    gc_clear_all_ics(vm);
    ne = 1;
  }
  vm.ic_addr_epoch = ne;
}

// ---------------- 可配置 GC（请求值；运行时安全判定优先） ----------------
static size_t gc_nursery_clamp(size_t bytes) {
  if (!bytes) return 0;
  if (bytes < 64 * 1024) bytes = 64 * 1024;
  if (bytes > 64ull * 1024 * 1024) bytes = 64ull * 1024 * 1024;
  return (bytes + 65535u) & ~(size_t)65535u;
}

// 记录一次 semispace 尺寸请求；真正切换在下个 minor（软应用）。
static bool gc_request_nursery(VM& vm, size_t bytes, uint8_t reason) {
  GC& g = vm.gc;
  if (g.no_move || g.pool_off) {
    g.nrs_resize_status = GCRS_REJECTED;
    g.nrs_resize_reason = reason;
    return false;
  }
  size_t cap = gc_nursery_clamp(bytes);
  g.nrs_requested = cap;
  g.nrs_resize_reason = reason;
  if (!cap) {
    g.nrs_pending_disable = 1;
    gc_free_pending_pair(vm);
    if (!g.nrs[0] || g.nrs_used[g.nrs_active] == 0) {
      gc_disable_nursery_now(vm);
    } else {
      g.nrs_resize_status = GCRS_PENDING;
    }
    return true;
  }
  if (!g.nrs[0]) {  // 尚未分配：直接作为下次 ensure 的目标
    g.nrs_target = cap;
    g.nrs_off = 0;
    g.nrs_pending_disable = 0;
    gc_free_pending_pair(vm);
    g.nrs_resize_status = GCRS_IDLE;
    gc_update_large_obj_max(g);
    return true;
  }
  if (cap == g.nrs_cap) {
    g.nrs_pending_disable = 0;
    gc_free_pending_pair(vm);
    g.nrs_resize_status = GCRS_IDLE;
    return true;
  }
  if (g.nrs_pending[0] && g.nrs_pending_cap == cap) {
    g.nrs_pending_disable = 0;
    g.nrs_resize_status = GCRS_PENDING;
    return true;
  }
  gc_free_pending_pair(vm);
  uint8_t* a = (uint8_t*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, cap);
  uint8_t* b = a ? (uint8_t*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, cap) : nullptr;
  if (!a || !b) {
    if (a) vm.alloc_fn(vm.alloc_ud, a, cap, 0);
    if (b) vm.alloc_fn(vm.alloc_ud, b, cap, 0);
    g.nrs_resize_status = GCRS_OOM;
    g.nrs_resize_reason = GCRR_OOM;
    return false;
  }
  g.nrs_pending[0] = a;
  g.nrs_pending[1] = b;
  g.nrs_pending_cap = cap;
  g.nrs_pending_disable = 0;
  g.nrs_resize_status = GCRS_PENDING;
  return true;
}

// nursery 为空时立即应用 pending（换 pair 或关闭）；非空则留给下一次 minor。
static void gc_apply_pending_if_empty(VM& vm) {
  GC& g = vm.gc;
  if (g.nrs_pending_disable) {
    if (!g.nrs[0] || g.nrs_used[g.nrs_active] == 0) gc_disable_nursery_now(vm);
    return;
  }
  if (!g.nrs_pending[0]) return;
  if (!g.nrs[0] || g.nrs_used[g.nrs_active] == 0) gc_install_pending_pair(vm, 0);
}

bool pyl_gc_set_nursery(VM& vm, size_t bytes) {
  bool ok = gc_request_nursery(vm, bytes, bytes ? GCRR_MANUAL : GCRR_OFF);
  if (ok && bytes) {
    vm.gc.auto_low_streak = 0;
    vm.gc.auto_last_resize_minor = vm.gc.minor_count;
  }
  return ok;
}
size_t pyl_gc_get_nursery(const VM& vm) { return vm.gc.nrs_cap; }

void pyl_gc_set_nursery_fill(VM& vm, uint32_t pct) {
  if (pct < 1) pct = 1;
  if (pct > 100) pct = 100;
  vm.gc.nursery_fill_pct = pct;
  gc_update_thresholds(vm);
}
uint32_t pyl_gc_get_nursery_fill(const VM& vm) { return vm.gc.nursery_fill_pct; }
void pyl_gc_set_minor_pct(VM& vm, uint32_t pct) {
  if (pct < 1) pct = 1;
  if (pct > 10000) pct = 10000;
  vm.gc.minor_frac_pct = pct;
  gc_update_thresholds(vm);
}
uint32_t pyl_gc_get_minor_pct(const VM& vm) { return vm.gc.minor_frac_pct; }
void pyl_gc_set_stepmul_pct(VM& vm, uint32_t pct) {
  if (pct < 1) pct = 1;
  if (pct > 100000) pct = 100000;
  vm.gc.stepmul_pct = pct;
}
uint32_t pyl_gc_get_stepmul_pct(const VM& vm) { return vm.gc.stepmul_pct; }
void pyl_gc_set_old_limit(VM& vm, size_t bytes) {
  vm.gc.old_limit_bytes = bytes;
  vm.gc.old_limit_armed = 1;
}
size_t pyl_gc_get_old_limit(const VM& vm) { return vm.gc.old_limit_bytes; }
void pyl_gc_set_major_policy(VM& vm, uint32_t growth_pct, uint32_t min_minors,
                             size_t min_bytes) {
  if (growth_pct < 1) growth_pct = 1;
  if (growth_pct > 100000) growth_pct = 100000;
  if (min_minors < 1) min_minors = 1;
  if (min_minors > 1000000) min_minors = 1000000;
  vm.gc.major_growth_pct = growth_pct;
  vm.gc.major_min_minors = min_minors;
  vm.gc.major_min_bytes = min_bytes;
}
void pyl_gc_get_major_policy(const VM& vm, uint32_t* growth_pct, uint32_t* min_minors,
                             size_t* min_bytes) {
  if (growth_pct) *growth_pct = vm.gc.major_growth_pct;
  if (min_minors) *min_minors = vm.gc.major_min_minors;
  if (min_bytes) *min_bytes = vm.gc.major_min_bytes;
}
void pyl_gc_set_nursery_auto(VM& vm, bool on) {
  vm.gc.nursery_auto = on ? 1 : 0;
  vm.gc.auto_low_streak = 0;
  vm.gc.auto_last_resize_minor = vm.gc.minor_count;
}
bool pyl_gc_get_nursery_auto(const VM& vm) { return vm.gc.nursery_auto != 0; }

// 阈值重算：minor 触发线（young 字节）与 nursery 填充触发线。热路径（safepoint 门）只读缓存值。
// 总字节在两次 GC 之间只增不减，阈值滞后只会让回收略提前，安全侧；配置变更点必须显式调用。
void gc_update_thresholds(VM& vm) {
  GC& g = vm.gc;
  uint32_t pct = g.minor_frac_pct ? g.minor_frac_pct : 25;
  size_t th = g.total_bytes * pct / 100;
  if (th < 256 * 1024) th = 256 * 1024;
  g.minor_threshold = th;
  uint32_t fill = g.nursery_fill_pct ? g.nursery_fill_pct : 90;
  g.nursery_trigger = (g.nrs[0] && g.nrs_cap) ? g.nrs_cap * fill / 100 : 0;
  // payload 触发线：外置载荷没有对象头，必须独立成线（见 GC::payload_trigger 注释）。
  uint64_t pt = (uint64_t)g.payload_bytes +
                (uint64_t)((__int128)g.payload_bytes * pct / 100);
  if (pt < 1024 * 1024) pt = 1024 * 1024;
  g.payload_trigger = (size_t)pt;
}

static bool gc_minor_due(VM& vm) {
  GC& g = vm.gc;
  if (g.young_bytes > g.minor_threshold) return true;
  if (g.nursery_trigger && g.nrs[0] &&
      g.nrs_used[g.nrs_active] >= g.nursery_trigger) return true;
  if (g.payload_bytes > g.payload_trigger) return true;  // 大载荷短命容器（无对象头）
  return false;
}

static bool gc_major_due(VM& vm) {
  GC& g = vm.gc;
  uint32_t gp = g.major_growth_pct ? g.major_growth_pct : 200;
  // payload 计入增长判据：少数巨型容器（entries/data 占 GB 级、对象头只有几十字节）
  // 成为老年代垃圾时也能触发 major，而不是拖到 OOM 补救。
  bool grows = (__int128)(g.total_bytes + g.payload_bytes) * 100 >
               (__int128)(g.live_bytes_last_major + g.live_payload_last_major) * gp;
  uint32_t mm = g.major_min_minors ? g.major_min_minors : 16;
  size_t mb = g.major_min_bytes ? g.major_min_bytes : (1024 * 1024);
  return grows || (g.minor_since_major >= mm && g.total_bytes > mb);
}

// 完整 major 周期（一步到位）：stress / gc.collect 语义
void gc_full(VM& vm) {
  GC& g = vm.gc;
  if (g.freeze) return;
  gc_assert_allowed(vm, "gc_full");
#ifdef PYLUA_APICHECK
  vm.reentry_seq++;              // 传不钉契约：回收入口即重入点（APICHECK 断言用）
#endif
  gc_ensure_del_str(vm);
  gc_drain_finalizers(vm);
  gc_drain_weak_callbacks(vm);
  // 灰栈拿不到最小容量：本次回收整体跳过（周期未启动，状态未动）。
  if (!gc_gray_ready(vm)) return;
  g.oom_pending = 0;  // 显式全量回收同样兑现"OOM 后补回收"——回收真正做得成才兑现
#ifdef PYL_VM_TRACE
  {
    char tb[64];
    int tn = snprintf(tb, sizeof(tb), "[gc#%u] full begin\n", g.minor_count + 1);
    if (tn > 0) _write(2, tb, (unsigned)tn);
  }
#endif
  // 🔴 增量周期进行中：SWEEP 先同步扫完（显式回收必须一步到位），PROPAGATE 按正常路径收尾。
  if (g.phase == GCS_SWEEP) gc_sweep_complete(vm);
  if (g.phase != GCS_PAUSE) {
    propagate_all(vm, false);
    major_atomic(vm, true);
  }
  // nursery 为空时 pending 可直接安装/关闭；非空交给下面的 full minor。
  gc_apply_pending_if_empty(vm);
  // 整程前清空 nursery：所有可达年轻对象晋升，避免 major 清扫只认 objects 链而漏掉 nursery 垃圾。
  // MoveFreeze 下无法晋升（copy_allowed=0），这次 full minor 只复位颜色、nursery 原样保留；
  // major_atomic 的根重扫/标记同样覆盖 nursery，major_finish 再补 OLD→幼年登记并复位颜色。
  // Immix 原址集也算 nursery 非空：immix-only 时同样要先收口（可达者晋升、死亡者 sweep），
  // 否则 major 清扫只认 objects 链，Immix 垃圾要拖到下一轮 minor。
  bool nursery_nonempty = (g.nrs[0] && g.nrs_used[g.nrs_active]) ||
                          (g.immix && g.immix->used_bytes() > 0);
  if (g.move_freeze == 0 && nursery_nonempty) {
    g.force_move++;
    gc_minor_impl(vm, true);
    g.force_move--;
  }
  // full minor 可能因 pending 容量小于 used 而只晋升、不安装；此时 nursery 已空，补安装。
  gc_apply_pending_if_empty(vm);
  major_start(vm);  // epoch 递增，旧 BLACK/GRAY 自动失效
  propagate_all(vm, false);
  major_atomic(vm, true);  // 根重扫 + 掏灰 + 整程清扫 + 收尾（一步到位）
  // 全量回收后全堆已是 AGE_OLD，且不存在 OLD→幼年边（幼年对象也已升龄）；
  // 旧版把全堆容器重新塞进 remembered 并置 TOUCHED——此后连续两次 minor 退化为全堆遍历。
  // 分代写屏障会在真实 OLD→幼年写入时按需登记。
  gc_drain_finalizers(vm);
  gc_drain_weak_callbacks(vm);
#if defined(PYL_VM_TRACE) || defined(PYLUA_APICHECK)
  gc_debug_validate(vm);  // full 尾同挂（法证定位：区分回收发生在 minor 还是 full）
#endif
  gc_shrink_suspended_stacks(vm);
  gc_update_thresholds(vm);
}

// 自动调节：按上一轮复制到 to-space 的存活字节决定扩/缩；默认关闭。
static void gc_nursery_auto_step(VM& vm) {
  GC& g = vm.gc;
  if (!g.nursery_auto || g.no_move || !g.nrs[0] || g.nrs_pending[0] ||
      g.nrs_pending_disable || g.phase != GCS_PAUSE || g.freeze || g.user_pause)
    return;
  size_t cap = g.nrs_cap;
  if (!cap) return;
  const size_t MIN = 64 * 1024;
  const size_t MAX = 64ull * 1024 * 1024;
  size_t surv = g.nrs_survivor_bytes;
  bool low = false;
  if (surv > cap / 2) {
    g.auto_low_streak = 0;
    if (cap < MAX && g.minor_count - g.auto_last_resize_minor >= 4) {
      size_t t = cap * 2;
      if (t > MAX) t = MAX;
      if (t != cap) {
        gc_request_nursery(vm, t, GCRR_GROW);
        g.auto_last_resize_minor = g.minor_count;
      }
    }
    return;
  }
  if (surv < cap / 8) {
    low = true;
    if (g.auto_low_streak != 0xFFFFFFFFu) g.auto_low_streak++;
  } else {
    g.auto_low_streak = 0;
  }
  if (low && g.auto_low_streak >= 8 && cap > MIN &&
      g.minor_count - g.auto_last_resize_minor >= 4) {
    size_t t = cap / 2;
    if (t < MIN) t = MIN;
    if (t != cap) {
      gc_request_nursery(vm, t, GCRR_SHRINK);
      g.auto_last_resize_minor = g.minor_count;
      g.auto_low_streak = 0;
    }
  }
}

// 分代 minor（STW）：复制式 nursery + 非移动幼年 mark-sweep。
// full=true：gc_full 的整程前置收集——允许 user_pause、忽略 rem_overflow、全部可达 nursery 晋升。
// APICHECK：搬迁后 Type.attr_cache 里的 GC 引用不得仍指向死 nursery 区（P1-2 就地更新不变式）。
#ifdef PYLUA_APICHECK
static void gc_apicheck_type_attr_caches(VM& vm) {
  uint32_t ep = vm.type_dict_epoch;
  for (GCObject* o = vm.gc.objects; o; o = o->next) {
    if (o->tt != T_TYPE) continue;
    if (gc_is_dying(vm, o, true)) continue;  // 死类型尚未 sweep：其缓存不是根，允许悬垂
    Type* t = (Type*)o;
    for (int i = 0; i < TYPE_ATTR_CACHE_SLOTS; i++) {
      TypeAttrCacheEntry& ce = t->attr_cache[i];
      if (!ce.name || ce.epoch != ep || !v_is_ptr(ce.value)) continue;
      GCObject* v = v_ptr(ce.value);
      if (gc_in_nursery_dead(vm, v)) {
        fprintf(stderr, "[apicheck] type attr cache stale: type=%s slot=%d value=%p\n",
                t->name ? t->name->data : "?", i, (void*)v);
        abort();
      }
    }
  }
}
// APICHECK：IC 值槽（kind1/2/3/7 的 val 是 GC 引用）搬迁后不得仍指死 nursery 区。
// 所有 kind 已 uid/稳定键化，活槽即根；死 Proto 尚未 sweep，其槽允许悬垂。
static void gc_apicheck_ic_values(VM& vm) {
  for (GCObject* o = vm.gc.objects; o; o = o->next) {
    if (o->tt != T_PROTO) continue;
    if (gc_is_dying(vm, o, true)) continue;  // 死 Proto 尚未 sweep：IC 槽不是根，允许悬垂
    Proto* p = (Proto*)o;
    if (!p->ics) continue;
    for (uint32_t i = 0; i < p->ic_n; i++) {
      ICSlot& ic = p->ics[i];
      if (ic.valid != vm.ic_epoch) continue;
      if (!v_is_ptr(ic.val)) continue;
      GCObject* v = v_ptr(ic.val);
      if (gc_in_nursery_dead(vm, v)) {
        uint32_t pc = 0, ln = 0;  // 紧凑槽号反查 PC（仅 APICHECK 诊断，冷路径）
        for (uint32_t k = 0; k < p->ncode; k++) {
          if (p->ic_map && p->ic_map[k] == i) {
            pc = k;
            ln = p->lines ? p->lines[k] : 0;
            break;
          }
        }
        fprintf(stderr,
                "[apicheck] IC stale: proto=%s src=%s pc=%u line=%u kind=%u val=%p\n",
                p->name ? p->name->data : "?",
                p->source ? p->source->data : "?",
                pc, ln, (unsigned)ic.kind, (void*)v);
        abort();
      }
    }
  }
}
#endif

static void gc_minor_impl(VM& vm, bool full) {
  GC& g = vm.gc;
  if (g.freeze) return;                    // 冻结：编译期不回收
  if (!full && g.user_pause) return;       // 关键区：自动回收不运行（显式 full 不受影响）
  gc_assert_allowed(vm, "gc_minor");
  // 增量 major 进行中：自动 minor 交 gc_full 收口；full 调用方应已收口。
  if (g.phase != GCS_PAUSE) {
    if (!full) gc_full(vm);
    return;
  }
  gc_ensure_del_str(vm);
#ifdef PYLUA_APICHECK
  vm.reentry_seq++;                      // 传不钉契约：回收入口即重入点（APICHECK 断言用）
#endif
  // 记忆集登记失败遗留过 OLD→幼年边。非 full 转整程；full（gc_full/major_start 的前置收口）
  // 不能指望"后续整程标记"——本函数随后就会释放未被转发的 nursery payload，悬垂已发生在标记之前。
  // PENDING：失败发生在 GCS_SWEEP（atomic 标记之后），同样必须靠随后的全量标记兜底。
  bool rem_overflow = (g.arr_flags & (GC_F_REM_OVERFLOW | GC_F_REM_PENDING)) != 0;
  if (rem_overflow && !full) {
    gc_full(vm);
    return;
  }
  // full 轮不清标志：重建在随后的 major_finish（gc_register_all_old）完成，失败则标志保留。
  // 灰栈拿不到最小容量：本次跳过（young_bytes 不清 → 阈值仍超 → 下个安全点重试）
  if (!gc_gray_ready(vm)) return;
  // 软应用 semispace 请求：只有 pending 容得下当前已分配对象（含死对象的上界）才复制到新空间；
  // 否则本轮继续用旧 pair（deferred），下次 minor 在更小的 used 上再试。
  g.nrs_survivor_bytes = 0;
  bool use_pending = false;
  if (g.nrs_pending_disable) {
    if (!g.nrs[0] || g.nrs_used[g.nrs_active] == 0) gc_disable_nursery_now(vm);
  } else if (g.nrs_pending[0]) {
    if (!g.nrs[0] || g.nrs_used[g.nrs_active] <= g.nrs_pending_cap) {
      use_pending = true;
      g.nrs_resize_status = GCRS_PENDING;
    } else {
      g.nrs_resize_status = GCRS_DEFERRED;
      g.nrs_resize_reason = GCRR_DEFERRED;
    }
  }
  g.nrs_from = g.nrs[0] ? g.nrs[g.nrs_active] : nullptr;
  g.nrs_from_used = g.nrs[0] ? g.nrs_used[g.nrs_active] : 0;
  bool from_had_objs = g.nrs_from_used > 0 || (g.immix && g.immix->used_bytes() > 0);
  g.nrs_to = nullptr;
  g.nrs_to_cap = 0;
  g.nrs_to_used = 0;
  g.nrs_to_is_pending = 0;
  if (use_pending) {
    g.nrs_to = g.nrs_pending[0];
    g.nrs_to_cap = g.nrs_pending_cap;
    g.nrs_to_is_pending = 1;
  } else if (g.nrs[0]) {
    g.nrs_to = g.nrs[g.nrs_active ^ 1];
    g.nrs_to_cap = g.nrs_cap;
  }
  g.in_minor = 1;
  // 新一轮 minor 的标记代际：供 mark_obj_gray_force 区分“major 遗留黑（须重扫）”与
  // “本轮已遍历黑（幂等跳过）”——否则原址保留路径遇对象图环会死循环。
  g.mark_epoch = (uint8_t)(g.mark_epoch % 3u + 1u);
  g.gray_n = 0;
  g.nrs_promote_all = full ? 1 : 0;
  g.copy_promote = 0;
  g.copy_need_rem = 0;
  // ABI v8：插件/宿主值全部经句柄表持有，native/插件执行期也允许搬迁。
  // 仅 move_freeze（C++ 引导/宿主显式临界段）与 no_move 调试开关会阻止复制。
  g.copy_allowed = ((!g.no_move || g.force_move) && g.move_freeze == 0) ? 1 : 0;
  if (g.immix) {
    g.immix_pinned_n = 0;
    g.immix_pin_overflow = 0;
    g.immix_no_copy = g.copy_allowed ? 0 : 1;
    g.immix->begin_collection();
    if (g.copy_allowed) gc_immix_conservative_scan(vm);
    if (g.immix_pin_overflow) {  // pin 表 OOM：本轮彻底禁搬（安全降级）
      g.copy_allowed = 0;
      g.immix_no_copy = 1;
    }
    if (g.immix_no_copy) {
      g.immix->for_each_collect_object(&gc_immix_mark_all_cb, &vm);
      // 同时全部记入 pin 表：禁搬轮整块原址保留，随后的 major 必须把它们当根，
      // 否则其老年代子对象被 major 清扫后，这些对象下一轮再被遍历即写悬垂槽。
      g.immix->for_each_collect_object(&gc_immix_pin_all_cb, &vm);
    }
  }
  gc_mark_roots(vm, true);
  gc_rescan_coroutines(vm, false);  // 弱枚举：全量 traverse 保栈上幼年值，不标本体（防致盲 atomic 过滤）
  // 监控缓存与开放 upvalue 可能以 OLD 形态持有可搬值：每轮强制重扫其槽（不保活，只更新地址）。
  if (vm.mon) traverse_obj(vm, (GCObject*)vm.mon, false);
  for (Upvalue* u = vm.open_upvals; u; u = u->next_open)
    traverse_obj(vm, (GCObject*)u, false);
  // TOUCHED 双缓冲：t1=本轮新触碰、t2=上轮触碰。
  // 出列判据不是“第二轮到了”，而是“本轮遍历后不再持幼年子对象”：MoveFreeze/禁搬轮（copy_allowed=0）
  // 不复制幼年对象，禁搬轮里跑掉的第二圈会让 holder 带着 SURVIVAL 子对象离开记忆集，下一轮搬迁
  // 无人遍历 → 子对象被 sweep，entry 悬垂（495：OLD 异常 attrs 的 __cause__ 即此形态）。
  for (uint32_t i = 0; i < g.rem2_n; i++) {  // t2：第二轮重扫
    GCObject* h = g.remembered2[i];
    g.young_child = 0;
    traverse_obj(vm, h, false);
    if (g.young_child) {  // 仍持幼年：留在第一轮（本轮 t1 循环会再扫一遍并转回 t2）
      if (!(h->marked & GC_REM_T1) &&
          rem_push(vm, &g.remembered, &g.rem_n, &g.rem_cap, h))
        h->marked |= GC_REM_T1;
      // 在列龄不变：仅老年代 holder 置 TOUCHED。年轻非搬 holder 若在此变"老"，会把
      // g.objects 的幼年前缀截断（同 gc_barrier_slow 的审计-11 C1）。
      if (gc_is_old(h)) h->marked = (h->marked & ~GC_AGE_MASK) | AGE_TOUCHED;
    } else if ((h->marked & GC_AGE_MASK) == AGE_TOUCHED) {
      h->marked = (h->marked & ~GC_AGE_MASK) | AGE_OLD;
    }
  }
  g.rem2_n = 0;  // t2 已消费——承接本轮 t1
  bool t2_open = true;  // t2 登记通道：扩容失败即关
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
  // full 收口时记忆集可能不完整：把全部老年代 holder 当潜在来源扫一遍，补齐未登记的
  // OLD→幼年边。否则仅由这些边持有的 nursery 对象不会被转发，gc_nursery_finish 释放其
  // payload 后，紧接着的 major 全量标记会沿老年代里的悬垂指针遍历（UAF）。
  if (rem_overflow && g.nrs[0] && g.nrs_used[g.nrs_active]) {
    for (GCObject* h = g.old_head; h; h = h->next)
      if (g_gc_trav[h->tt] != gc_trav_none) traverse_obj(vm, h, false);
  }
  // 保守 pin 的收尾分类必须排在精确传播之后：可达对象常常是“经复制后的 holder 在灰传播
  // 里才被遍历到”，早于 propagate 判白会把正常可达对象误判成“仅 pin 定位”。
  propagate_all(vm, false);  // 灰集里可能含 promoted old / to-space 新对象：不按 old 跳过
  bool pin_only_found = false;
  if (g.immix && g.immix_pinned_n) {
    const uint16_t pin_ep = (uint16_t)((g.mark_epoch & 3u) << GC_EPOCH_SHIFT);
    for (uint32_t i = 0; i < g.immix_pinned_n; i++) {
      GCObject* po = g.immix_pinned[i];
      uint16_t c = (uint16_t)(po->marked & 0x3);
      // 本轮已遍历（当前 epoch 的黑）或被精确根标灰：可达，跳过。
      if (c == GC_GRAY) continue;
      if (c == GC_BLACK && (po->marked & GC_EPOCH_MASK) == pin_ep) continue;
      // 仅被 C 栈字定位（含 major 遗留黑）：本轮原址保活并完整遍历子图，打 GC_SEEN 让
      // 终结/弱引用知道它语义上不可达（对象不复制——C 裸指针恒有效）。
      po->marked |= GC_SEEN;
      mark_obj_gray_force(vm, po);
      pin_only_found = true;
    }
  }
  if (pin_only_found) propagate_all(vm, false);  // 只遍历 pin-only 子图
#ifdef PYLUA_APICHECK
  gc_apicheck_no_fromspace_refs(vm, full ? "minor-full" : "minor");
#endif
  gc_check_gray_clean(vm, "gc_minor");
  if (full) {
    // 整程：只做 nursery 收口，不在这里 sweep 幼年。幼年对象交随后 major 的全量标记/清扫，
    // 避免“minor 依赖记忆集”在全量入口误收未登记的 OLD→幼年边。
    if (g.copy_allowed) {
      gc_fix_weakref_referents(vm);
      // 弱引用清空必须先于终结复活（CPython subtype_dealloc：ClearWeakRefs 在 __del__ 之前）。
      // 反序时 gc_prepare_finalizers_nursery 先把垂死实例复制成存活，随后 gc_clear_weakrefs
      // 看到 referent 已不 dying → 弱引用永不清空/回调不触发（与常态 minor 顺序也不一致）。
      gc_clear_weakrefs(vm, true);
      // 幼年可搬实例必须在 nursery 收口前复活/入队：收口会释放 from-space 的 payload
      gc_prepare_finalizers_nursery(vm);
      gc_detach_dead_memviews(vm, true);
      gc_nursery_finish(vm);
    } else {
      gc_nursery_reset_colors(vm);
    }
    gc_immix_finish(vm);
    // 地址键代际：本轮 nursery 只要有对象就推进——即使零存活（无复制/晋升），from-space
    // 交换后同样会被复用；仅凭"迁移数变化"会漏掉全灭翻转的两轮后地址复用假命中。
    if (g.copy_allowed && from_had_objs) gc_bump_move_epoch(vm);
    g.in_minor = 0;
    g.copy_allowed = 0;
    g.nrs_promote_all = 0;
    g.copy_promote = 0;
    g.copy_need_rem = 0;
    if (g.nrs_pending_disable && (!g.nrs[0] || g.nrs_used[g.nrs_active] == 0))
      gc_disable_nursery_now(vm);
    g.nrs_from = nullptr;
    g.nrs_from_used = 0;
    g.nrs_to = nullptr;
    g.nrs_to_cap = 0;
    g.nrs_to_used = 0;
    g.nrs_to_is_pending = 0;
#if defined(PYL_VM_TRACE) || defined(PYLUA_APICHECK)
    // 冻结/禁搬轮 nursery 原址保留：此刻仍有 OLD→幼年边，登记不变式必须在这里也执法
    gc_debug_validate(vm, true);
#ifdef PYLUA_APICHECK
    gc_apicheck_type_attr_caches(vm);
    gc_apicheck_ic_values(vm);
#endif
#endif
    gc_shrink_suspended_stacks(vm);
    gc_update_thresholds(vm);
    return;
  }
  gc_clear_dead_stack_slices(vm);  // Lua ② atomic 死区清写（与 major_atomic 同位）
  gc_fix_weakref_referents(vm);    // 先按转发表修正存活 referent 的地址，再判死/清空
  gc_clear_weakrefs(vm, true);
  gc_prepare_finalizers(vm, true);
  if (g.copy_allowed) {
    gc_detach_dead_memviews(vm, true);  // sweep 前断开死亡视图的导出依赖
    sweep_young(vm);
    gc_nursery_finish(vm);        // 释放死 nursery payload、交换 semispace
  } else {
    gc_detach_dead_memviews(vm, true);
    sweep_young(vm);              // 非移动幼年仍可正常 mark-sweep
    gc_nursery_reset_colors(vm);  // nursery 原址保留，仅复位标记色
  }
  gc_immix_finish(vm);
  g.total_bytes += g.nrs_bytes;
  g.young_bytes += g.nrs_bytes;
  if (g.copy_allowed && from_had_objs) gc_bump_move_epoch(vm);  // 同 full 分支：零存活翻转也要推进
  g.in_minor = 0;
  g.copy_allowed = 0;
  g.nrs_promote_all = 0;
  g.copy_promote = 0;
  g.copy_need_rem = 0;
#if defined(PYL_VM_TRACE) || defined(PYLUA_APICHECK)
  gc_debug_validate(vm);
#endif
  g.young_seen = 0;
  if (!full) {
    g.minor_count++;
    g.minor_since_major++;
    gc_nursery_auto_step(vm);
  }
  if (g.nrs_pending_disable && (!g.nrs[0] || g.nrs_used[g.nrs_active] == 0))
    gc_disable_nursery_now(vm);
  // 又发生一次 minor：重新武装软上限（每个 minor 最多触发一次，避免逐安全点抖动）。
  if (g.old_limit_bytes) g.old_limit_armed = 1;
#ifdef PYLUA_APICHECK
  gc_apicheck_type_attr_caches(vm);  // P1-2 不变式：缓存引用已就地写回、不指死半区
  gc_apicheck_ic_values(vm);         // B1：IC 值槽同样就地写回
#endif
  g.nrs_from = nullptr;
  g.nrs_from_used = 0;
  g.nrs_to = nullptr;
  g.nrs_to_cap = 0;
  g.nrs_to_used = 0;
  g.nrs_to_is_pending = 0;
  gc_drain_finalizers(vm);
  gc_drain_weak_callbacks(vm);
  gc_shrink_suspended_stacks(vm);
  gc_update_thresholds(vm);  // 总字节/young 已重算：刷新 safepoint 门阈值
}

// 分代 minor（STW）：只回收幼年代。
void gc_minor(VM& vm) {
  gc_minor_impl(vm, false);
}

// OOM 后的内存补救：分配失败不再就地回收，推迟到下一个安全点做一次全量回收——脚本捕获 MemoryError 后重试可成功。
__attribute__((noinline)) static void gc_oom_recover(VM& vm) {
  gc_full(vm);
}

void gc_check(VM& vm) {
  GC& g = vm.gc;
  if (g.freeze || g.user_pause) return;  // 冻结/关键区禁用：自动回收不运行（显式 gc_full 不受 user_pause 影响）
  gc_assert_allowed(vm, "gc_check");
#ifdef PYLUA_APICHECK
  vm.reentry_seq++;  // 传不钉契约：安全点即重入点（drain 回调可跑脚本）；release 无读者
#endif
  if (g.oom_pending) gc_oom_recover(vm);
  gc_ensure_del_str(vm);
  gc_drain_finalizers(vm);
  gc_drain_weak_callbacks(vm);
  prof_sample(vm);
  // 空 nursery 上的 pending 可以直接安装/关闭；非空留给下一次 minor。
  gc_apply_pending_if_empty(vm);
  // 老年代软上限：只在安全点启动增量 major，回收后仍超也不阻断分配。
  if (g.old_limit_bytes) {
    size_t rearm = g.old_limit_bytes - g.old_limit_bytes / 8;
    if (!g.old_limit_armed && g.old_bytes <= rearm) g.old_limit_armed = 1;
    if (g.old_limit_armed && g.phase == GCS_PAUSE && g.old_bytes >= g.old_limit_bytes) {
      g.old_limit_hits++;
      g.old_limit_armed = 0;
      if (major_start(vm)) return;
    }
  }
  // 旧只读 mark 插件触发 no_move：先清空已有 nursery（此时插件尚未保存值），之后不再分配。
  // 必须走 gc_full（而非只做 gc_minor_impl(true)）：full minor 的收口分支不 sweep 幼年，也不复位
  // g.objects 里不可搬迁年轻容器（T_TYPE/T_SHAPE/...）的 GC_BLACK；下一轮 minor 的 mark_obj_gray
  // 会因黑色早退，漏标其间新增的子对象并被 sweep_young 回收。gc_full 的整程清扫负责复位颜色。
  if (g.no_move && g.phase == GCS_PAUSE && g.nrs[0] && g.nrs_used[g.nrs_active]) {
    gc_full(vm);
    return;
  }
  if (g.stress) {
    gc_full(vm);  // 压测：安全点做完整回收
    return;
  }
  if (g.phase != GCS_PAUSE) {
    // 周期进行中：按分配债步进（债 = 自上次步进的分配字节 + 基线；预算 = 债×stepmul%（P3 参数化，默认 50 即债/2）——分配越快步进越多，周期长度自限）
    g.step_debt += (g.young_bytes - g.young_seen) + 1024;
    g.young_seen = g.young_bytes;
    uint32_t sm = g.stepmul_pct ? g.stepmul_pct : 50;
    size_t budget = g.step_debt * sm / 100 + 16;
    g.step_debt = 0;
    if (g.phase == GCS_SWEEP)
      gc_sweep_step(vm, budget);  // 增量清扫（预算按对象数）
    else
      major_step(vm, budget);
    if (g.phase == GCS_PAUSE) {  // 周期刚完成：补跑被推迟的 minor（若有）
      if (gc_minor_due(vm)) gc_minor(vm);
    }
    return;
  }
  if (gc_minor_due(vm)) {
    gc_minor(vm);
    // major 触发：存活量增长超比例或 minor 累计达阈值 → 启动增量周期（非整程 STW）
    if (gc_major_due(vm)) major_start(vm);
  }
}

// 显式 safepoint / pyl_gc_poll 的入口在 pyl.h 内联（gc_due 门控）；此处只保留 native 轮询语义。
void pyl_gc_poll(VM& vm) {
  gc_safepoint(vm);
}

void gc_barrier_slow(VM& vm, GCObject* holder, GCObject* child) {
#ifdef PYLUA_APICHECK
  gc_apicheck_value(vm, v_ptrv(holder), "gc_barrier.holder");
  gc_apicheck_value(vm, v_ptrv(child), "gc_barrier.child");
#endif
  GC& g = vm.gc;
  uint16_t ep = (uint16_t)((g.mark_epoch & 3u) << GC_EPOCH_SHIFT);
  if (g.phase == GCS_PROPAGATE && (holder->marked & 0x3) == GC_BLACK &&
      (holder->marked & GC_EPOCH_MASK) == ep) {
    mark_obj_gray(vm, child);
  }
  // 分代屏障：非 nursery holder（老年代，或 g.objects 上的年轻非搬对象/待扫对象）持年轻
  // 引用 → 触碰入记忆集。年轻非搬 holder（如 PROPAGATE 期新建的 Type）同样需要：下一轮
  // minor 只从根与记忆集遍历，sweep_young 只按颜色回收 g.objects 年轻对象。
  if (!gc_is_nursery_object(vm, holder) && !gc_is_old(child)) {
    if (holder->marked & GC_REM_T1) return;
    // 只有在列龄才置 TOUCHED：年轻非搬对象（g.objects 幼年前缀里的 Type/Module/Shape/超大 List）
    // 若在此被改成"老"，sweep_young/记忆集清扫的 `!gc_is_old` 前缀遍历会提前截断，排在其后
    // 的年轻对象全量漏扫、漏清 GC_BLACK → 下轮 minor 悬垂（审计-11 C1）。年轻 holder 只登记
    // 记忆集；它随后按正常年龄阶梯 SURVIVAL→OLD，晋升时 sweep_young 的补登记会兜住。
    if (gc_is_old(holder)) holder->marked = (holder->marked & ~GC_AGE_MASK) | AGE_TOUCHED;
    // 登记失败（扩容拿不到内存）→ rem_overflow：这条 OLD→幼年边由下轮 minor 改做的全量标记兜住。
    // 若失败发生在 GCS_SWEEP（atomic 全量标记已结束），本轮标记覆盖不到它，另置 PENDING。
    if (g.rem_n == g.rem_cap && !rem_grow(vm, &g.remembered, &g.rem_cap)) {
      if (g.phase == GCS_SWEEP) g.arr_flags |= GC_F_REM_PENDING;
      return;
    }
    g.remembered[g.rem_n++] = holder;
    holder->marked |= GC_REM_T1;
  }
}

// v5 插件 barrier 槽：插件把脚本值写入 self 后调用。增量 major 的 PROPAGATE 阶段把新值置灰；
// 分代 minor 的 OLD→幼年边由"带 mark 钩子的 OLD 插件强制重扫"兜底（gc_minor），故此处不记记忆集。
void gc_barrier_value(VM& vm, Value v) {
  if (!v_is_ptr(v)) return;
  if (vm.gc.phase != GCS_PROPAGATE) return;
  mark_obj_gray(vm, v_ptr(v));
}

// ---------------- 分配 ----
// 精确根契约：分配默认【不入根】。产物必须立即写回扫描区（解释器寄存器/栈槽）或显式
// HandleScope 根槽，否则下一个 safepoint 就可能回收它。gc_alloc 与 gc_alloc_tmp 等价——
// 保留两个名字只为表达调用点意图（_tmp = 明确立即写回），不再有 keep 表。
// ---------------- 分配 ----------------
// size-class slab 池（非移动）：每 slab 自带空闲链 + bump 游标；块释放使 slab 变空（nlive==0）
// 即整页归还（每类留 1 个备用），major 收尾清掉全部空 slab。释放按地址二分定位所属 slab。
static inline uint32_t gc_pool_class_of(size_t size) {
  uint32_t n = (uint32_t)((size + GC_POOL_ALIGN - 1) / GC_POOL_ALIGN);
  return n ? n - 1 : 0;  // size==0 防御（正常对象恒 >= sizeof(GCObject)）
}
// 首个 base >= mem 的下标（sorted 按 mem 升序）
static uint32_t gc_pool_sorted_pos(const GcPoolClass& pc, const void* mem) {
  uint32_t lo = 0, hi = pc.sorted_n;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    if ((uintptr_t)pc.sorted[mid]->mem < (uintptr_t)mem) lo = mid + 1;
    else hi = mid;
  }
  return lo;
}
static bool gc_pool_sorted_add(VM& vm, GcPoolClass& pc, GcPoolSlab* s) {
  if (pc.sorted_n == pc.sorted_cap) {
    uint32_t ncap = pc.sorted_cap ? pc.sorted_cap * 2 : 8;
    void* q = vm.alloc_fn(vm.alloc_ud, pc.sorted,
                          (size_t)pc.sorted_cap * sizeof(GcPoolSlab*),
                          (size_t)ncap * sizeof(GcPoolSlab*));
    if (!q) return false;
    pc.sorted = (GcPoolSlab**)q;
    pc.sorted_cap = ncap;
  }
  uint32_t at = gc_pool_sorted_pos(pc, s->mem);
  if (at < pc.sorted_n)
    memmove(&pc.sorted[at + 1], &pc.sorted[at],
            (size_t)(pc.sorted_n - at) * sizeof(GcPoolSlab*));
  pc.sorted[at] = s;
  pc.sorted_n++;
  return true;
}
static void gc_pool_sorted_del(GcPoolClass& pc, GcPoolSlab* s) {
  uint32_t at = gc_pool_sorted_pos(pc, s->mem);
  if (at >= pc.sorted_n || pc.sorted[at] != s) return;
  if (at + 1 < pc.sorted_n)
    memmove(&pc.sorted[at], &pc.sorted[at + 1],
            (size_t)(pc.sorted_n - at - 1) * sizeof(GcPoolSlab*));
  pc.sorted_n--;
  if (pc.last_hit == s) pc.last_hit = nullptr;
}
// 块 → slab（p ∈ [mem, mem+bytes)）：先查最近命中（释放链序≈分配序），再二分。
static GcPoolSlab* gc_pool_find(GcPoolClass& pc, const void* p) {
  uintptr_t a = (uintptr_t)p;
  GcPoolSlab* hit = pc.last_hit;
  if (hit && a >= (uintptr_t)hit->mem && a < (uintptr_t)hit->mem + hit->bytes) return hit;
  uint32_t lo = 0, hi = pc.sorted_n;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    GcPoolSlab* s = pc.sorted[mid];
    if (a < (uintptr_t)s->mem) { hi = mid; continue; }
    if (a >= (uintptr_t)s->mem + s->bytes) { lo = mid + 1; continue; }
    pc.last_hit = s;
    return s;
  }
  return nullptr;
}
// 归还整页 slab（调用方已保证 nlive==0）：摘链/摘索引/清游标，再释放内存与头
static void gc_pool_slab_release(VM& vm, GcPoolClass& pc, GcPoolSlab* s) {
  GcPoolSlab** pp = &pc.slabs;
  while (*pp && *pp != s) pp = &(*pp)->next;
  if (*pp) *pp = s->next;
  gc_pool_sorted_del(pc, s);
  if (pc.current == s) pc.current = nullptr;
  if (pc.last_hit == s) pc.last_hit = nullptr;
  vm.alloc_fn(vm.alloc_ud, s->mem, s->bytes, 0);
  vm.alloc_fn(vm.alloc_ud, s, sizeof(GcPoolSlab), 0);
}
// 新建 slab：全部槽初始空闲（bump 区），empty_n++；失败时原样回滚
static GcPoolSlab* gc_pool_new_slab(VM& vm, GcPoolClass& pc, size_t need) {
  uint32_t cap = (uint32_t)(GC_POOL_SLAB_BYTES / need);
  if (!cap) return nullptr;
  GcPoolSlab* s = (GcPoolSlab*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, sizeof(GcPoolSlab));
  if (!s) return nullptr;
  uint8_t* mem = (uint8_t*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, GC_POOL_SLAB_BYTES);
  if (!mem) {
    vm.alloc_fn(vm.alloc_ud, s, sizeof(GcPoolSlab), 0);
    return nullptr;
  }
  s->next = pc.slabs;
  s->mem = mem;
  s->free_head = nullptr;
  s->bump = mem;
  s->bump_end = mem + (size_t)cap * need;
  s->bytes = GC_POOL_SLAB_BYTES;
  s->cap = cap;
  s->nlive = 0;
  if (!gc_pool_sorted_add(vm, pc, s)) {
    vm.alloc_fn(vm.alloc_ud, mem, GC_POOL_SLAB_BYTES, 0);
    mem = nullptr;
    vm.alloc_fn(vm.alloc_ud, s, sizeof(GcPoolSlab), 0);
    return nullptr;
  }
  pc.slabs = s;
  pc.empty_n++;
  return s;
}
static void* gc_pool_alloc(VM& vm, size_t size) {
  uint32_t cls = gc_pool_class_of(size);
  GcPoolClass& pc = vm.gc.pool[cls];
  size_t need = (size_t)(cls + 1) * GC_POOL_ALIGN;
  GcPoolSlab* s = pc.current;
  if (s && s->nlive >= s->cap) s = nullptr;
  if (!s) {
    // 游标满/未建：先复用其它有空槽的 slab（线性扫描，仅在换 slab 时发生）
    for (uint32_t i = 0; i < pc.sorted_n; i++) {
      GcPoolSlab* t = pc.sorted[i];
      if (t->nlive < t->cap) { s = t; break; }
    }
    if (!s) {
      s = gc_pool_new_slab(vm, pc, need);
      if (!s) return nullptr;
    }
    pc.current = s;
  }
  void* p = nullptr;
  if (s->free_head) {
    p = s->free_head;
    s->free_head = *(void**)p;
  } else {
    p = s->bump;
    s->bump += need;
  }
  if (s->nlive == 0) pc.empty_n--;
  s->nlive++;
  pc.outstanding++;
  return p;
}
// 释放回池（调用方已跑 gc_free_payload）。块首 8 字节复用为空闲链 next（块 >= 16 字节）。
// size 显式传入：对象头与 payload 裸块共用同一套 size-class。
static void gc_pool_free_block(VM& vm, void* p, size_t size) {
  GcPoolClass& pc = vm.gc.pool[gc_pool_class_of(size)];
  GcPoolSlab* s = gc_pool_find(pc, p);
  if (!s) {
#ifdef PYLUA_APICHECK
    fprintf(stderr, "[apicheck] gc_pool_free: 块不属于任何 slab p=%p size=%zu\n", p, size);
    abort();
#else
    return;  // 违反契约：宁可泄漏也不破坏池（正常路径不可达）
#endif
  }
  *(void**)p = s->free_head;
  s->free_head = p;
  s->nlive--;
  if (pc.outstanding) pc.outstanding--;
  if (s->nlive == 0) {
    pc.empty_n++;
    if (pc.empty_n > 1) {  // 已有一个空 slab 备用：本页立即归还（纯内存收益点）
      pc.empty_n--;
      gc_pool_slab_release(vm, pc, s);
    }
  }
}
static void gc_pool_free(VM& vm, GCObject* o) { gc_pool_free_block(vm, o, o->size); }

// ---- payload 裸块分配（P1-5） ----
static inline bool gc_pool_fits(VM& vm, size_t size) {
  return size && size <= GC_POOL_MAX && !vm.gc.pool_off;
}
void* gc_block_alloc(VM& vm, size_t size) {
  if (gc_pool_fits(vm, size)) return gc_pool_alloc(vm, size);
  return vm.alloc_fn(vm.alloc_ud, nullptr, 0, size);
}
void gc_block_free(VM& vm, void* p, size_t size) {
  if (!p) return;
  if (gc_pool_fits(vm, size)) { gc_pool_free_block(vm, p, size); return; }
  vm.alloc_fn(vm.alloc_ud, p, size, 0);
}
// 池内增长用"新块+拷贝+归还旧块"（池无 realloc）；非池块保持 realloc 语义
//（自定义分配器/故障注入的调用计数与观察面不变）。
void* gc_block_grow(VM& vm, void* p, size_t oldsz, size_t newsz) {
  if (!p) return gc_block_alloc(vm, newsz);
  if (newsz <= oldsz) return p;
  if (!gc_pool_fits(vm, oldsz)) return vm.alloc_fn(vm.alloc_ud, p, oldsz, newsz);
  void* q = gc_block_alloc(vm, newsz);
  if (!q) return nullptr;
  memcpy(q, p, oldsz);
  gc_block_free(vm, p, oldsz);
  return q;
}
void* gc_block_alloc_checked(VM& vm, size_t size) {
  void* p = gc_block_alloc(vm, size);
  if (!p) {
    vm.gc.oom_pending = 1;
    pyl_throw_oom(vm, size);
  }
  return p;
}
void* gc_block_grow_checked(VM& vm, void* p, size_t oldsz, size_t newsz) {
  void* q = gc_block_grow(vm, p, oldsz, newsz);
  if (!q) {
    vm.gc.oom_pending = 1;
    pyl_throw_oom(vm, newsz);
  }
  return q;
}
#ifdef PYLUA_APICHECK
// 池不变式对拍：每类 nlive 汇总 == outstanding；sorted 与全量链一致且严格升序
static void gc_pool_check(VM& vm) {
  for (uint32_t ci = 0; ci < GC_POOL_CLASSES; ci++) {
    GcPoolClass& pc = vm.gc.pool[ci];
    uint64_t sum = 0;
    uint32_t n = 0;
    for (GcPoolSlab* s = pc.slabs; s; s = s->next) {
      if (s->nlive > s->cap) {
        fprintf(stderr, "[apicheck] pool class %u slab %p nlive=%u > cap=%u\n",
                (unsigned)ci, (void*)s, (unsigned)s->nlive, (unsigned)s->cap);
        abort();
      }
      sum += s->nlive;
      n++;
    }
    if (sum != pc.outstanding || n != pc.sorted_n) {
      fprintf(stderr,
              "[apicheck] pool class %u 计数漂移: nlive_sum=%llu outstanding=%u "
              "slabs=%u sorted=%u\n",
              (unsigned)ci, (unsigned long long)sum, (unsigned)pc.outstanding,
              (unsigned)n, (unsigned)pc.sorted_n);
      abort();
    }
    for (uint32_t i = 1; i < pc.sorted_n; i++) {
      if ((uintptr_t)pc.sorted[i - 1]->mem >= (uintptr_t)pc.sorted[i]->mem) {
        fprintf(stderr, "[apicheck] pool class %u sorted 失序/重复\n", (unsigned)ci);
        abort();
      }
    }
  }
}
#endif
void gc_pool_destroy(VM& vm) {
  for (uint32_t ci = 0; ci < GC_POOL_CLASSES; ci++) {
    GcPoolClass& pc = vm.gc.pool[ci];
    GcPoolSlab* s = pc.slabs;
    while (s) {
      GcPoolSlab* n = s->next;
      vm.alloc_fn(vm.alloc_ud, s->mem, s->bytes, 0);
      vm.alloc_fn(vm.alloc_ud, s, sizeof(GcPoolSlab), 0);
      s = n;
    }
    if (pc.sorted)
      vm.alloc_fn(vm.alloc_ud, pc.sorted, (size_t)pc.sorted_cap * sizeof(GcPoolSlab*), 0);
    pc.slabs = nullptr;
    pc.current = nullptr;
    pc.sorted = nullptr;
    pc.sorted_n = pc.sorted_cap = 0;
    pc.last_hit = nullptr;
    pc.empty_n = 0;
    pc.outstanding = 0;
  }
}
// major 收尾：归还每个类的全部空 slab（含每类保留的那 1 个备用）——峰值后内存回落。
void gc_pool_sweep(VM& vm) {
  if (vm.gc.pool_off) return;
  for (uint32_t ci = 0; ci < GC_POOL_CLASSES; ci++) {
    GcPoolClass& pc = vm.gc.pool[ci];
    if (!pc.slabs) continue;
    GcPoolSlab** pp = &pc.slabs;
    while (*pp) {
      GcPoolSlab* s = *pp;
      if (s->nlive == 0) {
        *pp = s->next;
        gc_pool_sorted_del(pc, s);
        if (pc.current == s) pc.current = nullptr;
        if (pc.last_hit == s) pc.last_hit = nullptr;
        vm.alloc_fn(vm.alloc_ud, s->mem, s->bytes, 0);
        vm.alloc_fn(vm.alloc_ud, s, sizeof(GcPoolSlab), 0);
      } else {
        pp = &s->next;
      }
    }
    pc.empty_n = 0;
    if (!pc.slabs) {
      if (pc.sorted)
        vm.alloc_fn(vm.alloc_ud, pc.sorted, (size_t)pc.sorted_cap * sizeof(GcPoolSlab*), 0);
      pc.sorted = nullptr;
      pc.sorted_n = pc.sorted_cap = 0;
      pc.current = nullptr;
      pc.last_hit = nullptr;
    }
  }
#ifdef PYLUA_APICHECK
  gc_pool_check(vm);
#endif
}
// 非移动老年代出生：宿主/引擎长期缓存裸 Dict* 等对象用（不参与 semispace）。
void* gc_alloc_old(VM& vm, TypeTag tt, size_t size) {
  GCObject* o = gc_alloc_old_nothrow(vm, tt, size);
  if (!o) {
    vm.gc.oom_pending = 1;
    pyl_throw_oom(vm, size);
  }
  o->marked = (uint16_t)(g_white(vm) | AGE_OLD);
  gc_link_old(vm, o);
  vm.gc.old_bytes += size;
  vm.gc.total_bytes += size;
  return o;
}

// 精确根契约：分配默认【不入根】。产物必须立即写回扫描区（解释器寄存器/栈槽）或显式
// HandleScope 根槽，否则下一个 safepoint 就可能回收它。gc_alloc 与 gc_alloc_tmp 等价——
// 保留两个名字只为表达调用点意图（_tmp = 明确立即写回），不再有 keep 表。
constexpr size_t GC_NRS_OBJ_MAX = 16 * 1024;  // 超过此大小直接走非移动年轻代（避免整块复制）

// ---- M3 opt-in：Immix 年轻代适配（旧 GCObject/TypeTag 直通）----
static void* gc_immix_alloc_adapter(void* ud, void* ptr, size_t osize, size_t nsize) {
  VM* vm = static_cast<VM*>(ud);
  return vm->alloc_fn(vm->alloc_ud, ptr, osize, nsize);
}

static void gc_immix_ensure(VM& vm) {
  GC& g = vm.gc;
  if (g.immix || g.nrs_off) return;
  size_t cap = g.nrs_target ? g.nrs_target : (256 * 1024);
  if (cap < 64 * 1024) cap = 64 * 1024;
  if (cap > 64ull * 1024 * 1024) cap = 64ull * 1024 * 1024;
  uint32_t max_blocks = (uint32_t)(cap / mm::kBlockBytes);
  if (max_blocks < 8) max_blocks = 8;
  uint32_t initial = max_blocks < 8 ? max_blocks : 8;
  auto* sp = new (std::nothrow) mm::ImmixSpace();
  auto* al = new (std::nothrow) mm::Allocator();
  if (!sp || !al) {
    delete sp;
    delete al;
    g.nrs_off = 1;
    g.nrs_resize_status = GCRS_OOM;
    g.nrs_resize_reason = GCRR_OOM;
    return;
  }
  al->fn = &gc_immix_alloc_adapter;
  al->ud = &vm;
  sp->init(al, initial, max_blocks, g.immix_chunk_bytes);
  g.immix = sp;
  g.immix_alloc = al;
  g.nrs_bytes = 0;
  if (!g.nrs_requested) g.nrs_requested = cap;
  gc_update_large_obj_max(g);
  gc_update_thresholds(vm);
}

bool gc_immix_owns(VM& vm, const void* p) {
  return vm.gc.immix && vm.gc.immix->owns(p);
}

// gc.stats 用：Immix 对象不在 objects 链/半区缓冲里，需按块遍历计数。
static void gc_immix_count_cb(void* p, mm::GCObject*) { ++*(uint32_t*)p; }
uint32_t gc_immix_object_count(VM& vm) {
  uint32_t n = 0;
  if (vm.gc.immix) vm.gc.immix->for_each_object(&gc_immix_count_cb, &n);
  return n;
}

static bool gc_immix_is_pinned(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  for (uint32_t i = 0; i < g.immix_pinned_n; i++) {
    if (g.immix_pinned[i] == o) return true;
  }
  return false;
}

// 只追加（调用方保证不重复）：禁搬轮把"全部原址保留对象"一次记入 pin 表，
// 供随后的 major 当根用；逐对象走 gc_immix_pin 的 O(n) 去重会退化成 O(n²)。
static bool gc_immix_pin_append(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  if (g.immix_pinned_n == g.immix_pinned_cap) {
    uint32_t ncap = g.immix_pinned_cap ? g.immix_pinned_cap * 2 : 64;
    GCObject** q = (GCObject**)vm.alloc_fn(vm.alloc_ud, g.immix_pinned,
        (size_t)g.immix_pinned_cap * sizeof(GCObject*),
        (size_t)ncap * sizeof(GCObject*));
    if (!q) return false;
    g.immix_pinned = q;
    g.immix_pinned_cap = ncap;
  }
  g.immix_pinned[g.immix_pinned_n++] = o;
  g.immix->mark_lines((mm::GCObject*)o);
  return true;
}
static void gc_immix_pin(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  if (gc_immix_is_pinned(vm, o)) {
    g.immix->mark_lines((mm::GCObject*)o);
    return;
  }
  if (!gc_immix_pin_append(vm, o)) g.immix_pin_overflow = 1;  // pin 不完整：本轮禁止搬迁（安全降级）
  // 注意：这里不立即置灰。精确根遍历（根 + 记忆集）跑完后才能区分"被唯一定位到"
  // 与"仅被 C 栈字钉住"：后者也要保活并遍历子图（见 gc_minor_impl 的 pin-only 段），
  // 但可终结实例需要照常触发 __del__（否则保守扫描的寄存器残留会让终结器永不兑现）。
}

static void gc_immix_pin_word(VM& vm, uintptr_t word) {
  if (!word || !vm.gc.immix) return;
  auto* p = reinterpret_cast<void*>(word);
  if (!vm.gc.immix->owns(p)) return;
  auto* mo = vm.gc.immix->object_start_for(p);
  if (mo) gc_immix_pin(vm, (GCObject*)mo);
}

static void gc_immix_conservative_scan(VM& vm) {
  if (!vm.gc.immix) return;
  mm::StackRange r = mm::current_thread_stack_range();
  if (!r.lo || !r.hi) return;
  uintptr_t regs[16];
  mm::capture_registers(regs);
  for (uintptr_t w : regs) gc_immix_pin_word(vm, w);
  void* sp = mm::capture_stack_pointer();
  uintptr_t lo = (uintptr_t)r.lo, cur = (uintptr_t)sp, hi = (uintptr_t)r.hi;
  if (cur < lo) cur = lo;
  if (cur >= hi) return;
  cur = (cur + sizeof(uintptr_t) - 1) & ~(sizeof(uintptr_t) - 1);
  for (; cur + sizeof(uintptr_t) <= hi; cur += sizeof(uintptr_t)) {
    uintptr_t word = 0;
    memcpy(&word, (const void*)cur, sizeof(word));
    gc_immix_pin_word(vm, word);
  }
}

static void gc_immix_mark_all_cb(void* ctx, mm::GCObject* mo) {
  VM* vm = static_cast<VM*>(ctx);
  vm->gc.immix->mark_lines(mo);
  // 禁搬轮全部对象原址保留：必须把每个对象都当根扫一遍，否则其子对象（含 semispace
  // 幼年）无人标记，sweep_young 照样回收 → 保留下来的对象字段悬垂。
  mark_obj_gray_force(*vm, (GCObject*)mo);
}
// 禁搬轮：全部原址保留对象进入 pin 表，作为随后 major 的根（见 major_atomic）。
static void gc_immix_pin_all_cb(void* ctx, mm::GCObject* mo) {
  VM* vm = static_cast<VM*>(ctx);
  if (!gc_immix_pin_append(*vm, (GCObject*)mo)) vm->gc.immix_pin_overflow = 1;
}

static bool gc_immix_keep_cb(void* ctx, mm::GCObject* mo) {
  VM& vm = *static_cast<VM*>(ctx);
  GCObject* o = (GCObject*)mo;
  if (vm.gc.immix_no_copy) return true;           // 禁搬轮：全部原址保留
  if (o->marked & GC_FORWARDED) return false;     // 已复制：from-space 死内存（payload 归副本）
  if (gc_immix_is_pinned(vm, o)) return true;     // 保守钉住：原址存活
  // 真死：释放外置载荷（List/Dict/Instance/ByteArray/Array/LRU）。sweep_custom 逐块遍历
  // 已分配对象，等价于 semispace 的 nrs_payload 侧表职责，Immix 对象不进侧表。
  // MemView 的 owner 已在 gc_detach_dead_memviews 修正到存活副本或清空（此处只归还计数）。
  if (o->tt == T_MEMVIEW) gc_free_memview(vm, o);
  else if (g_gc_has_payload[o->tt]) gc_free_payload(vm, o);
  gc_uid_erase(vm, o);                            // 真死：身份侧表删除
  o->marked &= (uint16_t)~GC_NRS_TRACKED;
  return false;
}

static void gc_immix_survivor_cb(void* ctx, mm::GCObject* mo) {
  VM& vm = *static_cast<VM*>(ctx);
  GCObject* o = (GCObject*)mo;
  uint16_t age = (uint16_t)(o->marked & GC_AGE_MASK);
  if (!vm.gc.immix_no_copy && age < AGE_SURVIVAL) age = AGE_SURVIVAL;
  o->marked = (uint16_t)((o->marked &
      ~(uint16_t)(0x3u | GC_AGE_MASK | GC_REM_T1 | GC_COPY_PROMOTE | GC_FORWARDED | GC_SEEN)) |
      age | g_white(vm));
}

static void gc_immix_finish(VM& vm) {
  GC& g = vm.gc;
  if (!g.immix) return;
  g.immix->sweep_custom(&gc_immix_keep_cb, &vm);
  g.immix->for_each_object(&gc_immix_survivor_cb, &vm);
  g.immix->finish_collection();
  g.nrs_bytes += g.immix->used_bytes();
  // pin 表与 pin_overflow 保留到下一次 minor 入口（那里清零重扫）：本轮保留对象的指针集
  // 还要供随后的 major 当根（pin-only 对象的子图必须随 major 标活）；overflow 则提示
  // major 走"整块根化"兜底。immix_no_copy 是本轮决策位，照旧清零。
  g.immix_no_copy = 0;
}

static void gc_ensure_nursery(VM& vm) {
  GC& g = vm.gc;
  if (g.nrs_off || g.no_move) return;
  if (g.immix_mode && !g.immix) gc_immix_ensure(vm);
  if (g.nrs[0]) return;
  size_t cap = g.nrs_target ? g.nrs_target : (256 * 1024);
  if (cap < 64 * 1024) cap = 64 * 1024;
  if (cap > 64ull * 1024 * 1024) cap = 64ull * 1024 * 1024;
  cap = (cap + 65535u) & ~(size_t)65535u;
  uint8_t* a = (uint8_t*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, cap);
  uint8_t* b = a ? (uint8_t*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, cap) : nullptr;
  if (!a || !b) {
    if (a) vm.alloc_fn(vm.alloc_ud, a, cap, 0);
    if (b) vm.alloc_fn(vm.alloc_ud, b, cap, 0);
    g.nrs_off = 1;  // 分配失败：保持非移动路径，不再重试
    g.nrs_resize_status = GCRS_OOM;
    g.nrs_resize_reason = GCRR_OOM;
    return;
  }
  g.nrs[0] = a;
  g.nrs[1] = b;
  g.nrs_cap = cap;
  g.nrs_active = 0;
  g.nrs_used[0] = 0;
  g.nrs_used[1] = 0;
  g.nrs_hwm[0] = 0;
  g.nrs_hwm[1] = 0;
  g.nrs_bytes = 0;
  if (!g.nrs_requested) g.nrs_requested = cap;
  gc_update_large_obj_max(g);
  gc_update_thresholds(vm);
}

void* gc_alloc_tmp(VM& vm, TypeTag tt, size_t size) {
  // 注意：stress 回收不在此处触发——分配处于"对象构造中"的不一致窗口，回收一律经
  // gc_safepoint / pyl_gc_poll 在显式安全点执行。
  GC& g = vm.gc;
  size_t lomax = g.large_obj_max ? g.large_obj_max : GC_NRS_OBJ_MAX;
  // 增量 major 的标记窗口（PROPAGATE）禁止新建 nursery 对象：新对象以老年代出生，由 atomic
  // 根重扫 + 翻白统一判定可达性。SWEEP 阶段标记已结束、待扫链已摘下，新对象不参与本轮判定——
  // 放回 nursery 正常出生，让随后的 minor 立即回收（否则清扫期分配的老年代垃圾要等下一轮 major，
  // payload 触发线/内存上界都会失效）。
  if (g.phase == GCS_PROPAGATE && g_gc_movable[tt] && !g.no_move && size <= lomax) {
    return gc_alloc_old(vm, tt, size);
  }
  // 搬迁白名单 + 小对象：semispace bump 分配（不链入 objects；minor 时复制/晋升）
  if (g_gc_movable[tt] && !g.no_move && size <= lomax) {
    gc_ensure_nursery(vm);
    if (g.immix && g_immix_types[tt]) {
      auto* mo = g.immix->allocate((mm::TypeTag)tt, size);
      if (mo) {
        GCObject* o = (GCObject*)mo;
        o->marked = (uint16_t)(g_white(vm) | AGE_NEW);
        // MemView 不登记 nrs_views：Immix 视图每轮按块全扫（detach/keep_cb 逐对象处理），
        // 侧表只服务 semispace from-space 的 O(live) 收口。
        g.total_bytes += size;
        g.young_bytes += size;
        g.nrs_bytes += size;
        return o;
      }
    }
    if (g.nrs[0]) {
      size_t need = (size + 15u) & ~(size_t)15u;
      uint8_t a = g.nrs_active;
      if (g.nrs_used[a] + need <= g.nrs_cap) {
        GCObject* o = (GCObject*)(g.nrs[a] + g.nrs_used[a]);
        g.nrs_used[a] += need;
        if (g.nrs_used[a] > g.nrs_hwm[a]) g.nrs_hwm[a] = g.nrs_used[a];
        if (g.nrs_used[a] > g.nrs_peak) g.nrs_peak = g.nrs_used[a];
        memset(o, 0, size);
        if ((uintptr_t)o >= (1ull << 48)) {
          fprintf(stderr, "pylua: nursery address >48-bit, NaN-Boxing invariant broken\n");
          abort();
        }
        o->next = nullptr;
        o->size = (uint32_t)size;
        o->tt = (uint8_t)tt;
        o->marked = (uint16_t)(g_white(vm) | AGE_NEW);
                // 侧表：MemView 出生登记（死亡视图要在 minor 收口前断开 owner/归还导出计数）
        if (tt == T_MEMVIEW)
          nrs_table_push(vm, &g.nrs_views, &g.nrs_views_n, &g.nrs_views_cap, o,
                           GC_F_NRS_VIEWS);
        g.total_bytes += size;
        g.young_bytes += size;
        g.nrs_bytes += size;
        return o;
      }
    }
  }
  void* p = (size <= GC_POOL_MAX && !g.pool_off)
                ? gc_pool_alloc(vm, size)
                : vm.alloc_fn(vm.alloc_ud, nullptr, 0, size);
  if (!p) {
    // 分配失败直抛预置 MemoryError 单例（pyl_throw_oom，零分配）。
    g.oom_pending = 1;
    pyl_throw_oom(vm, size);
  }
  GCObject* o = (GCObject*)p;
  // 默认零初始化：消灭"对象已上链但字段是垃圾"的半建窗 UAF 类缺陷（typed constructor
  // 不再必须手工逐字段清空；法证投毒档同样先零化）。
  memset(o, 0, size);
#ifdef PYL_VM_TRACE
  {
    extern thread_local uintptr_t pyl_dbg_dead_ptrs[512];
    extern thread_local unsigned pyl_dbg_dead_n;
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
  if (g.phase == GCS_SWEEP) {
    // 清扫期新生（不可搬类型）：本轮待扫链已摘下，新对象不参与本轮判定，直接以 OLD 出生——
    // 保持“幼年前缀在链头、老年代段从 young_last 之后开始”的不变式（清扫期 young_last 恒空）。
    o->marked = (uint16_t)(g_white(vm) | AGE_OLD);
    g.old_bytes += size;  // OLD 出生必须进老年代账（sweep_young 重置 total_bytes=old_bytes 会吞掉漏记；审计-11 M2）
  } else {
    if (!g.young_last) g.young_last = o;  // 新对象成为唯一幼年（链上老年代段从它之后开始）
    o->marked = (uint16_t)(g_white(vm) | AGE_NEW);
  }
  o->size = (uint32_t)size;
  o->tt = (uint8_t)tt;
    g.total_bytes += size;
  if (g.phase != GCS_SWEEP) g.young_bytes += size;  // 清扫期新对象为 OLD，不进幼年账
  return o;
}

// 分配默认不入根：与 gc_alloc_tmp 同一语义。调用方负责把产物写入扫描区或 HandleScope。
void* gc_alloc(VM& vm, TypeTag tt, size_t size) {
  return gc_alloc_tmp(vm, tt, size);
}

void* pyl_realloc_checked(VM& vm, void* p, size_t oldsz, size_t newsz) {
  void* q = vm.alloc_fn(vm.alloc_ud, p, oldsz, newsz);
  if (!q) {
    vm.gc.oom_pending = 1;  // 下一个安全点补一次全量回收
    pyl_throw_oom(vm, newsz);
  }
  return q;
}

// ---- 关键区禁 GC ----
// user_pause 为嵌套计数：内层 enable 不结束外层的禁用区。
void pyl_gc_disable(VM& vm) { if (vm.gc.user_pause != 0xFF) vm.gc.user_pause++; }
void pyl_gc_enable(VM& vm) { if (vm.gc.user_pause) vm.gc.user_pause--; }
bool pyl_gc_is_disabled(const VM& vm) { return vm.gc.user_pause != 0; }

// ---- 禁 GC 守卫的登记栈 ----
// 登记项放在 VM 自己的数组里，不放守卫对象里：longjmp 落点恢复时只读这里，不读已经被抛弃的栈帧。
uint32_t pyl_gc_pause_enter(VM& vm) {
  if (vm.pause_n == vm.pause_cap) {
    uint32_t ncap = vm.pause_cap ? vm.pause_cap * 2 : 16;
    vm.pauses = (GcPauseRec*)pyl_realloc_checked(vm, vm.pauses,
        (size_t)vm.pause_cap * sizeof(GcPauseRec), (size_t)ncap * sizeof(GcPauseRec));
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
  // 全清场景（vm_destroy）：一切对象合法死亡，护栏无意义且会读运行期过期快照产生假阳性——屏蔽之（snap_n 清零后 gc_pf_free 的断言直接跳过）
  vm.gc.guard_snap_n = 0;
  vm.open_upvals = nullptr;  // 全部 Upvalue 与 Coroutine 一同销毁，避免 gc_free_coroutine 读已释放 Upvalue
  vm.weak_head = nullptr;    // 全清路径不逐个摘 WeakRef 链
  // 增量 SWEEP 中途销毁：待扫链里的 MemView 必须先断开 owner——下面 pass 0 释放 objects
  // 链后，pass 1 再对 sweep_list 中的视图归还导出计数（gc_free_memview 解引用 owner）即 UAF
  // （审计-11 H3）。objects 链与 nursery 的视图由 gc_nursery_destroy 统一断开。
  for (GCObject* o = vm.gc.sweep_list; o; o = o->next)
    if (o->tt == T_MEMVIEW && !((MemView*)o)->released)
      ((MemView*)o)->owner = VAL_NONE;
  gc_nursery_destroy(vm);    // nursery 对象不在 objects 链上：先断视图依赖再释放 payload/两片内存
  // 增量 SWEEP 中途销毁：待扫链独立于 objects，需一并全清（幸存者已头插回主链，这里只剩未扫项）
  for (int pass = 0; pass < 2; pass++) {
    GCObject* o = pass == 0 ? vm.gc.objects : vm.gc.sweep_list;
    while (o) {
      GCObject* n = o->next;
      if (g_gc_has_payload[o->tt]) gc_free_payload(vm, o);
      if (vm.gc.poison) o->tt = 0xFF;  // 法证投毒（同 sweep_release）
      gc_object_free(vm, o);
      o = n;
    }
  }
  vm.gc.objects = nullptr;
  vm.gc.sweep_list = nullptr;
  vm.gc.sweep_cur = nullptr;
  vm.gc.sweep_link = nullptr;
  vm.gc.young_last = nullptr;
  vm.gc.old_head = nullptr;
  vm.gc.co_roots_n = 0;  // 数组本体 vm_destroy 释放（全清路径不逐个摘除）
  vm.gc.finals_n = 0;
  vm.gc.old_bytes = 0;
  gc_uid_clear(vm);  // 惰性 uid 侧表随全清释放
}

// ---- free_payload 释放通道 ----
// 契约：free_payload 只准释放 alloc_fn 产的【裸资源】（items/entries/code 数组、FILE*、注册表引用等）
static void gc_guard_snapshot(VM& vm) {
  if (!vm.gc.guard) return;
  // 计数→容量→填充→排序（裸数组，alloc_fn 托管；手写排序/二分——内核风格，亦规避标准库模板在此环境的内联疑点）
  uint32_t n = 0;
  for (GCObject* o = vm.gc.objects; o; o = o->next) n++;
  if (vm.gc.nrs[0]) {
    for (int s = 0; s < 2; s++) {
      uint8_t* p = vm.gc.nrs[s];
      uint8_t* end = p + vm.gc.nrs_used[s];
      while (p < end) {
        GCObject* o = (GCObject*)p;
        uint32_t sz = o->size;
        if (sz < sizeof(GCObject)) break;
        p += ((size_t)sz + 15u) & ~(size_t)15u;
        n++;
      }
    }
  }
  if (n > vm.gc.guard_snap_cap) {
    if (vm.gc.guard_snap) {
      vm.alloc_fn(vm.alloc_ud, (void*)vm.gc.guard_snap, 0, 0);
      vm.gc.guard_snap = nullptr;
    }
    vm.gc.guard_snap_cap = n * 2;
    vm.gc.guard_snap = (const GCObject**)vm.alloc_fn(vm.alloc_ud, nullptr, 0,
                                                     vm.gc.guard_snap_cap * sizeof(void*));
    if (!vm.gc.guard_snap) {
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
  if (vm.gc.nrs[0]) {
    for (int s = 0; s < 2; s++) {
      uint8_t* p = vm.gc.nrs[s];
      uint8_t* end = p + vm.gc.nrs_used[s];
      while (p < end) {
        GCObject* o = (GCObject*)p;
        uint32_t sz = o->size;
        if (sz < sizeof(GCObject)) break;
        p += ((size_t)sz + 15u) & ~(size_t)15u;
        vm.gc.guard_snap[i++] = o;
      }
    }
  }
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

// ---- free_payload 小函数（自 switch case 体逐字抽取；free1 lambda → gc_pf_free 直调） ----
static void gc_free_none(VM&, GCObject*) {}
static void gc_free_list(VM& vm, GCObject* o) {
  List* l = (List*)o;
  if (l->items && l->items != l->inline_items) {
    gc_payload_sub(vm, (size_t)l->cap * sizeof(Value));
    gc_block_free(vm, l->items, (size_t)l->cap * sizeof(Value));
  }
}
static void gc_free_dict(VM& vm, GCObject* o) {
  Dict* d = (Dict*)o;
  size_t eb = d->entries
                  ? (size_t)d->ecap * (sizeof(Entry) + (d->generic ? sizeof(uint64_t) : 0))
                  : 0;
  size_t ib = d->index ? (size_t)d->icap * sizeof(uint32_t) : 0;
  gc_payload_sub(vm, eb + ib);
  gc_block_free(vm, d->entries, eb);
  gc_block_free(vm, d->index, ib);
}
static void gc_free_proto(VM& vm, GCObject* o) {  Proto* p = (Proto*)o;
  gc_pf_free(vm, p->code, o); gc_pf_free(vm, p->lines, o); gc_pf_free(vm, p->cols, o);
  gc_pf_free(vm, p->k, o); gc_pf_free(vm, p->protos, o); gc_pf_free(vm, p->upvals, o);
  gc_pf_free(vm, p->param_names, o); gc_pf_free(vm, p->kwonly_names, o);
  gc_pf_free(vm, p->tryb, o); gc_pf_free(vm, p->ics, o); gc_pf_free(vm, p->ic_map, o);
  gc_pf_free(vm, p->varnames, o); gc_pf_free(vm, p->localvars, o);
  if (p->mon_data) {
    ProtoMon* pm = (ProtoMon*)p->mon_data;
    if (pm->dis) vm.alloc_fn(vm.alloc_ud, pm->dis, 0, 0);  // DISABLE 位图（懒分配的独立块）
    vm.alloc_fn(vm.alloc_ud, p->mon_data, 0, 0);
    p->mon_data = nullptr;
  }
}
// 监控状态回收：清 vm.mon（vm_destroy 路径；子缓存 Dict 由通用回收负责）
static void gc_free_monitor(VM& vm, GCObject* o) {
  if (vm.mon == (MonitorState*)o) vm.mon = nullptr;
}
// T_FUNCTION/T_TYPE：upvals/mro 数组内联于对象尾部，不单独释放（gc_free_none）
static void gc_free_coroutine(VM& vm, GCObject* o) {
  Coroutine* co = (Coroutine*)o;
  // 调试帧缓存：协程回收前把挂在它 CallInfo 上的帧移出缓存并失效（FrameObj 不保活 co，
  // 故此处可被回收；避免缓存持有已释放 ci 的帧对象）。清扫窗口用不 rehash 的变体：
  // 此处可能正处在 sweep_young 中，任何 OOM longjmp 都会留下损坏的 GC 状态。
  if (vm.mon) {
    for (CallInfo* c = co->base_ci.next; c; c = c->next) mon_frame_pop_dead(vm, c);
  }
  // 先关闭指向本协程栈的所有 open upvalue：栈即将释放，若闭包仍存活（Upvalue 对象被引用），其 slot 会变成悬挂指针——后续 GC 遍历即 UAF
    if (co->stack) {
      Value* lo = co->stack;
      Value* hi = co->stack + co->stacksize;
      Upvalue** link = &vm.open_upvals;
      while (*link) {
        Upvalue* u = *link;
        if (!u->slot) { link = &u->next_open; continue; }  // 空防御（不变量下不可达）
        if ((uintptr_t)u->slot < (uintptr_t)lo) break;
        if ((uintptr_t)u->slot >= (uintptr_t)lo && (uintptr_t)u->slot < (uintptr_t)hi) {
          u->closed = *u->slot;
          // minor 期间补齐屏障；GCS_SWEEP 期同理——清扫窗口内新建的 nursery 对象不进
          // 待扫链，若此处闭合值来自 nursery，存活 Upvalue（收尾晋升 OLD）会漏登记
          // OLD→幼年边（审计-11 H1）。其余相位（PAUSE/PROPAGATE）由既有路径兜住。
          if (vm.gc.in_minor || vm.gc.phase == GCS_SWEEP)
            gc_barrier(vm, (GCObject*)u, u->closed);
          u->slot = &u->closed;
          *link = u->next_open;
        } else {
          link = &u->next_open;
        }
      }
    }
  if (co->stack_os) stack_release(vm, co->stack, co->stacksize, 1);
  else gc_pf_free(vm, co->stack, o);
  gc_pf_free(vm, co->roots, o);
  CallInfo* ci = co->base_ci.next;
  while (ci) { CallInfo* n = ci->next; ci->next = vm.free_cis; vm.free_cis = ci; ci = n; }
}
static void gc_free_instance(VM& vm, GCObject* o) {
  Instance* in = (Instance*)o;
  if (in->slots && !inst_slots_inline(in)) {  // 内联 slots 随对象本体释放
    gc_payload_sub(vm, (size_t)inst_cap(in) * sizeof(Value));
    gc_block_free(vm, in->slots, (size_t)inst_cap(in) * sizeof(Value));
  }
  in->slots = nullptr;
  inst_set_cap(in, 0);
  in->shape = nullptr;
  inst_free_ext(vm, in);
}
static void gc_free_shape(VM& vm, GCObject* o) {
  Shape* s = (Shape*)o;
  ShapeEdge* e = s->edges;
  size_t n = 0;
  while (e) {
    ShapeEdge* nxt = e->next;
    gc_block_free(vm, e, sizeof(ShapeEdge));
    n++;
    e = nxt;
  }
  gc_payload_sub(vm, n * sizeof(ShapeEdge));
  s->edges = nullptr;
}
// 文件对象回收兜底：未显式 close 则关闭（防句柄泄漏）v0.12：sys.stdout/stderr（std=1/2）fp 恒 nullptr，实流归进程所有——不在此关
static void gc_free_file(VM&, GCObject* o) {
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
  ByteArray* b = (ByteArray*)o;
  gc_payload_sub(vm, b->cap);
  gc_block_free(vm, b->data, b->cap);
}
static void gc_free_array(VM& vm, GCObject* o) {
  Array* a = (Array*)o;
  size_t bytes = (size_t)a->cap * arr_itemsize(a);
  gc_payload_sub(vm, bytes);
  gc_block_free(vm, a->data, bytes);
}
// lru_cache 内核：fn/map 挂根 + 槽位数组逐槽 key/val（Dict 条目区同型；free 链槽的 key/val 恒 VAL_UNDEF——归还即清，无死值可扫）
static void gc_trav_lru(VM& vm, GCObject* o) {
  LruCache* c = (LruCache*)o;
  gc_mark_value(vm, &c->fn);
  gc_mark_obj(vm, &c->map);
  if (c->slots) {
    for (uint32_t i = 0; i < c->cap; i++) {
      if (c->slots[i].key == VAL_UNDEF) continue;
      gc_mark_value(vm, &c->slots[i].key);
      gc_mark_value(vm, &c->slots[i].val);
    }
  }
}
static void gc_free_lru(VM& vm, GCObject* o) {
  LruCache* c = (LruCache*)o;
  if (c->slots) {
    gc_payload_sub(vm, (size_t)c->cap * sizeof(LruSlot));
    gc_block_free(vm, c->slots, (size_t)c->cap * sizeof(LruSlot));
  }
}
// memoryview（本次轮）：归还基对象的导出计数。
static void gc_free_memview(VM& vm, GCObject* o) {
  MemView* m = (MemView*)o;
  // 已显式 release 的视图在 m_mv_release 里递减过 exports 并清了 owner/data
  if (m->released || !v_is_ptr(m->owner)) return;
  GCObject* own = v_ptr(m->owner);
  if (own->tt == T_BYTEARRAY) ((ByteArray*)own)->exports--;
  else if (own->tt == T_ARRAY) ((Array*)own)->exports--;
}
static void gc_free_csvreader(VM& vm, GCObject* o) {
  gc_pf_free(vm, ((CsvReader*)o)->field, o);
}
static void gc_free_channel(VM&, GCObject* o) {
  pyl_channel_unref(((Channel*)o)->cid);
}
static void gc_free_thread(VM&, GCObject* o) {
  pyl_thread_unref(((ThreadH*)o)->tid);
}

// T_PLUGIN（v8）：只标记宿主托管的 type/attrs。插件 C 侧脚本值全部是句柄，
// 句柄表本身是根；不再需要在插件对象上枚举 mark/mark_slots。
static void gc_trav_plugin(VM& vm, GCObject* o) {
  PluginObj* po = (PluginObj*)o;
  gc_mark_obj(vm, &po->type);
  gc_mark_obj(vm, &po->attrs);
}
static void gc_free_plugin(VM& vm, GCObject* o) {
  PluginObj* po = (PluginObj*)o;
  // v6：先摘除该对象的 asyncio 登记/排队回调，再跑插件 free（free 内禁用 VM/api）
  pyl_aio_release_owner(vm, po->self);
  if (po->hooks && po->hooks->free) (po->hooks->free)(po->self);
}

// T_NATIVE：user 默认是借用载荷（宿主盒/静态表/小整数），仅当 user_free 非空时才拥有并释放
static void gc_free_native(VM&, GCObject* o) {
  Native* n = (Native*)o;
  void (*f)(void*) = n->user_free;
  if (f) {
    n->user_free = nullptr;  // 防重复释放
    f(n->user);
  }
}

// ---- weakref ----
// 弱语义本体：referent 不追（trav 缺席即不保活——本类型 traverse 只标 callback）
static void gc_trav_weakref(VM& vm, GCObject* o) {
  WeakRef* w = (WeakRef*)o;
  if (w->callback != VAL_NONE) gc_mark_value(vm, &w->callback);
}
static void gc_free_weakref(VM& vm, GCObject* o) {
  WeakRef* w = (WeakRef*)o;
  if (!vm.weak_head) return;  // gc_free_all 全清路径已置空
  if (w->prev) w->prev->next = w->next;
  else if (vm.weak_head == w) vm.weak_head = w->next;
  if (w->next) w->next->prev = w->prev;
  w->prev = w->next = nullptr;
}
// 待 drain 的 (cb, referent) 对入队（alloc_fn 手工管理——VM 禁 vector 纪律）返回 false=扩容拿不到内存、未入队（旧队完好）。
static bool weak_pending_push(VM& vm, Value cb, Value ref) {
  if (vm.weak_pending_n == vm.weak_pending_cap) {
    // 每条目成对 Value（callback, ref）→ elemsz=2*sizeof(Value)；realloc 全量搬旧块
    uint32_t nc;
    Value* np = (Value*)gc_arr_grow(vm, vm.weak_pending, vm.weak_pending_cap, &nc,
                                    2 * sizeof(Value), 8);
    if (!np) return false;
    vm.weak_pending = np;
    vm.weak_pending_cap = nc;
  }
  vm.weak_pending[vm.weak_pending_n * 2] = cb;
  vm.weak_pending[vm.weak_pending_n * 2 + 1] = ref;
  vm.weak_pending_n++;
  return true;
}
// 清除点（gc_minor / major_atomic：propagate 后 sweep 前调用）。
void gc_clear_weakrefs(VM& vm, bool minor) {
  if (!vm.weak_head) return;
  bool resurrected = false;
  // 两遍：先把全部"referent 将死"的弱引用清空/入队，再统一复活。单遍时首个带回调弱引用
  // 的 gc_resurrect_value 会把 from-space 原址置 GC_FORWARDED，同一目标的后续弱引用
  // 会被 gc_is_dying 误判为存活——既漏清空又漏回调（审计-11 M1）。
  uint32_t q_start = vm.weak_pending_n;
  for (WeakRef* w = vm.weak_head; w; w = w->next) {
    if (gc_is_dying(vm, (GCObject*)w, minor)) continue;  // (a) 垃圾 weakref：回调不触发（CPython gc 同口径）
    Value ref = w->referent;
    if (!v_is_ptr(ref)) continue;  // 已清/恒 None
    if (!gc_is_dying_semantic(vm, v_ptr(ref), minor)) continue;
    if (w->callback == VAL_NONE) {  // 无回调：直接清空
      w->referent = VAL_NONE;
      continue;
    }
    // 带回调：先入队后清——清了却没入队=回调丢失。
    if (!weak_pending_push(vm, w->callback, ref)) {
      w->referent = gc_resurrect_value(vm, ref);  // 搬迁式年轻代：复活必须复制
      resurrected = true;
      continue;
    }
    w->referent = VAL_NONE;
    if (v_is_ptr(w->callback)) mark_obj_gray(vm, v_ptr(w->callback));  // (b) cb 同轮标活
    w->callback = VAL_NONE;  // 单次语义（CPython 同）
    resurrected = true;
  }
  if (resurrected) {
    // 第二遍：队列里的 referent 统一复活（gc_copy_nursery 幂等：同目标多弱引用取同一副本）
    for (uint32_t i = q_start; i < vm.weak_pending_n; i++)
      vm.weak_pending[i * 2 + 1] = gc_resurrect_value(vm, vm.weak_pending[i * 2 + 1]);
    propagate_all(vm, false);  // 同 gc_prepare_finalizers：复活对象可能 OLD，须完整遍历
    if (minor && vm.gc.copy_allowed) gc_fix_weakref_referents(vm);
    gc_clear_revived_weakrefs(vm, minor);  // 排在本条之前、当时还是垃圾的弱引用：补清
  }
}
// drain 公共骨架（weak 回调 / __del__ 终结器同型）
template <typename Body>
static void gc_drain_queue(VM& vm, Value** queue, uint32_t* qn, uint32_t* qcap, Body body) {
  // 窗外先备好栈容量：栈只增不减，备好后窗内每轮 pcall 调用帧恒走快路径
  stack_ensure(vm, vm.co, vm.co->stack_top + 2);
  vm.gc.freeze++;
  uint32_t n = *qn;
  Value* q = *queue;
  *qn = 0;  // 先清零计数防重入双跑；drain 中新入队（不可能——freeze 屏蔽）转下轮
  *queue = nullptr;
  *qcap = 0;
  for (uint32_t i = 0; i < n; i++) body(vm, q, i);
  vm.alloc_fn(vm.alloc_ud, q, 0, 0);
  q = nullptr;  // R12：规范 §8 释放后置空
  vm.gc.freeze--;
}

// drain（gc_check / gc_full 入口）：cb(referent)。
void gc_drain_weak_callbacks(VM& vm) {
  if (!vm.weak_pending_n || vm.gc.freeze) return;
  gc_drain_queue(vm, &vm.weak_pending, &vm.weak_pending_n, &vm.weak_pending_cap,
                 [](VM& vm, Value* q, uint32_t i) {
    Value cb = q[i * 2], ref = q[i * 2 + 1];
    if (!v_is_ptr(cb) || v_ptr(cb)->tt >= T_COUNT) return;  // [隔离D2] 僵尸cb跳过
    // 传不钉：cb/ref 只作为实参传给 pyl_pcall（入口先压栈成根），之后不再解引用——无需 pin（freeze 窗内本就没有回收）
    Value out;
    pyl_pcall(vm, cb, &ref, 1, &out);
  });
}

// ---- v0.12 P1/P2/P4 新入口 ----
// P1-4 协程根链登记（pyl_new_coroutine 调用；释放侧 sweep_release 摘除）
void gc_track_coroutine(VM& vm, GCObject* co) {
  GC& g = vm.gc;
  if (g.co_roots_n == g.co_roots_cap) {
    uint32_t ncap = g.co_roots_cap ? g.co_roots_cap * 2 : 16;
    g.co_roots = (GCObject**)pyl_realloc_checked(vm, g.co_roots,
        (size_t)g.co_roots_cap * sizeof(GCObject*), (size_t)ncap * sizeof(GCObject*));
    g.co_roots_cap = ncap;
  }
  g.co_roots[g.co_roots_n++] = co;
}

// 【2026-11-22 结构化退役】gc_resume_touch/gc_suspend_touch 整体删除

// P4 终结 drain（gc_check/gc_full 入口，weak 回调之前：避免弱回调复活生成器后又被 close）：
// 挂起生成器执行 close（finally/GeneratorExit），实例执行 __del__；异常一律吞掉。
void gc_drain_finalizers(VM& vm) {
  if (!vm.gc.finals_n || vm.gc.freeze) return;
  gc_ensure_del_str(vm);
  gc_drain_queue(vm, &vm.gc.finals, &vm.gc.finals_n, &vm.gc.finals_cap,
                 [](VM& vm, Value* q, uint32_t i) {
    Value inst = q[i];
    if (!v_is_ptr(inst)) return;
    if (v_ptr(inst)->tt == T_COROUTINE) {
      pyl_gen_close_for_gc(vm, (Coroutine*)v_ptr(inst));
      return;
    }
    if (v_ptr(inst)->tt != T_INSTANCE) return;
    Instance* in = (Instance*)v_ptr(inst);
    if (!in->type) return;
    Value del = type_find_attr(vm, in->type, vm.gc.del_str);  // 预解析（入口已确保非空）
    if (del == VAL_UNDEF || !v_is_ptr(del)) return;
    // 传不钉：inst/del 只作为实参传给 pyl_pcall（入口先压栈成根）——无需 pin
    Value out;
    pyl_pcall(vm, del, &inst, 1, &out);
  });
}

void gc_free_payload(VM& vm, GCObject* o) {
  if (o->tt >= T_COUNT)
    gc_registry_abort_forensic(vm, o, "free_payload", o->tt, "tt out of range: corrupt object");
  GcFreeFn f = g_gc_free[o->tt];
  if (!f) gc_registry_abort_forensic(vm, o, "free_payload", o->tt, "type not registered");
  f(vm, o);
}

// ---- 内置类型注册 ----
static void gc_register_builtins() {
  gc_register_type(T_STR,       "str",       gc_trav_none, gc_free_none);  // 柔性数组；驻留摘除走 sweep 特判
  gc_register_type(T_LIST,      "list",      gc_trav_list, gc_free_list);
  gc_register_type(T_DICT,      "dict",      gc_trav_dict, gc_free_dict);
  gc_register_type(T_TUPLE,     "tuple",     gc_trav_tuple, gc_free_none);  // items 内联于对象尾部
  gc_register_type(T_INT64,     "int64",     gc_trav_none, gc_free_none);  // 标量：无子引用/无裸资源
  gc_register_type(T_RANGE,     "range",     gc_trav_none, gc_free_none);  // 标量（三元组）
  gc_register_type(T_SLICE,     "slice",     gc_trav_slice, gc_free_none);  // 三槽位为脚本值
  gc_register_type(T_PROTO,     "proto",     gc_trav_proto, gc_free_proto);
  gc_register_type(T_FUNCTION,  "function",  gc_trav_function, gc_free_none);  // upvals 数组内联于对象尾部
  gc_register_type(T_NATIVE,    "native",    gc_trav_native, gc_free_native);
  gc_register_type(T_BOUND,     "bound",     gc_trav_bound, gc_free_none);
  gc_register_type(T_WRAPPER,   "wrapper",   gc_trav_wrapper, gc_free_none);
  gc_register_type(T_UPVAL,     "upvalue",   gc_trav_upval, gc_free_none);
  gc_register_type(T_TYPE,      "type",      gc_trav_type, gc_free_none);  // mro 数组内联于对象尾部
  gc_register_type(T_INSTANCE,  "instance",  gc_trav_instance, gc_free_instance);  // slots 数组（shape 快速模式）
  gc_register_type(T_MODULE,    "module",    gc_trav_module, gc_free_none);
  gc_register_type(T_COROUTINE, "coroutine", gc_trav_coroutine, gc_free_coroutine);
  gc_register_type(T_ITER,      "iter",      gc_trav_iter, gc_free_none);
  gc_register_type(T_NATITER,   "natiter",   gc_trav_natiter, gc_free_none);
  gc_register_type(T_SUPER,     "super",     gc_trav_super, gc_free_none);
  gc_register_type(T_SET,       "set",       gc_trav_set, gc_free_none);
  gc_register_type(T_FILE,      "file",      gc_trav_file, gc_free_file);
  gc_register_type(T_REGEX,     "regex",     gc_trav_regex, gc_free_regex);
  gc_register_type(T_REMATCH,   "rematch",   gc_trav_rematch, gc_free_none);
  gc_register_type(T_DICTVIEW,  "dictview",  gc_trav_dictview, gc_free_none);
  gc_register_type(T_BIGINT,    "bigint",    gc_trav_none, gc_free_none);  // 肢柔性数组
  gc_register_type(T_BYTES,     "bytes",     gc_trav_none, gc_free_none);  // 内联柔性数组
  gc_register_type(T_BYTEARRAY, "bytearray", gc_trav_none, gc_free_bytearray);
  gc_register_type(T_ARRAY,     "array",     gc_trav_none, gc_free_array);
  gc_register_type(T_LRU,       "_lru_cache_wrapper", gc_trav_lru, gc_free_lru);
  gc_register_type(T_CHANNEL,   "channel",   gc_trav_none, gc_free_channel);  // 句柄式：实体在 native 注册表
  gc_register_type(T_THREAD,    "thread",    gc_trav_none, gc_free_thread);
  gc_register_type(T_WEAKREF,   "weakref",   gc_trav_weakref, gc_free_weakref);
  gc_register_type(T_PLUGIN,    "plugin",    gc_trav_plugin, gc_free_plugin);
  gc_register_type(T_DECIMAL,   "decimal",   gc_trav_none, gc_free_decimal);
  gc_register_type(T_DECCTX,    "decctx",    gc_trav_decctx, gc_free_none);
  gc_register_type(T_U32STR,    "u32str",    gc_trav_none, gc_free_none);
  gc_register_type(T_CSVDIALECT, "csvdialect", gc_trav_csvdialect, gc_free_none);
  gc_register_type(T_CSVREADER,  "csvreader",  gc_trav_csvreader, gc_free_csvreader);
  gc_register_type(T_CSVWRITER,  "csvwriter",  gc_trav_csvwriter, gc_free_none);   // 拼行缓冲=局部 StrBuf（SbGuard），无裸资源
  gc_register_type(T_MAPPINGPROXY, "mappingproxy", gc_trav_mappingproxy, gc_free_none);  // typing 轮 3d-2：类 __dict__ 只读视图
  gc_register_type(T_MEMVIEW, "memview", gc_trav_memview, gc_free_memview);  // 本次轮：owner 挂根 + 导出计数归还
  gc_register_type(T_FRAME, "frame", gc_trav_frame, gc_free_none);   // 调试帧对象（调试体系轮）
  gc_register_type(T_MONITOR, "monitoring", gc_trav_monitor, gc_free_monitor);  // sys.monitoring 状态
  gc_register_type(T_SHAPE, "shape", gc_trav_shape, gc_free_shape);  // 对象布局 shape（item 2）

  // ---- semispace 搬迁白名单 ----
  // v8 句柄层已允许 native/插件执行期搬迁；容器/实例/函数/字符串仍受 C++ 裸指针审计约束，
  // 暂不入列（dict_set 等内核原语已改为根槽重取，但 list/set/attr/threads/stdlib 尚有余量）。
  gc_set_movable(T_BIGINT, true);
  gc_set_movable(T_INT64, true);
  gc_set_movable(T_DICT, true);
  gc_set_movable(T_TUPLE, true);
  gc_set_movable(T_LIST, true);
  gc_set_movable(T_SET, true);
  gc_set_movable(T_INSTANCE, true);
  gc_set_movable(T_RANGE, true);
  gc_set_movable(T_SLICE, true);
  gc_set_movable(T_ITER, true);
  gc_set_movable(T_NATITER, true);
  gc_set_movable(T_SUPER, true);
  gc_set_movable(T_DICTVIEW, true);
  gc_set_movable(T_MAPPINGPROXY, true);
  gc_set_movable(T_BYTEARRAY, true);
  gc_set_movable(T_ARRAY, true);
  gc_set_movable(T_MEMVIEW, true);
  gc_set_movable(T_FUNCTION, true);
  gc_set_movable(T_BOUND, true);
  gc_set_movable(T_WRAPPER, true);

  // 新一代年轻代：全部可搬类型走 Immix（默认）。外置 payload 的死亡释放由 sweep_custom
  // 逐对象完成（List/Dict/Instance/ByteArray/Array/LRU），MemView 导出计数在 detach+keep_cb
  // 里归还；终结器复活由 gc_immix_prepare_finalizers 按块预扫。
  g_immix_types[T_INT64] = true;
  g_immix_types[T_BIGINT] = true;
  g_immix_types[T_TUPLE] = true;
  g_immix_types[T_RANGE] = true;
  g_immix_types[T_SLICE] = true;
  g_immix_types[T_FUNCTION] = true;
  g_immix_types[T_BOUND] = true;
  g_immix_types[T_WRAPPER] = true;
  g_immix_types[T_ITER] = true;
  g_immix_types[T_NATITER] = true;
  g_immix_types[T_SUPER] = true;
  g_immix_types[T_SET] = true;
  g_immix_types[T_DICTVIEW] = true;
  g_immix_types[T_MAPPINGPROXY] = true;
  g_immix_types[T_LIST] = true;
  g_immix_types[T_DICT] = true;
  g_immix_types[T_INSTANCE] = true;
  g_immix_types[T_BYTEARRAY] = true;
  g_immix_types[T_ARRAY] = true;
  g_immix_types[T_MEMVIEW] = true;
}

static void gc_ensure_registry() {
  // 进程级一次（C++11 magic static：多 universe 并发首调互斥；init 纯赋值不抛）
  static const bool done = (gc_register_builtins(), true);
  (void)done;
}

// 对外一次性初始化入口：vm_create 在首次 gc_alloc 之前调用，此后分配热路径不再逐次
// 过 magic static 守卫检查（gc_alloc_tmp/gc_alloc_old 已删去逐次调用）。
void gc_registry_init() { gc_ensure_registry(); }

}  // namespace pyl

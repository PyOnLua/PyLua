// thread_shared.cpp — 进程内共享区 + 零拷贝 memoryview 视图（_thread_shared 原生核）。
// 设计见 docs/线程共享数据结构.md：region 为进程级 malloc 内存（不在任何 VM 的 GC 堆），
// VM 内仅持 T_SHARED 句柄（非移动、无 traverse）；Queue 为 Vyukov bounded MPMC 无锁环。

#include "../pyl.h"
#include "../nat_args.h"
#include "thread_shared.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace pyl {

namespace {

// ---------------- 进程级注册表与关闭标志 ----------------
struct TsRegistry {
  std::mutex mu;
  std::unordered_map<uint64_t, ThreadSharedRegion*> by_id;
  std::unordered_map<std::string, ThreadSharedRegion*> by_name;
  uint64_t next_id = 1;
};

static TsRegistry& ts_reg() {
  // 故意泄漏到进程结束（避免静态析构顺序问题）；region 内存由 OS 回收。
  static TsRegistry* r = new TsRegistry();
  return *r;
}

static std::atomic<bool> g_shutdown{false};

static inline uint64_t align_up64(uint64_t v, uint64_t a) { return (v + (a - 1)) & ~(a - 1); }

// ---------------- region 分配 / 注册 / 释放 ----------------
static void ts_free_region(ThreadSharedRegion* r) {
  void* raw = r->raw_alloc;
  r->raw_alloc = nullptr;
  r->magic = 0;
  free(raw);
}

static ThreadSharedRegion* ts_alloc_region(VM& vm, uint32_t kind, uint32_t elem_size,
                                           uint32_t elem_count, uint32_t slot_size,
                                           uint32_t cap, uint32_t stride,
                                           uint64_t data_bytes, const char* name) {
  uint64_t data_off = align_up64((uint64_t)sizeof(ThreadSharedRegion), 64);
  if (data_bytes > 0xFFFFFFFFull || data_off + data_bytes > 0xFFFFFFFFull)
    pyl_error(vm, EXC_VALUE, "shared region too large (max 4 GiB)");
  uint64_t total = data_off + data_bytes;
  size_t raw_size = (size_t)total + 64;
  if (raw_size < (size_t)total) pyl_throw_oom(vm, raw_size);
  void* raw = malloc(raw_size);
  if (!raw) pyl_throw_oom(vm, raw_size);
  uintptr_t base = ((uintptr_t)raw + 63u) & ~(uintptr_t)63u;
  ThreadSharedRegion* r = (ThreadSharedRegion*)base;
  memset(r, 0, (size_t)total);
  r->raw_alloc = raw;
  r->magic = TS_REGION_MAGIC;
  r->kind = kind;
  r->elem_size = elem_size;
  r->elem_count = elem_count;
  r->slot_size = slot_size;
  r->cap = cap;
  r->stride = stride;
  r->data_off = data_off;
  r->data_bytes = data_bytes;
  r->tc = 'B';
  if (name && name[0]) {
    size_t nl = strlen(name);
    if (nl > 95) nl = 95;
    memcpy(r->name, name, nl);
    r->name[nl] = 0;
  }
  if (kind == SHARED_KIND_QUEUE) {
    // Vyukov 环初始 seq：槽 i 为 position i 的 FREE 态（3*i；见 ts_q_* 状态编码）
    uint8_t* ctrl = (uint8_t*)r + data_off;
    for (uint32_t i = 0; i < cap; i++) {
      uint8_t* slot = ctrl + TS_QUEUE_CTRL_BYTES + (uint64_t)i * stride;
      *(uint64_t*)slot = 3ull * (uint64_t)i;
    }
  }
  return r;
}

static void ts_register_region(VM& vm, ThreadSharedRegion* r, bool has_name) {
  TsRegistry& reg = ts_reg();
  bool dup = false;
  {
    std::lock_guard<std::mutex> lk(reg.mu);
    if (has_name && reg.by_name.find(r->name) != reg.by_name.end()) {
      dup = true;
    } else {
      r->id = reg.next_id++;
      r->refs = has_name ? 2u : 1u;  // 句柄 1 + 名字引用 1
      reg.by_id[r->id] = r;
      if (has_name) reg.by_name[r->name] = r;
    }
  }
  if (dup) {
    ts_free_region(r);
    pyl_error(vm, EXC_VALUE, "shared region name already exists");
  }
}

static void ts_handle_clear(SharedObj* s) {
  s->region = nullptr;
  s->data = nullptr;
  s->off = 0;
  s->len = 0;
  s->kind = 0;
  s->tc = 'B';
  s->flags = 0;
  s->pad = 0;
}

static void ts_handle_fill(SharedObj* s, ThreadSharedRegion* r) {
  s->region = r;
  s->data = (uint8_t*)r + r->data_off;
  s->off = r->data_off;
  s->kind = r->kind;
  s->tc = r->tc;
  s->len = r->kind == SHARED_KIND_QUEUE ? r->cap : r->elem_count;
}

// ---------------- 参数辅助 ----------------
#define TSARG(i) (vm.co->stack[args_base + (i)])

static Value ts_get_kw(VM& vm, Dict* kw, const char* key) {
  if (!kw || kw->elive == 0) return VAL_UNDEF;
  Value out = VAL_UNDEF;
  if (dict_get_str(vm, kw, pyl_str_c(vm, key), &out)) return out;
  return VAL_UNDEF;
}

static void ts_apply_kw(VM& vm, Value* slot, Dict* kw, const char* key, const char* who) {
  Value kv = ts_get_kw(vm, kw, key);
  if (kv != VAL_UNDEF) {
    if (*slot != VAL_UNDEF)
      pyl_error(vm, EXC_TYPE, "%s() got multiple values for argument '%s'", who, key);
    *slot = kv;
  }
}

static bool ts_name_arg(VM& vm, Value v, char out[96], const char* who) {
  out[0] = 0;
  if (v == VAL_UNDEF || v == VAL_NONE) return false;
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "%s name must be str or None, not %s", who, pyl_type_name(vm, v));
  Str* s = (Str*)v_ptr(v);
  if (s->len > 95)
    pyl_error(vm, EXC_VALUE, "shared region name too long (max 95 bytes)");
  if (s->len) memcpy(out, s->data, s->len);
  out[s->len] = 0;
  return s->len > 0;
}

static Str* ts_need_str(VM& vm, Value v, const char* who) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "%s expects str, not %s", who, pyl_type_name(vm, v));
  return (Str*)v_ptr(v);
}

static void ts_bytes_arg(VM& vm, Value v, const uint8_t** p, uint32_t* n, const char* who) {
  if (!(v_is_ptr(v) && (v_ptr(v)->tt == T_BYTES || v_ptr(v)->tt == T_BYTEARRAY ||
                        v_ptr(v)->tt == T_MEMVIEW)))
    pyl_error(vm, EXC_TYPE, "%s expects bytes, bytearray or memoryview, not '%s'", who,
              pyl_type_name(vm, v));
  if (!pyl_buffer_view(vm, v, p, n))
    pyl_error(vm, EXC_TYPE, "%s expects a bytes-like object", who);
}

static bool ts_tc_ok(char c) {
  switch (c) {
    case 'b': case 'B': case 'h': case 'H': case 'i': case 'I':
    case 'l': case 'L': case 'q': case 'Q': case 'f': case 'd':
      return true;
    default:
      return false;
  }
}

// ---------------- Queue 无锁算法（Vyukov bounded MPMC） ----------------
// 槽 seq 编码（值 ×3，使 cap=1 时 READY/HELD 仍严格小于下一轮 FREE）：
//   FREE(position p)  = 3p      生产者可占用
//   READY(position p) = 3p+1    已 commit/abort，消费者可认领；acquire 后保持此值直到 release
//   HELD 与 READY 同值（3p+1 < 3(p+cap) 恒成立，cap>=1），release 置下一轮 FREE = 3(p+cap)
static inline uint64_t ts_seq_free(uint64_t pos) { return 3ull * pos; }
static inline uint64_t ts_seq_ready(uint64_t pos) { return 3ull * pos + 1ull; }
static inline uint8_t* ts_q_enq_ptr(SharedObj* s) { return s->data + TS_QUEUE_ENQ_OFF; }
static inline uint8_t* ts_q_deq_ptr(SharedObj* s) { return s->data + TS_QUEUE_DEQ_OFF; }
static inline uint8_t* ts_q_slot(SharedObj* s, ThreadSharedRegion* r, uint64_t pos) {
  uint64_t idx = pos & (uint64_t)(r->cap - 1);
  return s->data + TS_QUEUE_CTRL_BYTES + idx * r->stride;
}
static inline uint8_t* ts_q_slot_data(uint8_t* slot) { return slot + TS_QUEUE_SLOT_HDR; }

// 0=reserved（pos 已推进 enq）；1=full
static int ts_q_reserve_try(SharedObj* s, ThreadSharedRegion* r, uint64_t* out_pos) {
  std::atomic_ref<uint64_t> enq(*reinterpret_cast<uint64_t*>(ts_q_enq_ptr(s)));
  uint64_t pos = enq.load(std::memory_order_relaxed);
  for (;;) {
    uint8_t* slot = ts_q_slot(s, r, pos);
    std::atomic_ref<uint64_t> seq(*reinterpret_cast<uint64_t*>(slot));
    uint64_t sv = seq.load(std::memory_order_acquire);
    if (sv == ts_seq_free(pos)) {
      if (enq.compare_exchange_weak(pos, pos + 1, std::memory_order_acq_rel,
                                   std::memory_order_relaxed)) {
        *out_pos = pos;
        return 0;
      }
    } else if (sv < ts_seq_free(pos)) {
      return 1;
    } else {
      pos = enq.load(std::memory_order_relaxed);
    }
  }
}

// 0=claimed（msg 长度写 out_len；tombstone 已自动跳过）；1=empty
static int ts_q_acquire_try(SharedObj* s, ThreadSharedRegion* r, uint64_t* out_pos,
                           uint32_t* out_len) {
  std::atomic_ref<uint64_t> deq(*reinterpret_cast<uint64_t*>(ts_q_deq_ptr(s)));
  uint64_t pos = deq.load(std::memory_order_relaxed);
  for (;;) {
    uint8_t* slot = ts_q_slot(s, r, pos);
    std::atomic_ref<uint64_t> seq(*reinterpret_cast<uint64_t*>(slot));
    uint64_t sv = seq.load(std::memory_order_acquire);
    if (sv == ts_seq_ready(pos)) {
      if (deq.compare_exchange_weak(pos, pos + 1, std::memory_order_acq_rel,
                                   std::memory_order_relaxed)) {
        uint32_t fl = *reinterpret_cast<uint32_t*>(slot + 12);
        if (fl & TS_SLOT_FLAG_ABORTED) {
          seq.store(ts_seq_free(pos + r->cap), std::memory_order_release);
          pos = pos + 1;
          continue;
        }
        uint32_t len = *reinterpret_cast<uint32_t*>(slot + 8);
        if (len > r->slot_size) len = r->slot_size;
        *out_pos = pos;
        *out_len = len;
        return 0;
      }
    } else if (sv < ts_seq_ready(pos)) {
      return 1;
    } else {
      pos = deq.load(std::memory_order_relaxed);
    }
  }
}

static bool ts_q_commit_pos(SharedObj* s, ThreadSharedRegion* r, uint64_t pos, uint32_t len,
                            bool aborted) {
  if (!aborted && len > r->slot_size) return false;
  uint8_t* slot = ts_q_slot(s, r, pos);
  std::atomic_ref<uint64_t> seq(*reinterpret_cast<uint64_t*>(slot));
  if (seq.load(std::memory_order_acquire) != ts_seq_free(pos)) return false;  // 非 reserved 状态
  uint64_t enq = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(ts_q_enq_ptr(s)))
                     .load(std::memory_order_acquire);
  if (enq <= pos) return false;
  *reinterpret_cast<uint32_t*>(slot + 8) = aborted ? 0u : len;
  *reinterpret_cast<uint32_t*>(slot + 12) = aborted ? TS_SLOT_FLAG_ABORTED : 0u;
  seq.store(ts_seq_ready(pos), std::memory_order_release);
  return true;
}

static bool ts_q_release_pos(SharedObj* s, ThreadSharedRegion* r, uint64_t pos) {
  uint8_t* slot = ts_q_slot(s, r, pos);
  std::atomic_ref<uint64_t> seq(*reinterpret_cast<uint64_t*>(slot));
  if (seq.load(std::memory_order_acquire) != ts_seq_ready(pos)) return false;
  uint64_t dq = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(ts_q_deq_ptr(s)))
                    .load(std::memory_order_acquire);
  if (dq <= pos) return false;  // 尚未被 acquire 认领
  seq.store(ts_seq_free(pos + r->cap), std::memory_order_release);
  return true;
}

struct TsSlotGuard {
  SharedObj* s = nullptr;
  ThreadSharedRegion* r = nullptr;
  uint64_t pos = 0;
  int mode = 0;  // 1=reserved(tx), 2=acquired(rx)
  TsSlotGuard() = default;
  TsSlotGuard(SharedObj* ss, ThreadSharedRegion* rr, uint64_t p, int m)
      : s(ss), r(rr), pos(p), mode(m) {}
  ~TsSlotGuard() {
    if (mode == 1) ts_q_commit_pos(s, r, pos, 0, true);
    else if (mode == 2) ts_q_release_pos(s, r, pos);
  }
  void disarm() { mode = 0; }
};

// ---------------- 超时 / 等待 ----------------
struct TsTimeout {
  bool infinite = true;
  std::chrono::steady_clock::time_point deadline{};
};

static TsTimeout ts_parse_timeout(VM& vm, Value v) {
  if (v == VAL_UNDEF || v == VAL_NONE) return TsTimeout{};
  double d;
  if (!v_as_double_chk(vm, v, &d))
    pyl_error(vm, EXC_TYPE, "timeout must be a number or None, not %s", pyl_type_name(vm, v));
  if (d != d) pyl_error(vm, EXC_VALUE, "timeout must not be NaN");
  if (d < 0) pyl_error(vm, EXC_VALUE, "timeout must be non-negative");
  if (d > 1e8) d = 1e8;
  int64_t us = (int64_t)(d * 1e6);
  return TsTimeout{false, std::chrono::steady_clock::now() + std::chrono::microseconds(us)};
}

static void ts_wait_step(VM& vm, const TsTimeout& to, uint64_t& spins) {
  if (g_shutdown.load(std::memory_order_acquire))
    pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
  if (!to.infinite && std::chrono::steady_clock::now() >= to.deadline)
    pyl_error(vm, EXC_TIMEOUT, "thread_shared queue timeout");
  spins++;
  if (spins < 64) {
    std::this_thread::yield();
  } else {
    if ((spins & 255) == 0) pyl_gc_poll(vm);
    uint64_t us = spins > 4096 ? 1000 : (spins > 1024 ? 250 : 50);
    std::this_thread::sleep_for(std::chrono::microseconds(us));
  }
}

// ---------------- 句柄解析 ----------------
static SharedObj* ts_self_obj_impl(VM& vm, uint32_t args_base, const char* who,
                                   uint32_t want_kind) {
  Value sv = vm.co->stack[args_base];
  if (!(v_is_ptr(sv) && v_ptr(sv)->tt == T_SHARED))
    pyl_error(vm, EXC_TYPE, "%s requires a thread_shared Block", who);
  SharedObj* s = (SharedObj*)v_ptr(sv);
  if (want_kind != 0xFFFFFFFFu && s->kind != want_kind) {
    const char* actual = s->kind == SHARED_KIND_BUFFER ? "Buffer"
                       : s->kind == SHARED_KIND_ARRAY ? "Array" : "Queue";
    const char* need = want_kind == SHARED_KIND_BUFFER ? "Buffer"
                     : want_kind == SHARED_KIND_ARRAY ? "Array" : "Queue";
    pyl_error(vm, EXC_TYPE, "%s requires a %s block, not %s", who, need, actual);
  }
  return s;
}
#define ts_self_obj(vm_, who_, kind_) ts_self_obj_impl((vm_), args_base, (who_), (kind_))

static inline ThreadSharedRegion* ts_region_of(SharedObj* s) {
  return (ThreadSharedRegion*)s->region;
}

// ---------------- 原生工厂 ----------------
static Value n_ts_create_buffer(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (nargs < 1)
    pyl_error(vm, EXC_TYPE, "create_buffer() missing required argument 'size'");
  if (nargs > 2)
    pyl_error(vm, EXC_TYPE, "create_buffer() takes at most 2 arguments (%d given)", nargs);
  Value szv = TSARG(0);
  Value nv = nargs >= 2 ? TSARG(1) : VAL_UNDEF;
  ts_apply_kw(vm, &nv, kw, "name", "create_buffer");
  int64_t sz = 0;
  if (!v_as_int64(vm, szv, &sz))
    pyl_error(vm, EXC_TYPE, "buffer size must be an integer");
  if (sz < 0 || (uint64_t)sz > 0xFFFFFFFFull)
    pyl_error(vm, EXC_VALUE, "invalid buffer size");
  char nm[96];
  bool has_name = ts_name_arg(vm, nv, nm, "create_buffer");
  SharedObj* s = (SharedObj*)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
  ts_handle_clear(s);
  ThreadSharedRegion* r = ts_alloc_region(vm, SHARED_KIND_BUFFER, 1, (uint32_t)sz, 0, 0, 0,
                                          (uint64_t)sz, has_name ? nm : nullptr);
  r->tc = 'B';
  ts_register_region(vm, r, has_name);
  ts_handle_fill(s, r);
  return v_ptrv(s);
}

static Value n_ts_create_array(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (nargs < 2)
    pyl_error(vm, EXC_TYPE, "create_array() missing required arguments");
  if (nargs > 3)
    pyl_error(vm, EXC_TYPE, "create_array() takes at most 3 arguments (%d given)", nargs);
  Str* tcs = ts_need_str(vm, TSARG(0), "create_array");
  if (tcs->len != 1 || !ts_tc_ok(tcs->data[0]))
    pyl_error(vm, EXC_VALUE, "bad typecode (must be b, B, h, H, i, I, l, L, q, Q, f or d)");
  char tc = tcs->data[0];
  int64_t count = 0;
  if (!v_as_int64(vm, TSARG(1), &count))
    pyl_error(vm, EXC_TYPE, "array count must be an integer");
  if (count < 0 || (uint64_t)count > 0xFFFFFFFFull)
    pyl_error(vm, EXC_VALUE, "invalid array count");
  Value nv = nargs >= 3 ? TSARG(2) : VAL_UNDEF;
  ts_apply_kw(vm, &nv, kw, "name", "create_array");
  char nm[96];
  bool has_name = ts_name_arg(vm, nv, nm, "create_array");
  uint32_t isz = mv_itemsize_of((uint8_t)tc);
  uint64_t data_bytes = (uint64_t)count * (uint64_t)isz;
  SharedObj* s = (SharedObj*)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
  ts_handle_clear(s);
  ThreadSharedRegion* r = ts_alloc_region(vm, SHARED_KIND_ARRAY, isz, (uint32_t)count, 0, 0, 0,
                                          data_bytes, has_name ? nm : nullptr);
  r->tc = (uint8_t)tc;
  ts_register_region(vm, r, has_name);
  ts_handle_fill(s, r);
  return v_ptrv(s);
}

static Value n_ts_create_queue(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (nargs < 2)
    pyl_error(vm, EXC_TYPE, "create_queue() missing required arguments");
  if (nargs > 3)
    pyl_error(vm, EXC_TYPE, "create_queue() takes at most 3 arguments (%d given)", nargs);
  int64_t req_cap = 0, slot_size = 0;
  if (!v_as_int64(vm, TSARG(0), &req_cap))
    pyl_error(vm, EXC_TYPE, "queue capacity must be an integer");
  if (!v_as_int64(vm, TSARG(1), &slot_size))
    pyl_error(vm, EXC_TYPE, "queue slot_size must be an integer");
  if (req_cap < 1 || req_cap > (1 << 20))
    pyl_error(vm, EXC_VALUE, "queue capacity must be in [1, 2^20]");
  uint32_t cap = 1;
  while ((int64_t)cap < req_cap) cap <<= 1;
  if (slot_size < 8 || slot_size > 0x3FFFFFFFll)
    pyl_error(vm, EXC_VALUE, "queue slot_size must be >= 8");
  uint32_t slot_sz = (uint32_t)slot_size;
  uint64_t stride64 = align_up64((uint64_t)TS_QUEUE_SLOT_HDR + slot_sz, 64);
  if (stride64 > 0xFFFFFFFFull) pyl_error(vm, EXC_VALUE, "queue slot_size too large");
  uint32_t stride = (uint32_t)stride64;
  uint64_t data_bytes = (uint64_t)TS_QUEUE_CTRL_BYTES + (uint64_t)cap * stride64;
  Value nv = nargs >= 3 ? TSARG(2) : VAL_UNDEF;
  ts_apply_kw(vm, &nv, kw, "name", "create_queue");
  char nm[96];
  bool has_name = ts_name_arg(vm, nv, nm, "create_queue");
  SharedObj* s = (SharedObj*)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
  ts_handle_clear(s);
  ThreadSharedRegion* r = ts_alloc_region(vm, SHARED_KIND_QUEUE, 1, 0, slot_sz, cap, stride,
                                          data_bytes, has_name ? nm : nullptr);
  r->tc = 'B';
  ts_register_region(vm, r, has_name);
  ts_handle_fill(s, r);
  return v_ptrv(s);
}

static Value n_ts_open(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "open() takes exactly 1 argument");
  Str* ns = ts_need_str(vm, TSARG(0), "open");
  if (ns->len > 95) pyl_error(vm, EXC_VALUE, "shared region name too long (max 95 bytes)");
  SharedObj* s = (SharedObj*)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
  ts_handle_clear(s);
  ThreadSharedRegion* r = nullptr;
  {
    TsRegistry& reg = ts_reg();
    std::lock_guard<std::mutex> lk(reg.mu);
    auto it = reg.by_name.find(std::string(ns->data, ns->len));
    if (it != reg.by_name.end()) {
      r = it->second;
      if (r && r->magic == TS_REGION_MAGIC) r->refs++;
      else r = nullptr;
    }
  }
  if (!r) pyl_error(vm, EXC_VALUE, "unknown shared region name");
  ts_handle_fill(s, r);
  return v_ptrv(s);
}

static Value n_ts_attach(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "attach() takes exactly 1 argument");
  int64_t id = 0;
  if (!v_as_int64(vm, TSARG(0), &id))
    pyl_error(vm, EXC_TYPE, "attach() id must be an integer");
  if (id <= 0) pyl_error(vm, EXC_VALUE, "unknown shared region id");
  SharedObj* s = (SharedObj*)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
  ts_handle_clear(s);
  ThreadSharedRegion* r = nullptr;
  {
    TsRegistry& reg = ts_reg();
    std::lock_guard<std::mutex> lk(reg.mu);
    auto it = reg.by_id.find((uint64_t)id);
    if (it != reg.by_id.end()) {
      r = it->second;
      if (r && r->magic == TS_REGION_MAGIC) r->refs++;
      else r = nullptr;
    }
  }
  if (!r) pyl_error(vm, EXC_VALUE, "unknown shared region id");
  ts_handle_fill(s, r);
  return v_ptrv(s);
}

static Value n_ts_region_id(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "region_id() takes exactly 1 argument");
  Value bv = TSARG(0);
  if (!(v_is_ptr(bv) && v_ptr(bv)->tt == T_SHARED))
    pyl_error(vm, EXC_TYPE, "region_id() expects a Block");
  SharedObj* s = (SharedObj*)v_ptr(bv);
  ThreadSharedRegion* r = ts_region_of(s);
  if (!r) pyl_error(vm, EXC_VALUE, "invalid shared region handle");
  return pyl_int(vm, (int64_t)r->id);
}

static Value n_ts_unlink(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 1) pyl_error(vm, EXC_TYPE, "unlink() takes exactly 1 argument");
  Str* ns = ts_need_str(vm, TSARG(0), "unlink");
  if (ns->len > 95) pyl_error(vm, EXC_VALUE, "shared region name too long (max 95 bytes)");
  ThreadSharedRegion* freed = nullptr;
  {
    TsRegistry& reg = ts_reg();
    std::lock_guard<std::mutex> lk(reg.mu);
    auto it = reg.by_name.find(std::string(ns->data, ns->len));
    if (it == reg.by_name.end())
      pyl_error(vm, EXC_VALUE, "unknown shared region name");
    ThreadSharedRegion* r = it->second;
    reg.by_name.erase(it);
    if (r) {
      if (r->magic == TS_REGION_MAGIC && r->refs > 0) {
        r->refs--;
        if (r->refs == 0) {
          reg.by_id.erase(r->id);
          r->magic = 0;
          freed = r;
        }
      }
    }
  }
  if (freed) ts_free_region(freed);
  return VAL_NONE;
}

// ---------------- Buffer/Array/Queue 方法 ----------------
static Value m_ts_view(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  const char* who = "view";
  if (nargs > 4) pyl_error(vm, EXC_TYPE, "view() takes at most 3 arguments (%d given)", nargs - 1);
  Value ov = VAL_UNDEF, lv = VAL_UNDEF, rv = VAL_UNDEF;
  if (nargs >= 2) ov = ARG(1);
  if (nargs >= 3) lv = ARG(2);
  if (nargs >= 4) rv = ARG(3);
  ts_apply_kw(vm, &ov, kw, "offset", who);
  ts_apply_kw(vm, &lv, kw, "length", who);
  ts_apply_kw(vm, &rv, kw, "readonly", who);
  SharedObj* s = ts_self_obj(vm, who, 0xFFFFFFFFu);
  if (s->kind == SHARED_KIND_QUEUE)
    pyl_error(vm, EXC_TYPE, "view() is not supported on a Queue block");
  int64_t off = 0;
  if (ov != VAL_UNDEF && ov != VAL_NONE) {
    if (!v_as_int64(vm, ov, &off))
      pyl_error(vm, EXC_TYPE, "view offset must be an integer");
  }
  if (off < 0 || (uint64_t)off > s->len)
    pyl_error(vm, EXC_VALUE, "view offset out of range");
  int64_t len = (int64_t)s->len - off;
  if (lv != VAL_UNDEF && lv != VAL_NONE) {
    if (!v_as_int64(vm, lv, &len))
      pyl_error(vm, EXC_TYPE, "view length must be an integer");
    if (len < 0 || (uint64_t)len > (uint64_t)s->len - (uint64_t)off)
      pyl_error(vm, EXC_VALUE, "view length out of range");
  }
  bool ro = false;
  if (rv != VAL_UNDEF) ro = pyl_truthy(vm, rv);
  return pyl_new_shared_view(vm, MSELF, (uint32_t)off, (uint32_t)len, 1, ro ? 1 : 0);
}

static Value m_ts_read(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(2, "read");
  if (nargs > 3) pyl_error(vm, EXC_TYPE, "read() takes 2 arguments (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "read", SHARED_KIND_BUFFER);
  int64_t off = 0, len = 0;
  if (!v_as_int64(vm, ARG(1), &off) || !v_as_int64(vm, ARG(2), &len))
    pyl_error(vm, EXC_TYPE, "read offset/length must be integers");
  if (off < 0 || len < 0 || (uint64_t)off > s->len ||
      (uint64_t)len > (uint64_t)s->len - (uint64_t)off)
    pyl_error(vm, EXC_VALUE, "read range out of bounds");
  return v_ptrv(pyl_new_bytes(vm, s->data + off, (uint32_t)len));
}

static Value m_ts_write(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(2, "write");
  if (nargs > 3) pyl_error(vm, EXC_TYPE, "write() takes 2 arguments (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "write", SHARED_KIND_BUFFER);
  int64_t off = 0;
  if (!v_as_int64(vm, ARG(1), &off))
    pyl_error(vm, EXC_TYPE, "write offset must be an integer");
  const uint8_t* p = nullptr;
  uint32_t n = 0;
  ts_bytes_arg(vm, ARG(2), &p, &n, "write");
  if (off < 0 || (uint64_t)off > s->len || (uint64_t)n > (uint64_t)s->len - (uint64_t)off)
    pyl_error(vm, EXC_VALUE, "write range out of bounds");
  if (n) memmove(s->data + off, p, n);
  return VAL_NONE;
}

static Value m_ts_fill(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "fill");
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "fill() takes 1 argument (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "fill", SHARED_KIND_BUFFER);
  int64_t val = 0;
  if (!v_as_int64(vm, ARG(1), &val))
    pyl_error(vm, EXC_TYPE, "fill value must be an integer");
  if (val < 0 || val > 255) pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
  if (s->len) memset(s->data, (int)val, s->len);
  return VAL_NONE;
}

static uint8_t* ts_buf_ptr(VM& vm, SharedObj* s, Value offv, uint32_t width, uint32_t align,
                           const char* who) {
  int64_t off = 0;
  if (!v_as_int64(vm, offv, &off))
    pyl_error(vm, EXC_TYPE, "%s offset must be an integer, not %s", who, pyl_type_name(vm, offv));
  if (off < 0 || (uint64_t)off + width > s->len)
    pyl_error(vm, EXC_VALUE, "%s offset out of range", who);
  if (align > 1 && ((uint64_t)off & (uint64_t)(align - 1)) != 0)
    pyl_error(vm, EXC_VALUE, "%s offset must be %u-byte aligned", who, align);
  return s->data + off;
}

static Value m_ts_load_i64(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "load_i64");
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "load_i64() takes 1 argument (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "load_i64", SHARED_KIND_BUFFER);
  uint8_t* p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "load_i64");
  int64_t v = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(p))
                  .load(std::memory_order_seq_cst);
  return pyl_int(vm, v);
}

static Value m_ts_load_i32(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "load_i32");
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "load_i32() takes 1 argument (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "load_i32", SHARED_KIND_BUFFER);
  uint8_t* p = ts_buf_ptr(vm, s, ARG(1), 4, 4, "load_i32");
  int32_t v = std::atomic_ref<int32_t>(*reinterpret_cast<int32_t*>(p))
                  .load(std::memory_order_seq_cst);
  return pyl_int(vm, (int64_t)v);
}

static Value m_ts_load_f64(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "load_f64");
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "load_f64() takes 1 argument (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "load_f64", SHARED_KIND_BUFFER);
  uint8_t* p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "load_f64");
  uint64_t bits = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(p))
                      .load(std::memory_order_seq_cst);
  double d;
  memcpy(&d, &bits, 8);
  return pyl_float(vm, d);
}

static Value m_ts_store_i64(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(2, "store_i64");
  if (nargs > 3) pyl_error(vm, EXC_TYPE, "store_i64() takes 2 arguments (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "store_i64", SHARED_KIND_BUFFER);
  uint8_t* p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "store_i64");
  int64_t v = 0;
  if (!v_as_int64(vm, ARG(2), &v))
    pyl_error(vm, EXC_TYPE, "store_i64 value must be an integer");
  std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(p)).store(v, std::memory_order_seq_cst);
  return VAL_NONE;
}

static Value m_ts_store_i32(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(2, "store_i32");
  if (nargs > 3) pyl_error(vm, EXC_TYPE, "store_i32() takes 2 arguments (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "store_i32", SHARED_KIND_BUFFER);
  uint8_t* p = ts_buf_ptr(vm, s, ARG(1), 4, 4, "store_i32");
  int64_t v = 0;
  if (!v_as_int64(vm, ARG(2), &v))
    pyl_error(vm, EXC_TYPE, "store_i32 value must be an integer");
  if (v < INT32_MIN || v > INT32_MAX)
    pyl_error(vm, EXC_VALUE, "store_i32 value out of range");
  std::atomic_ref<int32_t>(*reinterpret_cast<int32_t*>(p))
      .store((int32_t)v, std::memory_order_seq_cst);
  return VAL_NONE;
}

static Value m_ts_store_f64(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(2, "store_f64");
  if (nargs > 3) pyl_error(vm, EXC_TYPE, "store_f64() takes 2 arguments (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "store_f64", SHARED_KIND_BUFFER);
  uint8_t* p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "store_f64");
  double d = 0;
  if (!v_as_double_chk(vm, ARG(2), &d))
    pyl_error(vm, EXC_TYPE, "store_f64 value must be a real number");
  uint64_t bits;
  memcpy(&bits, &d, 8);
  std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(p))
      .store(bits, std::memory_order_seq_cst);
  return VAL_NONE;
}

static Value m_ts_add_i64(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(2, "add_i64");
  if (nargs > 3) pyl_error(vm, EXC_TYPE, "add_i64() takes 2 arguments (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "add_i64", SHARED_KIND_BUFFER);
  uint8_t* p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "add_i64");
  int64_t delta = 0;
  if (!v_as_int64(vm, ARG(2), &delta))
    pyl_error(vm, EXC_TYPE, "add_i64 delta must be an integer");
  int64_t old = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(p))
                    .fetch_add(delta, std::memory_order_seq_cst);
  return pyl_int(vm, old);
}

static Value m_ts_cas_i64(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(3, "cas_i64");
  if (nargs > 4) pyl_error(vm, EXC_TYPE, "cas_i64() takes 3 arguments (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "cas_i64", SHARED_KIND_BUFFER);
  uint8_t* p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "cas_i64");
  int64_t oldv = 0, newv = 0;
  if (!v_as_int64(vm, ARG(2), &oldv) || !v_as_int64(vm, ARG(3), &newv))
    pyl_error(vm, EXC_TYPE, "cas_i64 values must be integers");
  int64_t expected = oldv;
  bool ok = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(p))
                .compare_exchange_strong(expected, newv, std::memory_order_seq_cst);
  return ok ? VAL_TRUE : VAL_FALSE;
}

static Value m_ts_exchange_i64(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(2, "exchange_i64");
  if (nargs > 3) pyl_error(vm, EXC_TYPE, "exchange_i64() takes 2 arguments (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "exchange_i64", SHARED_KIND_BUFFER);
  uint8_t* p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "exchange_i64");
  int64_t val = 0;
  if (!v_as_int64(vm, ARG(2), &val))
    pyl_error(vm, EXC_TYPE, "exchange_i64 value must be an integer");
  int64_t old = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(p))
                    .exchange(val, std::memory_order_seq_cst);
  return pyl_int(vm, old);
}

// ---------------- Array 方法 ----------------
static int64_t ts_arr_index(VM& vm, SharedObj* s, Value v, const char* who) {
  int64_t idx = 0;
  if (!v_as_int64(vm, v, &idx))
    pyl_error(vm, EXC_TYPE, "%s index must be an integer, not %s", who, pyl_type_name(vm, v));
  if (idx < 0) idx += s->len;
  if (idx < 0 || idx >= (int64_t)s->len)
    pyl_error(vm, EXC_INDEX, "%s index out of range", who);
  return idx;
}

static Value m_ts_arr_load(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "load");
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "load() takes 1 argument (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "load", SHARED_KIND_ARRAY);
  int64_t idx = ts_arr_index(vm, s, ARG(1), "load");
  uint8_t* p = s->data + (size_t)idx * mv_itemsize_of(s->tc);
  switch (s->tc) {
    case 'b': return pyl_int(vm, (int64_t)std::atomic_ref<int8_t>(*reinterpret_cast<int8_t*>(p))
                                           .load(std::memory_order_seq_cst));
    case 'B': return pyl_int(vm, (int64_t)std::atomic_ref<uint8_t>(*reinterpret_cast<uint8_t*>(p))
                                           .load(std::memory_order_seq_cst));
    case 'h': return pyl_int(vm, (int64_t)std::atomic_ref<int16_t>(*reinterpret_cast<int16_t*>(p))
                                           .load(std::memory_order_seq_cst));
    case 'H': return pyl_int(vm, (int64_t)std::atomic_ref<uint16_t>(*reinterpret_cast<uint16_t*>(p))
                                           .load(std::memory_order_seq_cst));
    case 'i': case 'l':
      return pyl_int(vm, (int64_t)std::atomic_ref<int32_t>(*reinterpret_cast<int32_t*>(p))
                                 .load(std::memory_order_seq_cst));
    case 'I': case 'L':
      return pyl_int(vm, (int64_t)std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(p))
                                 .load(std::memory_order_seq_cst));
    case 'q':
      return pyl_int(vm, std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(p))
                             .load(std::memory_order_seq_cst));
    case 'Q': {
      uint64_t u = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(p))
                       .load(std::memory_order_seq_cst);
      return u <= (uint64_t)INT64_MAX ? pyl_int(vm, (int64_t)u) : v_ptrv(bi_from_u64(vm, u));
    }
    case 'f': {
      uint32_t bits = std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(p))
                          .load(std::memory_order_seq_cst);
      float f;
      memcpy(&f, &bits, 4);
      return pyl_float(vm, (double)f);
    }
    case 'd': {
      uint64_t bits = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(p))
                          .load(std::memory_order_seq_cst);
      double d;
      memcpy(&d, &bits, 8);
      return pyl_float(vm, d);
    }
    default:
      pyl_error(vm, EXC_NOT_IMPL, "unsupported array typecode");
  }
}

static Value m_ts_arr_store(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(2, "store");
  if (nargs > 3) pyl_error(vm, EXC_TYPE, "store() takes 2 arguments (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "store", SHARED_KIND_ARRAY);
  int64_t idx = ts_arr_index(vm, s, ARG(1), "store");
  uint8_t isz = mv_itemsize_of(s->tc);
  uint8_t* p = s->data + (size_t)idx * isz;
  alignas(8) uint8_t tmp[8] = {0};
  mv_pack_one(vm, tmp, s->tc, isz, ARG(2));
  switch (s->tc) {
    case 'b': {
      int8_t x; memcpy(&x, tmp, 1);
      std::atomic_ref<int8_t>(*reinterpret_cast<int8_t*>(p)).store(x, std::memory_order_seq_cst);
      break;
    }
    case 'B': {
      uint8_t x; memcpy(&x, tmp, 1);
      std::atomic_ref<uint8_t>(*reinterpret_cast<uint8_t*>(p)).store(x, std::memory_order_seq_cst);
      break;
    }
    case 'h': {
      int16_t x; memcpy(&x, tmp, 2);
      std::atomic_ref<int16_t>(*reinterpret_cast<int16_t*>(p)).store(x, std::memory_order_seq_cst);
      break;
    }
    case 'H': {
      uint16_t x; memcpy(&x, tmp, 2);
      std::atomic_ref<uint16_t>(*reinterpret_cast<uint16_t*>(p)).store(x, std::memory_order_seq_cst);
      break;
    }
    case 'i': case 'l': {
      int32_t x; memcpy(&x, tmp, 4);
      std::atomic_ref<int32_t>(*reinterpret_cast<int32_t*>(p)).store(x, std::memory_order_seq_cst);
      break;
    }
    case 'I': case 'L': {
      uint32_t x; memcpy(&x, tmp, 4);
      std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(p)).store(x, std::memory_order_seq_cst);
      break;
    }
    case 'q': {
      int64_t x; memcpy(&x, tmp, 8);
      std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(p)).store(x, std::memory_order_seq_cst);
      break;
    }
    case 'Q': {
      uint64_t x; memcpy(&x, tmp, 8);
      std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(p)).store(x, std::memory_order_seq_cst);
      break;
    }
    case 'f': {
      uint32_t x; memcpy(&x, tmp, 4);
      std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(p)).store(x, std::memory_order_seq_cst);
      break;
    }
    case 'd': {
      uint64_t x; memcpy(&x, tmp, 8);
      std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(p)).store(x, std::memory_order_seq_cst);
      break;
    }
    default:
      pyl_error(vm, EXC_NOT_IMPL, "unsupported array typecode");
  }
  return VAL_NONE;
}

#define TS_ADD_CASE(TC, CTYPE, LO, HI, OUTEXPR)                              \
  case TC: {                                                                 \
    if (delta < (int64_t)(LO) || delta > (int64_t)(HI))                      \
      pyl_error(vm, EXC_VALUE, "value out of range for typecode '%c'", TC);  \
    CTYPE old = std::atomic_ref<CTYPE>(*reinterpret_cast<CTYPE*>(p))         \
                    .fetch_add((CTYPE)delta, std::memory_order_seq_cst);     \
    OUTEXPR;                                                                 \
  }
#define TS_ADD_UCASE(TC, CTYPE, MAXV, OUTEXPR)                               \
  case TC: {                                                                 \
    if (delta < 0 || (uint64_t)delta > (uint64_t)(MAXV))                     \
      pyl_error(vm, EXC_VALUE, "value out of range for typecode '%c'", TC);  \
    CTYPE old = std::atomic_ref<CTYPE>(*reinterpret_cast<CTYPE*>(p))         \
                    .fetch_add((CTYPE)(uint64_t)delta, std::memory_order_seq_cst); \
    OUTEXPR;                                                                 \
  }

static Value m_ts_arr_add(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(2, "add");
  if (nargs > 3) pyl_error(vm, EXC_TYPE, "add() takes 2 arguments (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "add", SHARED_KIND_ARRAY);
  int64_t idx = ts_arr_index(vm, s, ARG(1), "add");
  if (s->tc == 'f' || s->tc == 'd')
    pyl_error(vm, EXC_TYPE, "add() is only supported for integer typecodes");
  int64_t delta = 0;
  if (!v_as_int64(vm, ARG(2), &delta))
    pyl_error(vm, EXC_TYPE, "add() delta must be an integer");
  uint8_t* p = s->data + (size_t)idx * mv_itemsize_of(s->tc);
  switch (s->tc) {
    TS_ADD_CASE('b', int8_t, -128, 127, return pyl_int(vm, (int64_t)old))
    TS_ADD_CASE('B', uint8_t, 0, 255, return pyl_int(vm, (int64_t)old))
    TS_ADD_CASE('h', int16_t, -32768, 32767, return pyl_int(vm, (int64_t)old))
    TS_ADD_UCASE('H', uint16_t, 65535, return pyl_int(vm, (int64_t)old))
    TS_ADD_CASE('i', int32_t, INT32_MIN, INT32_MAX, return pyl_int(vm, (int64_t)old))
    TS_ADD_UCASE('I', uint32_t, UINT32_MAX, return pyl_int(vm, (int64_t)old))
    case 'l': case 'L': {
      if (s->tc == 'l') {
        if (delta < INT32_MIN || delta > INT32_MAX)
          pyl_error(vm, EXC_VALUE, "value out of range for typecode 'l'");
        int32_t old = std::atomic_ref<int32_t>(*reinterpret_cast<int32_t*>(p))
                          .fetch_add((int32_t)delta, std::memory_order_seq_cst);
        return pyl_int(vm, (int64_t)old);
      }
      if (delta < 0 || (uint64_t)delta > UINT32_MAX)
        pyl_error(vm, EXC_VALUE, "value out of range for typecode 'L'");
      uint32_t old = std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t*>(p))
                         .fetch_add((uint32_t)delta, std::memory_order_seq_cst);
      return pyl_int(vm, (int64_t)old);
    }
    case 'q': {
      int64_t old = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t*>(p))
                        .fetch_add(delta, std::memory_order_seq_cst);
      return pyl_int(vm, old);
    }
    case 'Q': {
      if (delta < 0) pyl_error(vm, EXC_VALUE, "value out of range for typecode 'Q'");
      uint64_t old = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(p))
                         .fetch_add((uint64_t)delta, std::memory_order_seq_cst);
      return old <= (uint64_t)INT64_MAX ? pyl_int(vm, (int64_t)old) : v_ptrv(bi_from_u64(vm, old));
    }
    default:
      pyl_error(vm, EXC_NOT_IMPL, "unsupported array typecode");
  }
}

#define TS_CAS_SIGNED_CASE(TC, CTYPE, LO, HI)                                \
  case TC: {                                                                 \
    if (oldv < (int64_t)(LO) || oldv > (int64_t)(HI) ||                      \
        newv < (int64_t)(LO) || newv > (int64_t)(HI))                        \
      pyl_error(vm, EXC_VALUE, "value out of range for typecode '%c'", TC);  \
    CTYPE exp = (CTYPE)oldv;                                                 \
    bool ok = std::atomic_ref<CTYPE>(*reinterpret_cast<CTYPE*>(p))           \
                  .compare_exchange_strong(exp, (CTYPE)newv,                 \
                                           std::memory_order_seq_cst);       \
    return ok ? VAL_TRUE : VAL_FALSE;                                        \
  }
#define TS_CAS_UCASE(TC, CTYPE, MAXV)                                        \
  case TC: {                                                                 \
    if (oldv < 0 || newv < 0 || (uint64_t)oldv > (uint64_t)(MAXV) ||         \
        (uint64_t)newv > (uint64_t)(MAXV))                                   \
      pyl_error(vm, EXC_VALUE, "value out of range for typecode '%c'", TC);  \
    CTYPE exp = (CTYPE)(uint64_t)oldv;                                       \
    bool ok = std::atomic_ref<CTYPE>(*reinterpret_cast<CTYPE*>(p))           \
                  .compare_exchange_strong(exp, (CTYPE)(uint64_t)newv,       \
                                           std::memory_order_seq_cst);       \
    return ok ? VAL_TRUE : VAL_FALSE;                                        \
  }

static Value m_ts_arr_cas(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(3, "cas");
  if (nargs > 4) pyl_error(vm, EXC_TYPE, "cas() takes 3 arguments (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "cas", SHARED_KIND_ARRAY);
  int64_t idx = ts_arr_index(vm, s, ARG(1), "cas");
  if (s->tc == 'f' || s->tc == 'd')
    pyl_error(vm, EXC_TYPE, "cas() is only supported for integer typecodes");
  int64_t oldv = 0, newv = 0;
  if (!v_as_int64(vm, ARG(2), &oldv) || !v_as_int64(vm, ARG(3), &newv))
    pyl_error(vm, EXC_TYPE, "cas() values must be integers");
  uint8_t* p = s->data + (size_t)idx * mv_itemsize_of(s->tc);
  switch (s->tc) {
    TS_CAS_SIGNED_CASE('b', int8_t, -128, 127)
    TS_CAS_UCASE('B', uint8_t, 255)
    TS_CAS_SIGNED_CASE('h', int16_t, -32768, 32767)
    TS_CAS_UCASE('H', uint16_t, 65535)
    TS_CAS_SIGNED_CASE('i', int32_t, INT32_MIN, INT32_MAX)
    TS_CAS_UCASE('I', uint32_t, UINT32_MAX)
    TS_CAS_SIGNED_CASE('l', int32_t, INT32_MIN, INT32_MAX)
    TS_CAS_UCASE('L', uint32_t, UINT32_MAX)
    TS_CAS_SIGNED_CASE('q', int64_t, INT64_MIN, INT64_MAX)
    TS_CAS_UCASE('Q', uint64_t, UINT64_MAX)
    default:
      pyl_error(vm, EXC_NOT_IMPL, "unsupported array typecode");
  }
}

#undef TS_ADD_CASE
#undef TS_ADD_UCASE
#undef TS_CAS_SIGNED_CASE
#undef TS_CAS_UCASE

// ---------------- Queue 方法 ----------------
static Value ts_make_slot_tuple(VM& vm, Value mv, uint64_t pos) {
  PinGuard pmv(vm, mv);
  Value items[2] = {mv, pyl_int(vm, (int64_t)pos)};
  return v_ptrv(pyl_new_tuple(vm, items, 2));
}

static uint64_t ts_parse_token(VM& vm, Value v, const char* who) {
  int64_t t = 0;
  if (!v_as_int64(vm, v, &t))
    pyl_error(vm, EXC_TYPE, "%s token must be an integer", who);
  if (t < 0) pyl_error(vm, EXC_VALUE, "%s invalid queue token", who);
  return (uint64_t)t;
}

static Value m_ts_reserve(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  const char* who = "reserve";
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "reserve() takes at most 1 argument (%d given)", nargs - 1);
  Value tv = nargs >= 2 ? ARG(1) : VAL_UNDEF;
  ts_apply_kw(vm, &tv, kw, "timeout", who);
  SharedObj* s = ts_self_obj(vm, who, SHARED_KIND_QUEUE);
  ThreadSharedRegion* r = ts_region_of(s);
  TsTimeout to = ts_parse_timeout(vm, tv);
  uint64_t spins = 0, pos = 0;
  for (;;) {
    if (ts_q_reserve_try(s, r, &pos) == 0) break;
    ts_wait_step(vm, to, spins);
  }
  TsSlotGuard g(s, r, pos, 1);
  uint64_t idx = pos & (uint64_t)(r->cap - 1);
  uint64_t byte_off = (uint64_t)TS_QUEUE_CTRL_BYTES + idx * (uint64_t)r->stride +
                      (uint64_t)TS_QUEUE_SLOT_HDR;
  Value mv = pyl_new_shared_byte_view(vm, MSELF, byte_off, r->slot_size, 0);
  Value out = ts_make_slot_tuple(vm, mv, pos);
  g.disarm();
  return out;
}

static Value m_ts_acquire(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  const char* who = "acquire";
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "acquire() takes at most 1 argument (%d given)", nargs - 1);
  Value tv = nargs >= 2 ? ARG(1) : VAL_UNDEF;
  ts_apply_kw(vm, &tv, kw, "timeout", who);
  SharedObj* s = ts_self_obj(vm, who, SHARED_KIND_QUEUE);
  ThreadSharedRegion* r = ts_region_of(s);
  TsTimeout to = ts_parse_timeout(vm, tv);
  uint64_t spins = 0, pos = 0;
  uint32_t len = 0;
  for (;;) {
    if (ts_q_acquire_try(s, r, &pos, &len) == 0) break;
    ts_wait_step(vm, to, spins);
  }
  TsSlotGuard g(s, r, pos, 2);
  uint64_t idx = pos & (uint64_t)(r->cap - 1);
  uint64_t byte_off = (uint64_t)TS_QUEUE_CTRL_BYTES + idx * (uint64_t)r->stride +
                      (uint64_t)TS_QUEUE_SLOT_HDR;
  Value mv = pyl_new_shared_byte_view(vm, MSELF, byte_off, len, 1);
  Value out = ts_make_slot_tuple(vm, mv, pos);
  g.disarm();
  return out;
}

static Value m_ts_commit(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(2, "commit");
  if (nargs > 3) pyl_error(vm, EXC_TYPE, "commit() takes 2 arguments (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "commit", SHARED_KIND_QUEUE);
  ThreadSharedRegion* r = ts_region_of(s);
  uint64_t pos = ts_parse_token(vm, ARG(1), "commit");
  int64_t n = 0;
  if (!v_as_int64(vm, ARG(2), &n))
    pyl_error(vm, EXC_TYPE, "commit length must be an integer");
  if (n < 0 || (uint64_t)n > r->slot_size)
    pyl_error(vm, EXC_VALUE, "commit length out of range");
  if (!ts_q_commit_pos(s, r, pos, (uint32_t)n, false))
    pyl_error(vm, EXC_VALUE, "invalid or already-finished queue token");
  return VAL_NONE;
}

static Value m_ts_abort(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "abort");
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "abort() takes 1 argument (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "abort", SHARED_KIND_QUEUE);
  ThreadSharedRegion* r = ts_region_of(s);
  uint64_t pos = ts_parse_token(vm, ARG(1), "abort");
  if (!ts_q_commit_pos(s, r, pos, 0, true))
    pyl_error(vm, EXC_VALUE, "invalid or already-finished queue token");
  return VAL_NONE;
}

static Value m_ts_release(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "release");
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "release() takes 1 argument (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, "release", SHARED_KIND_QUEUE);
  ThreadSharedRegion* r = ts_region_of(s);
  uint64_t pos = ts_parse_token(vm, ARG(1), "release");
  if (!ts_q_release_pos(s, r, pos))
    pyl_error(vm, EXC_VALUE, "invalid or already-finished queue token");
  return VAL_NONE;
}

static Value m_ts_put(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  const char* who = "put";
  MNEED(1, who);
  if (nargs > 3) pyl_error(vm, EXC_TYPE, "put() takes at most 2 arguments (%d given)", nargs - 1);
  SharedObj* s = ts_self_obj(vm, who, SHARED_KIND_QUEUE);
  ThreadSharedRegion* r = ts_region_of(s);
  const uint8_t* p = nullptr;
  uint32_t n = 0;
  ts_bytes_arg(vm, ARG(1), &p, &n, who);
  (void)p;
  if (n > r->slot_size) pyl_error(vm, EXC_VALUE, "payload exceeds queue slot_size");
  Value tv = nargs >= 3 ? ARG(2) : VAL_UNDEF;
  ts_apply_kw(vm, &tv, kw, "timeout", who);
  TsTimeout to = ts_parse_timeout(vm, tv);
  uint64_t spins = 0, pos = 0;
  for (;;) {
    if (ts_q_reserve_try(s, r, &pos) == 0) break;
    ts_wait_step(vm, to, spins);
  }
  TsSlotGuard g(s, r, pos, 1);
  // 等待期间可能有 pyl_gc_poll：源对象重取（MARG(1) 在栈上已随搬迁更新）
  const uint8_t* src = nullptr;
  uint32_t src_len = 0;
  ts_bytes_arg(vm, ARG(1), &src, &src_len, who);
  if (src_len != n) pyl_error(vm, EXC_VALUE, "queue payload changed size");
  uint8_t* slot = ts_q_slot(s, r, pos);
  if (src_len) memmove(ts_q_slot_data(slot), src, src_len);
  if (!ts_q_commit_pos(s, r, pos, src_len, false))
    pyl_error(vm, EXC_RUNTIME, "thread_shared queue commit failed");
  g.disarm();
  return VAL_NONE;
}

static Value m_ts_recv(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  const char* who = "recv";
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "recv() takes at most 1 argument (%d given)", nargs - 1);
  Value tv = nargs >= 2 ? ARG(1) : VAL_UNDEF;
  ts_apply_kw(vm, &tv, kw, "timeout", who);
  SharedObj* s = ts_self_obj(vm, who, SHARED_KIND_QUEUE);
  ThreadSharedRegion* r = ts_region_of(s);
  TsTimeout to = ts_parse_timeout(vm, tv);
  uint64_t spins = 0, pos = 0;
  uint32_t len = 0;
  for (;;) {
    if (ts_q_acquire_try(s, r, &pos, &len) == 0) break;
    ts_wait_step(vm, to, spins);
  }
  TsSlotGuard g(s, r, pos, 2);
  uint8_t* slot = ts_q_slot(s, r, pos);
  Value out = v_ptrv(pyl_new_bytes(vm, ts_q_slot_data(slot), len));
  if (!ts_q_release_pos(s, r, pos))
    pyl_error(vm, EXC_RUNTIME, "thread_shared queue release failed");
  g.disarm();
  return out;
}

static void ts_q_counts(SharedObj* s, ThreadSharedRegion* r, uint64_t* out_n) {
  uint64_t e = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(ts_q_enq_ptr(s)))
                   .load(std::memory_order_relaxed);
  uint64_t d = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t*>(ts_q_deq_ptr(s)))
                   .load(std::memory_order_relaxed);
  uint64_t n = e > d ? e - d : 0;
  if (n > r->cap) n = r->cap;
  *out_n = n;
}

static Value m_ts_qsize(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base;
  if (nargs > 1) pyl_error(vm, EXC_TYPE, "qsize() takes no arguments");
  SharedObj* s = ts_self_obj(vm, "qsize", SHARED_KIND_QUEUE);
  ThreadSharedRegion* r = ts_region_of(s);
  uint64_t n = 0;
  ts_q_counts(s, r, &n);
  return pyl_int(vm, (int64_t)n);
}

static Value m_ts_empty(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base;
  if (nargs > 1) pyl_error(vm, EXC_TYPE, "empty() takes no arguments");
  SharedObj* s = ts_self_obj(vm, "empty", SHARED_KIND_QUEUE);
  ThreadSharedRegion* r = ts_region_of(s);
  uint64_t n = 0;
  ts_q_counts(s, r, &n);
  return n == 0 ? VAL_TRUE : VAL_FALSE;
}

static Value m_ts_full(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)args_base;
  if (nargs > 1) pyl_error(vm, EXC_TYPE, "full() takes no arguments");
  SharedObj* s = ts_self_obj(vm, "full", SHARED_KIND_QUEUE);
  ThreadSharedRegion* r = ts_region_of(s);
  uint64_t n = 0;
  ts_q_counts(s, r, &n);
  return n >= r->cap ? VAL_TRUE : VAL_FALSE;
}

static Value m_ts_token_state(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "_token_state");
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "_token_state() takes 1 argument");
  SharedObj* s = ts_self_obj(vm, "_token_state", SHARED_KIND_QUEUE);
  ThreadSharedRegion* r = ts_region_of(s);
  uint64_t pos = ts_parse_token(vm, ARG(1), "_token_state");
  uint8_t* slot = ts_q_slot(s, r, pos);
  std::atomic_ref<uint64_t> seq(*reinterpret_cast<uint64_t*>(slot));
  uint64_t sv = seq.load(std::memory_order_acquire);
  if (sv == ts_seq_free(pos)) return pyl_int(vm, 1);   // reserved (tx)
  if (sv == ts_seq_ready(pos)) return pyl_int(vm, 2);  // ready/acquired (rx)
  return pyl_int(vm, 0);
}

static Value m_ts_slot_view(VM& vm, uint32_t args_base, int nargs, Dict*) {
  MNEED(1, "_slot_view");
  if (nargs > 2) pyl_error(vm, EXC_TYPE, "_slot_view() takes 1 argument");
  SharedObj* s = ts_self_obj(vm, "_slot_view", SHARED_KIND_QUEUE);
  ThreadSharedRegion* r = ts_region_of(s);
  uint64_t pos = ts_parse_token(vm, ARG(1), "_slot_view");
  uint8_t* slot = ts_q_slot(s, r, pos);
  std::atomic_ref<uint64_t> seq(*reinterpret_cast<uint64_t*>(slot));
  uint64_t sv = seq.load(std::memory_order_acquire);
  uint64_t idx = pos & (uint64_t)(r->cap - 1);
  uint64_t byte_off = (uint64_t)TS_QUEUE_CTRL_BYTES + idx * (uint64_t)r->stride +
                      (uint64_t)TS_QUEUE_SLOT_HDR;
  if (sv == ts_seq_free(pos))
    return pyl_new_shared_byte_view(vm, MSELF, byte_off, r->slot_size, 0);
  if (sv == ts_seq_ready(pos)) {
    uint32_t len = *reinterpret_cast<uint32_t*>(slot + 8);
    if (len > r->slot_size) len = r->slot_size;
    return pyl_new_shared_byte_view(vm, MSELF, byte_off, len, 1);
  }
  pyl_error(vm, EXC_VALUE, "invalid or already-finished queue token");
}

#undef TSARG

}  // namespace

// ---------------- 对外入口（pyl.h 声明） ----------------
void pyl_thread_shared_region_release(void* region) {
  if (!region) return;
  ThreadSharedRegion* r = (ThreadSharedRegion*)region;
  bool do_free = false;
  {
    TsRegistry& reg = ts_reg();
    std::lock_guard<std::mutex> lk(reg.mu);
    if (r->magic != TS_REGION_MAGIC) return;
    if (r->refs == 0) return;
    r->refs--;
    if (r->refs == 0) {
      reg.by_id.erase(r->id);
      auto it = reg.by_name.find(r->name);
      if (it != reg.by_name.end() && it->second == r) reg.by_name.erase(it);
      r->magic = 0;
      do_free = true;
    }
  }
  if (do_free) ts_free_region(r);
}

void pyl_thread_shared_shutdown(void) {
  g_shutdown.store(true, std::memory_order_release);
}

bool pyl_thread_shared_getattr(VM& vm, SharedObj* s, Str* name, Value* out) {
  if (!s || !name) return false;
  if (s->kind == SHARED_KIND_QUEUE) {
    if (str_eq(name, pyl_str_c(vm, "capacity"))) {
      *out = pyl_int(vm, (int64_t)s->len);
      return true;
    }
    if (str_eq(name, pyl_str_c(vm, "slot_size"))) {
      ThreadSharedRegion* r = ts_region_of(s);
      *out = pyl_int(vm, (int64_t)r->slot_size);
      return true;
    }
  }
  if (s->kind == SHARED_KIND_ARRAY) {
    if (str_eq(name, pyl_str_c(vm, "typecode"))) {
      char c = (char)s->tc;
      *out = v_ptrv(pyl_str_new(vm, &c, 1, false));
      return true;
    }
    if (str_eq(name, pyl_str_c(vm, "itemsize"))) {
      *out = pyl_int(vm, (int64_t)mv_itemsize_of(s->tc));
      return true;
    }
  }
  if (str_eq(name, pyl_str_c(vm, "name"))) {
    ThreadSharedRegion* r = ts_region_of(s);
    if (r && r->name[0])
      *out = v_ptrv(pyl_str_new(vm, r->name, (uint32_t)strlen(r->name), false));
    else
      *out = VAL_NONE;
    return true;
  }
  return false;
}

void rt_register_thread_shared(VM& vm) {
  // 新 VM 建立期复位关闭标志：suite runner 会在相邻用例间调 pyl_threads_shutdown 清理线程，
  // 不能让上一用例的 shutdown 泄漏到同进程下一用例；进程退出后不再创建 VM，语义不变。
  g_shutdown.store(false, std::memory_order_relaxed);
  Module* m = (Module*)v_ptr(native_register_module(vm, "_thread_shared"));
  pyl_reg_native(vm, m->globals, "create_buffer", n_ts_create_buffer);
  pyl_reg_native(vm, m->globals, "create_array", n_ts_create_array);
  pyl_reg_native(vm, m->globals, "create_queue", n_ts_create_queue);
  pyl_reg_native(vm, m->globals, "open", n_ts_open);
  pyl_reg_native(vm, m->globals, "attach", n_ts_attach);
  pyl_reg_native(vm, m->globals, "region_id", n_ts_region_id);
  pyl_reg_native(vm, m->globals, "unlink", n_ts_unlink);
}

void rt_register_thread_shared_methods(VM& vm) {
  reg_method(vm, PK_SHARED, "view", m_ts_view);
  reg_method(vm, PK_SHARED, "read", m_ts_read);
  reg_method(vm, PK_SHARED, "write", m_ts_write);
  reg_method(vm, PK_SHARED, "fill", m_ts_fill);
  reg_method(vm, PK_SHARED, "load_i64", m_ts_load_i64);
  reg_method(vm, PK_SHARED, "load_i32", m_ts_load_i32);
  reg_method(vm, PK_SHARED, "load_f64", m_ts_load_f64);
  reg_method(vm, PK_SHARED, "store_i64", m_ts_store_i64);
  reg_method(vm, PK_SHARED, "store_i32", m_ts_store_i32);
  reg_method(vm, PK_SHARED, "store_f64", m_ts_store_f64);
  reg_method(vm, PK_SHARED, "add_i64", m_ts_add_i64);
  reg_method(vm, PK_SHARED, "cas_i64", m_ts_cas_i64);
  reg_method(vm, PK_SHARED, "exchange_i64", m_ts_exchange_i64);
  reg_method(vm, PK_SHARED, "load", m_ts_arr_load);
  reg_method(vm, PK_SHARED, "store", m_ts_arr_store);
  reg_method(vm, PK_SHARED, "add", m_ts_arr_add);
  reg_method(vm, PK_SHARED, "cas", m_ts_arr_cas);
  reg_method(vm, PK_SHARED, "reserve", m_ts_reserve);
  reg_method(vm, PK_SHARED, "acquire", m_ts_acquire);
  reg_method(vm, PK_SHARED, "commit", m_ts_commit);
  reg_method(vm, PK_SHARED, "abort", m_ts_abort);
  reg_method(vm, PK_SHARED, "release", m_ts_release);
  reg_method(vm, PK_SHARED, "put", m_ts_put);
  reg_method(vm, PK_SHARED, "recv", m_ts_recv);
  reg_method(vm, PK_SHARED, "qsize", m_ts_qsize);
  reg_method(vm, PK_SHARED, "empty", m_ts_empty);
  reg_method(vm, PK_SHARED, "full", m_ts_full);
  reg_method(vm, PK_SHARED, "_token_state", m_ts_token_state);
  reg_method(vm, PK_SHARED, "_slot_view", m_ts_slot_view);
}

}  // namespace pyl

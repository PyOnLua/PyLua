// testcxx.cpp — C++ 插件门禁：pylua_ext.hpp 薄封装（IterGuard/RawBufOwner/
// CxxGuard/MallocPtr/new_object_protected/share_nothrow）与 ABI v5 的 getiter / iternext 槽。
// 构建：build.sh / CMakeLists 的 testcxx 目标 → build/testcxx.pil
// 只包含 host/pylua_ext.h + host/pylua_ext.hpp，与宿主零符号耦合。
#include "host/pylua_ext.hpp"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <new>
#include <thread>

// 入口/版本探测符号必须是 C 链接（宿主按未修饰名 dlsym；C++ 名修饰会找不到）
extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

namespace {

using pylua::CxxGuard;
using pylua::IterGuard;
using pylua::RawBufOwner;
using pylua::Value;

// ---- IterGuard：sum * 1000 + 元素个数；不可迭代抛 TypeError ----
pyl_value f_sum_iter(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                     pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "sum_iter expects 1 arg");
    return 0;
  }
  IterGuard ig(api, vm, api->arg(vm, 0));
  if (!ig.ok()) {
    api->raise_exception(vm, "builtins", "TypeError", "sum_iter: object is not iterable");
    return 0;
  }
  long long sum = 0, n = 0;
  Value v;
  while (ig.next(&v)) {
    int ok = 0;
    long long x = api->as_int(vm, v, &ok);
    if (!ok) {
      if (!ok) api->raise(vm, "sum_iter: non-int element");
      return 0;
    }
    sum += x;
    n++;
  }
  return api->new_int(vm, sum * 1000 + n);
}

// ---- IterGuard：首个元素（耗尽 → None） ----
pyl_value f_first(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                  pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "first expects 1 arg");
    return 0;
  }
  IterGuard ig(api, vm, api->arg(vm, 0));
  if (!ig.ok()) return PYL_NONE;
  Value v;
  if (!ig.next(&v)) return PYL_NONE;
  return v;
}

// ---- 句柄建 list + 逐项读回（句柄本身即根，跨分配无需保活） ----
pyl_value f_list_sum(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                      pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  int ok = 0;
  long long n = nargs >= 1 ? api->as_int(vm, api->arg(vm, 0), &ok) : 0;
  if (!ok || n < 0 || n > 100000) {
    if (!ok || n < 0 || n > 100000) api->raise(vm, "list_sum expects 0..100000");
    return 0;
  }
  Value l = api->new_list(vm);  // 句柄本身是根：跨下面的分配/读回持续有效
  for (long long i = 0; i < n; i++) api->list_push(vm, l, api->new_int(vm, i));
  long long sum = 0;
  for (long long i = 0; i < n; i++) {
    int e = 0;
    Value v = api->getitem(vm, l, api->new_int(vm, i), &e);
    if (e) continue;
    int iok = 0;
    long long x = api->as_int(vm, v, &iok);
    if (iok) sum += x;
  }
  return api->new_int(vm, sum);
}

// ---- RawBufOwner：自有缓冲拼反转串，交给宿主复制后作用域退出 free ----
pyl_value f_buf_reverse(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                        pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "buf_reverse expects 1 arg");
    return 0;
  }
  size_t n = 0;
  const char* s = api->str_data(vm, api->arg(vm, 0), &n);
  if (!s) {
    if (!s) api->raise(vm, "buf_reverse expects str");
    return 0;
  }
  RawBufOwner owner((char*)malloc(n ? n : 1));
  if (!owner.p) {
    if (!owner.p) api->raise(vm, "buf_reverse: out of memory");
    return 0;
  }
  for (size_t i = 0; i < n; i++) owner.p[i] = s[n - 1 - i];
  return api->new_str(vm, owner.p, n);  // 宿主复制；owner 随后 free
}

// ---- 手写迭代循环：直接调 getiter / iternext，每轮先回收到水位 ----
pyl_value f_iter_scan(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                        pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "iter_scan expects 1 arg");
    return 0;
  }
  int err = 0;
  Value it = api->getiter(vm, api->arg(vm, 0), &err);
  if (err) return api->new_int(vm, -1);
  uint32_t tm = api->temp_mark(vm);  // it 位于水位之下：每轮先回收上一轮的临时句柄，不累积
  long long n = 0;
  for (;;) {
    Value v = PYL_NONE;
    err = 0;
    api->temp_release(vm, tm);
    int r = api->iternext(vm, it, &v, &err);
    if (r < 0) {
      if (r < 0) api->raise_value(vm, v);  // 迭代出错：重抛
      return 0;
    }
    if (r == 0) break;
    n++;
  }
  return api->new_int(vm, n);
}

// ---- CxxGuard：placement-new 对象的析构守卫 ----
long long g_probe_dtor = 0;
struct Probe {
  long long v;
  ~Probe() { g_probe_dtor++; }
};

pyl_value f_guard_probe(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                        pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  alignas(Probe) static unsigned char store[sizeof(Probe)];
  Probe* p = new (store) Probe{41};
  {
    CxxGuard<Probe> guard(p);  // 出作用域调用 ~Probe()
    if (guard->v != 41) {
      if (guard->v != 41) api->raise(vm, "guard_probe: bad object");
      return 0;
    }
  }
  return api->new_int(vm, g_probe_dtor);
}

// ---- v8 同版本追加槽：byte_len 探针（str=字节数、非文本 err） ----
pyl_value f_byte_len_probe(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                           pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) {
    if (nargs != 2) api->raise(vm, "byte_len_probe expects (text, other)");
    return 0;
  }
  int e1 = 0, e2 = 0;
  int64_t n1 = api->byte_len(vm, api->arg(vm, 0), &e1);
  int64_t n2 = api->byte_len(vm, api->arg(vm, 1), &e2);
  pyl_value out = api->new_list(vm);
  api->list_push(vm, out, api->new_int(vm, n1));
  api->list_push(vm, out, api->new_int(vm, e1));
  api->list_push(vm, out, api->new_int(vm, n2));
  api->list_push(vm, out, api->new_int(vm, e2));
  return out;
}

// ---- MallocPtr / realloc_owned：增量扩容拼串（换持成功才写入），数组属主 calloc 清零 ----
pyl_value f_malloc_probe(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                         pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  int ok = 0;
  long long n = nargs >= 1 ? api->as_int(vm, api->arg(vm, 0), &ok) : 0;
  if (!ok || n < 0 || n > 100000) {
    api->raise(vm, "malloc_probe expects 0..100000");
    return PYL_UNDEF;
  }
  pylua::MallocPtr<char[]> buf;  // 属主：各出口自动 free
  size_t cap = 0;
  int grows_ok = 1;
  for (long long i = 0; i <= n; i++) {  // 多写一个结尾 NUL
    if ((size_t)i + 1 > cap) {         // 容量不够：realloc_owned 换持（失败保留旧缓冲、返回 false）
      size_t ncap = cap ? cap * 2 : 8;
      if (!pylua::realloc_owned(buf, ncap)) {
        grows_ok = 0;
        break;
      }
      cap = ncap;
    }
    buf[i] = i < n ? (char)('0' + (i % 10)) : '\0';
  }
  pylua::MallocPtr<int[]> arr((int*)calloc(8, sizeof(int)));  // 数组属主：calloc 清零
  long long zsum = 0;
  for (int i = 0; i < 8; i++) zsum += arr[i];
  pyl_value out = api->new_list(vm);
  api->list_push(vm, out, api->new_int(vm, grows_ok));
  api->list_push(vm, out, api->new_str(vm, buf.get(), (size_t)n));
  api->list_push(vm, out, api->new_int(vm, zsum));
  return out;
}

// ---- new_object_protected：建盒并移交 self 的所有权 ----
struct BoxObj {
  int v;
};
long long g_box_dtor = 0;  // BoxObj 析构次数（属主删除器与 GC free 钩子走同一入口）
struct BoxDel {
  void operator()(BoxObj* b) const noexcept {
    if (!b) return;
    g_box_dtor++;
    delete b;
  }
};
using BoxOwner = std::unique_ptr<BoxObj, BoxDel>;

static pyl_value box_getattr(const pyl_ApiV1* api, pyl_vm* vm, void* self, const char* name,
                             int* err) {
  if (!strcmp(name, "v")) return api->new_int(vm, self ? ((BoxObj*)self)->v : -1);
  *err = 1;
  return PYL_NONE;
}
// GC 回收：self 交给属主析构（同一计数入口；self 为空是空操作）
static void box_free(void* self) { BoxOwner owner(static_cast<BoxObj*>(self)); }

static const pyl_obj_hooks k_box_hooks = {
    sizeof(pyl_obj_hooks), "testcxx.box", box_getattr, nullptr, box_free,
    0, 0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

// → [盒, 1 = 属主已移交宿主 / 0 = 仍持有]；失败 → pending
pyl_value f_box_make(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                     pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  int ok = 0;
  long long v = nargs >= 1 ? api->as_int(vm, api->arg(vm, 0), &ok) : 0;
  BoxOwner b(new (std::nothrow) BoxObj{(int)v});
  if (!b) {
    api->raise_exception(vm, "builtins", "MemoryError", "box_make: out of memory");
    return PYL_UNDEF;
  }
  pyl_value box = PYL_NONE;
  if (pylua::new_object_protected(api, vm, &k_box_hooks, b, &box))
    return PYL_UNDEF;  // 失败：b 仍持有 self，随作用域析构
  pyl_value out = api->new_list(vm);
  api->list_push(vm, out, box);
  api->list_push(vm, out, api->new_int(vm, b.get() == nullptr ? 1 : 0));
  return out;
}

pyl_value f_box_dtor_count(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                           pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  return api->new_int(vm, g_box_dtor);
}

// 失败路径（hooks 表为空 → 宿主登记 pending、返回 UNDEF，不抛异常）：封装必须报失败，
// 且属主仍持有 self（返回后随作用域析构，恰好一次）。本次调用带 pending 不会返回值，
// 判定结果经 box_bad_hooks_result 读取：1 = 符合，-1 = 不符。
int g_bad_hooks_state = 0;
pyl_value f_box_bad_hooks(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                          pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  BoxOwner b(new (std::nothrow) BoxObj{7});
  pyl_value box = PYL_NONE;
  int rc = pylua::new_object_protected(api, vm, nullptr, b, &box);
  g_bad_hooks_state = (rc != 0 && b.get() != nullptr && box == PYL_NONE) ? 1 : -1;
  return PYL_UNDEF;
}

pyl_value f_box_bad_hooks_result(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                                 pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  return api->new_int(vm, g_bad_hooks_state);
}

// ---- share_nothrow：多个插件对象共享一份原生状态（连接/游标形态）----
// 外层对象各自持 shared_ptr；new_object_protected 移交的仍是外层。状态随最后一个外层对象析构。
long long g_share_dtor = 0;
struct SharedObj {
  int v;
  ~SharedObj() { g_share_dtor++; }
};
struct ShareHolder {
  std::shared_ptr<SharedObj> st;
};
static void share_free(void* self) { delete static_cast<ShareHolder*>(self); }
static pyl_value share_getattr(const pyl_ApiV1* api, pyl_vm* vm, void* self, const char* name,
                               int* err) {
  if (!strcmp(name, "v"))
    return api->new_int(vm, self ? ((ShareHolder*)self)->st->v : -1);
  if (!strcmp(name, "uses"))  // 共享同一状态的外层对象数
    return api->new_int(vm, self ? (long long)((ShareHolder*)self)->st.use_count() : -1);
  *err = 1;
  return PYL_NONE;
}
static const pyl_obj_hooks k_share_hooks = {
    sizeof(pyl_obj_hooks), "testcxx.share", share_getattr, nullptr, share_free,
    0, 0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};

// → [盒 A, 盒 B]：两盒共享同一 SharedObj（uses 均为 2）
pyl_value f_share_make(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                       pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  std::shared_ptr<SharedObj> st = pylua::share_nothrow(new (std::nothrow) SharedObj{5});
  if (!st) {
    api->raise_exception(vm, "builtins", "MemoryError", "share_make: out of memory");
    return PYL_UNDEF;
  }
  pyl_value out = api->new_list(vm);
  for (int i = 0; i < 2; i++) {
    std::unique_ptr<ShareHolder> h(new (std::nothrow) ShareHolder());
    if (!h) {
      api->raise_exception(vm, "builtins", "MemoryError", "share_make: out of memory");
      return PYL_UNDEF;
    }
    h->st = st;
    pyl_value box = PYL_NONE;
    if (pylua::new_object_protected(api, vm, &k_share_hooks, h, &box))
      return PYL_UNDEF;
    api->list_push(vm, out, box);
  }
  return out;
}

pyl_value f_share_dtor_count(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                             pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  return api->new_int(vm, g_share_dtor);
}

// ---- ABI 版本 ----
pyl_value f_abi(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs, pyl_kw* kw,
                void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  return api->new_int(vm, PYL_ABI_VERSION);
}

// ---- v13 pylua_ext.hpp RAII 助手测试 ----
pyl_value f_v13_hpp_helpers(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                            pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  return pylua::ext_entry(api, vm, [&]() -> Value {
    if (nargs != 3) {
      api->raise(vm, "v13_hpp_helpers expects (dict, bytearray, shared_buf)");
      return PYL_UNDEF;
    }
    Value d = api->arg(vm, 0);
    Value ba = api->arg(vm, 1);
    Value sb = api->arg(vm, 2);

    // 1. PermHandle: retain + move + clone + release
    pylua::PermHandle p1 = pylua::PermHandle::retain(api, vm, d);
    pylua::PermHandle p2 = std::move(p1);
    pylua::PermHandle p3 = p2.clone();
    if (p1.valid() || !p2.valid() || !p3.valid())
      throw std::runtime_error("PermHandle state invalid");

    // 2. TempScope: loop reset
    {
      pylua::TempScope ts(api, vm);
      for (int i = 0; i < 10; i++) {
        (void)api->new_int(vm, i);
        ts.reset();
      }
    }

    // 3. DictCursor: sum dict int values
    long long dsum = 0;
    {
      pylua::DictCursor cur(api, vm, p2.get());
      Value dk = PYL_NONE, dv = PYL_NONE;
      while (cur.next(&dk, &dv)) {
        int ok = 0;
        dsum += api->as_int(vm, dv, &ok);
      }
      if (cur.error())
        throw std::runtime_error("DictCursor error");
    }

    // 4. BufferView: read + mutable write on bytearray
    size_t ba_len = 0;
    {
      pylua::BufferView bv(api, vm, ba);
      if (!bv.ok() || !bv.writable() || bv.len() < 1)
        throw std::runtime_error("BufferView invalid");
      ba_len = bv.len();
      bv.mutable_bytes()[0] ^= 0x0F;
    }

    // 5. SharedView: read + mutable write on thread_shared buffer
    size_t sb_len = 0;
    {
      pylua::SharedView sv(api, vm, sb);
      if (!sv.ok() || !sv.writable() || sv.len() < 1)
        throw std::runtime_error("SharedView invalid");
      sb_len = sv.len();
      sv.mutable_bytes()[0] ^= 0x22;
    }

    // 6. blocking_call with C++ lambda
    long long bsum = 0;
    int berr = 0;
    int brc = pylua::blocking_call(api, vm, [&]() -> int {
      long long s = 0;
      for (int i = 1; i <= 50; i++) s += i;
      bsum = s;
      return 0;
    }, &berr);
    if (berr || brc != 0)
      throw std::runtime_error("blocking_call failed");

    // 7. take_pending
    api->raise(vm, "temp err");
    Value pe = pylua::take_pending(api, vm);
    if (pe == PYL_NONE || api->pending(vm))
      throw std::runtime_error("take_pending failed");

    Value out[4] = {
      api->new_int(vm, dsum),
      api->new_int(vm, (int64_t)ba_len),
      api->new_int(vm, (int64_t)sb_len),
      api->new_int(vm, bsum),
    };
    return api->new_tuple(vm, out, 4);
  });
}

pyl_value f_v13_hpp_exc_guard(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                              pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  return pylua::ext_entry(api, vm, [&]() -> Value {
    throw std::runtime_error("caught by ext_entry");
  });
}

// ---- Fiber 协作等待槽 fiber_event_wait 探针 ----
// fiber_wait(fd, mask[, timeout]) → (ret, err, pending)
pyl_value f_fiber_wait(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                       pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  try {
    if (nargs < 2) {
      api->raise(vm, "fiber_wait expects (fd, mask[, timeout])");
      return PYL_UNDEF;
    }
    int ok = 0;
    int64_t fd = api->as_int(vm, api->arg(vm, 0), &ok);
    if (!ok) {
      api->raise(vm, "fiber_wait: fd must be int");
      return PYL_UNDEF;
    }
    int64_t mask = api->as_int(vm, api->arg(vm, 1), &ok);
    if (!ok) {
      api->raise(vm, "fiber_wait: mask must be int");
      return PYL_UNDEF;
    }
    double timeout = -1.0;
    if (nargs >= 3 && api->type(vm, api->arg(vm, 2)) != PYL_T_NONE) {
      timeout = api->as_float(vm, api->arg(vm, 2), &ok);
      if (!ok) {
        api->raise(vm, "fiber_wait: timeout must be a number or None");
        return PYL_UNDEF;
      }
    }
    int err = 0;
    int r = api->fiber_event_wait(vm, (intptr_t)fd, (uint32_t)mask, timeout, &err);
    if (api->pending(vm))
      return PYL_UNDEF; // ABORTED：保留 pending，由宿主重抛
    pyl_value out[3] = {api->new_int(vm, r), api->new_int(vm, err),
                        api->new_int(vm, api->pending(vm) ? 1 : 0)};
    return api->new_tuple(vm, out, 3);
  } catch (...) {
    api->raise(vm, "fiber_wait: C++ exception escaped");
    return PYL_UNDEF;
  }
}

// blocking_sleep(ms) → ms：经 ABI blocking_call 执行；GreenThread 内应协作挂起而非阻塞调度器
pyl_value f_blocking_sleep(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                           pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  try {
    if (nargs < 1) {
      api->raise(vm, "blocking_sleep expects ms");
      return PYL_UNDEF;
    }
    int ok = 0;
    int64_t ms = api->as_int(vm, api->arg(vm, 0), &ok);
    if (!ok || ms < 0 || ms > 30000) {
      api->raise(vm, "blocking_sleep: bad ms");
      return PYL_UNDEF;
    }
    int berr = 0;
    int brc = pylua::blocking_call(api, vm, [ms]() -> int {
      std::this_thread::sleep_for(std::chrono::milliseconds((long long)ms));
      return 0;
    }, &berr);
    if (api->pending(vm))
      return PYL_UNDEF;
    if (berr || brc != 0) {
      api->raise(vm, "blocking_sleep failed (err=%d rc=%d)", berr, brc);
      return PYL_UNDEF;
    }
    return api->new_int(vm, ms);
  } catch (...) {
    api->raise(vm, "blocking_sleep: C++ exception escaped");
    return PYL_UNDEF;
  }
}

}  // namespace

extern "C" pyl_value pyl_module_testcxx(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                        int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  pyl_value m = api->new_module(vm, "testcxx");
  api->module_set(vm, m, "abi_version", api->new_function(vm, f_abi, nullptr));
  api->module_set(vm, m, "sum_iter", api->new_function(vm, f_sum_iter, nullptr));
  api->module_set(vm, m, "first", api->new_function(vm, f_first, nullptr));
  api->module_set(vm, m, "list_sum", api->new_function(vm, f_list_sum, nullptr));
  api->module_set(vm, m, "buf_reverse", api->new_function(vm, f_buf_reverse, nullptr));
  api->module_set(vm, m, "iter_scan", api->new_function(vm, f_iter_scan, nullptr));
  api->module_set(vm, m, "guard_probe", api->new_function(vm, f_guard_probe, nullptr));
  api->module_set(vm, m, "byte_len_probe", api->new_function(vm, f_byte_len_probe, nullptr));
  // 属主工具（《编码规范》§1：所有权不得用裸指针表达）
  api->module_set(vm, m, "malloc_probe", api->new_function(vm, f_malloc_probe, nullptr));
  api->module_set(vm, m, "box_make", api->new_function(vm, f_box_make, nullptr));
  api->module_set(vm, m, "box_dtor_count", api->new_function(vm, f_box_dtor_count, nullptr));
  api->module_set(vm, m, "box_bad_hooks", api->new_function(vm, f_box_bad_hooks, nullptr));
  api->module_set(vm, m, "box_bad_hooks_result", api->new_function(vm, f_box_bad_hooks_result, nullptr));
  api->module_set(vm, m, "share_make", api->new_function(vm, f_share_make, nullptr));
  api->module_set(vm, m, "share_dtor_count", api->new_function(vm, f_share_dtor_count, nullptr));
  api->module_set(vm, m, "v13_hpp_helpers", api->new_function(vm, f_v13_hpp_helpers, nullptr));
  api->module_set(vm, m, "v13_hpp_exc_guard", api->new_function(vm, f_v13_hpp_exc_guard, nullptr));
  api->module_set(vm, m, "fiber_wait", api->new_function(vm, f_fiber_wait, nullptr));
  api->module_set(vm, m, "blocking_sleep", api->new_function(vm, f_blocking_sleep, nullptr));
  return m;
}

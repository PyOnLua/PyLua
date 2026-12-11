// testcxx.cpp — C++ 插件门禁：pylua_ext.hpp 薄封装（PinGuard/RootScope/IterGuard/
// RawBufOwner/CxxGuard）与 ABI v5 的 getiter / iternext 槽。
// 构建：build.sh / CMakeLists 的 testcxx 目标 → build/testcxx.pil
// 只包含 host/pylua_ext.h + host/pylua_ext.hpp，与宿主零符号耦合。
#include "host/pylua_ext.hpp"

#include <cstdlib>
#include <cstring>
#include <new>

// 入口/版本探测符号必须是 C 链接（宿主按未修饰名 dlsym；C++ 名修饰会找不到）
extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

namespace {

using pylua::CxxGuard;
using pylua::IterGuard;
using pylua::PinGuard;
using pylua::RawBufOwner;
using pylua::RootScope;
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

// ---- RootScope：建 list + 跨分配保活 + 逐项读回 ----
pyl_value f_roots_sum(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                      pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  int ok = 0;
  long long n = nargs >= 1 ? api->as_int(vm, api->arg(vm, 0), &ok) : 0;
  if (!ok || n < 0 || n > 100000) {
    if (!ok || n < 0 || n > 100000) api->raise(vm, "roots_sum expects 0..100000");
    return 0;
  }
  RootScope roots(api, vm);
  Value l = roots.keep(api->new_list(vm));  // 跨下面的分配/读回保活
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

// ---- PinGuard：手写迭代循环（pin 迭代器 + rebind 当前元素） ----
pyl_value f_rebind_scan(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                        pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "rebind_scan expects 1 arg");
    return 0;
  }
  int err = 0;
  Value it = api->getiter(vm, api->arg(vm, 0), &err);
  if (err) return api->new_int(vm, -1);
  PinGuard pi(api, vm, it);
  PinGuard pe(api, vm, PYL_NONE);
  long long n = 0;
  for (;;) {
    Value v = PYL_NONE;
    err = 0;
    int r = api->iternext(vm, it, &v, &err);
    if (r < 0) {
      if (r < 0) api->raise_value(vm, v);  // 迭代出错：重抛
      return 0;
    }
    if (r == 0) break;
    pe.rebind(v);  // 换值不换槽：脚本侧对元素的 __eq__/__hash__ 重入也保活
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

// ---- v8 同版本追加槽：byte_len 探针（str=字节数、u32str=现算、非文本 err） ----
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

// ---- ABI 版本 ----
pyl_value f_abi(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs, pyl_kw* kw,
                void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  return api->new_int(vm, PYL_ABI_VERSION);
}

}  // namespace

extern "C" pyl_value pyl_module_testcxx(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                        int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  pyl_value m = api->new_module(vm, "testcxx");
  api->module_set(vm, m, "abi_version", api->new_function(vm, f_abi, nullptr));
  api->module_set(vm, m, "sum_iter", api->new_function(vm, f_sum_iter, nullptr));
  api->module_set(vm, m, "first", api->new_function(vm, f_first, nullptr));
  api->module_set(vm, m, "roots_sum", api->new_function(vm, f_roots_sum, nullptr));
  api->module_set(vm, m, "buf_reverse", api->new_function(vm, f_buf_reverse, nullptr));
  api->module_set(vm, m, "rebind_scan", api->new_function(vm, f_rebind_scan, nullptr));
  api->module_set(vm, m, "guard_probe", api->new_function(vm, f_guard_probe, nullptr));
  api->module_set(vm, m, "byte_len_probe", api->new_function(vm, f_byte_len_probe, nullptr));
  return m;
}

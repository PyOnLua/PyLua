// counter.c — loadlib 示例插件（ABI v13）：最小 T_PLUGIN 对象演示。
// 编译：clang -shared -fPIC -Isrc examples/loadlib_demo/counter.c -o counter.pil
//（gcc 同命令；MSVC：cl /LD /Isrc counter.c /Fe:counter.pil）
// 运行：cd 到 counter.pil 所在目录后 pylua examples/loadlib_demo/demo.pyl
#include "host/pylua_ext.h"
#include <stdlib.h>
#include <string.h>

int pyl_abi_version(void) { return PYL_ABI_VERSION; }

typedef struct {
  long long n;
} Counter;

static pyl_value c_add(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                       int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw;
  Counter* c = (Counter*)user;
  long long d = 1;
  if (nargs >= 1) {
    int ok = 0;
    d = api->as_int(vm, api->arg(vm, 0), &ok);
    if (!ok) d = 1;
  }
  c->n += d;
  return api->new_int(vm, c->n);
}

static pyl_value c_getattr(const pyl_ApiV1* api, pyl_vm* vm, void* self,
                           const char* name, int* err) {
  Counter* c = (Counter*)self;
  if (strcmp(name, "add") == 0) return api->new_function(vm, c_add, self);
  if (strcmp(name, "value") == 0) return api->new_int(vm, c->n);
  *err = 1;
  return PYL_NONE;
}

static void c_free(void* self) { free(self); }

static const pyl_obj_hooks g_counter = {
    sizeof(g_counter), "Counter", c_getattr, NULL, c_free,
};

static pyl_value f_make(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                        int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  Counter* c = (Counter*)malloc(sizeof(Counter));
  if (!c) {
    api->raise(vm, "oom");
    return PYL_UNDEF;
  }
  c->n = 0;
  return api->new_object(vm, &g_counter, c);
}

pyl_value pyl_module_counter(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  pyl_value m = api->new_module(vm, "counter");
  if (m == PYL_UNDEF || api->pending(vm)) return PYL_UNDEF;
  pyl_value fn = api->new_function(vm, f_make, NULL);
  if (fn == PYL_UNDEF || api->pending(vm)) return PYL_UNDEF;
  api->module_set(vm, m, "make", fn);
  return m;
}

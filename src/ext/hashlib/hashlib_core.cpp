// hashlib_core.cpp — _hashlib.pil 原生核（v2 C ABI）
// ============================================================================
// 2026-12-03 hashlib 迁移轮：加密哈希底座（MD5/SHA1/SHA224/SHA256/SHA384/
// SHA512）。算法实现在 third_party/hashlib/（MANIFEST.sha256 锁定）；本文件仅做
// T_PLUGIN 胶水：new(name) 返回带 update/digest/hexdigest/copy 的对象。
// 语言层 stdlib/hashlib.pyl 提供 new/md5/sha*/pbkdf2_hmac/file_digest 形状。
// 编译：g++ -shared -fPIC -std=c++20 -fexceptions -fno-rtti -Isrc -Ithird_party/hashlib \
//       src/ext/hashlib/hashlib_core.cpp（vendored .c 由 gcc 编成对象后链接）
//       -o build/Lib/_hashlib.pil
// ============================================================================
#include "host/pylua_ext.h"
// 算法底座按 C 编译（third_party/hashlib/*.c）：其头未带 C++ 链接守卫，这里显式 extern "C"。
extern "C" {
#include "hashlib_impl.h"
}
#include <stdlib.h>
#include <string.h>
#include <new>

// 插件内部失败统一走 C++ 异常：raise/raise_value 仍只登记 pending，模块入口单一
// catch 返回 PYL_UNDEF，公共 C ABI 的“非抛出”契约不变。
struct ExtFail {};
#define EXT_FAIL(api, vm, ...) \
  do {                         \
    (api)->raise((vm), __VA_ARGS__); \
    throw ExtFail{};           \
  } while (0)

enum { ALG_MD5 = 0, ALG_SHA1, ALG_SHA224, ALG_SHA256, ALG_SHA384, ALG_SHA512 };

typedef struct {
  int alg;
  union {
    md5_ctx md5;
    sha1_ctx sha1;
    sha256_ctx sha256;
    sha512_ctx sha512;
  } u;
} HashObj;

static const char* const ALG_NAMES[] = {"md5", "sha1", "sha224",
                                        "sha256", "sha384", "sha512"};
static const int ALG_DIGEST_SIZE[] = {16, 20, 28, 32, 48, 64};
static const int ALG_BLOCK_SIZE[] = {64, 64, 64, 64, 128, 128};

// new_object 受保护：建盒本身走 gc_alloc / 类型懒建，OOM 会抛异常；失败先释放
// 刚建的 HashObj 再重抛（宿主在失败窗口清空 hooks/self，GC 不会再替我们释放）。
typedef struct {
  const pyl_ApiV1* api;
  const pyl_obj_hooks* hooks;
  void* self;
  pyl_value box;
} NewObjReq;
static int new_obj_cb(pyl_vm* vm, void* ud) {
  NewObjReq* r = (NewObjReq*)ud;
  r->box = r->api->new_object(vm, r->hooks, r->self);
  return 0;
}
static pyl_value new_object_protected(const pyl_ApiV1* api, pyl_vm* vm,
                                      const pyl_obj_hooks* hooks, void* self,
                                      void (*on_fail)(void*)) {
  NewObjReq r = {api, hooks, self, PYL_NONE};
  pyl_value e = PYL_NONE;
  if (api->pcall_native(vm, new_obj_cb, &r, &e)) {
    if (on_fail) on_fail(self);
    api->raise_value(vm, e);
    throw ExtFail{};  // pending 已登记；入口统一返回 PYL_UNDEF
  }
  return r.box;
}

static int alg_from_name(const char* s) {
  int i;
  for (i = 0; i < 6; i++)
    if (strcmp(s, ALG_NAMES[i]) == 0) return i;
  return -1;
}

static void hash_init(HashObj* h, int alg) {
  h->alg = alg;
  switch (alg) {
    case ALG_MD5: md5_init(&h->u.md5); break;
    case ALG_SHA1: sha1_init(&h->u.sha1); break;
    case ALG_SHA224: sha224_init(&h->u.sha256); break;
    case ALG_SHA256: sha256_init(&h->u.sha256); break;
    case ALG_SHA384: sha384_init(&h->u.sha512); break;
    default: sha512_init(&h->u.sha512); break;
  }
}

static void hash_update(HashObj* h, const void* data, size_t len) {
  switch (h->alg) {
    case ALG_MD5: md5_update(&h->u.md5, data, len); break;
    case ALG_SHA1: sha1_update(&h->u.sha1, data, len); break;
    case ALG_SHA224:
    case ALG_SHA256: sha256_update(&h->u.sha256, data, len); break;
    case ALG_SHA384:
    case ALG_SHA512: sha512_update(&h->u.sha512, data, len); break;
  }
}

static size_t hash_final(HashObj* h, unsigned char* out) {
  switch (h->alg) {
    case ALG_MD5: md5_final(&h->u.md5, out); break;
    case ALG_SHA1: sha1_final(&h->u.sha1, out); break;
    case ALG_SHA224: sha224_final(&h->u.sha256, out); break;
    case ALG_SHA256: sha256_final(&h->u.sha256, out); break;
    case ALG_SHA384: sha384_final(&h->u.sha512, out); break;
    default: sha512_final(&h->u.sha512, out); break;
  }
  return (size_t)ALG_DIGEST_SIZE[h->alg];
}

static pyl_value f_update(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                          int nargs, pyl_kw* kw, void* user) try {
  (void)ab;
  (void)kw;
  HashObj* h = (HashObj*)user;
  size_t n = 0;
  const void* p;
  // 参数个数/类型必须显式校验：缺参或 str/int 会被 bytes_data 报成 (NULL,0)，
  // 静默无操作产出错误摘要（且 memcpy(dst,NULL,0) 是 UB）。
  if (nargs < 1) {
    EXT_FAIL(api, vm, "update() takes exactly one argument");
  }
  if (api->type(vm, api->arg(vm, 0)) != PYL_T_BYTES) {
    EXT_FAIL(api, vm, "update() argument must be bytes-like");
  }
  p = api->bytes_data(vm, api->arg(vm, 0), &n);
  if (!p && n) {
    EXT_FAIL(api, vm, "update(): buffer unavailable");
  }
  if (n) hash_update(h, p, n);  // 空更新不触碰缓冲
  return PYL_NONE;
} catch (const ExtFail&) {
  return PYL_UNDEF;
} catch (const std::bad_alloc&) {
  return api->raise(vm, "_hashlib: out of memory");
}

static pyl_value f_digest(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                          int nargs, pyl_kw* kw, void* user) {
  (void)ab;
  (void)nargs;
  (void)kw;
  HashObj tmp = *(HashObj*)user;
  unsigned char out[64];
  size_t n = hash_final(&tmp, out);
  return api->new_bytes(vm, out, n);
}

static pyl_value f_hexdigest(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab;
  (void)nargs;
  (void)kw;
  static const char* hex = "0123456789abcdef";
  HashObj tmp = *(HashObj*)user;
  unsigned char out[64];
  char text[129];
  size_t n = hash_final(&tmp, out);
  size_t i;
  for (i = 0; i < n; i++) {
    text[i * 2] = hex[out[i] >> 4];
    text[i * 2 + 1] = hex[out[i] & 15];
  }
  text[n * 2] = '\0';
  return api->new_str(vm, text, n * 2);
}

static const pyl_obj_hooks* hooks_for(int alg);
static void h_free(void* self);

static pyl_value f_copy(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                        int nargs, pyl_kw* kw, void* user) try {
  (void)ab;
  (void)nargs;
  (void)kw;
  HashObj* src = (HashObj*)user;
  HashObj* dst = (HashObj*)malloc(sizeof(HashObj));
  if (!dst) {
    EXT_FAIL(api, vm, "_hashlib: out of memory");
  }
  *dst = *src;
  return new_object_protected(api, vm, hooks_for(dst->alg), dst, h_free);
} catch (const ExtFail&) {
  return PYL_UNDEF;
} catch (const std::bad_alloc&) {
  return api->raise(vm, "_hashlib: out of memory");
}

static pyl_value h_getattr(const pyl_ApiV1* api, pyl_vm* vm, void* self,
                           const char* name, int* err) {
  HashObj* h = (HashObj*)self;
  if (strcmp(name, "update") == 0) return api->new_function(vm, f_update, self);
  if (strcmp(name, "digest") == 0) return api->new_function(vm, f_digest, self);
  if (strcmp(name, "hexdigest") == 0) return api->new_function(vm, f_hexdigest, self);
  if (strcmp(name, "copy") == 0) return api->new_function(vm, f_copy, self);
  if (strcmp(name, "name") == 0)
    return api->new_str(vm, ALG_NAMES[h->alg], strlen(ALG_NAMES[h->alg]));
  if (strcmp(name, "digest_size") == 0)
    return api->new_int(vm, ALG_DIGEST_SIZE[h->alg]);
  if (strcmp(name, "block_size") == 0)
    return api->new_int(vm, ALG_BLOCK_SIZE[h->alg]);
  *err = 1;
  return PYL_NONE;
}

static void h_free(void* self) { free(self); }

/* setattr = NULL：只读类型（宿主写即 AttributeError） */
static const pyl_obj_hooks HOOKS[6] = {
    {sizeof(pyl_obj_hooks), "md5", h_getattr, NULL, h_free},
    {sizeof(pyl_obj_hooks), "sha1", h_getattr, NULL, h_free},
    {sizeof(pyl_obj_hooks), "sha224", h_getattr, NULL, h_free},
    {sizeof(pyl_obj_hooks), "sha256", h_getattr, NULL, h_free},
    {sizeof(pyl_obj_hooks), "sha384", h_getattr, NULL, h_free},
    {sizeof(pyl_obj_hooks), "sha512", h_getattr, NULL, h_free}};

static const pyl_obj_hooks* hooks_for(int alg) { return &HOOKS[alg]; }

static pyl_value f_new(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                       int nargs, pyl_kw* kw, void* user) try {
  (void)ab;
  (void)nargs;
  (void)kw;
  (void)user;
  size_t n = 0;
  const char* s = api->str_data(vm, api->arg(vm, 0), &n);
  char name[16];
  int alg;
  HashObj* h;
  if (!s || n >= sizeof(name) || (n > 0 && memchr(s, '\0', n) != NULL)) {
    EXT_FAIL(api, vm, "_hashlib: unsupported hash type");
  }
  memcpy(name, s, n);
  name[n] = '\0';
  alg = alg_from_name(name);
  if (alg < 0) {
    EXT_FAIL(api, vm, "_hashlib: unsupported hash type '%s'", name);
  }
  h = (HashObj*)malloc(sizeof(HashObj));
  if (!h) {
    EXT_FAIL(api, vm, "_hashlib: out of memory");
  }
  hash_init(h, alg);
  return new_object_protected(api, vm, hooks_for(alg), h, h_free);
} catch (const ExtFail&) {
  return PYL_UNDEF;
} catch (const std::bad_alloc&) {
  return api->raise(vm, "_hashlib: out of memory");
}

static pyl_value f_algorithms(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                              int nargs, pyl_kw* kw, void* user) {
  (void)ab;
  (void)nargs;
  (void)kw;
  (void)user;
  pyl_value list = api->new_list(vm);
  int i;
  for (i = 0; i < 6; i++)
    api->list_push(vm, list, api->new_str(vm, ALG_NAMES[i], strlen(ALG_NAMES[i])));
  return list;
}

extern "C" int pyl_abi_version(void) { return PYL_ABI_VERSION; }

extern "C" pyl_value pyl_module__hashlib(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                              int nargs, pyl_kw* kw, void* user) try {
  (void)ab;
  (void)nargs;
  (void)kw;
  (void)user;
  pyl_value m = api->new_module(vm, "_hashlib");
  api->module_set(vm, m, "new", api->new_function(vm, f_new, NULL));
  api->module_set(vm, m, "algorithms", api->new_function(vm, f_algorithms, NULL));
  return m;
} catch (const ExtFail&) {
  return PYL_UNDEF;  // pending 已由 EXT_FAIL / raise_value 登记
} catch (const std::bad_alloc&) {
  return api->raise(vm, "_hashlib: out of memory");
} catch (...) {
  return api->raise(vm, "_hashlib: C++ exception escaped plugin entry");
}

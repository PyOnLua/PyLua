// testext.c — loadlib 测试插件（v0.12）：suite 272（显式路径）与 tests/ext 门禁
//（import 自动集成）共用。纯 C、只含公共 ABI 头——与宿主零符号耦合。
// 覆盖面：值往返（int/float/str/bytes/list/dict）、kwargs、truth/len、
// getitem/setitem/getattr/setattr、pcall 回调、主动 raise、T_PLUGIN 对象
//（attr 分发/只读/GC free 钩子计数）、pin 协议正确模式 + GC churn。
// 构建：build.sh / CMakeLists 的 testext 目标 → build/testext.pil。
#include "host/pylua_ext.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

// 可选 ABI 版本探测符号（宿主加载时校验；未导出视为 v1）
int pyl_abi_version(void) { return PYL_ABI_VERSION; }

// ---------------- 值往返 ----------------
static pyl_value f_add(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                       int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) {
    if (nargs != 2) api->raise(vm, "add expects 2 args");
    return PYL_UNDEF;
  }
  int ok1 = 0, ok2 = 0;
  long long a = api->as_int(vm, api->arg(vm, 0), &ok1);
  double b = api->as_float(vm, api->arg(vm, 1), &ok2);
  if (!ok1 || !ok2) {
    if (!ok1 || !ok2) api->raise(vm, "add expects numbers");
    return PYL_UNDEF;
  }
  return api->new_int(vm, (long long)(a + b));
}

static pyl_value f_greet(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                         int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "greet expects 1 arg");
    return PYL_UNDEF;
  }
  size_t n = 0;
  const char* name = api->str_data(vm, api->arg(vm, 0), &n);
  if (!name || n > 200) {
    if (!name || n > 200) api->raise(vm, "greet expects a short str");
    return PYL_UNDEF;
  }
  char buf[256];  // str 拼接标准做法：C buffer + 一次 new_str（非 api 能力）
  int w = snprintf(buf, sizeof buf, "hello, %.*s!", (int)n, name);
  return api->new_str(vm, buf, (size_t)w);
}

static pyl_value f_sum_bytes(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "sum_bytes expects 1 arg");
    return PYL_UNDEF;
  }
  size_t n = 0;
  const unsigned char* p = (const unsigned char*)api->bytes_data(vm, api->arg(vm, 0), &n);
  if (!p) {
    if (!p) api->raise(vm, "sum_bytes expects bytes");
    return PYL_UNDEF;
  }
  long long s = 0;
  for (size_t i = 0; i < n; i++) s += p[i];
  return api->new_int(vm, s);
}

static pyl_value f_make_list(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  int ok = 0;
  long long n = api->as_int(vm, api->arg(vm, 0), &ok);
  if (!ok || n < 0 || n > 100000) {
    if (!ok || n < 0 || n > 100000) api->raise(vm, "make_list expects 0..100000");
    return PYL_UNDEF;
  }
  pyl_value l = api->new_list(vm);
  for (long long i = 0; i < n; i++)
    api->list_push(vm, l, api->new_int(vm, i));
  return l;
}

static pyl_value f_kwtag(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                         int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  pyl_value name = api->kwarg(vm, "name");
  pyl_value val = api->kwarg(vm, "val");
  if (name == PYL_UNDEF) name = api->new_str(vm, "default", 7);
  if (val == PYL_UNDEF) val = api->new_int(vm, -1);
  pyl_value d = api->new_dict(vm);
  api->dict_set(vm, d, name, val);
  return d;
}

// ---------------- 判定 / 下标 / 属性 / 调用 ----------------
static pyl_value f_truthy(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                          int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "truthy expects 1 arg");
    return PYL_UNDEF;
  }
  int err = 0;
  int t = api->truth(vm, api->arg(vm, 0), &err);
  if (err) {
    if (err) api->raise(vm, "truthy: __bool__ raised");
    return PYL_UNDEF;
  }
  return t ? PYL_TRUE : PYL_FALSE;
}

static pyl_value f_length(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                          int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "length expects 1 arg");
    return PYL_UNDEF;
  }
  int err = 0;
  int64_t n = api->len(vm, api->arg(vm, 0), &err);
  if (err) {
    if (err) api->raise(vm, "length: no len()");
    return PYL_UNDEF;
  }
  return api->new_int(vm, (long long)n);
}

static pyl_value f_get_at(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                          int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) {
    if (nargs != 2) api->raise(vm, "get_at expects 2 args");
    return PYL_UNDEF;
  }
  int err = 0;
  pyl_value out = api->getitem(vm, api->arg(vm, 0), api->arg(vm, 1), &err);
  return err ? PYL_NONE : out;  // err 统一映射 None（门禁脚本断言两态）
}

static pyl_value f_set_at(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                          int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 3) {
    if (nargs != 3) api->raise(vm, "set_at expects 3 args");
    return PYL_UNDEF;
  }
  int err = 0;
  api->setitem(vm, api->arg(vm, 0), api->arg(vm, 1), api->arg(vm, 2), &err);
  return err ? PYL_FALSE : PYL_TRUE;
}

static pyl_value f_fetch(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                         int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) {
    if (nargs != 2) api->raise(vm, "fetch expects 2 args");
    return PYL_UNDEF;
  }
  size_t n = 0;
  const char* name = api->str_data(vm, api->arg(vm, 1), &n);
  if (!name || n >= 128) {
    if (!name || n >= 128) api->raise(vm, "fetch expects short name");
    return PYL_UNDEF;
  }
  char buf[128];
  memcpy(buf, name, n);
  buf[n] = 0;  // getattr 收 C 串（str_data 非 NUL 结尾——拷贝定界）
  int err = 0;
  pyl_value out = api->getattr(vm, api->arg(vm, 0), buf, &err);
  return err ? PYL_NONE : out;
}

static pyl_value f_write_attr(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                              int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 3) {
    if (nargs != 3) api->raise(vm, "write_attr expects 3 args");
    return PYL_UNDEF;
  }
  size_t n = 0;
  const char* name = api->str_data(vm, api->arg(vm, 1), &n);
  if (!name || n >= 128) {
    if (!name || n >= 128) api->raise(vm, "write_attr expects short name");
    return PYL_UNDEF;
  }
  char buf[128];
  memcpy(buf, name, n);
  buf[n] = 0;
  int err = 0;
  api->setattr(vm, api->arg(vm, 0), buf, api->arg(vm, 2), &err);
  return err ? PYL_FALSE : PYL_TRUE;
}

static pyl_value f_call_fn(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                           int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) {
    if (nargs != 2) api->raise(vm, "call_fn expects 2 args");
    return PYL_UNDEF;
  }
  pyl_value args[1];
  args[0] = api->arg(vm, 1);
  int err = 0;
  pyl_value out = api->pcall(vm, api->arg(vm, 0), args, 1, &err);
  return err ? PYL_NONE : out;  // 异常吞掉映射 None（保护式演示）
}

static pyl_value f_raise_demo(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                              int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  api->raise(vm, "boom from plugin");  // v9：登记 pending 后返回
  return PYL_UNDEF;
  return PYL_NONE;  // 不可达
}

// 审核报告致命 31 回归：pcall 调起的回调里经 raise_demo 抛错之后，本函数自己的实参 /
// 关键字实参必须仍按本帧读取（ext_trampoline 加本地落点之前，vm.ext_* 残留着内层
// raise_demo 那一帧的值：位置实参读到已清的栈槽、关键字实参读不到）。
// 返回 [err, 第 2 个位置实参, 关键字 k, 位置实参数]
static pyl_value f_probe_after_error(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                     int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) {
    if (nargs != 2) api->raise(vm, "probe_after_error expects 2 args");
    return PYL_UNDEF;
  }
  pyl_value args[1];
  args[0] = api->arg(vm, 1);
  int err = 0;
  api->pcall(vm, api->arg(vm, 0), args, 1, &err);  // 回调内 raise → err=1
  pyl_value out = api->new_list(vm);
  pyl_value kv = api->kwarg(vm, "k");
  api->list_push(vm, out, api->new_int(vm, err));
  api->list_push(vm, out, api->arg(vm, 1));
  api->list_push(vm, out, kv == PYL_UNDEF ? PYL_NONE : kv);
  api->list_push(vm, out, api->new_int(vm, api->nargs(vm)));
  return out;
}

// 审核报告高危 35 回归①：api->typeof 对装盒的整数（超出 48 位、bigint）须报 PYL_T_INT
static pyl_value f_typeof_of(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "typeof_of expects 1 arg");
    return PYL_UNDEF;
  }
  return api->new_int(vm, api->type(vm, api->arg(vm, 0)));
}

// 审核报告高危 35 回归②：err 是入出参——失败一次之后，同一个变量在成功路径上必须被清零。
// 返回 err_after_getattr * 10 + err_after_getitem（期望 0）
static pyl_value f_err_reuse(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) {
    if (nargs != 2) api->raise(vm, "err_reuse expects 2 args");
    return PYL_UNDEF;
  }
  pyl_value obj = api->arg(vm, 0);
  pyl_value seq = api->arg(vm, 1);
  int err = 0;
  api->getattr(vm, obj, "no_such_attr_zzz", &err);  // 失败：err = 1
  api->getattr(vm, obj, "x", &err);                 // 成功：err 须回到 0
  int e1 = err;
  err = 0;
  api->getitem(vm, seq, api->new_int(vm, 999), &err);  // 失败：err = 1
  api->getitem(vm, seq, api->new_int(vm, 0), &err);    // 成功：err 须回到 0
  return api->new_int(vm, e1 * 10 + err);
}

// ---------------- T_PLUGIN 对象（Counter）----------------
typedef struct {
  long long n;
} Counter;

static long long g_created = 0, g_freed = 0;

static pyl_value c_add(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                       int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw;
  Counter* c = (Counter*)user;  // new_function 登记的 user 原样回传（= self）
  long long d = 1;
  if (nargs >= 1) {
    int ok = 0;
    d = api->as_int(vm, api->arg(vm, 0), &ok);
    if (!ok) d = 1;
  }
  c->n += d;
  return api->new_int(vm, c->n);
}

static pyl_value counter_getattr(const pyl_ApiV1* api, pyl_vm* vm, void* self,
                                 const char* name, int* err) {
  Counter* c = (Counter*)self;
  if (strcmp(name, "add") == 0) return api->new_function(vm, c_add, self);
  if (strcmp(name, "value") == 0) return api->new_int(vm, c->n);
  *err = 1;  // → 脚本层 AttributeError
  return PYL_NONE;
}

static void counter_free(void* self) {  // GC sweep 期：只许释放自身，禁碰 VM
  g_freed++;
  free(self);
}

static const pyl_obj_hooks g_counter_hooks = {
    PYL_OBJ_HOOKS_V4_SIZE,  // 显式冻结 v4 尺寸：属性只读、无协议、无 mark（v5 兼容门禁）
    "Counter",
    counter_getattr,
    NULL,  // setattr = NULL → 只读类型（脚本 c.x = 1 报 AttributeError）
    counter_free,
};

static pyl_value f_make(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                        int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  Counter* c = (Counter*)malloc(sizeof(Counter));
  if (!c) {
    if (!c) api->raise(vm, "make: out of memory");
    return PYL_UNDEF;
  }
  c->n = 0;
  g_created++;
  return api->new_object(vm, &g_counter_hooks, c);
}

static pyl_value f_stats(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                         int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  pyl_value l = api->new_list(vm);
  api->list_push(vm, l, api->new_int(vm, g_created));
  api->list_push(vm, l, api->new_int(vm, g_freed));
  return l;
}

// ---------------- GC churn（正确模式示范）----------------
static pyl_value f_churn(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                         int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  int ok = 0;
  long long n = api->as_int(vm, api->arg(vm, 0), &ok);
  if (!ok || n < 0 || n > 200000) {
    if (!ok || n < 0 || n > 200000) api->raise(vm, "churn expects 0..200000");
    return PYL_UNDEF;
  }
  long long total = 0;
  for (long long i = 0; i < n; i++) {
    pyl_value l = api->new_list(vm);  // 句柄本身是根：跨 new_str/new_int 分配点持有无需额外操作
    char buf[32];
    int w = snprintf(buf, sizeof buf, "item-%lld", i);
    api->list_push(vm, l, api->new_str(vm, buf, (size_t)w));
    api->list_push(vm, l, api->new_int(vm, i * 3));
    int err = 0;
    total += api->len(vm, l, &err);
  }
  return api->new_int(vm, total);
}

// ---------------- v2 槽回归（2026-11-23 ctypes 轮）----------------
static pyl_value f_u64_max(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                           int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  return api->new_int_u64(vm, 0xFFFFFFFFFFFFFFFFull);  // 超域升 bigint
}

static pyl_value f_u64_bits(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                            int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "u64_bits expects 1 arg");
    return PYL_UNDEF;
  }
  int ok = 0;
  long long lo = api->as_int(vm, api->arg(vm, 0), &ok);
  if (!ok || lo < 0 || lo > 0xFFFFFFFFll) {
    if (!ok || lo < 0 || lo > 0xFFFFFFFFll) api->raise(vm, "u64_bits expects uint32 payload");
    return PYL_UNDEF;
  }
  return api->new_int_u64(vm, 0x8000000000000000ull | (uint64_t)(uint32_t)lo);
}

static pyl_value f_as_int_ok(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "as_int_ok expects 1 arg");
    return PYL_UNDEF;
  }
  int ok = 0;
  api->as_int(vm, api->arg(vm, 0), &ok);  // bigint 超域应 ok=0（契约复核）
  return ok ? PYL_TRUE : PYL_FALSE;
}

static pyl_value f_raise_value(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                               int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "raise_value expects 1 arg");
    return PYL_UNDEF;
  }
  api->raise_value(vm, api->arg(vm, 0));  // v2：抛既有异常对象（v9 起非抛出）
  return PYL_UNDEF;
  return PYL_NONE;  // 不可达
}

static pyl_value f_u64_echo(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                            int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "u64_echo expects 1 arg");
    return PYL_UNDEF;
  }
  int ok = 0;
  uint64_t u = api->as_int_u64(vm, api->arg(vm, 0), &ok);  // v2：bigint 正域读回
  if (!ok) {
    if (!ok) api->raise(vm, "u64_echo: not a u64 value");
    return PYL_UNDEF;
  }
  return api->new_int_u64(vm, u ^ 0x5A5A5A5A5A5A5A5Aull);
}

// ---------------- v5 槽回归（2026-12-04 ABI v5 轮） ----------------
static pyl_value f_v5_abi(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                          pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  return api->new_int(vm, PYL_ABI_VERSION);
}

static pyl_value f_v5_tuple(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                            pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  pyl_value items[3];
  items[0] = api->new_int(vm, 1);
  items[1] = api->new_str(vm, "two", 3);
  items[2] = api->new_float(3.5);
  return api->new_tuple(vm, items, 3);
}

static pyl_value f_v5_set(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                          pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) {
    if (nargs != 2) api->raise(vm, "v5_set expects (items, frozen)");
    return PYL_UNDEF;
  }
  pyl_value items = api->arg(vm, 0);
  int ok = 0;
  long long frozen = api->as_int(vm, api->arg(vm, 1), &ok);
  if (!ok) frozen = 0;
  int err = 0;
  int64_t n = api->len(vm, items, &err);
  if (err || n < 0 || n > 100000) {
    if (err || n < 0 || n > 100000) api->raise(vm, "v5_set expects a sequence");
    return PYL_UNDEF;
  }
  pyl_value* vals = (pyl_value*)malloc(sizeof(pyl_value) * (size_t)(n ? n : 1));
  if (!vals) {
    if (!vals) api->raise(vm, "v5_set: out of memory");
    return PYL_UNDEF;
  }
  for (int64_t i = 0; i < n; i++) {
    int e2 = 0;
    vals[i] = api->getitem(vm, items, api->new_int(vm, i), &e2);
    if (e2) { free(vals); api->raise(vm, "v5_set: bad sequence"); }
  }
  pyl_value r = api->new_set(vm, vals, (uint32_t)n, (int)frozen);
  free(vals);  // new_set 已消费（宿主 staging list 保活）
  return r;
}

// module/cls/msg 从脚本实参拷贝到 C 缓冲（str_data 非 NUL 结尾契约）
static void copy_arg_str(const pyl_ApiV1* api, pyl_vm* vm, int i, char* buf, size_t cap) {
  buf[0] = 0;
  size_t n = 0;
  const char* s = api->str_data(vm, api->arg(vm, i), &n);
  if (!s) return;
  if (n >= cap) n = cap - 1;
  memcpy(buf, s, n);
  buf[n] = 0;
}

static pyl_value f_v5_exception(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                                pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 3) {
    if (nargs != 3) api->raise(vm, "v5_exception expects (module, cls, msg)");
    return PYL_UNDEF;
  }
  char mod[64], cls[64], msg[256];
  copy_arg_str(api, vm, 0, mod, sizeof mod);
  copy_arg_str(api, vm, 1, cls, sizeof cls);
  copy_arg_str(api, vm, 2, msg, sizeof msg);
  int err = 0;
  pyl_value e = api->new_exception(vm, mod, cls, msg, &err);
  if (err) return PYL_NONE;
  return e;
}

static pyl_value f_v5_raise(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                            pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 3) {
    if (nargs != 3) api->raise(vm, "v5_raise expects (module, cls, msg)");
    return PYL_UNDEF;
  }
  char mod[64], cls[64], msg[256];
  copy_arg_str(api, vm, 0, mod, sizeof mod);
  copy_arg_str(api, vm, 1, cls, sizeof cls);
  copy_arg_str(api, vm, 2, msg, sizeof msg);
  api->raise_exception(vm, mod, cls, msg);  // v9：登记 pending 后返回
  return PYL_UNDEF;
  return PYL_NONE;
}

static pyl_value f_v5_barrier(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                              pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "v5_barrier expects 1 arg");
    return PYL_UNDEF;
  }
  api->barrier(vm, api->arg(vm, 0));
  return PYL_NONE;
}

// v5 迭代槽：getiter / iternext（保护式）。返回 sum*1000 + 元素数；不可迭代返回 -1。
static pyl_value f_v5_iter_count(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                                 pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "v5_iter_count expects 1 arg");
    return PYL_UNDEF;
  }
  int err = 0;
  pyl_value it = api->getiter(vm, api->arg(vm, 0), &err);
  if (err) return api->new_int(vm, -1);
  long long sum = 0, n = 0;
  for (;;) {
    pyl_value v = PYL_NONE;
    err = 0;
    int r = api->iternext(vm, it, &v, &err);
    if (r < 0) {  // 迭代出错：重抛
      api->raise_value(vm, v);
      return PYL_UNDEF;
    }
    if (r == 0) break;
    n++;
    int ok = 0;
    long long x = api->as_int(vm, v, &ok);
    if (ok) sum += x;
  }
  return api->new_int(vm, sum * 1000 + n);
}

// iternext 的错误返回形态（-1 + err + 异常对象）：本函数吞掉错误返回布尔，
// 验证"保护式"契约不依赖 raise。
static pyl_value f_v5_iter_errok(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                                 pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "v5_iter_errok expects 1 arg");
    return PYL_UNDEF;
  }
  int err = 0;
  pyl_value it = api->getiter(vm, api->arg(vm, 0), &err);
  if (err) return PYL_FALSE;
  pyl_value v = PYL_NONE;
  int r = 1;
  for (int step = 0; step < 10000 && r == 1; step++) {
    err = 0;
    r = api->iternext(vm, it, &v, &err);
  }
  return (r < 0 && err) ? PYL_TRUE : PYL_FALSE;
}

// --- 协议对象 Seq：len/getitem/contains/iter(自身)/next ---
typedef struct { long long pos; } Seq;

static void seq_free(void* self) { free(self); }
static int64_t seq_len(const pyl_ApiV1* api, pyl_vm* vm, void* self, int* err) {
  (void)api; (void)vm; (void)self;
  *err = 0;
  return 3;
}
static pyl_value seq_getitem(const pyl_ApiV1* api, pyl_vm* vm, void* self,
                             pyl_value key, int* err) {
  (void)self;
  int ok = 0;
  long long i = api->as_int(vm, key, &ok);
  if (!ok || i < 0 || i > 2) { *err = 1; return PYL_NONE; }
  return api->new_int(vm, i);
}
static int seq_contains(const pyl_ApiV1* api, pyl_vm* vm, void* self, pyl_value item,
                        int* err) {
  (void)self;
  int ok = 0;
  long long i = api->as_int(vm, item, &ok);
  *err = 0;
  return ok && i == 2;
}
static int seq_iter(const pyl_ApiV1* api, pyl_vm* vm, void* self, pyl_value* out) {
  (void)api; (void)vm; (void)self;
  *out = PYL_UNDEF;  // 自身即迭代器
  return 1;
}
static int seq_next(const pyl_ApiV1* api, pyl_vm* vm, void* self, pyl_value* out) {
  Seq* s = (Seq*)self;
  if (s->pos >= 3) return 0;
  *out = api->new_int(vm, s->pos++);
  return 1;
}
static const pyl_obj_hooks g_seq_hooks = {
    sizeof(g_seq_hooks), "v5.Seq",
    NULL, NULL, seq_free,
    PYL_OBJ_ALLOW_ATTRS, 0, NULL,
    seq_iter, seq_next, seq_len, seq_getitem, seq_contains, NULL, NULL,
};

static pyl_value f_v5_seq(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                          pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  Seq* s = (Seq*)malloc(sizeof(Seq));
  if (!s) {
    if (!s) api->raise(vm, "v5_seq: out of memory");
    return PYL_UNDEF;
  }
  s->pos = 0;
  return api->new_object(vm, &g_seq_hooks, s);
}

// --- 可调用对象 Calc：call 钩子 + repr 钩子 ---
typedef struct { long long base; } Calc;

static void calc_free(void* self) { free(self); }
static pyl_value calc_call(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                           pyl_kw* kw, void* self) {
  (void)ab; (void)kw;
  Calc* c = (Calc*)self;
  long long s = c->base;
  for (int i = 0; i < nargs; i++) {
    int ok = 0;
    long long v = api->as_int(vm, api->arg(vm, i), &ok);
    if (!ok) {
      api->raise_exception(vm, "builtins", "TypeError", "calc expects int args");
      return PYL_UNDEF;
    }
    s += v;
  }
  // call 钩子内 kwarg 读取（宿主调用期设置 ext_kw）
  pyl_value extra = api->kwarg(vm, "extra");
  if (extra != PYL_UNDEF) {
    int ok = 0;
    long long ev = api->as_int(vm, extra, &ok);
    if (!ok) {
      api->raise_exception(vm, "builtins", "TypeError", "calc extra= expects int");
      return PYL_UNDEF;
    }
    s += ev;
  }
  return api->new_int(vm, s);
}
static pyl_value calc_repr(const pyl_ApiV1* api, pyl_vm* vm, void* self, int* err) {
  (void)self;
  *err = 0;
  return api->new_str(vm, "<calc>", 6);
}
static const pyl_obj_hooks g_calc_hooks = {
    sizeof(g_calc_hooks), "v5.Calc",
    NULL, NULL, calc_free,
    0, 0, NULL,
    NULL, NULL, NULL, NULL, NULL, calc_call, calc_repr,
};

static pyl_value f_v5_calc(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                           pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  int ok = 0;
  long long base = 0;
  if (nargs >= 1) base = api->as_int(vm, api->arg(vm, 0), &ok);
  Calc* c = (Calc*)malloc(sizeof(Calc));
  if (!c) {
    if (!c) api->raise(vm, "v5_calc: out of memory");
    return PYL_UNDEF;
  }
  c->base = ok ? base : 0;
  return api->new_object(vm, &g_calc_hooks, c);
}

// --- 属性对象 AttrBox：ALLOW_ATTRS + setattr 三态（0/-1/其它） ---
typedef struct { long long native; } AttrBox;

static void attrs_free(void* self) { free(self); }
static pyl_value attrs_getattr(const pyl_ApiV1* api, pyl_vm* vm, void* self,
                               const char* name, int* err) {
  AttrBox* a = (AttrBox*)self;
  if (strcmp(name, "native_val") == 0) return api->new_int(vm, a->native);
  *err = 1;
  return PYL_NONE;
}
static int attrs_setattr(const pyl_ApiV1* api, pyl_vm* vm, void* self, const char* name,
                         pyl_value v) {
  AttrBox* a = (AttrBox*)self;
  if (strcmp(name, "native_set") == 0) {
    int ok = 0;
    a->native = api->as_int(vm, v, &ok);
    return 0;  // 钩子已处理
  }
  if (strcmp(name, "locked") == 0) return 1;  // → AttributeError
  return -1;                                  // 回落脚本属性字典
}
static const pyl_obj_hooks g_attrs_hooks = {
    sizeof(g_attrs_hooks), "v5.Attr",
    attrs_getattr, attrs_setattr, attrs_free,
    PYL_OBJ_ALLOW_ATTRS, 0, NULL,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL,
};

static pyl_value f_v5_attrs(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                            pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  AttrBox* a = (AttrBox*)malloc(sizeof(AttrBox));
  if (!a) {
    if (!a) api->raise(vm, "v5_attrs: out of memory");
    return PYL_UNDEF;
  }
  a->native = 7;
  return api->new_object(vm, &g_attrs_hooks, a);
}

// --- mark 对象 MarkBox：self 持脚本值（mark 枚举 + barrier 写屏障） ---
typedef struct {
  pyl_value held;
  int has;
  const pyl_ApiV1* api;
  pyl_vm* vm;
} MarkBox;

static long long g_mark_created = 0, g_mark_freed = 0;
static void markbox_free(void* self) {
  MarkBox* m = (MarkBox*)self;
  if (m->has && m->api) m->api->handle_release(m->vm, m->held);
  g_mark_freed++;
  free(self);
}
static pyl_value markbox_set(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                             pyl_kw* kw, void* user) {
  (void)ab; (void)kw;
  MarkBox* m = (MarkBox*)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "markbox.set expects 1 arg");
    return PYL_UNDEF;
  }
  if (m->has && m->api) m->api->handle_release(m->vm, m->held);  // 覆盖前释放旧持久句柄
  m->held = api->arg(vm, 0);
  m->has = 1;
  m->api = api;
  m->vm = vm;
  api->handle_retain_slot(vm, &m->held);  // 跨调用保存：临时句柄升级为持久句柄
  return PYL_NONE;
}
static pyl_value markbox_get(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                             pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw;
  MarkBox* m = (MarkBox*)user;
  return m->has ? m->held : PYL_NONE;
}
static pyl_value markbox_getattr(const pyl_ApiV1* api, pyl_vm* vm, void* self,
                                 const char* name, int* err) {
  if (strcmp(name, "set") == 0) return api->new_function(vm, markbox_set, self);
  if (strcmp(name, "get") == 0) return api->new_function(vm, markbox_get, self);
  *err = 1;
  return PYL_NONE;
}
static const pyl_obj_hooks g_mark_hooks = {
    sizeof(g_mark_hooks), "v5.Mark",
    markbox_getattr, NULL, markbox_free,
    0, 0, NULL,
    NULL, NULL, NULL, NULL, NULL, NULL, NULL,
};

static pyl_value f_v5_mark(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                           pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  MarkBox* m = (MarkBox*)malloc(sizeof(MarkBox));
  if (!m) {
    if (!m) api->raise(vm, "v5_mark: out of memory");
    return PYL_UNDEF;
  }
  m->held = PYL_NONE;
  m->has = 0;
  m->api = NULL;
  m->vm = NULL;
  g_mark_created++;
  return api->new_object(vm, &g_mark_hooks, m);
}
static pyl_value f_v5_mark_stats(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab, int nargs,
                                 pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  pyl_value l = api->new_list(vm);
  api->list_push(vm, l, api->new_int(vm, g_mark_created));
  api->list_push(vm, l, api->new_int(vm, g_mark_freed));
  return l;
}

// ---------------- ABI v6（2026-12-05）：asyncio 事件桥 + 通用槽 ----------------
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#include <unistd.h>
#endif

// 16 个 v6 槽的非空计数（宿主旧版本会越界——本门禁只在 v6 宿主运行）
static pyl_value f_v6_slots(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                            int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  int n = 0;
  n += api->aio_watch != NULL;
  n += api->aio_unwatch != NULL;
  n += api->aio_warm != NULL;
  n += api->aio_wake != NULL;
  n += api->aio_wake_ref != NULL;
  n += api->aio_wake_unref != NULL;
  n += api->aio_post != NULL;
  n += api->aio_running != NULL;
  n += api->self_value != NULL;
  n += api->find_global != NULL;
  n += api->pcall_kw != NULL;
  n += api->kwargs != NULL;
  n += api->repr_value != NULL;
  n += api->isinstance != NULL;
  n += api->plugin_self != NULL;
  n += api->type_name != NULL;
  n += api->aio_watch_cb != NULL;
  return api->new_int(vm, n);
}

static pyl_value f_v6_watch(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                            int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 3) {
    if (nargs != 3) api->raise(vm, "v6_watch expects (fd, mask, token)");
    return PYL_UNDEF;
  }
  int o1 = 0, o2 = 0, o3 = 0;
  long long fd = api->as_int(vm, api->arg(vm, 0), &o1);
  long long mask = api->as_int(vm, api->arg(vm, 1), &o2);
  long long tok = api->as_int(vm, api->arg(vm, 2), &o3);
  if (!o1 || !o2 || !o3) {
    if (!o1 || !o2 || !o3) api->raise(vm, "v6_watch: int args required");
    return PYL_UNDEF;
  }
  return api->new_int(vm, api->aio_watch(vm, NULL, (intptr_t)fd, (uint32_t)mask, tok, 0));
}

static pyl_value f_v6_watch_flags(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                  int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 4) {
    if (nargs != 4) api->raise(vm, "v6_watch_flags expects (fd, mask, token, flags)");
    return PYL_UNDEF;
  }
  int o1 = 0, o2 = 0, o3 = 0, o4 = 0;
  long long fd = api->as_int(vm, api->arg(vm, 0), &o1);
  long long mask = api->as_int(vm, api->arg(vm, 1), &o2);
  long long tok = api->as_int(vm, api->arg(vm, 2), &o3);
  long long fl = api->as_int(vm, api->arg(vm, 3), &o4);
  if (!o1 || !o2 || !o3 || !o4) {
    if (!o1 || !o2 || !o3 || !o4) api->raise(vm, "v6_watch_flags: int args required");
    return PYL_UNDEF;
  }
  return api->new_int(vm, api->aio_watch(vm, NULL, (intptr_t)fd, (uint32_t)mask, tok, (uint32_t)fl));
}

static pyl_value f_v6_unwatch(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                              int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 3) {
    if (nargs != 3) api->raise(vm, "v6_unwatch expects (fd, mask, token)");
    return PYL_UNDEF;
  }
  int o1 = 0, o2 = 0, o3 = 0;
  long long fd = api->as_int(vm, api->arg(vm, 0), &o1);
  long long mask = api->as_int(vm, api->arg(vm, 1), &o2);
  long long tok = api->as_int(vm, api->arg(vm, 2), &o3);
  if (!o1 || !o2 || !o3) {
    if (!o1 || !o2 || !o3) api->raise(vm, "v6_unwatch: int args required");
    return PYL_UNDEF;
  }
  return api->new_int(vm, api->aio_unwatch(vm, NULL, (intptr_t)fd, (uint32_t)mask, tok));
}

// --- SelfBox：self_value / plugin_self 的取值面 ---
typedef struct { int dummy; } SelfBox;

static void selfbox_free(void* self) { free(self); }
static pyl_value selfbox_getattr(const pyl_ApiV1* api, pyl_vm* vm, void* self,
                                 const char* name, int* err) {
  (void)self;
  if (strcmp(name, "me") == 0) return api->self_value(vm);
  if (strcmp(name, "tag") == 0) return api->new_str(vm, "selfbox", 7);
  *err = 1;
  return PYL_NONE;
}
static const pyl_obj_hooks g_selfbox_hooks = {
    sizeof(g_selfbox_hooks), "v6.SelfBox", selfbox_getattr, NULL, selfbox_free,
    0, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
};

static pyl_value f_v6_selfbox(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                              int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  SelfBox* b = (SelfBox*)malloc(sizeof(SelfBox));
  if (!b) {
    if (!b) api->raise(vm, "v6_selfbox: out of memory");
    return PYL_UNDEF;
  }
  return api->new_object(vm, &g_selfbox_hooks, b);
}
static pyl_value f_v6_self_outside(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                   int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  return api->self_value(vm);
}
static pyl_value f_v6_is_mine(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                              int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "v6_is_mine expects 1 arg");
    return PYL_UNDEF;
  }
  void* out = NULL;
  int rc = api->plugin_self(vm, api->arg(vm, 0), &g_selfbox_hooks, &out);
  return rc && out ? PYL_TRUE : PYL_FALSE;
}

static pyl_value f_v6_find(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                           int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) {
    if (nargs != 2) api->raise(vm, "v6_find expects (module, name)");
    return PYL_UNDEF;
  }
  size_t mn = 0, nn = 0;
  const char* m = api->str_data(vm, api->arg(vm, 0), &mn);
  size_t nn2 = 0;
  const char* n = api->str_data(vm, api->arg(vm, 1), &nn2);
  (void)nn;
  if (!m || !n) {
    if (!m || !n) api->raise(vm, "v6_find expects str args");
    return PYL_UNDEF;
  }
  char mod[128], name[128];
  if (mn >= sizeof mod || nn2 >= sizeof name) {
    if (mn >= sizeof mod || nn2 >= sizeof name) api->raise(vm, "v6_find: name too long");
    return PYL_UNDEF;
  }
  memcpy(mod, m, mn); mod[mn] = 0;
  memcpy(name, n, nn2); name[nn2] = 0;
  int err = 0;
  pyl_value v = api->find_global(vm, mod, name, &err);
  return err ? PYL_NONE : v;
}

static pyl_value f_v6_kwargs(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  return api->kwargs(vm);
}

static pyl_value f_v6_call_kw(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                              int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) {
    if (nargs != 2) api->raise(vm, "v6_call_kw expects (fn, kwdict)");
    return PYL_UNDEF;
  }
  int err = 0;
  pyl_value r = api->pcall_kw(vm, api->arg(vm, 0), NULL, 0, api->arg(vm, 1), &err);
  if (err) return r;  // 异常对象照原样回给脚本（测试只走成功分支）
  return r;
}

static pyl_value f_v6_repr(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                           int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "v6_repr expects 1 arg");
    return PYL_UNDEF;
  }
  int err = 0;
  pyl_value r = api->repr_value(vm, api->arg(vm, 0), &err);
  if (err) return api->new_str(vm, "<err>", 5);
  return r;
}

static pyl_value f_v6_isinstance(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                 int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) {
    if (nargs != 2) api->raise(vm, "v6_isinstance expects (value, cls)");
    return PYL_UNDEF;
  }
  int err = 0;
  int rc = api->isinstance(vm, api->arg(vm, 0), api->arg(vm, 1), &err);
  if (err) {
    if (err) api->raise(vm, "isinstance failed");
    return PYL_UNDEF;
  }
  return rc ? PYL_TRUE : PYL_FALSE;
}

static pyl_value f_v6_type_name(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "v6_type_name expects 1 arg");
    return PYL_UNDEF;
  }
  const char* n = api->type_name(vm, api->arg(vm, 0));
  if (!n) n = "?";
  return api->new_str(vm, n, strlen(n));
}

// --- PostProbe：跨线程 aio_post + aio_wake（完成回调在循环线程执行）；
//     同对象兼作 aio_watch_cb 的就绪回调载体 ---
typedef struct {
  pyl_value cb;
  int has;  // cb 有效（持久句柄）
  int posts;
  int fires;
  const pyl_ApiV1* api;
  pyl_vm* vm;
} PostProbe;

// 就绪回调（循环线程）：arg(0) = token
static pyl_value watch_fire_cb(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                               int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw;
  PostProbe* p = (PostProbe*)user;
  p->fires++;
  if (p->has) {
    int err = 0;
    pyl_value tok = nargs > 0 ? api->arg(vm, 0) : PYL_NONE;
    api->pcall(vm, p->cb, &tok, 1, &err);
  }
  return PYL_NONE;
}

static pyl_value post_cb(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                         int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw;
  PostProbe* p = (PostProbe*)user;
  p->posts++;
  if (p->has) {
    int err = 0;
    pyl_value arg = PYL_TRUE;
    api->pcall(vm, p->cb, &arg, 1, &err);
  }
  return PYL_NONE;
}

typedef struct {
  const pyl_ApiV1* api;
  void* handle;
  PostProbe* owner;
  int delay_ms;
} PostJob;

#ifdef _WIN32
static DWORD WINAPI post_job_main(LPVOID arg) {
#else
static void* post_job_main(void* arg) {
#endif
  PostJob* j = (PostJob*)arg;
#ifdef _WIN32
  Sleep((DWORD)j->delay_ms);
  j->api->aio_post(j->handle, j->owner, post_cb, j->owner, PYL_NONE, 0);
  j->api->aio_wake_unref(j->handle);
  free(j);
  return 0;
#else
  usleep((useconds_t)j->delay_ms * 1000);
  j->api->aio_post(j->handle, j->owner, post_cb, j->owner, PYL_NONE, 0);
  j->api->aio_wake_unref(j->handle);
  free(j);
  return NULL;
#endif
}

static void postprobe_free(void* self) {  // 排队回调由宿主按 owner 丢弃
  PostProbe* p = (PostProbe*)self;
  if (p->has && p->api) p->api->handle_release(p->vm, p->cb);
  free(self);
}

static pyl_value postprobe_setcb(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                 int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw;
  PostProbe* p = (PostProbe*)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "set_cb expects 1 arg");
    return 0;
  }
  if (p->has && p->api) p->api->handle_release(p->vm, p->cb);  // 覆盖前释放旧持久句柄
  p->cb = api->arg(vm, 0);
  p->has = 1;
  p->api = api;
  p->vm = vm;
  api->handle_retain_slot(vm, &p->cb);  // 跨线程回调期间保持有效
  return PYL_NONE;
}

static pyl_value postprobe_post(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw;
  PostProbe* p = (PostProbe*)user;
  if (nargs != 1) {
    if (nargs != 1) api->raise(vm, "post_after expects 1 arg");
    return 0;
  }
  int ok = 0;
  long long ms = api->as_int(vm, api->arg(vm, 0), &ok);
  if (!ok || ms < 0 || ms > 60000) {
    if (!ok || ms < 0 || ms > 60000) api->raise(vm, "post_after expects 0..60000 ms");
    return 0;
  }
  void* h = api->aio_warm(vm);
  if (!h) {
    if (!h) api->raise(vm, "post_after: aio_warm failed");
    return 0;
  }
  api->aio_wake_ref(h);
  PostJob* j = (PostJob*)malloc(sizeof(PostJob));
  if (!j) {
    api->aio_wake_unref(h);
    api->raise(vm, "post_after: out of memory");
    return 0;
  }
  j->api = api;
  j->handle = h;
  j->owner = p;
  j->delay_ms = (int)ms;
#ifdef _WIN32
  HANDLE th = CreateThread(NULL, 0, post_job_main, j, 0, NULL);
  if (!th) {
    api->aio_wake_unref(h);
    free(j);
    api->raise(vm, "post_after: CreateThread failed");
    return 0;
  }
  CloseHandle(th);
#else
  pthread_t th;
  if (pthread_create(&th, NULL, post_job_main, j) != 0) {
    api->aio_wake_unref(h);
    free(j);
    api->raise(vm, "post_after: pthread_create failed");
    return 0;
  }
  pthread_detach(th);
#endif
  return PYL_NONE;
}

static pyl_value postprobe_watch(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                 int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw;
  PostProbe* p = (PostProbe*)user;
  if (nargs != 3) {
    if (nargs != 3) api->raise(vm, "watch expects (fd, mask, token)");
    return 0;
  }
  int o1 = 0, o2 = 0, o3 = 0;
  long long fd = api->as_int(vm, api->arg(vm, 0), &o1);
  long long mask = api->as_int(vm, api->arg(vm, 1), &o2);
  long long tok = api->as_int(vm, api->arg(vm, 2), &o3);
  if (!o1 || !o2 || !o3) {
    if (!o1 || !o2 || !o3) api->raise(vm, "watch: int args required");
    return 0;
  }
  return api->new_int(vm, api->aio_watch(vm, p, (intptr_t)fd, (uint32_t)mask, tok, 0));
}

// aio_watch_cb：就绪回调在循环线程执行（默认电平触发；回调里可 unwatch/消费）
static pyl_value postprobe_arm(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                               int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw;
  PostProbe* p = (PostProbe*)user;
  if (nargs != 2) {
    if (nargs != 2) api->raise(vm, "arm expects (fd, token)");
    return 0;
  }
  int o1 = 0, o2 = 0;
  long long fd = api->as_int(vm, api->arg(vm, 0), &o1);
  long long tok = api->as_int(vm, api->arg(vm, 1), &o2);
  if (!o1 || !o2) {
    if (!o1 || !o2) api->raise(vm, "arm: int args required");
    return 0;
  }
  return api->new_int(vm, api->aio_watch_cb(vm, p, (intptr_t)fd, PYL_AIO_READ, tok, 0,
                                            watch_fire_cb, p));
}

static pyl_value postprobe_getattr(const pyl_ApiV1* api, pyl_vm* vm, void* self,
                                   const char* name, int* err) {
  PostProbe* p = (PostProbe*)self;
  if (strcmp(name, "set_cb") == 0) return api->new_function(vm, postprobe_setcb, self);
  if (strcmp(name, "post_after") == 0) return api->new_function(vm, postprobe_post, self);
  if (strcmp(name, "watch") == 0) return api->new_function(vm, postprobe_watch, self);
  if (strcmp(name, "arm") == 0) return api->new_function(vm, postprobe_arm, self);
  if (strcmp(name, "posts") == 0) return api->new_int(vm, p->posts);
  if (strcmp(name, "fires") == 0) return api->new_int(vm, p->fires);
  if (strcmp(name, "me") == 0) return api->self_value(vm);
  *err = 1;
  return PYL_NONE;
}

static const pyl_obj_hooks g_probe_hooks = {
    sizeof(g_probe_hooks), "v6.PostProbe", postprobe_getattr, NULL, postprobe_free,
    0, 0, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
};

static pyl_value f_v6_probe(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                            int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  PostProbe* p = (PostProbe*)malloc(sizeof(PostProbe));
  if (!p) {
    if (!p) api->raise(vm, "v6_probe: out of memory");
    return 0;
  }
  p->cb = PYL_NONE;
  p->has = 0;
  p->posts = 0;
  p->fires = 0;
  p->api = NULL;
  p->vm = NULL;
  return api->new_object(vm, &g_probe_hooks, p);
}

// ---------------- 句柄保活回归 ----------------
// v8 起 API 返回值是句柄、本身即根：C 局部持有列表 → 调 fn（脚本里 gc.collect）→ 回读长度。
static pyl_value f_hold_alive(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                              int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) {
    if (nargs != 2) api->raise(vm, "hold_alive expects (n, fn)");
    return 0;
  }
  int ok = 0;
  long long n = api->as_int(vm, api->arg(vm, 0), &ok);
  if (!ok || n < 0 || n > 100000) {
    if (!ok || n < 0 || n > 100000) api->raise(vm, "hold_alive expects 0..100000");
    return 0;
  }
  pyl_value l = api->new_list(vm);
  for (long long i = 0; i < n; i++) api->list_push(vm, l, api->new_int(vm, i));
  int err = 0;
  pyl_value r = api->pcall(vm, api->arg(vm, 1), NULL, 0, &err);
  if (err) {
    if (err) api->raise_value(vm, r);
    return 0;
  }
  int64_t got = api->len(vm, l, &err);
  return api->new_int(vm, got);
}

// ---------------- v13 ABI 扩展测试 ----------------
static pyl_value f_v13_buf_test(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    api->raise(vm, "v13_buf_test expects 1 arg");
    return PYL_UNDEF;
  }
  pyl_buffer_info bi;
  int err = 0;
  int ok = api->buffer_info(vm, api->arg(vm, 0), &bi, &err);
  if (err) return PYL_UNDEF;
  if (!ok) return PYL_NONE;
  if (!bi.readonly && bi.data && bi.len > 0) {
    unsigned char* p = (unsigned char*)bi.data;
    p[0] ^= 0x55;
  }
  pyl_value items[4] = {
    api->new_int(vm, (int64_t)bi.len),
    api->new_int(vm, (int64_t)bi.itemsize),
    api->new_int(vm, bi.readonly),
    api->new_int(vm, bi.kind),
  };
  return api->new_tuple(vm, items, 4);
}

static pyl_value f_v13_new_bytes_uninit(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                        int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  (void)nargs;
  void* p = NULL;
  pyl_value b = api->new_bytes_uninit(vm, 4, &p);
  if (b == PYL_UNDEF) return PYL_UNDEF;
  if (p) memcpy(p, "ABCD", 4);
  return b;
}

static pyl_value f_v13_new_bytearray(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                     int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  (void)nargs;
  return api->new_bytearray(vm, NULL, 3);
}

static pyl_value f_v13_containers(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                  int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) {
    api->raise(vm, "v13_containers expects (dict, obj)");
    return PYL_UNDEF;
  }
  int err = 0;
  pyl_value d = api->arg(vm, 0);
  pyl_value obj = api->arg(vm, 1);

  pyl_value lst = api->new_list_n(vm, 4);
  api->list_push(vm, lst, api->new_int(vm, 10));
  api->list_push(vm, lst, api->new_int(vm, 20));
  if (api->list_set(vm, lst, -1, api->new_int(vm, 99), &err) != 0 || err) return PYL_UNDEF;
  pyl_value v1 = api->seq_get(vm, lst, 1, &err);
  if (err) return PYL_UNDEF;

  int found = 0;
  pyl_value dv = api->dict_get_cstr(vm, d, "k1", &found, &err);
  if (err) return PYL_UNDEF;
  pyl_value dv2 = api->dict_get(vm, d, api->new_str(vm, "k2", 2), &found, &err);
  if (err) return PYL_UNDEF;
  if (api->dict_del(vm, d, api->new_str(vm, "delme", 5), &err) < 0 || err) return PYL_UNDEF;

  size_t cur = 0;
  pyl_value dk = PYL_NONE, dval = PYL_NONE;
  int64_t sum = 0;
  while (api->dict_next(vm, d, &cur, &dk, &dval) == 1) {
    int ok = 0;
    sum += api->as_int(vm, dval, &ok);
  }

  if (api->delitem(vm, lst, api->new_int(vm, 0), &err) != 0 || err) return PYL_UNDEF;
  if (api->delattr(vm, obj, "temp_attr", &err) != 0 || err) return PYL_UNDEF;

  pyl_value out[5] = {lst, v1, dv, dv2, api->new_int(vm, sum)};
  return api->new_tuple(vm, out, 5);
}

static pyl_value f_v13_protocols(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                 int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) {
    api->raise(vm, "v13_protocols expects (a, b)");
    return PYL_UNDEF;
  }
  int err = 0;
  pyl_value a = api->arg(vm, 0);
  pyl_value b = api->arg(vm, 1);
  pyl_value sa = api->str_value(vm, a, &err);
  if (err) return PYL_UNDEF;
  int ca = api->callable(vm, a);
  int cb = api->callable(vm, b);
  int eq = api->equal(vm, a, b, &err);
  if (err) return PYL_UNDEF;
  int lt = api->compare(vm, a, b, PYL_CMP_LT, &err);
  if (err) return PYL_UNDEF;
  uint64_t ha = api->hash(vm, a, &err);
  if (err) return PYL_UNDEF;
  pyl_value jmod = api->import_module(vm, "json", &err);
  if (err) return PYL_UNDEF;
  pyl_value exc_cls = api->new_exception_type(vm, "testext", "V13Error", PYL_NONE);
  if (exc_cls == PYL_UNDEF) return PYL_UNDEF;

  pyl_value out[8] = {
    sa,
    api->new_int(vm, ca),
    api->new_int(vm, cb),
    api->new_int(vm, eq),
    api->new_int(vm, lt),
    api->new_int_u64(vm, ha),
    jmod,
    exc_cls,
  };
  return api->new_tuple(vm, out, 8);
}

static pyl_value f_v13_raise_from(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                  int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  int err = 0;
  api->raise(vm, "inner cause");
  if (!api->pending(vm)) {
    api->raise(vm, "expected pending");
    return PYL_UNDEF;
  }
  pyl_value cause = api->get_pending(vm);
  api->clear_pending(vm);
  if (api->pending(vm)) {
    api->raise(vm, "clear_pending failed");
    return PYL_UNDEF;
  }
  pyl_value outer = api->new_exception(vm, "builtins", "ValueError", "outer error", &err);
  if (err) return PYL_UNDEF;
  return api->raise_from(vm, outer, cause);
}

// ---------------- v13 对象协议钩子测试 (V13Obj) ----------------
typedef struct V13Obj {
  int64_t val;
  int64_t slot0;
  int has_slot0;
  int tag_deleted;
  int entered;
  int exited;
  int suppress;
  unsigned char buf[4];
} V13Obj;

static pyl_value v13_getattr(const pyl_ApiV1* api, pyl_vm* vm, void* self, const char* name, int* err) {
  V13Obj* o = (V13Obj*)self;
  if (strcmp(name, "entered") == 0) return api->new_int(vm, o->entered);
  if (strcmp(name, "exited") == 0) return api->new_int(vm, o->exited);
  if (strcmp(name, "tag_deleted") == 0) return api->new_int(vm, o->tag_deleted);
  if (strcmp(name, "buf0") == 0) return api->new_int(vm, o->buf[0]);
  *err = 1;
  return PYL_NONE;
}
static int v13_setattr(const pyl_ApiV1* api, pyl_vm* vm, void* self, const char* name, pyl_value v) {
  V13Obj* o = (V13Obj*)self;
  if (strcmp(name, "suppress") == 0) {
    int err = 0;
    o->suppress = api->truth(vm, v, &err);
    return err ? 1 : 0;
  }
  return -1;
}
static void v13_free(void* self) { free(self); }
static pyl_value v13_getitem(const pyl_ApiV1* api, pyl_vm* vm, void* self, pyl_value key, int* err) {
  V13Obj* o = (V13Obj*)self;
  int ok = 0;
  int64_t k = api->as_int(vm, key, &ok);
  if (!ok || k != 0 || !o->has_slot0) { *err = 1; return PYL_NONE; }
  return api->new_int(vm, o->slot0);
}
static pyl_value v13_repr(const pyl_ApiV1* api, pyl_vm* vm, void* self, int* err) {
  (void)err;
  V13Obj* o = (V13Obj*)self;
  char b[64];
  int n = snprintf(b, sizeof b, "V13Obj(%lld)", (long long)o->val);
  return api->new_str(vm, b, (size_t)n);
}
static int v13_setitem(const pyl_ApiV1* api, pyl_vm* vm, void* self, pyl_value key, pyl_value val) {
  V13Obj* o = (V13Obj*)self;
  int ok1 = 0, ok2 = 0;
  int64_t k = api->as_int(vm, key, &ok1);
  int64_t v = api->as_int(vm, val, &ok2);
  if (!ok1 || !ok2 || k != 0) return -1;
  o->slot0 = v;
  o->has_slot0 = 1;
  return 0;
}
static int v13_delitem(const pyl_ApiV1* api, pyl_vm* vm, void* self, pyl_value key) {
  V13Obj* o = (V13Obj*)self;
  int ok = 0;
  int64_t k = api->as_int(vm, key, &ok);
  if (!ok || k != 0 || !o->has_slot0) return -1;
  o->has_slot0 = 0;
  return 0;
}
static int v13_delattr(const pyl_ApiV1* api, pyl_vm* vm, void* self, const char* name) {
  (void)api; (void)vm;
  V13Obj* o = (V13Obj*)self;
  if (strcmp(name, "tag") == 0) { o->tag_deleted = 1; return 0; }
  return -1;
}
static pyl_value v13_str(const pyl_ApiV1* api, pyl_vm* vm, void* self, int* err) {
  (void)err;
  V13Obj* o = (V13Obj*)self;
  char b[64];
  int n = snprintf(b, sizeof b, "str:%lld", (long long)o->val);
  return api->new_str(vm, b, (size_t)n);
}
static int v13_bool(const pyl_ApiV1* api, pyl_vm* vm, void* self, int* err) {
  (void)api; (void)vm; (void)err;
  return ((V13Obj*)self)->val != 0 ? 1 : 0;
}
static const pyl_obj_hooks V13_OBJ_HOOKS;
static int v13_equal(const pyl_ApiV1* api, pyl_vm* vm, void* self, pyl_value other, int* err) {
  (void)err;
  void* op = NULL;
  if (!api->plugin_self(vm, other, &V13_OBJ_HOOKS, &op)) return -1;
  return ((V13Obj*)self)->val == ((V13Obj*)op)->val ? 1 : 0;
}
static uint64_t v13_hash(const pyl_ApiV1* api, pyl_vm* vm, void* self, int* err) {
  (void)api; (void)vm; (void)err;
  return (uint64_t)(((V13Obj*)self)->val * 2654435761ull);
}
static pyl_value v13_enter(const pyl_ApiV1* api, pyl_vm* vm, void* self, int* err) {
  (void)err;
  V13Obj* o = (V13Obj*)self;
  o->entered++;
  return api->self_value(vm);
}
static int v13_exit(const pyl_ApiV1* api, pyl_vm* vm, void* self,
                    pyl_value et, pyl_value ev, pyl_value eb, int* err) {
  (void)api; (void)vm; (void)ev; (void)eb; (void)err;
  V13Obj* o = (V13Obj*)self;
  o->exited++;
  return (et != PYL_NONE && o->suppress) ? 1 : 0;
}
static int v13_buffer(const pyl_ApiV1* api, pyl_vm* vm, void* self, pyl_buffer_info* out) {
  (void)api; (void)vm;
  V13Obj* o = (V13Obj*)self;
  out->data = o->buf;
  out->len = sizeof(o->buf);
  out->itemsize = 1;
  out->readonly = 0;
  out->kind = PYL_BUF_PLUGIN;
  return 1;
}

static const pyl_obj_hooks V13_OBJ_HOOKS = {
  sizeof(pyl_obj_hooks),
  "testext.V13Obj",
  v13_getattr,
  v13_setattr,
  v13_free,
  PYL_OBJ_ALLOW_ATTRS,
  0,
  NULL, /* mark */
  NULL, /* iter */
  NULL, /* next */
  NULL, /* len */
  v13_getitem,
  NULL, /* contains */
  NULL, /* call */
  v13_repr,
  NULL, /* mark_slots */
  v13_setitem,
  v13_delitem,
  v13_delattr,
  v13_str,
  v13_bool,
  v13_equal,
  v13_hash,
  v13_enter,
  v13_exit,
  v13_buffer,
};

static pyl_value f_v13_obj(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                           int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  int ok = 0;
  int64_t val = nargs >= 1 ? api->as_int(vm, api->arg(vm, 0), &ok) : 0;
  if (nargs >= 1 && !ok) {
    api->raise(vm, "v13_obj expects int");
    return PYL_UNDEF;
  }
  V13Obj* o = (V13Obj*)calloc(1, sizeof(V13Obj));
  if (!o) {
    api->raise(vm, "out of memory");
    return PYL_UNDEF;
  }
  o->val = val;
  o->buf[0] = 0x11; o->buf[1] = 0x22; o->buf[2] = 0x33; o->buf[3] = 0x44;
  pyl_value box = api->new_object(vm, &V13_OBJ_HOOKS, o);
  if (box == PYL_UNDEF) {
    free(o);
    return PYL_UNDEF;
  }
  return box;
}

// ---------------- v13 Fiber 阻塞协作与 thread_shared 共享区测试 ----------------
typedef struct V13BlockSum {
  int64_t n;
  int64_t sum;
} V13BlockSum;

static int v13_block_sum_worker(void* ud) {
  V13BlockSum* r = (V13BlockSum*)ud;
  int64_t s = 0;
  for (int64_t i = 1; i <= r->n; i++) s += i;
  r->sum = s;
  return 0;
}

static pyl_value f_v13_blocking_sum(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                    int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  int ok = 0;
  int64_t n = nargs >= 1 ? api->as_int(vm, api->arg(vm, 0), &ok) : 0;
  if (nargs != 1 || !ok) {
    api->raise(vm, "v13_blocking_sum expects int");
    return PYL_UNDEF;
  }
  V13BlockSum req;
  req.n = n;
  req.sum = 0;
  int err = 0;
  int rc = api->blocking_call(vm, v13_block_sum_worker, &req, &err);
  if (err || rc != 0) {
    api->raise(vm, "v13_blocking_sum failed");
    return PYL_UNDEF;
  }
  return api->new_int(vm, req.sum);
}

static pyl_value f_v13_green_probe(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                   int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  int y = api->green_yield(vm);
  int c = api->green_cancelled(vm);
  pyl_value items[2] = {api->new_int(vm, y), api->new_int(vm, c)};
  return api->new_tuple(vm, items, 2);
}

static pyl_value f_v13_shared_xor(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                  int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) {
    api->raise(vm, "v13_shared_xor expects 1 arg");
    return PYL_UNDEF;
  }
  void* p = NULL;
  size_t len = 0;
  int writable = 0;
  if (!api->shared_data(vm, api->arg(vm, 0), &p, &len, &writable))
    return PYL_NONE;
  if (writable && p && len > 0) ((unsigned char*)p)[0] ^= 0x33;
  pyl_value items[2] = {api->new_int(vm, (int64_t)len), api->new_int(vm, writable)};
  return api->new_tuple(vm, items, 2);
}

// ---------------- 模块入口 ----------------
pyl_value pyl_module_testext(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  pyl_value m = api->new_module(vm, "testext");
  api->module_set(vm, m, "add", api->new_function(vm, f_add, NULL));
  api->module_set(vm, m, "greet", api->new_function(vm, f_greet, NULL));
  api->module_set(vm, m, "sum_bytes", api->new_function(vm, f_sum_bytes, NULL));
  api->module_set(vm, m, "make_list", api->new_function(vm, f_make_list, NULL));
  api->module_set(vm, m, "kwtag", api->new_function(vm, f_kwtag, NULL));
  api->module_set(vm, m, "truthy", api->new_function(vm, f_truthy, NULL));
  api->module_set(vm, m, "length", api->new_function(vm, f_length, NULL));
  api->module_set(vm, m, "get_at", api->new_function(vm, f_get_at, NULL));
  api->module_set(vm, m, "set_at", api->new_function(vm, f_set_at, NULL));
  api->module_set(vm, m, "fetch", api->new_function(vm, f_fetch, NULL));
  api->module_set(vm, m, "write_attr", api->new_function(vm, f_write_attr, NULL));
  api->module_set(vm, m, "call_fn", api->new_function(vm, f_call_fn, NULL));
  api->module_set(vm, m, "raise_demo", api->new_function(vm, f_raise_demo, NULL));
  api->module_set(vm, m, "probe_after_error", api->new_function(vm, f_probe_after_error, NULL));
  api->module_set(vm, m, "typeof_of", api->new_function(vm, f_typeof_of, NULL));
  api->module_set(vm, m, "err_reuse", api->new_function(vm, f_err_reuse, NULL));
  api->module_set(vm, m, "make", api->new_function(vm, f_make, NULL));
  api->module_set(vm, m, "stats", api->new_function(vm, f_stats, NULL));
  api->module_set(vm, m, "churn", api->new_function(vm, f_churn, NULL));
  api->module_set(vm, m, "u64_max", api->new_function(vm, f_u64_max, NULL));
  api->module_set(vm, m, "u64_bits", api->new_function(vm, f_u64_bits, NULL));
  api->module_set(vm, m, "as_int_ok", api->new_function(vm, f_as_int_ok, NULL));
  api->module_set(vm, m, "raise_value", api->new_function(vm, f_raise_value, NULL));
  api->module_set(vm, m, "u64_echo", api->new_function(vm, f_u64_echo, NULL));
  // ---- v5 ----
  api->module_set(vm, m, "abi_version", api->new_function(vm, f_v5_abi, NULL));
  api->module_set(vm, m, "v5_tuple", api->new_function(vm, f_v5_tuple, NULL));
  api->module_set(vm, m, "v5_set", api->new_function(vm, f_v5_set, NULL));
  api->module_set(vm, m, "v5_exception", api->new_function(vm, f_v5_exception, NULL));
  api->module_set(vm, m, "v5_raise", api->new_function(vm, f_v5_raise, NULL));
  api->module_set(vm, m, "v5_barrier", api->new_function(vm, f_v5_barrier, NULL));
  api->module_set(vm, m, "v5_iter_count", api->new_function(vm, f_v5_iter_count, NULL));
  api->module_set(vm, m, "v5_iter_errok", api->new_function(vm, f_v5_iter_errok, NULL));
  api->module_set(vm, m, "v5_seq", api->new_function(vm, f_v5_seq, NULL));
  api->module_set(vm, m, "v5_calc", api->new_function(vm, f_v5_calc, NULL));
  api->module_set(vm, m, "v5_attrs", api->new_function(vm, f_v5_attrs, NULL));
  api->module_set(vm, m, "v5_mark", api->new_function(vm, f_v5_mark, NULL));
  api->module_set(vm, m, "v5_mark_stats", api->new_function(vm, f_v5_mark_stats, NULL));
  // ---- v6 ----
  api->module_set(vm, m, "v6_slots", api->new_function(vm, f_v6_slots, NULL));
  api->module_set(vm, m, "v6_watch", api->new_function(vm, f_v6_watch, NULL));
  api->module_set(vm, m, "v6_watch_flags", api->new_function(vm, f_v6_watch_flags, NULL));
  api->module_set(vm, m, "v6_unwatch", api->new_function(vm, f_v6_unwatch, NULL));
  api->module_set(vm, m, "v6_selfbox", api->new_function(vm, f_v6_selfbox, NULL));
  api->module_set(vm, m, "v6_self_outside", api->new_function(vm, f_v6_self_outside, NULL));
  api->module_set(vm, m, "v6_is_mine", api->new_function(vm, f_v6_is_mine, NULL));
  api->module_set(vm, m, "v6_find", api->new_function(vm, f_v6_find, NULL));
  api->module_set(vm, m, "v6_kwargs", api->new_function(vm, f_v6_kwargs, NULL));
  api->module_set(vm, m, "v6_call_kw", api->new_function(vm, f_v6_call_kw, NULL));
  api->module_set(vm, m, "v6_repr", api->new_function(vm, f_v6_repr, NULL));
  api->module_set(vm, m, "v6_isinstance", api->new_function(vm, f_v6_isinstance, NULL));
  api->module_set(vm, m, "v6_type_name", api->new_function(vm, f_v6_type_name, NULL));
  api->module_set(vm, m, "v6_probe", api->new_function(vm, f_v6_probe, NULL));
  // ---- 句柄保活 ----
  api->module_set(vm, m, "hold_alive", api->new_function(vm, f_hold_alive, NULL));
  // ---- v13 ----
  api->module_set(vm, m, "v13_buf_test", api->new_function(vm, f_v13_buf_test, NULL));
  api->module_set(vm, m, "v13_new_bytes_uninit", api->new_function(vm, f_v13_new_bytes_uninit, NULL));
  api->module_set(vm, m, "v13_new_bytearray", api->new_function(vm, f_v13_new_bytearray, NULL));
  api->module_set(vm, m, "v13_containers", api->new_function(vm, f_v13_containers, NULL));
  api->module_set(vm, m, "v13_protocols", api->new_function(vm, f_v13_protocols, NULL));
  api->module_set(vm, m, "v13_raise_from", api->new_function(vm, f_v13_raise_from, NULL));
  api->module_set(vm, m, "v13_obj", api->new_function(vm, f_v13_obj, NULL));
  api->module_set(vm, m, "v13_blocking_sum", api->new_function(vm, f_v13_blocking_sum, NULL));
  api->module_set(vm, m, "v13_green_probe", api->new_function(vm, f_v13_green_probe, NULL));
  api->module_set(vm, m, "v13_shared_xor", api->new_function(vm, f_v13_shared_xor, NULL));
  return m;
}

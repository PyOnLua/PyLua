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
  if (nargs != 2) api->raise(vm, "add expects 2 args");
  int ok1 = 0, ok2 = 0;
  long long a = api->as_int(vm, api->arg(vm, 0), &ok1);
  double b = api->as_float(vm, api->arg(vm, 1), &ok2);
  if (!ok1 || !ok2) api->raise(vm, "add expects numbers");
  return api->new_int(vm, (long long)(a + b));
}

static pyl_value f_greet(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                         int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) api->raise(vm, "greet expects 1 arg");
  size_t n = 0;
  const char* name = api->str_data(vm, api->arg(vm, 0), &n);
  if (!name || n > 200) api->raise(vm, "greet expects a short str");
  char buf[256];  // str 拼接标准做法：C buffer + 一次 new_str（非 api 能力）
  int w = snprintf(buf, sizeof buf, "hello, %.*s!", (int)n, name);
  return api->new_str(vm, buf, (size_t)w);
}

static pyl_value f_sum_bytes(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) api->raise(vm, "sum_bytes expects 1 arg");
  size_t n = 0;
  const unsigned char* p = (const unsigned char*)api->bytes_data(vm, api->arg(vm, 0), &n);
  if (!p) api->raise(vm, "sum_bytes expects bytes");
  long long s = 0;
  for (size_t i = 0; i < n; i++) s += p[i];
  return api->new_int(vm, s);
}

static pyl_value f_make_list(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  int ok = 0;
  long long n = api->as_int(vm, api->arg(vm, 0), &ok);
  if (!ok || n < 0 || n > 100000) api->raise(vm, "make_list expects 0..100000");
  pyl_value l = api->new_list(vm);
  int h = api->pin(vm, l);  // 规则 b：跨多次分配性 api 调用持有 → 显式 pin
  for (long long i = 0; i < n; i++)
    api->list_push(vm, l, api->new_int(vm, i));
  api->unpin(vm, h);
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
  int h = api->pin(vm, d);
  api->dict_set(vm, d, name, val);
  api->unpin(vm, h);
  return d;
}

// ---------------- 判定 / 下标 / 属性 / 调用 ----------------
static pyl_value f_truthy(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                          int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) api->raise(vm, "truthy expects 1 arg");
  int err = 0;
  int t = api->truth(vm, api->arg(vm, 0), &err);
  if (err) api->raise(vm, "truthy: __bool__ raised");
  return t ? PYL_TRUE : PYL_FALSE;
}

static pyl_value f_length(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                          int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) api->raise(vm, "length expects 1 arg");
  int err = 0;
  int64_t n = api->len(vm, api->arg(vm, 0), &err);
  if (err) api->raise(vm, "length: no len()");
  return api->new_int(vm, (long long)n);
}

static pyl_value f_get_at(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                          int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) api->raise(vm, "get_at expects 2 args");
  int err = 0;
  pyl_value out = api->getitem(vm, api->arg(vm, 0), api->arg(vm, 1), &err);
  return err ? PYL_NONE : out;  // err 统一映射 None（门禁脚本断言两态）
}

static pyl_value f_set_at(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                          int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 3) api->raise(vm, "set_at expects 3 args");
  int err = 0;
  api->setitem(vm, api->arg(vm, 0), api->arg(vm, 1), api->arg(vm, 2), &err);
  return err ? PYL_FALSE : PYL_TRUE;
}

static pyl_value f_fetch(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                         int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) api->raise(vm, "fetch expects 2 args");
  size_t n = 0;
  const char* name = api->str_data(vm, api->arg(vm, 1), &n);
  if (!name || n >= 128) api->raise(vm, "fetch expects short name");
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
  if (nargs != 3) api->raise(vm, "write_attr expects 3 args");
  size_t n = 0;
  const char* name = api->str_data(vm, api->arg(vm, 1), &n);
  if (!name || n >= 128) api->raise(vm, "write_attr expects short name");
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
  if (nargs != 2) api->raise(vm, "call_fn expects 2 args");
  pyl_value args[1];
  args[0] = api->arg(vm, 1);
  int err = 0;
  pyl_value out = api->pcall(vm, api->arg(vm, 0), args, 1, &err);
  return err ? PYL_NONE : out;  // 异常吞掉映射 None（保护式演示）
}

static pyl_value f_raise_demo(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                              int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  api->raise(vm, "boom from plugin");  // noreturn
  return PYL_NONE;  // 不可达
}

// 审核报告致命 31 回归：pcall 调起的回调里经 raise_demo 抛错之后，本函数自己的实参 /
// 关键字实参必须仍按本帧读取（ext_trampoline 加本地落点之前，vm.ext_* 残留着内层
// raise_demo 那一帧的值：位置实参读到已清的栈槽、关键字实参读不到）。
// 返回 [err, 第 2 个位置实参, 关键字 k, 位置实参数]
static pyl_value f_probe_after_error(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                                     int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) api->raise(vm, "probe_after_error expects 2 args");
  pyl_value args[1];
  args[0] = api->arg(vm, 1);
  int err = 0;
  api->pcall(vm, api->arg(vm, 0), args, 1, &err);  // 回调内 raise → err=1
  pyl_value out = api->new_list(vm);
  int h = api->pin(vm, out);
  pyl_value kv = api->kwarg(vm, "k");
  api->list_push(vm, out, api->new_int(vm, err));
  api->list_push(vm, out, api->arg(vm, 1));
  api->list_push(vm, out, kv == PYL_UNDEF ? PYL_NONE : kv);
  api->list_push(vm, out, api->new_int(vm, api->nargs(vm)));
  api->unpin(vm, h);
  return out;
}

// 审核报告高危 35 回归①：api->typeof 对装盒的整数（超出 48 位、bigint）须报 PYL_T_INT
static pyl_value f_typeof_of(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) api->raise(vm, "typeof_of expects 1 arg");
  return api->new_int(vm, api->type(vm, api->arg(vm, 0)));
}

// 审核报告高危 35 回归②：err 是入出参——失败一次之后，同一个变量在成功路径上必须被清零。
// 返回 err_after_getattr * 10 + err_after_getitem（期望 0）
static pyl_value f_err_reuse(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 2) api->raise(vm, "err_reuse expects 2 args");
  pyl_value obj = api->arg(vm, 0);
  pyl_value seq = api->arg(vm, 1);
  int err = 0;
  api->getattr(vm, obj, "no_such_attr_zzz", &err);  // 失败：err = 1
  api->getattr(vm, obj, "x", &err);                 // 成功：err 须回到 0
  int e1 = err;
  err = 0;
  int h = api->pin(vm, seq);
  api->getitem(vm, seq, api->new_int(vm, 999), &err);  // 失败：err = 1
  api->getitem(vm, seq, api->new_int(vm, 0), &err);    // 成功：err 须回到 0
  api->unpin(vm, h);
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
    sizeof(g_counter_hooks),
    "Counter",
    counter_getattr,
    NULL,  // setattr = NULL → 只读类型（脚本 c.x = 1 报 AttributeError）
    counter_free,
};

static pyl_value f_make(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                        int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  Counter* c = (Counter*)malloc(sizeof(Counter));
  if (!c) api->raise(vm, "make: out of memory");
  c->n = 0;
  g_created++;
  return api->new_object(vm, &g_counter_hooks, c);
}

static pyl_value f_stats(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                         int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  pyl_value l = api->new_list(vm);
  int h = api->pin(vm, l);
  api->list_push(vm, l, api->new_int(vm, g_created));
  api->list_push(vm, l, api->new_int(vm, g_freed));
  api->unpin(vm, h);
  return l;
}

// ---------------- pin 协议 + GC churn（正确模式示范）----------------
static pyl_value f_churn(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                         int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  int ok = 0;
  long long n = api->as_int(vm, api->arg(vm, 0), &ok);
  if (!ok || n < 0 || n > 200000) api->raise(vm, "churn expects 0..200000");
  long long total = 0;
  for (long long i = 0; i < n; i++) {
    pyl_value l = api->new_list(vm);
    int h = api->pin(vm, l);  // 持有跨 new_str/new_int 分配点 → 必须显式 pin
    char buf[32];
    int w = snprintf(buf, sizeof buf, "item-%lld", i);
    api->list_push(vm, l, api->new_str(vm, buf, (size_t)w));
    api->list_push(vm, l, api->new_int(vm, i * 3));
    int err = 0;
    total += api->len(vm, l, &err);
    api->unpin(vm, h);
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
  if (nargs != 1) api->raise(vm, "u64_bits expects 1 arg");
  int ok = 0;
  long long lo = api->as_int(vm, api->arg(vm, 0), &ok);
  if (!ok || lo < 0 || lo > 0xFFFFFFFFll) api->raise(vm, "u64_bits expects uint32 payload");
  return api->new_int_u64(vm, 0x8000000000000000ull | (uint64_t)(uint32_t)lo);
}

static pyl_value f_as_int_ok(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) api->raise(vm, "as_int_ok expects 1 arg");
  int ok = 0;
  api->as_int(vm, api->arg(vm, 0), &ok);  // bigint 超域应 ok=0（契约复核）
  return ok ? PYL_TRUE : PYL_FALSE;
}

static pyl_value f_raise_value(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                               int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) api->raise(vm, "raise_value expects 1 arg");
  api->raise_value(vm, api->arg(vm, 0));  // v2：抛既有异常对象（noreturn）
  return PYL_NONE;  // 不可达
}

static pyl_value f_u64_echo(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                            int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)kw; (void)user;
  if (nargs != 1) api->raise(vm, "u64_echo expects 1 arg");
  int ok = 0;
  uint64_t u = api->as_int_u64(vm, api->arg(vm, 0), &ok);  // v2：bigint 正域读回
  if (!ok) api->raise(vm, "u64_echo: not a u64 value");
  return api->new_int_u64(vm, u ^ 0x5A5A5A5A5A5A5A5Aull);
}

// ---------------- 模块入口 ----------------
pyl_value pyl_module_testext(const pyl_ApiV1* api, pyl_vm* vm, uint32_t ab,
                             int nargs, pyl_kw* kw, void* user) {
  (void)ab; (void)nargs; (void)kw; (void)user;
  pyl_value m = api->new_module(vm, "testext");
  int h = api->pin(vm, m);  // 只 pin 容器；成员创建后立刻交付（零间隙豁免）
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
  api->unpin(vm, h);
  return m;
}

// loadlib.cpp — 二进制扩展库（.pil）：loadlib 内建 + pyl_ApiV1 实现 + T_PLUGIN对象构造 + 插件入口包装。
#include "../pyl.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace pyl {

namespace {

// 插件函数盒：所有权归所属 Native（GC 回收时经 user_free 释放）
struct ExtFn {
  void* fn;
  void* user;
};

// per-VM 插件私有状态节点（malloc；vm_destroy 统一释放）
struct ExtStateNode {
  const void* key;
  void* state;
  void (*free_fn)(void*);
  ExtStateNode* next;
};

inline VM& as_vm(pyl_vm* v) { return *(VM*)(void*)v; }

// ---- trampoline：T_NATIVE.fn 壳 → 插件 pyl_cfun_t ----
Value ext_trampoline(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  Native* n = (Native*)v_ptr(vm.co->stack[args_base - 1]);  // 被调槽（调用约定）
  ExtFn* e = (ExtFn*)n->user;
  uint32_t volatile save_base = vm.ext_args_base;
  int32_t  volatile save_n = vm.ext_nargs;
  Dict*    volatile save_kw = vm.ext_kw;
  PluginObj* volatile save_self = vm.ext_self;
  vm.ext_args_base = args_base;
  vm.ext_nargs = nargs;
  vm.ext_kw = kw;
  if (v_is_ptr(n->owner) && v_ptr(n->owner)->tt == T_PLUGIN)
    vm.ext_self = (PluginObj*)v_ptr(n->owner);
  jmp_buf jb;
  jmp_buf* volatile saved = vm.recover;
  Coroutine* volatile co0 = vm.co;
  CallInfo* volatile ci0 = vm.co->ci;
  uint32_t volatile top0 = vm.co->stack_top;
  uint32_t volatile entry_roots_n = vm.co->roots_n;
  uint32_t volatile pause_d0 = vm.pause_n;  // GcPause 登记栈水位（setjmp 之后不再改）
  if (setjmp(jb)) {
    pyl_land_recover(vm, &jb, saved, co0, ci0, top0, entry_roots_n, pause_d0);
    vm.ext_self = save_self;
    vm.ext_args_base = save_base;
    vm.ext_nargs = save_n;
    vm.ext_kw = save_kw;
    pyl_throw(vm, vm.err);
  }
  vm.recover = &jb;
  Value r = ((pyl_cfun_t)e->fn)(&pyl_ext_api_v1, (pyl_vm*)(void*)&vm,
                                args_base, nargs, (pyl_kw*)kw, e->user);
  vm.recover = saved;
  vm.ext_self = save_self;
  vm.ext_args_base = save_base;
  vm.ext_nargs = save_n;
  vm.ext_kw = save_kw;
  return r;
}

static void extfn_free(void* p) { free(p); }

// 插件入口/函数 → 可调用 Native（ExtFn 盒随 Native 回收；name 仅诊断显示）
Native* make_ext_native(VM& vm, void* fn, void* user, const char* name) {
  ExtFn* e = (ExtFn*)malloc(sizeof(ExtFn));
  if (!e) pyl_error(vm, EXC_RUNTIME, "loadlib: out of memory");
  RawBufOwner eowner;  // 下方 gc_alloc/pyl_str_c 可 OOM 长跳：盒须有属主
  eowner.p = (char*)e;
  CxxGuard<RawBufOwner> geowner(vm, &eowner);
  e->fn = fn;
  e->user = user;
  // 先清字段（gc_alloc 不清零）；到挂根之间只有分配——不是 GC 点，无需挂根
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = nullptr;
  n->owner = VAL_NONE;
  n->name = pyl_str_c(vm, name ? name : "extfn");
  n->fn = ext_trampoline;
  n->user = e;
  n->user_free = extfn_free;
  eowner.p = nullptr;  // 所有权移交 Native（GC 回收时经 user_free 释放）
  return n;
}

// ---- 保护式执行底座：thunk(a...) 经 pyl_pcall ----
static Value t_truth(VM& vm, uint32_t ab, int, Dict*) {
  return pyl_truthy(vm, vm.co->stack[ab]) ? VAL_TRUE : VAL_FALSE;
}
static Value t_len(VM& vm, uint32_t ab, int, Dict*) {
  return pyl_int(vm, (int64_t)pyl_len(vm, vm.co->stack[ab]));
}
static Value t_getattr(VM& vm, uint32_t ab, int, Dict*) {
  return pyl_getattr(vm, vm.co->stack[ab], (Str*)v_ptr(vm.co->stack[ab + 1]));
}
static Value t_getitem(VM& vm, uint32_t ab, int, Dict*) {
  return pyl_getitem(vm, vm.co->stack[ab], vm.co->stack[ab + 1]);
}
static Value t_setattr(VM& vm, uint32_t ab, int, Dict*) {
  pyl_setattr(vm, vm.co->stack[ab], (Str*)v_ptr(vm.co->stack[ab + 1]),
              vm.co->stack[ab + 2]);
  return VAL_NONE;
}
static Value t_setitem(VM& vm, uint32_t ab, int, Dict*) {
  pyl_setitem(vm, vm.co->stack[ab], vm.co->stack[ab + 1], vm.co->stack[ab + 2]);
  return VAL_NONE;
}
// v5 迭代：t_iternext 以 VAL_UNDEF 表示耗尽（脚本值不可能是该哨兵）
static Value t_getiter(VM& vm, uint32_t ab, int, Dict*) {
  return pyl_getiter(vm, vm.co->stack[ab]);
}
static Value t_iternext(VM& vm, uint32_t ab, int, Dict*) {
  Value out;
  if (!pyl_iternext(vm, vm.co->stack[ab], &out)) return VAL_UNDEF;
  return out;
}

static Native* make_thunk(VM& vm, NativeFn fn) {
  // B 级：构造窗挂根 + 先清字段（prot_call 注释已知情，thunk 自身补齐）
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = nullptr;
  n->owner = VAL_NONE;
  n->name = pyl_str_c(vm, "__ext_thunk__");
  n->fn = fn;
  n->user = nullptr;
  n->user_free = nullptr;
  return n;
}

// 保护执行 thunk(a[0..n])：rc=0 out=结果
static pyl_value prot_call(VM& vm, NativeFn thunk, const Value* a, int n, int* rc) {
  if (n < 0 || n > 3) {
    *rc = 1;
    return pyl_make_exc(vm, EXC_RUNTIME, "ext api: too many protected-call arguments");
  }
  Native* t = make_thunk(vm, thunk);
  Value out;
  *rc = pyl_pcall(vm, v_ptrv(t), (Value*)a, (uint32_t)n, &out);
  return out;
}

// ================= pyl_ApiV1 实现 =================

// —— 实参（仅在本函数/入口调用内有效；实参区在协程栈上有根）
static pyl_value x_arg(pyl_vm* v, int i) {
  VM& vm = as_vm(v);
  if (i < 0 || (uint32_t)i >= (uint32_t)vm.ext_nargs) return PYL_UNDEF;
  return vm.co->stack[vm.ext_args_base + (uint32_t)i];
}
static int x_nargs(pyl_vm* v) { return as_vm(v).ext_nargs; }
static pyl_value x_kwarg(pyl_vm* v, const char* name) {
  VM& vm = as_vm(v);
  if (!vm.ext_kw || !name) return PYL_UNDEF;
  Value out;
  if (dict_get_str(vm, vm.ext_kw, pyl_str_c(vm, name), &out)) return out;
  return PYL_UNDEF;
}

// —— 类型与判定
static int x_typeof(pyl_vm*, pyl_value val) {
  Value x = val;
  if (x == VAL_NONE) return PYL_T_NONE;
  if (v_is_bool(x)) return PYL_T_BOOL;
  if (v_is_int(x)) return PYL_T_INT;
  if (v_is_double(x)) return PYL_T_FLOAT;
  if (!v_is_ptr(x)) return PYL_T_NONE;
  switch (v_ptr(x)->tt) {
    case T_STR: return PYL_T_STR;
    case T_BYTES: case T_BYTEARRAY: return PYL_T_BYTES;
    case T_LIST: return PYL_T_LIST;
    case T_DICT: return PYL_T_DICT;
    case T_TUPLE: return PYL_T_TUPLE;
    case T_SET: return PYL_T_SET;
    case T_RANGE: return PYL_T_RANGE;
    case T_FUNCTION: case T_NATIVE: case T_BOUND: return PYL_T_FUNCTION;
    case T_MODULE: return PYL_T_MODULE;
    case T_TYPE: return PYL_T_TYPE;
    case T_INSTANCE: return PYL_T_INSTANCE;
    case T_PLUGIN: return PYL_T_PLUGIN;
    case T_INT64: case T_BIGINT: return PYL_T_INT;
    default: return PYL_T_OTHER;
  }
}
static int x_truth(pyl_vm* v, pyl_value val, int* err) {
  VM& vm = as_vm(v);
  Value x = val;
  if (err) *err = 0;
  if (v_is_ptr(x) && v_ptr(x)->tt == T_PLUGIN) {
    // v5：插件对象有 len 钩子 → __len__ 语义；无钩子 → 恒真（v4 行为）
    const pyl_obj_hooks* hk = ((PluginObj*)v_ptr(x))->hooks;
    if (!hk || !PYL_OBJ_HAS(hk, len) || !hk->len) return 1;
    int rc;
    Value out = prot_call(vm, t_truth, &x, 1, &rc);  // len 钩子可抛错 → 保护式落点
    if (rc) { if (err) *err = 1; return 0; }
    return out == VAL_TRUE;
  }
  if (v_is_ptr(x) && v_ptr(x)->tt == T_INSTANCE) {
    int rc;
    Value out = prot_call(vm, t_truth, &x, 1, &rc);  // __bool__/__len__ 可执行脚本
    if (rc) { if (err) *err = 1; return 0; }
    return out == VAL_TRUE;
  }
  return pyl_truthy(vm, x) ? 1 : 0;  // 内建类型真值（不执行脚本、永不抛错）
}

// —— 构造
static pyl_value api_ret(VM& vm, Value v);
static pyl_value x_new_int(pyl_vm* v, int64_t i) { VM& vm = as_vm(v); return api_ret(vm, pyl_int(vm, i)); }
static pyl_value x_new_int_u64(pyl_vm* v, uint64_t u) {  // v2：u64 全正域（超域升 bigint）
  VM& vm = as_vm(v);
  if (u <= (uint64_t)INT64_MAX) return api_ret(vm, pyl_int(vm, (int64_t)u));
  return api_ret(vm, bi_canonical(vm, bi_from_u64(vm, u)));
}
static uint64_t x_as_int_u64(pyl_vm* v, pyl_value val, int* ok) {  // v2：u64 正域读回
  Value x = val;
  if (ok) *ok = 1;
  if (v_is_int(x)) {
    int64_t i = v_int(x);
    if (i < 0) { if (ok) *ok = 0; return 0; }
    return (uint64_t)i;
  }
  if (x == VAL_TRUE) return 1;
  if (x == VAL_FALSE) return 0;
  if (v_is_ptr(x) && v_ptr(x)->tt == T_INT64) {
    int64_t i = ((Int64*)v_ptr(x))->v;
    if (i < 0) { if (ok) *ok = 0; return 0; }
    return (uint64_t)i;
  }
  if (v_is_bigint(x)) {
    uint64_t u = 0;
    if (bi_as_u64((BigInt*)v_ptr(x), &u)) return u;
  }
  if (ok) *ok = 0;
  return 0;
}
static pyl_value x_new_float(double d) { return v_dblv(d); }  // 无分配（NaN 归一化）
// 精确根：api->new_* / getitem / pcall 的返回值【不自动入根】；插件跨 API 调用继续
// 使用某个值时，必须显式 api->pin，用完 api->unpin。此函数只保留调用点的可读性。
static pyl_value api_ret(VM&, Value v) { return v; }
static pyl_value x_new_str(pyl_vm* v, const char* s, size_t n) {
  VM& vm = as_vm(v);
  if (!s) { s = ""; n = 0; }
  if (n > 0xFFFFFFFFull) pyl_error(vm, EXC_VALUE, "new_str: too long");
  return api_ret(vm, v_ptrv(pyl_str_new(vm, s, (uint32_t)n, false)));
}
static pyl_value x_new_bytes(pyl_vm* v, const void* p, size_t n) {
  VM& vm = as_vm(v);
  if (!p) { p = ""; n = 0; }
  if (n > 0xFFFFFFFFull) pyl_error(vm, EXC_VALUE, "new_bytes: too long");
  return api_ret(vm, v_ptrv(pyl_new_bytes(vm, p, (uint32_t)n)));
}
static pyl_value x_new_list(pyl_vm* v) { VM& vm = as_vm(v); return api_ret(vm, v_ptrv(pyl_new_list(vm))); }
static pyl_value x_new_dict(pyl_vm* v) { VM& vm = as_vm(v); return api_ret(vm, v_ptrv(pyl_new_dict(vm))); }
static pyl_value x_new_module(pyl_vm* v, const char* name) {
  VM& vm = as_vm(v);
  // 先清字段（gc_alloc 不清零）；到返回之间只有分配——不是 GC 点，无需挂根
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  m->name = nullptr;
  m->globals = nullptr;
  api_ret(vm, v_ptrv(m));
  m->name = pyl_str_c(vm, name ? name : "plugin");
  m->globals = pyl_new_dict(vm);
  dict_set_str(vm, m->globals, pyl_str_c(vm, "__name__"), v_ptrv(m->name));
  return v_ptrv(m);
}
static pyl_value x_new_function(pyl_vm* v, pyl_cfun_t fn, void* user) {
  VM& vm = as_vm(v);
  Native* n = make_ext_native(vm, (void*)fn, user, nullptr);
  api_ret(vm, v_ptrv(n));
  if (vm.ext_self && user && vm.ext_self->self == user) {
    n->owner = v_ptrv(vm.ext_self);
    gc_barrier(vm, (GCObject*)n, n->owner);
  }
  return v_ptrv(n);
}
static pyl_value x_new_object(pyl_vm* v, const pyl_obj_hooks* hooks, void* self) {
  VM& vm = as_vm(v);
  if (!hooks || hooks->struct_size < PYL_OBJ_HOOKS_V4_SIZE)
    pyl_error(vm, EXC_VALUE, "new_object: bad hooks table");
  PluginObj* po = (PluginObj*)gc_alloc(vm, T_PLUGIN, sizeof(PluginObj));
  po->hooks = hooks;
  po->self = self;
  po->type = nullptr;
  po->attrs = nullptr;
  po->gc_mark_next = nullptr;
  // 类型身份懒建可能分配：po 在返回给插件前先临时挂根；插件收到后自行 api->pin。
  uint32_t hp = gc_pin(vm, v_ptrv(po));
  po->type = pyl_plugin_type(vm, hooks);
  // v5：带 mark 钩子的对象入 per-VM 强制重扫链（暂不计代；minor 若已 OLD 则遍历）
  if (PYL_OBJ_HAS(hooks, mark) && hooks->mark) {
    po->gc_mark_next = vm.plugin_mark_head;
    vm.plugin_mark_head = po;
  }
  gc_unpin(vm, hp);
  return v_ptrv(po);
}

// ---- v5：值构造 / 异常 / 屏障 ----
static pyl_value x_new_tuple(pyl_vm* v, const pyl_value* items, uint32_t n) {
  VM& vm = as_vm(v);
  if (n && !items) pyl_error(vm, EXC_VALUE, "new_tuple: null items");
  // 构造期无用户代码 / GC 点：items 可仅存插件 C 局部
  return api_ret(vm, v_ptrv(pyl_new_tuple(vm, (const Value*)items, n)));
}
static pyl_value x_new_set(pyl_vm* v, const pyl_value* items, uint32_t n, int frozen) {
  VM& vm = as_vm(v);
  if (n && !items) pyl_error(vm, EXC_VALUE, "new_set: null items");
  Set* s = pyl_new_set(vm, frozen != 0);
  uint32_t hp = gc_pin(vm, v_ptrv(s));  // 元素入表可跑 __hash__/__eq__（重入分配 + GC）
  if (n) {
    // staging list：元素入表可跑 __hash__/__eq__，元素只存插件 C 局部——
    // 先全部收进已挂根的 list，再逐条入键表保活（契约见计划 §3.1）
    List* stage = pyl_new_list(vm);
    PinGuard pstage(vm, v_ptrv(stage));
    for (uint32_t i = 0; i < n; i++) list_push(vm, stage, (Value)items[i]);
    for (uint32_t i = 0; i < stage->size; i++) {
      dict_set(vm, s->items, stage->items[i], VAL_NONE);
    }
  }
  gc_unpin(vm, hp);
  return v_ptrv(s);
}
// 按 模块/类名 查异常类：module 为 NULL/""/"builtins" 走内建，否则 sys.modules[module]
static bool ext_lookup_exc(VM& vm, const char* module, const char* cls, Value* out) {
  if (!cls || !*cls) return false;
  Dict* scope = vm.builtins;
  if (module && *module && strcmp(module, "builtins") != 0) {
    Value mv;
    if (!dict_get_str(vm, vm.modules, pyl_str_c(vm, module), &mv)) return false;
    if (!v_is_ptr(mv) || v_ptr(mv)->tt != T_MODULE) return false;
    scope = ((Module*)v_ptr(mv))->globals;
    if (!scope) return false;
  }
  if (!scope) return false;
  Value c;
  if (!dict_get_str(vm, scope, pyl_str_c(vm, cls), &c)) return false;
  if (!v_is_ptr(c) || v_ptr(c)->tt != T_TYPE) return false;
  *out = c;
  return true;
}
static pyl_value x_new_exception(pyl_vm* v, const char* module, const char* cls,
                                 const char* msg, int* err) {
  VM& vm = as_vm(v);
  if (err) *err = 0;
  Value c;
  if (!ext_lookup_exc(vm, module, cls, &c)) {
    if (err) *err = 1;
    return PYL_NONE;
  }
  if (!msg) msg = "";
  Value args[1] = {v_ptrv(pyl_str_new(vm, msg, (uint32_t)strlen(msg), false))};
  return api_ret(vm, pyl_call(vm, c, args, 1));  // 异常类 __init__ 的错误直接上抛（构造失败不返回元组）
}
static void x_raise_exception(pyl_vm* v, const char* module, const char* cls,
                              const char* msg) {
  VM& vm = as_vm(v);
  if (!msg) msg = "";
  Value c;
  if (!ext_lookup_exc(vm, module, cls, &c))
    pyl_error(vm, EXC_RUNTIME, "%s", msg);  // 查找失败回落 RuntimeError（noreturn）
  Value args[1] = {v_ptrv(pyl_str_new(vm, msg, (uint32_t)strlen(msg), false))};
  Value inst = pyl_call(vm, c, args, 1);
  pyl_throw(vm, inst);  // noreturn
}
static void x_barrier(pyl_vm* v, pyl_value val) { gc_barrier_value(as_vm(v), (Value)val); }

// v5 迭代协议（保护式）：getiter 不可迭代 → *err=1；iternext 出错 → -1 + *err=1（*out=异常）
static pyl_value x_getiter(pyl_vm* v, pyl_value val, int* err) {
  VM& vm = as_vm(v);
  if (err) *err = 0;
  int rc;
  Value out = prot_call(vm, t_getiter, &val, 1, &rc);
  if (rc) {
    if (err) *err = 1;  // 不可迭代 / __iter__ 抛错：统一按探测失败（同 trygetitem 全吞语义）
    return PYL_NONE;
  }
  return api_ret(vm, out);
}
static int x_iternext(pyl_vm* v, pyl_value it, pyl_value* out, int* err) {
  VM& vm = as_vm(v);
  if (err) *err = 0;
  if (!out) { if (err) *err = 1; return -1; }
  int rc;
  Value r = prot_call(vm, t_iternext, &it, 1, &rc);
  if (rc) {
    *out = api_ret(vm, r);  // 异常对象
    if (err) *err = 1;
    return -1;
  }
  if (r == VAL_UNDEF) {  // 耗尽
    *out = PYL_NONE;
    return 0;
  }
  *out = api_ret(vm, r);
  return 1;
}

// ---- v6：asyncio 事件桥 ----
static int x_aio_watch(pyl_vm* v, void* owner, int fd, uint32_t mask, int64_t token,
                       uint32_t flags) {
  return pyl_aio_watch(as_vm(v), owner, fd, mask, token, flags);
}
static int x_aio_watch_cb(pyl_vm* v, void* owner, int fd, uint32_t mask, int64_t token,
                          uint32_t flags, pyl_cfun_t fn, void* user) {
  VM& vm = as_vm(v);
  PluginObj* owner_obj = (vm.ext_self && owner && vm.ext_self->self == owner) ? vm.ext_self : nullptr;
  return pyl_aio_watch_cb(vm, owner, fd, mask, token, flags, fn, user, owner_obj);
}
static int x_aio_unwatch(pyl_vm* v, void* owner, int fd, uint32_t mask, int64_t token) {
  return pyl_aio_unwatch(as_vm(v), owner, fd, mask, token);
}
static void* x_aio_warm(pyl_vm* v) { return pyl_aio_warm(as_vm(v)); }
static int x_aio_wake(void* h) { return pyl_aio_wake(h) ? 1 : 0; }
static void x_aio_wake_ref(void* h) { pyl_aio_wake_ref(h); }
static void x_aio_wake_unref(void* h) { pyl_aio_wake_unref(h); }
static int x_aio_post(void* h, void* owner, pyl_cfun_t fn, void* user, pyl_value payload,
                      uint32_t flags) {
  return pyl_aio_post(h, owner, fn, user, payload, flags);
}
static int x_aio_running(pyl_vm* v) { return pyl_aio_running(as_vm(v)); }
// v7：插件长循环显式 safepoint 轮询
static void x_gc_poll(pyl_vm* v) { pyl_gc_poll(as_vm(v)); }

// ---- v6：通用 8 槽 ----
static pyl_value x_self_value(pyl_vm* v) {
  VM& vm = as_vm(v);
  return vm.ext_self ? v_ptrv(vm.ext_self) : PYL_NONE;
}
static pyl_value x_find_global(pyl_vm* v, const char* module, const char* name, int* err) {
  VM& vm = as_vm(v);
  if (err) *err = 0;
  if (!name || !*name) { if (err) *err = 1; return PYL_NONE; }
  Dict* scope = vm.builtins;
  if (module && *module && strcmp(module, "builtins") != 0) {
    Value mv;
    if (!dict_get_str(vm, vm.modules, pyl_str_c(vm, module), &mv)) {
      if (err) *err = 1;
      return PYL_NONE;
    }
    if (!v_is_ptr(mv) || v_ptr(mv)->tt != T_MODULE) { if (err) *err = 1; return PYL_NONE; }
    scope = ((Module*)v_ptr(mv))->globals;
  }
  Value out;
  if (!scope || !dict_get_str(vm, scope, pyl_str_c(vm, name), &out)) {
    if (err) *err = 1;
    return PYL_NONE;
  }
  return api_ret(vm, out);
}
static pyl_value x_pcall_kw(pyl_vm* v, pyl_value fn, const pyl_value* args, int n,
                            pyl_value kwdict, int* err) {
  VM& vm = as_vm(v);
  if (err) *err = 0;
  if (n < 0 || (n && !args)) { if (err) *err = 1; return PYL_NONE; }
  Dict* kw = nullptr;
  PinGuard pkw(vm, (Value)kwdict);  // kw 不经 pyl_call_kw 压栈，跨调用须自己挂根
  if (kwdict != PYL_NONE) {
    Value kv = (Value)kwdict;
    if (!v_is_ptr(kv) || v_ptr(kv)->tt != T_DICT) { if (err) *err = 1; return PYL_NONE; }
    kw = (Dict*)v_ptr(kv);
  }
  jmp_buf jb;
  jmp_buf* volatile saved = vm.recover;
  Coroutine* volatile co0 = vm.co;
  CallInfo* volatile ci0 = vm.co->ci;
  uint32_t volatile top0 = vm.co->stack_top;
  uint32_t volatile entry_roots_n = vm.co->roots_n;
  uint32_t volatile pause_d0 = vm.pause_n;
  vm.recover = &jb;
  if (setjmp(jb)) {
    pyl_land_recover(vm, &jb, saved, co0, ci0, top0, entry_roots_n, pause_d0);
    Value e = vm.err;
    vm.err_pending = 0;
    if (err) *err = 1;
    return e;
  }
  Value out = pyl_call_kw(vm, (Value)fn, (Value*)args, (uint32_t)n, kw);
  vm.recover = saved;
  return api_ret(vm, out);
}
static pyl_value x_kwargs(pyl_vm* v) {
  VM& vm = as_vm(v);
  if (!vm.ext_kw) return PYL_NONE;
  Dict* out = pyl_new_dict(vm);
  PinGuard pout(vm, v_ptrv(out));
  Value dictv = v_ptrv(vm.ext_kw);
  Value it = pyl_getiter(vm, dictv);
  PinGuard pit(vm, it);
  Value k;
  while (pyl_iternext(vm, it, &k)) {
    Value val = pyl_getitem(vm, dictv, k);
    dict_set(vm, out, k, val);
  }
  return api_ret(vm, v_ptrv(out));
}
// repr 走保护式（可执行用户代码）
static Value t_repr(VM& vm, uint32_t ab, int, Dict*) {
  return v_ptrv(pyl_repr(vm, vm.co->stack[ab]));
}
static pyl_value x_repr_value(pyl_vm* v, pyl_value val, int* err) {
  VM& vm = as_vm(v);
  if (err) *err = 0;
  int rc;
  Value out = prot_call(vm, t_repr, &val, 1, &rc);
  if (rc) { if (err) *err = 1; return PYL_NONE; }
  return api_ret(vm, out);
}
static int x_isinstance(pyl_vm* v, pyl_value val, pyl_value cls, int* err) {
  VM& vm = as_vm(v);
  if (err) *err = 0;
  Value fn;
  if (!dict_get_str(vm, vm.builtins, pyl_str_c(vm, "isinstance"), &fn)) {
    if (err) *err = 1;
    return -1;
  }
  Value args[2] = {(Value)val, (Value)cls};
  Value out;
  if (pyl_pcall(vm, fn, args, 2, &out)) {  // 0 ok / 1 err
    if (err) *err = 1;
    return -1;
  }
  return out == VAL_TRUE ? 1 : 0;
}
static int x_plugin_self(pyl_vm* v, pyl_value val, const pyl_obj_hooks* hooks, void** out) {
  (void)v;
  if (!out) return 0;
  *out = nullptr;
  Value x = (Value)val;
  if (!v_is_ptr(x) || v_ptr(x)->tt != T_PLUGIN) return 0;
  PluginObj* po = (PluginObj*)v_ptr(x);
  if (!hooks || po->hooks != hooks) return 0;
  *out = po->self;
  return 1;
}
static const char* x_type_name(pyl_vm* v, pyl_value val) {
  return pyl_type_name(as_vm(v), (Value)val);
}

// —— 写侧（类型违约直接抛错——Lua arg error 语义；参数自动 pin 规则 a）
static int x_list_push(pyl_vm* v, pyl_value l, pyl_value val) {
  VM& vm = as_vm(v);
  if (!(v_is_ptr(l) && v_ptr(l)->tt == T_LIST))
    pyl_error(vm, EXC_TYPE, "list_push: not a list");
  list_push(vm, (List*)v_ptr(l), val);
  return 0;
}
static int x_dict_set(pyl_vm* v, pyl_value d, pyl_value k, pyl_value val) {
  VM& vm = as_vm(v);
  if (!(v_is_ptr(d) && v_ptr(d)->tt == T_DICT))
    pyl_error(vm, EXC_TYPE, "dict_set: not a dict");
  // 插件实参可能仅存插件 C 局部：d/k/val 跨 dict_set 内部的重入（实例键 __hash__/__eq__）保活——内核原语不承诺替调用方保活实参，这里必须留根
  PinGuard p1(vm, d);
  PinGuard p2(vm, k);
  PinGuard p3(vm, val);
  dict_set(vm, (Dict*)v_ptr(d), k, val);
  return 0;
}
static int x_module_set(pyl_vm* v, pyl_value m, const char* name, pyl_value val) {
  VM& vm = as_vm(v);
  if (!(v_is_ptr(m) && v_ptr(m)->tt == T_MODULE))
    pyl_error(vm, EXC_TYPE, "module_set: not a module");
  if (!name) pyl_error(vm, EXC_TYPE, "module_set: null name");
  dict_set_str(vm, ((Module*)v_ptr(m))->globals, pyl_str_c(vm, name), val);
  return 0;
}
static int x_setattr(pyl_vm* v, pyl_value obj, const char* name, pyl_value val,
                     int* err) {
  VM& vm = as_vm(v);
  if (!name || !*name) { if (err) *err = 1; return -1; }
  Value a[3] = {obj, v_ptrv(pyl_str_new(vm, name, (uint32_t)strlen(name), false)), val};
  int rc;
  Value out = prot_call(vm, t_setattr, a, 3, &rc);
  if (err) *err = rc;
  (void)out;
  return rc ? -1 : 0;
}
static int x_setitem(pyl_vm* v, pyl_value obj, pyl_value key, pyl_value val,
                     int* err) {
  VM& vm = as_vm(v);
  Value a[3] = {obj, key, val};
  int rc;
  Value out = prot_call(vm, t_setitem, a, 3, &rc);
  if (err) *err = rc;
  (void)out;
  return rc ? -1 : 0;
}

// —— 读侧（指针有效期至下次 api 调用）
static const char* x_str_data(pyl_vm*, pyl_value val, size_t* n) {
  if (n) *n = 0;
  if (!(v_is_ptr(val) && v_ptr(val)->tt == T_STR)) return nullptr;
  Str* s = (Str*)v_ptr(val);
  if (n) *n = s->len;  // 字节数口径（len 是字符数口径——头注双口径警告）
  return s->data;      // 恒 NUL 结尾（string.cpp 分配契约）
}
static const void* x_bytes_data(pyl_vm* v, pyl_value val, size_t* n) {
  if (n) *n = 0;
  if (v_is_byteslike(val)) {
    if (n) *n = v_bl_len(val);
    return v_bl_data(val);
  }
  // memoryview 轮：视图同收。
  if (v_is_memview(val)) {
    VM& vm = as_vm(v);
    MemView* m = (MemView*)v_ptr(val);
    if (m->released || !(m->contig & 1)) return nullptr;  // 契约：出错返回 nullptr，不得从插件 C 帧 longjmp
    const uint8_t* p = nullptr;  // R12
    uint32_t ln;
    if (!pyl_buffer_view(vm, val, &p, &ln)) return nullptr;
    if (n) *n = ln;
    return p;
  }
  return nullptr;
}
static int64_t x_as_int(pyl_vm* v, pyl_value val, int* ok) {
  int64_t out = 0;
  if (v_as_int64(as_vm(v), val, &out)) {  // int48/bool/Int64；BigInt 恒 false
    if (ok) *ok = 1;
    return out;
  }
  if (ok) *ok = 0;
  return 0;
}
static double x_as_float(pyl_vm*, pyl_value val, int* ok) {
  if (ok) *ok = 1;
  Value x = val;
  if (v_is_double(x)) return v_dbl(x);
  if (v_is_int(x)) return (double)v_int(x);
  if (v_is_bool(x)) return x == VAL_TRUE ? 1.0 : 0.0;
  if (v_is_ptr(x) && v_ptr(x)->tt == T_INT64) return (double)((Int64*)v_ptr(x))->v;
  if (ok) *ok = 0;  // bigint（超域）与其余类型——v1 不做 __float__ 强转
  return 0.0;
}
static int64_t x_len(pyl_vm* v, pyl_value val, int* err) {
  VM& vm = as_vm(v);
  Value x = val;
  if (err) *err = 0;
  if (v_is_ptr(x)) {
    switch (v_ptr(x)->tt) {  // 内建定长类型：直读（永不抛错、不执行脚本）
      case T_STR: case T_BYTES: case T_BYTEARRAY: case T_LIST: case T_DICT:
      case T_TUPLE: case T_SET:
        return (int64_t)pyl_len(vm, x);
      default: break;
    }
  }
  int rc;
  Value out = prot_call(vm, t_len, &x, 1, &rc);  // instance __len__ 保护式
  if (rc) { if (err) *err = 1; return -1; }
  int64_t n = -1;
  return v_as_int64(vm, out, &n) ? n : -1;
}
static pyl_value x_getattr(pyl_vm* v, pyl_value obj, const char* name, int* err) {
  VM& vm = as_vm(v);
  if (err) *err = 0;
  if (!name || !*name) { if (err) *err = 1; return PYL_NONE; }
  Value a[2] = {obj, v_ptrv(pyl_str_new(vm, name, (uint32_t)strlen(name), false))};
  int rc;
  Value out = prot_call(vm, t_getattr, a, 2, &rc);
  if (rc && err) *err = 1;
  return api_ret(vm, out);
}
static pyl_value x_getitem(pyl_vm* v, pyl_value obj, pyl_value key, int* err) {
  VM& vm = as_vm(v);
  if (err) *err = 0;
  Value a[2] = {obj, key};
  int rc;
  pyl_value out = prot_call(vm, t_getitem, a, 2, &rc);
  if (rc && err) *err = 1;
  return api_ret(vm, out);
}

// —— 调用与抛错
static pyl_value x_pcall(pyl_vm* v, pyl_value fn, const pyl_value* args, int n,
                         int* err) {
  VM& vm = as_vm(v);
  if (n < 0 || n > 4096) { if (err) *err = 1; return PYL_NONE; }
  if (n && !args) { if (err) *err = 1; return PYL_NONE; }
  Value out;
  int rc = pyl_pcall(vm, fn, (Value*)args, (uint32_t)n, &out);
  if (err) *err = rc;
  return api_ret(vm, out);
}
// v3：受保护原生调用。fn 是插件侧 C 回调，整段运行在 pyl_pcall_native 的 setjmp 落点内，
// 使 new_*/list_push/getitem 等可能 OOM longjmp 的调用不会穿透外部 C/libffi 栈帧。
namespace {
struct PcallNativeCtx {
  int (*fn)(pyl_vm*, void*);
  void* ud;
};
static void x_pcall_native_adapter(VM& vm, void* ud) {
  PcallNativeCtx* c = (PcallNativeCtx*)ud;
  c->fn((pyl_vm*)(void*)&vm, c->ud);
}
}  // namespace
static int x_pcall_native(pyl_vm* v, int (*fn)(pyl_vm*, void*), void* ud,
                          pyl_value* err) {
  if (err) *err = PYL_NONE;
  if (!fn) return 1;
  PcallNativeCtx c{fn, ud};
  Value out = VAL_NONE;
  int rc = pyl_pcall_native(as_vm(v), x_pcall_native_adapter, &c, &out);
  if (rc && err) *err = out;
  return rc;
}
static void x_raise(pyl_vm* v, const char* fmt, ...) {
  VM& vm = as_vm(v);
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  pyl_error(vm, EXC_RUNTIME, "%s", buf);  // noreturn（longjmp——调用点须可放弃）
}
static void x_raise_value(pyl_vm* v, pyl_value exc) {
  pyl_throw(as_vm(v), exc);  // v2：抛既有异常对象（noreturn——同 x_raise 调用点纪律）
}

// —— 生命周期：ABI pin 是 VM 级持久根（跨 native 返回有效），与协程 HandleScope 的栈式根分离
static void pin_grow_values(VM& vm) {
  uint32_t nc = vm.pins_cap ? vm.pins_cap * 2 : 64;
  vm.pins = (Value*)pyl_realloc_checked(vm, vm.pins, (size_t)vm.pins_cap * sizeof(Value),
                                        (size_t)nc * sizeof(Value));
  for (uint32_t i = vm.pins_cap; i < nc; i++) vm.pins[i] = VAL_UNDEF;
  vm.pins_cap = nc;
}
static void pin_grow_free(VM& vm) {
  uint32_t nc = vm.pin_free_cap ? vm.pin_free_cap * 2 : 64;
  vm.pin_free = (uint32_t*)pyl_realloc_checked(vm, vm.pin_free,
                                               (size_t)vm.pin_free_cap * sizeof(uint32_t),
                                               (size_t)nc * sizeof(uint32_t));
  vm.pin_free_cap = nc;
}
static void pin_scope_push(VM& vm, uint32_t handle) {
  if (vm.pin_scope_n == vm.pin_scope_cap) {
    uint32_t nc = vm.pin_scope_cap ? vm.pin_scope_cap * 2 : 64;
    vm.pin_scope = (uint32_t*)pyl_realloc_checked(vm, vm.pin_scope,
                                                  (size_t)vm.pin_scope_cap * sizeof(uint32_t),
                                                  (size_t)nc * sizeof(uint32_t));
    vm.pin_scope_cap = nc;
  }
  vm.pin_scope[vm.pin_scope_n++] = handle;
}
static int x_pin(pyl_vm* v, pyl_value val) {
  VM& vm = as_vm(v);
  if (val == PYL_UNDEF) return -1;  // 哨兵不可 pin
  uint32_t idx;
  if (vm.pin_free_n) {
    idx = vm.pin_free[--vm.pin_free_n];
  } else {
    if (vm.pins_n == vm.pins_cap) pin_grow_values(vm);
    idx = vm.pins_n++;
  }
  vm.pins[idx] = (Value)val;
  int handle = (int)(idx + 1);
  if (vm.pin_scope_depth) pin_scope_push(vm, (uint32_t)handle);
  return handle;
}
static void x_unpin(pyl_vm* v, int handle) {
  VM& vm = as_vm(v);
  if (handle <= 0) return;
  uint32_t idx = (uint32_t)handle - 1;
  if (idx >= vm.pins_n || vm.pins[idx] == VAL_UNDEF) return;  // 陈旧/重复 unpin：忽略
  vm.pins[idx] = VAL_UNDEF;
  if (vm.pin_free_n == vm.pin_free_cap) pin_grow_free(vm);
  vm.pin_free[vm.pin_free_n++] = idx;
}
// v7 表尾追加：pin 作用域。mark 记下当前作用域句柄水位；release 批量 unpin 作用域内的
// api->pin（不影响作用域外/已显式 unpin 的持久 pin）。
static uint32_t x_roots_mark(pyl_vm* v) {
  VM& vm = as_vm(v);
  uint32_t mark = vm.pin_scope_n;
  vm.pin_scope_depth++;
  return mark;
}
static void x_roots_release(pyl_vm* v, uint32_t mark) {
  VM& vm = as_vm(v);
  if (mark > vm.pin_scope_n) mark = vm.pin_scope_n;  // 防御：不越过当前水位
  while (vm.pin_scope_n > mark) x_unpin(v, (int)vm.pin_scope[--vm.pin_scope_n]);
  if (vm.pin_scope_depth) vm.pin_scope_depth--;
}

// —— v4：per-VM 插件私有状态
static void* x_vm_state_get(pyl_vm* v, const void* key) {
  if (!v || !key) return nullptr;
  for (ExtStateNode* n = (ExtStateNode*)as_vm(v).ext_states; n; n = n->next)
    if (n->key == key) return n->state;
  return nullptr;
}
static int x_vm_state_set(pyl_vm* v, const void* key, void* state, void (*free_fn)(void*)) {
  if (!v || !key) return -1;
  VM& vm = as_vm(v);
  for (ExtStateNode* n = (ExtStateNode*)vm.ext_states; n; n = n->next)
    if (n->key == key) {
      void* old = n->state;
      void (*old_free)(void*) = n->free_fn;
      n->state = state;
      n->free_fn = free_fn;
      if (old_free) old_free(old);  // 替换语义：旧状态先释放（回调不得触碰 VM/api）
      return 0;
    }
  ExtStateNode* n = (ExtStateNode*)malloc(sizeof(ExtStateNode));
  if (!n) return -1;
  n->key = key;
  n->state = state;
  n->free_fn = free_fn;
  n->next = (ExtStateNode*)vm.ext_states;
  vm.ext_states = n;
  return 0;
}

}  // namespace

// vm_destroy：释放插件私有状态链。调用点固定在 gc_free_all 之后——T_PLUGIN 的 free 钩子
// （如 ctypes 闭包归还空闲槽）此时已执行完，状态仍然有效。
void pyl_vm_state_destroy(VM& vm) {
  ExtStateNode* n = (ExtStateNode*)vm.ext_states;
  vm.ext_states = nullptr;
  while (n) {
    ExtStateNode* next = n->next;
    if (n->free_fn) n->free_fn(n->state);
    free(n);
    n = next;
  }
}

// ABI v5：插件对象 __call__ 钩子分发。与 ext_trampoline 同型——设置 ext 帧上下文供
// api->arg/nargs/kwarg 读取；钩子内抛错（longjmp）经本地落点恢复上下文后重抛。
Value pyl_ext_plugin_call(VM& vm, PluginObj* po, uint32_t args_base, int nargs, Dict* kw) {
  const pyl_obj_hooks* hk = po->hooks;
  uint32_t volatile save_base = vm.ext_args_base;
  int32_t  volatile save_n = vm.ext_nargs;
  Dict*    volatile save_kw = vm.ext_kw;
  PluginObj* volatile save_self = vm.ext_self;
  vm.ext_args_base = args_base;
  vm.ext_nargs = nargs;
  vm.ext_kw = kw;
  vm.ext_self = po;
  jmp_buf jb;
  jmp_buf* volatile saved = vm.recover;
  Coroutine* volatile co0 = vm.co;
  CallInfo* volatile ci0 = vm.co->ci;
  uint32_t volatile top0 = vm.co->stack_top;
  uint32_t volatile entry_roots_n = vm.co->roots_n;
  uint32_t volatile pause_d0 = vm.pause_n;
  if (setjmp(jb)) {
    pyl_land_recover(vm, &jb, saved, co0, ci0, top0, entry_roots_n, pause_d0);
    vm.ext_self = save_self;
    vm.ext_args_base = save_base;
    vm.ext_nargs = save_n;
    vm.ext_kw = save_kw;
    pyl_throw(vm, vm.err);
  }
  vm.recover = &jb;
  Value r = hk->call(&pyl_ext_api_v1, (pyl_vm*)(void*)&vm, args_base, nargs,
                     (pyl_kw*)kw, po->self);
  vm.ext_self = save_self;
  vm.recover = saved;
  vm.ext_args_base = save_base;
  vm.ext_nargs = save_n;
  vm.ext_kw = save_kw;
  return r;
}

// API 表实例（v5；object.cpp T_PLUGIN 分发共用——pyl.h extern 声明）
const pyl_ApiV1 pyl_ext_api_v1 = {
    PYL_ABI_VERSION,
    x_arg, x_nargs, x_kwarg,
    x_typeof, x_truth,
    x_new_int, x_new_float, x_new_str, x_new_bytes, x_new_list, x_new_dict,
    x_new_module, x_new_function, x_new_object,
    x_list_push, x_dict_set, x_module_set, x_setattr, x_setitem,
    x_str_data, x_bytes_data, x_as_int, x_as_float, x_len, x_getitem, x_getattr,
    x_pcall, x_raise,
    x_pin, x_unpin,
    x_raise_value, x_new_int_u64, x_as_int_u64,
    x_pcall_native,
    x_vm_state_get, x_vm_state_set,
    x_new_tuple, x_new_set, x_new_exception, x_raise_exception, x_barrier,
    x_getiter, x_iternext,
    // v6：asyncio 事件桥 8 槽
    x_aio_watch, x_aio_unwatch, x_aio_warm, x_aio_wake, x_aio_wake_ref, x_aio_wake_unref,
    x_aio_post, x_aio_running,
    // v6：通用 8 槽
    x_self_value, x_find_global, x_pcall_kw, x_kwargs, x_repr_value,
    x_isinstance, x_plugin_self, x_type_name,
    // v6 同版本表尾追加：就绪回调
    x_aio_watch_cb,
    // v7：精确根 safepoint 轮询
    x_gc_poll,
    // v7 同版本表尾追加：RootFrame 作用域
    x_roots_mark, x_roots_release,
};

// ---- loadlib(path, symbol) 内建 ----
// f = loadlib("x.pil", "pyl_module_x") → 可调用（调用执行入口）loadlib("x.pil", "*")                → 仅加载链接，返回 True（Lua 语义）
static Value n_loadlib(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs != 2 ||
      !(v_is_ptr(vm.co->stack[args_base]) && v_ptr(vm.co->stack[args_base])->tt == T_STR) ||
      !(v_is_ptr(vm.co->stack[args_base + 1]) && v_ptr(vm.co->stack[args_base + 1])->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "loadlib expects (path: str, symbol: str)");
  Str* path = (Str*)v_ptr(vm.co->stack[args_base]);
  Str* sym = (Str*)v_ptr(vm.co->stack[args_base + 1]);
  char errbuf[256];
  void* lib = pyl_dylib_open(path->data, errbuf, (int)sizeof errbuf);
  if (!lib)
    pyl_error(vm, EXC_IMPORT, "loadlib: could not load library '%s': %s",
              path->data, errbuf[0] ? errbuf : "unknown error");
  if (sym->len == 1 && sym->data[0] == '*')  // 仅链接
    return VAL_TRUE;
  void* fn = pyl_dylib_sym(lib, sym->data);
  if (!fn)
    pyl_error(vm, EXC_IMPORT, "loadlib: symbol '%s' not found in library '%s'",
              sym->data, path->data);
  // ABI 版本探测（可选符号；未导出视为 v1）。
  void* vfn = pyl_dylib_sym(lib, "pyl_abi_version");
  if (vfn) {
    int pv = ((int (*)(void))vfn)();
    if (pv > PYL_ABI_VERSION)
      pyl_error(vm, EXC_IMPORT,
                "loadlib: ABI version mismatch in library '%s' (plugin %d, host %d)",
                path->data, pv, PYL_ABI_VERSION);
  }
  return v_ptrv(make_ext_native(vm, fn, nullptr, sym->data));
}

// 已解析入口符号 → 可调用 Native（import .pil 分支共用）
Value pyl_ext_wrap_entry(VM& vm, void* fn, void* user, const char* name) {
  return v_ptrv(make_ext_native(vm, fn, user, name));
}

Value native_register_module(VM& vm, const char* modname) {
  // B 级：构造窗挂根 + 先清字段（宿主建模块统一入口）
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  m->name = nullptr;
  m->globals = nullptr;
  m->name = pyl_str_c(vm, modname);
  m->globals = pyl_new_dict(vm);
  dict_set_str(vm, m->globals, pyl_str_c(vm, "__name__"), v_ptrv(m->name));
  dict_set_str(vm, vm.modules, m->name, v_ptrv(m));
  return v_ptrv(m);
}

void rt_register_loadlib(VM& vm) {
  pyl_reg_native(vm, vm.builtins, "loadlib", n_loadlib);
}

}  // namespace pyl

// loadlib.cpp — 二进制扩展库（.pil）：loadlib 内建 + pyl_ApiV1 实现 + T_PLUGIN
// 对象构造 + 插件入口包装。语义仿 Lua 5.4 package.loadlib（ABI 契约全文见
// host/pylua_ext.h 头注）。
//
// trampoline 架构：脚本侧拿到的可调用值是 T_NATIVE{fn=ext_trampoline,
// user=ExtFn 盒}；调用时转发到插件 pyl_cfun_t（api 表首参传入），并保存/恢复
// vm.ext_* 帧上下文（api->arg/nargs/kwarg 数据源；嵌套"插件→pcall→脚本→插件"
// 经保存/恢复自然形成栈式切换）。ExtFn 盒 immortal malloc：库永不卸载 → 函数
// 指针恒有效，每个导出函数几字节、进程级不释放（docs/插件开发.md 契约）。
//
// 保护式 api（truth/len/getattr/getitem/setattr/setitem/pcall）：经临时 thunk
// Native + pyl_pcall 实现——异常被 setjmp 拦下经 err 出参带回（异常对象为返回
// 值），longjmp 不穿插件帧（插件可能持有需清理的 C 资源）。
//
// pin 纪律（规则 a）：分配性/执行脚本性 api 函数入口 pin 全部 pyl_value 参数、
// 出口 unpin。现状 gc_check 仅在 VM 指令边界（gc_alloc/容器写本身不触发 GC，
// 真实安全点只有 pcall 族）——pin 是对未来调用点演进的保险带与对插件文档
// 契约的兑现，开销两次栈槽写。
#include "../pyl.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace pyl {

namespace {

// 插件函数盒（immortal——进程级不释放）
struct ExtFn {
  void* fn;
  void* user;
};

inline VM& as_vm(pyl_vm* v) { return *(VM*)(void*)v; }  // notneedpin

// ---- trampoline：T_NATIVE.fn 壳 → 插件 pyl_cfun_t ----
Value ext_trampoline(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  Native* n = (Native*)v_ptr(vm.co->stack[args_base - 1]);  // 被调槽（调用约定）
  ExtFn* e = (ExtFn*)n->user;
  uint32_t save_base = vm.ext_args_base;
  int32_t  save_n = vm.ext_nargs;
  Dict*    save_kw = vm.ext_kw;
  vm.ext_args_base = args_base;
  vm.ext_nargs = nargs;
  vm.ext_kw = kw;
  // 本地落点（2026-11-26，审核报告致命 31）：插件直接 api->raise / raise_value 会 longjmp
  // 跳过下方的恢复，ext_* 残留本帧的值——外层插件（经 api->pcall 调到本函数的那一层）随后
  // 用 x_arg / x_kwarg 读到已弹帧的栈基址与不再被挂根的 kw 字典。落地先恢复再重抛
  jmp_buf jb;
  jmp_buf* volatile saved = vm.recover;
  Coroutine* volatile co0 = vm.co;
  CallInfo* volatile ci0 = vm.co->ci;
  uint32_t volatile top0 = vm.co->stack_top;
  uint32_t volatile hc0 = vm.host_calls;
  uint32_t volatile pause_d0 = vm.pause_n;  // GcPause 登记栈水位（setjmp 之后不再改）
  if (setjmp(jb)) {
    pyl_land_recover(vm, &jb, saved, co0, ci0, top0, hc0, pause_d0);
    vm.ext_args_base = save_base;
    vm.ext_nargs = save_n;
    vm.ext_kw = save_kw;
    pyl_throw(vm, vm.err);
  }
  vm.recover = &jb;
  Value r = ((pyl_cfun_t)e->fn)(&pyl_ext_api_v1, (pyl_vm*)(void*)&vm,
                                args_base, nargs, (pyl_kw*)kw, e->user);
  vm.recover = saved;
  vm.ext_args_base = save_base;
  vm.ext_nargs = save_n;
  vm.ext_kw = save_kw;
  return r;
}

// 插件入口/函数 → 可调用 Native（ExtFn 盒 immortal；name 仅诊断显示）
Native* make_ext_native(VM& vm, void* fn, void* user, const char* name) {
  ExtFn* e = (ExtFn*)malloc(sizeof(ExtFn));
  if (!e) pyl_error(vm, EXC_RUNTIME, "loadlib: out of memory");
  e->fn = fn;
  e->user = user;
  // 先清字段（gc_alloc 不清零）；到入表之间只有分配——不是 GC 点，无需挂根（2026-11-25 起）
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = nullptr;
  n->name = pyl_str_c(vm, name ? name : "extfn");
  n->fn = ext_trampoline;
  n->user = e;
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

static Native* make_thunk(VM& vm, NativeFn fn) {  // notneedpin
  // B 级（2026-11-23）：构造窗挂根 + 先清字段（prot_call 注释已知情，thunk 自身补齐）
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = nullptr;
  n->name = pyl_str_c(vm, "__ext_thunk__");
  n->fn = fn;
  n->user = nullptr;
  return n;
}

// 保护执行 thunk(a[0..n])：rc=0 out=结果；rc=1 out=异常对象（不 longjmp 穿插件帧）。
// 传不钉（2026-11-25）：实参与 thunk 只作为实参传给 pyl_pcall——入口先压栈成根；
// make_thunk 只分配不重入。此前"先 pin 实参（规则 a）"的句柄数组与 thunk pin 退役。
// 上界防御（2026-11-23）：现调用面恒 n≤3（t_* thunk 族）——防未来 api 扩展无声踩栈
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

// —— 实参（仅在本函数/入口调用内有效；实参区在协程栈上有根）——
static pyl_value x_arg(pyl_vm* v, int i) {  // notneedpin
  VM& vm = as_vm(v);
  if (i < 0 || (uint32_t)i >= (uint32_t)vm.ext_nargs) return PYL_UNDEF;
  return vm.co->stack[vm.ext_args_base + (uint32_t)i];
}
static int x_nargs(pyl_vm* v) { return as_vm(v).ext_nargs; }  // notneedpin
static pyl_value x_kwarg(pyl_vm* v, const char* name) {  // notneedpin
  VM& vm = as_vm(v);
  if (!vm.ext_kw || !name) return PYL_UNDEF;
  Value out;
  if (dict_get_str(vm, vm.ext_kw, pyl_str_c(vm, name), &out)) return out;
  return PYL_UNDEF;
}

// —— 类型与判定 ——
static int x_typeof(pyl_vm*, pyl_value val) {  // notneedpin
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
    // 装盒的整数（超出 48 位的整数与全部 bigint 都是 T_INT64 / T_BIGINT 对象；2026-11-26，审核报告高危 35）
    case T_INT64: case T_BIGINT: return PYL_T_INT;
    default: return PYL_T_OTHER;
  }
}
static int x_truth(pyl_vm* v, pyl_value val, int* err) {
  VM& vm = as_vm(v);
  Value x = val;
  if (err) *err = 0;
  if (v_is_ptr(x) && v_ptr(x)->tt == T_PLUGIN) return 1;  // 恒真
  if (v_is_ptr(x) && v_ptr(x)->tt == T_INSTANCE) {
    int rc;
    Value out = prot_call(vm, t_truth, &x, 1, &rc);  // __bool__/__len__ 可执行脚本
    if (rc) { if (err) *err = 1; return 0; }
    return out == VAL_TRUE;
  }
  return pyl_truthy(vm, x) ? 1 : 0;  // 内建类型真值（不执行脚本、永不抛错）
}

// —— 构造 ——
static pyl_value x_new_int(pyl_vm* v, int64_t i) { return pyl_int(as_vm(v), i); }  // notneedpin
// notneedpin
static pyl_value x_new_int_u64(pyl_vm* v, uint64_t u) {  // v2：u64 全正域（超域升 bigint）
  VM& vm = as_vm(v);
  if (u <= (uint64_t)INT64_MAX) return pyl_int(vm, (int64_t)u);
  return bi_canonical(vm, bi_from_u64(vm, u));
}
// notneedpin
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
// notneedpin
static pyl_value x_new_float(double d) { return v_dblv(d); }  // 无分配（NaN 归一化）
static pyl_value x_new_str(pyl_vm* v, const char* s, size_t n) {  // notneedpin
  VM& vm = as_vm(v);
  if (!s) { s = ""; n = 0; }
  if (n > 0xFFFFFFFFull) pyl_error(vm, EXC_VALUE, "new_str: too long");
  return v_ptrv(pyl_str_new(vm, s, (uint32_t)n, false));
}
static pyl_value x_new_bytes(pyl_vm* v, const void* p, size_t n) {  // notneedpin
  VM& vm = as_vm(v);
  if (!p) { p = ""; n = 0; }
  if (n > 0xFFFFFFFFull) pyl_error(vm, EXC_VALUE, "new_bytes: too long");
  return v_ptrv(pyl_new_bytes(vm, p, (uint32_t)n));
}
static pyl_value x_new_list(pyl_vm* v) { return v_ptrv(pyl_new_list(as_vm(v))); }  // notneedpin
static pyl_value x_new_dict(pyl_vm* v) { return v_ptrv(pyl_new_dict(as_vm(v))); }  // notneedpin
static pyl_value x_new_module(pyl_vm* v, const char* name) {  // notneedpin
  VM& vm = as_vm(v);
  // 先清字段（gc_alloc 不清零）；到返回之间只有分配——不是 GC 点，无需挂根
  //（2026-11-25 起；插件 API 面，宿主随时可调）
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  m->name = nullptr;
  m->globals = nullptr;
  m->name = pyl_str_c(vm, name ? name : "plugin");
  m->globals = pyl_new_dict(vm);
  dict_set_str(vm, m->globals, pyl_str_c(vm, "__name__"), v_ptrv(m->name));
  return v_ptrv(m);
}
static pyl_value x_new_function(pyl_vm* v, pyl_cfun_t fn, void* user) {
  return v_ptrv(make_ext_native(as_vm(v), (void*)fn, user, nullptr));
}
static pyl_value x_new_object(pyl_vm* v, const pyl_obj_hooks* hooks, void* self) {  // notneedpin
  VM& vm = as_vm(v);
  if (!hooks || hooks->struct_size < sizeof(pyl_obj_hooks))
    pyl_error(vm, EXC_VALUE, "new_object: bad hooks table");
  PluginObj* po = (PluginObj*)gc_alloc(vm, T_PLUGIN, sizeof(PluginObj));
  po->hooks = hooks;
  po->self = self;
  return v_ptrv(po);
}

// —— 写侧（类型违约直接抛错——Lua arg error 语义；参数自动 pin 规则 a）——
static int x_list_push(pyl_vm* v, pyl_value l, pyl_value val) {  // notneedpin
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
  // 插件实参可能仅存插件 C 局部：d/k/val 跨 dict_set 内部的重入（实例键 __hash__/__eq__）
  // 保活——内核原语不承诺替调用方保活实参，这里必须留根
  PinGuard p1(vm, d);
  PinGuard p2(vm, k);
  PinGuard p3(vm, val);
  dict_set(vm, (Dict*)v_ptr(d), k, val);
  return 0;
}
static int x_module_set(pyl_vm* v, pyl_value m, const char* name, pyl_value val) {  // notneedpin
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

// —— 读侧（指针有效期至下次 api 调用）——
static const char* x_str_data(pyl_vm*, pyl_value val, size_t* n) {  // notneedpin
  if (n) *n = 0;
  if (!(v_is_ptr(val) && v_ptr(val)->tt == T_STR)) return nullptr;
  Str* s = (Str*)v_ptr(val);
  if (n) *n = s->len;  // 字节数口径（len() 是字符数口径——头注双口径警告）
  return s->data;      // 恒 NUL 结尾（string.cpp 分配契约）
}
static const void* x_bytes_data(pyl_vm*, pyl_value val, size_t* n) {  // notneedpin
  if (n) *n = 0;
  if (!v_is_byteslike(val)) return nullptr;
  if (n) *n = v_bl_len(val);
  return v_bl_data(val);
}
static int64_t x_as_int(pyl_vm* v, pyl_value val, int* ok) {  // notneedpin
  int64_t out = 0;
  if (v_as_int64(as_vm(v), val, &out)) {  // int48/bool/Int64；BigInt 恒 false
    if (ok) *ok = 1;
    return out;
  }
  if (ok) *ok = 0;
  return 0;
}
static double x_as_float(pyl_vm*, pyl_value val, int* ok) {  // notneedpin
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
  return v_is_int(out) ? v_int(out) : -1;
}
static pyl_value x_getattr(pyl_vm* v, pyl_value obj, const char* name, int* err) {
  VM& vm = as_vm(v);
  // err 是入出参：成功路径也要清零（2026-11-26，审核报告高危 35——原先只在出错时置 1，
  // 调用方复用同一个变量时上一轮的 1 会把本次成功误判成失败；同文件 x_truth / x_len / x_pcall 同口径）
  if (err) *err = 0;
  if (!name || !*name) { if (err) *err = 1; return PYL_NONE; }
  Value a[2] = {obj, v_ptrv(pyl_str_new(vm, name, (uint32_t)strlen(name), false))};
  int rc;
  Value out = prot_call(vm, t_getattr, a, 2, &rc);
  if (rc && err) *err = 1;
  return out;  // rc=1 → out=异常对象（err 统一"抛错中"语义：AttributeError 与
               // getter 内其它异常不区分——需区分时对返回值查 __class__；docs）
}
static pyl_value x_getitem(pyl_vm* v, pyl_value obj, pyl_value key, int* err) {
  VM& vm = as_vm(v);
  if (err) *err = 0;  // 同上
  Value a[2] = {obj, key};
  int rc;
  pyl_value out = prot_call(vm, t_getitem, a, 2, &rc);
  if (rc && err) *err = 1;
  return out;
}

// —— 调用与抛错 ——
static pyl_value x_pcall(pyl_vm* v, pyl_value fn, const pyl_value* args, int n,
                         int* err) {
  VM& vm = as_vm(v);
  if (n < 0 || n > 4096) { if (err) *err = 1; return PYL_NONE; }
  if (n && !args) { if (err) *err = 1; return PYL_NONE; }
  // fn 与全部 args 在 pyl_pcall 入口复制入协程栈（成根）之前没有 GC 点——分配点不是
  // GC 点，无需逐个 pin 预挂根（2026-11-25；原"规则 a"的 pin 数组随之退役）
  Value out;
  int rc = pyl_pcall(vm, fn, (Value*)args, (uint32_t)n, &out);
  if (err) *err = rc;
  return out;
}
static void x_raise(pyl_vm* v, const char* fmt, ...) {  // notneedpin
  VM& vm = as_vm(v);
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  pyl_error(vm, EXC_RUNTIME, "%s", buf);  // noreturn（longjmp——调用点须可放弃）
}
static void x_raise_value(pyl_vm* v, pyl_value exc) {  // notneedpin
  pyl_throw(as_vm(v), exc);  // v2：抛既有异常对象（noreturn——同 x_raise 调用点纪律）
}

// —— 生命周期 ——
static int x_pin(pyl_vm* v, pyl_value val) {  // notneedpin
  return (int)gc_pin(as_vm(v), val);
}
static void x_unpin(pyl_vm* v, int handle) {  // notneedpin
  if (handle < 0) return;
  gc_unpin(as_vm(v), (uint32_t)handle);
}

}  // namespace

// API 表实例（v2；object.cpp T_PLUGIN 分发共用——pyl.h extern 声明）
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
};

// ---- loadlib(path, symbol) 内建 ----
//   f = loadlib("x.pil", "pyl_module_x") → 可调用（调用执行入口）
//   loadlib("x.pil", "*")                → 仅加载链接，返回 True（Lua 语义）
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
  // ABI 版本探测（可选符号；未导出视为 v1）。v2 起门放宽为 plugin ≤ host 放行
  //（表尾追加单调向后兼容）；plugin 更新于宿主才拒载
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

// v0.12：new_module 的注册版兄弟（pyl.h 既有声明落地——创建并注册进 vm.modules，
// 宿主/native 层建模块的统一入口；x_new_module 为"只建不注册"变体）
Value native_register_module(VM& vm, const char* modname) {  // notneedpin
  // B 级（2026-11-23）：构造窗挂根 + 先清字段（宿主建模块统一入口）
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  m->name = nullptr;
  m->globals = nullptr;
  m->name = pyl_str_c(vm, modname);
  m->globals = pyl_new_dict(vm);
  dict_set_str(vm, m->globals, pyl_str_c(vm, "__name__"), v_ptrv(m->name));
  dict_set_str(vm, vm.modules, m->name, v_ptrv(m));
  return v_ptrv(m);
}

void rt_register_loadlib(VM& vm) {  // notneedpin
  // B 级（2026-11-23）：构造窗挂根 + 先清字段
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = nullptr;
  n->name = pyl_str_c(vm, "loadlib");
  n->fn = n_loadlib;
  n->user = nullptr;
  dict_set_str(vm, vm.builtins, n->name, v_ptrv(n));
}

}  // namespace pyl

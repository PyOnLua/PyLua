// pylua_api.h — C++ 宿主嵌入 API（header-only，技术方案 §10）。
// 兼容内核约束（-fno-exceptions -fno-rtti）。
//
//   pylua::Engine eng;
//   eng.def("add", &add_impl);                       // 全局函数（函数指针）
//   eng.def_fn("mul", [](int a, int b) { return a * b; });  // lambda（有捕获亦可，引擎保活）
//   eng.def_class<Vec2>("Vec2")
//       .ctor<double, double>()
//       .def("length", &Vec2::length)
//       .def_readonly("x", &Vec2::x);
//   eng.run_file("app.pyl");
//   double r = eng.call<double>("__main__", "compute", 3, 4);
//
// 机制：Native.user 携带目标载荷；Thunk<Sig>::call 经 stack[args_base-1]（恒为被调
// Native 本体）取回 self。对象生命周期由 Engine 持有，脚本侧仅持 __ptr 句柄。

#pragma once
#include "../pyl.h"
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>
#include <utility>

namespace pylua {

using namespace pyl;

class Engine;

// ---------------- 值转换 ----------------
template <typename T>
struct Conv;

template <> struct Conv<int64_t> {
  static Value to(VM& vm, int64_t v) { return pyl_int(vm, v); }
  static int64_t from(VM& vm, Value v) {
    int64_t i;
    if (!v_as_int64(vm, v, &i)) pyl_error(vm, EXC_TYPE, "expected int");
    return i;
  }
};
template <> struct Conv<int> {
  static Value to(VM& vm, int v) { return pyl_int(vm, v); }
  static int from(VM& vm, Value v) { return (int)Conv<int64_t>::from(vm, v); }
};
template <> struct Conv<double> {
  static Value to(VM&, double v) { return v_dblv(v); }
  // 非数值抛 TypeError（2026-11-25，审核报告"高危 4"）：此前 v_as_double 静默给 0.0——脚本返回
  // 字符串 / None 时宿主拿到 0.0 而不是错误。与同文件 Conv<int64_t>::from 的 "expected int" 同口径
  static double from(VM& vm, Value v) {
    double d;
    if (!v_as_double_chk(vm, v, &d)) pyl_error(vm, EXC_TYPE, "expected float");
    return d;
  }
};
template <> struct Conv<bool> {
  static Value to(VM&, bool v) { return v ? VAL_TRUE : VAL_FALSE; }
  static bool from(VM& vm, Value v) { return pyl_truthy(vm, v); }
};
template <> struct Conv<std::string> {
  static Value to(VM& vm, const std::string& v) {
    return v_ptrv(pyl_str_new(vm, v.data(), (uint32_t)v.size(), false));
  }
  static std::string from(VM& vm, Value v) {
    Str* s = pyl_strvalue(vm, v);
    return std::string(s->data, s->len);
  }
};
template <> struct Conv<const char*> {
  static Value to(VM& vm, const char* v) {
    return v_ptrv(pyl_str_new(vm, v, (uint32_t)strlen(v), false));
  }
  // 🔴出借指针契约：返回的 data 指针仅在下一次可能分配/重入脚本（pyl_call/
  // dict_set/pyl_strvalue 等）之前有效——任何此类调用后旧指针须重取（插件 ABI
  // str_data 同口径，见 pylua_ext.h；宿主侧 2026-11-23 补标）
  static const char* from(VM& vm, Value v) { return pyl_strvalue(vm, v)->data; }
};

// ---------------- STL 容器族（模板递归 → 任意嵌套）----------------
// to 方向填装纪律：容器在建→填期间挂根（Rooted——2026-11-25 去句柄化轮起为守卫形态，
// 不再手配 pin/unpin）。理由：元素转换 Conv<T>::to 对用户注册的类型可能跑脚本（GC 点），
// 此时"建了一半的容器"可能只在调用方 C 局部——所以容器本身挂根；dict 键另设短根
//（PinGuard）：键转完到 dict_set 之间隔着值的转换。str/int 等纯分配的元素转换本身
// 不触发回收（分配点不是 GC 点），这里的根是对任意 T 都成立的保守写法。
// from 方向（2026-11-26 更正，审核报告致命 33）：标量转换不分配，但 string / 用户类型的
// 转换会重入脚本（实例 __str__、注册的 Conv）——①调用点在转换前钉住返回值本身（见
// Engine::call_of），②容器 from 先把元素拷进局部数组并挂根，转换期间不再读原容器的内部结构。
// from 严格口径：vector 只收 list、pair/tuple 只收 tuple（不符 TypeError）——
// 与 Python 的 list/tuple 类型分野一致，映射保持双射。
template <typename T>
struct Conv<std::vector<T>> {
  static Value to(VM& vm, const std::vector<T>& v) {
    Rooted<List*> l(vm, pyl_new_list(vm));  // 容器跨填装保活
    if (!v.empty()) {  // 批量预分配（2026-11-28 批次3c）：已知元素数一次到位，
      // 免倍增 realloc 的对数轮次与累计 ~2n 槽搬运——数值元素（Conv 无分配）时
      // 循环退化为纯直写
      l->items = (Value*)pyl_realloc_checked(vm, l->items, 0,
                                             (size_t)v.size() * sizeof(Value));
      l->cap = (uint32_t)v.size();
    }
    for (const T& e : v) list_push(vm, l, Conv<T>::to(vm, e));
    return v_ptrv(l);
  }
  static std::vector<T> from(VM& vm, Value v) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_LIST))
      pyl_error(vm, EXC_TYPE, "expected list");
    List* l = (List*)v_ptr(v);
    // 元素先拷进局部数组并挂根，再逐个转换（2026-11-26，审核报告致命 33）：元素转换可重入
    // 脚本（实例 __str__ / 用户注册的 Conv），其间可能整程回收、也可能改写原列表——转换期间
    // 不再读 l->size / l->items
    RootScope scope(vm);
    std::vector<Value> vals;
    vals.reserve(l->size);
    for (uint32_t i = 0; i < l->size; i++) vals.push_back(scope.keep(l->items[i]));
    std::vector<T> out;
    out.reserve(vals.size());
    for (Value e : vals) out.push_back(Conv<T>::from(vm, e));
    return out;
  }
};

// map/unordered_map 共用一对辅助（key_type/mapped_type 提取）
template <typename M>
static Value map_conv_to(VM& vm, const M& m) {
  Rooted<Dict*> d(vm, pyl_new_dict(vm));  // 容器跨填装保活
  for (const auto& kv : m) {
    Value kvv = Conv<typename M::key_type>::to(vm, kv.first);
    PinGuard kpin(vm, kvv);  // 键的短根：键转完到 dict_set 之间隔着值的转换（可跑脚本）
    Value vv = Conv<typename M::mapped_type>::to(vm, kv.second);
    dict_set(vm, d, kvv, vv);
  }
  return v_ptrv(d);
}
template <typename M>
static M map_conv_from(VM& vm, Value v) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_DICT))
    pyl_error(vm, EXC_TYPE, "expected dict");
  Dict* d = (Dict*)v_ptr(v);
  // 键值先成对拷进局部数组并挂根，再转换（同 Conv<vector>::from）：键的转换可重入脚本，
  // 其间原字典可能被改写或回收——之后不再读 d 的内部结构
  RootScope scope(vm);
  std::vector<Value> kvs;
  kvs.reserve((size_t)d->elive * 2);
  for (uint32_t i = 0; i < d->esize; i++) {
    Value k = d->entries[i].k;
    if (k == VAL_UNDEF) continue;  // 空槽/已删死槽
    kvs.push_back(scope.keep(k));
    kvs.push_back(scope.keep(d->entries[i].v));
  }
  M out;
  for (size_t i = 0; i + 1 < kvs.size(); i += 2)
    out.emplace(Conv<typename M::key_type>::from(vm, kvs[i]),
                Conv<typename M::mapped_type>::from(vm, kvs[i + 1]));
  return out;
}
template <typename K, typename V>
struct Conv<std::map<K, V>> {
  static Value to(VM& vm, const std::map<K, V>& m) { return map_conv_to(vm, m); }
  static std::map<K, V> from(VM& vm, Value v) { return map_conv_from<std::map<K, V>>(vm, v); }
};
template <typename K, typename V>
struct Conv<std::unordered_map<K, V>> {
  static Value to(VM& vm, const std::unordered_map<K, V>& m) { return map_conv_to(vm, m); }
  static std::unordered_map<K, V> from(VM& vm, Value v) {
    return map_conv_from<std::unordered_map<K, V>>(vm, v);
  }
};

template <typename T>
struct Conv<std::optional<T>> {
  static Value to(VM& vm, const std::optional<T>& v) {
    return v.has_value() ? Conv<T>::to(vm, *v) : VAL_NONE;
  }
  static std::optional<T> from(VM& vm, Value v) {
    if (v_is_none(v)) return std::nullopt;
    return Conv<T>::from(vm, v);
  }
};

// pair/tuple 经 pinned List 中转再拷入 Tuple：元素逐个转换有分配点，C++ 局部
// 数组未挂根——List 挂 pin 后其 items 即根集（pyl_new_tuple 拷贝自根集安全）
template <typename A, typename B>
struct Conv<std::pair<A, B>> {
  static Value to(VM& vm, const std::pair<A, B>& p) {
    Rooted<List*> l(vm, pyl_new_list(vm));  // 元素转换有分配点/可重入——List 挂根后其 items 即根集
    list_push(vm, l, Conv<A>::to(vm, p.first));
    list_push(vm, l, Conv<B>::to(vm, p.second));
    return v_ptrv(pyl_new_tuple(vm, l->items, l->size));
  }
  static std::pair<A, B> from(VM& vm, Value v) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TUPLE))
      pyl_error(vm, EXC_TYPE, "expected tuple");
    Tuple* t = (Tuple*)v_ptr(v);
    if (t->len != 2) pyl_error(vm, EXC_TYPE, "expected 2-tuple, got %u elements", t->len);
    return {Conv<A>::from(vm, t->items[0]), Conv<B>::from(vm, t->items[1])};
  }
};
template <typename... Ts>
struct Conv<std::tuple<Ts...>> {
  template <size_t... I>
  static Value to_impl(VM& vm, const std::tuple<Ts...>& v, std::index_sequence<I...>) {
    Rooted<List*> l(vm, pyl_new_list(vm));  // 同 pair：List 挂根后其 items 即根集
    int dummy[] = {0, (list_push(vm, l, Conv<Ts>::to(vm, std::get<I>(v))), 0)...};
    (void)dummy;
    return v_ptrv(pyl_new_tuple(vm, l->items, l->size));
  }
  static Value to(VM& vm, const std::tuple<Ts...>& v) {
    return to_impl(vm, v, std::index_sequence_for<Ts...>{});
  }
  template <size_t... I>
  static std::tuple<Ts...> from_impl(VM& vm, Tuple* t, std::index_sequence<I...>) {
    return std::tuple<Ts...>(Conv<Ts>::from(vm, t->items[I])...);
  }
  static std::tuple<Ts...> from(VM& vm, Value v) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TUPLE))
      pyl_error(vm, EXC_TYPE, "expected tuple");
    Tuple* t = (Tuple*)v_ptr(v);
    if (t->len != (uint32_t)sizeof...(Ts))
      pyl_error(vm, EXC_TYPE, "expected tuple of %u elements, got %u",
                (unsigned)sizeof...(Ts), t->len);
    return from_impl(vm, t, std::index_sequence_for<Ts...>{});
  }
};

// 形参/返回的 const T& 剥壳（def_fn 常态签名如 [](const std::vector<int>&)——
// 引用无独立表示，转发值语义。非 const T& 不匹配：from 产物为临时，本就不可绑）
template <typename T>
struct Conv<const T&> : Conv<T> {};

// 裸值透传（dict/list/tuple/bytes/对象——常规 STL 容器经上方容器族自动转换；
// 异形结构经 raw()+pyl.h 组装，或直接 call<Value>/def_fn 收发；返回的 Value
// 跨调用点须配 Engine::hold 持久保活）
template <> struct Conv<Value> {
  static Value to(VM&, Value v) { return v; }
  static Value from(VM&, Value v) { return v; }
};

// ---------------- 参数打包 / 调用 ----------------
template <typename... Args, size_t... I>
static void pack_args(VM& vm, uint32_t ab, std::tuple<Args...>& tup,
                      std::index_sequence<I...>) {
  int dummy[] = {0, ((std::get<I>(tup) = Conv<Args>::from(vm, vm.co->stack[ab + I])), 0)...};
  (void)dummy;
}

// 宿主→脚本实参打包（即转即钉）：逐个 Conv::to 的结果到 pyl_call 压参之间，若后续
// 实参的转换跑了脚本（用户注册的 Conv 可重入——GC 点），先转好的值就只在 C++ 局部
// 数组里——所以每个值一转出来就进本对象的作用域（RootScope，2026-11-25 去句柄化轮：
// 原 pins[] 句柄数组与手工 unpin 退役）。braced-init 左到右求值序保证"转一个钉一个"；
// 析构（作用域出口）统一回收。成员按声明序构造：scope 先于 vals——转换期即可安全重入。
// longjmp 跳过析构时槽位残留按 pyl.h 契约自愈（一帧多保留）。
template <typename... Args>
struct PinnedCallArgs {
  static constexpr size_t N = sizeof...(Args);
  RootScope scope;  // 声明在最前：先构造（vals 的转换在它的保护之下）
  Value vals[N + 1];
  explicit PinnedCallArgs(VM& vm, Args... args)
      : scope(vm), vals{scope.keep(Conv<Args>::to(vm, args))..., VAL_NONE} {}
  PinnedCallArgs(const PinnedCallArgs&) = delete;
  PinnedCallArgs& operator=(const PinnedCallArgs&) = delete;
};

template <typename Ret, typename... Args, size_t... I>
static Value invoke_free(VM& vm, uint32_t ab, Ret (*f)(Args...),
                         std::index_sequence<I...>) {
  // 求值所有实参后调用（int 列表展开保证顺序）
  Value av[] = {vm.co->stack[ab + I]...};
  (void)av;
  return Conv<Ret>::to(vm, f(Conv<Args>::from(vm, av[I])...));
}
template <typename... Args, size_t... I>
static Value invoke_free_void(VM& vm, uint32_t ab, void (*f)(Args...),
                              std::index_sequence<I...>) {
  Value av[] = {vm.co->stack[ab + I]...};
  (void)av;
  f(Conv<Args>::from(vm, av[I])...);
  return VAL_NONE;
}

// 宿主桥的实参校验（2026-11-26，审核报告致命 33）：各 Thunk 原先一律 (void)nargs 之后按
// sizeof...(Args) 读 stack[ab+I]——实参不足时读到参数窗之外（NONE / 残留值 / 悬垂值），
// Conv<Value>·bool 等静默接受；多出的实参与关键字实参被静默丢弃。统一在这里报 TypeError。
// want 含 self（成员 / 字段 / 构造器桥）：位置实参数必须恰好等于 want，且不得带关键字实参
static inline void check_host_args(VM& vm, Native* self, int nargs, size_t want, Dict* kw) {
  const char* nm = self->name ? self->name->data : "native function";
  if (kw && kw->elive)
    pyl_error(vm, EXC_TYPE, "%s() takes no keyword arguments", nm);
  if (nargs < 0 || (size_t)nargs != want)
    pyl_error(vm, EXC_TYPE, "%s() takes exactly %u argument%s (%d given)", nm, (unsigned)want,
              want == 1 ? "" : "s", nargs);
}

// self 校验（2026-11-26，审核报告致命 33）：必须是实例，且实例的类是绑定的类或其派生类
//（调用方按 T* 解释句柄——类不符即指针类型混淆）。原先直接把栈槽强转 Instance*：对非实例
// 调用成员（Cls.method(42)）读错内存。返回已校验的 Instance*
static inline Instance* host_self(VM& vm, Value self, Type* owner, const char* what) {
  if (!(v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE)) {
    std::string tn = pyl_type_name(vm, self);  // 临时缓冲，立即拷走
    pyl_error(vm, EXC_TYPE, "%s expects an instance, got %s", what, tn.c_str());
  }
  Instance* in = (Instance*)v_ptr(self);
  for (uint32_t i = 0; i < in->type->nmro; i++)
    if (in->type->mro[i] == owner) return in;
  std::string on = owner && owner->name ? owner->name->data : "?";
  std::string tn = in->type && in->type->name ? in->type->name->data : "?";
  pyl_error(vm, EXC_TYPE, "%s expects an instance of '%s', got an instance of '%s'", what,
            on.c_str(), tn.c_str());
}

// 成员函数：self=ARG0（__ptr 句柄），实参 ARG1..N
template <typename T>
static T* self_ptr(VM& vm, uint32_t ab, Type* owner) {
  Instance* in = host_self(vm, vm.co->stack[ab], owner, "native method");
  Value h;
  if (!in->attrs || !dict_get_str(vm, in->attrs, pyl_str_c(vm, "__ptr"), &h))
    pyl_error(vm, EXC_TYPE, "missing native object handle");
  int64_t p;
  // 原先忽略 v_as_int64 的返回值：obj.__ptr = "bad" 时 p 是未初始化的栈值，直接当指针返回
  if (!v_as_int64(vm, h, &p))
    pyl_error(vm, EXC_TYPE, "native object handle must be an int, got %s", pyl_type_name(vm, h));
  return (T*)(uintptr_t)p;
}

template <typename T, typename Ret, typename... Args, size_t... I>
static Value invoke_member(VM& vm, uint32_t ab, T* self, Ret (T::*f)(Args...),
                           std::index_sequence<I...>) {
  Value av[] = {vm.co->stack[ab + 1 + I]...};
  (void)av;
  return Conv<Ret>::to(vm, (self->*f)(Conv<Args>::from(vm, av[I])...));
}
template <typename T, typename... Args, size_t... I>
static Value invoke_member_void(VM& vm, uint32_t ab, T* self, void (T::*f)(Args...),
                                std::index_sequence<I...>) {
  Value av[] = {vm.co->stack[ab + 1 + I]...};
  (void)av;
  (self->*f)(Conv<Args>::from(vm, av[I])...);
  return VAL_NONE;
}
template <typename T, typename Ret, typename... Args, size_t... I>
static Value invoke_member_c(VM& vm, uint32_t ab, T* self, Ret (T::*f)(Args...) const,
                             std::index_sequence<I...>) {
  Value av[] = {vm.co->stack[ab + 1 + I]...};
  (void)av;
  return Conv<Ret>::to(vm, (self->*f)(Conv<Args>::from(vm, av[I])...));
}

template <typename T, typename... Args, size_t... I>
static T* construct_at(VM& vm, uint32_t ab, std::index_sequence<I...>) {
  Value av[] = {vm.co->stack[ab + 1 + I]...};  // __init__(self, *a)：self=ARG0
  (void)av;
  return new T(Conv<Args>::from(vm, av[I])...);
}

// ---------------- 静态桥 ----------------
template <typename Sig>
struct Thunk;

template <typename Ret, typename... Args>
struct Thunk<Ret(Args...)> {
  static Value call(VM& vm, uint32_t ab, int nargs, Dict* kw) {
    Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
    check_host_args(vm, self, nargs, sizeof...(Args), kw);
    return invoke_free<Ret, Args...>(vm, ab, (Ret (*)(Args...))self->user,
                                     std::index_sequence_for<Args...>{});
  }
};
template <typename... Args>
struct Thunk<void(Args...)> {
  static Value call(VM& vm, uint32_t ab, int nargs, Dict* kw) {
    Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
    check_host_args(vm, self, nargs, sizeof...(Args), kw);
    invoke_free_void<Args...>(vm, ab, (void (*)(Args...))self->user,
                              std::index_sequence_for<Args...>{});
    return VAL_NONE;
  }
};

// 有捕获 lambda/std::function：user 指向堆上盒（Engine 保活）
template <typename Ret, typename... Args>
struct Thunk<std::function<Ret(Args...)>> {
  using Fn = std::function<Ret(Args...)>;
  static Value call(VM& vm, uint32_t ab, int nargs, Dict* kw) {
    Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
    check_host_args(vm, self, nargs, sizeof...(Args), kw);
    Fn* f = (Fn*)self->user;
    Value av[] = {vm.co->stack[ab + 0]};  // 仅占位防空——下方真实展开
    (void)av;
    return call_impl(vm, ab, *f, std::index_sequence_for<Args...>{});
  }
  template <size_t... I>
  static Value call_impl(VM& vm, uint32_t ab, Fn& f, std::index_sequence<I...>) {
    Value av[] = {vm.co->stack[ab + I]...};
    (void)av;
    return Conv<Ret>::to(vm, f(Conv<Args>::from(vm, av[I])...));
  }
};

// 成员/字段指针载荷：Itanium ABI 下 sizeof(成员指针)=16，经堆盒存储（user 指向盒）。
// owner = 绑定的类（self 校验用）
template <typename M>
struct MemberBox {
  M m;
  Type* owner;
  MemberBox(M p, Type* o) : m(p), owner(o) {}
};
template <typename M>
static void* member_box(M m, Type* owner) {
  return new MemberBox<M>(m, owner);
}

// 构造器桥载荷：引擎 + 绑定的类（self 校验用）。new 分配、平凡析构（Engine 析构统一 operator delete）
struct CtorBox {
  Engine* eng;
  Type* owner;
};

// 成员函数桥
template <typename T, typename Ret, typename... Args>
struct MemberThunk {
  static Value call(VM& vm, uint32_t ab, int nargs, Dict* kw) {
    Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
    check_host_args(vm, self, nargs, sizeof...(Args) + 1, kw);  // 含 self
    auto* mb = (MemberBox<Ret (T::*)(Args...)>*)self->user;
    return invoke_member<T, Ret, Args...>(vm, ab, self_ptr<T>(vm, ab, mb->owner), mb->m,
                                          std::index_sequence_for<Args...>{});
  }
};
template <typename T, typename... Args>
struct MemberThunk<T, void, Args...> {
  static Value call(VM& vm, uint32_t ab, int nargs, Dict* kw) {
    Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
    check_host_args(vm, self, nargs, sizeof...(Args) + 1, kw);
    auto* mb = (MemberBox<void (T::*)(Args...)>*)self->user;
    invoke_member_void<T, Args...>(vm, ab, self_ptr<T>(vm, ab, mb->owner), mb->m,
                                   std::index_sequence_for<Args...>{});
    return VAL_NONE;
  }
};
template <typename T, typename Ret, typename... Args>
struct MemberThunkC {
  static Value call(VM& vm, uint32_t ab, int nargs, Dict* kw) {
    Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
    check_host_args(vm, self, nargs, sizeof...(Args) + 1, kw);
    auto* mb = (MemberBox<Ret (T::*)(Args...) const>*)self->user;
    return invoke_member_c<T, Ret, Args...>(vm, ab, self_ptr<T>(vm, ab, mb->owner), mb->m,
                                            std::index_sequence_for<Args...>{});
  }
};

// 字段 getter 桥
template <typename T, typename F>
struct FieldThunk {
  static Value call(VM& vm, uint32_t ab, int nargs, Dict* kw) {
    Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
    check_host_args(vm, self, nargs, 1, kw);  // 仅 self
    auto* mb = (MemberBox<F T::*>*)self->user;
    F T::*field = mb->m;
    return Conv<F>::to(vm, self_ptr<T>(vm, ab, mb->owner)->*field);
  }
};

// ---------------- Engine ----------------
class Engine {
 public:
  Engine() : vm_(vm_create()), env_(nullptr) {}
  ~Engine() {
    release_raw();
    vm_destroy(vm_);
  }
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  VM& raw() { return *vm_; }
  Dict* env() {
    if (!env_) {
      // 构造到入 env_ 之间只有分配——不是 GC 点，无需挂根（2026-11-25 起）
      Dict* d = pyl_new_dict(*vm_);
      dict_set_str(*vm_, d, pyl_str_c(*vm_, "__name__"),
               v_ptrv(pyl_str_c(*vm_, "__main__")));
      env_ = d;
      // 挂根（2026-11-26，审核报告致命 33）：__main__ 的 globals 此前只是 C++ 成员、不在任何
      // 根集——纯宿主层的一次整程回收（call_of("gc","collect")、别的模块里会分配的函数）就把它
      // 收走，之后 run_source / global / call 都在已释放的字典上操作。登记成 vm.modules 里的
      // __main__ 模块（模块表是根集；global_of 的 "__main__" 分支与 import __main__ 指向同一份）
      Module* m = (Module*)gc_alloc(*vm_, T_MODULE, sizeof(Module));
      m->name = nullptr;  // 字段先清（gc_alloc 不清零）
      m->globals = nullptr;
      m->name = pyl_str_c(*vm_, "__main__");
      m->globals = d;
      dict_set_str(*vm_, vm_->modules, m->name, v_ptrv(m));
    }
    return env_;
  }
  void set_stdout(FILE* f) { vm_->out = f; }
  void set_stderr(FILE* f) { vm_->errout = f; }
  // 关键区禁 GC（2026-11-24）：gc_disable 后到对应 gc_enable 之间不自动回收（嵌套
  // 计数；显式 gc.collect() 仍执行）。禁用期内存只涨不收——成对调用，异常安全由
  // 宿主自己保证（RAII 守卫或 try/catch）
  void gc_disable() { pyl_gc_disable(*vm_); }
  void gc_enable() { pyl_gc_enable(*vm_); }
  bool gc_enabled() { return !pyl_gc_is_disabled(*vm_); }
  // 宿主注入库路径（v0.14）：追加 sys.path 尾（字面查重；可多次调用）。iOS/Android
  // 随包资源位主入口（沙盒无系统库槽），桌面亦可。run_source 前调用生效
  void add_path(const char* dir) { pyl_add_path(*vm_, dir); }

  // ---------------- 脚本执行 ----------------
  int run_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) {
      fprintf(stderr, "pylua: cannot open %s\n", path);
      return 2;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    // 判空与上限（2026-11-26，审核报告高危 37）：原先不判 ftell（管道上为 -1）、(size_t)sz 让
    // std::string 构造抛 length_error——宿主多以 -fno-exceptions 构建，等于 terminate。
    // 与 CLI 的 read_file 同口径
    if (sz < 0 || sz > 64 * 1024 * 1024) {
      fclose(f);
      fprintf(stderr, "pylua: cannot read %s\n", path);
      return 2;
    }
    std::string src((size_t)sz, 0);
    size_t rd = fread(src.data(), 1, (size_t)sz, f);
    fclose(f);
    f = nullptr;  // R12：规范 §8 释放后置空
    src.resize(rd);
    return pyl_run_source_env(*vm_, src.data(), (uint32_t)src.size(), path, env());
  }
  int run_source(const char* src) {
    return pyl_run_source_env(*vm_, src, (uint32_t)strlen(src), "<embed>", env());
  }

  Value global(const char* name) { return global_of("__main__", name); }
  Value global_of(const char* module, const char* name) {
    Dict* d = nullptr;
    if (strcmp(module, "__main__") == 0) d = env();
    else {
      Value m;
      if (!dict_get_str(*vm_, vm_->modules, pyl_str_c(*vm_, module), &m)) return VAL_NONE;
      if (!(v_is_ptr(m) && v_ptr(m)->tt == T_MODULE)) return VAL_NONE;
      d = ((Module*)v_ptr(m))->globals;
    }
    Value out;
    if (!dict_get_str(*vm_, d, pyl_str_c(*vm_, name), &out)) return VAL_NONE;
    return out;
  }

  template <typename Ret, typename... Args>
  Ret call(const char* fn, Args... args) {
    return call_of<Ret>("__main__", fn, args...);
  }
  template <typename Ret, typename... Args>
  Ret call_of(const char* module, const char* fn, Args... args) {
    Value f = global_of(module, fn);
    if (f == VAL_NONE) pyl_error(*vm_, EXC_NAME, "function '%s.%s' not found", module, fn);
    PinnedCallArgs<Args...> pa(*vm_, args...);
    Value r = pyl_call(*vm_, f, pa.vals, (uint32_t)sizeof...(Args));
    // 转换期间钉住返回值（2026-11-26，审核报告致命 33）：pyl_call 只把它收养进保活表，而
    // Conv::from 里的实例 __str__ 会重入脚本——pyl_call_kw 的保活层进入把纯宿主层的水位
    //（keep_n = 0）以上的项全截掉，返回值就此失根；__str__ 里一触发回收，后续 l->size /
    // items[i] 即释放后读
    PinGuard rpin(*vm_, r);
    return Conv<Ret>::from(*vm_, r);
  }

  // 异常对象 → "类型: 消息"（受保护：异常类自己的 __str__ 可能再抛——原先裸调 pyl_strvalue，
  // 此时 pyl_pcall 的落点已退出，再抛就没有 recover 可落）。format_err=false 切断 exc_text ↔
  // guarded_from 互递归：__str__ 再抛时直接返回 "<exception in str()>" 而非栈溢出
  std::string exc_text(VM& vm, Value exc) {
    if (v_is_ptr(vm.mem_err) && exc == vm.mem_err)
      return "MemoryError: out of memory";
    std::string tn = pyl_type_name(vm, exc);  // 临时缓冲，先拷走
    std::string msg;
    if (guarded_from(vm, exc, &msg, false))
      return tn + ": " + msg;
    last_error_ = tn + ": <exception in str()>";
    return last_error_;
  }

  // 受保护调用：脚本函数抛错时返回 false 并带出异常描述（不 abort、不打印）
  // Ret 需可默认构造；无错误时写入 *out
  template <typename Ret, typename... Args>
  bool try_call(Ret* out, const char* fn, Args... args) {
    return try_call_of<Ret>("__main__", fn, out, args...);
  }
  template <typename Ret, typename... Args>
  bool try_call_of(const char* module, const char* fn, Ret* out, Args... args) {
    Value f = global_of(module, fn);
    if (f == VAL_NONE) {
      last_error_ = "function not found: " + std::string(module) + "." + fn;
      return false;
    }
    PinnedCallArgs<Args...> pa(*vm_, args...);
    Value r;
    bool ok = pyl_pcall(*vm_, f, pa.vals, (uint32_t)sizeof...(Args), &r) == 0;
    if (!ok) {
      last_error_ = exc_text(*vm_, r);
      return false;
    }
    return guarded_from(*vm_, r, out);
  }
  const std::string& last_error() const { return last_error_; }

  // ---------------- 异步调用（v0.9：内置 aio 后端，宿主零 I/O）----------------
  // 调用脚本 async 函数并阻塞驱动至完成 = asyncio.run(fn(args...))。事件循环
  // 空转点自动 poll 内置 aio（Win=IOCP / POSIX=epoll/kqueue/select）——
  // async socket（open_connection/sock_*/start_server）与 timer 开箱即用，
  // 宿主无需提供事件源；自有事件模型仍可走 Future 注入契约（asyncio_host_demo）。
  template <typename Ret, typename... Args>
  Ret call_async(const char* fn, Args... args) {
    return call_async_of<Ret>("__main__", fn, args...);
  }
  template <typename Ret, typename... Args>
  Ret call_async_of(const char* module, const char* fn, Args... args) {
    Value runf = asyncio_run_fn();
    if (runf == VAL_NONE)
      pyl_error(*vm_, EXC_IMPORT, "asyncio module unavailable (call_async)");
    PinGuard prun(*vm_, runf);  // 跨下方 f(...) 调用保活 runf（High-15）
    Value f = global_of(module, fn);
    if (f == VAL_NONE)
      pyl_error(*vm_, EXC_NAME, "function '%s.%s' not found", module, fn);
    PinnedCallArgs<Args...> pa(*vm_, args...);
    Value coro = pyl_call(*vm_, f, pa.vals, (uint32_t)sizeof...(Args));
    if (!v_is_ptr(coro) || v_ptr(coro)->tt != T_COROUTINE)
      pyl_error(*vm_, EXC_TYPE, "'%s.%s' is not an async function", module, fn);
    Value r = pyl_call(*vm_, runf, &coro, 1);  // 传不钉：coro 入口压栈成根
    PinGuard rpin(*vm_, r);  // 转换期间钉住返回值（同 call_of）
    return Conv<Ret>::from(*vm_, r);
  }
  // 受保护版本：协程异常/非 async 函数/无 asyncio 返回 false（last_error 带回描述）
  template <typename Ret, typename... Args>
  bool try_call_async(Ret* out, const char* fn, Args... args) {
    return try_call_async_of<Ret>("__main__", fn, out, args...);
  }
  template <typename Ret, typename... Args>
  bool try_call_async_of(const char* module, const char* fn, Ret* out, Args... args) {
    Value runf = asyncio_run_fn();
    if (runf == VAL_NONE) {
      last_error_ = "asyncio module unavailable";
      return false;
    }
    PinGuard prun(*vm_, runf);  // 跨下方 f(...) 调用保活 runf（High-15）
    Value f = global_of(module, fn);
    if (f == VAL_NONE) {
      last_error_ = "function not found: " + std::string(module) + "." + fn;
      return false;
    }
    PinnedCallArgs<Args...> pa(*vm_, args...);
    Value coro;
    bool got = pyl_pcall(*vm_, f, pa.vals, (uint32_t)sizeof...(Args), &coro) == 0;
    if (!got) {
      last_error_ = exc_text(*vm_, coro);
      return false;
    }
    if (!v_is_ptr(coro) || v_ptr(coro)->tt != T_COROUTINE) {
      last_error_ = std::string(fn) + " is not an async function";
      return false;
    }
    Value run_args[1] = {coro};
    Value r;
    bool ok = pyl_pcall(*vm_, runf, run_args, 1, &r) == 0;  // 传不钉：coro 入口压栈成根
    if (!ok) {
      last_error_ = exc_text(*vm_, r);
      return false;
    }
    return guarded_from(*vm_, r, out);
  }

  // ---------------- 函数注册 ----------------
  template <typename Ret, typename... Args>
  Engine& def(const char* name, Ret (*fn)(Args...)) {
    reg_builtin(name, Thunk<Ret(Args...)>::call, (void*)fn);
    return *this;
  }
  // lambda / std::function（可捕获；载荷由引擎保活）
  template <typename F>
  Engine& def_fn(const char* name, F fn) {
    using Sig = decltype(&F::operator());
    return def_fn_sig(name, std::function<deduce_t<Sig>>(std::move(fn)));
  }
  template <typename Ret, typename... Args>
  Engine& def_fn_sig(const char* name, std::function<Ret(Args...)> fn) {
    using FnT = std::function<Ret(Args...)>;
    auto* box = new FnT(std::move(fn));
    keep_.push_back(std::shared_ptr<void>(box, [](void* p) { delete (FnT*)p; }));
    reg_builtin(name, Thunk<FnT>::call, (void*)box);
    return *this;
  }
  // 裸 NativeFn 通道（逃生舱）：宿主直接以 (VM&, args_base, nargs, kw*) 签名接收
  //（pyl.h NativeFn）——参数经 vm.co->stack[args_base + i] 索引式访问、返回 Value；
  // 需 pyl.h 全能力（容器构造/pcall/异常细控）时的注册口
  Engine& def_native(const char* name, NativeFn fn, void* user = nullptr) {
    reg_builtin(name, fn, user);
    return *this;
  }

  // ---------------- 类注册 ----------------
  template <typename T>
  class ClassBinder {
   public:
    ClassBinder(Engine& e, const char* name) : eng_(e) {
      Value cc;
      if (!dict_get_str(*e.vm_, e.vm_->builtins, pyl_str_c(*e.vm_, "__create_class__"), &cc))
        pyl_error(*e.vm_, EXC_RUNTIME, "__create_class__ missing");
      Value args[3] = {v_ptrv(pyl_str_c(*e.vm_, name)),
                       v_ptrv(pyl_new_tuple(*e.vm_, nullptr, 0)),
                       v_ptrv(pyl_new_dict(*e.vm_))};
      // 实参到 pyl_call 入口复制入栈之间只有分配——不是 GC 点，无需挂根（2026-11-25 起）
      cls_ = pyl_call(*e.vm_, cc, args, 3);
      cls_dict_ = ((Type*)v_ptr(cls_))->dict;
      // 注册进 builtins 并经持久根表保活（High-15：防止脚本删全局类后 MemberBox/CtorBox::owner 悬垂）
      dict_set_str(*e.vm_, e.vm_->builtins, pyl_str_c(*e.vm_, name), cls_);
      e.hold(cls_);
    }
    Type* type() const { return (Type*)v_ptr(cls_); }

    template <typename... Args>
    ClassBinder& ctor() {
      auto thunk = +[](VM& vm, uint32_t ab, int nargs, Dict* kw) -> Value {
        Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
        check_host_args(vm, self, nargs, sizeof...(Args) + 1, kw);  // self + 构造实参
        CtorBox* cb = (CtorBox*)self->user;
        Engine* eng = cb->eng;
        // self 先校验再构造：非本类实例直接 TypeError（原先强转 Instance* 后读写其 attrs）
        Instance* in = host_self(vm, vm.co->stack[ab], cb->owner, "__init__");
        T* obj = construct_at<T, Args...>(vm, ab, std::index_sequence_for<Args...>{});
        eng->own_obj<T>(obj);
        // 首建边屏障（同 pyl_setattr B2）：self 通常是刚建的新实例（屏障 no-op），但
        // __init__ 也可被直接调用在老实例上（Cls.__init__(old)）——那时没有屏障，新 dict 下轮 minor 即被回收
        if (!in->attrs) {
          in->attrs = pyl_new_dict(vm);
          gc_barrier(vm, (GCObject*)in, v_ptrv(in->attrs));
        }
        dict_set_str(vm, in->attrs, pyl_str_c(vm, "__ptr"),
                 pyl_int(vm, (int64_t)(uintptr_t)obj));
        return VAL_NONE;
      };
      void* box = new CtorBox{&eng_, type()};
      eng_.keep_member_box(box);
      eng_.reg_on(cls_dict_, "__init__", thunk, box);
      return *this;
    }

    template <typename Ret, typename... Args>
    ClassBinder& def(const char* mname, Ret (T::*fn)(Args...)) {
      void* box = member_box(fn, type());
      eng_.reg_on(cls_dict_, mname, MemberThunk<T, Ret, Args...>::call, box);
      eng_.keep_member_box(box);
      return *this;
    }
    template <typename Ret, typename... Args>
    ClassBinder& def(const char* mname, Ret (T::*fn)(Args...) const) {
      void* box = member_box(fn, type());
      eng_.reg_on(cls_dict_, mname, MemberThunkC<T, Ret, Args...>::call, box);
      eng_.keep_member_box(box);
      return *this;
    }

    template <typename F>
    ClassBinder& def_readonly(const char* fname, F T::*field) {
      // property 语义：fget native（调用约定：pyl_call(fget, [obj])，thunk 内 self_ptr 读 stack[ab]）
      auto* box = member_box(field, type());
      eng_.keep_member_box(box);
      // 到入 cls_dict_ 之间只有分配（驻留/dict_set_str）——不是 GC 点，无需挂根（2026-11-25 起）；
      // 字段先清（gc_alloc 不清零）
      Native* n = (Native*)gc_alloc(*eng_.vm_, T_NATIVE, sizeof(Native));
      n->name = nullptr;
      n->fn = nullptr;
      n->user = nullptr;
      n->name = pyl_str_c(*eng_.vm_, fname);
      n->fn = FieldThunk<T, F>::call;
      n->user = box;
      Wrapper* w = (Wrapper*)gc_alloc(*eng_.vm_, T_WRAPPER, sizeof(Wrapper));
      w->kind = W_PROPERTY;
      w->a = v_ptrv(n);   // fget
      w->b = VAL_NONE;    // 无 setter
      dict_set_str(*eng_.vm_, cls_dict_, pyl_str_c(*eng_.vm_, fname), v_ptrv(w));
      return *this;
    }

   private:
    Engine& eng_;
    Value cls_;
    Dict* cls_dict_ = nullptr;  // NSDMI（2026-11-23 指针卫生纪律）
  };

  template <typename T>
  ClassBinder<T> def_class(const char* name) {
    return ClassBinder<T>(*this, name);
  }

  // ---------------- 持久根表（宿主持住脚本值跨调用点，v0.13）----------------
  // Engine::call 返回的 Value 落 C++ 局部后不在任何根集——下一次 pyl_call/分配
  // 触发 GC 即可能被回收。hold 把值登记进隐藏模块 __embed_roots__ 的 globals
  //（挂 vm.modules——GC 根集），返回 int 句柄；held() 取回；release() 撤销。
  // 对象生存期 = hold..release（或 Engine 析构随 VM 销毁）
  Dict* roots() {
    if (!roots_) {
      // 懒建期只有分配——不是 GC 点，无需挂根（2026-11-25 起）；字段先清（gc_alloc 不清零）
      Module* m = (Module*)gc_alloc(*vm_, T_MODULE, sizeof(Module));
      m->name = nullptr;
      m->globals = nullptr;
      m->name = pyl_str_c(*vm_, "__embed_roots__");
      m->globals = pyl_new_dict(*vm_);
      dict_set_str(*vm_, m->globals, m->name, v_ptrv(m->name));
      roots_ = m->globals;
      dict_set_str(*vm_, vm_->modules, m->name, v_ptrv(m));
    }
    return roots_;
  }
  int64_t hold(Value v) {
    // roots() 懒建与整数键的 dict_set 都只有分配——入表前无需临时根（2026-11-25 起）
    int64_t h = roots_next_++;
    dict_set(*vm_, roots(), pyl_int(*vm_, h), v);
    return h;
  }
  bool release(int64_t h) { return dict_del(*vm_, roots(), pyl_int(*vm_, h)); }
  Value held(int64_t h) {
    Value out;
    if (!dict_get(*vm_, roots(), pyl_int(*vm_, h), &out)) return VAL_NONE;
    return out;
  }

  // 内部：对象保活
  template <typename T>
  void own_obj(T* p) {
    objects_.push_back(std::shared_ptr<void>(p, [](void* q) { delete (T*)q; }));
  }
  void reg_on(Dict* d, const char* name, NativeFn fn, void* user) {
    // 到入 d 之间只有分配——不是 GC 点，无需挂根（2026-11-25 起）；字段先清（gc_alloc 不清零）
    Native* n = (Native*)gc_alloc(*vm_, T_NATIVE, sizeof(Native));
    n->name = nullptr;
    n->fn = nullptr;
    n->user = nullptr;
    n->name = pyl_str_c(*vm_, name);
    n->fn = fn;
    n->user = user;
    dict_set_str(*vm_, d, n->name, v_ptrv(n));
  }
  // 成员盒（平凡析构）登记：Engine 析构统一 operator delete
  void keep_member_box(void* p) { keep_raw_.push_back(p); }

 private:
  VM* vm_;
  Dict* env_ = nullptr;  // 持久 __main__ 环境（跨 run_source 共享）；NSDMI（2026-11-23 指针卫生纪律）
  Dict* roots_ = nullptr;      // 持久根表（__embed_roots__ 模块 globals；懒建）
  int64_t roots_next_ = 1;     // hold 句发自增
  std::string last_error_;
  std::vector<std::shared_ptr<void>> objects_;
  std::vector<std::shared_ptr<void>> keep_;
  std::vector<void*> keep_raw_;

  // try_* 尾部 Ret 转换保护帧（v0.13）：Conv<Ret>::from 的 pyl_error（返回值类型
  // 不符）落本帧 → last_error，兑现 try_call "失败必 false、不 abort" 的全量承诺。
  // 协议同 pyl_pcall（vm.recover/err/err_pending；volatile 照抄内核 setjmp 纪律）。
  template <typename Ret>
  bool guarded_from(VM& vm, Value r, Ret* out, bool format_err = true) {
    jmp_buf jb;
    jmp_buf* volatile saved = vm.recover;
    uint32_t volatile pause_d0 = vm.pause_n;  // GcPause 登记栈水位
    // 入口快照（2026-11-26，审核报告致命 33 同族）：Conv::from 可重入脚本（实例 __str__ /
    // 用户注册的 Conv），其中抛错会跳过 pyl_call_kw 的恢复直接落本帧——须按 pyl_pcall 落点
    // 同款收口（host_calls 复原 / 弹半压帧 / 收缩栈顶），否则每失败一次残留一层 CallInfo、
    // 栈顶不落。快照取在 rpin 之后：落点之后函数还要 return false，rpin 的析构照常执行——
    // 收缩不能把它的槽先清掉（APICHECK 下解一个已失效的槽即断言）
    PinGuard rpin(vm, r);  // 转换期间钉住返回值 / 异常对象（__str__ 重入会截保活表）
    Coroutine* volatile entry_co = vm.co;
    CallInfo* volatile entry_ci = vm.co->ci;
    uint32_t volatile entry_top = vm.co->stack_top;
    uint32_t volatile host_calls0 = vm.host_calls;
    if (setjmp(jb)) {
      pyl_land_recover(vm, &jb, saved, entry_co, entry_ci, entry_top, host_calls0, pause_d0);
      vm.err_pending = 0;  // 须先清再取消息：pyl_strvalue=str() 会重入 execute，
                           // err_pending=1 被当异常注入（无 handler → 上抛时 recover 已还原 → 炸）
      // 预置 OOM 单例（2026-11-24）：字面量直取——pyl_strvalue 会执行异常类 __str__
      //（脚本，需分配），硬 OOM 下再抛即无 recover 可落
      if (format_err) {
        if (v_is_ptr(vm.mem_err) && vm.err == vm.mem_err) {
          last_error_ = "MemoryError: out of memory";
        } else {
          last_error_ = exc_text(vm, vm.err);
        }
      }
      pyl_gc_pause_exit_check(vm, pause_d0, "Engine::guarded_from");
      return false;
    }
    vm.recover = &jb;
    *out = Conv<Ret>::from(vm, r);
    vm.recover = saved;
    vm.err_pending = 0;  // 防残留污染后续调用（同 pcall）
    pyl_gc_pause_exit_check(vm, pause_d0, "Engine::guarded_from");
    return true;
  }

  void release_raw() {
    // MemberBox 均为 new 分配、平凡析构；按 operator new 匹配的 operator delete 释放。
    // def_fn 的 std::function 盒经 keep_（shared_ptr）释放，不在此列——以注册类型区分：
    // member_box 与 std::function 盒统一改为进入 keep_ 的裸 new 记录，析构走 delete p。
    for (void* p : keep_raw_) ::operator delete(p);
    keep_raw_.clear();
  }

  void reg_builtin(const char* name, NativeFn fn, void* user) {
    reg_on(vm_->builtins, name, fn, user);
  }

  // 取 asyncio.run；缺位返回 VAL_NONE（如 PYLUAPATH 无标准库 / PYLUA_NO_PRELUDE）——
  // 调用方按受保护与否决定报错方式。须在创建协程前解析：pyl_str_c 有分配点，不可置于
  // 未挂根的协程值之后。
  // 2026-11-26 asyncio 转懒载：模块表里没有就先导入（asyncio.pyl 已不在启动期急载名单）。
  // 经内建 __import__ 的受保护调用——导入失败不上抛，按"不可用"处理（try_call_async 仍返回
  // false）；仍在创建协程之前，上面的时序约束不变。
  Value asyncio_run_fn() {
    Value m;
    if (!dict_get_str(*vm_, vm_->modules, pyl_str_c(*vm_, "asyncio"), &m) ||
        !(v_is_ptr(m) && v_ptr(m)->tt == T_MODULE)) {
      Value imp;
      if (!dict_get_str(*vm_, vm_->builtins, pyl_str_c(*vm_, "__import__"), &imp))
        return VAL_NONE;
      Value name = v_ptrv(pyl_str_c(*vm_, "asyncio"));
      PinGuard pname(*vm_, name);  // 跨 pyl_pcall 保活实参（同下方 prun）
      Value args[1] = {name};
      Value r;
      if (pyl_pcall(*vm_, imp, args, 1, &r) != 0 || !v_is_ptr(r) || v_ptr(r)->tt != T_MODULE)
        return VAL_NONE;
      m = r;  // 导入成功即已登记 vm.modules（常驻根）
    }
    Value fn;
    if (!dict_get_str(*vm_, ((Module*)v_ptr(m))->globals,
                  pyl_str_c(*vm_, "run"), &fn))
      return VAL_NONE;
    return fn;
  }

  template <typename Sig>
  struct Deduce;
  template <typename R, typename C, typename... A>
  struct Deduce<R (C::*)(A...) const> { using type = R(A...); };
  template <typename Sig>
  using deduce_t = typename Deduce<Sig>::type;
};

}  // namespace pylua


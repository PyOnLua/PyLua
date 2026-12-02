// pylua_api.h 鈥?C++ 瀹夸富宓屽叆 API锛坔eader-only锛屾妧鏈柟妗?搂10锛夈€?

#pragma once
#include "../pyl.h"
#include <cstdio>
#include <exception>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>
#include <utility>

namespace pylua {

using namespace pyl;

class Engine;

// ---------------- 鍊艰浆鎹?----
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
  // 闈炴暟鍊兼姏 TypeError锛氭鍓?v_as_double 闈欓粯缁?0.0鈥斺€旇剼鏈繑鍥炲瓧绗︿覆 / None 鏃跺涓绘嬁鍒?0.0 鑰屼笉鏄敊璇€?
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
  // 馃敶鍑哄€熸寚閽堝绾︼細杩斿洖鐨?data 鎸囬拡浠呭湪涓嬩竴娆″彲鑳藉垎閰?閲嶅叆鑴氭湰锛坧yl_call/ dict_set/pyl_strvalue 绛夛級涔嬪墠鏈夋晥鈥斺€斾换浣曟绫昏皟鐢ㄥ悗鏃ф寚閽堥』閲嶅彇
  static const char* from(VM& vm, Value v) { return pyl_strvalue(vm, v)->data; }
};

// ---------------- STL 瀹瑰櫒鏃忥紙妯℃澘閫掑綊 鈫?浠绘剰宓屽锛?----
// to 鏂瑰悜濉绾緥锛氬鍣ㄥ湪寤衡啋濉湡闂存寕鏍广€?
template <typename T>
struct Conv<std::vector<T>> {
  static Value to(VM& vm, const std::vector<T>& v) {
    Rooted<List*> l(vm, pyl_new_list(vm));  // 瀹瑰櫒璺ㄥ～瑁呬繚娲?
    if (!v.empty()) {
      // 鍏嶅€嶅 realloc 鐨勫鏁拌疆娆′笌绱 ~2n 妲芥惉杩愨€斺€旀暟鍊煎厓绱狅紙Conv 鏃犲垎閰嶏級鏃跺惊鐜€€鍖栦负绾洿鍐?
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
    RootScope scope(vm);
    std::vector<Value> vals;
    CxxGuard<std::vector<Value>> gvals(vm, &vals);  // 鍏冪礌杞崲鍙?pyl_error锛坙ongjmp 璺宠繃鏋愭瀯锛夛細灞€閮ㄥ鍣ㄧ粡娓呯悊閾鹃噴鏀?
    vals.reserve(l->size);
    for (uint32_t i = 0; i < l->size; i++) vals.push_back(scope.keep(l->items[i]));
    std::vector<T> out;
    CxxGuard<std::vector<T>> gout(vm, &out);
    out.reserve(vals.size());
    for (Value e : vals) out.push_back(Conv<T>::from(vm, e));
    return out;
  }
};

// map/unordered_map 鍏辩敤涓€瀵硅緟鍔╋紙key_type/mapped_type 鎻愬彇锛?
template <typename M>
static Value map_conv_to(VM& vm, const M& m) {
  Rooted<Dict*> d(vm, pyl_new_dict(vm));  // 瀹瑰櫒璺ㄥ～瑁呬繚娲?
  for (const auto& kv : m) {
    Value kvv = Conv<typename M::key_type>::to(vm, kv.first);
    PinGuard kpin(vm, kvv);  // 閿殑鐭牴锛氶敭杞畬鍒?dict_set 涔嬮棿闅旂潃鍊肩殑杞崲锛堝彲璺戣剼鏈級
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
  // 閿€煎厛鎴愬鎷疯繘灞€閮ㄦ暟缁勫苟鎸傛牴锛屽啀杞崲锛堝悓 Conv<vector>::from锛夛細閿殑杞崲鍙噸鍏ヨ剼鏈紝鍏堕棿鍘熷瓧鍏稿彲鑳借鏀瑰啓鎴栧洖鏀垛€斺€斾箣鍚庝笉鍐嶈 d 鐨勫唴閮ㄧ粨鏋?
  RootScope scope(vm);
  std::vector<Value> kvs;
  CxxGuard<std::vector<Value>> gkvs(vm, &kvs);  // 閿€艰浆鎹㈠彲 pyl_error锛坙ongjmp 璺宠繃鏋愭瀯锛夛細缁忔竻鐞嗛摼閲婃斁
  kvs.reserve((size_t)d->elive * 2);
  for (uint32_t i = 0; i < d->esize; i++) {
    Value k = d->entries[i].k;
    if (k == VAL_UNDEF) continue;  // 绌烘Ы/宸插垹姝绘Ы
    kvs.push_back(scope.keep(k));
    kvs.push_back(scope.keep(d->entries[i].v));
  }
  M out;
  CxxGuard<M> gout(vm, &out);
  using K = typename M::key_type;
  using V = typename M::mapped_type;
  for (size_t i = 0; i + 1 < kvs.size(); i += 2) {
    // 閿€奸『搴忚浆鎹€佸悇鑷垚鍙ワ細鍏堣浆濂界殑閿寕 CxxGuard鈥斺€斿€艰浆鎹㈠け璐ワ紙longjmp 璺宠繃鏋愭瀯锛夋椂涓嶆硠婕?
    std::remove_cv_t<std::remove_reference_t<K>> k = Conv<K>::from(vm, kvs[i]);
    CxxGuard<std::remove_cv_t<std::remove_reference_t<K>>> gk(vm, &k);
    std::remove_cv_t<std::remove_reference_t<V>> v = Conv<V>::from(vm, kvs[i + 1]);
    out.emplace(std::move(k), std::move(v));
  }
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

// pair/tuple 缁?pinned List 涓浆鍐嶆嫹鍏?Tuple
template <typename A, typename B>
struct Conv<std::pair<A, B>> {
  static Value to(VM& vm, const std::pair<A, B>& p) {
    Rooted<List*> l(vm, pyl_new_list(vm));  // 鍏冪礌杞崲鏈夊垎閰嶇偣/鍙噸鍏モ€斺€擫ist 鎸傛牴鍚庡叾 items 鍗虫牴闆?
    list_push(vm, l, Conv<A>::to(vm, p.first));
    list_push(vm, l, Conv<B>::to(vm, p.second));
    return v_ptrv(pyl_new_tuple(vm, l->items, l->size));
  }
  static std::pair<A, B> from(VM& vm, Value v) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TUPLE))
      pyl_error(vm, EXC_TYPE, "expected tuple");
    PinGuard pt(vm, v);  // 元素转换可重入脚本触发 GC，须保活外层 Tuple
    Tuple* t = (Tuple*)v_ptr(v);
    if (t->len != 2) pyl_error(vm, EXC_TYPE, "expected 2-tuple, got %u elements", t->len);
    // 涓ゆ垚鍛橀『搴忔眰鍊硷細鍏堣浆濂界殑鎴愬憳鎸?CxxGuard鈥斺€旂浜屼釜鎴愬憳杞崲澶辫触锛坙ongjmp锛夋椂涓嶆硠婕?
    using DA = std::remove_cv_t<std::remove_reference_t<A>>;
    using DB = std::remove_cv_t<std::remove_reference_t<B>>;
    DA a = Conv<A>::from(vm, t->items[0]);
    CxxGuard<DA> ga(vm, &a);
    DB b = Conv<B>::from(vm, t->items[1]);
    return {a, b};
  }
};
template <typename... Ts>
struct Conv<std::tuple<Ts...>> {
  using Holders = std::tuple<std::unique_ptr<std::remove_cv_t<std::remove_reference_t<Ts>>>...>;
  template <size_t... I>
  static Value to_impl(VM& vm, const std::tuple<Ts...>& v, std::index_sequence<I...>) {
    Rooted<List*> l(vm, pyl_new_list(vm));  // 鍚?pair锛歀ist 鎸傛牴鍚庡叾 items 鍗虫牴闆?
    int dummy[] = {0, (list_push(vm, l, Conv<Ts>::to(vm, std::get<I>(v))), 0)...};
    (void)dummy;
    return v_ptrv(pyl_new_tuple(vm, l->items, l->size));
  }
  static Value to(VM& vm, const std::tuple<Ts...>& v) {
    return to_impl(vm, v, std::index_sequence_for<Ts...>{});
  }
  // 鍗曚釜鎴愬憳鐨勮浆鎹笌鎸佹湁鍚勮嚜鎴愬彞锛氳浆鎹骇鐢熺殑涓存椂瀵硅薄鍦ㄨ鍙ユ湯鏋愭瀯銆傝嫢澶氫釜鎴愬憳鎸ゅ湪鍚屼竴鏉¤〃杈惧紡閲岋紝
  // 鍏堝墠鎴愬憳鐨勪复鏃惰绛夋暣鏉¤〃杈惧紡缁撴潫鎵嶆瀽鏋勨€斺€斿悗缁垚鍛樿浆鎹㈠け璐ワ紙longjmp 璺宠繃鏋愭瀯锛夋椂鍗虫硠婕?
  template <size_t I>
  static int from_one(VM& vm, Tuple* t, Holders& ptrs) {
    using T = std::tuple_element_t<I, std::tuple<Ts...>>;
    std::get<I>(ptrs) =
        std::make_unique<std::remove_cv_t<std::remove_reference_t<T>>>(Conv<T>::from(vm, t->items[I]));
    return 0;
  }
  template <size_t... I>
  static std::tuple<Ts...> from_impl(VM& vm, Tuple* t, std::index_sequence<I...>) {
    // 宸茶浆鎹㈢殑鎴愬憳鐢?unique_ptr 鎸佹湁銆佹暣浣撴寕 CxxGuard锛氬悗缁垚鍛樿浆鎹㈠け璐ユ椂缁忔竻鐞嗛摼閲婃斁
    Holders ptrs;
    CxxGuard<Holders> gptrs(vm, &ptrs);
    int order[] = {0, from_one<I>(vm, t, ptrs)..., 0};  // 鑺辨嫭鍙峰垵濮嬪寲鍒楄〃淇濊瘉浠庡乏鍒板彸
    (void)order;
    return std::tuple<Ts...>(std::move(*std::get<I>(ptrs))...);
  }
  static std::tuple<Ts...> from(VM& vm, Value v) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TUPLE))
      pyl_error(vm, EXC_TYPE, "expected tuple");
    PinGuard pt(vm, v);  // 元素转换可重入脚本触发 GC，须保活外层 Tuple
    Tuple* t = (Tuple*)v_ptr(v);
    if (t->len != (uint32_t)sizeof...(Ts))
      pyl_error(vm, EXC_TYPE, "expected tuple of %u elements, got %u",
                (unsigned)sizeof...(Ts), t->len);
    return from_impl(vm, t, std::index_sequence_for<Ts...>{});
  }
};

// 褰㈠弬/杩斿洖鐨?const T& 鍓ュ３锛坉ef_fn 甯告€佺鍚嶅 [](const std::vector<int>&)鈥斺€斿紩鐢ㄦ棤鐙珛琛ㄧず锛岃浆鍙戝€艰涔夈€傞潪 const T& 涓嶅尮閰嶏細from 浜х墿涓轰复鏃讹紝鏈氨涓嶅彲缁戯級
template <typename T>
struct Conv<const T&> : Conv<T> {};

// 瑁稿€奸€忎紶锛坉ict/list/tuple/bytes/瀵硅薄鈥斺€斿父瑙?STL 瀹瑰櫒缁忎笂鏂瑰鍣ㄦ棌鑷姩杞崲锛涘紓褰㈢粨鏋勭粡 raw+pyl.h 缁勮锛屾垨鐩存帴 call<Value>/def_fn 鏀跺彂锛涜繑鍥炵殑 Value璺ㄨ皟鐢ㄧ偣椤婚厤 Engine::hold 鎸佷箙淇濇椿锛?
template <> struct Conv<Value> {
  static Value to(VM&, Value v) { return v; }
  static Value from(VM&, Value v) { return v; }
};

// ---------------- 鍙傛暟鎵撳寘 / 璋冪敤 ----
template <typename... Args, size_t... I>
static void pack_args(VM& vm, uint32_t ab, std::tuple<Args...>& tup,
                      std::index_sequence<I...>) {
  int dummy[] = {0, ((std::get<I>(tup) = Conv<Args>::from(vm, vm.co->stack[ab + I])), 0)...};
  (void)dummy;
}

// 瀹夸富鈫掕剼鏈疄鍙傛墦鍖咃紙鍗宠浆鍗抽拤锛?
template <typename... Args>
struct PinnedCallArgs {
  static constexpr size_t N = sizeof...(Args);
  RootScope scope;  // 澹版槑鍦ㄦ渶鍓嶏細鍏堟瀯閫狅紙vals 鐨勮浆鎹㈠湪瀹冪殑淇濇姢涔嬩笅锛?
  Value vals[N + 1];
  explicit PinnedCallArgs(VM& vm, Args... args)
      : scope(vm), vals{scope.keep(Conv<Args>::to(vm, args))..., VAL_NONE} {}
  PinnedCallArgs(const PinnedCallArgs&) = delete;
  PinnedCallArgs& operator=(const PinnedCallArgs&) = delete;
};

// 瀹夸富妗ュ疄鍙傦細閫愪釜杞崲銆侀€愪釜鐧昏鏋愭瀯銆傚師鍏堝湪鍚屼竴鏉¤皟鐢ㄨ〃杈惧紡閲岃繛杞叏閮ㄥ疄鍙?
// 锛坒(Conv<Args>::from(...)...)锛夛紝浠讳竴鍚庣画瀹炲弬杞崲澶辫触锛堢被鍨嬩笉绗︾殑 TypeError 鎴?
// OOM锛夊嵆 pyl_error 闀胯烦鈥斺€斿凡杞崲瀹炲弬锛坰td::string/vector/map 绛夛級鐨勬瀽鏋勮璺宠繃锛?
// 姣忔澶辫触璋冪敤閮芥硠婕忋€傝繖閲屾妸宸茶浆鎹㈠厓绱犳斁杩?tuple锛屽悇鎸備竴鏉?JmpCleanup锛岄暱璺虫椂
// 鐢辨竻鐞嗛摼鏋愭瀯锛涙甯稿嚭鍙ｆ敞閿€鍚庣敱 tuple 鑷鏋愭瀯銆?
template <typename... Args>
struct HostCallArgs {
  // 存 optional<衰变类型>：形参可能是 const T&（Conv<const T&> 剥壳后返回 T），引用不能放
  // tuple；Arg 也未必可默认构造（宿主自定义类型），用 optional 的空态占位。
  template <typename A>
  using Slot = std::optional<std::decay_t<A>>;
  using Tup = std::tuple<Slot<Args>...>;
  VM& vm;
  Tup tup{};
  uint32_t nreg = 0;
  JmpCleanup cl[sizeof...(Args) ? sizeof...(Args) : 1];

  explicit HostCallArgs(VM& v) : vm(v) {}
  ~HostCallArgs() {
    for (uint32_t i = 0; i < nreg; i++) pyl_cxx_unregister(vm, &cl[i]);
  }
  HostCallArgs(const HostCallArgs&) = delete;
  HostCallArgs& operator=(const HostCallArgs&) = delete;

  template <typename T>
  static void slot_dtor(void* p, VM&) { static_cast<T*>(p)->~T(); }

  template <size_t I>
  void conv(Value v) {
    using A = std::tuple_element_t<I, std::tuple<Args...>>;  // 原形参类型（供 Conv 选特化）
    using S = Slot<A>;
    std::get<I>(tup).emplace(Conv<A>::from(vm, v));
    if constexpr (!std::is_trivially_destructible_v<S>) {
      cl[nreg].fn = &slot_dtor<S>;
      cl[nreg].p = (void*)&std::get<I>(tup);
      cl[nreg].owner = nullptr;
      cl[nreg].next = nullptr;
      pyl_cxx_register(vm, &cl[nreg]);
      nreg++;
    }
  }
  // 椤哄簭灞曞紑锛堥€楀彿鎶樺彔淇濊瘉浠庡乏鍒板彸锛夛紱off 涓哄疄鍙傚湪鏍堜笂鐨勮捣濮嬪亸绉?
  template <size_t Off, size_t... I>
  void conv_all(const Value* av, std::index_sequence<I...>) {
    (conv<I>(av[I + Off]), ...);
  }
};

template <typename Ret, typename Fn>
static Value host_conv_ret(VM& vm, Fn&& fn) {
  using DR = std::remove_cv_t<std::remove_reference_t<Ret>>;
  DR res = fn();
  if constexpr (!std::is_trivially_destructible_v<DR>) {
    CxxGuard<DR> gres(vm, &res);
    return Conv<Ret>::to(vm, res);
  } else {
    return Conv<Ret>::to(vm, res);
  }
}

template <typename Ret, typename... Args, size_t... I>
static Value invoke_free(VM& vm, uint32_t ab, Ret (*f)(Args...),
                         std::index_sequence<I...>) {
  // 姹傚€兼墍鏈夊疄鍙傚悗璋冪敤锛坕nt 鍒楄〃灞曞紑淇濊瘉椤哄簭锛?
  Value av[] = {vm.co->stack[ab + I]...};
  (void)av;
  HostCallArgs<Args...> ha(vm);
  ha.template conv_all<0>(av, std::index_sequence<I...>{});
  return host_conv_ret<Ret>(vm, [&]() {
    return std::apply([&](auto&... o) { return f(std::move(*o)...); }, ha.tup);
  });
}
template <typename... Args, size_t... I>
static Value invoke_free_void(VM& vm, uint32_t ab, void (*f)(Args...),
                              std::index_sequence<I...>) {
  Value av[] = {vm.co->stack[ab + I]...};
  (void)av;
  HostCallArgs<Args...> ha(vm);
  ha.template conv_all<0>(av, std::index_sequence<I...>{});
  std::apply([&](auto&... o) { f(std::move(*o)...); }, ha.tup);
  return VAL_NONE;
}

// 瀹夸富妗ョ殑瀹炲弬鏍￠獙锛氬悇 Thunk 鍘熷厛涓€寰?(void)nargs 涔嬪悗鎸塻izeof...(Args) 璇?stack[ab+I]
static inline void check_host_args(VM& vm, Native* self, int nargs, size_t want, Dict* kw) {
  const char* nm = self->name ? self->name->data : "native function";
  if (kw && kw->elive)
    pyl_error(vm, EXC_TYPE, "%s() takes no keyword arguments", nm);
  if (nargs < 0 || (size_t)nargs != want)
    pyl_error(vm, EXC_TYPE, "%s() takes exactly %u argument%s (%d given)", nm, (unsigned)want,
              want == 1 ? "" : "s", nargs);
}

// self 鏍￠獙锛氬繀椤绘槸瀹炰緥锛屼笖瀹炰緥鐨勭被鏄粦瀹氱殑绫绘垨鍏舵淳鐢熺被锛堣皟鐢ㄦ柟鎸?T* 瑙ｉ噴鍙ユ焺鈥斺€旂被涓嶇鍗虫寚閽堢被鍨嬫贩娣嗭級銆?
static inline Instance* host_self(VM& vm, Value self, Type* owner, const char* what) {
  if (!(v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE)) {
    pyl_error(vm, EXC_TYPE, "%s expects an instance, got %s", what, pyl_type_name(vm, self));
  }
  Instance* in = (Instance*)v_ptr(self);
  for (uint32_t i = 0; i < in->type->nmro; i++)
    if (in->type->mro[i] == owner) return in;
  const char* on = owner && owner->name ? owner->name->data : "?";
  const char* tn = in->type && in->type->name ? in->type->name->data : "?";
  pyl_error(vm, EXC_TYPE, "%s expects an instance of '%s', got an instance of '%s'", what,
            on, tn);
}

// 鎷︽埅 C++ 寮傚父璺ㄨ秺 VM setjmp/longjmp 杈圭晫锛歝atch 鍧楅€€鍑哄悗鍐嶈皟 pyl_error锛岄伩鍏嶈烦杩囧紓甯稿璞℃瀽鏋?
template <typename F>
static inline Value host_try_call(VM& vm, F&& fn) {
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
  char ebuf[512];
  bool caught = false;
  try {
    return fn();
  } catch (const std::exception& e) {
    std::snprintf(ebuf, sizeof(ebuf), "%s", e.what());
    caught = true;
  } catch (...) {
    std::snprintf(ebuf, sizeof(ebuf), "unknown C++ exception");
    caught = true;
  }
  if (caught) pyl_error(vm, EXC_RUNTIME, "%s", ebuf);
  return VAL_NONE;
#else
  (void)vm;
  return fn();
#endif
}

// 鎴愬憳鍑芥暟锛歴elf=ARG0锛堝涓绘寚閽堝瓨 Instance::host锛岃剼鏈笉鍙啓锛夛紝瀹炲弬 ARG1..N
template <typename T>
static T* self_ptr(VM& vm, uint32_t ab, Type* owner) {
  Instance* in = host_self(vm, vm.co->stack[ab], owner, "native method");
  if (!in->host || in->host_type != owner)
    pyl_error(vm, EXC_TYPE, "missing or mismatched native object handle");
  return (T*)in->host;
}

template <typename T, typename Ret, typename... Args, size_t... I>
static Value invoke_member(VM& vm, uint32_t ab, T* self, Ret (T::*f)(Args...),
                           std::index_sequence<I...>) {
  Value av[] = {vm.co->stack[ab + 1 + I]...};
  (void)av;
  HostCallArgs<Args...> ha(vm);
  ha.template conv_all<0>(av, std::index_sequence<I...>{});
  return host_conv_ret<Ret>(vm, [&]() {
    return std::apply([&](auto&... o) { return (self->*f)(std::move(*o)...); }, ha.tup);
  });
}
template <typename T, typename... Args, size_t... I>
static Value invoke_member_void(VM& vm, uint32_t ab, T* self, void (T::*f)(Args...),
                                std::index_sequence<I...>) {
  Value av[] = {vm.co->stack[ab + 1 + I]...};
  (void)av;
  HostCallArgs<Args...> ha(vm);
  ha.template conv_all<0>(av, std::index_sequence<I...>{});
  std::apply([&](auto&... o) { (self->*f)(std::move(*o)...); }, ha.tup);
  return VAL_NONE;
}
template <typename T, typename Ret, typename... Args, size_t... I>
static Value invoke_member_c(VM& vm, uint32_t ab, T* self, Ret (T::*f)(Args...) const,
                             std::index_sequence<I...>) {
  Value av[] = {vm.co->stack[ab + 1 + I]...};
  (void)av;
  HostCallArgs<Args...> ha(vm);
  ha.template conv_all<0>(av, std::index_sequence<I...>{});
  return host_conv_ret<Ret>(vm, [&]() {
    return std::apply([&](auto&... o) { return (self->*f)(std::move(*o)...); }, ha.tup);
  });
}

template <typename T, typename... Args, size_t... I>
static T* construct_at(VM& vm, uint32_t ab, std::index_sequence<I...>) {
  Value av[] = {vm.co->stack[ab + 1 + I]...};  // __init__(self, *a)：self=ARG0
  (void)av;
  HostCallArgs<Args...> ha(vm);
  ha.template conv_all<0>(av, std::index_sequence<I...>{});
  return std::apply([&](auto&... o) { return new T(std::move(*o)...); }, ha.tup);
}

// ---------------- 闈欐€佹ˉ ----
template <typename Sig>
struct Thunk;

template <typename Ret, typename... Args>
struct Thunk<Ret(Args...)> {
  static Value call(VM& vm, uint32_t ab, int nargs, Dict* kw) {
    Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
    check_host_args(vm, self, nargs, sizeof...(Args), kw);
    return host_try_call(vm, [&]() {
      return invoke_free<Ret, Args...>(vm, ab, (Ret (*)(Args...))self->user,
                                       std::index_sequence_for<Args...>{});
    });
  }
};
template <typename... Args>
struct Thunk<void(Args...)> {
  static Value call(VM& vm, uint32_t ab, int nargs, Dict* kw) {
    Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
    check_host_args(vm, self, nargs, sizeof...(Args), kw);
    return host_try_call(vm, [&]() {
      return invoke_free_void<Args...>(vm, ab, (void (*)(Args...))self->user,
                                       std::index_sequence_for<Args...>{});
    });
  }
};

// 鏈夋崟鑾?lambda/std::function锛歶ser 鎸囧悜鍫嗕笂鐩掞紙Engine 淇濇椿锛?
template <typename Ret, typename... Args>
struct Thunk<std::function<Ret(Args...)>> {
  using Fn = std::function<Ret(Args...)>;
  static Value call(VM& vm, uint32_t ab, int nargs, Dict* kw) {
    Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
    check_host_args(vm, self, nargs, sizeof...(Args), kw);
    Fn* f = (Fn*)self->user;
    return host_try_call(vm, [&]() {
      return call_impl(vm, ab, *f, std::index_sequence_for<Args...>{});
    });
  }
  template <size_t... I>
  static Value call_impl(VM& vm, uint32_t ab, Fn& f, std::index_sequence<I...>) {
    Value av[] = {vm.co->stack[ab + I]...};
    (void)av;
    HostCallArgs<Args...> ha(vm);
    ha.template conv_all<0>(av, std::index_sequence<I...>{});
    return host_conv_ret<Ret>(vm, [&]() {
      return std::apply([&](auto&... o) { return f(std::move(*o)...); }, ha.tup);
    });
  }
};

// 鎴愬憳/瀛楁鎸囬拡杞借嵎锛欼tanium ABI 涓?sizeof(鎴愬憳鎸囬拡)=16锛岀粡鍫嗙洅瀛樺偍锛坲ser 鎸囧悜鐩掞級銆?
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

// 鏋勯€犲櫒妗ヨ浇鑽凤細寮曟搸 + 缁戝畾鐨勭被锛坰elf 鏍￠獙鐢級銆俷ew 鍒嗛厤銆佸钩鍑℃瀽鏋勶紙Engine 鏋愭瀯缁熶竴 operator delete锛?
struct CtorBox {
  Engine* eng;
  Type* owner;
};

// 鎴愬憳鍑芥暟妗?
template <typename T, typename Ret, typename... Args>
struct MemberThunk {
  static Value call(VM& vm, uint32_t ab, int nargs, Dict* kw) {
    Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
    check_host_args(vm, self, nargs, sizeof...(Args) + 1, kw);  // 鍚?self
    auto* mb = (MemberBox<Ret (T::*)(Args...)>*)self->user;
    T* ptr = self_ptr<T>(vm, ab, mb->owner);
    return host_try_call(vm, [&]() {
      return invoke_member<T, Ret, Args...>(vm, ab, ptr, mb->m,
                                            std::index_sequence_for<Args...>{});
    });
  }
};
template <typename T, typename... Args>
struct MemberThunk<T, void, Args...> {
  static Value call(VM& vm, uint32_t ab, int nargs, Dict* kw) {
    Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
    check_host_args(vm, self, nargs, sizeof...(Args) + 1, kw);
    auto* mb = (MemberBox<void (T::*)(Args...)>*)self->user;
    T* ptr = self_ptr<T>(vm, ab, mb->owner);
    return host_try_call(vm, [&]() {
      return invoke_member_void<T, Args...>(vm, ab, ptr, mb->m,
                                            std::index_sequence_for<Args...>{});
    });
  }
};
template <typename T, typename Ret, typename... Args>
struct MemberThunkC {
  static Value call(VM& vm, uint32_t ab, int nargs, Dict* kw) {
    Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
    check_host_args(vm, self, nargs, sizeof...(Args) + 1, kw);
    auto* mb = (MemberBox<Ret (T::*)(Args...) const>*)self->user;
    T* ptr = self_ptr<T>(vm, ab, mb->owner);
    return host_try_call(vm, [&]() {
      return invoke_member_c<T, Ret, Args...>(vm, ab, ptr, mb->m,
                                              std::index_sequence_for<Args...>{});
    });
  }
};

// 瀛楁 getter 妗?
template <typename T, typename F>
struct FieldThunk {
  static Value call(VM& vm, uint32_t ab, int nargs, Dict* kw) {
    Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
    check_host_args(vm, self, nargs, 1, kw);  // 浠?self
    auto* mb = (MemberBox<F T::*>*)self->user;
    F T::*field = mb->m;
    T* ptr = self_ptr<T>(vm, ab, mb->owner);
    return host_try_call(vm, [&]() { return Conv<F>::to(vm, ptr->*field); });
  }
};

// ---------------- Engine ----
class Engine {
 public:
  Engine() : vm_(vm_create()), env_(nullptr) {}
  ~Engine() {
    // 反序：vm_destroy 会 drain 队列里的 __del__ 终结器，终结器可能回调本 Engine 注册的
    // 绑定方法（Native::user 指向 keep_raw_ 里的 MemberBox/CtorBox）。先释放盒子即 UAF。
    vm_destroy(vm_);
    vm_ = nullptr;
    release_raw();
  }
  Engine(const Engine&) = delete;
  Engine& operator=(const Engine&) = delete;

  VM& raw() { return *vm_; }
  Dict* env() {
    if (!env_) {
      // 鏋勯€犲埌鍏?env_ 涔嬮棿鍙湁鍒嗛厤鈥斺€斾笉鏄?GC 鐐癸紝鏃犻渶鎸傛牴
      Dict* d = pyl_new_dict(*vm_);
      dict_set_str(*vm_, d, pyl_str_c(*vm_, "__name__"),
               v_ptrv(pyl_str_c(*vm_, "__main__")));
      Module* m = (Module*)gc_alloc(*vm_, T_MODULE, sizeof(Module));
      m->name = nullptr;  // 字段先清（gc_alloc 不清零）
      m->globals = nullptr;
      m->name = pyl_str_c(*vm_, "__main__");
      m->globals = d;
      dict_set_str(*vm_, vm_->modules, m->name, v_ptrv(m));
      env_ = d;  // 全部可抛点之后才缓存：中途 OOM 长跳时缓存不指向未挂根的 dict
    }
    return env_;
  }
  void set_stdout(FILE* f) { vm_->out = f; }
  void set_stderr(FILE* f) { vm_->errout = f; }
  // 鍏抽敭鍖虹 GC锛歡c_disable 鍚庡埌瀵瑰簲 gc_enable 涔嬮棿涓嶈嚜鍔ㄥ洖鏀讹紙宓屽璁℃暟锛涙樉寮?gc.collect 浠嶆墽琛岋級銆?
  void gc_disable() { pyl_gc_disable(*vm_); }
  void gc_enable() { pyl_gc_enable(*vm_); }
  bool gc_enabled() { return !pyl_gc_is_disabled(*vm_); }
  // 瀹夸富娉ㄥ叆搴撹矾寰勶細杩藉姞 sys.path 灏撅紙瀛楅潰鏌ラ噸锛涘彲澶氭璋冪敤锛夈€?
  void add_path(const char* dir) { pyl_add_path(*vm_, dir); }

  // ---------------- 鑴氭湰鎵ц ----
  int run_file(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) {
      fprintf(stderr, "pylua: cannot open %s\n", path);
      return 2;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0 || sz > 64 * 1024 * 1024) {
      fclose(f);
      fprintf(stderr, "pylua: cannot read %s\n", path);
      return 2;
    }
    std::string src((size_t)sz, 0);
    CxxGuard<std::string> gsrc(*vm_, &src);  // 缂栬瘧/鎵ц OOM longjmp 鏃堕噴鏀炬簮缂撳啿
    size_t rd = fread(src.data(), 1, (size_t)sz, f);
    fclose(f);
    f = nullptr;  // R12锛氳鑼?搂8 閲婃斁鍚庣疆绌?
    src.resize(rd);
    // __file__ = 鑴氭湰鏂囦欢缁濆璺緞锛坮un_source 鍒欎笉瀹氫箟鈥斺€斾笌 CLI / CPython 鍚岋級
    return pyl_run_source_env(*vm_, src.data(), (uint32_t)src.size(), path, env(), path);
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
    // 杞崲鏈熼棿閽変綇杩斿洖鍊硷細pyl_call 鍙妸瀹冩敹鍏昏繘淇濇椿琛?
    PinGuard rpin(*vm_, r);
    return Conv<Ret>::from(*vm_, r);
  }

  // 寮傚父瀵硅薄 鈫?"绫诲瀷: 娑堟伅"銆?
  std::string exc_text(VM& vm, Value exc) {
    if (v_is_ptr(vm.mem_err) && exc == vm.mem_err)
      return "MemoryError: out of memory";
    std::string tn = pyl_type_name(vm, exc);  // 涓存椂缂撳啿锛屽厛鎷疯蛋
    std::string msg;
    if (guarded_from(vm, exc, &msg, false))
      return tn + ": " + msg;
    last_error_ = tn + ": <exception in str()>";
    return last_error_;
  }

  // 鍙椾繚鎶よ皟鐢細鑴氭湰鍑芥暟鎶涢敊鏃惰繑鍥?false 骞跺甫鍑哄紓甯告弿杩帮紙涓?abort銆佷笉鎵撳嵃锛塕et 闇€鍙粯璁ゆ瀯閫狅紱鏃犻敊璇椂鍐欏叆 *out
  template <typename Ret, typename... Args>
  bool try_call(Ret* out, const char* fn, Args... args) {
    return try_call_of<Ret>("__main__", fn, out, args...);
  }
  template <typename Ret, typename... Args>
  bool try_call_of(const char* module, const char* fn, Ret* out, Args... args) {
    // 查找与参数封送同样会分配（pyl_str_c / Conv::to）并可能 OOM longjmp；只在 pyl_pcall
    // 内部 setjmp 不够——无 recover 帧时会 abort。整段纳入本层受保护窗口。
    VM& vm = *vm_;
    jmp_buf jb;
    jmp_buf* volatile saved = vm.recover;
    Coroutine* volatile entry_co = vm.co;
    CallInfo* volatile entry_ci = vm.co->ci;
    uint32_t volatile entry_top = vm.co->stack_top;
    uint32_t volatile host_calls0 = vm.host_calls;
    uint32_t pause_d0 = vm.pause_n;
    if (setjmp(jb)) {
      pyl_gc_pause_land(vm, pause_d0);  // 落点第一句：先恢复禁 GC 计数
      pyl_land_recover(vm, &jb, saved, entry_co, entry_ci, entry_top, host_calls0, pause_d0);
      last_error_ = exc_text(vm, vm.err);
      vm.err_pending = 0;
      return false;
    }
    vm.recover = &jb;
    bool ok = false;
    do {
      Value f = global_of(module, fn);
      if (f == VAL_NONE) {
        last_error_ = "function not found: " + std::string(module) + "." + fn;
        break;
      }
      PinnedCallArgs<Args...> pa(*vm_, args...);
      Value r;
      if (pyl_pcall(*vm_, f, pa.vals, (uint32_t)sizeof...(Args), &r) != 0) {
        last_error_ = exc_text(*vm_, r);
        break;
      }
      ok = guarded_from(*vm_, r, out);
    } while (0);
    vm.recover = saved;
    vm.err_pending = 0;
    return ok;
  }
  const std::string& last_error() const { return last_error_; }

  // ---------------- 寮傛璋冪敤 ----
  // 璋冪敤鑴氭湰 async 鍑芥暟骞堕樆濉為┍鍔ㄨ嚦瀹屾垚 = asyncio.run(fn(args...))銆?
  template <typename Ret, typename... Args>
  Ret call_async(const char* fn, Args... args) {
    return call_async_of<Ret>("__main__", fn, args...);
  }
  template <typename Ret, typename... Args>
  Ret call_async_of(const char* module, const char* fn, Args... args) {
    Value runf = asyncio_run_fn();
    if (runf == VAL_NONE)
      pyl_error(*vm_, EXC_IMPORT, "asyncio module unavailable (call_async)");
    PinGuard prun(*vm_, runf);
    Value f = global_of(module, fn);
    if (f == VAL_NONE)
      pyl_error(*vm_, EXC_NAME, "function '%s.%s' not found", module, fn);
    PinnedCallArgs<Args...> pa(*vm_, args...);
    Value coro = pyl_call(*vm_, f, pa.vals, (uint32_t)sizeof...(Args));
    if (!v_is_ptr(coro) || v_ptr(coro)->tt != T_COROUTINE)
      pyl_error(*vm_, EXC_TYPE, "'%s.%s' is not an async function", module, fn);
    Value r = pyl_call(*vm_, runf, &coro, 1);  // 浼犱笉閽夛細coro 鍏ュ彛鍘嬫爤鎴愭牴
    PinGuard rpin(*vm_, r);  // 杞崲鏈熼棿閽変綇杩斿洖鍊硷紙鍚?call_of锛?
    return Conv<Ret>::from(*vm_, r);
  }
  // 鍙椾繚鎶ょ増鏈細鍗忕▼寮傚父/闈?async 鍑芥暟/鏃?asyncio 杩斿洖 false锛坙ast_error 甯﹀洖鎻忚堪锛?
  template <typename Ret, typename... Args>
  bool try_call_async(Ret* out, const char* fn, Args... args) {
    return try_call_async_of<Ret>("__main__", fn, out, args...);
  }
  template <typename Ret, typename... Args>
  bool try_call_async_of(const char* module, const char* fn, Ret* out, Args... args) {
    // 同 try_call_of：asyncio_run_fn / global_of / PinnedCallArgs 都在 pyl_pcall 之外分配。
    VM& vm = *vm_;
    jmp_buf jb;
    jmp_buf* volatile saved = vm.recover;
    Coroutine* volatile entry_co = vm.co;
    CallInfo* volatile entry_ci = vm.co->ci;
    uint32_t volatile entry_top = vm.co->stack_top;
    uint32_t volatile host_calls0 = vm.host_calls;
    uint32_t pause_d0 = vm.pause_n;
    if (setjmp(jb)) {
      pyl_gc_pause_land(vm, pause_d0);  // 落点第一句：先恢复禁 GC 计数
      pyl_land_recover(vm, &jb, saved, entry_co, entry_ci, entry_top, host_calls0, pause_d0);
      last_error_ = exc_text(vm, vm.err);
      vm.err_pending = 0;
      return false;
    }
    vm.recover = &jb;
    bool ok = false;
    do {
      Value runf = asyncio_run_fn();
      if (runf == VAL_NONE) {
        last_error_ = "asyncio module unavailable";
        break;
      }
      PinGuard prun(*vm_, runf);
      Value f = global_of(module, fn);
      if (f == VAL_NONE) {
        last_error_ = "function not found: " + std::string(module) + "." + fn;
        break;
      }
      PinnedCallArgs<Args...> pa(*vm_, args...);
      Value coro;
      if (pyl_pcall(*vm_, f, pa.vals, (uint32_t)sizeof...(Args), &coro) != 0) {
        last_error_ = exc_text(*vm_, coro);
        break;
      }
      if (!v_is_ptr(coro) || v_ptr(coro)->tt != T_COROUTINE) {
        last_error_ = std::string(fn) + " is not an async function";
        break;
      }
      Value run_args[1] = {coro};
      Value r;
      if (pyl_pcall(*vm_, runf, run_args, 1, &r) != 0) {  // 传不钉：coro 入口压栈成根
        last_error_ = exc_text(*vm_, r);
        break;
      }
      ok = guarded_from(*vm_, r, out);
    } while (0);
    vm.recover = saved;
    vm.err_pending = 0;
    return ok;
  }

  // ---------------- 鍑芥暟娉ㄥ唽 ----
  template <typename Ret, typename... Args>
  Engine& def(const char* name, Ret (*fn)(Args...)) {
    reg_builtin(name, Thunk<Ret(Args...)>::call, (void*)fn);
    return *this;
  }
  // lambda / std::function锛堝彲鎹曡幏锛涜浇鑽风敱寮曟搸淇濇椿锛?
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
  // 瑁?NativeFn 閫氶亾锛堥€冪敓鑸憋級
  Engine& def_native(const char* name, NativeFn fn, void* user = nullptr) {
    reg_builtin(name, fn, user);
    return *this;
  }

  // ---------------- 绫绘敞鍐?----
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
      // 瀹炲弬鍒?pyl_call 鍏ュ彛澶嶅埗鍏ユ爤涔嬮棿鍙湁鍒嗛厤鈥斺€斾笉鏄?GC 鐐癸紝鏃犻渶鎸傛牴
      cls_ = pyl_call(*e.vm_, cc, args, 3);
      cls_dict_ = ((Type*)v_ptr(cls_))->dict;
      // 娉ㄥ唽杩?builtins 骞剁粡鎸佷箙鏍硅〃淇濇椿
      dict_set_str(*e.vm_, e.vm_->builtins, pyl_str_c(*e.vm_, name), cls_);
      e.hold(cls_);
    }
    Type* type() const { return (Type*)v_ptr(cls_); }

    template <typename... Args>
    ClassBinder& ctor() {
      auto thunk = +[](VM& vm, uint32_t ab, int nargs, Dict* kw) -> Value {
        Native* self = (Native*)v_ptr(vm.co->stack[ab - 1]);
        check_host_args(vm, self, nargs, sizeof...(Args) + 1, kw);  // self + 鏋勯€犲疄鍙?
        CtorBox* cb = (CtorBox*)self->user;
        Engine* eng = cb->eng;
        // self 鍏堟牎楠屽啀鏋勯€狅細闈炴湰绫诲疄渚嬬洿鎺?TypeError
        Instance* in = host_self(vm, vm.co->stack[ab], cb->owner, "__init__");
        return host_try_call(vm, [&]() -> Value {
          T* obj = construct_at<T, Args...>(vm, ab, std::index_sequence_for<Args...>{});
          eng->own_obj<T>(obj);
          // 棣栧缓杈瑰睆闅滐紙鍚?pyl_setattr B2锛?
          if (!in->attrs) {
            in->attrs = pyl_new_dict(vm);
            gc_barrier(vm, (GCObject*)in, v_ptrv(in->attrs));
          }
          // 瀹夸富鎸囬拡鏀?Instance::host锛氫笉鍐嶆毚闇蹭负鑴氭湰鍙啓灞炴€?__ptr锛堟棫鐗堝彲琚敼鍐?鈫?浠绘剰鎸囬拡璇诲啓锛?
          if (in->host_type && in->host_type != cb->owner)
            pyl_error(vm, EXC_TYPE, "cannot re-initialize native object with different host type");
          in->host = obj;
          in->host_type = cb->owner;
          gc_barrier(vm, (GCObject*)in, v_ptrv(cb->owner));
          return VAL_NONE;
        });
      };
      void* box = new CtorBox{&eng_, type()};
      eng_.keep_member_box(box);
      eng_.reg_on(cls_dict_, "__init__", thunk, box);
      return *this;
    }

    template <typename Ret, typename... Args>
    ClassBinder& def(const char* mname, Ret (T::*fn)(Args...)) {
      void* box = member_box(fn, type());
      eng_.keep_member_box(box);  // 先登记属主：reg_on 内部有分配，OOM 长跳时晚登记即永久泄漏
      eng_.reg_on(cls_dict_, mname, MemberThunk<T, Ret, Args...>::call, box);
      return *this;
    }
    template <typename Ret, typename... Args>
    ClassBinder& def(const char* mname, Ret (T::*fn)(Args...) const) {
      void* box = member_box(fn, type());
      eng_.keep_member_box(box);
      eng_.reg_on(cls_dict_, mname, MemberThunkC<T, Ret, Args...>::call, box);
      return *this;
    }

    template <typename F>
    ClassBinder& def_readonly(const char* fname, F T::*field) {
      // property 璇箟锛歠get native锛堣皟鐢ㄧ害瀹氾細pyl_call(fget, [obj])锛宼hunk 鍐?self_ptr 璇?stack[ab]锛?
      auto* box = member_box(field, type());
      eng_.keep_member_box(box);
      // 鍒板叆 cls_dict_ 涔嬮棿鍙湁鍒嗛厤锛堥┗鐣?dict_set_str锛夆€斺€斾笉鏄?GC 鐐癸紝鏃犻渶鎸傛牴锛涘瓧娈靛厛娓咃紙gc_alloc 涓嶆竻闆讹級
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
      w->c = VAL_NONE;    // 无 fdel（gc_alloc 不清零：四槽逐一写全）
      w->d = VAL_NONE;    // 无 doc
      dict_set_str(*eng_.vm_, cls_dict_, pyl_str_c(*eng_.vm_, fname), v_ptrv(w));
      return *this;
    }

   private:
    Engine& eng_;
    Value cls_;
    Dict* cls_dict_ = nullptr;
  };

  template <typename T>
  ClassBinder<T> def_class(const char* name) {
    return ClassBinder<T>(*this, name);
  }

  // ---------------- 鎸佷箙鏍硅〃 ----
  // Engine::call 杩斿洖鐨?Value 钀?C++ 灞€閮ㄥ悗涓嶅湪浠讳綍鏍归泦鈥斺€斾笅涓€娆?pyl_call/鍒嗛厤瑙﹀彂 GC 鍗冲彲鑳借鍥炴敹銆?
  Dict* roots() {
    if (!roots_) {
      // 鎳掑缓鏈熷彧鏈夊垎閰嶁€斺€斾笉鏄?GC 鐐癸紝鏃犻渶鎸傛牴锛涘瓧娈靛厛娓咃紙gc_alloc 涓嶆竻闆讹級
      Module* m = (Module*)gc_alloc(*vm_, T_MODULE, sizeof(Module));
      m->name = nullptr;
      m->globals = nullptr;
      m->name = pyl_str_c(*vm_, "__embed_roots__");
      m->globals = pyl_new_dict(*vm_);
      dict_set_str(*vm_, m->globals, m->name, v_ptrv(m->name));
      dict_set_str(*vm_, vm_->modules, m->name, v_ptrv(m));
      roots_ = m->globals;  // 全部可抛点之后才缓存（同 env()）
    }
    return roots_;
  }
  int64_t hold(Value v) {
    // roots 鎳掑缓涓庢暣鏁伴敭鐨?dict_set 閮藉彧鏈夊垎閰嶁€斺€斿叆琛ㄥ墠鏃犻渶涓存椂鏍?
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

  // 鍐呴儴锛氬璞′繚娲?
  template <typename T>
  void own_obj(T* p) {
    objects_.push_back(std::shared_ptr<void>(p, [](void* q) { delete (T*)q; }));
  }
  void reg_on(Dict* d, const char* name, NativeFn fn, void* user) {
    // 鍒板叆 d 涔嬮棿鍙湁鍒嗛厤鈥斺€斾笉鏄?GC 鐐癸紝鏃犻渶鎸傛牴锛涘瓧娈靛厛娓咃紙gc_alloc 涓嶆竻闆讹級
    Native* n = (Native*)gc_alloc(*vm_, T_NATIVE, sizeof(Native));
    n->name = nullptr;
    n->fn = nullptr;
    n->user = nullptr;
    n->name = pyl_str_c(*vm_, name);
    n->fn = fn;
    n->user = user;
    dict_set_str(*vm_, d, n->name, v_ptrv(n));
  }
  // 鎴愬憳鐩掞紙骞冲嚒鏋愭瀯锛夌櫥璁帮細Engine 鏋愭瀯缁熶竴 operator delete
  void keep_member_box(void* p) { keep_raw_.push_back(p); }

 private:
  VM* vm_;
  Dict* env_ = nullptr;
  Dict* roots_ = nullptr;      // 鎸佷箙鏍硅〃锛坃_embed_roots__ 妯″潡 globals锛涙噿寤猴級
  int64_t roots_next_ = 1;     // hold 鍙ュ彂鑷
  std::string last_error_;
  std::vector<std::shared_ptr<void>> objects_;
  std::vector<std::shared_ptr<void>> keep_;
  std::vector<void*> keep_raw_;

  // try_* 灏鹃儴 Ret 杞崲淇濇姢甯?
  template <typename Ret>
  bool guarded_from(VM& vm, Value r, Ret* out, bool format_err = true) {
    jmp_buf jb;
    jmp_buf* volatile saved = vm.recover;
    uint32_t volatile pause_d0 = vm.pause_n;  // GcPause 鐧昏鏍堟按浣?
    PinGuard rpin(vm, r);  // 杞崲鏈熼棿閽変綇杩斿洖鍊?/ 寮傚父瀵硅薄锛坃_str__ 閲嶅叆浼氭埅淇濇椿琛級
    Coroutine* volatile entry_co = vm.co;
    CallInfo* volatile entry_ci = vm.co->ci;
    uint32_t volatile entry_top = vm.co->stack_top;
    uint32_t volatile host_calls0 = vm.host_calls;
    if (setjmp(jb)) {
      pyl_land_recover(vm, &jb, saved, entry_co, entry_ci, entry_top, host_calls0, pause_d0);
      vm.err_pending = 0;  // 椤诲厛娓呭啀鍙栨秷鎭細pyl_strvalue=str 浼氶噸鍏?execute
      // 棰勭疆 OOM 鍗曚緥锛氬瓧闈㈤噺鐩村彇鈥斺€攑yl_strvalue 浼氭墽琛屽紓甯哥被 __str__锛堣剼鏈紝闇€鍒嗛厤锛夛紝纭?OOM 涓嬪啀鎶涘嵆鏃?recover 鍙惤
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
    vm.err_pending = 0;  // 闃叉畫鐣欐薄鏌撳悗缁皟鐢紙鍚?pcall锛?
    pyl_gc_pause_exit_check(vm, pause_d0, "Engine::guarded_from");
    return true;
  }

  void release_raw() {
    // MemberBox 鍧囦负 new 鍒嗛厤銆佸钩鍑℃瀽鏋?
    for (void* p : keep_raw_) ::operator delete(p);
    keep_raw_.clear();
  }

  void reg_builtin(const char* name, NativeFn fn, void* user) {
    reg_on(vm_->builtins, name, fn, user);
  }

  // 鍙?asyncio.run
  Value asyncio_run_fn() {
    Value m;
    if (!dict_get_str(*vm_, vm_->modules, pyl_str_c(*vm_, "asyncio"), &m) ||
        !(v_is_ptr(m) && v_ptr(m)->tt == T_MODULE)) {
      Value imp;
      if (!dict_get_str(*vm_, vm_->builtins, pyl_str_c(*vm_, "__import__"), &imp))
        return VAL_NONE;
      Value name = v_ptrv(pyl_str_c(*vm_, "asyncio"));
      PinGuard pname(*vm_, name);  // 璺?pyl_pcall 淇濇椿瀹炲弬锛堝悓涓嬫柟 prun锛?
      Value args[1] = {name};
      Value r;
      if (pyl_pcall(*vm_, imp, args, 1, &r) != 0 || !v_is_ptr(r) || v_ptr(r)->tt != T_MODULE)
        return VAL_NONE;
      m = r;  // 瀵煎叆鎴愬姛鍗冲凡鐧昏 vm.modules锛堝父椹绘牴锛?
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

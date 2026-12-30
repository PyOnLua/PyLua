// pylua_api.h — C++ 宿主嵌入 API（header-only，技术方案 §10）。

#pragma once
#include "../pyl.h"
#include <cstdio>
#include <exception>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace pylua {

using namespace pyl;

class Engine;

class ScriptError : public std::runtime_error {
  public:
    using std::runtime_error::runtime_error;
};

// ---------------- 值转换模板 ----
template <typename T> struct Conv;

template <> struct Conv<int64_t> {
    static Value to(VM &vm, int64_t v) { return pyl_int(vm, v); }
    static int64_t from(VM &vm, Value v) {
        int64_t i;
        if (!v_as_int64(vm, v, &i))
            pyl_error(vm, EXC_TYPE, "expected int");
        return i;
    }
};
template <> struct Conv<int> {
    static Value to(VM &vm, int v) { return pyl_int(vm, v); }
    static int from(VM &vm, Value v) {
        int64_t i = Conv<int64_t>::from(vm, v);
        if (i < INT32_MIN || i > INT32_MAX)
            pyl_error(vm, EXC_OVERFLOW, "int out of range for C int");
        return (int)i;
    }
};
template <> struct Conv<double> {
    static Value to(VM &, double v) { return v_dblv(v); }
    // 非数值抛 TypeError：此前 v_as_double 静默给 0.0——脚本返回字符串 / None 时宿主拿到 0.0 而不是错误。
    static double from(VM &vm, Value v) {
        double d;
        if (!v_as_double_chk(vm, v, &d))
            pyl_error(vm, EXC_TYPE, "expected float");
        return d;
    }
};
template <> struct Conv<bool> {
    static Value to(VM &, bool v) { return v ? VAL_TRUE : VAL_FALSE; }
    static bool from(VM &vm, Value v) { return pyl_truthy(vm, v); }
};
template <> struct Conv<std::string> {
    static Value to(VM &vm, const std::string &v) {
        if (v.size() > 0xFFFFFFFFull) // Str.len 为 uint32：不得静默截断（L3）
            pyl_error(vm, EXC_OVERFLOW, "string too large");
        return v_ptrv(pyl_str_new(vm, v.data(), (uint32_t)v.size(), false));
    }
    static std::string from(VM &vm, Value v) {
        Str *s = pyl_strvalue(vm, v);
        return std::string(s->data, s->len);
    }
};
template <> struct Conv<const char *> {
    static Value to(VM &vm, const char *v) {
        if (!v)
            return VAL_NONE; // 空指针 → None（此前 strlen(NULL) 直接崩，审计-11 L7）
        const size_t n = strlen(v);
        if (n > 0xFFFFFFFFull)
            pyl_error(vm, EXC_OVERFLOW, "string too large"); // L3
        return v_ptrv(pyl_str_new(vm, v, (uint32_t)n, false));
    }
    // 🔴出借指针契约：返回的 data 指针仅在下一次可能分配/重入脚本（pyl_call/ dict_set/pyl_strvalue
    // 等）之前有效——任何此类调用后旧指针须重取。 HostCallArgs 经 HostArgSlot 立即拷入 std::string
    // 保活（H-10）；直接调用 Conv<const char*>::from 的代码须自行遵循此契约。
    static const char *from(VM &vm, Value v) { return pyl_strvalue(vm, v)->data; }
};
// 非 const 字符数组/指针实参：const Args& 绑定时字面量推导为 char[N]，decay 后落到这里
template <> struct Conv<char *> {
    static Value to(VM &vm, const char *v) { return Conv<const char *>::to(vm, v); }
    // HostArgSlot<A,char*> 走 Conv<A>::from（M16）：宿主可写字符串由 HostMutCStrArg 拷贝，
    // 不直接改写脚本串内存。
    static const char *from(VM &vm, Value v) { return Conv<const char *>::from(vm, v); }
};

// ---------------- ABI 专项：宿主实参根保护 / 嵌套借用指针约束 ----------------
// ABI-H1：HostCallArgs 逐项转换实参（__str__/__bool__ 等用户代码可触发 GC），转换结果
// 在全部转换完成前无根；下列递归 trait 在转换后立即把含 GC 引用的值挂入 RootScope，
// 全部转换完毕后刷新为搬迁后地址，再交给宿主函数。不含 GC 引用的宿主类型为 no-op。
struct HostRootState {
    RootScope &scope;
    std::vector<RootScope::Slot> roots;
    size_t pos = 0;
    explicit HostRootState(RootScope &s) : scope(s) {}
    void add(Value v) { roots.push_back(scope.slot(v)); }
    Value get(size_t i) const { return scope.get(roots[i]); }
};

template <typename T> struct HostTypeHasValueImpl : std::false_type {};
template <> struct HostTypeHasValueImpl<Value> : std::true_type {};
template <typename T> struct HostTypeHasValueImpl<std::vector<T>> : HostTypeHasValueImpl<std::decay_t<T>> {};
template <typename T> struct HostTypeHasValueImpl<std::optional<T>> : HostTypeHasValueImpl<std::decay_t<T>> {};
template <typename A, typename B>
struct HostTypeHasValueImpl<std::pair<A, B>>
    : std::integral_constant<bool, HostTypeHasValueImpl<std::decay_t<A>>::value ||
                                       HostTypeHasValueImpl<std::decay_t<B>>::value> {};
template <typename... Ts>
struct HostTypeHasValueImpl<std::tuple<Ts...>>
    : std::integral_constant<bool, (HostTypeHasValueImpl<std::decay_t<Ts>>::value || ...)> {};
template <typename K, typename V>
struct HostTypeHasValueImpl<std::map<K, V>>
    : std::integral_constant<bool, HostTypeHasValueImpl<std::decay_t<K>>::value ||
                                       HostTypeHasValueImpl<std::decay_t<V>>::value> {};
template <typename K, typename V>
struct HostTypeHasValueImpl<std::unordered_map<K, V>>
    : std::integral_constant<bool, HostTypeHasValueImpl<std::decay_t<K>>::value ||
                                       HostTypeHasValueImpl<std::decay_t<V>>::value> {};
template <typename T> struct HostTypeHasValue : HostTypeHasValueImpl<std::remove_cv_t<std::remove_reference_t<T>>> {};

template <typename T> struct HostArgPinImpl {
    static void pin(VM &, HostRootState &, T &) {}
    static void refresh(HostRootState &, T &) {}
};
template <> struct HostArgPinImpl<Value> {
    static void pin(VM &, HostRootState &st, Value &v) { st.add(v); }
    static void refresh(HostRootState &st, Value &v) { v = st.get(st.pos++); }
};
template <typename T> struct HostArgPinImpl<std::vector<T>> {
    using ET = std::remove_cv_t<std::remove_reference_t<T>>;
    static void pin(VM &vm, HostRootState &st, std::vector<T> &v) {
        if constexpr (HostTypeHasValue<ET>::value) {
            for (auto &e : v)
                HostArgPinImpl<ET>::pin(vm, st, e);
        } else {
            (void)vm;
            (void)st;
            (void)v;
        }
    }
    static void refresh(HostRootState &st, std::vector<T> &v) {
        if constexpr (HostTypeHasValue<ET>::value) {
            for (auto &e : v)
                HostArgPinImpl<ET>::refresh(st, e);
        } else {
            (void)st;
            (void)v;
        }
    }
};
template <typename T> struct HostArgPinImpl<std::optional<T>> {
    using ET = std::remove_cv_t<std::remove_reference_t<T>>;
    static void pin(VM &vm, HostRootState &st, std::optional<T> &o) {
        if constexpr (HostTypeHasValue<ET>::value) {
            if (o.has_value())
                HostArgPinImpl<ET>::pin(vm, st, *o);
        } else {
            (void)vm;
            (void)st;
            (void)o;
        }
    }
    static void refresh(HostRootState &st, std::optional<T> &o) {
        if constexpr (HostTypeHasValue<ET>::value) {
            if (o.has_value())
                HostArgPinImpl<ET>::refresh(st, *o);
        } else {
            (void)st;
            (void)o;
        }
    }
};
template <typename A, typename B> struct HostArgPinImpl<std::pair<A, B>> {
    static_assert(!(HostTypeHasValue<A>::value && std::is_const_v<std::remove_reference_t<A>>),
                  "std::pair first element containing pyl::Value cannot be const");
    static_assert(!(HostTypeHasValue<B>::value && std::is_const_v<std::remove_reference_t<B>>),
                  "std::pair second element containing pyl::Value cannot be const");
    using EA = std::remove_cv_t<std::remove_reference_t<A>>;
    using EB = std::remove_cv_t<std::remove_reference_t<B>>;
    static void pin(VM &vm, HostRootState &st, std::pair<A, B> &p) {
        if constexpr (HostTypeHasValue<EA>::value)
            HostArgPinImpl<EA>::pin(vm, st, p.first);
        if constexpr (HostTypeHasValue<EB>::value)
            HostArgPinImpl<EB>::pin(vm, st, p.second);
    }
    static void refresh(HostRootState &st, std::pair<A, B> &p) {
        if constexpr (HostTypeHasValue<EA>::value)
            HostArgPinImpl<EA>::refresh(st, p.first);
        if constexpr (HostTypeHasValue<EB>::value)
            HostArgPinImpl<EB>::refresh(st, p.second);
    }
};
template <typename... Ts> struct HostArgPinImpl<std::tuple<Ts...>> {
    template <size_t I> static void pin_one(VM &vm, HostRootState &st, std::tuple<Ts...> &t) {
        using ET = std::tuple_element_t<I, std::tuple<Ts...>>;
        static_assert(!(HostTypeHasValue<ET>::value && std::is_const_v<std::remove_reference_t<ET>>),
                      "std::tuple element containing pyl::Value cannot be const");
        if constexpr (HostTypeHasValue<ET>::value && !std::is_const_v<std::remove_reference_t<ET>>) {
            HostArgPinImpl<std::remove_cv_t<std::remove_reference_t<ET>>>::pin(vm, st, std::get<I>(t));
        } else {
            (void)vm;
            (void)st;
            (void)t;
        }
    }
    template <size_t I> static void refresh_one(HostRootState &st, std::tuple<Ts...> &t) {
        using ET = std::tuple_element_t<I, std::tuple<Ts...>>;
        if constexpr (HostTypeHasValue<ET>::value && !std::is_const_v<std::remove_reference_t<ET>>) {
            HostArgPinImpl<std::remove_cv_t<std::remove_reference_t<ET>>>::refresh(st, std::get<I>(t));
        } else {
            (void)st;
            (void)t;
        }
    }
    template <size_t... I>
    static void pin_impl(VM &vm, HostRootState &st, std::tuple<Ts...> &t, std::index_sequence<I...>) {
        (pin_one<I>(vm, st, t), ...);
    }
    template <size_t... I>
    static void refresh_impl(HostRootState &st, std::tuple<Ts...> &t, std::index_sequence<I...>) {
        (refresh_one<I>(st, t), ...);
    }
    static void pin(VM &vm, HostRootState &st, std::tuple<Ts...> &t) {
        pin_impl(vm, st, t, std::index_sequence_for<Ts...>{});
    }
    static void refresh(HostRootState &st, std::tuple<Ts...> &t) {
        refresh_impl(st, t, std::index_sequence_for<Ts...>{});
    }
};
template <typename K, typename V> struct HostArgPinImpl<std::map<K, V>> {
    static constexpr bool k_active = HostTypeHasValue<K>::value || HostTypeHasValue<V>::value;
    static constexpr bool k_key_active = HostTypeHasValue<K>::value;
    static void pin(VM &vm, HostRootState &st, std::map<K, V> &m) {
        if constexpr (k_active) {
            for (auto &kv : m) {
                if constexpr (k_key_active)
                    HostArgPinImpl<K>::pin(vm, st, const_cast<K &>(kv.first));
                if constexpr (HostTypeHasValue<V>::value)
                    HostArgPinImpl<V>::pin(vm, st, kv.second);
            }
        } else {
            (void)vm;
            (void)st;
            (void)m;
        }
    }
    static void refresh(HostRootState &st, std::map<K, V> &m) {
        if constexpr (!k_active) {
            (void)st;
            (void)m;
        } else if constexpr (!k_key_active) {
            for (auto &kv : m)
                HostArgPinImpl<V>::refresh(st, kv.second);
        } else {
            std::vector<decltype(m.extract(m.begin()))> nodes;
            nodes.reserve(m.size());
            while (!m.empty()) {
                auto node = m.extract(m.begin());
                HostArgPinImpl<K>::refresh(st, node.key());
                HostArgPinImpl<V>::refresh(st, node.mapped());
                nodes.push_back(std::move(node));
            }
            for (auto &node : nodes)
                m.insert(std::move(node));
        }
    }
};
template <typename K, typename V> struct HostArgPinImpl<std::unordered_map<K, V>> {
    static constexpr bool k_active = HostTypeHasValue<K>::value || HostTypeHasValue<V>::value;
    static constexpr bool k_key_active = HostTypeHasValue<K>::value;
    static void pin(VM &vm, HostRootState &st, std::unordered_map<K, V> &m) {
        if constexpr (k_active) {
            for (auto &kv : m) {
                if constexpr (k_key_active)
                    HostArgPinImpl<K>::pin(vm, st, const_cast<K &>(kv.first));
                if constexpr (HostTypeHasValue<V>::value)
                    HostArgPinImpl<V>::pin(vm, st, kv.second);
            }
        } else {
            (void)vm;
            (void)st;
            (void)m;
        }
    }
    static void refresh(HostRootState &st, std::unordered_map<K, V> &m) {
        if constexpr (!k_active) {
            (void)st;
            (void)m;
        } else if constexpr (!k_key_active) {
            for (auto &kv : m)
                HostArgPinImpl<V>::refresh(st, kv.second);
        } else {
            std::vector<decltype(m.extract(m.begin()))> nodes;
            nodes.reserve(m.size());
            while (!m.empty()) {
                auto node = m.extract(m.begin());
                HostArgPinImpl<K>::refresh(st, node.key());
                HostArgPinImpl<V>::refresh(st, node.mapped());
                nodes.push_back(std::move(node));
            }
            for (auto &node : nodes)
                m.insert(std::move(node));
        }
    }
};
template <typename T> using HostArgPin = HostArgPinImpl<std::remove_cv_t<std::remove_reference_t<T>>>;

// ABI-L4：容器内 const char*/char* 是借出指针，后续元素/实参转换触发 GC 会悬垂。
// 顶层实参由 HostArgSlot 拷贝到 HostCStrArg/HostMutCStrArg；容器内一律禁用（编译期报错）。
template <typename T> struct HostNestedCStrImpl : std::false_type {};
template <> struct HostNestedCStrImpl<const char *> : std::true_type {};
template <> struct HostNestedCStrImpl<char *> : std::true_type {};
template <typename T> struct HostNestedCStrImpl<std::vector<T>> : HostNestedCStrImpl<std::decay_t<T>> {};
template <typename T> struct HostNestedCStrImpl<std::optional<T>> : HostNestedCStrImpl<std::decay_t<T>> {};
template <typename A, typename B>
struct HostNestedCStrImpl<std::pair<A, B>>
    : std::integral_constant<bool, HostNestedCStrImpl<std::decay_t<A>>::value ||
                                       HostNestedCStrImpl<std::decay_t<B>>::value> {};
template <typename... Ts>
struct HostNestedCStrImpl<std::tuple<Ts...>>
    : std::integral_constant<bool, (HostNestedCStrImpl<std::decay_t<Ts>>::value || ...)> {};
template <typename K, typename V>
struct HostNestedCStrImpl<std::map<K, V>>
    : std::integral_constant<bool, HostNestedCStrImpl<std::decay_t<K>>::value ||
                                       HostNestedCStrImpl<std::decay_t<V>>::value> {};
template <typename K, typename V>
struct HostNestedCStrImpl<std::unordered_map<K, V>>
    : std::integral_constant<bool, HostNestedCStrImpl<std::decay_t<K>>::value ||
                                       HostNestedCStrImpl<std::decay_t<V>>::value> {};
template <typename T> struct HostNestedCStr : HostNestedCStrImpl<std::decay_t<T>> {};
template <typename T> inline constexpr bool host_nested_cstr_v = HostNestedCStr<T>::value;

// ---------------- STL 容器族（模板递归 → 任意嵌套） ----
// to 方向填装纪律：容器在建→填期间挂根。
template <typename T> struct Conv<std::vector<T>> {
    static Value to(VM &vm, const std::vector<T> &v) {
        if (v.size() > 0x3FFFFFFFu) // cap/size 为 uint32：静默截断会把元素丢出活区
            pyl_error(vm, EXC_OVERFLOW, "vector too large for list");
        // 按元素数构造（pyl_new_list_n）：小容器整个内联在对象里；大容器默认对象 + 外置块。
        // 不能对 pyl_new_list 的 items 直接 realloc——那是对象内部指针（堆破坏）。
        Root<List> l(vm, v.empty() ? pyl_new_list(vm) : pyl_new_list_n(vm, (uint32_t)v.size())); // 容器跨填装保活
        for (const T &e : v) {
            // 先求值元素转换（可触发搬迁 GC），再从 Rooted 根槽重取当前 List*：
            // 延后求值避免 `l` 与 `Conv<T>::to` 的未指定实参求值顺序导致写旧地址（H12）。
            Value elem = Conv<T>::to(vm, e);
            NoGCGuard ng(vm);
            list_push(vm, l.raw(ng), elem);
        }
        return v_ptrv(l);
    }
    static std::vector<T> from(VM &vm, Value v) {
        static_assert(!host_nested_cstr_v<T>,
                      "Conv<vector<const char*>/vector<char*>> 不支持：借出指针会随 GC 悬垂，请改用 std::string");
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_LIST))
            pyl_error(vm, EXC_TYPE, "expected list");
        List *l = (List *)v_ptr(v);
        RootScope scope(vm);
        std::vector<RootScope::Slot> slots;
        slots.reserve(l->size);
        for (uint32_t i = 0; i < l->size; i++)
            slots.push_back(scope.slot(l->items[i]));
        RootScope pin_scope(vm);
        HostRootState roots(pin_scope);
        std::vector<T> out;
        out.reserve(slots.size());
        for (RootScope::Slot s : slots) {
            out.emplace_back(Conv<T>::from(vm, scope.get(s)));
            HostArgPin<T>::pin(vm, roots, out.back());
        }
        roots.pos = 0;
        for (auto &e : out)
            HostArgPin<T>::refresh(roots, e);
        return out;
    }
};

// map/unordered_map 共用一对辅助（key_type/mapped_type 提取）
template <typename M> inline Value map_conv_to(VM &vm, const M &m) {
    Root<Dict> d(vm, pyl_new_dict(vm)); // 容器跨填装保活
    for (const auto &kv : m) {
        Value kvv = Conv<typename M::key_type>::to(vm, kv.first);
        Root<Value> kpin(vm, kvv); // 键的短根：键转完到 dict_set 之间隔着值的转换（可跑脚本）
        Value vv = Conv<typename M::mapped_type>::to(vm, kv.second);
        Root<Value> vpin(vm, vv); // dict_set 内先跑键的 __hash__（可触发 GC），值此时还不是任何容器的元素
        dict_set(vm, ::pyl::root_arg(vm, d), kpin.get(), vpin.get());
    }
    return v_ptrv(d);
}
template <typename M> inline M map_conv_from(VM &vm, Value v) {
    using K = typename M::key_type;
    using V = typename M::mapped_type;
    static_assert(!host_nested_cstr_v<K> && !host_nested_cstr_v<V>,
                  "Conv<map/unordered_map> 不支持 const char*/char* 元素：借出指针会随 GC 悬垂，请改用 std::string");
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_DICT))
        pyl_error(vm, EXC_TYPE, "expected dict");
    Dict *d = (Dict *)v_ptr(v);
    // 键值先成对拷进局部数组并挂根，再转换（同
    // Conv<vector>::from）：键的转换可重入脚本，其间原字典可能被改写或回收——之后不再读 d 的内部结构
    RootScope scope(vm);
    std::vector<RootScope::Slot> kvs;
    kvs.reserve((size_t)d->elive * 2);
    for (uint32_t i = 0; i < d->esize; i++) {
        Value k = d->entries[i].k;
        if (k == VAL_UNDEF)
            continue; // 空槽/已删死槽
        kvs.push_back(scope.slot(k));
        kvs.push_back(scope.slot(d->entries[i].v));
    }
    RootScope pin_scope(vm);
    HostRootState roots(pin_scope);
    std::vector<std::pair<K, V>> entries;
    entries.reserve(kvs.size() / 2);
    for (size_t i = 0; i + 1 < kvs.size(); i += 2) {
        // 键值顺序转换；任一转换可重入脚本触发 GC，已转出的含 Value 结果须即时挂根
        K k = Conv<K>::from(vm, scope.get(kvs[i]));
        HostArgPin<K>::pin(vm, roots, k);
        V vv = Conv<V>::from(vm, scope.get(kvs[i + 1]));
        HostArgPin<V>::pin(vm, roots, vv);
        entries.emplace_back(std::move(k), std::move(vv));
    }
    roots.pos = 0;
    for (auto &e : entries) {
        HostArgPin<K>::refresh(roots, e.first);
        HostArgPin<V>::refresh(roots, e.second);
    }
    M out;
    for (auto &e : entries)
        out.emplace(std::move(e.first), std::move(e.second));
    return out;
}
template <typename K, typename V> struct Conv<std::map<K, V>> {
    static Value to(VM &vm, const std::map<K, V> &m) { return map_conv_to(vm, m); }
    static std::map<K, V> from(VM &vm, Value v) { return map_conv_from<std::map<K, V>>(vm, v); }
};
template <typename K, typename V> struct Conv<std::unordered_map<K, V>> {
    static Value to(VM &vm, const std::unordered_map<K, V> &m) { return map_conv_to(vm, m); }
    static std::unordered_map<K, V> from(VM &vm, Value v) { return map_conv_from<std::unordered_map<K, V>>(vm, v); }
};

template <typename T> struct Conv<std::optional<T>> {
    static Value to(VM &vm, const std::optional<T> &v) { return v.has_value() ? Conv<T>::to(vm, *v) : VAL_NONE; }
    static std::optional<T> from(VM &vm, Value v) {
        static_assert(!host_nested_cstr_v<T>,
                      "Conv<optional<const char*>> 不支持：借出指针会随 GC 悬垂，请改用 std::string");
        if (v_is_none(v))
            return std::nullopt;
        return Conv<T>::from(vm, v);
    }
};

// pair/tuple 经 pinned List 中转再拷入 Tuple
template <typename A, typename B> struct Conv<std::pair<A, B>> {
    static Value to(VM &vm, const std::pair<A, B> &p) {
        Root<List> l(vm, pyl_new_list(vm)); // 元素转换有分配点/可重入——List 挂根后其 items 即根集
        Value a = Conv<A>::to(vm, p.first);
        {
            NoGCGuard ng(vm);
            list_push(vm, l.raw(ng), a);
        }
        Value b = Conv<B>::to(vm, p.second);
        {
            NoGCGuard ng(vm);
            list_push(vm, l.raw(ng), b);
        }
        return v_ptrv(pyl_new_tuple(vm, l->items, l->size));
    }
    static std::pair<A, B> from(VM &vm, Value v) {
        static_assert(!host_nested_cstr_v<A> && !host_nested_cstr_v<B>,
                      "Conv<pair> 不支持 const char*/char* 元素：借出指针会随 GC 悬垂，请改用 std::string");
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TUPLE))
            pyl_error(vm, EXC_TYPE, "expected tuple");
        Root<Value> pt(vm, v); // 元素转换可重入脚本触发 GC，须保活外层 Tuple
        Tuple *t = (Tuple *)v_ptr(v);
        if (t->len != 2)
            pyl_error(vm, EXC_TYPE, "expected 2-tuple, got %u elements", t->len);
        // 两成员顺序求值：先转好的成员即时挂根；后续成员转换或 GC 后刷新地址
        using DA = std::remove_cv_t<std::remove_reference_t<A>>;
        using DB = std::remove_cv_t<std::remove_reference_t<B>>;
        RootScope pin_scope(vm);
        HostRootState roots(pin_scope);
        DA a = Conv<A>::from(vm, ((Tuple *)v_ptr(pt.get()))->items[0]);
        HostArgPin<DA>::pin(vm, roots, a);
        DB b = Conv<B>::from(vm, ((Tuple *)v_ptr(pt.get()))->items[1]);
        HostArgPin<DB>::pin(vm, roots, b);
        roots.pos = 0;
        HostArgPin<DA>::refresh(roots, a);
        HostArgPin<DB>::refresh(roots, b);
        return {std::move(a), std::move(b)};
    }
};
template <typename... Ts> struct Conv<std::tuple<Ts...>> {
    using Holders = std::tuple<std::unique_ptr<std::remove_cv_t<std::remove_reference_t<Ts>>>...>;
    template <typename T> static void push_one(VM &vm, Root<List> &l, const T &e) {
        Value elem = Conv<T>::to(vm, e); // 先转换（可能 GC），再重取根槽当前 List*（H12）
        NoGCGuard ng(vm);
        list_push(vm, l.raw(ng), elem);
    }
    template <size_t... I> static Value to_impl(VM &vm, const std::tuple<Ts...> &v, std::index_sequence<I...>) {
        Root<List> l(vm, pyl_new_list_n(vm, (uint32_t)sizeof...(Ts))); // 预分配免 NoGCGuard 内扩容
        int dummy[] = {0, (push_one<Ts>(vm, l, std::get<I>(v)), 0)...};
        (void)dummy;
        return v_ptrv(pyl_new_tuple(vm, l->items, l->size));
    }
    static Value to(VM &vm, const std::tuple<Ts...> &v) { return to_impl(vm, v, std::index_sequence_for<Ts...>{}); }
    // 单个成员的转换与持有各自成句：转换产生的临时对象在语句末析构。若多个成员挤在同一条表达式里，
    // 先前成员的临时要等整条表达式结束才析构——后续成员转换失败（异常展开）时即泄漏
    template <size_t I> static int from_one(VM &vm, const Root<Value> &pt, Holders &ptrs, HostRootState &roots) {
        using T = std::tuple_element_t<I, std::tuple<Ts...>>;
        using DT = std::remove_cv_t<std::remove_reference_t<T>>;
        auto p = std::make_unique<DT>(Conv<T>::from(vm, ((Tuple *)v_ptr(pt.get()))->items[I]));
        HostArgPin<DT>::pin(vm, roots, *p);
        std::get<I>(ptrs) = std::move(p);
        return 0;
    }
    template <size_t I> static void refresh_one(HostRootState &roots, Holders &ptrs) {
        using T = std::tuple_element_t<I, std::tuple<Ts...>>;
        using DT = std::remove_cv_t<std::remove_reference_t<T>>;
        if (std::get<I>(ptrs))
            HostArgPin<DT>::refresh(roots, *std::get<I>(ptrs));
    }
    template <size_t... I>
    static std::tuple<Ts...> from_impl(VM &vm, const Root<Value> &pt, std::index_sequence<I...>) {
        // 已转换的成员由 unique_ptr 持有（异常展开自动释放）；含 Value 的成员即时挂根，
        // 全部转换完成后刷新，避免后续成员转换触发 GC 使先前 Value 陈旧（ABI-H1）
        Holders ptrs;
        RootScope pin_scope(vm);
        HostRootState roots(pin_scope);
        int order[] = {0, from_one<I>(vm, pt, ptrs, roots)..., 0}; // 花括号初始化列表保证从左到右
        (void)order;
        roots.pos = 0;
        (refresh_one<I>(roots, ptrs), ...);
        return std::tuple<Ts...>(std::move(*std::get<I>(ptrs))...);
    }
    static std::tuple<Ts...> from(VM &vm, Value v) {
        static_assert(!(host_nested_cstr_v<Ts> || ...),
                      "Conv<tuple> 不支持 const char*/char* 成员：借出指针会随 GC 悬垂，请改用 std::string");
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_TUPLE))
            pyl_error(vm, EXC_TYPE, "expected tuple");
        Root<Value> pt(vm, v); // 元素转换可重入脚本触发 GC，须保活外层 Tuple
        Tuple *t = (Tuple *)v_ptr(v);
        if (t->len != (uint32_t)sizeof...(Ts))
            pyl_error(vm, EXC_TYPE, "expected tuple of %u elements, got %u", (unsigned)sizeof...(Ts), t->len);
        return from_impl(vm, pt, std::index_sequence_for<Ts...>{});
    }
};

// 形参/返回的 const T& 剥壳（def_fn 常态签名如 [](const std::vector<int>&)——引用无独立表示，转发值语义。非 const T&
// 不匹配：from 产物为临时，本就不可绑）
template <typename T> struct Conv<const T &> : Conv<T> {};

// 裸值透传（dict/list/tuple/bytes/对象——常规 STL 容器经上方容器族自动转换；异形结构经 raw+pyl.h 组装，或直接
// call<Value>/def_fn 收发；返回的 Value跨调用点须配 Engine::hold 持久保活）
template <> struct Conv<Value> {
    static Value to(VM &, Value v) { return v; }
    static Value from(VM &, Value v) { return v; }
};

// ---------------- 参数打包 / 调用 ----
// 宿主→脚本实参打包（即转即钉）
template <typename... Args> struct PinnedCallArgs {
    static constexpr size_t N = sizeof...(Args);
    RootScope scope; // 声明在最前：先构造（vals 的转换在它的保护之下）
    RootScope::Slot slots[N ? N : 1]{};
    Value vals[N + 1];
    struct Tag {};
    template <size_t... I> PinnedCallArgs(VM &vm, Tag, std::index_sequence<I...>, const Args &...args) : scope(vm) {
        // 逐个转换并开槽：转换之间可重入脚本/GC，槽里的值随搬迁就地更新。
        // 实参按 const 引用传：后续实参转换抛错时，已构造实参的析构由栈展开执行（审计-11 M13）。
        // Conv 查表按 decay：字符串字面量在这里推导成 char[N]，需还原为 const char*（实参仍按引用绑定）。
        ((slots[I] = scope.slot(Conv<std::decay_t<Args>>::to(vm, args))), ...);
        refresh();
    }
    explicit PinnedCallArgs(VM &vm, const Args &...args)
        : PinnedCallArgs(vm, Tag{}, std::index_sequence_for<Args...>{}, args...) {}
    void refresh() {
        for (size_t i = 0; i < N; i++)
            vals[i] = scope.get(slots[i]);
        vals[N] = VAL_NONE;
    }
    Value *data() {
        refresh();
        return vals;
    } // 调用前重取：转换期间值可能已搬迁
    PinnedCallArgs(const PinnedCallArgs &) = delete;
    PinnedCallArgs &operator=(const PinnedCallArgs &) = delete;
};

// H-10：HostCallArgs 的 const char*/char* 实参拷贝到 std::string 保活。
// Conv<const char*>::from 借用的数据指针依赖原 Str 存活；顺序转换后续实参时
// 用户 __str__/GC 可使先前临时串失效。持有副本后，调用期指针始终指向本对象的缓冲。
struct HostCStrArg {
    std::string s;
    operator const char *() const { return s.c_str(); }
};
struct HostMutCStrArg {
    std::string s;
    operator char *() { return s.data(); }
};
template <typename A, typename Bare = std::decay_t<A>> struct HostArgSlot {
    using type = Bare;
    static type convert(VM &vm, Value v) { return Conv<A>::from(vm, v); }
};
template <typename A> struct HostArgSlot<A, const char *> {
    using type = HostCStrArg;
    static type convert(VM &vm, Value v) {
        const char *p = Conv<A>::from(vm, v);
        HostCStrArg r;
        if (p)
            r.s = p;
        return r;
    }
};
template <typename A> struct HostArgSlot<A, char *> {
    using type = HostMutCStrArg;
    static type convert(VM &vm, Value v) {
        const char *p = Conv<A>::from(vm, v);
        HostMutCStrArg r;
        if (p)
            r.s = p;
        return r;
    }
};

// 单个宿主实参：optional 存衰变后的最终类型（引用不能放 tuple；宿主自定义类型未必
// 可默认构造，用 optional 空态占位），并为其内嵌 GC 引用挂根（ABI-H1）。
template <typename A> struct HostArgEntry {
    using Final = typename HostArgSlot<A>::type;
    std::optional<Final> val;
    void convert(VM &vm, HostRootState &roots, Value v) {
        val.emplace(HostArgSlot<A>::convert(vm, v));
        HostArgPin<Final>::pin(vm, roots, *val);
    }
    void refresh(HostRootState &roots) {
        if (val)
            HostArgPin<Final>::refresh(roots, *val);
    }
};

// 宿主桥实参：逐个转换、逐个装入 optional 并即时挂根。任一后续实参转换失败（类型不符的
// TypeError 或 OOM）经 C++ 异常展开时，tuple 内已构造的 optional 由标准析构确定性回收，
// RootScope 截断本次挂根。
template <typename... Args> struct HostCallArgs {
    using Tup = std::tuple<HostArgEntry<Args>...>;
    VM &vm;
    RootScope scope; // 先于 tup 构造；析构截断挂根
    HostRootState roots;
    Tup tup{};

    explicit HostCallArgs(VM &v) : vm(v), scope(v), roots(scope) {}
    HostCallArgs(const HostCallArgs &) = delete;
    HostCallArgs &operator=(const HostCallArgs &) = delete;

    template <size_t I> void conv(Value v) { std::get<I>(tup).convert(vm, roots, v); }
    // 顺序展开（逗号折叠保证从左到右）。每次转换现读 vm.co->vs.slots：前一个实参的 __index__/
    // __str__ 等用户钩子可触发搬迁 GC（栈槽就地更新），提前拷进局部 av[] 的后续实参即成悬垂。
    template <size_t Off, size_t... I> void conv_all(uint32_t ab, std::index_sequence<I...>) {
        (conv<I>(vm.co->vs.slots[ab + Off + I]), ...);
    }
    // 全部转换完成后刷新一次：转换期间 GC 搬迁过的 Value 实参恢复为最新地址
    template <size_t... I> void refresh_all(std::index_sequence<I...>) {
        roots.pos = 0;
        (std::get<I>(tup).refresh(roots), ...);
    }
    void refresh() { refresh_all(std::index_sequence_for<Args...>{}); }
};

template <typename Ret, typename Fn> inline Value host_conv_ret(VM &vm, Fn &&fn) {
    using DR = std::remove_cv_t<std::remove_reference_t<Ret>>;
    DR res = fn();
    return Conv<Ret>::to(vm, res);
}

template <typename Ret, typename... Args, size_t... I>
static Value invoke_free(VM &vm, uint32_t ab, Ret (*f)(Args...), std::index_sequence<I...>) {
    // 实参逐个现读栈槽并转换（不预拷贝）：转换可重入，搬迁后后续实参原件仍在栈上
    HostCallArgs<Args...> ha(vm);
    ha.template conv_all<0>(ab, std::index_sequence<I...>{});
    ha.refresh();
    return host_conv_ret<Ret>(
        vm, [&]() { return std::apply([&](auto &...o) { return f(std::move(*o.val)...); }, ha.tup); });
}
template <typename... Args, size_t... I>
static Value invoke_free_void(VM &vm, uint32_t ab, void (*f)(Args...), std::index_sequence<I...>) {
    HostCallArgs<Args...> ha(vm);
    ha.template conv_all<0>(ab, std::index_sequence<I...>{});
    ha.refresh();
    std::apply([&](auto &...o) { f(std::move(*o.val)...); }, ha.tup);
    return VAL_NONE;
}

// 宿主桥的实参校验：各 Thunk 原先一律 (void)nargs 之后按sizeof...(Args) 读 stack[ab+I]
static inline void check_host_args(VM &vm, Native *self, int nargs, size_t want, Handle<Dict> kw) {
    const char *nm = self->name ? self->name->data : "native function";
    if (kw && kw->elive)
        pyl_error(vm, EXC_TYPE, "%s() takes no keyword arguments", nm);
    if (nargs < 0 || (size_t)nargs != want)
        pyl_error(vm, EXC_TYPE, "%s() takes exactly %u argument%s (%d given)", nm, (unsigned)want, want == 1 ? "" : "s",
                  nargs);
}

// self 校验：必须是实例，且实例的类是绑定的类或其派生类（调用方按 T* 解释句柄——类不符即指针类型混淆）。
static inline Instance *host_self(VM &vm, Value self, Type *owner, const char *what) {
    if (!(v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE)) {
        pyl_error(vm, EXC_TYPE, "%s expects an instance, got %s", what, pyl_type_name(vm, self));
    }
    Instance *in = (Instance *)v_ptr(self);
    for (uint32_t i = 0; i < in->type->nmro; i++)
        if (in->type->mro[i] == owner)
            return in;
    const char *on = owner && owner->name ? owner->name->data : "?";
    const char *tn = in->type && in->type->name ? in->type->name->data : "?";
    pyl_error(vm, EXC_TYPE, "%s expects an instance of '%s', got an instance of '%s'", what, on, tn);
}

// 拦截 C++ 异常跨越 VM 落点/ABI 边界：catch 块退出后再调 pyl_error，避免异常对象在跨边界展开中析构时序不一致
template <typename F> inline Value host_try_call(VM &vm, F &&fn) {
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    char ebuf[512];
    bool caught = false;
    bool mem_err = false;
    try {
        return fn();
    } catch (const PylThrown &) {
        // VM 已挂起脚本异常（类型信息在 vm.err），不得再包装成 RuntimeError。
        throw;
    } catch (const std::bad_alloc &) {
        std::snprintf(ebuf, sizeof(ebuf), "out of memory");
        caught = true;
        mem_err = true;
    } catch (const std::exception &e) {
        std::snprintf(ebuf, sizeof(ebuf), "%s", e.what());
        caught = true;
    } catch (...) {
        std::snprintf(ebuf, sizeof(ebuf), "unknown C++ exception");
        caught = true;
    }
    if (caught)
        pyl_error(vm, mem_err ? EXC_MEMORY : EXC_RUNTIME, "%s", ebuf);
    return VAL_NONE;
#else
    (void)vm;
    return fn();
#endif
}

// 成员函数：self=ARG0（宿主指针存 Instance::host，脚本不可写），实参 ARG1..N
template <typename T> inline T *self_ptr(VM &vm, uint32_t ab, Type *owner) {
    Instance *in = host_self(vm, vm.co->vs.slots[ab], owner, "native method");
    void *h = inst_host(in);
    if (!h || inst_host_type(in) != owner)
        pyl_error(vm, EXC_TYPE, "missing or mismatched native object handle");
    return (T *)h;
}

template <typename T, typename Ret, typename... Args, size_t... I>
static Value invoke_member(VM &vm, uint32_t ab, Type *owner, Ret (T::*f)(Args...), std::index_sequence<I...>) {
    HostCallArgs<Args...> ha(vm);
    ha.template conv_all<0>(ab + 1, std::index_sequence<I...>{});
    ha.refresh();
    T *self = self_ptr<T>(vm, ab, owner);
    return host_conv_ret<Ret>(
        vm, [&]() { return std::apply([&](auto &...o) { return (self->*f)(std::move(*o.val)...); }, ha.tup); });
}
template <typename T, typename... Args, size_t... I>
static Value invoke_member_void(VM &vm, uint32_t ab, Type *owner, void (T::*f)(Args...), std::index_sequence<I...>) {
    HostCallArgs<Args...> ha(vm);
    ha.template conv_all<0>(ab + 1, std::index_sequence<I...>{});
    ha.refresh();
    T *self = self_ptr<T>(vm, ab, owner);
    std::apply([&](auto &...o) { (self->*f)(std::move(*o.val)...); }, ha.tup);
    return VAL_NONE;
}
template <typename T, typename Ret, typename... Args, size_t... I>
static Value invoke_member_c(VM &vm, uint32_t ab, Type *owner, Ret (T::*f)(Args...) const, std::index_sequence<I...>) {
    HostCallArgs<Args...> ha(vm);
    ha.template conv_all<0>(ab + 1, std::index_sequence<I...>{});
    ha.refresh();
    T *self = self_ptr<T>(vm, ab, owner);
    return host_conv_ret<Ret>(
        vm, [&]() { return std::apply([&](auto &...o) { return (self->*f)(std::move(*o.val)...); }, ha.tup); });
}
template <typename T, typename... Args, size_t... I>
static Value invoke_member_c_void(VM &vm, uint32_t ab, Type *owner, void (T::*f)(Args...) const,
                                  std::index_sequence<I...>) {
    HostCallArgs<Args...> ha(vm);
    ha.template conv_all<0>(ab + 1, std::index_sequence<I...>{});
    ha.refresh();
    T *self = self_ptr<T>(vm, ab, owner);
    std::apply([&](auto &...o) { (self->*f)(std::move(*o.val)...); }, ha.tup);
    return VAL_NONE;
}

template <typename T, typename... Args, size_t... I>
static T *construct_at(VM &vm, uint32_t ab, std::index_sequence<I...>) {
    HostCallArgs<Args...> ha(vm); // __init__(self, *a)：self=ARG0，实参从 ab+1 起
    ha.template conv_all<0>(ab + 1, std::index_sequence<I...>{});
    ha.refresh();
    return std::apply([&](auto &...o) { return new T(std::move(*o.val)...); }, ha.tup);
}

// ---------------- 静态桥 ----
template <typename Sig> struct Thunk;

template <typename Ret, typename... Args> struct Thunk<Ret(Args...)> {
    static Value call(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
        Native *self = (Native *)v_ptr(vm.co->vs.slots[ab - 1]);
        check_host_args(vm, self, nargs, sizeof...(Args), kw);
        return host_try_call(vm, [&]() {
            return invoke_free<Ret, Args...>(vm, ab, (Ret (*)(Args...))self->user, std::index_sequence_for<Args...>{});
        });
    }
};
template <typename... Args> struct Thunk<void(Args...)> {
    static Value call(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
        Native *self = (Native *)v_ptr(vm.co->vs.slots[ab - 1]);
        check_host_args(vm, self, nargs, sizeof...(Args), kw);
        return host_try_call(vm, [&]() {
            return invoke_free_void<Args...>(vm, ab, (void (*)(Args...))self->user, std::index_sequence_for<Args...>{});
        });
    }
};

// 有捕获 lambda/std::function：user 指向堆上盒（Engine 保活）
template <typename Ret, typename... Args> struct Thunk<std::function<Ret(Args...)>> {
    using Fn = std::function<Ret(Args...)>;
    static Value call(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
        Native *self = (Native *)v_ptr(vm.co->vs.slots[ab - 1]);
        check_host_args(vm, self, nargs, sizeof...(Args), kw);
        Fn *f = (Fn *)self->user;
        return host_try_call(vm, [&]() { return call_impl(vm, ab, *f, std::index_sequence_for<Args...>{}); });
    }
    template <size_t... I> static Value call_impl(VM &vm, uint32_t ab, Fn &f, std::index_sequence<I...>) {
        HostCallArgs<Args...> ha(vm);
        ha.template conv_all<0>(ab, std::index_sequence<I...>{});
        ha.refresh();
        return host_conv_ret<Ret>(
            vm, [&]() { return std::apply([&](auto &...o) { return f(std::move(*o.val)...); }, ha.tup); });
    }
};
template <typename... Args> struct Thunk<std::function<void(Args...)>> {
    using Fn = std::function<void(Args...)>;
    static Value call(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
        Native *self = (Native *)v_ptr(vm.co->vs.slots[ab - 1]);
        check_host_args(vm, self, nargs, sizeof...(Args), kw);
        Fn *f = (Fn *)self->user;
        return host_try_call(vm, [&]() { return call_impl(vm, ab, *f, std::index_sequence_for<Args...>{}); });
    }
    template <size_t... I> static Value call_impl(VM &vm, uint32_t ab, Fn &f, std::index_sequence<I...>) {
        HostCallArgs<Args...> ha(vm);
        ha.template conv_all<0>(ab, std::index_sequence<I...>{});
        ha.refresh();
        std::apply([&](auto &...o) { f(std::move(*o.val)...); }, ha.tup);
        return VAL_NONE;
    }
};

// 成员/字段指针载荷：Itanium ABI 下 sizeof(成员指针)=16，经堆盒存储（user 指向盒）。
template <typename M> struct MemberBox {
    M m;
    Type *owner;
    MemberBox(M p, Type *o) : m(p), owner(o) {}
};
template <typename M> inline void *member_box(M m, Type *owner) { return new MemberBox<M>(m, owner); }

// 构造器桥载荷：引擎 + 绑定的类（self 校验用）。malloc 分配、free 释放（见 free_ctor_box / ctor()）
struct CtorBox {
    Engine *eng;
    Type *owner;
};
inline void free_ctor_box(void *p) { free(p); }

// 成员函数桥
template <typename T, typename Ret, typename... Args> struct MemberThunk {
    static Value call(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
        Native *self = (Native *)v_ptr(vm.co->vs.slots[ab - 1]);
        check_host_args(vm, self, nargs, sizeof...(Args) + 1, kw); // 含 self
        auto *mb = (MemberBox<Ret (T::*)(Args...)> *)self->user;
        return host_try_call(vm, [&]() {
            return invoke_member<T, Ret, Args...>(vm, ab, mb->owner, mb->m, std::index_sequence_for<Args...>{});
        });
    }
};
template <typename T, typename... Args> struct MemberThunk<T, void, Args...> {
    static Value call(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
        Native *self = (Native *)v_ptr(vm.co->vs.slots[ab - 1]);
        check_host_args(vm, self, nargs, sizeof...(Args) + 1, kw);
        auto *mb = (MemberBox<void (T::*)(Args...)> *)self->user;
        return host_try_call(vm, [&]() {
            return invoke_member_void<T, Args...>(vm, ab, mb->owner, mb->m, std::index_sequence_for<Args...>{});
        });
    }
};
template <typename T, typename Ret, typename... Args> struct MemberThunkC {
    static Value call(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
        Native *self = (Native *)v_ptr(vm.co->vs.slots[ab - 1]);
        check_host_args(vm, self, nargs, sizeof...(Args) + 1, kw);
        auto *mb = (MemberBox<Ret (T::*)(Args...) const> *)self->user;
        return host_try_call(vm, [&]() {
            return invoke_member_c<T, Ret, Args...>(vm, ab, mb->owner, mb->m, std::index_sequence_for<Args...>{});
        });
    }
};
template <typename T, typename... Args> struct MemberThunkC<T, void, Args...> {
    static Value call(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
        Native *self = (Native *)v_ptr(vm.co->vs.slots[ab - 1]);
        check_host_args(vm, self, nargs, sizeof...(Args) + 1, kw);
        auto *mb = (MemberBox<void (T::*)(Args...) const> *)self->user;
        return host_try_call(vm, [&]() {
            return invoke_member_c_void<T, Args...>(vm, ab, mb->owner, mb->m, std::index_sequence_for<Args...>{});
        });
    }
};

// 字段 getter 桥
template <typename T, typename F> struct FieldThunk {
    static Value call(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {
        Native *self = (Native *)v_ptr(vm.co->vs.slots[ab - 1]);
        check_host_args(vm, self, nargs, 1, kw); // 仅 self
        auto *mb = (MemberBox<F T::*> *)self->user;
        F T::*field = mb->m;
        T *ptr = self_ptr<T>(vm, ab, mb->owner);
        return host_try_call(vm, [&]() { return Conv<F>::to(vm, ptr->*field); });
    }
};

// ---------------- Engine ----
class Engine {
  public:
    Engine() : vm_(vm_create()), env_(nullptr) {
        if (!vm_)
            throw std::bad_alloc();
    }
    ~Engine() {
        // 反序：vm_destroy 会 drain 队列里的 __del__ 终结器，终结器可能回调本 Engine 注册的
        // 绑定方法（Native::user 指向 keep_raw_ 里的 MemberBox/CtorBox）。先释放盒子即 UAF。
        if (vm_) {
            if (env_perm_ != PYL_NONE) {
                abi_handle_release(*vm_, env_perm_);
                env_perm_ = PYL_NONE;
            }
            if (roots_perm_ != PYL_NONE) {
                abi_handle_release(*vm_, roots_perm_);
                roots_perm_ = PYL_NONE;
            }
            vm_destroy(vm_);
            vm_ = nullptr;
        }
        release_raw();
    }
    Engine(const Engine &) = delete;
    Engine &operator=(const Engine &) = delete;

    VM &raw() { return *vm_; }

    struct HostLandGuard {
        VM &vm;
        Coroutine *volatile entry_co;
        Frame *volatile entry_ci;
        uint32_t volatile entry_top;
        uint32_t volatile entry_roots_n;
        uint32_t volatile pause_d0;
        uint32_t volatile addr_root_n0;
        uint32_t volatile mon_cb0;
        explicit HostLandGuard(VM &v) noexcept
            : vm(v), entry_co(v.co), entry_ci(v.co->ci), entry_top(v.co->vs.top), entry_roots_n(v.co->roots_n),
              pause_d0(v.pause_n), addr_root_n0(pyl_addr_root_depth(v)),
              mon_cb0(v.mon ? v.mon->in_cb_mask : 0) {}
        void recover() noexcept {
            if (vm.mon)
                vm.mon->in_cb_mask = mon_cb0;
            pyl_land_recover(vm, entry_co, entry_ci, entry_top, entry_roots_n, pause_d0, addr_root_n0);
        }
        void recover_foreign(Engine &eng, const char *msg) noexcept {
            if (vm.mon)
                vm.mon->in_cb_mask = mon_cb0;
            eng.land_foreign(vm, entry_co, entry_ci, entry_top, entry_roots_n, pause_d0, addr_root_n0, msg);
        }
    };

    template <typename Fn> auto host_guard_call(Fn &&fn) {
        VM &vm = *vm_;
        HostLandGuard lg(vm);
        try {
            if constexpr (std::is_void_v<decltype(fn())>) {
                fn();
                vm.err_pending = 0;
            } else {
                auto r = fn();
                vm.err_pending = 0;
                return r;
            }
        } catch (const PylThrown &) {
            lg.recover();
            Value errv = vm.err;
            Root<Value> perr(RootLocalTag{}, vm, errv);
            vm.err_pending = 0;
            std::string msg = exc_text(vm, perr.get());
            set_error_str(msg);
            throw ScriptError(msg);
        } catch (...) {
            lg.recover();
            vm.err_pending = 0;
            throw;
        }
    }

    Dict *env() {
        if (!env_) {
            return host_guard_call([&]() -> Dict * {
                // 构造期间若 vm_->modules 为 generic 字典，dict_set_str 可重入触发 GC，需挂根保护 d 与 m
                Root<Dict> rd(*vm_, pyl_new_dict_old(*vm_)); // 非移动：Engine 长期缓存裸 Dict*
                dict_set_str(*vm_, ::pyl::root_arg(*vm_, rd), pyl_str_c(*vm_, "__name__"),
                             v_ptrv(pyl_str_c(*vm_, "__main__")));
                Root<Module> rm(*vm_, (Module *)gc_alloc(*vm_, T_MODULE, sizeof(Module)));
                rm->name = pyl_str_c(*vm_, "__main__");
                gc_barrier(*vm_, (GCObject *)v_ptr(rm.value()), v_ptrv(rm->name));
                rm->globals = (Dict *)v_ptr(rd.value());
                gc_barrier(*vm_, (GCObject *)v_ptr(rm.value()), rd.value());
                dict_set_str(*vm_, ::pyl::root_arg(*vm_, vm_->modules), rm->name, rm.value());
                env_perm_ = abi_handle_perm(*vm_, rd.value()); // 持久根：不受脚本删 sys.modules["__main__"] 影响
                env_ = (Dict *)v_ptr(rd.value()); // 全部可抛点之后才缓存：中途 OOM 长跳时缓存不指向未挂根的 dict
                return env_;
            });
        }
        return env_;
    }
    void set_stdout(FILE *f) { vm_->out = f; }
    void set_stderr(FILE *f) { vm_->errout = f; }
    // 关键区禁 GC：gc_disable 后到对应 gc_enable 之间不自动回收（嵌套计数；显式 gc.collect 仍执行）。
    void gc_disable() { pyl_gc_disable(*vm_); }
    void gc_enable() { pyl_gc_enable(*vm_); }
    bool gc_enabled() { return !pyl_gc_is_disabled(*vm_); }
    // 宿主 native 长循环的显式 safepoint 轮询（每 N 次调用一次）。
    void gc_poll() { pyl_gc_poll(*vm_); }
    // GC 配置（软设置：请求值；生效值以运行时安全判定为准）。
    bool set_gc_young(size_t bytes) { return pyl_gc_set_young(*vm_, bytes); }
    size_t get_gc_young() const { return pyl_gc_get_young(*vm_); }
    void set_gc_young_fill(uint32_t pct) { pyl_gc_set_young_fill(*vm_, pct); }
    void set_gc_minor_pct(uint32_t pct) { pyl_gc_set_minor_pct(*vm_, pct); }
    void set_gc_stepmul_pct(uint32_t pct) { pyl_gc_set_stepmul_pct(*vm_, pct); }
    void set_gc_old_limit(size_t bytes) { pyl_gc_set_old_limit(*vm_, bytes); }
    void set_gc_major_policy(uint32_t growth_pct, uint32_t min_minors, size_t min_bytes) {
        pyl_gc_set_major_policy(*vm_, growth_pct, min_minors, min_bytes);
    }
    void get_gc_major_policy(uint32_t *growth_pct, uint32_t *min_minors, size_t *min_bytes) const {
        pyl_gc_get_major_policy(*vm_, growth_pct, min_minors, min_bytes);
    }
    void set_gc_young_auto(bool on) { pyl_gc_set_young_auto(*vm_, on); }
    // 宿主注入库路径：追加 sys.path 尾（字面查重；可多次调用）。
    void add_path(const char *dir) { pyl_add_path(*vm_, dir); }

    // ---------------- 脚本执行 ----
    int run_file(const char *path) {
        if (!path) { // L3：宿主空指针不得传入 fopen/打印
            set_error("run_file: null path");
            return 2;
        }
        uint32_t sz = 0;
        char *buf = pyl_read_file(nullptr, path, &sz);
        if (!buf) {
            fprintf(stderr, "pylua: cannot open %s\n", path);
            return 2;
        }
        struct MallocGuard {
            void *p = nullptr;
            ~MallocGuard() { free(p); }
        } bg{buf};
        char *ap = pyl_abs_path(path);
        MallocGuard ag{ap};
        const char *mfile = ap ? ap : path;
        Dict *env_d = guarded_env();
        if (!env_d)
            return 1;
        // __file__ = 脚本文件绝对路径（run_source 则不定义——与 CLI / CPython 同）
        return pyl_run_source_env(*vm_, buf, sz, path, ::pyl::root_arg<Dict>(*vm_, env_d), mfile);
    }
    int run_source(const char *src) {
        if (!src) { // L3：空指针与 uint32 长度溢出守卫
            set_error("run_source: null source");
            return 2;
        }
        const size_t n = strlen(src);
        if (n > 0xFFFFFFFFull) {
            set_error("run_source: source too large");
            return 2;
        }
        Dict *env_d = guarded_env();
        if (!env_d)
            return 1;
        return pyl_run_source_env(*vm_, src, (uint32_t)n, "<embed>", ::pyl::root_arg<Dict>(*vm_, env_d));
    }

    Value global(const char *name) { return global_of("__main__", name); }
    Value global_of(const char *module, const char *name) {
        if (!vm_ || !module || !name)
            return VAL_NONE; // 防御空指针（M23）
        return host_guard_call([&]() -> Value {
            Dict *d = nullptr;
            if (strcmp(module, "__main__") == 0)
                d = env();
            else {
                if (!vm_->modules)
                    return VAL_NONE;
                Value m;
                // 普通 str 键表走无临时 Str 的字节视图探测（免每次调用驻留查找/分配）；
                // generic 表含任意键 __eq__ 语义，回退原路径。
                bool hit = vm_->modules->generic
                               ? dict_get_str(*vm_, ::pyl::root_arg(*vm_, vm_->modules), pyl_str_c(*vm_, module), &m)
                               : dict_get_str_view(*vm_, ::pyl::root_arg(*vm_, vm_->modules), module,
                                                   (uint32_t)strlen(module), &m);
                if (!hit)
                    return VAL_NONE;
                if (!(v_is_ptr(m) && v_ptr(m)->tt == T_MODULE))
                    return VAL_NONE;
                d = ((Module *)v_ptr(m))->globals;
            }
            if (!d)
                return VAL_NONE;
            Value out;
            bool hit = d->generic ? dict_get_str(*vm_, ::pyl::root_arg(*vm_, d), pyl_str_c(*vm_, name), &out)
                                  : dict_get_str_view(*vm_, ::pyl::root_arg(*vm_, d), name, (uint32_t)strlen(name), &out);
            if (!hit)
                return VAL_NONE;
            return out;
        });
    }

    template <typename Ret, typename... Args> Ret call(const char *fn, const Args &...args) {
        return call_of<Ret>("__main__", fn, args...);
    }
    template <typename Ret, typename... Args> Ret call_of(const char *module, const char *fn, const Args &...args) {
        // 与 try_call 同款受保护窗口：脚本 raise / 返回值转换失败后必须落点并清 pending，
        // 否则同一 Engine 的下一次调用会把旧 vm.err 当“生成器 throw 注入”重放。
        return host_guard_call([&]() -> Ret {
            if (!module || !fn)
                pyl_error(*vm_, EXC_TYPE, "call: null module or function name");
            Value f = global_of(module, fn);
            if (f == VAL_NONE)
                pyl_error(*vm_, EXC_NAME, "function '%s.%s' not found", module, fn);
            Root<Value> fpin(*vm_, f); // 实参封送会分配；可重入脚本不得让 callable 从根区脱落
            PinnedCallArgs<Args...> pa(*vm_, args...);
            Value r = pyl_call(*vm_, fpin.get(), pa.data(), (uint32_t)sizeof...(Args));
            // 转换期间钉住返回值：pyl_call 返回后不再自动保活
            Root<Value> rpin(*vm_, r);
            return Conv<Ret>::from(*vm_, r);
        });
    }

    // 异常对象 → "类型: 消息"。
    std::string exc_text(VM &vm, Value exc) {
        if (v_is_ptr(vm.mem_err) && exc == vm.mem_err)
            return "MemoryError: out of memory";
        std::string tn = pyl_type_name(vm, exc); // 临时缓冲，先拷走
        std::string msg;
        if (guarded_from(vm, exc, &msg, false))
            return tn + ": " + msg;
        last_error_ = tn + ": <exception in str()>";
        return last_error_;
    }

    // 受保护调用：脚本函数抛错时返回 false 并带出异常描述（不 abort、不打印）Ret 需可默认构造；无错误时写入 *out
    template <typename Ret, typename... Args> bool try_call(Ret *out, const char *fn, const Args &...args) {
        return try_call_of<Ret>("__main__", fn, out, args...);
    }
    template <typename Ret, typename... Args>
    bool try_call_of(const char *module, const char *fn, Ret *out, const Args &...args) {
        last_error_.clear();
        if (!out) {
            set_error("try_call: null out pointer");
            return false;
        }
        if (!module || !fn) {
            set_error("call: null module or function name");
            return false;
        }
        // 查找与参数封送同样会分配；整段纳入本层 C++ 异常窗口。
        VM &vm = *vm_;
        HostLandGuard lg(vm);
        bool ok = false;
        try {
            do {
                Value f = global_of(module, fn);
                if (f == VAL_NONE) {
                    char eb[320];
                    std::snprintf(eb, sizeof(eb), "function not found: %s.%s", module, fn);
                    set_error(eb);
                    break;
                }
                Root<Value> fpin(*vm_, f);
                PinnedCallArgs<Args...> pa(*vm_, args...);
                Value r;
                if (pyl_pcall(*vm_, fpin.get(), pa.data(), (uint32_t)sizeof...(Args), &r) != 0) {
                    set_error_from_exc(vm, r);
                    break;
                }
                ok = guarded_from(*vm_, r, out);
            } while (0);
        } catch (const PylThrown &) {
            lg.recover();
            Value errv = vm.err;
            Root<Value> perr(RootLocalTag{}, vm, errv); // 不分配根槽，catch 内不得再抛 OOM（M13）
            vm.err_pending = 0;
            set_error_from_exc(vm, perr.get());
            return false;
        } catch (const std::bad_alloc &) {
            lg.recover_foreign(*this, "MemoryError: out of memory");
            return false;
        } catch (const std::exception &e) {
            char eb[288];
            std::snprintf(eb, sizeof(eb), "C++ exception in try_call: %s", e.what());
            lg.recover_foreign(*this, eb);
            return false;
        } catch (...) {
            lg.recover_foreign(*this, "unknown C++ exception in try_call");
            return false;
        }
        vm.err_pending = 0;
        return ok;
    }
    const std::string &last_error() const { return last_error_; }

    // ---------------- 异步调用 ----
    // 调用脚本 async 函数并阻塞驱动至完成 = asyncio.run(fn(args...))。
    template <typename Ret, typename... Args> Ret call_async(const char *fn, const Args &...args) {
        return call_async_of<Ret>("__main__", fn, args...);
    }
    template <typename Ret, typename... Args> Ret call_async_of(const char *module, const char *fn, const Args &...args) {
        // H-09：与同步 call_of 共用落点/恢复逻辑——脚本异常或返回值转换失败必须收口并清
        // err_pending，否则同一 Engine 的下一次调用会把旧 vm.err 当注入异常重放。
        return host_guard_call([&]() -> Ret {
            VM &vm = *vm_;
            if (!module || !fn)
                pyl_error(vm, EXC_TYPE, "call_async: null module or function name");
            Value runf = asyncio_run_fn();
            if (runf == VAL_NONE)
                pyl_error(vm, EXC_IMPORT, "asyncio module unavailable (call_async)");
            Root<Value> prun(vm, runf);
            Value f = global_of(module, fn);
            if (f == VAL_NONE)
                pyl_error(vm, EXC_NAME, "function '%s.%s' not found", module, fn);
            Root<Value> fpin(vm, f); // 同 call_of：封送/绑定期间保活 callable
            PinnedCallArgs<Args...> pa(vm, args...);
            Value coro = pyl_call(vm, fpin.get(), pa.data(), (uint32_t)sizeof...(Args));
            if (!v_is_ptr(coro) || v_ptr(coro)->tt != T_COROUTINE)
                pyl_error(vm, EXC_TYPE, "'%s.%s' is not an async function", module, fn);
            Value r = pyl_call(vm, prun.get(), &coro, 1); // 传不钉：coro 入口压栈成根
            Root<Value> rpin(vm, r);                      // 转换期间钉住返回值（同 call_of）
            return Conv<Ret>::from(vm, r);
        });
    }
    // 受保护版本：协程异常/非 async 函数/无 asyncio 返回 false（last_error 带回描述）
    template <typename Ret, typename... Args> bool try_call_async(Ret *out, const char *fn, const Args &...args) {
        return try_call_async_of<Ret>("__main__", fn, out, args...);
    }
    template <typename Ret, typename... Args>
    bool try_call_async_of(const char *module, const char *fn, Ret *out, const Args &...args) {
        last_error_.clear();
        if (!out) {
            set_error("try_call_async: null out pointer");
            return false;
        }
        if (!module || !fn) {
            set_error("call_async: null module or function name");
            return false;
        }
        // 同 try_call_of：asyncio_run_fn / global_of / PinnedCallArgs 都在 pyl_pcall 之外分配。
        VM &vm = *vm_;
        HostLandGuard lg(vm);
        bool ok = false;
        try {
            do {
                Value runf = asyncio_run_fn();
                if (runf == VAL_NONE) {
                    if (last_error_.empty())
                        set_error("asyncio module unavailable"); // 保留 import 的真实原因
                    break;
                }
                Root<Value> prun(*vm_, runf);
                Value f = global_of(module, fn);
                if (f == VAL_NONE) {
                    char eb[320];
                    std::snprintf(eb, sizeof(eb), "function not found: %s.%s", module, fn);
                    set_error(eb);
                    break;
                }
                Root<Value> fpin(*vm_, f);
                PinnedCallArgs<Args...> pa(*vm_, args...);
                Value coro;
                if (pyl_pcall(*vm_, fpin.get(), pa.data(), (uint32_t)sizeof...(Args), &coro) != 0) {
                    set_error_from_exc(vm, coro);
                    break;
                }
                if (!v_is_ptr(coro) || v_ptr(coro)->tt != T_COROUTINE) {
                    char eb[288];
                    std::snprintf(eb, sizeof(eb), "%s is not an async function", fn);
                    set_error(eb);
                    break;
                }
                Value run_args[1] = {coro};
                Value r;
                if (pyl_pcall(*vm_, prun.get(), run_args, 1, &r) != 0) { // 传不钉：coro 入口压栈成根
                    set_error_from_exc(vm, r);
                    break;
                }
                ok = guarded_from(*vm_, r, out);
            } while (0);
        } catch (const PylThrown &) {
            lg.recover();
            Value errv = vm.err;
            Root<Value> perr(RootLocalTag{}, vm, errv); // 同 try_call：catch 内零分配根（M13）
            vm.err_pending = 0;
            set_error_from_exc(vm, perr.get());
            return false;
        } catch (const std::bad_alloc &) {
            lg.recover_foreign(*this, "MemoryError: out of memory");
            return false;
        } catch (const std::exception &e) {
            char eb[288];
            std::snprintf(eb, sizeof(eb), "C++ exception in try_call_async: %s", e.what());
            lg.recover_foreign(*this, eb);
            return false;
        } catch (...) {
            lg.recover_foreign(*this, "unknown C++ exception in try_call_async");
            return false;
        }
        vm.err_pending = 0;
        return ok;
    }

    // ---------------- 函数注册 ----
    template <typename Ret, typename... Args> Engine &def(const char *name, Ret (*fn)(Args...)) {
        host_guard_call([&]() {
            if (!name)
                pyl_error(*vm_, EXC_TYPE, "def: null function name");
            reg_builtin(name, Thunk<Ret(Args...)>::call, (void *)fn);
        });
        return *this;
    }
    // lambda / std::function（可捕获；载荷由引擎保活）
    template <typename F> Engine &def_fn(const char *name, F fn) {
        if (!name) {
            host_guard_call([&]() { pyl_error(*vm_, EXC_TYPE, "def_fn: null function name"); });
        }
        using Sig = decltype(&F::operator());
        return def_fn_sig(name, std::function<deduce_t<Sig>>(std::move(fn)));
    }
    template <typename Ret, typename... Args> Engine &def_fn_sig(const char *name, std::function<Ret(Args...)> fn) {
        host_guard_call([&]() {
            if (!name)
                pyl_error(*vm_, EXC_TYPE, "def_fn: null function name");
            using FnT = std::function<Ret(Args...)>;
            auto *box = new FnT(std::move(fn));
            keep_.push_back(std::shared_ptr<void>(box, [](void *p) { delete (FnT *)p; }));
            reg_builtin(name, Thunk<FnT>::call, (void *)box);
        });
        return *this;
    }
    // 裸 NativeFn 通道（逃生舱）
    Engine &def_native(const char *name, NativeFn fn, void *user = nullptr) {
        host_guard_call([&]() {
            if (!name)
                pyl_error(*vm_, EXC_TYPE, "def_native: null function name");
            reg_builtin(name, fn, user);
        });
        return *this;
    }

    // ---------------- 类注册 ----
    template <typename T> class ClassBinder {
      public:
        ClassBinder(Engine &e, const char *name) : eng_(e) {
            e.host_guard_call([&]() {
                if (!name)
                    pyl_error(*e.vm_, EXC_TYPE, "def_class: null class name");
                Value cc;
                if (!dict_get_str(*e.vm_, ::pyl::root_arg(*e.vm_, e.vm_->builtins), pyl_str_c(*e.vm_, "__create_class__"),
                                  &cc))
                    pyl_error(*e.vm_, EXC_RUNTIME, "__create_class__ missing");
                Value args[3] = {v_ptrv(pyl_str_c(*e.vm_, name)), v_ptrv(pyl_new_tuple(*e.vm_, nullptr, 0)),
                                 v_ptrv(pyl_new_dict(*e.vm_))};
                // 实参到 pyl_call 入口复制入栈之间只有分配——不是 GC 点，无需挂根
                Root<Value> rcls(*e.vm_, pyl_call(*e.vm_, cc, args, 3));
                // 不缓存 Type::dict：类型字典是可搬 T_DICT，def_class() 与后续 .def()/.ctor() 之间
                // 若发生 GC，缓存的裸 Dict* 即悬垂。统一经 type()->dict 现取（Type 本身不搬）。
                // 注册进 builtins 并经 hold 持久根表保活；hold_id() 返回该根句柄，
                // 宿主确认不再需要类根时可经 Engine::release(b.hold_id()) 释放。
                dict_set_str(*e.vm_, ::pyl::root_arg(*e.vm_, e.vm_->builtins), pyl_str_c(*e.vm_, name), rcls.get());
                hold_id_ = e.hold(rcls.get());
                cls_ = rcls.get();
            });
        }
        Type *type() const { return (Type *)v_ptr(cls_); }
        int64_t hold_id() const { return hold_id_; }

        template <typename... Args> ClassBinder &ctor() {
            auto thunk = +[](VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) -> Value {
                Native *self = (Native *)v_ptr(vm.co->vs.slots[ab - 1]);
                check_host_args(vm, self, nargs, sizeof...(Args) + 1, kw); // self + 构造实参
                CtorBox *cb = (CtorBox *)self->user;
                // self 先校验再构造：非本类实例直接 TypeError
                Instance *in = host_self(vm, vm.co->vs.slots[ab], cb->owner, "__init__");
                Type *ht0 = inst_host_type(in);
                if (ht0 && ht0 != cb->owner)
                    pyl_error(vm, EXC_TYPE, "cannot re-initialize native object with different host type");
                Root<Value> pin_self(vm, v_ptrv(in));
                return host_try_call(vm, [&]() -> Value {
                    std::unique_ptr<T> up(construct_at<T, Args...>(vm, ab, std::index_sequence_for<Args...>{}));
                    Instance *in2 = (Instance *)v_ptr(pin_self.get());
                    // 首建边屏障（同 pyl_setattr B2）。attrs 与 shape 为独立字段，shape 模式实例须先物化，
                    // 再使用 attrs 字典。
                    if (!in2->attrs) {
                        if (in2->shape) {
                            pyl_inst_materialize(vm, pin_self.get());
                            in2 = (Instance *)v_ptr(pin_self.get());
                        }
                        if (!in2->attrs) {
                            in2->attrs = pyl_new_dict(vm);
                            gc_barrier(vm, (GCObject *)in2, v_ptrv(in2->attrs));
                        }
                    }
                    InstanceExt *ext = inst_ensure_ext(vm, in2);
                    inst_set_host_type(vm, in2, cb->owner); // 含写屏障
                    if (ext->host && ext->host_free) {
                        void *old_h = ext->host;
                        void (*old_f)(void *) = ext->host_free;
                        ext->host = nullptr;
                        ext->host_free = nullptr;
                        old_f(old_h);
                    }
                    ext->host = up.release(); // 宿主指针放扩展块，由 GC 回收时析构
                    ext->host_free = +[](void *p) {
                        try {
                            delete static_cast<T *>(p);
                        } catch (...) {
                        }
                    };
                    return VAL_NONE;
                });
            };
            // CtorBox 由 __init__ Native 的 user_free 释放（随类/VM 生命周期回收），
            // 不再登记到 Engine::keep_raw_ 留到 Engine 析构才释放（M23）
            eng_.host_guard_call([&]() {
                CtorBox *box = (CtorBox *)malloc(sizeof(CtorBox));
                if (!box)
                    pyl_error(*eng_.vm_, EXC_MEMORY, "out of memory");
                box->eng = &eng_;
                box->owner = type();
                try {
                    eng_.reg_on(type()->dict, "__init__", thunk, box, free_ctor_box);
                } catch (...) {
                    free(box);
                    box = nullptr;
                    throw;
                }
            });
            return *this;
        }

        template <typename Ret, typename... Args> ClassBinder &def(const char *mname, Ret (T::*fn)(Args...)) {
            eng_.host_guard_call([&]() {
                if (!mname)
                    pyl_error(*eng_.vm_, EXC_TYPE, "def: null method name");
                eng_.reserve_keep_raw(1);
                void *box = member_box(fn, type());
                eng_.keep_member_box(box); // 先登记属主：reg_on 内部有分配，OOM 长跳时晚登记即永久泄漏
                eng_.reg_on(type()->dict, mname, MemberThunk<T, Ret, Args...>::call, box);
            });
            return *this;
        }
        template <typename Ret, typename... Args> ClassBinder &def(const char *mname, Ret (T::*fn)(Args...) const) {
            eng_.host_guard_call([&]() {
                if (!mname)
                    pyl_error(*eng_.vm_, EXC_TYPE, "def: null method name");
                eng_.reserve_keep_raw(1);
                void *box = member_box(fn, type());
                eng_.keep_member_box(box);
                eng_.reg_on(type()->dict, mname, MemberThunkC<T, Ret, Args...>::call, box);
            });
            return *this;
        }

        template <typename F> ClassBinder &def_readonly(const char *fname, F T::*field) {
            eng_.host_guard_call([&]() {
                if (!fname)
                    pyl_error(*eng_.vm_, EXC_TYPE, "def_readonly: null field name");
                // property 语义：fget native（调用约定：pyl_call(fget, [obj])，thunk 内 self_ptr 读 stack[ab]）
                eng_.reserve_keep_raw(1);
                auto *box = member_box(field, type());
                eng_.keep_member_box(box);
                // 常见非 generic 类字典路径只有分配（驻留/dict_set_str）——不是 GC 点；gc_alloc 已清零，
                // VAL_NONE (!= 0) 槽仍须显式初始化。
                Native *n = (Native *)gc_alloc(*eng_.vm_, T_NATIVE, sizeof(Native));
                n->owner = VAL_NONE; // gc_trav_native 会读取该槽
                n->fn = FieldThunk<T, F>::call;
                n->user = box;
                Root<Native> rn(*eng_.vm_, n);
                rn->name = pyl_str_c(*eng_.vm_, fname);
                gc_barrier(*eng_.vm_, (GCObject *)v_ptr(rn.value()), v_ptrv(rn->name));
                Wrapper *w = (Wrapper *)gc_alloc(*eng_.vm_, T_WRAPPER, sizeof(Wrapper));
                w->kind = W_PROPERTY;
                w->a = rn.value(); // fget
                w->b = VAL_NONE;   // 无 setter
                w->c = VAL_NONE;   // 无 fdel（VAL_NONE != 0，四槽逐一写全）
                w->d = VAL_NONE;   // 无 doc
                gc_barrier(*eng_.vm_, (GCObject *)w, rn.value());
                Root<Wrapper> rw(*eng_.vm_, w);
                dict_set_str(*eng_.vm_, ::pyl::root_arg(*eng_.vm_, type()->dict), pyl_str_c(*eng_.vm_, fname), rw.value());
                eng_.vm_->type_dict_epoch++; // 类字典变更：使旧属性/描述符 IC 失效（M14）
            });
            return *this;
        }

      private:
        Engine &eng_;
        Value cls_;
        int64_t hold_id_ = 0; // e.hold(cls_) 返回的持久根句柄（见 hold_id()）
    };

    template <typename T> ClassBinder<T> def_class(const char *name) { return ClassBinder<T>(*this, name); }

    // ---------------- 持久根表 ----
    // Engine::call 返回的 Value 落 C++ 局部后不在任何根集——下一次 pyl_call/分配触发 GC 即可能被回收。
    Dict *roots() {
        if (!roots_) {
            Dict *d = pyl_new_dict_old(*vm_); // 非移动：Engine 长期缓存裸 Dict*，由 abi_handle_perm 独立扎根
            roots_perm_ = abi_handle_perm(*vm_, v_ptrv(d));
            roots_ = d; // 不挂入 sys.modules，防脚本 clear()/del 导致悬垂或丢失宿主根
        }
        return roots_;
    }
    int64_t hold(Value v) {
        return host_guard_call([&]() -> int64_t {
            // roots 懒建与整数键的 dict_set 都只有分配——入表前无需临时根
            int64_t h = roots_next_++;
            dict_set(*vm_, ::pyl::root_arg(*vm_, roots()), pyl_int(*vm_, h), v);
            return h;
        });
    }
    bool release(int64_t h) {
        return host_guard_call([&]() -> bool { return dict_del(*vm_, ::pyl::root_arg(*vm_, roots()), pyl_int(*vm_, h)); });
    }
    Value held(int64_t h) {
        return host_guard_call([&]() -> Value {
            Value out;
            if (!dict_get(*vm_, ::pyl::root_arg(*vm_, roots()), pyl_int(*vm_, h), &out))
                return VAL_NONE;
            return out;
        });
    }

    // 内部：对象保活
    template <typename T> void own_obj(T *p) {
        objects_.push_back(std::shared_ptr<void>(p, [](void *q) { delete (T *)q; }));
    }
    void reg_on(Dict *d, const char *name, NativeFn fn, void *user, void (*user_free)(void *) = nullptr) {
        if (!name)
            pyl_error(*vm_, EXC_TYPE, "native registration: null name");
        if (!d)
            pyl_error(*vm_, EXC_RUNTIME, "native registration: null target dict");
        // 到入 d 之间只有分配——不是 GC 点，无需挂根；gc_alloc 已清零，VAL_NONE (!= 0) 槽显式初始化
        Native *n = (Native *)gc_alloc(*vm_, T_NATIVE, sizeof(Native));
        n->owner = VAL_NONE; // gc_trav_native 会读取该槽
        n->fn = fn;
        Root<Native> rn(*vm_, n);
        rn->name = pyl_str_c(*vm_, name);
        gc_barrier(*vm_, (GCObject *)v_ptr(rn.value()), v_ptrv(rn->name));
        dict_set_str(*vm_, ::pyl::root_arg(*vm_, d), rn->name, rn.value());
        rn->user = user;
        rn->user_free = user_free; // 仅在入字典成功后挂接 user_free，避免异常路径二次释放 CtorBox
        vm_->type_dict_epoch++; // 类字典变更：使旧描述符/属性缓存失效（M14）
    }
    // 成员盒（平凡析构）登记：Engine 析构统一 operator delete
    void keep_member_box(void *p) { keep_raw_.push_back(p); }
    // 先预留登记槽：bad_alloc 只可能发生在盒子分配之前，避免"盒子已建、push_back 抛"的泄漏
    void reserve_keep_raw(size_t n) { keep_raw_.reserve(keep_raw_.size() + n); }

  private:
    VM *vm_;
    Dict *env_ = nullptr;
    Dict *roots_ = nullptr; // 持久根表（abi_handle_perm 扎根；懒建）
    pyl_value env_perm_ = PYL_NONE;
    pyl_value roots_perm_ = PYL_NONE;
    int64_t roots_next_ = 1; // hold 句发自增
    std::string last_error_;
    std::vector<std::shared_ptr<void>> objects_;
    std::vector<std::shared_ptr<void>> keep_;
    std::vector<void *> keep_raw_;

    // 受保护入口获取 env()：OOM 时按 HostLandGuard 收口并记入 last_error_，避免穿过 run_file/run_source 抛给宿主
    Dict *guarded_env() {
        HostLandGuard lg(*vm_);
        try {
            Dict *d = env();
            vm_->err_pending = 0;
            return d;
        } catch (const PylThrown &) {
            lg.recover();
            vm_->err_pending = 0;
            set_error_from_exc(*vm_, vm_->err);
            return nullptr;
        } catch (const std::bad_alloc &) {
            lg.recover_foreign(*this, "MemoryError: out of memory");
            return nullptr;
        } catch (const std::exception &e) {
            char eb[288];
            std::snprintf(eb, sizeof(eb), "C++ exception in env(): %s", e.what());
            lg.recover_foreign(*this, eb);
            return nullptr;
        } catch (...) {
            lg.recover_foreign(*this, "unknown C++ exception in env()");
            return nullptr;
        }
    }

    // 受保护 API 的错误文本：格式化/拼接本身可能抛（std::bad_alloc），绝不能漏给宿主
    void set_error(const char *msg) {
        try {
            last_error_ = msg;
        } catch (...) {
            last_error_.clear();
        }
    }
    void set_error_str(const std::string &msg) {
        try {
            last_error_ = msg;
        } catch (...) {
            last_error_.clear();
        }
    }
    void set_error_from_exc(VM &vm, Value exc) {
        try {
            last_error_ = exc_text(vm, exc);
        } catch (...) {
            vm.err_pending = 0;
            last_error_.clear();
        }
    }
    // 非 PylThrown（std::bad_alloc 等）穿出受保护帧：落点收口 + 错误文本，调用方返回 false
    void land_foreign(VM &vm, Coroutine *co, Frame *ci, uint32_t top, uint32_t roots_n, uint32_t pause_d0,
                      uint32_t lp0, const char *msg) {
        pyl_land_recover(vm, co, ci, top, roots_n, pause_d0, lp0);
        vm.err_pending = 0;
        set_error(msg);
    }

    // try_* 尾部 Ret 转换保护帧
    template <typename Ret> bool guarded_from(VM &vm, Value r, Ret *out, bool format_err = true) {
        HostLandGuard lg(vm);
        Root<Value> rpin(RootLocalTag{}, vm, r); // 地址锚钉住返回值 / 异常对象（不分配，免 OOM 泄漏 pending）
        try {
            *out = Conv<Ret>::from(vm, r);
        } catch (const PylThrown &) {
            lg.recover();
            rpin.dismiss(); // 落点已把 rpin 槽随水位作废：析构不得再 unpin 陈旧槽
            vm.err_pending = 0;
            if (format_err) {
                if (v_is_ptr(vm.mem_err) && vm.err == vm.mem_err) {
                    set_error("MemoryError: out of memory");
                } else {
                    set_error_from_exc(vm, vm.err);
                }
            }
            pyl_gc_pause_exit_check(vm, lg.pause_d0, "Engine::guarded_from");
            return false;
        } catch (const std::bad_alloc &) {
            lg.recover_foreign(*this, "MemoryError: out of memory");
            rpin.dismiss();
            pyl_gc_pause_exit_check(vm, lg.pause_d0, "Engine::guarded_from");
            return false;
        } catch (...) {
            lg.recover_foreign(*this, "C++ exception while converting result");
            rpin.dismiss();
            pyl_gc_pause_exit_check(vm, lg.pause_d0, "Engine::guarded_from");
            return false;
        }
        vm.err_pending = 0; // 防残留污染后续调用（同 pcall）
        pyl_gc_pause_exit_check(vm, lg.pause_d0, "Engine::guarded_from");
        return true;
    }

    void release_raw() {
        // MemberBox 均为 new 分配、平凡析构
        for (void *p : keep_raw_)
            ::operator delete(p);
        keep_raw_.clear();
    }

    void reg_builtin(const char *name, NativeFn fn, void *user) { reg_on(vm_->builtins, name, fn, user); }

    // 取 asyncio.run
    Value asyncio_run_fn() {
        Value m;
        if (!dict_get_str(*vm_, ::pyl::root_arg(*vm_, vm_->modules), pyl_str_c(*vm_, "asyncio"), &m) ||
            !(v_is_ptr(m) && v_ptr(m)->tt == T_MODULE)) {
            Value imp;
            if (!dict_get_str(*vm_, ::pyl::root_arg(*vm_, vm_->builtins), pyl_str_c(*vm_, "__import__"), &imp))
                return VAL_NONE;
            Value name = v_ptrv(pyl_str_c(*vm_, "asyncio"));
            Root<Value> pname(*vm_, name); // 跨 pyl_pcall 保活实参（同下方 prun）
            Value args[1] = {name};
            Value r;
            if (pyl_pcall(*vm_, imp, args, 1, &r) != 0) {
                set_error_from_exc(*vm_, r); // 记录 import 的真实失败原因（审核-14 E3）
                return VAL_NONE;
            }
            if (!v_is_ptr(r) || v_ptr(r)->tt != T_MODULE) {
                set_error("import asyncio did not return a module");
                return VAL_NONE;
            }
            m = r; // 导入成功即已登记 vm.modules（常驻根）
        }
        Value fn;
        if (!dict_get_str(*vm_, ::pyl::root_arg(*vm_, ((Module *)v_ptr(m))->globals), pyl_str_c(*vm_, "run"), &fn))
            return VAL_NONE;
        return fn;
    }

    template <typename Sig> struct Deduce;
    template <typename R, typename C, typename... A> struct Deduce<R (C::*)(A...) const> {
        using type = R(A...);
    };
    template <typename R, typename C, typename... A> struct Deduce<R (C::*)(A...)> {
        using type = R(A...);
    };
    template <typename Sig> using deduce_t = typename Deduce<Sig>::type;
};

} // namespace pylua

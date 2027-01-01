// pylua_conv.h — C++ 宿主值转换模板与 GC 根固定特征
#pragma once

namespace pylua {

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
        if (!v_as_double(vm, v, &d))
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
    Root<Value> kpin(vm, VAL_NONE), vpin(vm, VAL_NONE); // 循环复用根槽
    for (const auto &kv : m) {
        Value kvv = Conv<typename M::key_type>::to(vm, kv.first);
        kpin.rebind(kvv); // 键的短根：键转完到 dict_set 之间隔着值的转换（可跑脚本）
        Value vv = Conv<typename M::mapped_type>::to(vm, kv.second);
        vpin.rebind(vv); // dict_set 内先跑键的 __hash__（可触发 GC），值此时还不是任何容器的元素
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

} // namespace pylua

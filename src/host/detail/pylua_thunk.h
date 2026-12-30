// pylua_thunk.h — 宿主/脚本调用封送与成员/字段 Thunk 桥
#pragma once

namespace pylua {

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


} // namespace pylua

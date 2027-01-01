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

} // namespace pylua

#include "detail/pylua_conv.h"
#include "detail/pylua_thunk.h"

namespace pylua {

// ---------------- Engine ----
class Engine {
  public:
    Engine();
    ~Engine();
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

    Dict *env();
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
    int run_file(const char *path);
    int run_source(const char *src);

    Value global(const char *name) { return global_of("__main__", name); }
    Value global_of(const char *module, const char *name);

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
    std::string exc_text(VM &vm, Value exc);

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
                if (!dict_get_str_internal(*e.vm_, ::pyl::root_arg(*e.vm_, e.vm_->builtins), pyl_str_c(*e.vm_, "__create_class__"),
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
                dict_set_str_internal(*e.vm_, ::pyl::root_arg(*e.vm_, e.vm_->builtins), pyl_str_c(*e.vm_, name), rcls.get());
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
                dict_set_str_internal(*eng_.vm_, ::pyl::root_arg(*eng_.vm_, type()->dict), pyl_str_c(*eng_.vm_, fname), rw.value());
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
    Dict *roots();
    int64_t hold(Value v);
    bool release(int64_t h);
    Value held(int64_t h);

    // 内部：对象保活
    template <typename T> void own_obj(T *p) {
        objects_.push_back(std::shared_ptr<void>(p, [](void *q) { delete (T *)q; }));
    }
    void reg_on(Dict *d, const char *name, NativeFn fn, void *user, void (*user_free)(void *) = nullptr);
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
    Dict *guarded_env();

    // 受保护 API 的错误文本：格式化/拼接本身可能抛（std::bad_alloc），绝不能漏给宿主
    void set_error(const char *msg);
    void set_error_str(const std::string &msg);
    void set_error_from_exc(VM &vm, Value exc);
    // 非 PylThrown（std::bad_alloc 等）穿出受保护帧：落点收口 + 错误文本，调用方返回 false
    void land_foreign(VM &vm, Coroutine *co, Frame *ci, uint32_t top, uint32_t roots_n, uint32_t pause_d0,
                      uint32_t lp0, const char *msg);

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

    void release_raw();

    void reg_builtin(const char *name, NativeFn fn, void *user) { reg_on(vm_->builtins, name, fn, user); }

    // 取 asyncio.run
    Value asyncio_run_fn();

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

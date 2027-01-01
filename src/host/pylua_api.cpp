// pylua_api.cpp — Engine 非模板方法外置实现
#include "pylua_api.h"

namespace pylua {

Engine::Engine() : vm_(vm_create()), env_(nullptr) {
    if (!vm_)
        throw std::bad_alloc();
}

Engine::~Engine() {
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

Dict *Engine::env() {
    if (!env_) {
        return host_guard_call([&]() -> Dict * {
            // dict_set_str_internal 不重入（generic 的 modules 表也只按 str 键探测）；d 与 m 仍挂根，
            // 中途 OOM 长跳时不得留下指向未挂根对象的缓存
            Root<Dict> rd(*vm_, pyl_new_dict_old(*vm_)); // 非移动：Engine 长期缓存裸 Dict*
            dict_set_str_internal(*vm_, ::pyl::root_arg(*vm_, rd), pyl_str_c(*vm_, "__name__"),
                         v_ptrv(pyl_str_c(*vm_, "__main__")));
            Root<Module> rm(*vm_, (Module *)gc_alloc(*vm_, T_MODULE, sizeof(Module)));
            rm->name = pyl_str_c(*vm_, "__main__");
            gc_barrier(*vm_, (GCObject *)v_ptr(rm.value()), v_ptrv(rm->name));
            rm->globals = (Dict *)v_ptr(rd.value());
            gc_barrier(*vm_, (GCObject *)v_ptr(rm.value()), rd.value());
            dict_set_str_internal(*vm_, ::pyl::root_arg(*vm_, vm_->modules), rm->name, rm.value());
            env_perm_ = abi_handle_perm(*vm_, rd.value()); // 持久根：不受脚本删 sys.modules["__main__"] 影响
            env_ = (Dict *)v_ptr(rd.value()); // 全部可抛点之后才缓存：中途 OOM 长跳时缓存不指向未挂根的 dict
            return env_;
        });
    }
    return env_;
}

int Engine::run_file(const char *path) {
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

int Engine::run_source(const char *src) {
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

Value Engine::global_of(const char *module, const char *name) {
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
                           ? dict_get_str_internal(*vm_, ::pyl::root_arg(*vm_, vm_->modules), pyl_str_c(*vm_, module), &m)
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
        bool hit = d->generic ? dict_get_str_internal(*vm_, ::pyl::root_arg(*vm_, d), pyl_str_c(*vm_, name), &out)
                              : dict_get_str_view(*vm_, ::pyl::root_arg(*vm_, d), name, (uint32_t)strlen(name), &out);
        if (!hit)
            return VAL_NONE;
        return out;
    });
}

std::string Engine::exc_text(VM &vm, Value exc) {
    if (v_is_ptr(vm.mem_err) && exc == vm.mem_err)
        return "MemoryError: out of memory";
    std::string tn = pyl_type_name(vm, exc); // 临时缓冲，先拷走
    std::string msg;
    if (guarded_from(vm, exc, &msg, false))
        return tn + ": " + msg;
    last_error_ = tn + ": <exception in str()>";
    return last_error_;
}

Dict *Engine::roots() {
    if (!roots_) {
        Dict *d = pyl_new_dict_old(*vm_); // 非移动：Engine 长期缓存裸 Dict*，由 abi_handle_perm 独立扎根
        roots_perm_ = abi_handle_perm(*vm_, v_ptrv(d));
        roots_ = d; // 不挂入 sys.modules，防脚本 clear()/del 导致悬垂或丢失宿主根
    }
    return roots_;
}

int64_t Engine::hold(Value v) {
    return host_guard_call([&]() -> int64_t {
        // roots 懒建与整数键的 dict_set 都只有分配——入表前无需临时根
        int64_t h = roots_next_++;
        dict_set(*vm_, ::pyl::root_arg(*vm_, roots()), pyl_int(*vm_, h), v);
        return h;
    });
}

bool Engine::release(int64_t h) {
    return host_guard_call([&]() -> bool { return dict_del(*vm_, ::pyl::root_arg(*vm_, roots()), pyl_int(*vm_, h)); });
}

Value Engine::held(int64_t h) {
    return host_guard_call([&]() -> Value {
        Value out;
        if (!dict_get(*vm_, ::pyl::root_arg(*vm_, roots()), pyl_int(*vm_, h), &out))
            return VAL_NONE;
        return out;
    });
}

void Engine::reg_on(Dict *d, const char *name, NativeFn fn, void *user, void (*user_free)(void *)) {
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
    dict_set_str_internal(*vm_, ::pyl::root_arg(*vm_, d), rn->name, rn.value());
    rn->user = user;
    rn->user_free = user_free; // 仅在入字典成功后挂接 user_free，避免异常路径二次释放 CtorBox
    vm_->type_dict_epoch++; // 类字典变更：使旧描述符/属性缓存失效（M14）
}

Dict *Engine::guarded_env() {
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

void Engine::set_error(const char *msg) {
    try {
        last_error_ = msg;
    } catch (...) {
        last_error_.clear();
    }
}

void Engine::set_error_str(const std::string &msg) {
    try {
        last_error_ = msg;
    } catch (...) {
        last_error_.clear();
    }
}

void Engine::set_error_from_exc(VM &vm, Value exc) {
    try {
        last_error_ = exc_text(vm, exc);
    } catch (...) {
        vm.err_pending = 0;
        last_error_.clear();
    }
}

void Engine::land_foreign(VM &vm, Coroutine *co, Frame *ci, uint32_t top, uint32_t roots_n, uint32_t pause_d0,
                  uint32_t lp0, const char *msg) {
    pyl_land_recover(vm, co, ci, top, roots_n, pause_d0, lp0);
    vm.err_pending = 0;
    set_error(msg);
}

void Engine::release_raw() {
    // MemberBox 均为 new 分配、平凡析构
    for (void *p : keep_raw_)
        ::operator delete(p);
    keep_raw_.clear();
}

Value Engine::asyncio_run_fn() {
    Value m;
    if (!dict_get_str_internal(*vm_, ::pyl::root_arg(*vm_, vm_->modules), pyl_str_c(*vm_, "asyncio"), &m) ||
        !(v_is_ptr(m) && v_ptr(m)->tt == T_MODULE)) {
        Value imp;
        if (!dict_get_str_internal(*vm_, ::pyl::root_arg(*vm_, vm_->builtins), pyl_str_c(*vm_, "__import__"), &imp))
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
    if (!dict_get_str_internal(*vm_, ::pyl::root_arg(*vm_, ((Module *)v_ptr(m))->globals), pyl_str_c(*vm_, "run"), &fn))
        return VAL_NONE;
    return fn;
}

} // namespace pylua

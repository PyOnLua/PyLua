// pylua_ext.hpp — PyOnLua 二进制扩展库（.pil）插件的可选 C++ 薄封装
// ============================================================================
// 纯头文件：只依赖同目录 pylua_ext.h（公共 C ABI），不链接宿主符号、不依赖 pyl.h。
// 提供：IterGuard / TempScope / PermHandle / DictCursor / BufferView / SharedView /
//       RawBufOwner / CxxGuard / MallocPtr / new_object_protected / blocking_call /
//       ext_entry / take_pending，以及便捷值别名。
// 全部实现只走公共 ABI，与宿主侧同名 RAII 工具语义对齐（独立于宿主异常通道，按 C ABI pending 协议收口）。
//
// 编译（与 C 插件同一套 ABI，仅语言不同）：
//   g++ -std=c++20 -fexceptions -fno-rtti -shared -fPIC -Isrc mylib.cpp -o mylib.pil
// 使用说明：docs/插件C++封装.md
// ============================================================================
#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "pylua_ext.h"

namespace pylua {

// ABI 不透明值的 C++ 别名（与 pyl_value 完全同型，可直接互相传递）
using Value = pyl_value;

// ============================================================================
// IterGuard — 迭代协议（迭代器 + 当前元素）
// ============================================================================
// 基于 ABI v5 的 getiter / iternext 槽与 v8 的 temp_mark / temp_release：
//   · 构造即 api->getiter；失败 → ok()==false（err 被吞，不抛）
//   · next() 触发脚本 __next__（可重入 + GC）；迭代器与当前元素是句柄（本帧临时区，本身即根）
//   · 迭代过程出错（*err=1）→ 调 api->raise_value 登记 pending 并返回 PYL_UNDEF（v9 非抛出）
// 临时句柄整帧存活，长循环会累积：next() 每轮与析构均 temp_release 释放此前产物；
// **要把元素返回/跨轮保留，先 api->handle_retain(v)**。
class IterGuard {
  public:
    IterGuard(const pyl_ApiV1 *api, pyl_vm *vm, Value src)
        : api_(api), vm_(vm), it_(PYL_NONE), ok_(false), tmark0_(0), tmark_(0) {
        if (!api || !vm)
            return;
        tmark0_ = api->temp_mark(vm); // 迭代器句柄本身也落在本帧临时区，析构一并回收
        int err = 0;
        it_ = api->getiter(vm, src, &err);
        if (err)
            return;
        tmark_ = api->temp_mark(vm); // it_ 位于水位之下：逐轮释放产物不影响迭代器
        ok_ = true;
    }
    ~IterGuard() {
        if (api_ && vm_)
            api_->temp_release(vm_, tmark0_);
    } // 含 getiter 失败时产生的临时句柄

    IterGuard(const IterGuard &) = delete;
    IterGuard &operator=(const IterGuard &) = delete;

    bool ok() const { return ok_; } // false = src 不可迭代
    Value iterator() const { return it_; }

    // true = 产出（*out 有效）；false = 耗尽；出错重新抛出
    bool next(Value *out) {
        if (!ok_ || !out)
            return false; // 空 out 不得解引用（M15）
        // 长循环里逐轮产生的临时句柄会存活到帧返回（累积成根）——每轮先截回水位释放上一轮
        // 产物（审计-11 L7）。契约：上一次 next() 的 *out 在下一次 next() 后失效；本守卫之后
        // 调用方自行取得的临时句柄也会一并释放，需要跨轮保留时先 handle_retain。
        api_->temp_release(vm_, tmark_);
        int err = 0;
        *out = PYL_NONE;
        int r = api_->iternext(vm_, it_, out, &err);
        if (r < 0) {
            // iternext 出错：正常错误带异常对象；OOM/内部错误可能只置 pending 而 *out=PYL_NONE/UNDEF。
            // 已有 pending 时不得再 raise_value 覆盖 OOM 异常（M15/M23）。
            if (!api_->pending(vm_)) {
                if (*out != PYL_NONE && *out != PYL_UNDEF)
                    api_->raise_value(vm_, *out);
                else
                    api_->raise(vm_, "iterator error");
            }
            return false;
        }
        return r != 0;
    }

  private:
    const pyl_ApiV1 *api_;
    pyl_vm *vm_;
    Value it_;
    bool ok_;
    uint32_t tmark0_, tmark_;
};

// ============================================================================
// RawBufOwner — malloc 缓冲属主（scope 末尾 free）
// ============================================================================
// 与宿主 RawBufOwner 同型：只有 p 一个字段，析构 free(p)。
// 把缓冲交给宿主/插件其它模块时先 release()，正常出口后再置空会二次释放
// （字段约定：置空即不释放）。
struct RawBufOwner {
    char *p = nullptr;

    RawBufOwner() = default;
    explicit RawBufOwner(char *buf) : p(buf) {}
    ~RawBufOwner() { std::free(p); }

    RawBufOwner(const RawBufOwner &) = delete;
    RawBufOwner &operator=(const RawBufOwner &) = delete;

    // 交出所有权（不释放），返回原指针
    char *release() {
        char *r = p;
        p = nullptr;
        return r;
    }
    // 换持：释放旧缓冲后接管新缓冲（同指针 = 自重置：不重复 free，审计-11 L7）
    void reset(char *buf) {
        if (buf == p)
            return;
        std::free(p);
        p = buf;
    }
};

// ============================================================================
// CxxGuard — placement-new 对象的析构守卫
// ============================================================================
// 用途：对象放在自有存储（栈上 unsigned char 数组 / 静态区 / malloc 块）里，
// 用 placement new 构造，由本守卫在作用域退出时调用 ~T()。
//
//   alignas(T) unsigned char store[sizeof(T)];
//   T* obj = new (store) T(args);
//   pylua::CxxGuard<T> guard(obj);   // 出作用域 obj->~T()
//
// 注意：已 placement-new 过的存储不得在守卫存活期间再次构造（否则生命周期重叠）。
template <class T> class CxxGuard {
  public:
    explicit CxxGuard(T *obj) : obj_(obj) {}
    ~CxxGuard() {
        if (obj_)
            obj_->~T();
    }

    CxxGuard(const CxxGuard &) = delete;
    CxxGuard &operator=(const CxxGuard &) = delete;

    T *get() const { return obj_; }
    T *operator->() const { return obj_; }
    T &operator*() const { return *obj_; }
    // 取消守卫（交出析构责任，返回原指针）
    T *release() {
        T *r = obj_;
        obj_ = nullptr;
        return r;
    }

  private:
    T *obj_;
};

// ============================================================================
// MallocPtr — malloc 家族内存的唯一属主（《编码规范》§1：所有权不得用裸指针表达）
// ============================================================================
// 插件的缓冲/字符串沿用 C 库分配器（malloc/calloc/realloc/strdup，calloc 清零与 realloc 原地
// 扩容语义不变），只把“谁负责 free”从手工配对换成属主析构。数组用 MallocPtr<T[]>（带 operator[]）。
//
//   MallocPtr<char> copy((char*)malloc(len));
//   if (!copy) api->raise(vm, "out of memory");
//   ...所有出口（含提前 return）自动 free，不再逐条路径手写
//
// 与 RawBufOwner 的分工：RawBufOwner 是与宿主同形的“字段式”属主（p 可直接读写、置空即不释放）；
// MallocPtr 是 unique_ptr 语义（get/reset/release），元素类型不限 char，可作结构体成员。
struct FreeDeleter {
    void operator()(void *p) const noexcept { std::free(p); }
};
template <class T> using MallocPtr = std::unique_ptr<T, FreeDeleter>;

// realloc 属主缓冲：成功即换持并返回 true；失败保留旧缓冲、返回 false（realloc 语义）。
// 元素指针类型取 owner.get() 的类型，T 与 T[] 两种属主都适用。
template <class T> bool realloc_owned(MallocPtr<T> &owner, size_t n) {
    if (n == 0) {
        owner.reset();
        return true;
    }
    void *p = std::realloc(owner.get(), n);
    if (!p)
        return false;
    (void)owner.release();
    owner.reset(static_cast<decltype(owner.get())>(p));
    return true;
}

// ============================================================================
// new_object_protected — 受保护建插件对象并移交 self 的所有权
// ============================================================================
// 建盒走 gc_alloc / 类型懒建，OOM 会抛异常：整段在 pcall_native 落点内执行，不穿透插件的
// C 帧（libffi/expat/OpenSSL/DB 回调栈）。宿主契约：失败时对象从未交付给插件，self 的所有权
// 仍在插件侧——由 owner 继续持有、随作用域退出析构，不再需要 on_fail 清理回调。
//
//   MallocPtr<MyObj> o((MyObj*)calloc(1, sizeof(MyObj)));
//   if (!o) ...;
//   pyl_value box;
//   if (pylua::new_object_protected(api, vm, &HOOKS, o, &box)) return PYL_UNDEF; // o 析构回收
//   return box;                                                                  // 所有权已移交宿主
//
// 返回 0 = 成功（*box 为对象句柄，owner.release()，GC 回收对象时宿主调 hooks->free）；
//     非 0 = 失败（pending 已登记；owner 仍持有 self，随作用域退出析构）。
// 失败的两种形态都落到非 0 返回：fn 内抛出的 C++ 异常；宿主 x_new_object 自己的落点把 OOM 转成
// pending 后返回 PYL_UNDEF（不抛）——pyl_pcall_native 落点见到 fn 返回时的 pending 同样报失败。
// 末尾再核对一次盒值：盒没建出来就不得 release 属主（否则 self 再无人释放）。
// Owner 为任一“get() / release()”唯一属主（std::unique_ptr、MallocPtr）。多个插件对象共享同一份
// 原生状态时（如连接与游标），由外层唯一属主持 shared_ptr（见 share_nothrow），移交的仍是外层。
namespace detail {
struct NewObjReq {
    const pyl_ApiV1 *api;
    const pyl_obj_hooks *hooks;
    void *self;
    pyl_value box;
};
inline int new_obj_cb(pyl_vm *vm, void *ud) {
    NewObjReq *r = static_cast<NewObjReq *>(ud);
    r->box = r->api->new_object(vm, r->hooks, r->self);
    return 0;
}
} // namespace detail

template <class Owner>
int new_object_protected(const pyl_ApiV1 *api, pyl_vm *vm, const pyl_obj_hooks *hooks, Owner &owner,
                         pyl_value *box) {
    if (!api || !vm || !hooks || !box)
        return 1;
    detail::NewObjReq r{api, hooks, owner.get(), PYL_NONE};
    pyl_value e = PYL_NONE;
    if (api->pcall_native(vm, detail::new_obj_cb, &r, &e)) {
        if (!api->pending(vm)) {
            if (e != PYL_NONE && e != PYL_UNDEF)
                api->raise_value(vm, e);
            else
                api->raise(vm, "new_object_protected: failed");
        }
        return 1;
    }
    if (r.box == PYL_UNDEF || r.box == PYL_NONE) { // 防御：盒未建出即失败，属主不得 release
        if (!api->pending(vm))
            api->raise(vm, "new_object_protected: new_object failed");
        return 1;
    }
    (void)owner.release(); // 所有权移交宿主
    *box = r.box;
    return 0;
}

// 非抛出地取得 shared_ptr（多个插件对象共享同一原生状态，如连接与游标）：obj 已由
// new(std::nothrow) 建出并移交本函数；控制块 OOM 时释放 obj 并返回空属主。供“pending +
// 返回哨兵”错误协议、不捕获 bad_alloc 的插件使用。
template <class T> std::shared_ptr<T> share_nothrow(T *obj) noexcept {
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    try {
        return std::shared_ptr<T>(obj);
    } catch (...) {
        // std::shared_ptr<T>(obj) 已在抛出 bad_alloc 前释放 obj，此处不可重复 delete。
        return std::shared_ptr<T>();
    }
#else
    return std::shared_ptr<T>(obj);
#endif
}

// ============================================================================
// TempScope — 帧内临时句柄水位守卫（RAII temp_mark / temp_release）
// ============================================================================
// 长循环或批量构造中间临时对象时，作用域退出自动截回水位；也可在循环体内调 reset() 逐轮释放。
// 调用 dismiss() 可取消析构释放（例如需要把本作用域产生的临时句柄直接作为返回值返回）。
class TempScope {
  public:
    TempScope(const pyl_ApiV1 *api, pyl_vm *vm)
        : api_(api), vm_(vm), mark_(api && vm ? api->temp_mark(vm) : 0), armed_(api && vm) {}
    ~TempScope() {
        if (armed_ && api_ && vm_)
            api_->temp_release(vm_, mark_);
    }

    TempScope(const TempScope &) = delete;
    TempScope &operator=(const TempScope &) = delete;

    void reset() {
        if (armed_ && api_ && vm_)
            api_->temp_release(vm_, mark_);
    }
    void dismiss() { armed_ = false; }

  private:
    const pyl_ApiV1 *api_;
    pyl_vm *vm_;
    uint32_t mark_;
    bool armed_;
};

// ============================================================================
// PermHandle — 持久句柄唯一/共享所有权守卫（RAII handle_retain / handle_release）
// ============================================================================
// 仅移动语义；析构自动配对 handle_release。适用于跨调用/异步回调/C++ 容器长期保活脚本值。
class PermHandle {
  public:
    PermHandle() noexcept = default;
    ~PermHandle() { reset(); }

    PermHandle(const PermHandle &) = delete;
    PermHandle &operator=(const PermHandle &) = delete;

    PermHandle(PermHandle &&o) noexcept : api_(o.api_), vm_(o.vm_), val_(o.val_) {
        o.api_ = nullptr;
        o.vm_ = nullptr;
        o.val_ = PYL_UNDEF;
    }
    PermHandle &operator=(PermHandle &&o) noexcept {
        if (this != &o) {
            reset();
            api_ = o.api_;
            vm_ = o.vm_;
            val_ = o.val_;
            o.api_ = nullptr;
            o.vm_ = nullptr;
            o.val_ = PYL_UNDEF;
        }
        return *this;
    }

    // 取得一份持久所有权（立即数原样持有，不入句柄表）
    static PermHandle retain(const pyl_ApiV1 *api, pyl_vm *vm, Value v) {
        PermHandle h;
        if (!api || !vm)
            return h;
        Value r = api->handle_retain(vm, v);
        if (r != PYL_UNDEF) {
            h.api_ = api;
            h.vm_ = vm;
            h.val_ = r;
        }
        return h;
    }
    // 接管调用方已 retain 过的持久句柄（不再额外增加 refs）
    static PermHandle adopt(const pyl_ApiV1 *api, pyl_vm *vm, Value perm_v) noexcept {
        PermHandle h;
        if (api && vm && perm_v != PYL_UNDEF) {
            h.api_ = api;
            h.vm_ = vm;
            h.val_ = perm_v;
        }
        return h;
    }

    PermHandle clone() const { return valid() ? retain(api_, vm_, val_) : PermHandle(); }

    bool valid() const noexcept { return val_ != PYL_UNDEF; }
    explicit operator bool() const noexcept { return valid(); }
    Value get() const noexcept { return val_; }

    Value release() noexcept {
        Value r = val_;
        api_ = nullptr;
        vm_ = nullptr;
        val_ = PYL_UNDEF;
        return r;
    }
    void reset() noexcept {
        if (api_ && vm_ && val_ != PYL_UNDEF)
            api_->handle_release(vm_, val_);
        api_ = nullptr;
        vm_ = nullptr;
        val_ = PYL_UNDEF;
    }

  private:
    const pyl_ApiV1 *api_ = nullptr;
    pyl_vm *vm_ = nullptr;
    Value val_ = PYL_UNDEF;
};

// ============================================================================
// DictCursor — 零分配字典步进遍历器（ABI v13 dict_next + temp_mark/temp_release）
// ============================================================================
// 每轮 next() 自动截回进入本游标时的临时水位，避免大字典遍历累积临时句柄。
class DictCursor {
  public:
    DictCursor(const pyl_ApiV1 *api, pyl_vm *vm, Value dict)
        : api_(api), vm_(vm), dict_(dict), cursor_(0), tmark_(api && vm ? api->temp_mark(vm) : 0), err_(false) {}
    ~DictCursor() {
        if (api_ && vm_)
            api_->temp_release(vm_, tmark_);
    }

    DictCursor(const DictCursor &) = delete;
    DictCursor &operator=(const DictCursor &) = delete;

    bool next(Value *key, Value *val) {
        if (!api_ || !vm_ || err_)
            return false;
        api_->temp_release(vm_, tmark_);
        int r = api_->dict_next(vm_, dict_, &cursor_, key, val);
        if (r < 0) {
            err_ = true;
            return false;
        }
        return r > 0;
    }
    bool error() const noexcept { return err_; }

  private:
    const pyl_ApiV1 *api_;
    pyl_vm *vm_;
    Value dict_;
    size_t cursor_;
    uint32_t tmark_;
    bool err_;
};

// ============================================================================
// BufferView — 零拷贝缓冲区只读/可写视图（ABI v13 buffer_info）
// ============================================================================
class BufferView {
  public:
    BufferView(const pyl_ApiV1 *api, pyl_vm *vm, Value obj) : ok_(false), err_(0) {
        std::memset(&info_, 0, sizeof(info_));
        if (api && vm)
            ok_ = api->buffer_info(vm, obj, &info_, &err_) != 0;
    }

    bool ok() const noexcept { return ok_; }
    bool error() const noexcept { return err_ != 0; }
    const pyl_buffer_info &info() const noexcept { return info_; }
    void *data() const noexcept { return info_.data; }
    const uint8_t *bytes() const noexcept { return static_cast<const uint8_t *>(info_.data); }
    uint8_t *mutable_bytes() const noexcept {
        return (ok_ && !info_.readonly) ? static_cast<uint8_t *>(info_.data) : nullptr;
    }
    size_t len() const noexcept { return info_.len; }
    size_t itemsize() const noexcept { return info_.itemsize; }
    bool readonly() const noexcept { return info_.readonly != 0; }
    bool writable() const noexcept { return ok_ && info_.readonly == 0; }
    int kind() const noexcept { return info_.kind; }

  private:
    pyl_buffer_info info_{};
    bool ok_;
    int err_;
};

// ============================================================================
// SharedView — thread_shared 零拷贝共享区视图（ABI v13 shared_data）
// ============================================================================
class SharedView {
  public:
    SharedView(const pyl_ApiV1 *api, pyl_vm *vm, Value obj) : ok_(false) {
        if (api && vm)
            ok_ = api->shared_data(vm, obj, &data_, &len_, &writable_) != 0;
    }

    bool ok() const noexcept { return ok_; }
    void *data() const noexcept { return data_; }
    const uint8_t *bytes() const noexcept { return static_cast<const uint8_t *>(data_); }
    uint8_t *mutable_bytes() const noexcept {
        return (ok_ && writable_) ? static_cast<uint8_t *>(data_) : nullptr;
    }
    size_t len() const noexcept { return len_; }
    bool writable() const noexcept { return ok_ && writable_ != 0; }

  private:
    void *data_ = nullptr;
    size_t len_ = 0;
    int writable_ = 0;
    bool ok_;
};

// ============================================================================
// blocking_call — 卸载纯 C++ 阻塞工作到 VM FiberWorkerPool（ABI v13）
// ============================================================================
// fn 在后台 Worker 线程运行，严禁触碰 vm 或 api。
template <class Fn>
inline int blocking_call(const pyl_ApiV1 *api, pyl_vm *vm, Fn &&fn, int *err = nullptr) {
    if (!api || !vm) {
        if (err)
            *err = 1;
        return -1;
    }
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    using F = std::remove_reference_t<Fn>;
    struct State {
        F *fn;
        std::exception_ptr eptr;
    } state{&fn, nullptr};
    auto trampoline = +[](void *ud) -> int {
        auto *st = static_cast<State *>(ud);
        try {
            return (*st->fn)();
        } catch (...) {
            st->eptr = std::current_exception();
            return -1;
        }
    };
    int local_err = 0;
    int rc = api->blocking_call(vm, trampoline, &state, &local_err);
    if (state.eptr)
        std::rethrow_exception(state.eptr);
    if (err)
        *err = local_err;
    return rc;
#else
    using F = std::remove_reference_t<Fn>;
    auto trampoline = +[](void *ud) -> int { return (*static_cast<F *>(ud))(); };
    int local_err = 0;
    int rc = api->blocking_call(vm, trampoline, &fn, &local_err);
    if (err)
        *err = local_err;
    return rc;
#endif
}

// ============================================================================
// fiber_event_wait — 插件侧 Fiber 协作等待 fd 就绪（ABI v13 同版本表尾追加）
// ============================================================================
// 返回 >0 就绪位（1 读 / 2 写）、0 超时、-1 失败（*err=PYL_FIBER_WAIT_ERR_*）。
inline int fiber_event_wait(const pyl_ApiV1 *api, pyl_vm *vm, intptr_t fd, uint32_t mask, double timeout_s = -1.0,
                            int *err = nullptr) {
    if (!api || !vm) {
        if (err)
            *err = PYL_FIBER_WAIT_ERR_FAILED;
        return -1;
    }
    return api->fiber_event_wait(vm, fd, mask, timeout_s, err);
}

// ============================================================================
// take_pending — 原子取出并清除当前 pending 异常（ABI v13）
// ============================================================================
inline Value take_pending(const pyl_ApiV1 *api, pyl_vm *vm) {
    if (!api || !vm || !api->pending(vm))
        return PYL_NONE;
    Value e = api->get_pending(vm);
    api->clear_pending(vm);
    return e;
}

// ============================================================================
// ext_entry — extern "C" 插件入口标准异常兜底（禁止 C++ 异常穿透 C ABI 边界）
// ============================================================================
template <class Fn> inline Value ext_entry(const pyl_ApiV1 *api, pyl_vm *vm, Fn &&fn) {
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
    try {
        return fn();
    } catch (const std::bad_alloc &) {
        if (api && vm && !api->pending(vm))
            api->raise_exception(vm, "builtins", "MemoryError", "out of memory");
        return PYL_UNDEF;
    } catch (const std::exception &e) {
        if (api && vm && !api->pending(vm))
            api->raise(vm, "%s", e.what());
        return PYL_UNDEF;
    } catch (...) {
        if (api && vm && !api->pending(vm))
            api->raise(vm, "unknown C++ exception");
        return PYL_UNDEF;
    }
#else
    (void)api;
    (void)vm;
    return fn();
#endif
}

} // namespace pylua

// ============================================================================
// 长期纪律（与 docs/插件开发.md 一致）
// ============================================================================
// 1) v9 起 api->raise / raise_value / raise_exception 只登记待抛异常并返回（非抛出），
//    C 帧正常返回、守卫析构照常执行；调用点必须紧跟 return，助手失败后用
//    api->pending(vm) 早退。需要把一段原生代码的 OOM/脚本异常限制在落点内时仍可用
//    api->pcall_native。
// 2) 插件统一按 `-std=c++20 -fexceptions -fno-rtti` 编译；所有 `extern "C"` 导出入口必须用
//    `try { ... } catch (...)` 兜底，严禁 C++ 异常穿透 C ABI 边界或进入无 EH 表的第三方 C 回调。

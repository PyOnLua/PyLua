// pylua_ext.hpp — PyOnLua 二进制扩展库（.pil）插件的可选 C++ 薄封装
// ============================================================================
// 纯头文件：只依赖同目录 pylua_ext.h（公共 C ABI），不链接宿主符号、不依赖 pyl.h。
// 提供：IterGuard / RawBufOwner / CxxGuard，以及便捷值别名。
// 全部实现只走公共 ABI（api->temp_mark/temp_release/getiter/iternext/raise_value），
// 与宿主版本（src/pyl.h 内部同名工具）语义对齐，但**不接入宿主的清理链**——见文末纪律。
//
// 编译（与 C 插件同一套 ABI，仅语言不同）：
//   g++ -shared -fPIC -fno-exceptions -fno-rtti -Isrc mylib.cpp -o mylib.pil
// 使用说明：docs/插件C++封装.md
// ============================================================================
#pragma once

#include <cstdlib>
#include <cstring>
#include <new>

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
        tmark0_ = api->temp_mark(vm); // 迭代器句柄本身也落在本帧临时区，析构一并回收
        int err = 0;
        it_ = api->getiter(vm, src, &err);
        if (err)
            return;
        tmark_ = api->temp_mark(vm); // it_ 位于水位之下：逐轮释放产物不影响迭代器
        ok_ = true;
    }
    ~IterGuard() { api_->temp_release(vm_, tmark0_); } // 含 getiter 失败时产生的临时句柄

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
            if (!api_->pending(vm_) && *out != PYL_NONE && *out != PYL_UNDEF)
                api_->raise_value(vm_, *out);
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

} // namespace pylua

// ============================================================================
// 长期纪律（与 docs/插件C++封装.md 一致）
// ============================================================================
// 1) v9 起 api->raise / raise_value / raise_exception 只登记待抛异常并返回（非抛出），
//    C 帧正常返回、守卫析构照常执行；调用点必须紧跟 return，助手失败后用
//    api->pending(vm) 早退。需要把一段原生代码的 OOM/脚本异常限制在落点内时仍可用
//    api->pcall_native。
// 2) 这些薄封装只是宿主工具的等价物，不注册宿主清理链；不要在 pcall_native 落点之外
//    依赖它们替代 C 资源管理。
// 3) 插件编译建议 -fno-exceptions -fno-rtti，与宿主边界纪律一致；标准库容器在
//    -fno-exceptions 下的 OOM 行为是 abort，不是 MemoryError。

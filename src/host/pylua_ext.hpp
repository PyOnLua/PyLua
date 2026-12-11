// pylua_ext.hpp — PyOnLua 二进制扩展库（.pil）插件的可选 C++ 薄封装
// ============================================================================
// 纯头文件：只依赖同目录 pylua_ext.h（公共 C ABI），不链接宿主符号、不依赖 pyl.h。
// 提供：PinGuard / RootScope / IterGuard / RawBufOwner / CxxGuard，以及便捷值别名。
// 全部实现只走公共 ABI（api->roots_mark/roots_push/roots_release/getiter/iternext/raise_value），
// 与宿主版本（src/pyl.h 内部同名工具）语义对齐，但**不接入宿主的 longjmp 清理链**——见文末纪律。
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
// PinGuard — 单值临时根：跨"可能跑脚本"的 API 调用持有 pyl_value
// ============================================================================
// v7：构造 = roots_mark + roots_push；析构 = roots_release(mark)。
// 使用域：插件在取得某值之后、还要继续使用它、中间又调用了可能执行用户代码
// 的 API（pcall / getattr / getitem / dict_set 实例键 / iternext / truth …）时。
// 根作用域是 LIFO：rebind 会放掉 mark 之后的全部根，只应在本守卫是最新根时使用。
class PinGuard {
 public:
  PinGuard(const pyl_ApiV1* api, pyl_vm* vm, Value v)
      : api_(api), vm_(vm), mark_(api->roots_mark(vm)), active_(true) {
    api->roots_push(vm, v);
  }
  ~PinGuard() { release(); }

  PinGuard(const PinGuard&) = delete;
  PinGuard& operator=(const PinGuard&) = delete;

  // 换值不换语义：release 到 mark 再 push（LIFO——调用方保证本守卫是最新根）。
  void rebind(Value v) {
    if (!active_) return;
    api_->roots_release(vm_, mark_);
    api_->roots_push(vm_, v);
  }
  void release() {
    if (!active_) return;
    api_->roots_release(vm_, mark_);
    active_ = false;
  }

 private:
  const pyl_ApiV1* api_;
  pyl_vm* vm_;
  uint32_t mark_;
  bool active_;
};

// ============================================================================
// RootScope — 一组"不再变"的根：scope 末尾批量放掉（keep 语义）
// ============================================================================
// v7：构造记 roots_mark，作用域结束 roots_release(mark)——一次截断即批量释放。
// 适合"建若干临时对象 → 反复调用可能重入的 API → 一起放掉"的批量形态。
class RootScope {
 public:
  RootScope(const pyl_ApiV1* api, pyl_vm* vm)
      : api_(api), vm_(vm), mark_(api->roots_mark(vm)), active_(true) {}
  ~RootScope() { release_all(); }

  RootScope(const RootScope&) = delete;
  RootScope& operator=(const RootScope&) = delete;

  // 压入并原样返回。roots_push 失败走宿主 longjmp（落点回退水位），不会半钉。
  Value keep(Value v) {
    if (active_) api_->roots_push(vm_, v);
    return v;
  }
  // 提前放掉全部根（幂等；析构时也会调用）
  void release_all() {
    if (!active_) return;
    api_->roots_release(vm_, mark_);
    active_ = false;
  }
  void release() { release_all(); }

 private:
  const pyl_ApiV1* api_;
  pyl_vm* vm_;
  uint32_t mark_;
  bool active_;
};

// ============================================================================
// RootFrame — 批量临时根（与 RootScope 等价，保留 v7 名称）
// ============================================================================
using RootFrame = RootScope;

// ============================================================================
// IterGuard — 迭代协议双根（迭代器 + 当前元素）
// ============================================================================
// 基于 ABI v5 的 getiter / iternext 槽。语义对齐宿主 IterGuard：
//   · 构造即 api->getiter；失败 → ok()==false（err 被吞，不抛）
//   · next() 触发脚本 __next__（可重入 + GC），迭代器与当前元素都保活
//   · 迭代过程出错（*err=1）→ 调 api->raise_value 登记 pending 并返回 PYL_UNDEF（v9 非抛出）
// v8 句柄模型：临时句柄整帧存活，长循环会累积——next() 每轮与析构均
// temp_release 释放此前产物；**要把元素返回/跨轮保留，先 api->handle_retain(v)**。
class IterGuard {
 public:
  IterGuard(const pyl_ApiV1* api, pyl_vm* vm, Value src)
      : api_(api), vm_(vm), it_(PYL_NONE), mark_it_(0), mark_elem_(0), ok_(false),
        tmark0_(0), tmark_(0),
        v8_(api->temp_mark != nullptr && api->temp_release != nullptr) {
    if (v8_) tmark0_ = api->temp_mark(vm);  // 迭代器句柄本身也落在本帧临时区，析构一并回收
    int err = 0;
    it_ = api->getiter(vm, src, &err);
    if (err) return;
    if (v8_) {
      tmark_ = api->temp_mark(vm);  // it_ 位于水位之下：逐轮释放产物不影响迭代器
      ok_ = true;
      return;
    }
    mark_it_ = api->roots_mark(vm);
    api->roots_push(vm, it_);
    mark_elem_ = api->roots_mark(vm);
    api->roots_push(vm, PYL_NONE);
    ok_ = true;
  }
  ~IterGuard() {
    if (v8_) { api_->temp_release(vm_, tmark0_); return; }  // 含 getiter 失败时产生的临时句柄
    if (ok_) api_->roots_release(vm_, mark_it_);
  }

  IterGuard(const IterGuard&) = delete;
  IterGuard& operator=(const IterGuard&) = delete;

  bool ok() const { return ok_; }  // false = src 不可迭代
  Value iterator() const { return it_; }

  // true = 产出（*out 有效）；false = 耗尽；出错重新抛出
  bool next(Value* out) {
    if (!ok_) return false;
    if (v8_) {
      // ABI v8：roots_mark/release 已退化为 no-op，长循环里逐轮产生的临时句柄
      // 会存活到帧返回（累积成根）——每轮先截回水位释放上一轮产物（审计-11 L7）。
      // 契约同旧版：上一次 next() 的 *out 在下一次 next() 后失效；LIFO——本守卫之后
      // 调用方自行取得的临时句柄也会一并释放，需要跨轮保留时先 handle_retain。
      api_->temp_release(vm_, tmark_);
    }
    int err = 0;
    int r = api_->iternext(vm_, it_, out, &err);
    if (r < 0) {
      api_->raise_value(vm_, *out);  // v9：只登记 pending
      return false;                  // 调用方随后用 api->pending(vm) 早退
    }
    if (r == 0) return false;
    if (!v8_) {
      // 元素根换值：先截回元素 mark，再压入本轮产物（仍保持 LIFO）
      api_->roots_release(vm_, mark_elem_);
      api_->roots_push(vm_, *out);
    }
    return true;
  }

 private:
  const pyl_ApiV1* api_;
  pyl_vm* vm_;
  Value it_;
  uint32_t mark_it_, mark_elem_;
  bool ok_;
  uint32_t tmark0_, tmark_;
  bool v8_;
};

// ============================================================================
// RawBufOwner — malloc 缓冲属主（scope 末尾 free）
// ============================================================================
// 与宿主 RawBufOwner 同型：只有 p 一个字段，析构 free(p)。
// 把缓冲交给宿主/插件其它模块时先 release()，正常出口后再置空会二次释放
// （字段约定：置空即不释放）。
struct RawBufOwner {
  char* p = nullptr;

  RawBufOwner() = default;
  explicit RawBufOwner(char* buf) : p(buf) {}
  ~RawBufOwner() { std::free(p); }

  RawBufOwner(const RawBufOwner&) = delete;
  RawBufOwner& operator=(const RawBufOwner&) = delete;

  // 交出所有权（不释放），返回原指针
  char* release() {
    char* r = p;
    p = nullptr;
    return r;
  }
  // 换持：释放旧缓冲后接管新缓冲（同指针 = 自重置：不重复 free，审计-11 L7）
  void reset(char* buf) {
    if (buf == p) return;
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
template <class T>
class CxxGuard {
 public:
  explicit CxxGuard(T* obj) : obj_(obj) {}
  ~CxxGuard() { if (obj_) obj_->~T(); }

  CxxGuard(const CxxGuard&) = delete;
  CxxGuard& operator=(const CxxGuard&) = delete;

  T* get() const { return obj_; }
  T* operator->() const { return obj_; }
  T& operator*() const { return *obj_; }
  // 取消守卫（交出析构责任，返回原指针）
  T* release() {
    T* r = obj_;
    obj_ = nullptr;
    return r;
  }

 private:
  T* obj_;
};

}  // namespace pylua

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

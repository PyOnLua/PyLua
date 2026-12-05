// pylua_ext.hpp — PyOnLua 二进制扩展库（.pil）插件的可选 C++ 薄封装
// ============================================================================
// 纯头文件：只依赖同目录 pylua_ext.h（公共 C ABI），不链接宿主符号、不依赖 pyl.h。
// 提供：PinGuard / RootScope / IterGuard / RawBufOwner / CxxGuard，以及便捷值别名。
// 全部实现只走公共 ABI（api->pin/unpin/getiter/iternext/raise_value），与宿主版本
// （src/pyl.h 内部同名工具）语义对齐，但**不接入宿主的 longjmp 清理链**——见文末纪律。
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
// 与宿主 PinGuard 同语义：构造时 api->pin，析构时 api->unpin。
// 使用域：插件在取得某值之后、还要继续使用它、中间又调用了可能执行用户代码
// 的 API（pcall / getattr / getitem / dict_set 实例键 / iternext / truth …）时。
class PinGuard {
 public:
  PinGuard(const pyl_ApiV1* api, pyl_vm* vm, Value v)
      : api_(api), vm_(vm), slot_(api->pin(vm, v)) {
    if (slot_ < 0) slot_ = -1;  // 防御：负句柄视为未钉住（当前 ABI 恒非负）
  }
  ~PinGuard() { if (slot_ >= 0) api_->unpin(vm_, slot_); }

  PinGuard(const PinGuard&) = delete;
  PinGuard& operator=(const PinGuard&) = delete;

  // 换值不换语义：实现为 unpin + pin（pin 槽按栈顶分配；仅本守卫是最新 pin 时槽不变）。
  void rebind(Value v) {
    if (slot_ >= 0) api_->unpin(vm_, slot_);
    slot_ = api_->pin(vm_, v);
    if (slot_ < 0) slot_ = -1;
  }

 private:
  const pyl_ApiV1* api_;
  pyl_vm* vm_;
  int slot_;
};

// ============================================================================
// RootScope — 一组"不再变"的根：scope 末尾批量放掉（keep 语义）
// ============================================================================
// 对应宿主 pyl.h 的 RootScope::keep：钉住并原样返回，可内联写进表达式。
// 适合"建若干临时对象 → 反复调用可能重入的 API → 一起放掉"的批量形态。
class RootScope {
 public:
  RootScope(const pyl_ApiV1* api, pyl_vm* vm)
      : api_(api), vm_(vm), slots_(nullptr), n_(0), cap_(0) {}
  ~RootScope() {
    release_all();
    std::free(slots_);
  }

  RootScope(const RootScope&) = delete;
  RootScope& operator=(const RootScope&) = delete;

  // 钉住并原样返回。内部登记表扩容失败时退化为不钉（返回值仍可用，但不再被保活）。
  Value keep(Value v) {
    int h = api_->pin(vm_, v);
    if (h < 0) return v;  // 防御：负句柄视为未钉住（当前 ABI 恒非负）
    if (!track(h)) {
      api_->unpin(vm_, h);
      return v;
    }
    return v;
  }
  // 提前放掉全部根（幂等；析构时也会调用）
  void release_all() {
    while (n_ > 0) api_->unpin(vm_, slots_[--n_]);
  }

 private:
  bool track(int h) {
    if (n_ == cap_) {
      size_t nc = cap_ ? cap_ * 2 : 8;
      int* p = (int*)std::realloc(slots_, nc * sizeof(int));
      if (!p) return false;
      slots_ = p;
      cap_ = nc;
    }
    slots_[n_++] = h;
    return true;
  }
  const pyl_ApiV1* api_;
  pyl_vm* vm_;
  int* slots_;
  size_t n_, cap_;
};

// ============================================================================
// RootFrame — 批量临时根（与 RootScope 等价，保留 v7 名称）
// ============================================================================
// ABI v7 的 roots_mark/roots_release 只管理协程 HandleScope 的栈式根；api->pin 是
// VM 级持久根（跨 native 返回有效），必须逐句柄 unpin。因此这里用句柄列表实现，
// 不再依赖 roots_release。
class RootFrame {
 public:
  RootFrame(const pyl_ApiV1* api, pyl_vm* vm)
      : api_(api), vm_(vm), slots_(nullptr), n_(0), cap_(0) {}
  ~RootFrame() { release(); }

  RootFrame(const RootFrame&) = delete;
  RootFrame& operator=(const RootFrame&) = delete;

  // 挂根并原样返回（同 RootScope::keep）
  Value keep(Value v) {
    int h = api_->pin(vm_, v);
    if (h < 0) return v;
    if (!track(h)) {
      api_->unpin(vm_, h);
      return v;
    }
    return v;
  }
  void release() {
    while (n_ > 0) api_->unpin(vm_, slots_[--n_]);
  }

 private:
  bool track(int h) {
    if (n_ == cap_) {
      size_t nc = cap_ ? cap_ * 2 : 8;
      int* p = (int*)std::realloc(slots_, nc * sizeof(int));
      if (!p) return false;
      slots_ = p;
      cap_ = nc;
    }
    slots_[n_++] = h;
    return true;
  }
  const pyl_ApiV1* api_;
  pyl_vm* vm_;
  int* slots_;
  size_t n_, cap_;
};

// ============================================================================
// IterGuard — 迭代协议双根（迭代器 + 当前元素）
// ============================================================================
// 基于 ABI v5 的 getiter / iternext 槽。语义对齐宿主 IterGuard：
//   · 构造即 api->getiter；失败 → ok()==false（err 被吞，不抛）
//   · next() 触发脚本 __next__（可重入 + GC），迭代器与当前元素都钉住
//   · 迭代过程出错（*err=1）→ 以 api->raise_value 重新抛出（longjmp）
class IterGuard {
 public:
  IterGuard(const pyl_ApiV1* api, pyl_vm* vm, Value src)
      : api_(api), vm_(vm), it_(PYL_NONE), itslot_(-1), elemslot_(-1) {
    int err = 0;
    it_ = api->getiter(vm, src, &err);
    if (!err) {
      itslot_ = api->pin(vm, it_);
      if (itslot_ < 0) {  // 防御：负句柄视为不可用（当前 ABI 恒非负）
        itslot_ = -1;
        it_ = PYL_NONE;
        return;
      }
      elemslot_ = api->pin(vm, PYL_NONE);
    }
  }
  ~IterGuard() {
    if (elemslot_ >= 0) api_->unpin(vm_, elemslot_);
    if (itslot_ >= 0) api_->unpin(vm_, itslot_);
  }

  IterGuard(const IterGuard&) = delete;
  IterGuard& operator=(const IterGuard&) = delete;

  bool ok() const { return itslot_ >= 0; }  // false = src 不可迭代
  Value iterator() const { return it_; }

  // true = 产出（*out 有效）；false = 耗尽；出错重新抛出
  bool next(Value* out) {
    if (!ok()) return false;
    int err = 0;
    int r = api_->iternext(vm_, it_, out, &err);
    if (r < 0) api_->raise_value(vm_, *out);  // noreturn
    if (r == 0) return false;
    // 元素槽换值：unpin + pin 复用栈顶（本轮产物由此保活到下一轮覆盖）
    if (elemslot_ >= 0) api_->unpin(vm_, elemslot_);
    elemslot_ = api_->pin(vm_, *out);
    if (elemslot_ < 0) elemslot_ = -1;  // 防御：负句柄视为未钉住
    return true;
  }

 private:
  const pyl_ApiV1* api_;
  pyl_vm* vm_;
  Value it_;
  int itslot_, elemslot_;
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
  // 换持：释放旧缓冲后接管新缓冲
  void reset(char* buf) {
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
// 1) longjmp：api->raise / raise_value / raise_exception 以及插件钩子内出错都是
//    longjmp，会跳过本头件所有守卫的析构（pin 槽由外层调度循环的落点恢复回收）。
//    需要"抛错时释放 C 资源"时，把整段放进 api->pcall_native，在其落点内清理后再重抛。
// 2) 这些薄封装只是宿主工具的等价物，不注册宿主清理链；不要在 pcall_native 落点之外
//    依赖它们替代 C 资源管理。
// 3) 插件编译建议 -fno-exceptions -fno-rtti，与宿主边界纪律一致；标准库容器在
//    -fno-exceptions 下的 OOM 行为是 abort，不是 MemoryError。

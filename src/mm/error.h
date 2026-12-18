// pyl::mm —— Result<T> / Status / PylThrown
// ============================================================================
// 本文件定义新架构唯一的错误传播模型：
//
//   1. Result<T> / Status（[[nodiscard]]）
//      · 用于“可预期失败”：未命中（NotFound）、迭代耗尽（StopIteration）、
//        试探性属性读取等高频路径。
//      · Result 函数必须是 noexcept，且不得抛 PylThrown。
//      · Status::Error 表示 ErrorState 已挂起异常；NotFound/StopIteration
//        表示“业务未命中”，不得挂起异常。
//
//   2. PylThrown（内部轻量 C++ 异常）
//      · 用于低频/深层错误：OOM、TypeError/ValueError、用户 raise、
//        KeyboardInterrupt 等。
//      · 异常对象永远只存一份在 ErrorState::pending_；PylThrown 本身无载荷。
//      · 禁止同一函数既返回错误码又抛 PylThrown（签名即契约）。
//
//   3. C 扩展边界（boundary.h）
//      · .c 插件永远看不到 C++ 异常：API 桥接 catch 后转错误码；
//        纯 C 函数正常返回后，C++ 跳板检查 pending 再 throw。
// ============================================================================
#pragma once

#include <cstdint>
#include <type_traits>
#include <utility>

#include "object.h"

namespace pyl::mm {

enum class [[nodiscard]] Status : uint8_t {
    Ok = 0,
    Error = 1,         // ErrorState 已挂起异常
    NotFound = 2,      // 未命中，无异常
    StopIteration = 3, // 迭代耗尽，无异常
    WouldBlock = 4,    // 非阻塞未就绪，无异常
};

[[nodiscard]] inline constexpr bool status_is_ok(Status s) noexcept { return s == Status::Ok; }
[[nodiscard]] inline constexpr bool status_is_error(Status s) noexcept { return s == Status::Error; }

// ---------------------------------------------------------------------------
// Result<T>
// ---------------------------------------------------------------------------
template <class T> class [[nodiscard]] Result {
    static_assert(!std::is_reference_v<T>, "Result<T> 不允许引用类型");

  public:
    Result() noexcept : status_(Status::Ok), value_{} {}

    [[nodiscard]] static Result ok(T value) noexcept {
        Result r;
        r.status_ = Status::Ok;
        r.value_ = std::move(value);
        return r;
    }
    [[nodiscard]] static Result err(Status st) noexcept {
        Result r;
        r.status_ = st;
        return r;
    }

    [[nodiscard]] bool is_ok() const noexcept { return status_ == Status::Ok; }
    [[nodiscard]] bool is_err() const noexcept { return status_ != Status::Ok; }
    [[nodiscard]] Status status() const noexcept { return status_; }

    [[nodiscard]] T &value() & noexcept { return value_; }
    [[nodiscard]] const T &value() const & noexcept { return value_; }
    [[nodiscard]] T &&value() && noexcept { return std::move(value_); }
    [[nodiscard]] T value_or(T fallback) const noexcept { return is_ok() ? value_ : std::move(fallback); }

  private:
    Status status_;
    T value_;
};

template <> class [[nodiscard]] Result<void> {
  public:
    Result() noexcept = default;
    [[nodiscard]] static Result ok() noexcept { return Result{}; }
    [[nodiscard]] static Result err(Status st) noexcept { return Result(st); }

    [[nodiscard]] bool is_ok() const noexcept { return status_ == Status::Ok; }
    [[nodiscard]] bool is_err() const noexcept { return status_ != Status::Ok; }
    [[nodiscard]] Status status() const noexcept { return status_; }

  private:
    explicit Result(Status st) noexcept : status_(st) {}
    Status status_ = Status::Ok;
};

// ---------------------------------------------------------------------------
// PylThrown / ErrorState
// ---------------------------------------------------------------------------
// PylThrown 定义在 value.h（引擎与 src/mm 共用一份，无载荷）。

// 异常载荷的唯一事实源。Value 是 GC 对象（异常实例）或 VAL_NONE。
class ErrorState {
  public:
    ErrorState() noexcept = default;

    void set_pending(Value exc) noexcept {
        pending_ = exc;
        has_ = true;
    }
    [[nodiscard]] bool has_pending() const noexcept { return has_; }
    [[nodiscard]] Value peek_pending() const noexcept { return pending_; }
    // GC 根：挂起异常本身可能是年轻代对象，必须参与标记。
    [[nodiscard]] Value *pending_slot() noexcept { return &pending_; }
    [[nodiscard]] Value take_pending() noexcept {
        const Value v = pending_;
        pending_ = VAL_NONE;
        has_ = false;
        return v;
    }
    void clear() noexcept {
        pending_ = VAL_NONE;
        has_ = false;
    }

  private:
    Value pending_ = VAL_NONE;
    bool has_ = false;
};

// 在纯 C++ 栈帧里抛出挂起异常。ErrorState 必须已 set_pending。
[[noreturn]] void throw_pending(ErrorState &errors);

// ---------------------------------------------------------------------------
// 便捷宏
// ---------------------------------------------------------------------------

// 声明 auto var = expr.value()；失败时 return expr.status()。
// 只能在返回 Status（或可隐式转换）的函数里使用。
#define PYL_MM_TRY(var, expr)                                                                                          \
    auto pyl_mm_try_##var = (expr);                                                                                    \
    if (!pyl_mm_try_##var.is_ok())                                                                                     \
        return pyl_mm_try_##var.status();                                                                              \
    auto var = pyl_mm_try_##var.value()

// 断言表达式返回 Status::Ok；否则抛出 PylThrown（ErrorState 必须已挂起）。
#define PYL_MM_TRY_THROW(expr)                                                                                         \
    do {                                                                                                               \
        if (::pyl::mm::status_is_error(static_cast<::pyl::mm::Status>(expr)))                                          \
            throw ::pyl::mm::PylThrown{};                                                                              \
    } while (0)

} // namespace pyl::mm

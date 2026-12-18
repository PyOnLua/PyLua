// pyl::mm —— C 扩展边界（双向翻译）
// ============================================================================
// 调用栈：
//
//   [C++ Heap/VM]
//        │  try/catch 兜底
//        ▼
//   [C++ 插件跳板 ext_trampoline]     ◀── 边界 B：C 返回后若 pending，在此重抛
//        │  普通 C 调用 / 普通 return
//        ▼
//   [纯 C 插件 src/ext/*.c]           ◀── 绝不穿越异常；遇错清理后 return 哨兵
//        │  调用 api->new_*/api->raise
//        ▼
//   [C++ API 桥接 x_*]                ◀── 边界 A：catch 全部 C++ 异常，转错误码
//
// 规则：
//   · api->raise 不再是 noreturn：只 ErrorState.set_pending 并返回 PYL_UNDEF。
//   · 纯 C 函数看到哨兵就正常 cleanup + return，不会跳过 free/close/计数回滚。
//   · 跳板在纯 C++ 帧里调用 ext_check_pending()，把挂起异常重新抛成 PylThrown。
// ============================================================================
#pragma once

#include "gc.h"

namespace pyl::mm {

// 边界 A：任何 C++ 异常都不能逃出 x_* 桥接函数。
// Fn 返回 Err（通常是 pyl_value / int / bool 等 C 错误码）。
template <class Fn, class Err> [[nodiscard]] Err ext_guard(Heap &heap, Err err_value, Fn &&fn) noexcept {
    try {
        return fn();
    } catch (const PylThrown &) {
        // 异常载荷已在 ErrorState；返回哨兵让 C 侧走正常清理路径。
        return err_value;
    } catch (...) {
        // make_exception 可能 OOM 再抛 PylThrown；函数是 noexcept，绝不能让异常穿出
        // （std::terminate）。失败时退化为“已挂起但载荷为 None”。
        try {
            heap.errors().set_pending(
                heap.make_exception(ExceptionKind::RuntimeError, "C++ exception crossed an extension boundary"));
        } catch (...) {
            heap.errors().set_pending(VAL_NONE);
        }
        return err_value;
    }
}

// void 返回的 x_* 桥接。
template <class Fn> void ext_guard_void(Heap &heap, Fn &&fn) noexcept {
    try {
        fn();
    } catch (const PylThrown &) {
        // 已挂起。
    } catch (...) {
        try {
            heap.errors().set_pending(
                heap.make_exception(ExceptionKind::RuntimeError, "C++ exception crossed an extension boundary"));
        } catch (...) {
            heap.errors().set_pending(VAL_NONE);
        }
    }
}

// 边界 B：C 函数正常返回后，在纯 C++ 跳板里检查并重抛。
inline void ext_check_pending(Heap &heap) {
    if (heap.errors().has_pending())
        throw PylThrown{};
}

} // namespace pyl::mm

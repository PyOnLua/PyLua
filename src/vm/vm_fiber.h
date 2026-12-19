#pragma once
// vm_fiber.h — Fiber 栈式执行原语（阶段3a）：resume/yield 平台 FiberContext 切换

#include "fiber_core.h"

namespace pyl {

// 将 main 初始化为当前 OS Thread 主执行上下文并设为 current。
bool fiber_set_current_main(FiberCore *main);

// 创建 Fiber 的运行时上下文（FiberContext）并绑定 host_entry。
bool fiber_runtime_create(FiberCore *f, FiberKind kind, void (*entry)(FiberCore *),
                          size_t stack_reserve = 0, size_t stack_commit = 0);

// 当前线程正在运行的 Fiber（main 或 user/generator）。
FiberCore *fiber_current();

// 从 current Fiber 恢复 target；返回 true 表示已切回 current（target 已 yield 或结束）。
// 返回后检查 target->status / yield_value / result / pending_exc。
bool fiber_runtime_resume(FiberCore *target, Value arg);

// 在 Fiber 内挂起，切换到 caller；恢复时返回 true 且 *resumed = 下次 resume 的 arg。
// 主执行流调用或无 caller 返回 false。
bool fiber_runtime_yield(Value value, Value *resumed);

// 销毁 Fiber 运行时资源（不得对当前运行 Fiber 调用）。
void fiber_runtime_destroy(FiberCore *f);

} // namespace pyl

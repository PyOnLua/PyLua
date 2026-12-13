// pyl::mm —— 下一代内存管理/GC 子系统（伞头）
// ============================================================================
// src/mm 已编入主内核构建（CMake PYL_SRC 与 build.sh 内核源集都含 src/*.cpp），
// 但**引擎尚未切换到 mm::Heap**：主引擎只用 ImmixSpace/Allocator/保守扫描，对象
// 编排仍在 src/core/gc.cpp；mm::Heap 目前仅由 tests/mm_smoke 驱动。
//
// 架构一句话：
//
//   精确根（Root<T>/Handle<T>）+ 保守 C 栈 Pinning
//   + Immix 年轻代（Block/Line 两表）
//   + 非移动老年代 mark-sweep
//   + Result<T>/PylThrown（零非局部跳转）
//
// 失败模型：
//   · 高频可预期未命中 → Result<T>/Status（noexcept，不抛）
//   · 低频/深层错误     → ErrorState.pending + throw PylThrown
//   · C 插件边界        → ext_guard 转错误码 / ext_check_pending 重抛
//
// 根模型：
//   · 精确根：RootStack 槽、global_roots_、HeapHooks::trace_extra_roots
//   · 保守根：当前线程 C 栈 + 寄存器 + 注册的外部栈区间（只 Pin，不搬）
//   · Handle<T> 只能由 Root<T> 构造；解包裸指针必须持 NoGCGuard
//
// 中断模型：
//   · 信号处理器只置原子 interrupted
//   · Heap::safepoint() 取走标志 → KeyboardInterrupt 的 PylThrown 路径
//
// 目录：
//   mm_config.h     几何/对齐/阈值
//   allocator.h     可替换分配器
//   value.h         共享值层（Value/单例/取值器/GCObject/分配器签名；引擎共用）
//   object.h        Heap 私有标记位（HB_*）/TypeDescriptor/可写槽
//   error.h         Status/Result<T>/PylThrown/ErrorState
//   interrupt.h     Ctrl+C 标志
//   roots.h         RootStack（一维槽数组 + 水位）
//   immix.h         BlockArena / ImmixSpace
//   old_space.h     非移动老年代
//   gc.h            Heap / Root<T> / Handle<T> / NoGCGuard / RootScope
//   conservative.h  C 栈边界/寄存器捕获/扫描 Pinning
//   boundary.h      C 扩展边界翻译
// ============================================================================
#pragma once

#include "allocator.h"
#include "boundary.h"
#include "conservative.h"
#include "error.h"
#include "gc.h"
#include "immix.h"
#include "interrupt.h"
#include "mm_config.h"
#include "object.h"
#include "old_space.h"
#include "roots.h"

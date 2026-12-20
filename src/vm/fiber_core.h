#pragma once
// fiber_core.h — 全新 Fiber 执行核心类型（阶段2）
// Fiber 是可复用执行单元，不是 GreenThread 子类；FiberCore 非移动（GC 类型固定地址）。

#include "../pyl.h"
#include "fiber_ctx.h"

#include <cstddef>
#include <cstdint>

namespace pyl {

inline constexpr uint8_t FRAME_INIT_RET = 0x01;
inline constexpr uint8_t FRAME_STARTED = 0x02;

// ValueStack 基础操作（阶段3将改为 VM alloc_fn / 精确根策略）
void vs_init(ValueStack &vs);
bool vs_reserve(ValueStack &vs, uint32_t need);
void vs_free(ValueStack &vs);
void vs_set_top(ValueStack &vs, uint32_t new_top);

// FrameStack 基础操作
void fs_init(FrameStack &fs);
bool fs_reserve(FrameStack &fs, uint32_t need);
void fs_free(FrameStack &fs);
Frame *fs_push(FrameStack &fs);
void fs_pop(FrameStack &fs);
inline Frame *fs_current(FrameStack &fs) { return fs.cur; }

inline bool fiber_finished_status(FiberStatus s) {
    return s == FB_COMPLETED || s == FB_FAILED || s == FB_CANCELLED || s == FB_DEAD;
}
inline const char *fiber_status_name(FiberStatus s) {
    switch (s) {
    case FB_NEW: return "NEW";
    case FB_READY: return "READY";
    case FB_RUNNING: return "RUNNING";
    case FB_SUSPENDED: return "SUSPENDED";
    case FB_WAITING: return "WAITING";
    case FB_CLOSING: return "CLOSING";
    case FB_COMPLETED: return "COMPLETED";
    case FB_FAILED: return "FAILED";
    case FB_CANCELLED: return "CANCELLED";
    case FB_DEAD: return "DEAD";
    }
    return "?";
}

} // namespace pyl

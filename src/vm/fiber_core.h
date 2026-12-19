#pragma once
// fiber_core.h — 全新 Fiber 执行核心类型（阶段2）
// Fiber 是可复用执行单元，不是 GreenThread 子类；FiberCore 非移动（GC 类型固定地址）。

#include "../pyl.h"
#include "fiber_ctx.h"

#include <cstddef>
#include <cstdint>

namespace pyl {

enum FiberStatus : uint8_t {
    FB_NEW = 0,
    FB_READY,
    FB_RUNNING,
    FB_SUSPENDED,
    FB_WAITING,
    FB_CLOSING,
    FB_COMPLETED,
    FB_FAILED,
    FB_CANCELLED,
    FB_DEAD
};

enum FiberKind : uint8_t {
    FK_MAIN = 0,
    FK_GENERATOR,
    FK_ASYNCGEN,
    FK_FIBER,
    FK_GREEN
};

struct FiberScheduling {
    uint8_t priority = 0;
    uint32_t quantum = 1000;
    uint32_t quantum_left = 1000;
    uint64_t ready_since = 0;
    uint64_t run_count = 0;
    uint64_t preempt_count = 0;
};

struct FiberExecState {
    AddrRootNode *addr_roots = nullptr;
    uint32_t addr_root_n = 0;
    uint32_t native_depth = 0;
    uint32_t call_depth = 0;
    uint32_t reentry_depth = 0;
    uint32_t no_switch_depth = 0;
    uint32_t cmp_depth = 0;
    uint32_t weak_drain_depth = 0;
    uint32_t ext_args_base = 0;
    int32_t ext_nargs = 0;
    Dict *ext_kw = nullptr;
    PluginObj *ext_self = nullptr;
    uint16_t exec_depth = 0;
    uintptr_t c_stack_low = 0;
    uintptr_t c_stack_high = 0;
    uint8_t closing = 0;
    uint8_t exception_unwinding = 0;
    uint8_t gc_critical = 0;
    uint8_t may_young = 0;
    uint8_t no_gc_depth = 0;
    uint64_t config_version_seen = 0;
    uint32_t pending_flags = 0;
    uint32_t interrupt_flags = 0;
};

// 每 Fiber 独立 VM 值栈。阶段2先提供基础管理；阶段3接入 VM 分配器/精确根/GC。
struct ValueStack {
    Value *slots = nullptr;
    uint32_t size = 0;
    uint32_t top = 0;
    uint32_t dead_wm = 0;
    uint8_t os_reserved = 0;
};

// 每 Fiber 独立帧栈元数据（替代 CallInfo）。帧槽使用 ValueStack 下标，栈搬迁不持有裸 Value*。
struct Frame {
    uint32_t func_slot = 0; // 被调函数槽（base_slot - 1）
    uint32_t base_slot = 0; // 寄存器基址（相对 ValueStack 的下标）
    Instruction *saved_pc = nullptr;
    Proto *proto = nullptr;
    uint32_t frame_top = 0;
    uint32_t entry_top = 0;
    uint32_t last_line = 0;
    uint32_t mon_id = 0;
    Value init_self = VAL_NONE;
    uint8_t flags = 0; // bit0 init-return, bit1 started
};

struct FrameStack {
    Frame *frames = nullptr;
    uint32_t size = 0;
    uint32_t top = 0;
};

inline constexpr uint8_t FRAME_INIT_RET = 0x01;
inline constexpr uint8_t FRAME_STARTED = 0x02;

// 统一 Fiber 核心对象：首成员为 GCObject，GC 遍历/固定地址依赖其稳定布局。
struct FiberCore {
    GCObject h;
    ValueStack vs;
    FrameStack fs;
    Value *roots = nullptr;
    uint32_t roots_n = 0;
    uint32_t roots_cap = 0;
    Instruction *pc = nullptr;
    FiberStatus status = FB_NEW;
    FiberKind kind = FK_FIBER;
    FiberContext ctx;
    FiberCore *caller = nullptr;
    FiberCore *sched_next = nullptr;
    Value entry = VAL_NONE;
    Value args = VAL_NONE;
    Value kw = VAL_NONE;
    Value yield_value = VAL_NONE;
    Value resume_arg = VAL_NONE;
    Value pending_exc = VAL_NONE;
    Value result = VAL_NONE;
    uint8_t err_flag = 0;
    uint8_t may_young = 0;
    uint8_t asyncgen = 0;
    uint8_t closing = 0;
    FiberExecState ex;
    FiberScheduling sched;
    FiberThreadState thread_state;
    uint32_t held_lock_count = 0;
    void (*host_entry)(FiberCore *) = nullptr;
    void *host_entry_arg = nullptr;
};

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
inline Frame *fs_current(FrameStack &fs) { return fs.top ? &fs.frames[fs.top - 1] : nullptr; }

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

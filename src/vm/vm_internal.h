#pragma once
// vm_internal.h — src/vm/*.cpp 内部共享声明（不对外暴露）

#include "../pyl.h"
#include <errno.h>
#include <string.h>
#include <string>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#if defined(__linux__)
#include <pthread.h>
#endif
#define _write write
#endif

namespace pyl {

enum { PRE_NATIVE_DONE = 0, PRE_PY_FRAME = 1 };

struct ExecOutcome {
  Value val;
  uint8_t yielded;  // 0 = 正常/异常返回，1 = 生成器 OP_YIELD 挂起
};

// ---- 公共内联小助手 ----
int vm_try_native_fast(VM &vm, Native *n, uint32_t fi, uint32_t arg_off, uint32_t eff_nargs);
inline bool vm_is_special_inst_attr(const Str* n) {
  if (!n) return false;
  if (n->len == 9) return memcmp(n->data, "__class__", 9) == 0;
  if (n->len == 8) return memcmp(n->data, "__dict__", 8) == 0;
  return false;
}

inline void gc_safepoint_blocked(VM& vm) { gc_safepoint(vm); }

// 热路径内联：C 事件监控活跃判定（原跨 TU 调用 mon_c_events_active）
inline bool mon_c_events_active_fast(VM& vm) {
    return vm.mon && vm.mon->active && vm.mon->profile_c_active;
}
// 热路径内联：sync native 直调 n->fn（省去跨 TU 的 pyl_native_invoke 包装调用）；
// blocking 模式或 GreenThread 模式（需先 tick 安全点）仍走原 pyl_native_invoke。
inline Value pyl_native_fast_invoke(VM& vm, Native* n, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (__builtin_expect(n->mode != NATIVE_BLOCKING && !(vm.co && vm.co->green_mode), 1))
        return n->fn(vm, args_base, nargs, kw);
    return pyl_native_invoke(vm, n, args_base, nargs, kw);
}

inline void vm_clear_err_pending(VM& vm) {
  vm.err_pending = 0;
  if (vm.gc.heap) vm.gc.heap->errors().clear();
}

inline void chk_def(VM& vm, Value v) {
  if (v == VAL_UNDEF)
    pyl_error(vm, EXC_NAME, "local variable referenced before assignment");
}

inline uint32_t co_active_frame_count(const Coroutine* co) { return co->active_frames; }
inline void check_frame_push_depth(VM& vm, Coroutine* co, const char* site) {
  if (vm.fiber_limits.max_frame_stack && co->active_frames >= vm.fiber_limits.max_frame_stack)
    pyl_error(vm, EXC_RECURSION, "fiber frame stack limit exceeded (%s)", site);
  if (co->active_frames >= PYL_MAX_FRAME_DEPTH)
    pyl_error(vm, EXC_RECURSION, "maximum recursion depth exceeded (%s)", site);
}

struct CallExecDepthGuard {
  VM& vm;
  explicit CallExecDepthGuard(VM& vm_) : vm(vm_) { vm.native_depth++; vm.gc.exec_depth++; }
  ~CallExecDepthGuard() {
    if (vm.gc.exec_depth) vm.gc.exec_depth--;
    if (vm.native_depth) vm.native_depth--;
  }
  CallExecDepthGuard(const CallExecDepthGuard&) = delete;
  CallExecDepthGuard& operator=(const CallExecDepthGuard&) = delete;
};
struct ExecDepthGuard {
  VM& vm;
  explicit ExecDepthGuard(VM& vm_) : vm(vm_) { vm.gc.exec_depth++; }
  ~ExecDepthGuard() { if (vm.gc.exec_depth) vm.gc.exec_depth--; }
  ExecDepthGuard(const ExecDepthGuard&) = delete;
  ExecDepthGuard& operator=(const ExecDepthGuard&) = delete;
};
struct NativeDepthGuard {
  VM& vm;
  explicit NativeDepthGuard(VM& vm_) : vm(vm_) { vm.native_depth++; }
  ~NativeDepthGuard() { if (vm.native_depth) vm.native_depth--; }
  NativeDepthGuard(const NativeDepthGuard&) = delete;
  NativeDepthGuard& operator=(const NativeDepthGuard&) = delete;
};

// ---- vm_coro.cpp ----
void stack_grow_slow(VM& vm, Coroutine* co, uint32_t need);
inline void stack_grow(VM& vm, Coroutine* co, uint32_t need) {
  if (__builtin_expect(need <= co->vs.size, 1)) return;
  stack_grow_slow(vm, co, need);
}
void stack_release(VM& vm, Value* p, uint32_t size, uint8_t os);
void stack_ensure(VM& vm, Coroutine* co, uint32_t need);
void stack_shrink_memory(VM& vm, Coroutine* co);
// 帧栈热路径内联（页未满/非末页回收时不跨 TU 调用）；慢路径回落 vm_coro.cpp。
inline Frame* frame_stack_push_fast(VM& vm, FrameStack& fs) {
  if (__builtin_expect(fs.top && fs.top->used < FRAME_PAGE_CAP, 1)) {
    Frame* f = &fs.top->frames[fs.top->used++];
    f->flags = 0;
    fs.cur = f;
    fs.top_count++;
    return f;
  }
  return frame_stack_push(vm, fs);
}
inline void frame_stack_pop_fast(VM& vm, FrameStack& fs, Frame* f) {
  if (__builtin_expect(f && f != &fs.base && fs.top, 1)) {
    Frame* topf = &fs.top->frames[fs.top->used - 1];
    if (__builtin_expect(topf == f && (fs.top->used > 1 || !fs.top->prev), 1)) {
      fs.top->used--;
      if (fs.top_count)
        fs.top_count--;
      fs.cur = fs.top->used ? &fs.top->frames[fs.top->used - 1] : &fs.base;
      return;
    }
  }
  frame_stack_pop(vm, fs, f);
}
inline Frame* ci_alloc(VM& vm) { return frame_stack_push_fast(vm, vm.co->fs); }
inline void ci_free(VM& vm, Frame* ci) { frame_stack_pop_fast(vm, vm.co->fs, ci); }
Upvalue* find_open_upval(VM& vm, uint32_t slot_idx);
void close_upvals_from(VM& vm, Value* from);
Value find_active_exc(VM& vm);
void co_finalize_dead(VM& vm, Coroutine* co);
bool pyl_green_preempt_take(VM& vm, Instruction* pc, Frame* ci);

// ---- vm_exc.cpp ----
void tb_pending_clear(VM& vm);
void tb_pending_push(VM& vm, Proto* p, uint32_t fault, bool handled);
bool tb_attach_frames(VM& vm, const TbFrame* frames, uint32_t n);
void tb_format_frames(VM& vm, const TbFrame* frames, uint32_t n, StrBuf& out);
bool unwind_find(VM& vm, Frame* entry_ci, Frame** ci_io, Value** base_io,
                 Proto** proto_io, Instruction** pc_io);
void exc_link(VM& vm, Value exc, const char* attr, Value v);
Value gen_stopiter_to_runtime(VM& vm, Value err);
void print_exc_safe(VM& vm, Value exc, const char* frames);
int system_exit_status(VM& vm, Value exc);

// ---- vm_call.cpp ----
void bind_args(VM& vm, uint32_t func_idx, Function* fn, uint32_t nargs, Handle<Dict> kw);
int push_pyframe(VM& vm, uint32_t func_idx, Function* fn, uint32_t nargs, Handle<Dict> kw,
                 bool init_ret = false);
int push_pyframe_kwvec(VM& vm, uint32_t func_idx, Function* fn, uint32_t nargs, const Value* kwpairs,
                       uint32_t nkwp, bool init_ret = false);
int push_pyframe_kwroots(VM& vm, uint32_t func_idx, Function* fn, uint32_t nargs, uint32_t kw_roots_wm,
                         uint32_t nkwp, bool init_ret = false);
int precall(VM& vm, uint32_t func_idx, uint32_t nargs, Handle<Dict> kw, uint32_t hops = 0);
int pyl_call_status(VM& vm, Value f, Value* args, uint32_t nargs, Handle<Dict> kw, Value* out);
void pyl_land_recover(VM& vm, Coroutine* entry_co, Frame* entry_ci,
                      uint32_t entry_top, uint32_t entry_roots_n,
                      uint32_t pause_depth0, uint32_t addr_root_n0);

// ---- vm_exec.cpp ----
ExecOutcome pylV_execute(VM& vm, Instruction* pc0, Frame* entry_ci);

}  // namespace pyl

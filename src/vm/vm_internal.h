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
inline bool vm_is_special_inst_attr(const Str* n) {
  if (!n) return false;
  if (n->len == 9) return memcmp(n->data, "__class__", 9) == 0;
  if (n->len == 8) return memcmp(n->data, "__dict__", 8) == 0;
  return false;
}

inline void gc_safepoint_blocked(VM& vm) { gc_safepoint(vm); }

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

// ---- vm_coro.cpp ----
void stack_grow_slow(VM& vm, Coroutine* co, uint32_t need);
inline void stack_grow(VM& vm, Coroutine* co, uint32_t need) {
  if (__builtin_expect(need <= co->stacksize, 1)) return;
  stack_grow_slow(vm, co, need);
}
void stack_release(VM& vm, Value* p, uint32_t size, uint8_t os);
void stack_ensure(VM& vm, Coroutine* co, uint32_t need);
void stack_shrink_memory(VM& vm, Coroutine* co);
CallInfo* ci_alloc_slow(VM& vm);
inline CallInfo* ci_alloc(VM& vm) {
  CallInfo* ci = vm.free_cis;
  if (__builtin_expect(ci != nullptr, 1)) {
    vm.free_cis = ci->next;
    return ci;
  }
  return ci_alloc_slow(vm);
}
inline void ci_free(VM& vm, CallInfo* ci) {
  ci->next = vm.free_cis;
  vm.free_cis = ci;
}
Upvalue* find_open_upval(VM& vm, uint32_t slot_idx);
void close_upvals_from(VM& vm, Value* from);
Value find_active_exc(VM& vm);
void unwind_inline_resumes_to(VM& vm, InlineResume* stop_top, uint32_t stop_n,
                              ResumeFrame* stop_resume_top, Coroutine* entry_co, Value exc);
void co_finalize_dead(VM& vm, Coroutine* co);
bool inl_resume_begin(VM& vm, Coroutine* g, Instruction* caller_pc, uint8_t reg,
                      uint8_t mode, uint8_t kind, Value arg, InlineResume** out_ir);
bool inl_try_close_generator(VM& vm, Value selfv, Instruction* pc_at, uint8_t reg);
void inl_resume_end(VM& vm, InlineResume* ir, bool has_value, Value v);
bool pyl_green_preempt_take(VM& vm, Instruction* pc, CallInfo* ci);

// ---- vm_exc.cpp ----
void tb_pending_clear(VM& vm);
void tb_pending_push(VM& vm, Proto* p, uint32_t fault, bool handled);
bool tb_attach_frames(VM& vm, const TbFrame* frames, uint32_t n);
void tb_format_frames(VM& vm, const TbFrame* frames, uint32_t n, StrBuf& out);
bool unwind_find(VM& vm, CallInfo* entry_ci, CallInfo** ci_io, Value** base_io,
                 Proto** proto_io, Instruction** pc_io);
void exc_link(VM& vm, Value exc, const char* attr, Value v);
Value gen_stopiter_to_runtime(VM& vm, Value err);
void print_exc_safe(VM& vm, Value exc, const char* frames);
int system_exit_status(VM& vm, Value exc);

// ---- vm_call.cpp ----
void bind_args(VM& vm, uint32_t func_idx, Function* fn, uint32_t nargs, Handle<Dict> kw);
int push_pyframe(VM& vm, uint32_t func_idx, Function* fn, uint32_t nargs, Handle<Dict> kw,
                 bool init_ret = false);
int precall(VM& vm, uint32_t func_idx, uint32_t nargs, Handle<Dict> kw, uint32_t hops = 0);
int pyl_call_status(VM& vm, Value f, Value* args, uint32_t nargs, Handle<Dict> kw, Value* out);
void pyl_land_recover(VM& vm, Coroutine* entry_co, CallInfo* entry_ci,
                      uint32_t entry_top, uint32_t entry_roots_n,
                      uint32_t pause_depth0, uint32_t addr_root_n0);

// ---- vm_exec.cpp ----
ExecOutcome pylV_execute(VM& vm, Instruction* pc0, CallInfo* entry_ci);

}  // namespace pyl

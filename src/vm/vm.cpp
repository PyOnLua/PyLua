// vm.cpp — 寄存器 VM：调度循环（computed goto / switch 双路径）、调用协议、算术分发、协程 resume/yield、零开销异常表回溯、traceback。异常走 C++ 展开（PylThrown），协程 yield 走状态码返回（ExecOutcome）；调度循环内可用 RAII，VM 状态只在 catch 落点统一收口。

#include "../pyl.h"
#include <errno.h>
#include <string.h>  // strerror
#include <string>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>      // VirtualAlloc（预留虚拟地址栈，item 6）
#include <io.h>           // _write（traceback / 调试输出）
#else
#include <sys/mman.h>     // mmap/mprotect（预留虚拟地址栈，item 6）
#include <unistd.h>
#if defined(__linux__)
#include <pthread.h>      // pthread_getattr_np（P0 C 栈余量检查）
#endif
#define _write write
#endif

namespace pyl {

// 实例特殊属性名：__class__ / __dict__ 在 pyl_getattr/pyl_lookup_attr 慢路径恒走
// 类型对象/实例字典语义（先于类字典描述符）；kind12 描述符 IC 必须同样排除，否则
// 命中后绕过特殊语义（无分配，供热路径使用）。
static inline bool vm_is_special_inst_attr(const Str* n) {
  if (!n) return false;
  if (n->len == 9) return memcmp(n->data, "__class__", 9) == 0;
  if (n->len == 8) return memcmp(n->data, "__dict__", 8) == 0;
  return false;
}

// P0：C 栈余量检查——优先查询当前线程栈边界（Windows/Linux），避免写死 1MB/2MB/8MB
// 栈大小导致误报或漏报；无查询接口时回退到 vm_create 记录的锚点 + 保守预算。
bool pyl_c_stack_over_budget(const VM& vm) {
  volatile char anchor = 0;
  uintptr_t cur = (uintptr_t)&anchor;
  uintptr_t low = 0, high = 0;
#ifdef _WIN32
  static thread_local uintptr_t t_lo = 0, t_hi = 0;
  static thread_local bool t_init = false;
  if (!t_init) {
    t_init = true;
    ULONG_PTR lo = 0, hi = 0;
    GetCurrentThreadStackLimits(&lo, &hi);
    t_lo = (uintptr_t)lo;
    t_hi = (uintptr_t)hi;
  }
  low = t_lo;
  high = t_hi;
  #elif defined(__linux__)
    static thread_local uintptr_t t_lo = 0, t_hi = 0;
    static thread_local bool t_init = false;
    if (!t_init) {
      t_init = true;
      pthread_attr_t attr;
      if (pthread_getattr_np(pthread_self(), &attr) == 0) {
        void* base = nullptr;
        size_t sz = 0;
        if (pthread_attr_getstack(&attr, &base, &sz) == 0 && base && sz) {
          t_lo = (uintptr_t)base;
          t_hi = t_lo + sz;
        }
        pthread_attr_destroy(&attr);
      }
    }
    low = t_lo;
    high = t_hi;
  #endif
  if (low && high && cur >= low && cur < high) {
    // 支持平台栈向低地址增长；距离栈底不足 PYL_C_STACK_MARGIN 视为预算耗尽。
    return (cur - low) < PYL_C_STACK_MARGIN;
  }
  if (!vm.c_stack_base) return false;
  uintptr_t used = vm.c_stack_base > cur ? vm.c_stack_base - cur : cur - vm.c_stack_base;
  return used > PYL_C_STACK_BUDGET;
}

// 指令体内直接 safepoint：ABI v8 起 native/插件值经句柄或精确根持有，搬迁不再全局禁止。
static inline void gc_safepoint_blocked(VM& vm) { gc_safepoint(vm); }

// 回边轮询快速门（JMP(back)/FORLOOP）：与 gc_due 的常用触发同源，但只保留廉价判据。
// 增量 major 周期进行中（phase != PAUSE）也必须由回边推进——否则周期只能靠分配点尾
// poll 步进，大步长载荷分配（如 1MB bytearray 循环）会把周期拖长成数倍内存尖峰。
static inline bool gc_backedge_due(VM& vm) {
  GC& g = vm.gc;
  // Ctrl+C：信号处理器只置位，回边是紧循环里唯一稳定到达的安全点（审计-16 H6）。
  if (__builtin_expect(g.heap ? g.heap->peek_interrupt() : mm::InterruptSource::peek(), 0))
    return true;
  if (__builtin_expect(g.heap && g.heap->major_active(), 0)) return true;
  if (__builtin_expect(g.oom_pending || g.stress, 0)) return true;
  if (g.heap && g.heap->young_used() > g.minor_threshold) return true;
  if (g.payload_trigger && g.payload_bytes > g.payload_trigger) return true;
  // 老年代软上限/增长与 major 周期下限：循环直分配老年代大对象时回边必须能触发
  // major，不能只靠分配 handler 尾 safepoint（存在无尾 safepoint 的慢路径；审计-16 H7）。
  if (g.heap) {
    mm::Heap& h = *g.heap;
    const size_t old_real = h.old_bytes();
    if (g.old_limit_bytes && g.old_limit_armed && old_real >= g.old_limit_bytes)
      return true;
    if (g.major_min_minors && g.minor_since_major >= g.major_min_minors &&
        old_real >= g.major_min_bytes)
      return true;
    const size_t cur = h.young_used() + old_real + g.payload_bytes;
    const size_t live = g.live_bytes_last_major + g.live_payload_last_major;
    if (live != 0 && cur > live && (cur - live) > live) return true;
  }
  return false;
}

// ---- 指令名（反汇编用） ----
static const char* opnames[OP_COUNT] = {
  "MOVE","LOADK","LOADI","LOADNIL","LOADTRUE","LOADFALSE",
  "GETGLOBAL","SETGLOBAL","GETUPVAL","SETUPVAL",
  "GETFIELD","SETFIELD","GETTABLE","SETTABLE","SELF",
  "NEWLIST","LIST_APPEND","NEWTUPLE","NEWDICT","DICT_INSERT","SETDEF",
  "CLOSURE","CALL","CALL_LIST","RETURN","CLOSE",
  "ADD","SUB","MUL","DIV","IDIV","MOD","POW","NEG",
  "BAND","BOR","BXOR","SHL","SHR","BNOT","NOT","LEN",
  "CONCAT","IN",
  "ISEQ","ISNE","ISLT","ISLE","ISGT","ISGE","ISID",
  "JMP","JMPF","JMPT",
  "GETITER","FORITER",
  "RAISE","RERAISE",
  "YIELD","RESUMEVAL",
  "NEWSET","SET_INSERT",
  "SETKWDEF",
  "ISNONE",
  "TRYGETFIELD","TRYGETTABLE",
  "TAILCALL",
  "EXTEND",
  "TOSTR",
  "TOREPR",
  "FCMPLT", "FCMPLE", "FCMPGT", "FCMPGE", "FCMPEQ", "FCMPNE",
  "ADDI", "SUBI", "MULI", "IADDI", "ISUBI", "IMULI",
  "FORPREP", "FORLOOP",
  "ADD_II", "SUB_II", "MUL_II",
  "ADD_FF", "SUB_FF", "MUL_FF",
  "GETTABLE_LIST_I",
  "SETTABLE_LIST_I",
};
const char* op_name(Op op) { return op < OP_COUNT ? opnames[op] : "?"; }

// ---- 错误通道 ----
// 诊断：1 基第 line 行提取（去 \r\n；超长截断到 outcap-1）
bool pyl_diag_extract_line(const char* buf, uint32_t len, uint32_t line,
                           char* out, uint32_t outcap) {
  if (!buf || line == 0 || outcap == 0) return false;
  uint32_t cur = 1, i = 0;
  while (i < len && cur < line)
    if (buf[i++] == '\n') cur++;
  if (cur != line) return false;
  uint32_t w = 0;
  while (i < len && buf[i] != '\n' && buf[i] != '\r') {
    if (w + 1 < outcap) out[w++] = buf[i];
    i++;
  }
  out[w] = 0;
  return true;
}

// 自适应特化饱和状态（Proto::quick_state 每指令 1B；热命中路径不触碰，仅慢侧调用）：
// bits0-2 连续命中计数，bits3-5 去优化计数，bit6 饱和，bit7 最近类型（0=int/list-int,1=float）。
// 语义：泛型连续 N 次同类型成功才特化；特化失配转泛型并累计去优化；M 次后置饱和，永久泛型。
static constexpr uint8_t QS_HIT_MASK = 0x07u;
static constexpr uint8_t QS_DEOPT_SHIFT = 3u;
static constexpr uint8_t QS_DEOPT_MASK = 0x38u;
static constexpr uint8_t QS_SAT = 0x40u;
static constexpr uint8_t QS_KIND = 0x80u;
static constexpr uint8_t QS_HIT_THRESHOLD = 4u;
static constexpr uint8_t QS_DEOPT_THRESHOLD = 4u;
static PYL_MM_NOINLINE void quicken_maybe_specialize(VM& vm, Proto* p, uint32_t pcidx,
                                                     Instruction inst, Op spec_op, uint8_t kind) {
  if (!p || pcidx >= p->ncode) return;
  uint8_t* qs = p->quick_state;
  if (!qs) {
    qs = (uint8_t*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (size_t)p->ncode);
    if (!qs) return;  // 元数据 OOM：保持泛型，下次再试
    memset(qs, 0, (size_t)p->ncode);
    p->quick_state = qs;
    p->quick_cap = p->ncode;
  } else if (pcidx >= p->quick_cap) {
    return;
  }
  uint8_t st = qs[pcidx];
  if (st & QS_SAT) return;
  const uint8_t kbit = kind ? QS_KIND : 0u;
  uint8_t hit = st & QS_HIT_MASK;
  if ((st & QS_KIND) != kbit) hit = 0;  // 类型切换：重新累计连续命中
  if (hit < QS_HIT_MASK) ++hit;
  if (hit >= QS_HIT_THRESHOLD) {
    p->code[pcidx] = (Instruction)((inst & ~0x7Fu) | spec_op);
    hit = 0;  // 特化后失配回泛型需重新累计
  }
  qs[pcidx] = (uint8_t)((st & (QS_DEOPT_MASK | QS_SAT)) | kbit | hit);
}
static PYL_MM_NOINLINE void quicken_deopt(VM& vm, Proto* p, uint32_t pcidx,
                                          Instruction inst, Op generic_op) {
  if (p && pcidx < p->ncode)
    p->code[pcidx] = (Instruction)((inst & ~0x7Fu) | generic_op);
  if (!p) return;
  uint8_t* qs = p->quick_state;
  if (!qs || pcidx >= p->quick_cap) return;
  uint8_t st = qs[pcidx];
  uint8_t de = (st & QS_DEOPT_MASK) >> QS_DEOPT_SHIFT;
  if (de < 7) ++de;
  st = (uint8_t)((st & QS_KIND) | (de << QS_DEOPT_SHIFT));
  if (de >= QS_DEOPT_THRESHOLD) st |= QS_SAT;
  qs[pcidx] = st;  // hit 归零
}
static inline void quicken_try(VM& vm, Proto* p, uint32_t pcidx,
                               Instruction inst, Op spec_op, uint8_t kind) {
  if (p && p->quick_state && pcidx < p->quick_cap && (p->quick_state[pcidx] & QS_SAT)) return;
  quicken_maybe_specialize(vm, p, pcidx, inst, spec_op, kind);
}

// ---------------- 内联缓存（技术方案 §5.3） ----
// IC 指令白名单：与 ics_at 的调用点一一对应（GETGLOBAL/SETGLOBAL/GETFIELD/SETFIELD/
// GETTABLE/SETTABLE/SELF/CALL）。其余指令（MOVE/LOADI/算术/跳转…）不分配槽——
// 旧版按 ncode×48B 全量分配，绝大多数槽永远空置。
static inline bool ic_opcode(Op op) {
  switch (op) {
    case OP_GETGLOBAL: case OP_SETGLOBAL: case OP_GETFIELD: case OP_SETFIELD:
    case OP_GETTABLE: case OP_SETTABLE: case OP_SELF:
    case OP_GETTABLE_LIST_I: case OP_SETTABLE_LIST_I:
      return true;
    default: return false;
  }
}
// 侧表懒分配：pc→紧凑槽号映射（uint16 足够：单 Proto 的 IC 指令数远小于 65535）+ 紧凑槽数组。
static ICSlot* ics_alloc(VM& vm, Proto* p) {
  uint16_t* map = (uint16_t*)vm.alloc_fn(vm.alloc_ud, nullptr, 0,
                                         (size_t)p->ncode * sizeof(uint16_t));
  if (!map) return nullptr;
  uint32_t n = 0;
  for (uint32_t i = 0; i < p->ncode; i++) {
    // 紧凑槽号是 uint16；0xFFFF 是"非 IC"哨兵。超过 0xFFFE 个 IC 点时停用后续槽
    // （退化为无 IC），绝不能让 n 回绕到与已有槽别名。
    if (ic_opcode((Op)(p->code[i] & 0x7F)) && n < 0xFFFEu) map[i] = (uint16_t)n++;
    else map[i] = 0xFFFF;
  }
  ICSlot* t = nullptr;
  if (n) {
    t = (ICSlot*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (size_t)n * sizeof(ICSlot));
    if (!t) {
      vm.alloc_fn(vm.alloc_ud, map, 0, 0);
      return nullptr;
    }
    memset(t, 0, (size_t)n * sizeof(ICSlot));
  }
  p->ic_map = map;
  p->ic_n = n;
  p->ics = t;
  return t;
}
// 热路径保持精简（每条带 IC 的指令都取槽），冷路径拆出不内联。
// 对象键：key1 = 对象地址 | bit63。bit63 与"非实例 tt 指纹"（小整数）永久区分，避免
// 指纹撞上地址导致 kind2/4 在非实例上误命中并错误解引用。地址本身不稳定（搬迁/复用）：
// 年轻代键绑定 ic_young_epoch（minor 失效），老年代键绑定 ic_addr_epoch（仅 major 清扫失效），
// 命中路径零查表。
constexpr uintptr_t IC_PTR_BIT = (uintptr_t)1 << 63;
static inline void ic_fill(VM& vm, ICSlot* ic) {
  ic->valid = vm.ic_epoch;
  const bool k1_young = (ic->key1 & IC_PTR_BIT) &&
                        !mm::hb_is_old((const GCObject*)(ic->key1 & ~IC_PTR_BIT));
  const bool k2_young = (ic->kind == 10 || ic->kind == 11) && ic->key2 != 0 &&
                        !mm::hb_is_old((const GCObject*)ic->key2);
  if (k1_young || k2_young)
    ic->addr = (uint16_t)(0x8000u | vm.ic_young_epoch);
  else
    ic->addr = vm.ic_addr_epoch;
}
static inline uintptr_t ic_ptr_key(const GCObject* o) {
  return (uintptr_t)o | IC_PTR_BIT;
}
// shape 布局键：T_SHAPE 地址在清扫后可能被复用——由 addr 代际守卫；无 shape（未加过
// 属性的实例）改绑实例类型地址，避免所有此类实例共享 key1==0 而互相串味。
static inline uintptr_t ic_shape_key(const Instance* in) {
  return in->shape ? ic_ptr_key((const GCObject*)in->shape)
                   : ic_ptr_key((const GCObject*)in->type);
}
static __attribute__((always_inline)) inline ICSlot* ics_at(VM& vm, Proto* p, uint32_t pcidx) {
  if (!p->ic_map && !ics_alloc(vm, p)) {
    vm.ic_scratch = ICSlot{};
    return &vm.ic_scratch;
  }
  if (__builtin_expect(pcidx >= p->ncode, 0)) {  // crafted 字节码防御
    vm.ic_scratch = ICSlot{};
    return &vm.ic_scratch;
  }
  uint16_t s = p->ic_map[pcidx];
  if (s >= p->ic_n) {  // 非 IC 指令（不应到达；哑槽恒未命中）
    vm.ic_scratch = ICSlot{};
    return &vm.ic_scratch;
  }
  return &p->ics[s];
}

// ---------------- raise-from：异常因果链 ----
// 隐式 __context__ 判据 = pc ∈ [tb->handler, tb->hend)：子句体仅经 unwind 落入（静态不可达跳过）→ 区间内 ⟺ 该 try 的 except 正在处理异常（异常值常驻R[tb->depth]）。顶帧 pc = saved_pc-1（分发循环每指令刷新——与 unwind_find 的fault 同口径，恒新鲜）；native 溢出场景（pyl_error）顶帧 saved_pc 即发起调用的指令，在区间内则正确归属。嵌套 try 取 depth 最大者（内层异常槽水位恒更高）。旧 .plc hend=0 → 区间空恒不命中（安全退化，无隐式链）。
static Value find_active_exc(VM& vm) {
  for (CallInfo* ci = vm.co->ci; ci && ci != &vm.co->base_ci; ci = ci->prev) {
    Proto* p = ci->proto;
    if (!p || !p->tryb || ci->saved_pc <= p->code) continue;
    uint32_t pc = (uint32_t)(ci->saved_pc - p->code) - 1;
    Value hit = VAL_NONE;
    bool found = false;
    uint8_t best = 0;
    for (uint32_t t = 0; t < p->ntry; t++) {
      TryBlock* tb = &p->tryb[t];
      if (!tb->hend) continue;
      if (pc >= tb->handler && pc < tb->hend && (!found || tb->depth >= best)) {
        found = true;
        best = tb->depth;
        hit = ci->base[tb->depth];
      }
    }
    if (found) return hit;
  }
  return VAL_NONE;
}
// 异常属性挂接（仅异常路径执行，窗口无安全点——同 pyl_make_exc 形态）
static void exc_link(VM& vm, Value exc, const char* key, Value val) {
  Instance* in = (Instance*)v_ptr(exc);
  // shape 快速模式：先物化（args 等槽值并入字典），再挂属性；不可只建空 attrs
  pyl_inst_materialize(vm, exc);
  // 键是驻留串：generic attrs 也只走 str 键直接探测，避免用户 __hash__/__eq__ 重入。
  dict_set_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, key), val);
}
static bool exc_linked(VM& vm, Value exc, const char* key) {
  Value d;
  return pyl_inst_attr_get_internal(vm, exc, pyl_str_c(vm, key), &d);
}
// PEP 479：StopIteration 逃出生成器/协程帧 → RuntimeError（原异常挂 __cause__/__context__）。
// 旧版内联 resume 直接原样上抛，而 list() 走 pyl_resume 时又被 pyl_iternext 当耗尽吞掉——两条消费路径行为不一致。
static Value gen_stopiter_to_runtime(VM& vm, Value exc) {
  if (!exc_is(vm, exc, EXC_STOPITER)) return exc;
  Value re = pyl_make_exc(vm, EXC_RUNTIME, "generator raised StopIteration");
  exc_link(vm, re, "__cause__", exc);
  exc_link(vm, re, "__context__", exc);
  return re;
}

void pyl_prepare_throw(VM& vm, Value exc) {
  vm.err = exc;
  vm.err_pending = 1;
  // 隐式 __context__：exc_linked/exc_link 可经用户 __setattr__ 重入并搬迁异常实例——
  // vm.err 是根，每步之后从根槽重载（审计-11 M5）。
  Value excv = vm.err;
  if (!(v_is_ptr(vm.mem_err) && excv == vm.mem_err) &&
      v_is_ptr(excv) && v_ptr(excv)->tt == T_INSTANCE &&
      !exc_linked(vm, excv, "__context__")) {
    Value ctx = find_active_exc(vm);
    excv = vm.err;
    if (ctx != VAL_NONE && ctx != excv) exc_link(vm, excv, "__context__", ctx);
  }
}
[[noreturn]] void pyl_throw(VM& vm, Value exc) {
  vm.throw_count++;
  pyl_prepare_throw(vm, exc);
#ifdef PYL_VM_TRACE
  {
    char tb[96];
    int tn = snprintf(tb, sizeof(tb), "[throw] err_pending=%d\n", (int)vm.err_pending);
    if (tn > 0) _write(2, tb, (unsigned)tn);
  }
#endif
  throw PylThrown{};
}

// 非抛出投递（ABI v9 预备）：登记 pending + 隐式 __context__ 链，不清理 StrBuf、不抛。
// 供 C 插件边界使用：C 帧必须正常返回，由 ext_trampoline/hook 分发点在 C++ 侧重抛。
void pyl_set_pending_error(VM& vm, Value exc) {
  vm.err = exc;
  vm.err_pending = 1;
  Value excv = vm.err;
  if (!(v_is_ptr(vm.mem_err) && excv == vm.mem_err) &&
      v_is_ptr(excv) && v_ptr(excv)->tt == T_INSTANCE &&
      !exc_linked(vm, excv, "__context__")) {
    Value ctx = find_active_exc(vm);
    excv = vm.err;
    if (ctx != VAL_NONE && ctx != excv) exc_link(vm, excv, "__context__", ctx);
  }
}

// 预置 MemoryError 单例直抛：零分配——硬 OOM 下不再因异常对象建不出来而 abort，脚本可 except。
[[noreturn]] void pyl_throw_oom(VM& vm, size_t size) {
  if (!v_is_ptr(vm.mem_err)) {
    if (vm.gc.oom) {
      fprintf(stderr, "pylua: out of memory (%llu bytes) — aborting\n", (unsigned long long)size);
      abort();
    }
    vm.gc.oom = 1;
    pyl_error(vm, EXC_MEMORY, "out of memory (%llu bytes)", (unsigned long long)size);
  }
  vm.oom_size = size;
  pyl_throw(vm, vm.mem_err);
}

Value pyl_make_exc(VM& vm, ExcKind kind, const char* msg) {
  Type* t = vm.exc_types[kind];
  if (!t) {
    fprintf(stderr, "pylua internal: exception class #%d not initialized\n%s\n", (int)kind, msg);
    fflush(stderr);
    abort();
  }
  Instance* in = (Instance*)gc_alloc(vm, T_INSTANCE, sizeof(Instance));
  in->type = t;
  in->attrs_version = 0;
  in->attrs = nullptr;
  in->attrs = pyl_new_dict(vm);
  // 异常实例可能以 OLD 出生（GCS_SWEEP/禁搬窗）：attrs 为 young 字典时必须入记忆集
  gc_barrier(vm, (GCObject*)in, v_ptrv(in->attrs));
  Value m = v_ptrv(pyl_str_new(vm, msg, (uint32_t)strlen(msg), false));
  Value at = v_ptrv(pyl_new_tuple(vm, &m, 1));
  dict_set_str(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "args"), at);
  vm.gc.oom = 0;  // P1-1：异常构造成功——恢复正常 OOM 处理（失败分支见 gc_alloc）
  return v_ptrv(in);
}

[[noreturn]] void pyl_throw_system_exit(VM& vm, Value* args, uint32_t nargs) {
  Type* t = vm.exc_types[EXC_SYSTEMEXIT];
  if (t) {
    Value exc = pyl_call(vm, v_ptrv(t), args, nargs);
    pyl_throw(vm, exc);
  }
  // 裸 VM（prelude 未运行）：保持旧行为，进程级硬退出
  int64_t code = 0;
  if (nargs && args) v_as_int64(vm, args[0], &code);
  exit((int)code);
}

[[noreturn]] void pyl_error(VM& vm, ExcKind kind, const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  if (n < 0) n = 0;
  if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
  pyl_throw(vm, pyl_make_exc(vm, kind, buf));
}

// OSError 带 errno 抛出。
[[noreturn]] void pyl_os_error(VM& vm, int eno, Str* filename) {
  ExcKind kind = EXC_IO;
  switch (eno) {
    case ENOENT: kind = EXC_FILENOTFOUND; break;
    case EEXIST: kind = EXC_FILEEXISTS; break;
    case EACCES: case EPERM: kind = EXC_PERMISSION; break;
    case EINTR: kind = EXC_INTERRUPT; break;
    case EISDIR: kind = EXC_ISADIR; break;
    case ENOTDIR: kind = EXC_NOTADIR; break;
    case ECHILD: kind = EXC_CHILDPROCESS; break;
    case ESRCH: kind = EXC_PROCESSLOOKUP; break;
    case EPIPE: kind = EXC_BROKENPIPE; break;
    case ECONNRESET: kind = EXC_CONNRESET; break;
    case ECONNABORTED: kind = EXC_CONNABORTED; break;
    case ECONNREFUSED: kind = EXC_CONNREFUSED; break;
    case EAGAIN:  // EWOULDBLOCK==EAGAIN（Win CRT / POSIX 同值——不可重复 case）
    case EALREADY: case EINPROGRESS: kind = EXC_BLOCKINGIO; break;
    case ETIMEDOUT: kind = EXC_TIMEOUT; break;
    default: break;  // 其余 errno 落 OSError 基类（CPython errnomap 未命中同型）
  }
  Type* t = vm.exc_types[kind];
  if (!t) {  // exc_types 缺项 = fail-fast（prelude 漏定义同款处置）
    fprintf(stderr, "pylua internal: exception class #%d not initialized\n", (int)kind);
    fflush(stderr);
    abort();
  }
  const char* stext = strerror(eno);
  Instance* in = (Instance*)gc_alloc(vm, T_INSTANCE, sizeof(Instance));
  in->type = t;
  in->attrs_version = 0;
  in->attrs = nullptr;
  in->attrs = pyl_new_dict(vm);
  gc_barrier(vm, (GCObject*)in, v_ptrv(in->attrs));  // OLD 实例 → 幼年 attrs（同 pyl_make_exc）
  Value serr = v_ptrv(pyl_str_new(vm, stext, (uint32_t)strlen(stext), false));
  Value ev[2] = {pyl_int(vm, eno), serr};
  Value at = v_ptrv(pyl_new_tuple(vm, ev, 2));
  dict_set_str(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "args"), at);
  dict_set_str(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "errno"), pyl_int(vm, eno));
  dict_set_str(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "strerror"), serr);
  if (filename) dict_set_str(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "filename"), v_ptrv(filename));
  vm.gc.oom = 0;  // P1-1：异常构造成功——恢复正常 OOM 处理（同 pyl_make_exc）
  pyl_throw(vm, v_ptrv(in));
}

static void chk_def(VM& vm, Value v) {
  if (v == VAL_UNDEF) pyl_error(vm, EXC_NAME, "local variable referenced before assignment");
}

// ---- 算术（Python 语义：/ 恒 float、// 地板除、% 符号随除数） ----
static const char* arith_name(Op op) {
  switch (op) {
    case OP_ADD: return "+"; case OP_SUB: return "-"; case OP_MUL: return "*";
    case OP_DIV: return "/"; case OP_IDIV: return "//"; case OP_MOD: return "%";
    case OP_POW: return "**";
    case OP_BAND: return "&"; case OP_BOR: return "|"; case OP_BXOR: return "^";
    case OP_SHL: return "<<"; case OP_SHR: return ">>";
    default: return "?";
  }
}

static Value dunder_arith(VM& vm, Op op, Value a, Value b) {
  static const Rid lrids[] = {RID_ADD, RID_SUB, RID_MUL, RID_TRUEDIV, RID_FLOORDIV,
                              RID_MOD, RID_POW,
                              RID_BAND, RID_BOR, RID_BXOR, RID_LSHIFT, RID_RSHIFT};
  static const Rid rrids[] = {RID_RADD, RID_RSUB, RID_RMUL, RID_RTRUEDIV, RID_RFLOORDIV,
                              RID_RMOD, RID_RPOW,
                              RID_RAND, RID_ROR, RID_RXOR, RID_RLSHIFT, RID_RRSHIFT};
  int idx = -1;
  switch (op) {
    case OP_ADD: idx = 0; break; case OP_SUB: idx = 1; break; case OP_MUL: idx = 2; break;
    case OP_DIV: idx = 3; break; case OP_IDIV: idx = 4; break; case OP_MOD: idx = 5; break;
    case OP_POW: idx = 6; break;
    case OP_BAND: idx = 7; break; case OP_BOR: idx = 8; break; case OP_BXOR: idx = 9; break;
    case OP_SHL: idx = 10; break; case OP_SHR: idx = 11; break;
    default: break;
  }
  if (idx < 0) return VAL_UNDEF;
  ReentryGuard reentry_guard(vm, "dunder_arith");
  // 重入窗口：下列 pyl_call 会执行脚本 __add__/__radd__…，闭包可改写捕获的局部（也就是
  // 调用方持有 a/b 的栈槽）并触发 GC。a/b 只作为 C 局部继续使用，必须在整个回落链上钉住。
  Root<Value> pa(RootLocalTag{}, vm, a), pb(RootLocalTag{}, vm, b);
  Value args[2] = {a, b};
  // NotImplemented 回落：dunder 返回 NotImplemented = 本侧未实现——继续试对侧反射，而非把单例当结果。
  if (v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE) {
    Value f = type_find_attr(vm, ((Instance*)v_ptr(a))->type, pyl_rstr(vm, lrids[idx]));
    if (f != VAL_UNDEF) {
      args[0] = a; args[1] = b;  // Root<Value> 已把 a/b 更新到本轮地址
      Value r = pyl_call(vm, f, args, 2);
      if (!v_is_notimpl(vm, r)) return r;
    }
  }
  if (v_is_ptr(b) && v_ptr(b)->tt == T_INSTANCE) {
    Value f = type_find_attr(vm, ((Instance*)v_ptr(b))->type, pyl_rstr(vm, rrids[idx]));
    if (f != VAL_UNDEF) { Value rargs[2] = {b, a}; Value r = pyl_call(vm, f, rargs, 2); if (!v_is_notimpl(vm, r)) return r; }
  }
  // 类对象操作符，两层（CPython：C | x 调的是 type(C) 上的 __or__——元类优先于一切）
  auto meta_op = [&](Value cls_v, Rid opname, Value* call_args) -> Value {
    Type* c = (Type*)v_ptr(cls_v);
    Type* meta = c->meta ? c->meta : vm.prim_types[PK_TYPE];
    if (meta == vm.prim_types[PK_TYPE]) return VAL_UNDEF;
    Value f = type_find_attr(vm, meta, pyl_rstr(vm, opname));
    if (!(v_is_ptr(f) && (v_ptr(f)->tt == T_FUNCTION || v_ptr(f)->tt == T_NATIVE))) return VAL_UNDEF;
    Value r = pyl_call(vm, f, call_args, 2);
    return v_is_notimpl(vm, r) ? VAL_UNDEF : r;
  };
  if (v_is_ptr(a) && v_ptr(a)->tt == T_TYPE) {
    args[0] = a; args[1] = b;
    Value r = meta_op(a, lrids[idx], args);
    if (r != VAL_UNDEF) return r;
  }
  if (v_is_ptr(b) && v_ptr(b)->tt == T_TYPE) {
    Value rargs[2] = {b, a};
    Value r = meta_op(b, rrids[idx], rargs);
    if (r != VAL_UNDEF) return r;
  }
  if (v_is_ptr(a) && v_ptr(a)->tt == T_TYPE) {
    Value f = type_find_attr(vm, (Type*)v_ptr(a), pyl_rstr(vm, lrids[idx]));
    if (f != VAL_UNDEF) {
      args[0] = a; args[1] = b;
      Value r = pyl_call(vm, f, args, 2);
      if (!v_is_notimpl(vm, r)) return r;
    }
  }
  if (v_is_ptr(b) && v_ptr(b)->tt == T_TYPE) {
    Value f = type_find_attr(vm, (Type*)v_ptr(b), pyl_rstr(vm, rrids[idx]));
    if (f != VAL_UNDEF) { Value rargs[2] = {b, a}; Value r = pyl_call(vm, f, rargs, 2); if (!v_is_notimpl(vm, r)) return r; }
  }
  return VAL_UNDEF;
}

// ================= v0.12 #2：原位增强赋值（k=1 算术指令） =================
// 内建容器原位族（CPython list/set/dict/bytearray 语义：原位修改、返回 self——id 不变、别名可见）
static void inplace_list_iadd(VM& vm, Value a, Value b) {
  Root<Value> pa(vm, a);
  auto L = [&]() -> List* { return (List*)v_ptr(pa.get()); };
  // 源是 list/tuple（精确类型，无用户代码）：一次预留 + memcpy（list_extend_bulk 带写屏障）——2026-11-28 批次5A-A10②。
  if (v_is_ptr(b) && (v_ptr(b)->tt == T_LIST || v_ptr(b)->tt == T_TUPLE)) {
    list_extend_bulk(vm, L(), b);
    return;
  }
  // 物化吸收（防 l += l 自吸收：直接迭代源会在 push 扩容中悬挂/越读新元素成环）
  Root<List> tmp(vm, pyl_new_list(vm));
  Value it = pyl_getiter(vm, b);
  Root<Value> pi(vm, it);
  Value v;
  while (true) {
    if (!pyl_iternext(vm, pi.get(), &v)) break;
    list_push(vm, tmp, v);
  }
  for (uint32_t i = 0; i < tmp->size; i++) list_push(vm, L(), tmp->items[i]);  // 迭代期可能搬迁目标
}
static void inplace_list_imul(VM& vm, Value a, Value b) {
  Root<Value> pa(vm, a);
  auto L = [&]() -> List* { return (List*)v_ptr(pa.get()); };
  int64_t n;
  if (!v_as_int64(vm, b, &n))
    pyl_error(vm, EXC_TYPE, "can't multiply sequence by non-int of type '%s'",
              pyl_type_name(vm, b));
  List* l = L();  // 转换可调 __index__ → 可能搬迁
  if (n <= 0) { l->size = 0; return; }  // 0/负：清空（原位）
  if (l->size == 0) return;             // 空表乘任意大数仍为空（避免 10**18 空转挂死）
  if ((double)l->size * (double)n > 1.0e8)
    pyl_error(vm, EXC_OVERFLOW, "sequence repeat too large");
  uint32_t orig = l->size;
  // 一次预留 + 自前缀倍增拷贝：复制的是表内已有的引用——不产生新的 (持有者, 子对象) 边，分代记忆集与三色不变式的登记状态不变，免写屏障
  uint32_t total = orig * (uint32_t)n;
  list_reserve(vm, l, total);
  while (l->size < total) {
    uint32_t chunk = l->size < total - l->size ? l->size : total - l->size;
    memcpy(l->items + l->size, l->items, (size_t)chunk * sizeof(Value));
    l->size += chunk;
  }
  gc_barrier_holder(vm, (GCObject*)l);  // 自前缀复制把幼年子对象写入新块：全块标脏
}
static void inplace_bytearray_iadd(VM& vm, ByteArray* ba, Value b) {
  if (v_is_byteslike(b)) {              // bytes/bytearray：直拷
    uint32_t n = v_bl_len(b);
    if (ba->exports && n)  // 本轮：导出期禁变长（+= 空段放行——CPython ba += b'' 同）
      bytearray_check_resize(vm, ba);
    if ((uint64_t)ba->size + n > 0x7FFFFFFFu)  // uint32 相加回绕后 reserve 不扩容、memcpy 越界
      pyl_error(vm, EXC_MEMORY, "bytearray too large");
    bytearray_reserve(vm, ba, ba->size + n);
    // 源指针必须在 reserve 之后取
    if (n) memcpy(ba->data + ba->size, v_bl_data(b), n);
    ba->size += n;
    return;
  }
  pyl_error(vm, EXC_TYPE, "can't concat %s to bytearray", pyl_type_name(vm, b));
}
static void inplace_set_ior(VM& vm, Value a, Value b) {
  Root<Value> pa(vm, a);
  IterGuard ig(vm, b);
  Value v;
  while (true) {
    if (!ig.next(&v)) break;
    set_add(vm, ::pyl::root_arg(vm, (Set*)v_ptr(pa.get())), v);  // __next__/hash/eq 可能搬迁接收者
  }
}
// 交/差/对称差：物化参数为临时 set 再对本集删留。回调（iternext/hash/eq）期间
// Set/List 都可能被搬迁：本函数所有对象指针一律每次从作用域根槽重取。
static void inplace_set_binop(VM& vm, Value a, Value b, int mode) {  // 0=& 1=- 2=^
  RootScope scope(vm);
  RootScope::Slot sr = scope.slot(a);
  auto S = [&]() -> Set* { return (Set*)v_ptr(scope.get(sr)); };
  Set* o = pyl_new_set(vm, false);
  RootScope::Slot so = scope.slot(v_ptrv(o));
  auto O = [&]() -> Set* { return (Set*)v_ptr(scope.get(so)); };
  {
    IterGuard ig(vm, b);
    Value v;
    while (true) {
      if (!ig.next(&v)) break;
      set_add(vm, ::pyl::root_arg(vm, O()), v);
    }
  }
  if (mode != 2) {
    // 快照遍历后删除——原"边删边迭代"下 dict_del 触发 rehash 压缩（dead>elive&&dead>8）会重排 entries
    List* snap = pyl_new_list(vm);
    RootScope::Slot ssnap = scope.slot(v_ptrv(snap));
    auto SN = [&]() -> List* { return (List*)v_ptr(scope.get(ssnap)); };
    {
      Set* s = S();
      for (uint32_t i = 0; i < s->items->esize; i++) {
        Value k = s->items->entries[i].k;
        if (k != VAL_UNDEF) list_push(vm, SN(), k);
      }
    }
    for (uint32_t i = 0; ; i++) {
      List* sn = SN();
      if (i >= sn->size) break;
      Root<Value> pk(vm, sn->items[i]);  // k 可为 tuple 等可搬对象：hash/eq 重入后须从槽重取
      bool in = set_has(vm, ::pyl::root_arg(vm, O()), pk.get());  // hash/eq 可能搬迁 s/o
      bool del = (mode == 0 && !in) || (mode == 1 && in);
      if (del) dict_del(vm, ::pyl::root_arg(vm, S()->items), pk.get());
    }
    return;
  }
  // ^（对称差）：基于原态两轮收集（s 独有 / o 独有）→ 清空 → 灌回（原"删后补入"会把已删项从 o 拉回——对称差语义错）
  {
    List* keep = pyl_new_list(vm);
    RootScope::Slot skeep = scope.slot(v_ptrv(keep));
    auto KP = [&]() -> List* { return (List*)v_ptr(scope.get(skeep)); };
    List* add = pyl_new_list(vm);
    RootScope::Slot sadd = scope.slot(v_ptrv(add));
    auto AD = [&]() -> List* { return (List*)v_ptr(scope.get(sadd)); };
    Root<Value> pk(vm, VAL_NONE);
    for (uint32_t i = 0; ; i++) {
      Set* s = S();
      if (i >= s->items->esize || !s->items->entries) break;
      Value k = s->items->entries[i].k;
      if (k == VAL_UNDEF) continue;
      pk.rebind(k);
      if (!set_has(vm, ::pyl::root_arg(vm, O()), k)) list_push(vm, KP(), pk.get());
    }
    for (uint32_t i = 0; ; i++) {
      Set* oo = O();
      if (i >= oo->items->esize || !oo->items->entries) break;
      Value k = oo->items->entries[i].k;
      if (k == VAL_UNDEF) continue;
      pk.rebind(k);
      Value dummy;
      if (!dict_get(vm, ::pyl::root_arg(vm, S()->items), k, &dummy)) list_push(vm, AD(), pk.get());
    }
    // 清空原集（先快照键）
    List* snap = pyl_new_list(vm);
    RootScope::Slot ssnap = scope.slot(v_ptrv(snap));
    auto SN = [&]() -> List* { return (List*)v_ptr(scope.get(ssnap)); };
    {
      Set* s = S();
      for (uint32_t i = 0; i < s->items->esize; i++) {
        Value k = s->items->entries[i].k;
        if (k != VAL_UNDEF) list_push(vm, SN(), k);
      }
    }
    for (uint32_t i = 0; ; i++) {
      List* sn = SN();
      if (i >= sn->size) break;
      dict_del(vm, ::pyl::root_arg(vm, S()->items), sn->items[i]);
    }
    for (uint32_t i = 0; ; i++) {
      List* kp = KP();
      if (i >= kp->size) break;
      set_add(vm, ::pyl::root_arg(vm, S()), kp->items[i]);
    }
    for (uint32_t i = 0; ; i++) {
      List* ad = AD();
      if (i >= ad->size) break;
      set_add(vm, ::pyl::root_arg(vm, S()), ad->items[i]);
    }
  }
}
static void inplace_dict_ior(VM& vm, Value a, Value b) {
  RootScope scope(vm);
  RootScope::Slot sd = scope.slot(a);
  RootScope::Slot sb = scope.slot(b);
  auto D = [&]() -> Dict* { return (Dict*)v_ptr(scope.get(sd)); };
  auto B = [&]() { return scope.get(sb); };
  // mappingproxy（类 __dict__ 视图）是映射：按底层字典（视图留在调用方的操作数槽上保活）
  if (v_is_ptr(B()) && v_ptr(B())->tt == T_MAPPINGPROXY)
    scope.set(sb, v_ptrv(((MappingProxy*)v_ptr(B()))->d));
  // dict 子类实例同上，按载荷（实例留在调用方的操作数槽上保活）
  if (v_is_ptr(B()) && v_ptr(B())->tt == T_INSTANCE) {
    Instance* ib = (Instance*)v_ptr(B());
    Value bpl = inst_payload(ib);
    if (bpl != VAL_UNDEF && ib->type->payload_kind == PK_DICT) scope.set(sb, bpl);
  }
  if (v_is_ptr(B()) && v_ptr(B())->tt == T_DICT) {   // mapping：逐键覆写
    IterGuard ig(vm, B());
    Root<Value> pv(vm, VAL_NONE);
    Value k;
    while (true) {
      if (!ig.next(&k)) break;
      Value v;
      if (!dict_get(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(B())), k, &v)) continue;  // 键 hash/eq 可能搬迁两端
      pv.rebind(v);
      dict_set(vm, ::pyl::root_arg(vm, D()), ig.pelem.get(), pv.get());
    }
    return;
  }
  IterGuard ig(vm, B());                           // (k, v) 对迭代
  Value pair;
  while (true) {
    if (!ig.next(&pair)) break;
    if (!(v_is_ptr(pair) && v_ptr(pair)->tt == T_TUPLE &&
          ((Tuple*)v_ptr(pair))->len == 2))
      pyl_error(vm, EXC_TYPE, "dict update sequence elements must be (key, value) pairs");
    Tuple* t = (Tuple*)v_ptr(pair);
    dict_set(vm, ::pyl::root_arg(vm, D()), t->items[0], t->items[1]);
  }
}
static Rid iop_rid(Op op) {
  switch (op) {
    case OP_ADD: return RID_IADD; case OP_SUB: return RID_ISUB;
    case OP_MUL: return RID_IMUL; case OP_DIV: return RID_ITRUEDIV;
    case OP_IDIV: return RID_IFLOORDIV; case OP_MOD: return RID_IMOD;
    case OP_POW: return RID_IPOW;
    case OP_BAND: return RID_IAND; case OP_BOR: return RID_IOR;
    case OP_BXOR: return RID_IXOR; case OP_SHL: return RID_ILSHIFT;
    case OP_SHR: return RID_IRSHIFT;
    default: return RID_COUNT;  // 无对应（调用方判 RID_COUNT）
  }
}
Value pyl_arith_inplace(VM& vm, Op op, Value a, Value b) {
  if (v_is_ptr(a)) {
    // 原位族的迭代/哈希/__iXxx__ 都会重入脚本：a（接收者）与 b 的寄存器槽可能被闭包改写。
    // 整段分支持续用裸 o/l/s/d/in 解引用，必须在入口钉住两个操作数（含递归处理 payload 的路径）。
    Root<Value> pa(vm, a), pb(vm, b);
    GCObject* o = v_ptr(a);
    switch (op) {
      case OP_ADD:
        if (o->tt == T_LIST) { inplace_list_iadd(vm, a, b); return pa.get(); }
        if (o->tt == T_BYTEARRAY) { inplace_bytearray_iadd(vm, (ByteArray*)o, b); return a; }
        break;
      case OP_MUL:
        if (o->tt == T_LIST) { inplace_list_imul(vm, a, b); return pa.get(); }
        if (o->tt == T_BYTEARRAY) {
          ByteArray* ba = (ByteArray*)o;
          int64_t n;
          if (!v_as_int64(vm, b, &n)) break;
          uint32_t oldsz = ba->size;
          if (n <= 0 || oldsz == 0) {
            if (oldsz != 0) {
              bytearray_check_resize(vm, ba);
              ba->size = 0;
            }
            return a;
          }
          if (n == 1) return a;
          if ((uint64_t)n > 0x7FFFFFFFull / (uint64_t)oldsz)
            pyl_error(vm, EXC_OVERFLOW, "bytearray repeat overflow");
          uint32_t total = (uint32_t)((uint64_t)n * (uint64_t)oldsz);
          bytearray_check_resize(vm, ba);
          bytearray_reserve(vm, ba, total);
          uint32_t filled = oldsz;
          while (filled < total) {
            uint32_t chunk = (total - filled < filled) ? (total - filled) : filled;
            memcpy(ba->data + filled, ba->data, chunk);
            filled += chunk;
          }
          ba->size = total;
          return a;
        }
        break;
      case OP_BOR:
        if (o->tt == T_SET) {
          if (((Set*)o)->frozen) break;
          inplace_set_ior(vm, a, b); return pa.get();
        }
        if (o->tt == T_DICT) { inplace_dict_ior(vm, a, b); return pa.get(); }
        break;
      case OP_BAND:
        if (o->tt == T_SET && !((Set*)o)->frozen) { inplace_set_binop(vm, a, b, 0); return pa.get(); }
        break;
      case OP_SUB:
        if (o->tt == T_SET && !((Set*)o)->frozen) { inplace_set_binop(vm, a, b, 1); return pa.get(); }
        break;
      case OP_BXOR:
        if (o->tt == T_SET && !((Set*)o)->frozen) { inplace_set_binop(vm, a, b, 2); return pa.get(); }
        break;
      default: break;
    }
    if (o->tt == T_INSTANCE) {
      // 内建载荷：类 MRO 上没有脚本定义的 __iXxx__时
      Instance* in = (Instance*)o;
      Value pl = inst_payload(in);
      if (pl != VAL_UNDEF) {
        Rid r0 = iop_rid(op);
        Value f0 = r0 == RID_COUNT ? VAL_UNDEF : type_find_attr(vm, in->type, pyl_rstr(vm, r0));
        if (!(v_is_ptr(f0) && v_ptr(f0)->tt == T_FUNCTION)) {
          Value bp = b;
          if (v_is_ptr(b) && v_ptr(b)->tt == T_INSTANCE) {
            Instance* ib = (Instance*)v_ptr(b);
            Value bpl = inst_payload(ib);
            if (bpl != VAL_UNDEF && ib->type->payload_kind == in->type->payload_kind) bp = bpl;
          }
          Value r = pyl_arith_inplace(vm, op, pl, bp);
          return r == inst_payload((Instance*)v_ptr(pa.get())) ? pa.get() : r;
        }
      }
    }
    if (o->tt == T_INSTANCE) {          // __iXxx__ 优先（CPython 语义：返回值即新绑定）
      Rid ir = iop_rid(op);
      if (ir != RID_COUNT) {
        Root<Value> lpa(RootLocalTag{}, vm, a), lpb(RootLocalTag{}, vm, b);
        Value f = type_find_attr(vm, ((Instance*)o)->type, pyl_rstr(vm, ir));
        if (f != VAL_UNDEF && v_is_ptr(f)) {
          Value args[2] = {a, b};
          Value r = pyl_call(vm, f, args, 2);
          if (!v_is_notimpl(vm, r)) return r;  // NotImplemented：回落普通二元运算（CPython 同）
        }
      }
    }
  }
  return pyl_arith(vm, op, a, b);       // 回落：数值/不可变（str/bytes/tuple）重绑
}

static Value seq_repeat(VM& vm, Value a, int64_t n) {
  GCObject* o = v_ptr(a);
  constexpr uint64_t LIMIT = 0x3FFFFFFFull;
  uint64_t len;
  switch (o->tt) {
    case T_BYTES: case T_BYTEARRAY: len = v_bl_len(a); break;
    case T_STR: len = ((Str*)o)->len; break;
    case T_U32STR: len = ((U32Str*)o)->len; break;
    case T_LIST: len = ((List*)o)->size; break;
    case T_TUPLE: len = ((Tuple*)o)->len; break;
    default: return VAL_UNDEF;
  }
  if (n <= 0 || len == 0) n = 0;
  else if (len > LIMIT / (uint64_t)n)
    pyl_error(vm, EXC_OVERFLOW, "%s repeat too large", pyl_type_name(vm, a));
  const uint64_t total = len * (uint64_t)n;  // 此时 len * n ≤ LIMIT
  switch (o->tt) {
    case T_BYTES: {
      Bytes* out = (Bytes*)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (size_t)total);
      for (uint64_t off = 0; off < (uint64_t)n; off++)
        memcpy(out->data + off * len, v_bl_data(a), (size_t)len);
      out->len = (uint32_t)total;
      out->hash = 0;
      return v_ptrv(out);
    }
    case T_BYTEARRAY: {
      ByteArray* out = pyl_new_bytearray(vm, nullptr, 0);
      if (n) {
        bytearray_reserve(vm, out, (uint32_t)total);
        for (uint64_t off = 0; off < (uint64_t)n; off++)
          memcpy(out->data + off * len, v_bl_data(a), (size_t)len);
        out->size = (uint32_t)total;
      }
      return v_ptrv(out);
    }
    case T_STR: {
      Str* s = (Str*)o;
      StrBuf sb;
      sb.init();
      SbGuard sbg(vm, sb);       // P1-2：OOM/非 PylThrown 异常出口都摘链并释放
      sb.need(vm, (uint32_t)total);  // 最终长度已知：一次预置，免逐次 put 扩容
      for (int64_t i = 0; i < n; i++) sb.put(vm, s->data, s->len);
      return v_ptrv(sb.finish(vm, false));
    }
    case T_U32STR:  // 总量界检在 repeat 内
      return v_ptrv(pyl_u32str_repeat(vm, (U32Str*)o, n));
    case T_LIST: {
      List* l = (List*)o;
      List* tmp = pyl_new_list(vm);
      if (total) {
        list_reserve(vm, tmp, (uint32_t)total);
        memcpy(tmp->items, l->items, (size_t)len * sizeof(Value));
        tmp->size = (uint32_t)len;
        while (tmp->size < total) {  // 自前缀倍增：只读已写好的 [0, size)，写到 [size, …)
          uint64_t chunk = tmp->size < total - tmp->size ? tmp->size : total - tmp->size;
          memcpy(tmp->items + tmp->size, tmp->items, (size_t)chunk * sizeof(Value));
          tmp->size += (uint32_t)chunk;
        }
        // 产物可能非 young 出生（PROPAGATE 期/清扫期/禁搬/超大）：批量拷贝后统一补屏障
        if (!gc_is_young_object(vm, (GCObject*)tmp))
          for (uint32_t i = 0; i < tmp->size; i++)
            gc_barrier(vm, (GCObject*)tmp, tmp->items[i]);
      }
      return v_ptrv(tmp);
    }
    case T_TUPLE: {
      // 直接建结果元组（原经临时 list 逐元素 push 再拷入元组）；倍增拷贝同上
      Tuple* t = (Tuple*)o;
      Tuple* out = (Tuple*)gc_alloc(vm, T_TUPLE, sizeof(Tuple) + (size_t)total * sizeof(Value));
      out->len = (uint32_t)total;
      out->hash_ok = 0;
      out->hash = 0;
      if (total) {
        memcpy(out->items, t->items, (size_t)len * sizeof(Value));
        uint64_t sz = len;
        while (sz < total) {
          uint64_t chunk = sz < total - sz ? sz : total - sz;
          memcpy(out->items + sz, out->items, (size_t)chunk * sizeof(Value));
          sz += chunk;
        }
        if (!gc_is_young_object(vm, (GCObject*)out))
          for (uint32_t i = 0; i < out->len; i++)
            gc_barrier(vm, (GCObject*)out, out->items[i]);
      }
      return v_ptrv(out);
    }
    default: return VAL_UNDEF;
  }
}

Value pyl_arith(VM& vm, Op op, Value a, Value b) {
  chk_def(vm, a); chk_def(vm, b);
  // "fmt % args"：printf 风格格式化（Python % 运算符）
  if (op == OP_MOD && v_is_ptr(a) && v_ptr(a)->tt == T_STR)
    return v_ptrv(str_percent_format(vm, (Str*)v_ptr(a), b));
  // u32str % args：与 str 同规则格式化，产物提升回 u32str。
  if (op == OP_MOD && v_is_u32str(a)) {
    Root<Value> pu(vm, a);
    Root<Str> fmt(vm, pyl_u32str_to_str(vm, (U32Str*)v_ptr(a)));
    Str* r = str_percent_format(vm, fmt, b);
    U32Str* out = pyl_u32str_from_str(vm, r);
    return v_ptrv(out);
  }
  // mappingproxy 参与并集（CPython：mappingproxy 有 __or__/__ror__）：按底层字典。
  if (op == OP_BOR && ((v_is_ptr(a) && v_ptr(a)->tt == T_MAPPINGPROXY) ||
                       (v_is_ptr(b) && v_ptr(b)->tt == T_MAPPINGPROXY))) {
    Root<Value> pa0(vm, a), pb0(vm, b);
    if (v_is_ptr(a) && v_ptr(a)->tt == T_MAPPINGPROXY) a = v_ptrv(((MappingProxy*)v_ptr(a))->d);
    if (v_is_ptr(b) && v_ptr(b)->tt == T_MAPPINGPROXY) b = v_ptrv(((MappingProxy*)v_ptr(b))->d);
    if (!(v_is_ptr(a) && v_ptr(a)->tt == T_DICT && v_is_ptr(b) && v_ptr(b)->tt == T_DICT))
      pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for |: '%s' and '%s'",
                pyl_type_name(vm, a), pyl_type_name(vm, b));  // CPython 报的也是解包后的 'dict'
    return pyl_arith(vm, op, a, b);
  }
  // dict 视图集合运算（仅 keys/items；values 报错）→ 物化 set 后按 set 运算
  if ((op == OP_BOR || op == OP_BAND || op == OP_SUB || op == OP_BXOR) &&
      v_is_ptr(a) && v_ptr(a)->tt == T_DICTVIEW) {
    DictView* va = (DictView*)v_ptr(a);
    if (va->kind == 1)
      pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: 'dict_values'",
                op == OP_BOR ? "|" : op == OP_BAND ? "&" : op == OP_SUB ? "-" : "^");
    // 视图 → 物化 set：槽位换持产物（rebind 换值不换槽）——物化 set 跨递归 pyl_arith 保活
    Root<Value> pa(vm, a);
    Root<Value> pb(vm, b);
    Set* sa = pyl_dictview_as_set(vm, ::pyl::root_arg(vm, va));
    pa.rebind(v_ptrv(sa));
    Value bv = pb.get();  // 物化 va 期间可触发搬迁：取 b 的当前地址
    Set* sb = nullptr;
    if (v_is_ptr(bv) && v_ptr(bv)->tt == T_SET) {
      sb = (Set*)v_ptr(bv);
    } else if (v_is_ptr(bv) && v_ptr(bv)->tt == T_DICTVIEW) {
      DictView* vb = (DictView*)v_ptr(bv);
      if (vb->kind == 1)
        pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: 'dict_values'",
                  op == OP_BOR ? "|" : op == OP_BAND ? "&" : op == OP_SUB ? "-" : "^");
      sb = pyl_dictview_as_set(vm, ::pyl::root_arg(vm, vb));
      pb.rebind(v_ptrv(sb));
    }
    Value r;
    if (sb) {
      r = pyl_arith(vm, op, pa.get(), pb.get());  // 物化过程中 sa/sb 可能搬迁：从根槽重取
    } else {
      pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: 'dict_keys' and '%s'",
                op == OP_BOR ? "|" : op == OP_BAND ? "&" : op == OP_SUB ? "-" : "^",
                pyl_type_name(vm, bv));
      r = VAL_NONE;
    }
    return r;
  }
  // 序列语义：str+str / list+list / tuple+tuple / 序列*int
  if (op == OP_ADD && v_is_ptr(a) && v_is_ptr(b) && v_ptr(a)->tt == v_ptr(b)->tt) {
    switch (v_ptr(a)->tt) {
      case T_STR: {
        Str* x = (Str*)v_ptr(a), * y = (Str*)v_ptr(b);
        uint64_t total64 = (uint64_t)x->len + y->len;
        if (total64 > 0x7FFFFFFFu)
          pyl_error(vm, EXC_MEMORY, "string too large");
        uint32_t total = (uint32_t)total64;
        if (total <= 96) {  // 小拼接：栈缓冲免分配（热点路径）
          char buf[96];
          memcpy(buf, x->data, x->len);
          memcpy(buf + x->len, y->data, y->len);
          return v_ptrv(pyl_str_raw(vm, buf, total));
        }
        StrBuf sb;
        sb.init();
        SbGuard sbg(vm, sb);  // P1-2：OOM/非 PylThrown 异常出口兜底
        sb.need(vm, total);   // 最终长度已知：一次预置，免 put 增量扩容/拷贝
        sb.put(vm, x->data, x->len);
        sb.put(vm, y->data, y->len);
        return v_ptrv(sb.finish(vm, false));
      }
      case T_U32STR:
        return v_ptrv(pyl_u32str_concat(vm, (U32Str*)v_ptr(a), (U32Str*)v_ptr(b)));
      case T_LIST: {
        List* x = (List*)v_ptr(a), * y = (List*)v_ptr(b);
        uint64_t tot = (uint64_t)x->size + (uint64_t)y->size;
        if (tot > 0x7FFFFFFFu) pyl_error(vm, EXC_OVERFLOW, "list concat overflow");
        List* out = pyl_new_list(vm);
        if (tot) {
          list_reserve(vm, out, (uint32_t)tot);
          if (x->size) memcpy(out->items, x->items, (size_t)x->size * sizeof(Value));
          if (y->size) memcpy(out->items + x->size, y->items, (size_t)y->size * sizeof(Value));
          out->size = (uint32_t)tot;
          for (uint32_t i = 0; i < out->size; i++) gc_barrier(vm, (GCObject*)out, out->items[i]);
        }
        return v_ptrv(out);
      }
      case T_TUPLE: {
        Tuple* x = (Tuple*)v_ptr(a), * y = (Tuple*)v_ptr(b);
        uint64_t tot = (uint64_t)x->len + (uint64_t)y->len;
        if (tot > 0x7FFFFFFFu) pyl_error(vm, EXC_OVERFLOW, "tuple concat overflow");
        Tuple* t = (Tuple*)gc_alloc(vm, T_TUPLE, sizeof(Tuple) + (size_t)tot * sizeof(Value));
        t->len = (uint32_t)tot; t->hash_ok = 0; t->hash = 0;
        if (x->len) memcpy(t->items, x->items, (size_t)x->len * sizeof(Value));
        if (y->len) memcpy(t->items + x->len, y->items, (size_t)y->len * sizeof(Value));
        // 产物可能非 young 出生（PROPAGATE 期/清扫期/禁搬/超大）：批量拷贝后补屏障
        if (!gc_is_young_object(vm, (GCObject*)t))
          for (uint32_t i = 0; i < t->len; i++) gc_barrier(vm, (GCObject*)t, t->items[i]);
        return v_ptrv(t);
      }
      default: break;
    }
  }
  // bytes 族拼接：跨型可拼，结果类型随左操作数（CPython 一致）
  if (op == OP_ADD && v_is_byteslike(a) && v_is_byteslike(b)) {
    if (v_ptr(a)->tt == T_BYTES)
      return v_ptrv(pyl_bytes_concat(vm, v_bl_data(a), v_bl_len(a),
                                     v_bl_data(b), v_bl_len(b)));
    uint32_t an = v_bl_len(a), bn = v_bl_len(b);
    if ((uint64_t)an + bn > 0x7FFFFFFFu)
      pyl_error(vm, EXC_MEMORY, "bytearray too large");
    ByteArray* out = pyl_new_bytearray(vm, v_bl_data(a), an);
    bytearray_reserve(vm, out, an + bn);
    if (bn) memcpy(out->data + an, v_bl_data(b), bn);
    out->size = an + bn;
    return v_ptrv(out);
  }
  // 文本拼接提升：str + u32str / u32str + str → u32str（任一侧为 u32str 即提升；仅不同 tag 的操作数走到这里——同 tag 快路径零成本）
  if (op == OP_ADD && ((v_is_u32str(a) && v_is_ptr(b) && v_ptr(b)->tt == T_STR) ||
                       (v_is_u32str(b) && v_is_ptr(a) && v_ptr(a)->tt == T_STR)))
    return v_ptrv(pyl_u32str_concat_mix(vm, a, b));
  // set 运算：| & - ^（结果 frozen 随左操作数，与 Python 类型规则一致）
  if (v_is_ptr(a) && v_is_ptr(b) && v_ptr(a)->tt == T_SET && v_ptr(b)->tt == T_SET &&
      (op == OP_BOR || op == OP_BAND || op == OP_SUB || op == OP_BXOR)) {
    Set* x = (Set*)v_ptr(a), * y = (Set*)v_ptr(b);
    // 构造窗：dict_set/dict_get 的实例键 __hash__/__eq__ 可重入并搬迁。xa/ya 只作生命期根，
    // 每轮从根槽重取最新地址——源集合的裸指针不得跨重入调用沿用。
    Root<Value> pa(vm, a), pb(vm, b);
    auto X = [&]() -> Set* { return (Set*)v_ptr(pa.get()); };
    auto Y = [&]() -> Set* { return (Set*)v_ptr(pb.get()); };
    Root<Set> out(vm, pyl_new_set(vm, x->frozen != 0));
    Value vo;
    switch (op) {
      case OP_BOR:
        for (uint32_t i = 0; i < X()->items->esize; i++) {  // nogc: 每轮只调 dict_set，本轮不产出对象
          Set* xs = X();
          Value k = xs->items->entries[i].k;
          if (k == VAL_UNDEF) continue;
          Root<Value> pk(vm, k);
          dict_set(vm, ::pyl::root_arg(vm, out->items), k, VAL_NONE);
        }
        for (uint32_t i = 0; i < Y()->items->esize; i++) {  // nogc: 同上
          Set* ys = Y();
          Value k = ys->items->entries[i].k;
          if (k == VAL_UNDEF) continue;
          Root<Value> pk(vm, k);
          dict_set(vm, ::pyl::root_arg(vm, out->items), k, VAL_NONE);
        }
        break;
      case OP_BAND:
        for (uint32_t i = 0; i < X()->items->esize; i++) {  // nogc: 每轮只调 dict_get，本轮不产出对象
          Set* xs = X();
          Value k = xs->items->entries[i].k;
          if (k == VAL_UNDEF) continue;
          Root<Value> pk(vm, k);
          if (dict_get(vm, ::pyl::root_arg(vm, Y()->items), k, &vo)) dict_set(vm, ::pyl::root_arg(vm, out->items), pk.get(), VAL_NONE);
        }
        break;
      case OP_SUB:
        for (uint32_t i = 0; i < X()->items->esize; i++) {  // nogc: 每轮只调 dict_get，本轮不产出对象
          Set* xs = X();
          Value k = xs->items->entries[i].k;
          if (k == VAL_UNDEF) continue;
          Root<Value> pk(vm, k);
          if (!dict_get(vm, ::pyl::root_arg(vm, Y()->items), k, &vo)) dict_set(vm, ::pyl::root_arg(vm, out->items), pk.get(), VAL_NONE);
        }
        break;
      case OP_BXOR:
        for (uint32_t i = 0; i < X()->items->esize; i++) {  // nogc: 每轮只调 dict_set，本轮不产出对象
          Set* xs = X();
          Value k = xs->items->entries[i].k;
          if (k == VAL_UNDEF) continue;
          Root<Value> pk(vm, k);
          if (!dict_get(vm, ::pyl::root_arg(vm, Y()->items), k, &vo)) dict_set(vm, ::pyl::root_arg(vm, out->items), pk.get(), VAL_NONE);
        }
        for (uint32_t i = 0; i < Y()->items->esize; i++) {  // nogc: 每轮只调 dict_set，本轮不产出对象
          Set* ys = Y();
          Value k = ys->items->entries[i].k;
          if (k == VAL_UNDEF) continue;
          Root<Value> pk(vm, k);
          if (!dict_get(vm, ::pyl::root_arg(vm, X()->items), k, &vo)) dict_set(vm, ::pyl::root_arg(vm, out->items), pk.get(), VAL_NONE);
        }
        break;
      default: break;
    }
    return v_ptrv(out);
  }
  // dict | dict 合并（3.9）：新 dict 右键覆盖左（{**a, **b} 同型；|= 原位已有）
  if (op == OP_BOR && v_is_ptr(a) && v_is_ptr(b) &&
      v_ptr(a)->tt == T_DICT && v_ptr(b)->tt == T_DICT) {
    Dict* x = (Dict*)v_ptr(a), * y = (Dict*)v_ptr(b);
    Root<Value> pa(vm, a);
    Root<Value> pb(vm, b);
    auto X = [&]() -> Dict* { return (Dict*)v_ptr(pa.get()); };
    auto Y = [&]() -> Dict* { return (Dict*)v_ptr(pb.get()); };
    Root<Dict> out(vm, pyl_new_dict(vm));
    for (uint32_t i = 0; i < X()->esize; i++) {  // 源字典可被键 __hash__ 重入搬迁：每轮重取
      Dict* xs = X();
      if (xs->entries[i].k == VAL_UNDEF) continue;
      Value k = xs->entries[i].k, v = xs->entries[i].v;  // 键、值钉住再进 dict_set（同上）
      Root<Value> pk(vm, k);
      Root<Value> pv(vm, v);
      dict_set(vm, ::pyl::root_arg(vm, out), k, v);
    }
    for (uint32_t i = 0; i < Y()->esize; i++) {  // 同上
      Dict* ys = Y();
      if (ys->entries[i].k == VAL_UNDEF) continue;
      Value k = ys->entries[i].k, v = ys->entries[i].v;
      Root<Value> pk(vm, k);
      Root<Value> pv(vm, v);
      dict_set(vm, ::pyl::root_arg(vm, out), k, v);
    }
    return v_ptrv(out);
  }
  if (op == OP_MUL) {  // 序列重复：seq * n 与 n * seq 共用 seq_repeat（两个顺序都试）
    int64_t n;
    if (v_is_ptr(a) && v_as_int64(vm, b, &n)) {
      Value r = seq_repeat(vm, a, n);
      if (r != VAL_UNDEF) return r;
    }
    if (v_is_ptr(b) && v_as_int64(vm, a, &n)) {
      Value r = seq_repeat(vm, b, n);
      if (r != VAL_UNDEF) return r;
    }
  }
  if (op == OP_ADD && v_is_ptr(a) && v_ptr(a)->tt == T_ARRAY) {
    if (!(v_is_ptr(b) && v_ptr(b)->tt == T_ARRAY))
      pyl_error(vm, EXC_TYPE, "can only append array (not \"%s\") to array", pyl_type_name(vm, b));
    return v_ptrv(arr_concat(vm, (Array*)v_ptr(a), (Array*)v_ptr(b)));
  }
  if (op == OP_MUL && v_is_ptr(a) && v_ptr(a)->tt == T_ARRAY) {
    int64_t n;
    if (!v_as_int64(vm, b, &n))
      pyl_error(vm, EXC_TYPE, "can't multiply array by non-int");
    return v_ptrv(arr_repeat(vm, (Array*)v_ptr(a), n));
  }
  if (op >= OP_BAND && op <= OP_SHR) {  // 位运算仅整数
    if ((v_is_bigint(a) || v_is_bigint(b)) && v_is_int_kind(vm, a) && v_is_int_kind(vm, b)) {
      if (op == OP_BAND || op == OP_BOR || op == OP_BXOR)
        return big_bitwise_op(vm, op, bi_of_value(vm, a), bi_of_value(vm, b));
      if (op == OP_SHL || op == OP_SHR) {
        if (v_is_bigint(b)) {  // 计数超出 int64：装不下就一定 ≥ 2^63 或为负
          if (bi_of_value(vm, b)->neg) pyl_error(vm, EXC_VALUE, "negative shift count");
          if (op == OP_SHR) {  // 右移 ≥ 2^63 位：按地板语义得 0 / -1
            int64_t ia = 0;
            bool neg = v_is_bigint(a) ? bi_of_value(vm, a)->neg != 0
                                      : (v_as_int64(vm, a, &ia) && ia < 0);
            return pyl_int(vm, neg ? -1 : 0);
          }
          pyl_error(vm, EXC_OVERFLOW, "shift result too large (over 100000000 bits)");
        }
        int64_t n;
        if (!v_as_int64(vm, b, &n)) pyl_error(vm, EXC_TYPE, "shift count must be int");
        return big_shift(vm, bi_of_value(vm, a), n, op == OP_SHL);  // 负计数由它报 ValueError
      }
    }
    int64_t ia, ib;
    if (v_as_int64(vm, a, &ia) && v_as_int64(vm, b, &ib)) {
      switch (op) {
        case OP_BAND: return pyl_int(vm, ia & ib);
        case OP_BOR: return pyl_int(vm, ia | ib);
        case OP_BXOR: return pyl_int(vm, ia ^ ib);
        case OP_SHL: {
          if (ib < 0) pyl_error(vm, EXC_VALUE, "negative shift count");
          // 负数左移在 C++ 是 UB（即便落在 __int128）：直接走 bigint 任意精度路径。
          if (ia < 0) return big_shift(vm, bi_from_i64(vm, ia), ib, true);
          if (ib >= 62) return big_shift(vm, bi_from_i64(vm, ia), ib, true);
          __int128 r = (__int128)ia << ib;
          if (r > (__int128)INT64_MAX || r < (__int128)INT64_MIN)
            return big_shift(vm, bi_from_i64(vm, ia), ib, true);
          return pyl_int(vm, (int64_t)r);
        }
        case OP_SHR: {
          if (ib < 0) pyl_error(vm, EXC_VALUE, "negative shift count");
          if (ib >= 64) return pyl_int(vm, ia < 0 ? -1 : 0);
          return pyl_int(vm, ia >> ib);
        }
        default: break;
      }
    }
    Value br = dunder_arith(vm, op, a, b);
    if (br != VAL_UNDEF) return br;
    pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: '%s' and '%s'",
              arith_name(op), pyl_type_name(vm, a), pyl_type_name(vm, b));
  }

  // int48 + int48 的加减快路径（不可能溢出 i64）
  if (v_is_int(a) && v_is_int(b) && (op == OP_ADD || op == OP_SUB)) {
    int64_t r = op == OP_ADD ? v_int(a) + v_int(b) : v_int(a) - v_int(b);
    return pyl_int(vm, r);
  }

  if ((v_is_decimal(a) || v_is_decimal(b)) &&
      (op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_DIV ||
       op == OP_IDIV || op == OP_MOD || op == OP_POW))
    return dec_arith(vm, op, a, b);

  if ((v_is_double(a) || v_is_double(b)) &&
      !((v_is_ptr(a) && (v_ptr(a)->tt == T_INSTANCE || v_ptr(a)->tt == T_DECIMAL ||
                         v_ptr(a)->tt == T_U32STR)) ||
        (v_is_ptr(b) && (v_ptr(b)->tt == T_INSTANCE || v_ptr(b)->tt == T_DECIMAL ||
                         v_ptr(b)->tt == T_U32STR)))) {
    double x, y;
    if (v_as_double_chk(vm, a, &x) && v_as_double_chk(vm, b, &y)) switch (op) {
      case OP_ADD: return v_dblv(x + y);
      case OP_SUB: return v_dblv(x - y);
      case OP_MUL: return v_dblv(x * y);
      case OP_DIV:
        if (y == 0.0) pyl_error(vm, EXC_ZERODIV, "float division by zero");
        return v_dblv(x / y);
      case OP_IDIV:
        if (y == 0.0) pyl_error(vm, EXC_ZERODIV, "float floor division by zero");
        return v_dblv(floor(x / y));
      case OP_MOD: {
        if (y == 0.0) pyl_error(vm, EXC_ZERODIV, "float modulo");
        double r = fmod(x, y);
        if (r != 0.0 && ((r < 0) != (y < 0))) r += y;
        return v_dblv(r);
      }
      case OP_POW:
        // CPython：0.0 的负数次幂抛 ZeroDivisionError（pow 本身返回 inf）
        if (x == 0.0 && y < 0.0)
          pyl_error(vm, EXC_ZERODIV, "0.0 cannot be raised to a negative power");
        return v_dblv(pow(x, y));
      default: break;
    }
  }

  if ((v_is_bigint(a) || v_is_bigint(b)) && v_is_int_kind(vm, a) && v_is_int_kind(vm, b) &&
      (op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_DIV ||
       op == OP_IDIV || op == OP_MOD || op == OP_POW))
    return big_arith(vm, op, bi_of_value(vm, a), bi_of_value(vm, b));

  int64_t ia, ib;
  if (v_as_int64(vm, a, &ia) && v_as_int64(vm, b, &ib)) {
    // i64 溢出 → 晋升 bigint
    auto wrap128 = [&](__int128 r) -> Value {
      if (r > (__int128)INT64_MAX || r < (__int128)INT64_MIN)
        return big_arith(vm, op, bi_from_i64(vm, ia), bi_from_i64(vm, ib));
      return pyl_int(vm, (int64_t)r);
    };
    switch (op) {
      case OP_ADD: return wrap128((__int128)ia + ib);
      case OP_SUB: return wrap128((__int128)ia - ib);
      case OP_MUL: return wrap128((__int128)ia * ib);
      case OP_DIV:
        if (ib == 0) pyl_error(vm, EXC_ZERODIV, "division by zero");
        return v_dblv((double)ia / (double)ib);
      case OP_IDIV: {
        if (ib == 0) pyl_error(vm, EXC_ZERODIV, "integer division or modulo by zero");
        if (ia == INT64_MIN && ib == -1)  // |q| = 2^63 超 i64 → bigint
          return big_arith(vm, OP_IDIV, bi_from_i64(vm, ia), bi_from_i64(vm, ib));
        int64_t q = ia / ib;
        if ((ia % ib != 0) && ((ia < 0) != (ib < 0))) q--;
        return pyl_int(vm, q);
      }
      case OP_MOD: {
        if (ib == 0) pyl_error(vm, EXC_ZERODIV, "integer division or modulo by zero");
        if (ia == INT64_MIN && ib == -1) return pyl_int(vm, 0);
        int64_t r = ia % ib;
        if (r != 0 && ((r < 0) != (ib < 0))) r += ib;
        return pyl_int(vm, r);
      }
      case OP_POW: {
        if (ib < 0) {
          if (ia == 0) pyl_error(vm, EXC_ZERODIV, "zero to a negative power");
          return v_dblv(pow((double)ia, (double)ib));
        }
        if (ia == 0) return pyl_int(vm, ib == 0 ? 1 : 0);
        if (ia == 1) return pyl_int(vm, 1);
        if (ia == -1) return pyl_int(vm, (ib & 1) ? -1 : 1);
        __int128 r = 1, b128 = ia;
        int64_t e = ib;
        while (e > 0) {
          if (e & 1) {
            r *= b128;
            if (r > (__int128)INT64_MAX || r < (__int128)INT64_MIN)
              return big_pow_i(vm, ia, ib);  // 晋升：以原值精确重算
          }
          e >>= 1;
          if (e) {
            // 平方前界检：|b128|>floor(sqrt(INT64_MAX)) 则平方超 INT64_MAX，后续 r*=b128 可溢出 int128 回绕为 0
            if (b128 > 3037000499ll || b128 < -3037000499ll)
              return big_pow_i(vm, ia, ib);
            b128 *= b128;
          }
        }
        return pyl_int(vm, (int64_t)r);
      }
      default: break;
    }
  }

  Value r = dunder_arith(vm, op, a, b);
  if (r != VAL_UNDEF) return r;
  pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: '%s' and '%s'",
            arith_name(op), pyl_type_name(vm, a), pyl_type_name(vm, b));
}

Value pyl_unary(VM& vm, Op op, Value a) {
  chk_def(vm, a);
  if (op == OP_ADD) {  // 一元正号（OP_NEG k=1）：+True→int 1、数值/Decimal 原值、__pos__
    if (v_is_bool(a)) return pyl_int(vm, a == VAL_TRUE ? 1 : 0);
    if (v_is_int(a)) return a;
    int64_t i;
    if (v_as_int64(vm, a, &i)) return pyl_int(vm, i);
    if (v_is_bigint(a)) return a;
    if (v_is_double(a)) return a;
    if (v_is_decimal(a)) return dec_unary(vm, OP_ADD, a);
    if (v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE) {
      Instance* in = (Instance*)v_ptr(a);
      Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__pos__"));
      if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION)
        return pyl_call(vm, f, &a, 1);  // 同 __neg__：NotImplemented 原样返回
    }
    pyl_error(vm, EXC_TYPE, "bad operand type for unary +: '%s'", pyl_type_name(vm, a));
  }
  if (op == OP_NEG) {
    if (v_is_int(a)) return pyl_int(vm, -v_int(a));
    int64_t i;
    if (v_as_int64(vm, a, &i)) {
      if (i == INT64_MIN)
        return big_arith(vm, OP_MUL, bi_from_i64(vm, i), bi_from_i64(vm, -1));
      return pyl_int(vm, -i);
    }
    if (v_is_bigint(a))  // 符号翻转（canonical：可能降回 i64）
      return big_arith(vm, OP_MUL, bi_of_value(vm, a), bi_from_i64(vm, -1));
    if (v_is_double(a)) return v_dblv(-v_dbl(a));
    if (v_is_decimal(a)) return dec_unary(vm, OP_SUB, a);
    if (v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE) {
      Instance* in = (Instance*)v_ptr(a);
      Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__neg__"));
      if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION)
        return pyl_call(vm, f, &a, 1);  // NotImplemented 原样返回（CPython 3.12 一元运算不回落不报错）
    }
    pyl_error(vm, EXC_TYPE, "bad operand type for unary -: '%s'", pyl_type_name(vm, a));
  }
  if (op == OP_BNOT) {
    if (v_is_bigint(a)) return big_bnot(vm, (BigInt*)v_ptr(a));
    int64_t i;
    if (v_as_int64(vm, a, &i)) return pyl_int(vm, ~i);
    if (v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE) {
      Instance* in = (Instance*)v_ptr(a);
      Value self = a;
      Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__invert__"));
      if (f != VAL_UNDEF) return pyl_call(vm, f, &self, 1);  // 同 __neg__：NotImplemented 原样返回
    }
    pyl_error(vm, EXC_TYPE, "bad operand type for unary ~: '%s'", pyl_type_name(vm, a));
  }
  pyl_error(vm, EXC_TYPE, "bad operand type for unary operator");
}

// ============ B 轨 dst 重载：算毕经恒稳 ci 写回 ============
// 单点写回在函数完全返回之后——核心体内一切重入窗口（元方法/gc_pin/构造）天然覆盖；VM 循环 OP 体据此退化为无指针一行式
Value pyl_arith(VM& vm, Op op, Value a, Value b, uint32_t dst) {
  Value r = pyl_arith(vm, op, a, b);
  PYL_WB(vm, dst, r);
  return r;
}
Value pyl_arith_inplace(VM& vm, Op op, Value a, Value b, uint32_t dst) {
  Value r = pyl_arith_inplace(vm, op, a, b);
  PYL_WB(vm, dst, r);
  return r;
}
Value pyl_unary(VM& vm, Op op, Value a, uint32_t dst) {
  Value r = pyl_unary(vm, op, a);
  PYL_WB(vm, dst, r);
  return r;
}

// ---- 栈与调用帧 ----
#define PYL_MAX_STACK (1024u * 1024u)

// ---- 预留虚拟地址栈（item 6）----
// 每个协程 reserve 8MB 地址空间、按需 commit；栈基址永不变化，grow 不再搬移/translate。
// commit 粒度按 4KB 页（512 Values）对齐。reserve 失败回退旧的 alloc_fn+搬移路径。
static constexpr uint32_t STACK_COMMIT_GRAIN = 512;
static inline uint32_t stack_page_round(uint32_t n) {
  return ((n + STACK_COMMIT_GRAIN - 1) / STACK_COMMIT_GRAIN) * STACK_COMMIT_GRAIN;
}
static bool stack_os_commit(Value* base, uint32_t oldsz, uint32_t newsz) {
  uint32_t from = stack_page_round(oldsz), to = stack_page_round(newsz);
  if (to <= from) return true;
#ifdef _WIN32
  return VirtualAlloc((char*)base + (size_t)from * sizeof(Value),
                      (size_t)(to - from) * sizeof(Value), MEM_COMMIT, PAGE_READWRITE) != nullptr;
#else
  return mprotect((char*)base + (size_t)from * sizeof(Value),
                  (size_t)(to - from) * sizeof(Value), PROT_READ | PROT_WRITE) == 0;
#endif
}
static void stack_os_decommit(Value* base, uint32_t oldsz, uint32_t newsz) {
  uint32_t from = stack_page_round(newsz), to = stack_page_round(oldsz);
  if (to <= from) return;
#ifdef _WIN32
  VirtualFree((char*)base + (size_t)from * sizeof(Value),
              (size_t)(to - from) * sizeof(Value), MEM_DECOMMIT);
#else
  mprotect((char*)base + (size_t)from * sizeof(Value),
           (size_t)(to - from) * sizeof(Value), PROT_NONE);
#endif
}
Value* stack_reserve(VM& vm, uint32_t want, uint32_t* size_out, uint8_t* os_out) {
  uint32_t sz = stack_page_round(want);
  if (sz > PYL_MAX_STACK) sz = PYL_MAX_STACK;
  const size_t resv = (size_t)PYL_MAX_STACK * sizeof(Value);
#ifdef _WIN32
  void* p = VirtualAlloc(nullptr, resv, MEM_RESERVE, PAGE_NOACCESS);
  if (p && VirtualAlloc(p, (size_t)sz * sizeof(Value), MEM_COMMIT, PAGE_READWRITE)) {
    Value* q = (Value*)p;
    for (uint32_t i = 0; i < sz; i++) q[i] = VAL_NONE;  // OS 零页 != VAL_NONE：初栈契约全 NONE
    *size_out = sz; *os_out = 1; return q;
  }
  if (p) VirtualFree(p, 0, MEM_RELEASE);
#else
  void* p = mmap(nullptr, resv, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  if (p != MAP_FAILED && mprotect(p, (size_t)sz * sizeof(Value), PROT_READ | PROT_WRITE) == 0) {
    Value* q = (Value*)p;
    for (uint32_t i = 0; i < sz; i++) q[i] = VAL_NONE;
    *size_out = sz; *os_out = 1; return q;
  }
  if (p != MAP_FAILED) munmap(p, resv);
#endif
  Value* q = (Value*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (size_t)sz * sizeof(Value));
  if (!q) return nullptr;
  for (uint32_t i = 0; i < sz; i++) q[i] = VAL_NONE;
  *size_out = sz; *os_out = 0;
  return q;
}
void stack_release(VM& vm, Value* p, uint32_t size, uint8_t os) {
  if (!p) return;
#ifdef _WIN32
  if (os) { VirtualFree(p, 0, MEM_RELEASE); return; }
#else
  if (os) { munmap(p, (size_t)PYL_MAX_STACK * sizeof(Value)); return; }
#endif
  vm.alloc_fn(vm.alloc_ud, p, (size_t)size * sizeof(Value), 0);
}

// 栈块搬迁公共平移段（grow/shrink 共用，Lua correctstack 同型 + 🔴1 修复）
static void stack_translate(VM& vm, Coroutine* co, Value* ns, uint32_t nsz) {
  // Lua luaD_reallocstack 同型
  uint32_t keep = nsz < co->stacksize ? nsz : co->stacksize;
  if (keep) memcpy(ns, co->stack, keep * sizeof(Value));
  for (uint32_t i = keep; i < nsz; i++) ns[i] = VAL_NONE;
  intptr_t delta = (intptr_t)(ns - co->stack);
  for (CallInfo* c = &co->base_ci; c; c = c->next) {
    if (c->func) c->func += delta;
    if (c->base) c->base += delta;
  }
  for (Upvalue* u = co->open_upvals; u; u = u->next_open) {
    if (u->slot) u->slot += delta;
  }
}

// 旧栈投毒（法证，PYLUA_GC_POISON 门控）：Heap 迁移后退役。
static void stack_poison_old(VM& vm, Value* old, uint32_t oldsz) {
  (void)vm; (void)old; (void)oldsz;
}

static void stack_grow(VM& vm, Coroutine* co, uint32_t need) {
  if (need <= co->stacksize) return;
  if (need > PYL_MAX_STACK)
    pyl_error(vm, EXC_RECURSION, "maximum recursion depth exceeded (stack overflow)");
  uint32_t nsz = co->stacksize;
  while (nsz < need) nsz *= 2;
  if (nsz > PYL_MAX_STACK) nsz = PYL_MAX_STACK;
  if (co->stack_os) {
    // 预留段内只 commit：base 不变，CallInfo/Upvalue/裸指针全部保持有效
    if (!stack_os_commit(co->stack, co->stacksize, nsz))
      pyl_throw_oom(vm, (size_t)nsz * sizeof(Value));
    for (uint32_t i = co->stacksize; i < nsz; i++) co->stack[i] = VAL_NONE;
    co->stacksize = nsz;
    return;  // 清水位 dead_wm 不变：[dead_wm, 旧 stacksize) 本就 VAL_NONE
  }
  Value* ns = (Value*)pyl_realloc_checked(vm, nullptr, 0, nsz * sizeof(Value));
#ifdef PYL_VM_TRACE
  fprintf(stderr, "[stk] GROW co=%p %u->%u top=%u\n", (void*)co, co->stacksize, nsz, co->stack_top);
#endif
  stack_translate(vm, co, ns, nsz);
  stack_poison_old(vm, co->stack, co->stacksize);
  vm.alloc_fn(vm.alloc_ud, co->stack, co->stacksize * sizeof(Value), 0);
  co->stack = ns;
  co->stacksize = nsz;
}

// pyl.h gc_pin 的扩容后端（stack_grow 对外薄封装）
void stack_ensure(VM& vm, Coroutine* co, uint32_t need) { stack_grow(vm, co, need); }

// Lua 5.4 luaD_shrinkstack 移植：GC 收尾按帧水位收缩栈内存。
void stack_shrink_memory(VM& vm, Coroutine* co) {
  uint32_t inuse = co->stack_top;
  for (CallInfo* c = co->ci; c && c != &co->base_ci; c = c->prev)
    if (c->frame_top > inuse) inuse = c->frame_top;
  if (co->stacksize <= 128 || co->stacksize <= inuse * 4) return;
  uint32_t nsz = inuse * 2;
  if (nsz < 64) nsz = 64;
  if (co->stack_os) {
    nsz = stack_page_round(nsz);
    if (nsz >= co->stacksize) return;
    stack_os_decommit(co->stack, co->stacksize, nsz);  // base 不变：只退提交，不搬移
    co->stacksize = nsz;
    if (co->dead_wm > nsz) co->dead_wm = nsz;
    return;
  }
  Value* ns = (Value*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, nsz * sizeof(Value));
  if (!ns) return;  // 缩容失败无碍（原栈继续用）
#ifdef PYL_VM_TRACE
  fprintf(stderr, "[stk] SHRINK co=%p %u->%u top=%u\n", (void*)co, co->stacksize, nsz, co->stack_top);
#endif
  stack_translate(vm, co, ns, nsz);
  stack_poison_old(vm, co->stack, co->stacksize);
  vm.alloc_fn(vm.alloc_ud, co->stack, co->stacksize * sizeof(Value), 0);
  co->stack = ns;
  co->stacksize = nsz;
  if (co->dead_wm > nsz) co->dead_wm = nsz;  // 清水位夹紧（截断段恒 NONE，不变式保持）
}

static CallInfo* ci_alloc(VM& vm) {
  if (vm.free_cis) {
    CallInfo* ci = vm.free_cis;
    vm.free_cis = ci->next;
    return ci;
  }
  CallInfo* ci = (CallInfo*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, sizeof(CallInfo));
  if (!ci) pyl_throw_oom(vm, sizeof(CallInfo));
  return ci;
}
static void ci_free(VM& vm, CallInfo* ci) {
  ci->next = vm.free_cis;
  vm.free_cis = ci;
}

static Upvalue* find_open_upval(VM& vm, uint32_t slot_idx) {
  Coroutine* co = vm.co;
  Value* slot = co->stack + slot_idx;
  Upvalue** link = &co->open_upvals;
  while (*link && (*link)->slot > slot) link = &(*link)->next_open;
  if (*link && (*link)->slot == slot) return *link;
  // 开放 upvalue 随即挂进 co->open_upvals 链（链是根），其间没有 GC 点——不入根
  Upvalue* u = (Upvalue*)gc_alloc_tmp(vm, T_UPVAL, sizeof(Upvalue));
  u->closed = VAL_NONE;
  slot = co->stack + slot_idx;  // 分配后重取（稳健写法，见函数头注）
  link = &co->open_upvals;      // 重扫（旧节点已平移）
  while (*link && (*link)->slot > slot) link = &(*link)->next_open;
  u->slot = slot;
  u->next_open = *link;
  *link = u;
  return u;
}

static void close_upvals_from(VM& vm, Value* from) {
  Coroutine* co = vm.co;
  Upvalue** link = &co->open_upvals;
  while (*link) {
    Upvalue* u = *link;
    if (!u->slot) { link = &u->next_open; continue; }  // 空防御（不变量下不可达）
    if (u->slot < from) break;
    u->closed = *u->slot;
    u->slot = &u->closed;
    gc_barrier(vm, (GCObject*)u, u->closed);
    *link = u->next_open;
    u->next_open = nullptr;
  }
}

enum { PRE_NATIVE_DONE = 0, PRE_PY_FRAME = 1 };
static int push_pyframe(VM& vm, uint32_t func_idx, Function* fn, uint32_t nargs, Handle<Dict> kw,
                        bool init_ret = false);

// P0：活跃 Python 帧数 = 当前协程 ci 链上非 base_ci 帧数（含已挂起但尚未弹出的生成器帧）。
// 每次 push 前 +1 检查 PYL_MAX_FRAME_DEPTH；纯 Python 内联调用不消耗 C 栈，也必须受此上限约束。
// 计数缓存于 Coroutine::active_frames，避免深递归每次 O(depth) 遍历（M6）。
static inline uint32_t co_active_frame_count(const Coroutine* co) { return co->active_frames; }
static inline void check_frame_push_depth(VM& vm, Coroutine* co, const char* site) {
  if (co->active_frames >= PYL_MAX_FRAME_DEPTH)
    pyl_error(vm, EXC_RECURSION, "maximum recursion depth exceeded (%s)", site);
}

// 参数绑定：positional/defaults/*args/**kwargs/仅关键字（Python 语义）帧布局契约
static void missing_names(char* buf, size_t cap, const char* const* names, uint32_t n) {
  size_t off = 0;
  buf[0] = 0;
  for (uint32_t i = 0; i < n && off + 1 < cap; i++) {
    const char* sep = (i == 0) ? "" : (i == n - 1 ? (n == 2 ? " and " : ", and ") : ", ");
    int w = snprintf(buf + off, cap - off, "%s'%s'", sep, names[i]);
    if (w < 0) break;
    off += (size_t)w;
    if (off >= cap) { off = cap - 1; buf[off] = 0; }
  }
}

static void bind_args(VM& vm, uint32_t func_idx, Function* fn, uint32_t nargs, Handle<Dict> kw) {
  Coroutine* co = vm.co;
  Proto* p = fn->p;
  const uint32_t fb = func_idx + 1;
  uint32_t params = p->numparams;
  // 函数对象可搬：默认值 thunk（pyl_call）是 GC 点，此后 fn 必须从被调槽重取
  auto FN = [&]() -> Function* { return (Function*)v_ptr(co->stack[func_idx]); };

  if (nargs > params && !p->is_vararg)
    pyl_error(vm, EXC_TYPE, "%s() takes %u positional argument%s but %u %s given",
              p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"), params, params == 1 ? "" : "s",
              nargs, nargs == 1 ? "was" : "were");

  uint32_t np = nargs < params ? nargs : params;
  // 快路径：实参恰等于位置形参，无关键字/可变/仅关键字——实参已在槽位，零拷贝。
  // 有默认值也不影响：位置实参已给全，默认值本就不会被取用（旧版在此多退一次慢路径）。
  if (nargs == params && !kw && !p->is_vararg && !p->has_kwargs && p->nkwonly == 0) {
    for (uint32_t i = params; i < p->maxstack; i++) co->stack[fb + i] = VAL_UNDEF;
    return;
  }
  uint32_t firstfree;
  if (p->is_vararg) {
    uint32_t extra = nargs > params ? nargs - params : 0;
    // 源下标在分配之后才换成栈指针（pyl_new_tuple 拷贝自 co->stack；分配不搬栈，保留为稳健写法——历史：emergency 回收时期 gc_alloc 可能搬栈）
    Tuple* t = (Tuple*)gc_alloc(vm, T_TUPLE, sizeof(Tuple) + extra * sizeof(Value));
    t->len = extra; t->hash_ok = 0; t->hash = 0;
    if (extra) {
      memcpy(t->items, co->stack + func_idx + 1 + params, extra * sizeof(Value));
      // 超大 vararg 元组（>16KiB）或 GCS_SWEEP/禁搬窗出生即 OLD：需补 OLD→幼年屏障
      if (!gc_is_young_object(vm, (GCObject*)t))
        for (uint32_t i = 0; i < extra; i++) gc_barrier(vm, (GCObject*)t, t->items[i]);
    }
    for (uint32_t i = 0; i < np; i++) co->stack[fb + i] = co->stack[func_idx + 1 + i];
    co->stack[fb + params] = v_ptrv(t);
    firstfree = params + 1;
  } else {
    for (uint32_t i = 0; i < np; i++) co->stack[fb + i] = co->stack[func_idx + 1 + i];
    firstfree = params;
  }
  for (uint32_t i = np; i < params; i++) co->stack[fb + i] = VAL_UNDEF;
  if (p->has_kwargs) {
    co->stack[fb + firstfree] = v_ptrv(pyl_new_dict(vm));
    firstfree++;
  }
  uint32_t nkw = p->nkwonly;
  for (uint32_t j = 0; j < nkw; j++) co->stack[fb + firstfree + j] = VAL_UNDEF;
  if (kw && kw->elive) {
    // 仅位置形参（`/` 之前，PEP 570）不按名匹配关键字实参：没有 **kw 时报错（命中名排序后列全，CPython 同文案 "'a, b'"）
    if (p->nposonly && !p->has_kwargs) {
      const char* hits[256] = {};
      uint32_t nhits = 0;
      for (uint32_t i = 0; i < kw->esize && nhits < 256; i++) {
        if (kw->entries[i].k == VAL_UNDEF) continue;
        Value kk = kw->entries[i].k;
        if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR)) continue;  // 非串键交给下方循环报错
        for (uint32_t j = 0; j < p->nposonly && j < p->nparam_names; j++)
          if (p->param_names[j] == (Str*)v_ptr(kk) || str_eq(p->param_names[j], (Str*)v_ptr(kk))) {
            hits[nhits++] = ((Str*)v_ptr(kk))->data;
            break;
          }
      }
      if (nhits) {
        for (uint32_t i = 1; i < nhits; i++) {  // 插入排序（名字个数 ≤ 形参数）：CPython 按名字序列出
          const char* h = hits[i];
          uint32_t k = i;
          while (k > 0 && strcmp(hits[k - 1], h) > 0) { hits[k] = hits[k - 1]; k--; }
          hits[k] = h;
        }
        char joined[480];
        size_t jl = 0;
        for (uint32_t i = 0; i < nhits && jl + 2 < sizeof joined; i++) {
          if (i) { joined[jl++] = ','; joined[jl++] = ' '; }
          size_t l = strlen(hits[i]);
          if (l > sizeof joined - jl - 1) l = sizeof joined - jl - 1;
          memcpy(joined + jl, hits[i], l);
          jl += l;
        }
        joined[jl] = 0;
        pyl_error(vm, EXC_TYPE, "%s() got some positional-only arguments passed as keyword arguments: '%s'",
                  p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"), joined);
      }
    }
    for (uint32_t i = 0; i < kw->esize; i++) {  // nogc: 每轮只调 dict_set，本轮不产出对象
      if (kw->entries[i].k == VAL_UNDEF) continue;
      Value kk = kw->entries[i].k, vv = kw->entries[i].v;
      if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "keywords must be strings");
      Str* name = (Str*)v_ptr(kk);
      bool matched = false;
      if (p->param_names) {
        for (uint32_t j = p->nposonly; j < params && j < p->nparam_names; j++) {
          if (p->param_names[j] == name || str_eq(p->param_names[j], name)) {
            if (j < np)
              pyl_error(vm, EXC_TYPE, "%s() got multiple values for argument '%s'",
                        p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"), name->data);
            co->stack[fb + j] = vv;
            matched = true;
            break;
          }
        }
      }
      if (!matched && p->kwonly_names) {
        for (uint32_t j = 0; j < nkw && j < p->nkwonly; j++) {
          if (p->kwonly_names[j] == name || str_eq(p->kwonly_names[j], name)) {
            co->stack[fb + firstfree + j] = vv;
            matched = true;
            break;
          }
        }
      }
      if (!matched) {
        if (p->has_kwargs) {
          dict_set(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(co->stack[fb + params + (p->is_vararg ? 1 : 0)])), kk, vv);
        } else {
          pyl_error(vm, EXC_TYPE, "%s() got an unexpected keyword argument '%s'",
                    p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"), name->data);
        }
      }
    }
  }
  // 必填位置形参缺失须在默认值 thunk 求值前报 TypeError（否则 thunk 以未绑定形参执行，可能抛 NameError）
  {
    Function* fnow = FN();
    List* defs0 = fnow ? fnow->defaults : nullptr;
    uint32_t ndef_now0 = defs0 ? defs0->size : 0;
    uint32_t req = params > ndef_now0 ? params - ndef_now0 : 0;
    if (req > 0) {
      const char* rmiss[256] = {};
      uint32_t rn = 0;
      for (uint32_t i = 0; i < req && rn < 256; i++) {
        if (co->stack[fb + i] != VAL_UNDEF) continue;
        const char* pname = "?";
        if (p->param_names && i < p->nparam_names && p->param_names[i]) pname = p->param_names[i]->data;
        rmiss[rn++] = pname;
      }
      if (rn) {
        char names[480];
        missing_names(names, sizeof names, rmiss, rn);
        pyl_error(vm, EXC_TYPE, "%s() missing %u required positional argument%s: %s",
                  p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"),
                  rn, rn == 1 ? "" : "s", names);
      }
    }
  }
  // 必填关键字-only 形参缺失也须在 kw 默认值 thunk 求值前报（thunk 不得以未绑定槽执行）。
  auto kwdef_has_bit = [&](Value mask_val, uint32_t j) -> bool {
    int64_t m = 0;
    if (v_as_int64(vm, mask_val, &m))
      return j < 32 && ((((uint32_t)m) >> j) & 1u) != 0;
    if (v_is_ptr(mask_val) && v_ptr(mask_val)->tt == T_BYTES) {
      Bytes* b = (Bytes*)v_ptr(mask_val);
      return (j >> 3) < b->len && ((((uint8_t)b->data[j >> 3]) >> (j & 7)) & 1u) != 0;
    }
    return false;
  };
  if (nkw > 0) {
    Function* fnow = FN();
    List* kd = fnow ? fnow->kw_defaults : nullptr;
    Value mask_val = (kd && kd->size > 0) ? kd->items[0] : VAL_NONE;
    const char* kmiss[256] = {};
    uint32_t kn = 0;
    for (uint32_t j = 0; j < nkw && kn < 256; j++) {
      if (co->stack[fb + firstfree + j] != VAL_UNDEF) continue;
      if (kwdef_has_bit(mask_val, j)) continue;
      const char* kname = "?";
      if (p->kwonly_names && j < p->nkwonly && p->kwonly_names[j])
        kname = p->kwonly_names[j]->data;
      kmiss[kn++] = kname;
    }
    if (kn) {
      char names[480];
      missing_names(names, sizeof names, kmiss, kn);
      pyl_error(vm, EXC_TYPE, "%s() missing %u required keyword-only argument%s: %s",
                p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"),
                kn, kn == 1 ? "" : "s", names);
    }
  }
  // 默认值求值放在 kw 绑定之后：关键字实参覆盖的参数不再多跑默认 thunk，且晚绑定默认可引用按关键字传入的前置形参。
  // 每轮重取函数当前 defaults/kw_defaults 指针与长度：thunk 可重入改函数属性/触发搬迁，
  // 缓存的 ndef/列表指针下一轮可能空解引用或越界（审计-16 H8）。
  for (uint32_t i = np; i < params; i++) {
    if (co->stack[fb + i] != VAL_UNDEF) continue;
    Function* fnow = FN();
    List* defs = fnow ? fnow->defaults : nullptr;
    if (!defs) continue;
    uint32_t ndef_now = defs->size;
    if (ndef_now == 0) continue;
    uint32_t start = ndef_now >= params ? 0 : params - ndef_now;
    if (i < start) continue;
    uint32_t di = i - start;
    if (di >= ndef_now) continue;
    Value dv = defs->items[di];
    if (v_is_ptr(dv) && v_ptr(dv)->tt == T_FUNCTION)
      dv = pyl_call(vm, dv, co->stack + fb, i);  // 别名实参：pyl_call_kw delta 校正承接
    co->stack[fb + i] = dv;  // B 轨：下标写，thunk 重入免疫
  }
  for (uint32_t j = 0; j < nkw; j++) {  // 每轮重取 kw_defaults 并防 thunk 改属性后越界
    Function* fnk = FN();
    List* kd = fnk ? fnk->kw_defaults : nullptr;
    if (!kd || kd->size == 0) break;
    Value mask_val = kd->items[0];
    if (!kwdef_has_bit(mask_val, j)) continue;
    if (co->stack[fb + firstfree + j] != VAL_UNDEF) continue;
    uint32_t dpos = 1;
    for (uint32_t q = 0; q < j; q++)
      if (kwdef_has_bit(mask_val, q)) dpos++;
    Value dv = dpos < kd->size ? kd->items[dpos] : VAL_NONE;
    if (v_is_ptr(dv) && v_ptr(dv)->tt == T_FUNCTION)
      dv = pyl_call(vm, dv, co->stack + fb, params);  // 前缀 = 全部位置形参（已绑定）
    co->stack[fb + firstfree + j] = dv;  // B 轨：下标写
  }
  // 必填实参复查（kw 匹配之后——纯 kw 调用的 x 等在此已填；哨兵 VAL_UNDEF = 必填，VAL_NONE 是合法默认值 None）。
  {
    const char* miss[256] = {};
    uint32_t nmiss = 0;
    for (uint32_t i = 0; i < params && nmiss < 256; i++) {
      if (co->stack[fb + i] != VAL_UNDEF) continue;
      const char* pname = "?";
      if (p->param_names && i < p->nparam_names && p->param_names[i]) pname = p->param_names[i]->data;
      miss[nmiss++] = pname;
    }
    if (nmiss) {
      char names[480];
      missing_names(names, sizeof names, miss, nmiss);
      pyl_error(vm, EXC_TYPE, "%s() missing %u required positional argument%s: %s",
                p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"),
                nmiss, nmiss == 1 ? "" : "s", names);
    }
    nmiss = 0;
    for (uint32_t j = 0; j < nkw && nmiss < 256; j++) {
      if (co->stack[fb + firstfree + j] != VAL_UNDEF) continue;
      const char* kname = "?";
      if (p->kwonly_names && j < p->nkwonly && p->kwonly_names[j]) kname = p->kwonly_names[j]->data;
      miss[nmiss++] = kname;
    }
    if (nmiss) {
      char names[480];
      missing_names(names, sizeof names, miss, nmiss);
      pyl_error(vm, EXC_TYPE, "%s() missing %u required keyword-only argument%s: %s",
                p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"),
                nmiss, nmiss == 1 ? "" : "s", names);
    }
  }
  for (uint32_t i = firstfree + nkw; i < p->maxstack; i++) co->stack[fb + i] = VAL_UNDEF;
}

static int push_pyframe(VM& vm, uint32_t func_idx, Function* fn, uint32_t nargs, Handle<Dict> kw,
                        bool init_ret) {
  Coroutine* co = vm.co;
  Proto* p = fn->p;
  check_frame_push_depth(vm, co, "push_pyframe");
  stack_grow(vm, co, func_idx + 1 + p->maxstack);
  CallInfo* ci = ci_alloc(vm);
  ci->func = co->stack + func_idx;
  ci->base = co->stack + func_idx + 1;
  ci->proto = p;
  ci->saved_pc = p->code;
  ci->next = nullptr;
  ci->prev = co->ci;
  co->ci->next = ci;
  co->ci = ci;
  co->active_frames++;
  ci->frame_top = func_idx + 1 + p->maxstack;
  ci->entry_top = co->stack_top;  // 压帧前顶（precall 已保证 ≥ func+nargs+2：调用区完整入根）
  // 调试元数据清零（last_line+mon_id 相邻，一次 8 字节写；PY_START 在首条指令头惰性分发）
  { uint64_t dbg0 = 0; memcpy(&ci->last_line, &dbg0, sizeof dbg0); }
  // T_TYPE 原地 __init__ 帧：self 在 bind_args 之前读（`def __init__(*args)` 会把整个实参区
  // 打包进 base[0]，之后取就变成 tuple）。该槽已链入 co->ci，bind_args 内默认值 thunk 触发
  // 的 GC 会经 gc_trav_coroutine 的 init_self 根就地改写它。
  ci->init_self = init_ret ? co->stack[func_idx + 1] : VAL_NONE;
  if (init_ret) ci_set_init_ret(ci);
  // 快路径：定参无关键字无变参——直接单趟写 VAL_UNDEF 并抬升 stack_top，跳过 VAL_NONE 预清和 bind_args。
  if (nargs == p->numparams && !kw && !p->is_vararg && !p->has_kwargs && p->nkwonly == 0) {
    const uint32_t from = func_idx + 1 + nargs;
    for (uint32_t i = from; i < ci->frame_top; i++) co->stack[i] = VAL_UNDEF;
    if (ci->frame_top > co->stack_top) {
      co->stack_top = ci->frame_top;
      if (ci->frame_top > co->dead_wm) co->dead_wm = ci->frame_top;
    }
    return PRE_PY_FRAME;
  }
  // P0 抬升契约：帧窗 [args_end, frame_top) 即刻清窗——默认值 thunk 嵌套 pyl_call（含 gc_check 安全点）发生在 bind_args 尾清之前，未写区曾以旧帧残留充当活根
  stack_raise_top(co, ci->frame_top, func_idx + 1 + nargs);
  bind_args(vm, func_idx, fn, nargs, kw);
  return PRE_PY_FRAME;
}

// bytes/bytearray 共体
static Value bytes_ctor(VM& vm, bool mut, uint32_t args_base, Value a0, int nargs) {
  if (nargs == 0)
    return mut ? v_ptrv(pyl_new_bytearray(vm, nullptr, 0))
               : v_ptrv(pyl_new_bytes(vm, "", 0));
  if (v_is_ptr(a0) && v_ptr(a0)->tt == T_STR) {
    Str* s = (Str*)v_ptr(a0);
    if (nargs >= 2) {  // bytes('中', 'gbk'[, 'strict'])
      Value ve = vm.co->stack[args_base + 1];
      if (!(v_is_ptr(ve) && v_ptr(ve)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "bytes() encoding must be str");
      Str* errs = nullptr;
      if (nargs >= 3) {
        Value vr = vm.co->stack[args_base + 2];
        if (!(v_is_ptr(vr) && v_ptr(vr)->tt == T_STR))
          pyl_error(vm, EXC_TYPE, "bytes() errors must be str");
        errs = (Str*)v_ptr(vr);
      }
      Bytes* b = pyl_codec_encode(vm, s, (Str*)v_ptr(ve), errs);
      if (mut) return v_ptrv(pyl_new_bytearray(vm, b->data, b->len));
      return v_ptrv(b);
    }
    return mut ? v_ptrv(pyl_new_bytearray(vm, s->data, s->len))
               : v_ptrv(pyl_new_bytes(vm, s->data, s->len));
  }
  if (v_is_memview(a0)) {
    // memoryview 轮：bytes/bytearray 对视图跨步也收——C 序拉平拷贝
    MemView* mv = (MemView*)v_ptr(a0);
    if (mv_is_released(mv))
      pyl_error(vm, EXC_VALUE, "operation forbidden on released memoryview object");
    uint64_t total = (uint64_t)mv->len * mv->itemsize;
    if (total > 0x7FFFFFFFull) pyl_error(vm, EXC_OVERFLOW, "memoryview: byte length overflow");
    uint32_t n = (uint32_t)total;
    if (mv->contig & 1) {
      if (mut) return v_ptrv(pyl_new_bytearray(vm, mv->data, n));
      return v_ptrv(pyl_new_bytes(vm, mv->data, n));
    }
    ByteArray* tmp = pyl_new_bytearray(vm, nullptr, 0);
    bytearray_reserve(vm, tmp, n ? n : 1);
    for (uint32_t i = 0; i < mv->len; i++)
      memcpy(tmp->data + (size_t)i * mv->itemsize, mv_flat_addr(mv, (int64_t)i), mv->itemsize);
    tmp->size = n;
    if (mut) return v_ptrv(tmp);
    return v_ptrv(pyl_new_bytes(vm, tmp->data, n));
  }
  {
    const uint8_t* d = nullptr;  // R12
    uint32_t n;
    if (pyl_buffer_view(vm, a0, &d, &n))
      return mut ? v_ptrv(pyl_new_bytearray(vm, d, n)) : v_ptrv(pyl_new_bytes(vm, d, n));
  }
  int64_t n;
  if (v_as_int64(vm, a0, &n)) {
    if (n < 0) pyl_error(vm, EXC_VALUE, "negative count");
    if (n > 0x3FFFFFFF) pyl_error(vm, EXC_OVERFLOW, "bytes too large");
    if (mut) {
      ByteArray* b = pyl_new_bytearray(vm, nullptr, 0);
      bytearray_reserve(vm, b, (uint32_t)(n ? n : 1));
      if (n) memset(b->data, 0, (size_t)n);
      b->size = (uint32_t)n;
      return v_ptrv(b);
    }
    Bytes* b = (Bytes*)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (size_t)n);
    if (n) memset(b->data, 0, (size_t)n);
    b->len = (uint32_t)n;
    b->hash = 0;
    return v_ptrv(b);
  }
  // 迭代组装：先入 bytearray（跨迭代挂根），immutable 收尾一次转 Bytes
  Root<Value> pb(vm, v_ptrv(pyl_new_bytearray(vm, nullptr, 0)));  // 跨迭代（iternext 可重入）保活
  {
    IterGuard ig(vm, a0);
    Value out;
    while (true) {
      if (!ig.next(&out)) break;
      int64_t bv;
      if (!v_as_int64(vm, out, &bv) || bv < 0 || bv > 255)
        pyl_error(vm, EXC_VALUE, "bytes must be in range(0, 256)");
      // bytearray 可搬：取元素回调里会跑 GC，裸指针每轮从根槽重取
      bytearray_push(vm, (ByteArray*)v_ptr(pb.get()), (uint8_t)bv);
    }
  }
  {
    ByteArray* b = (ByteArray*)v_ptr(pb.get());
    return mut ? pb.get() : v_ptrv(pyl_new_bytes(vm, b->data, b->size));
  }
}

// memoryview(obj)（本次轮）：bytes|bytearray → 1 维 'B' 视图
static Value mv_ctor(VM& vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
  if (nargs > 1)
    pyl_error(vm, EXC_TYPE, "memoryview() takes at most 1 argument (%d given)", nargs);
  Value a0 = nargs == 1 ? vm.co->stack[args_base] : VAL_UNDEF;
  if (kw && kw->esize) {
    // P1：原遍历界是 ecap——[esize,ecap) 是分配器未清零尾段，垃圾值呈指针形态时 v_is_ptr 通过→野指针读（项目铁律"dict 遍历一律 esize"，全仓唯一违例点）
    for (uint32_t i = 0; i < kw->esize; i++) {
      if (kw->entries[i].k == VAL_UNDEF) continue;
      Value k = kw->entries[i].k, kv = kw->entries[i].v;
      if (v_is_ptr(k) && v_ptr(k)->tt == T_STR && str_eq((Str*)v_ptr(k), pyl_str_c(vm, "object"))) {
        if (nargs == 1)
          pyl_error(vm, EXC_TYPE, "memoryview() got multiple values for argument 'object'");
        a0 = kv;
      } else {
        Str* sn = v_is_ptr(k) && v_ptr(k)->tt == T_STR ? (Str*)v_ptr(k) : nullptr;
        pyl_error(vm, EXC_TYPE, "memoryview() got an unexpected keyword argument '%.*s'",
                  sn ? (int)sn->len : 1, sn ? sn->data : "?");
      }
    }
  }
  if (a0 == VAL_UNDEF)
    pyl_error(vm, EXC_TYPE, "memoryview() missing required argument 'object' (pos 1)");
  if (v_is_memview(a0)) {
    MemView* src = (MemView*)v_ptr(a0);
    if (mv_is_released(src))
      pyl_error(vm, EXC_VALUE, "operation forbidden on released memoryview object");
    // 复用 mv_derive：Queue 槽视图及链上派生视图的 owner 必须指向父视图（而非绕过父
    // released 检查直接共享底层 owner），否则父视图释放后子视图仍可读写已复用槽位。
    return mv_derive(vm, src, src->data, src->len, src->readonly, mv_shape(src), mv_strides(src));
  }
  if (v_is_byteslike(a0) || (v_is_ptr(a0) && (v_ptr(a0)->tt == T_ARRAY || v_ptr(a0)->tt == T_SHARED)))
    return v_ptrv(pyl_new_memview(vm, a0));
  pyl_error(vm, EXC_TYPE, "memoryview: a bytes-like object is required, not '%s'",
            pyl_type_name(vm, a0));
}

static Value prim_type_call(VM& vm, Type* t, uint32_t args_base, int nargs, Handle<Dict> kw = {}) {
  Value a0 = nargs > 0 ? vm.co->stack[args_base] : VAL_NONE;
  switch (t->prim_kind) {
    case PK_RANGE: {
      // 承接——原 reg_native("range") 后注册覆盖 prim_type，致 isinstance(x, range)不可用
      Value ks = VAL_UNDEF, kst = VAL_UNDEF, kp = VAL_UNDEF;
      if (kw) {
        dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "start"), &ks);
        dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "stop"), &kst);
        dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "step"), &kp);
      }
      if (nargs > 3) pyl_error(vm, EXC_TYPE, "range() takes at most 3 arguments");
      Value start = VAL_UNDEF, stop = VAL_UNDEF, step = VAL_UNDEF;
      if (nargs == 1) stop = vm.co->stack[args_base];
      else if (nargs == 2) {
        start = vm.co->stack[args_base];
        stop = vm.co->stack[args_base + 1];
      } else if (nargs == 3) {
        start = vm.co->stack[args_base];
        stop = vm.co->stack[args_base + 1];
        step = vm.co->stack[args_base + 2];
      }
      if (ks != VAL_UNDEF) {
        if (start != VAL_UNDEF) pyl_error(vm, EXC_TYPE, "range() got multiple values for 'start'");
        start = ks;
      }
      if (kst != VAL_UNDEF) {
        if (stop != VAL_UNDEF) pyl_error(vm, EXC_TYPE, "range() got multiple values for 'stop'");
        stop = kst;
      }
      if (kp != VAL_UNDEF) {
        if (step != VAL_UNDEF) pyl_error(vm, EXC_TYPE, "range() got multiple values for 'step'");
        step = kp;
      }
      if (stop == VAL_UNDEF) pyl_error(vm, EXC_TYPE, "range expected at least 1 argument, got 0");
      int64_t a[3] = {0, 0, 1};
      if (start != VAL_UNDEF && !v_as_int64(vm, start, &a[0]))
        pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer",
                  pyl_type_name(vm, start));
      if (!v_as_int64(vm, stop, &a[1]))
        pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer",
                  pyl_type_name(vm, stop));
      if (step != VAL_UNDEF && !v_as_int64(vm, step, &a[2]))
        pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer",
                  pyl_type_name(vm, step));
      return v_ptrv(pyl_new_range(vm, a[0], a[1], a[2]));
    }
    case PK_INT: {
      Value base_kw = VAL_UNDEF;
      if (kw) dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, "base"), &base_kw);
      if (nargs == 0 && base_kw == VAL_UNDEF) return pyl_int(vm, 0);
      if (nargs >= 2 || base_kw != VAL_UNDEF) {  // int(str, base=)
        if (nargs > 2 || (nargs >= 2 && base_kw != VAL_UNDEF))
          pyl_error(vm, EXC_TYPE, "int() got multiple values for argument 'base'");
        if (nargs < 1) pyl_error(vm, EXC_TYPE, "int() missing string argument");
        if (!(v_is_ptr(a0) && v_ptr(a0)->tt == T_STR))
          pyl_error(vm, EXC_TYPE, "int() can't convert non-string with explicit base");
        Value bv = base_kw != VAL_UNDEF ? base_kw : vm.co->stack[args_base + 1];
        int64_t base = 0;
        if (!v_as_int64(vm, bv, &base))
          pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer",
                    pyl_type_name(vm, bv));
        if (base != 0 && (base < 2 || base > 36))
          pyl_error(vm, EXC_VALUE, "int() base must be >= 2 and <= 36, or 0");
        Str* s = (Str*)v_ptr(a0);
        bool ok = false;
        BigInt* b = bi_from_int_literal(vm, s->data, s->len, (int)base, &ok);
        if (!ok)
          pyl_error(vm, EXC_VALUE, "invalid literal for int() with base %lld: '%s'",
                    (long long)base, s->data);
        return bi_canonical(vm, b);
      }
      if (v_is_int(a0)) return a0;
      if (v_is_bigint(a0)) return a0;
      if (v_is_decimal(a0)) return dec_to_int(vm, (Decimal*)v_ptr(a0));
      int64_t i;
      if (v_as_int64(vm, a0, &i)) return pyl_int(vm, i);
      if (v_is_double(a0)) {
        double d = v_dbl(a0);
        if (d != d || d >= 9.2e18 || d <= -9.2e18)
          pyl_error(vm, EXC_OVERFLOW, "cannot convert float to int");
        return pyl_int(vm, (int64_t)d);  // 截断向零（CPython 语义）
      }
      if (v_is_ptr(a0) && v_ptr(a0)->tt == T_STR) {
        Str* s = (Str*)v_ptr(a0);
        int64_t i2;
        if (str_to_int64(s->data, s->len, &i2)) return pyl_int(vm, i2);
        bool ok = false;
        BigInt* b = bi_from_dec(vm, s->data, s->len, &ok);
        if (ok) return bi_canonical(vm, b);
        pyl_error(vm, EXC_VALUE, "invalid literal for int() with base 10: '%s'", s->data);
      }
      if (v_is_ptr(a0) && v_ptr(a0)->tt == T_INSTANCE) {
        Instance* in = (Instance*)v_ptr(a0);
        Value self = a0;
        Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__int__"));
        if (f == VAL_UNDEF) f = type_find_attr(vm, in->type, pyl_rstr(vm, RID_INDEX));
        if (f != VAL_UNDEF) return pyl_call(vm, f, &self, 1);
      }
      pyl_error(vm, EXC_TYPE, "int() argument must be a number or a string, not '%s'", pyl_type_name(vm, a0));
    }
    case PK_FLOAT: {
      if (nargs == 0) return v_dblv(0.0);
      if (v_is_double(a0)) return a0;
      if (v_is_decimal(a0))
        return v_dblv(dec_to_double(vm, (Decimal*)v_ptr(a0)));
      if (v_is_ptr(a0) && v_ptr(a0)->tt == T_STR) {
        Str* s = (Str*)v_ptr(a0);
        double d;
        if (str_to_double(s->data, s->len, &d)) return v_dblv(d);
        pyl_error(vm, EXC_VALUE, "could not convert string to float: '%s'", s->data);
      }
      if (v_is_bigint(a0))  // 超 1.8e308 抛 OverflowError（bi_to_double）
        return v_dblv(bi_to_double(vm, (BigInt*)v_ptr(a0)));
      int64_t i;
      if (v_as_int64(vm, a0, &i)) return v_dblv((double)i);
      if (v_is_ptr(a0) && v_ptr(a0)->tt == T_INSTANCE) {
        Instance* in = (Instance*)v_ptr(a0);
        Value self = a0;
        Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__float__"));
        if (f == VAL_UNDEF) f = type_find_attr(vm, in->type, pyl_str_c(vm, "__int__"));
        if (f != VAL_UNDEF) return pyl_call(vm, f, &self, 1);
      }
      pyl_error(vm, EXC_TYPE, "float() argument must be a number or a string, not '%s'", pyl_type_name(vm, a0));
    }
    case PK_STR:
      if (nargs == 0) return v_ptrv(pyl_str_new(vm, "", 0, false));
      if (nargs >= 2 && (v_is_byteslike(a0) || v_is_memview(a0))) {
        Value ve = vm.co->stack[args_base + 1];
        if (!(v_is_ptr(ve) && v_ptr(ve)->tt == T_STR))
          pyl_error(vm, EXC_TYPE, "str() decoding of bytes requires str encoding");
        Str* errs = nullptr;
        if (nargs >= 3) {
          Value vr = vm.co->stack[args_base + 2];
          if (!(v_is_ptr(vr) && v_ptr(vr)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "str() errors must be str");
          errs = (Str*)v_ptr(vr);
        }
        const uint8_t* d = nullptr;  // R12
        uint32_t n;
        if (v_is_memview(a0) && !(((MemView*)v_ptr(a0))->contig & 1)) {
          // 视图非连续：CPython PyUnicode_FromEncodedObject 专款 TypeError（非 BufferError）
          pyl_error(vm, EXC_TYPE, "decoding to str: need a bytes-like object, memoryview found");
        }
        if (!pyl_buffer_view(vm, a0, &d, &n))  // 视图：C 连续限定 + released 检查（本轮）
          pyl_error(vm, EXC_TYPE, "str() argument must be str or bytes-like");
        return v_ptrv(pyl_codec_decode(vm, d, n, (Str*)v_ptr(ve), errs));
      }
      return v_ptrv(pyl_strvalue(vm, a0));
    case PK_BOOL:
      if (nargs == 0) return VAL_FALSE;
      return pyl_truthy(vm, a0) ? VAL_TRUE : VAL_FALSE;
    case PK_DECIMAL: {
      if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "Decimal takes at most 1 positional argument");
      if (kw && kw->elive)
        pyl_error(vm, EXC_TYPE, "Decimal takes no keyword arguments");
      if (nargs == 0) return dec_construct(vm, v_ptrv(pyl_str_c(vm, "0")), nullptr);
      return dec_construct(vm, a0, nullptr);
    }
    case PK_DECCTX:
      return dec_ctx_construct(vm, args_base, nargs, kw);
    case PK_U32STR:
      return u32str_ctor(vm, args_base, nargs, kw);
    case PK_CSVDIALECT:
      return csv_dialect_construct(vm, args_base, nargs, kw);
    case PK_CSVREADER:
    case PK_CSVWRITER:
      pyl_error(vm, EXC_TYPE, "cannot create '%s' instances",
                t->name ? t->name->data : "csv type");
    case PK_PLUGIN:  // v5：插件类型只可由插件 new_object 产出；脚本侧直接实例化报错
      pyl_error(vm, EXC_TYPE, "cannot create '%s' instances",
                t->name ? t->name->data : "plugin");
    case PK_LIST: {
      if (nargs == 0) return v_ptrv(pyl_new_list(vm));
      Root<List> l(vm, pyl_new_list(vm));  // 迭代源可为生成器/实例：跨 resume 必须挂根
      IterGuard ig(vm, a0);  // L3：迭代器挂根（循环体现无重入，纵深防御+范式统一）
      Value out;
      while (true) {
        if (!ig.next(&out)) break;
        list_push(vm, l, out);
      }
      return v_ptrv(l);
    }
    case PK_DICT: {
      // 恒返回新字典：此前 dict(d) 直接把 d 原样返回——dict(d) is d 为 True，改"副本"影响原件
      if (nargs > 1) pyl_error(vm, EXC_TYPE, "dict expected at most 1 argument, got %d", nargs);
      Root<Dict> d(vm, pyl_new_dict(vm));  // L3：构造窗守卫化（stress+poison 实证位）
      if (nargs == 1) {
        // mappingproxy（类 __dict__ 视图）：按底层字典拷贝（CPython dict(mp) 同）；视图由实参槽保活
        if (v_is_ptr(a0) && v_ptr(a0)->tt == T_MAPPINGPROXY) a0 = v_ptrv(((MappingProxy*)v_ptr(a0))->d);
        a0 = pyl_payload(vm, a0, PK_DICT);  // dict 子类实例：按载荷（实例留在实参槽上保活）
        if (v_is_ptr(a0) && v_ptr(a0)->tt == T_DICT) {
          Root<Value> ps(RootLocalTag{}, vm, a0);  // 键可能是实例：dict_set 跑 __hash__ / __eq__，期间源字典保活并随搬迁更新
          for (uint32_t i = 0; i < ((Dict*)v_ptr(a0))->esize; i++) {  // 每轮重取：源字典可能在上一轮 __hash__ 中被搬迁
            Dict* src = (Dict*)v_ptr(a0);
            if (src->entries[i].k == VAL_UNDEF) continue;
            // 键、值先按位拷出并钉住（dict_set 可重入：用户 __hash__ 可能改写源字典）
            Value k = src->entries[i].k, v = src->entries[i].v;
            Root<Value> pk(vm, k);
            Root<Value> pv(vm, v);
            dict_set(vm, ::pyl::root_arg(vm, d), k, v);
          }
        } else {
          // dict(iterable_of_pairs)：键值对序列构造（含生成器）
          IterGuard ig(vm, a0);
          Root<Value> pk2(vm, VAL_NONE), pv2(vm, VAL_NONE);
          Value kv;
          while (true) {
            if (!ig.next(&kv)) break;
            if (!(v_is_ptr(kv) && (v_ptr(kv)->tt == T_TUPLE || v_ptr(kv)->tt == T_LIST) &&
                  ((v_ptr(kv)->tt == T_TUPLE) ? ((Tuple*)v_ptr(kv))->len : ((List*)v_ptr(kv))->size) == 2))
              pyl_error(vm, EXC_TYPE, "dict() expects a dict or an iterable of (k, v) pairs");
            Value k2 = v_ptr(kv)->tt == T_TUPLE ? ((Tuple*)v_ptr(kv))->items[0] : ((List*)v_ptr(kv))->items[0];
            Value v2 = v_ptr(kv)->tt == T_TUPLE ? ((Tuple*)v_ptr(kv))->items[1] : ((List*)v_ptr(kv))->items[1];
            pk2.rebind(k2);  // kv 为可变 list 时，k2.__hash__ 可清空该 list 并 GC
            pv2.rebind(v2);
            dict_set(vm, ::pyl::root_arg(vm, d), k2, v2);
          }
        }
      }
      if (kw) {
        for (uint32_t i = 0; i < kw->esize; i++) {  // nogc: 每轮只调 dict_set（键为 str，不重入）
          Value kk, vv;
          {
            NoGCGuard ng(vm);
            Dict* kwc = kw.raw(ng);
            if (kwc->entries[i].k == VAL_UNDEF) continue;
            kk = kwc->entries[i].k;
            vv = kwc->entries[i].v;
          }
          if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "keywords must be strings");
          dict_set(vm, ::pyl::root_arg(vm, d), kk, vv);
        }
      }
      return v_ptrv(d);
    }
    case PK_TUPLE: {
      if (nargs == 0) return v_ptrv(pyl_new_tuple(vm, nullptr, 0));
      Root<List> l(vm, pyl_new_list(vm));
      IterGuard ig(vm, a0);  // L3：同 PK_LIST
      Value out;
      while (true) {
        if (!ig.next(&out)) break;
        list_push(vm, l, out);
      }
      return v_ptrv(pyl_new_tuple(vm, l->items, l->size));
    }
    case PK_SET: {  // set / frozenset：类型对象区分 frozen
      bool frozen = t == vm.frozenset_type;
      Root<Set> s(vm, pyl_new_set(vm, frozen));  // L3：构造窗守卫化
      if (nargs > 0) {  // 构造期直接写键表（绕过 frozen 写保护）
        IterGuard ig(vm, a0);
        Value out;
        while (true) {
          if (!ig.next(&out)) break;
          dict_set(vm, ::pyl::root_arg(vm, s->items), out, VAL_NONE);
        }
      }
      return v_ptrv(s);
    }
    case PK_BYTES: case PK_BYTEARRAY:
      return bytes_ctor(vm, t->prim_kind == PK_BYTEARRAY, args_base, a0, nargs);
    case PK_MEMVIEW:  // memoryview(obj)（本次轮；kw 仅 object=）
      return mv_ctor(vm, args_base, nargs, kw);
    case PK_ARRAY:
      return arr_type_construct(vm, args_base, nargs, kw);
    case PK_SLICE: {  // slice([start,] stop[, step])：类对象暴露后的构造承接（原 reg_native("slice")，
                      // range/type 同病理同修）。槽位原样存（3.12+ 不收窄：None=缺省，其余任意值——
                      // 使用期才在 slice_bounds 解包；step 0 亦使用期报）
      if (kw && kw->elive) pyl_error(vm, EXC_TYPE, "slice() takes no keyword arguments");
      if (nargs == 0) pyl_error(vm, EXC_TYPE, "slice expected at least 1 argument, got 0");
      if (nargs > 3) pyl_error(vm, EXC_TYPE, "slice expected at most 3 arguments, got %d", nargs);
      Value start, stop;
      if (nargs == 1) {
        start = VAL_NONE;
        stop = a0;
      } else {
        start = a0;
        stop = vm.co->stack[args_base + 1];
      }
      Value step = nargs >= 3 ? vm.co->stack[args_base + 2] : VAL_NONE;
      return v_ptrv(pyl_new_slice(vm, start, stop, step));
    }
    case PK_PROPERTY: case PK_CLASSMETHOD: case PK_STATICMETHOD:  // 描述符三件套真类型化轮
      return pyl_descr_construct(vm, args_base, nargs, kw, t->prim_kind);
    case PK_TYPE: {
      // type 改类对象暴露后的构造承接——default 落 VAL_UNDEF 会写空槽，必须显式接住
      if (nargs == 3) return pyl_create_class_call(vm, args_base, nargs, kw);
      if (nargs != 1) pyl_error(vm, EXC_TYPE, "type() takes 1 or 3 arguments");
      return pyl_type_of(vm, a0);
    }
    case PK_MODULE: {
      // types.ModuleType(name)：建未注册模块（importlib.machinery 动态子模块用）
      if (nargs < 1 || !(v_is_ptr(a0) && v_ptr(a0)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "module() argument 1 must be str, not %s",
                  pyl_type_name(vm, a0));
      Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
      m->name = nullptr;
      m->globals = nullptr;
      m->name = (Str*)v_ptr(a0);
      m->globals = pyl_new_dict(vm);
      gc_barrier(vm, (GCObject*)m, v_ptrv(m->name));  // 清扫期 Module 出生即 OLD、name 可为幼年 Str
      gc_barrier(vm, (GCObject*)m, v_ptrv(m->globals));  // 清扫期 Module 出生即 OLD
      dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "__name__"), a0);
      return v_ptrv(m);
    }
    case PK_NONE: {
      if (nargs != 0 || (kw && kw->elive))
        pyl_error(vm, EXC_TYPE, "NoneType takes no arguments");
      return VAL_NONE;
    }
    default:
      pyl_error(vm, EXC_TYPE, "cannot create '%s' instances",
                t->name ? t->name->data : "object");
  }
}

// hops：precall 内部转发（T_BOUND 插 self / wrapper 解包 / 元类 __call__ / 实例 __call__）的递归层数
static int precall(VM& vm, uint32_t func_idx, uint32_t nargs, Handle<Dict> kw, uint32_t hops = 0) {
  if (hops > 1000)
    pyl_error(vm, EXC_RECURSION, "maximum recursion depth exceeded while calling a Python object");
  CallDepthGuard call_depth_guard(vm, "precall");
  ReentryGuard reentry_guard(vm, "precall");
  Coroutine* co = vm.co;
  stack_grow(vm, co, func_idx + nargs + 2 + 64);
  // 参数区必须计入 stack_top
  stack_raise_top(co, func_idx + nargs + 2, func_idx + 1 + nargs);
  Value f = co->stack[func_idx];
  if (f == VAL_UNDEF) pyl_error(vm, EXC_NAME, "local variable referenced before assignment");
  if (!v_is_ptr(f)) pyl_error(vm, EXC_TYPE, "'%s' object is not callable", pyl_type_name(vm, f));
  GCObject* o = v_ptr(f);
  switch (o->tt) {
    case T_WEAKREF: {
      co->stack[func_idx] = ((WeakRef*)o)->referent;
      return PRE_NATIVE_DONE;
    }
    case T_NATIVE: {
      // native 调用边界 = RootScope 边界：fn 内为了跨 pyl_call 挂的临时根在返回时全部释放；
      // 返回值先写入扫描栈槽（co->stack[func_idx]）再收口，因此不会悬空。
      uint32_t roots0 = co->roots_n;
      Value r;
      if (__builtin_expect(vm.mon != nullptr && vm.mon->profile_c_active != 0, 0)) {
        Proto* cp = vm.co->ci->proto;
        uint32_t coff = 0;
        if (cp && cp->code && vm.co->ci->saved_pc > cp->code)
          coff = (uint32_t)(vm.co->ci->saved_pc - cp->code) - 1;
        r = mon_native_call(vm, ((Native*)o)->fn, func_idx + 1, (int)nargs, kw, f, cp, coff);
      } else {
        r = ((Native*)o)->fn(vm, func_idx + 1, (int)nargs, kw);
      }
      co->stack[func_idx] = r;
      co->roots_n = roots0;
      return PRE_NATIVE_DONE;
    }
    case T_LRU: {
      uint32_t roots0 = co->roots_n;
      Value r = lru_call(vm, func_idx, (int)nargs, kw);
      co->stack[func_idx] = r;
      co->roots_n = roots0;
      return PRE_NATIVE_DONE;
    }
    case T_BOUND: {
      Bound* b = (Bound*)o;
      memmove(vm.co->stack + func_idx + 2, vm.co->stack + func_idx + 1, nargs * sizeof(Value));
      vm.co->stack[func_idx + 1] = b->self;
      vm.co->stack[func_idx] = b->func;
      return precall(vm, func_idx, nargs + 1, kw, hops + 1);
    }
    case T_FUNCTION: {
      Function* fn = (Function*)o;
      if (fn->p->flags & PF_GENERATOR) {  // 生成器：创建即挂起，不执行
        // 以下 la / g 建出即写回栈槽（g 引用 la），其间只有分配——不入根（_tmp）
        List* la = pyl_new_list_tmp(vm);
        // la 到被 g->gen_args 接住之前只有 push/pyl_new_coroutine_tmp 的分配——不是 GC 点
        for (uint32_t i = 0; i < nargs; i++) list_push(vm, la, co->stack[func_idx + 1 + i]);
        Coroutine* g = pyl_new_coroutine_tmp(vm, f, ::pyl::root_arg<List>(vm, la));
        g->asyncgen = (fn->p->flags & PF_ASYNCGEN) ? 1 : 0;
        if (kw) {
          // 首帧 bind_args 消费——曾整体丢掉致 await a2(1, y=2) 的 y 落默认参
          stack_grow(vm, g, la->size + 3);
          // P0：初栈/扩容段已 nil 填充（pyl_new_coroutine_tmp/stack_grow），占位区[0..size] 不再是未初始化 malloc——纯抬升即可
          g->stack[1 + la->size] = kw.value();
          stack_raise_top(g, 2 + la->size, 2 + la->size);
        }
        co->stack[func_idx] = v_ptrv(g);
        gc_safepoint_blocked(vm);  // 调用点是显式 safepoint（生成器创建/类型构造）
        return PRE_NATIVE_DONE;
      }
      return push_pyframe(vm, func_idx, fn, nargs, kw);
    }
    case T_WRAPPER: {
      Wrapper* w = (Wrapper*)o;
      if (w->kind == W_STATICMETHOD) {  // staticmethod 可自调（3.10+）：解包原函数
        co->stack[func_idx] = w->a;
        return precall(vm, func_idx, nargs, kw, hops + 1);
      }
      if (w->kind == W_CLASSMETHOD)  // CPython 同：classmethod 对象不可自调（须经属性访问绑定）
        pyl_error(vm, EXC_TYPE, "'classmethod' object is not callable");
      pyl_error(vm, EXC_TYPE, "'property' object is not callable");
    }
    case T_TYPE: {
      Type* t = (Type*)o;
      bool skip_meta_call = vm.meta_call_skip == f;
      vm.meta_call_skip = VAL_UNDEF;
      if (t->prim_kind != 0xFF) {
        uint32_t roots0 = co->roots_n;
        Value pr = prim_type_call(vm, t, func_idx + 1, (int)nargs, kw);
        co->stack[func_idx] = pr;
        co->roots_n = roots0;
        return PRE_NATIVE_DONE;
      }
      Type* mt = t->meta ? t->meta : vm.prim_types[PK_TYPE];
      if (mt != vm.prim_types[PK_TYPE] && !skip_meta_call) {
        Value cf = VAL_UNDEF;
        Type* definer = nullptr;
        for (uint32_t i = 0; i < mt->nmro; i++) {
          if (mt->mro[i]->dict && dict_get_str(vm, ::pyl::root_arg(vm, mt->mro[i]->dict), pyl_rstr(vm, RID_CALL), &cf)) {
            definer = mt->mro[i];
            break;
          }
        }
        if (cf != VAL_UNDEF && v_is_ptr(cf) && definer != vm.prim_types[PK_TYPE] &&
            definer != vm.object_type) {
          uint8_t cft = v_ptr(cf)->tt;
          if (cft == T_FUNCTION) {
            memmove(vm.co->stack + func_idx + 2, vm.co->stack + func_idx + 1, nargs * sizeof(Value));
            vm.co->stack[func_idx + 1] = v_ptrv(t);
            vm.co->stack[func_idx] = cf;
            return precall(vm, func_idx, nargs + 1, kw, hops + 1);
          }
          if (cft == T_TYPE || cft == T_NATIVE || cft == T_BOUND || cft == T_INSTANCE) {
            co->stack[func_idx] = cf;
            return precall(vm, func_idx, nargs, kw, hops + 1);
          }
        }
      }
      // 元类（class M(type)）
      if (type_is_meta(vm, t)) {
        co->stack[func_idx] = pyl_create_class_as(vm, v_ptrv(t), func_idx + 1, (int)nargs, kw);
        return PRE_NATIVE_DONE;
      }
      // UAF 修复：下方 stack[func_idx]=instv 会摘除 Type 的唯一栈根（表达式形态 type('X',,{}) 直调时 callee 槽即全部引用）
      // nopin: in 经 instv = v_ptrv(in) 写入 co->stack[func_idx]（栈槽即根），其间没有 GC 点
      Root<Value> pt(vm, v_ptrv(t));  // 同一 pin 槽（top=func_idx+nargs+2），守卫形态
      Value instv;
      if (t->vm_flags & TF_HAS_NEW) {
        // 用户自定义了 __new__（隐式静态方法，建类时已包成 staticmethod）：以 (cls, *args, **kwds)调用。
        Value newf = type_find_attr(vm, t, pyl_rstr(vm, RID_NEW));
        if (v_is_ptr(newf) && v_ptr(newf)->tt == T_WRAPPER) newf = ((Wrapper*)v_ptr(newf))->a;
        stack_grow(vm, co, func_idx + nargs + 3);
        for (uint32_t i = nargs; i >= 1; i--)
          co->stack[func_idx + 1 + i] = co->stack[func_idx + i];  // 实参右移一位，最高写到 func_idx+nargs+1
        co->stack[func_idx + 1] = v_ptrv(t);
        Value obj = kw ? pyl_call_kw(vm, newf, co->stack + func_idx + 1, nargs + 1, kw)
                       : pyl_call(vm, newf, co->stack + func_idx + 1, nargs + 1);
        co->stack[func_idx] = obj;
        bool is_inst = false;
        if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
          Type* ot = ((Instance*)v_ptr(obj))->type;
          for (uint32_t i = 0; i < ot->nmro && !is_inst; i++) is_inst = ot->mro[i] == t;
        }
        if (!is_inst) {
          gc_safepoint_blocked(vm);
          return PRE_NATIVE_DONE;
        }
        // 实参移回原位（func_idx+1..func_idx+nargs）：下方 __init__ 的移位逻辑按原布局取实参
        for (uint32_t i = 1; i <= nargs; i++) co->stack[func_idx + i] = co->stack[func_idx + 1 + i];
        instv = obj;
      } else {
        Instance* in = (Instance*)gc_alloc_tmp(vm, T_INSTANCE, sizeof(Instance));
        in->type = t;
        gc_note_instance_finalizable(vm, (GCObject*)in);
        // 实例可能以 OLD 出生（GCS_SWEEP/禁搬窗）而类仍是幼年非搬 Type：补 OLD→幼年屏障
        gc_barrier(vm, (GCObject*)in, v_ptrv(t));
        in->attrs_version = 0;
        in->attrs = nullptr;
        instv = v_ptrv(in);
        co->stack[func_idx] = instv;
      }
      Value init = type_find_attr(vm, t, pyl_rstr(vm, RID_INIT));
      if (init != VAL_UNDEF) {
        // __init__(self, ...)：实例作为首参
        stack_grow(vm, co, func_idx + nargs + 3);
        for (uint32_t i = nargs; i >= 1; i--)
          co->stack[func_idx + 1 + i] = co->stack[func_idx + i];
        co->stack[func_idx + 1] = instv;
        // 原地压 __init__ 帧（免嵌套 pylV_execute 落点）：仅纯脚本函数且非生成器。
        // 布局与普通调用一致：callee 槽=__init__、+1=self、+2..=实参；新帧打 CI_INIT_RET，
        // OP_RETURN 以 base[0]（self）替换返回值。生成器/原生/绑定等罕见形态仍走 pyl_call。
        if (v_is_ptr(init) && v_ptr(init)->tt == T_FUNCTION &&
            !(((Function*)v_ptr(init))->p->flags & PF_GENERATOR)) {
          co->stack[func_idx] = init;  // callee 槽换成 __init__（类由 Root<Value>/实例 type 持有）
          if (push_pyframe(vm, func_idx, (Function*)v_ptr(init), nargs + 1, kw, true) == PRE_PY_FRAME) {
            return PRE_PY_FRAME;  // 解释器循环直接续跑 __init__ 帧（CI_INIT_RET/self 已由 push 设置）
          }
        }
        Value iret;
        // 与解释器 CI_INIT_RET 收尾同语义：__init__ 返回非 None 必须 TypeError（CPython 同）。
        if (kw) iret = pyl_call_kw(vm, init, co->stack + func_idx + 1, nargs + 1, kw);
        else iret = pyl_call(vm, init, co->stack + func_idx + 1, nargs + 1);
        if (iret != VAL_NONE) {
          // t 由 Root<Value> 钉住（非搬运），名称指针在 pyl_error 的 vsnprintf 阶段即被消费
          pyl_error(vm, EXC_TYPE, "%s() should return None, not '%s'",
                    t->name ? t->name->data : "?", pyl_type_name(vm, iret));
        }
      } else if ((nargs > 0 || (kw && kw->elive)) && !(t->vm_flags & TF_HAS_NEW)) {
        // CPython object.__init__ 同型：__new__ 与 __init__ 都没覆盖时多余实参才报错
        pyl_error(vm, EXC_TYPE, "%s() takes no arguments", t->name ? t->name->data : "type");
      }
      gc_safepoint_blocked(vm);
      return PRE_NATIVE_DONE;
    }
    case T_INSTANCE: {
      Instance* in = (Instance*)o;
      Value c = type_find_attr(vm, in->type, pyl_rstr(vm, RID_CALL));
      if (c == VAL_UNDEF)
        pyl_error(vm, EXC_TYPE, "'%s' object is not callable", pyl_type_name(vm, f));
      Value self = f;
      co->stack[func_idx] = c;
      for (uint32_t i = nargs; i >= 1; i--)
        co->stack[func_idx + 1 + i] = co->stack[func_idx + i];
      co->stack[func_idx + 1] = self;
      return precall(vm, func_idx, nargs + 1, kw, hops + 1);
    }
    case T_PLUGIN: {
      // v5：插件对象 __call__ 钩子。宿主设置 ext 帧上下文供 api->arg/nargs/kwarg；
      // 钩子内经 raise_exception 抛错 → 本地落点恢复上下文后重抛。
      PluginObj* po = (PluginObj*)o;
      const pyl_obj_hooks* hk = po->hooks;
      if (!hk || !PYL_OBJ_HAS(hk, call) || !hk->call)
        pyl_error(vm, EXC_TYPE, "'%s' object is not callable", pyl_type_name(vm, f));
      uint32_t roots0 = co->roots_n;
      Value pr = pyl_ext_plugin_call(vm, po, func_idx + 1, (int)nargs, kw);
      co->stack[func_idx] = pr;
      co->roots_n = roots0;
      return PRE_NATIVE_DONE;
    }
    default:
      pyl_error(vm, EXC_TYPE, "'%s' object is not callable", pyl_type_name(vm, f));
  }
}

// 异常逃出 execute 时，把本轮内联 resume 打开的生成器逐层关闭并切回入口协程。
// 只关闭停在 stop_top 之上的层：stop_top 及以下属于外层 execute，由外层帧回溯处理。
static void unwind_inline_resumes_to(VM& vm, InlineResume* stop_top, uint32_t stop_n,
                                     ResumeFrame* stop_resume_top, Coroutine* entry_co,
                                     Value exc) {
  while (vm.inl_top && vm.inl_top != stop_top) {
    InlineResume* ir = vm.inl_top;
    Coroutine* gen = ir->gen;
    if (gen) {
      // 完整展开帧链再标 CO_DEAD：残留 ci/开放 upvalue/栈槽中的幼年引用在后续 Major
      // 遍历时会指向已释放/搬迁对象（同 pyl_resume catch 收口）。
      vm.co = gen;  // close_upvals_from 按 vm.co 的栈区间归属
      while (gen->ci != &gen->base_ci) {
        CallInfo* bad = gen->ci;
        if (vm.mon_frames) mon_frame_pop_dead(vm, bad);
        close_upvals_from(vm, bad->base);
        gen->ci = bad->prev;
        if (gen->active_frames) gen->active_frames--;
        gen->ci->next = nullptr;
        ci_free(vm, bad);
      }
      stack_shrink_top(gen, 0);
      gen->status = CO_DEAD;
      gen->active_frames = 0;
      stack_shrink_top(gen, 0);  // 清理首帧参绑失败遗留的栈槽根
      gen->roots_n = 0;
      gen->err_flag = 1;
      gen->yield_value = exc;
      gc_barrier(vm, (GCObject*)gen, gen->yield_value);
      gen->pending_exc = VAL_NONE;
      gen->resume_arg = VAL_NONE;
      gen->gen_func = VAL_NONE;
      gen->gen_args = nullptr;
    }
    vm.inl_n = vm.inl_n ? vm.inl_n - 1u : 0u;
    vm.inl_top = ir->prev;
    vm.resume_top = ir->rf.prev;
    Coroutine* caller = gen ? gen->prev : ir->rf.caller;
    if (caller) {
      caller->status = CO_RUNNING;
      caller->roots_n = ir->rf.roots_n0;
      vm.co = caller;
    }
  }
  // 兜底回入口水位（unwind_find 中途抛错时计数/顶部指针可能已部分推进）
  vm.inl_top = stop_top;
  vm.inl_n = stop_n;
  vm.resume_top = stop_resume_top;
  if (entry_co && vm.co != entry_co) vm.co = entry_co;
}

// ---- 延迟 traceback：unwind 只记 (Proto*, fault)；读取 __traceback__/顶层打印才格式化 ----
static void tb_pending_clear(VM& vm) {
  vm.tb_frames_n = 0;
  vm.tb_est = 0;
}
static void tb_pending_push(VM& vm, Proto* p, uint32_t fault, bool handler) {
  if (!p || !p->lines) return;
  if (vm.tb_est >= 32000u) return;
  if (vm.tb_frames_n == vm.tb_frames_cap) {
    uint32_t nc = vm.tb_frames_cap ? vm.tb_frames_cap * 2u : 32u;
    if (nc > 4096u) return;
    TbFrame* nf = (TbFrame*)vm.alloc_fn(vm.alloc_ud, vm.tb_frames,
        (size_t)vm.tb_frames_cap * sizeof(TbFrame), (size_t)nc * sizeof(TbFrame));
    if (!nf) return;  // 展开期不抛：仅截断回溯
    vm.tb_frames = nf;
    vm.tb_frames_cap = nc;
  }
  vm.tb_frames[vm.tb_frames_n++] = TbFrame{p, fault, (uint8_t)(handler ? 1 : 0)};
  vm.tb_est += 64u;
}
static void tb_append_frame_line(VM& vm, StrBuf& out, Proto* p, uint32_t fault) {
  if (!p || !p->lines) return;
  uint32_t line = fault < p->ncode ? p->lines[fault] : 0;
  uint32_t col = (p->cols && fault < p->ncode) ? p->cols[fault] : 0;
  const char* where = p->name ? p->name->data : "<module>";
  if (line == 0)
    out.printfmt(vm, "  File \"%s\", line ?, in %s\n",
                 p->source ? p->source->data : "?", where);
  else if (col)
    out.printfmt(vm, "  File \"%s\", line %u, col %u, in %s\n",
                 p->source ? p->source->data : "?", line, col, where);
  else
    out.printfmt(vm, "  File \"%s\", line %u, in %s\n",
                 p->source ? p->source->data : "?", line, where);
}
static void tb_format_frames(VM& vm, const TbFrame* frames, uint32_t n, StrBuf& out) {
  bool tb_echoed = false;
  for (uint32_t i = 0; i < n; ++i) {
    Proto* p = frames[i].proto;
    if (!p || !p->lines) continue;
    uint32_t fault = frames[i].fault;
    if (frames[i].handler) {
      if (fault < p->ncode) tb_append_frame_line(vm, out, p, fault);
      continue;
    }
    if (out.len >= 32000u) break;
    tb_append_frame_line(vm, out, p, fault);
    uint32_t line = fault < p->ncode ? p->lines[fault] : 0;
    uint32_t col = (p->cols && fault < p->ncode) ? p->cols[fault] : 0;
    // 首帧（错误点）源码回显 + 脱字符：延迟到物化/打印时才读盘
    if (!tb_echoed && line > 0 && p->source) {
      tb_echoed = true;
      if (!vm.diag_cache_buf ||
          !vm.diag_cache_path || !str_eq(vm.diag_cache_path, p->source)) {
        if (vm.diag_cache_buf) { free(vm.diag_cache_buf); vm.diag_cache_buf = nullptr; }
        vm.diag_cache_len = 0;
        vm.diag_cache_buf = pyl_read_file(p->source->data, &vm.diag_cache_len);
        vm.diag_cache_path = p->source;
      }
      char lbuf[220];
      if (vm.diag_cache_buf &&
          pyl_diag_extract_line(vm.diag_cache_buf, vm.diag_cache_len, line, lbuf, sizeof(lbuf))) {
        uint32_t ll = (uint32_t)strlen(lbuf);
        out.put(vm, "    ", 4);
        out.put(vm, lbuf, ll);
        out.putc1(vm, '\n');
        if (col > 0) {
          out.put(vm, "    ", 4);
          for (uint32_t q = 1; q < col && q < 200; q++) out.putc1(vm, ' ');
          out.putc1(vm, '^');
          out.putc1(vm, '\n');
        }
      }
    }
  }
}
static bool tb_attach_frames(VM& vm, const TbFrame* frames, uint32_t n) {
  if (!frames || !n) return false;
  Value exc = vm.err;
  if (!v_is_ptr(exc) || v_ptr(exc)->tt != T_INSTANCE) return false;
  if (v_is_ptr(vm.mem_err) && exc == vm.mem_err) return false;
  RootScope scope(vm);
  auto es = scope.slot(exc);
  Instance* in = nullptr;
  try {
    Value ev = scope.get(es);
    pyl_inst_materialize(vm, ev);
    ev = scope.get(es);
    in = (Instance*)v_ptr(ev);
    if (!in) return false;
    inst_ensure_ext(vm, in);
    ev = scope.get(es);
    in = (Instance*)v_ptr(ev);
  } catch (const PylThrown&) {
    vm.err = scope.get(es);
    return false;
  }
  InstanceExt* ex = inst_has_ext(in) ? in->ext : nullptr;
  if (!ex) return false;
  // 重抛：既有未物化惰性帧与新的展开帧拼接（旧在前、新在后），不覆盖丢帧。
  const uint32_t old_n = (ex->tb_lazy && ex->tb_frames) ? ex->tb_n : 0;
  const uint32_t total = old_n + n;
  TbFrame* arr = (TbFrame*)vm.alloc_fn(vm.alloc_ud, nullptr, 0,
                                       (size_t)total * sizeof(TbFrame));
  if (!arr) return false;
  if (old_n) memcpy(arr, ex->tb_frames, (size_t)old_n * sizeof(TbFrame));
  memcpy(arr + old_n, frames, (size_t)n * sizeof(TbFrame));
  // 重抛：已物化的 __traceback__ 文本保存在 prefix，物化时前置拼接。
  if (!old_n && ex->tb_prefix == VAL_NONE && in->attrs) {
    Value tv;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_rstr(vm, RID_TRACEBACK), &tv) &&
        v_is_ptr(tv) && v_ptr(tv)->tt == T_STR) {
      ex->tb_prefix = tv;
      gc_barrier(vm, (GCObject*)in, tv);
    }
  }
  if (ex->tb_frames) {
    vm.alloc_fn(vm.alloc_ud, ex->tb_frames, (size_t)ex->tb_n * sizeof(TbFrame), 0);
  }
  ex->tb_frames = arr;
  ex->tb_n = total;
  ex->tb_lazy = 1;
  for (uint32_t i = old_n; i < total; ++i)
    if (arr[i].proto) gc_barrier(vm, (GCObject*)in, v_ptrv(arr[i].proto));
  return true;
}
void pyl_materialize_lazy_traceback(VM& vm, Value exc) {
  if (!v_is_ptr(exc) || v_ptr(exc)->tt != T_INSTANCE) return;
  Instance* in0 = (Instance*)v_ptr(exc);
  if (!pyl_has_lazy_traceback(in0)) return;
  RootScope scope(vm);
  auto es = scope.slot(exc);
  Value ev = scope.get(es);
  Instance* in = (Instance*)v_ptr(ev);
  InstanceExt* ex = (in && inst_has_ext(in)) ? in->ext : nullptr;
  if (!ex || !ex->tb_lazy) return;
  StrBuf sb;
  sb.init();
  sb.nofail = 1;
  SbGuard sbg(vm, sb);
  if (v_is_ptr(ex->tb_prefix) && v_ptr(ex->tb_prefix)->tt == T_STR) {
    Str* ps = (Str*)v_ptr(ex->tb_prefix);
    sb.put(vm, ps->data, ps->len);
  }
  tb_format_frames(vm, ex->tb_frames, ex->tb_n, sb);
  Str* text = sb.finish(vm, false);
  Value tv = v_ptrv(text);
  scope.pin(tv);
  ev = scope.get(es);
  pyl_inst_materialize(vm, ev);
  ev = scope.get(es);
  in = (Instance*)v_ptr(ev);
  if (!in->attrs) {
    in->attrs = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject*)in, v_ptrv(in->attrs));
  }
  ev = scope.get(es);
  in = (Instance*)v_ptr(ev);
  dict_set_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_rstr(vm, RID_TRACEBACK), tv);
  ev = scope.get(es);
  in = (Instance*)v_ptr(ev);
  pyl_discard_lazy_traceback(vm, in);
}

// ---- 异常回溯：查零开销异常表；命中返回 true 并设置入口状态 ----
static inline void vm_clear_err_pending(VM& vm) {
  vm.err_pending = 0;
  if (vm.gc.heap) vm.gc.heap->errors().clear();
}

static bool unwind_find(VM& vm, CallInfo* entry_ci, CallInfo** ci_io, Value** base_io,
                        Proto** proto_io, Instruction** pc_io) {
  // 【隐式不变量声明】下方沿途使用/尾端写出的 ci->base 派生裸指针（base）跨 vm.tb.printfmt / dict_set(__traceback__) 等调用后仍有效，依赖两条全局事实：(a) 仅对非当前运行中的挂起协程执行 stack_shrink_memory（当前协程 vm.co 栈只涨不缩）；(b) 窗口内无用户代码可跑。任一事实被未来变更打破时，此处须改为恒稳 ci 重取。
  // nogc: 本循环只做异常表查找/记录帧/attach 惰性帧，不执行脚本代码（物化延后到显式读取/打印）
  for (;;) {
    CallInfo* ci = vm.co->ci;
    if (ci == entry_ci) return false;  // 本层 execute 责任边界
    if (ci == &vm.co->base_ci && vm.inl_top && vm.inl_top->gen == vm.co) {
      InlineResume* ir = vm.inl_top;
      Coroutine* gen = vm.co;
      Coroutine* caller = gen->prev;
      // 先完成协程回切与状态复位（不可抛），再做可分配的 PEP 479 转换：转换抛错
      // （如 OOM）时协程/内联栈已一致，不会留下 CO_RUNNING 的悬滞生成器（审计-16 C4）。
      gen->status = CO_DEAD;
      gen->active_frames = 0;
      stack_shrink_top(gen, 0);  // 清理首帧参绑失败遗留的栈槽根
      gen->roots_n = 0;
      gen->err_flag = 1;
      gen->pending_exc = VAL_NONE;
      gen->resume_arg = VAL_NONE;
      gen->gen_func = VAL_NONE;
      gen->gen_args = nullptr;
      vm.inl_n--;
      vm.inl_top = ir->prev;
      vm.resume_top = ir->rf.prev;
      if (caller) {
        caller->status = CO_RUNNING;
        caller->roots_n = ir->rf.roots_n0;
        vm.co = caller;
      }
      vm.err = gen_stopiter_to_runtime(vm, vm.err);  // PEP 479：内联路径同 pyl_resume 口径
      if (ir->op == (uint8_t)PY_RESUME_CLOSE && pyl_exc_is_genexit(vm, vm.err)) {
        // close() 中 GeneratorExit 正常穿出生成器：同 m_gen_close 吞掉并返回 None。
        gen->yield_value = VAL_NONE;
        gen->err_flag = 0;
        tb_pending_clear(vm);
        vm.tb.len = 0;
        vm.err = VAL_NONE;
        vm_clear_err_pending(vm);
        vm.mon_throw = 0;
        if (caller && caller->ci) {
          CallInfo* cci = caller->ci;
          cci->base[ir->reg] = VAL_NONE;
          *ci_io = cci;
          *base_io = cci->base;
          *proto_io = cci->proto;
          *pc_io = ir->caller_pc;
          return true;
        }
      }
      gen->yield_value = vm.err;
      gc_barrier(vm, (GCObject*)gen, gen->yield_value);
      continue;  // 回到循环顶部：ci 取调用方当前帧，继续 unwind
    }
    Proto* p = ci->proto;
    if (p && ci->saved_pc > p->code) {
      uint32_t fault = (uint32_t)(ci->saved_pc - p->code) - 1;
      for (int t = (int)p->ntry - 1; t >= 0; t--) {
        TryBlock* tb = &p->tryb[t];
        if (fault >= tb->start && fault < tb->end) {
          close_upvals_from(vm, ci->base + tb->depth);
          stack_shrink_top(vm.co, ci->frame_top);
          Value* base = ci->base;
          for (uint32_t i = tb->depth; i < p->maxstack; i++) base[i] = VAL_UNDEF;
          base[tb->depth] = vm.err;
          // 最近捕获异常快照（sys.exc_info / traceback 模块用；GC 根见 gc.cpp）
          if (vm.err != vm.mem_err) vm.last_exc = vm.err;
          // 捕获帧自身只记录帧行（CPython traceback 含传播帧）；文本延迟到读取/打印时物化。
          if (p->lines && fault < p->ncode) tb_pending_push(vm, p, fault, true);
          if (v_is_ptr(vm.err) && v_ptr(vm.err)->tt == T_INSTANCE && vm.tb_frames_n > 0 &&
              vm.err != vm.mem_err) {
            tb_attach_frames(vm, vm.tb_frames, vm.tb_frames_n);
          }
          tb_pending_clear(vm);
          vm.tb.len = 0;
          vm_clear_err_pending(vm);
          mon_exception_handled(vm, ci, tb->handler);  // nogc: 紧随 return true，无下一轮迭代
          *ci_io = ci; *base_io = ci->base; *proto_io = p; *pc_io = p->code + tb->handler;
          return true;
        }
      }
      if (p->lines) {
        tb_pending_push(vm, p, fault, false);
      }
    }
    mon_unwind_frame(vm, ci);  // 调试：PY_UNWIND + 帧缓存失效（须在归还 CallInfo 之前）
    close_upvals_from(vm, ci->base);
    vm.co->ci = ci->prev;
    if (vm.co->active_frames) vm.co->active_frames--;
    vm.co->ci->next = nullptr;
    stack_shrink_top(vm.co, (vm.co->ci == &vm.co->base_ci)
                                ? (uint32_t)(ci->func - vm.co->stack)
                                : ci->entry_top);
    if (vm.co->ci != &vm.co->base_ci) {
      for (Value* s = ci->base; s < vm.co->stack + ci->entry_top; s++)
        *s = VAL_NONE;
    }
    ci_free(vm, ci);
  }
}

// ---- 执行循环 ----
#if !defined(PYL_NO_COMPUTED_GOTO) && (defined(__GNUC__) || defined(__clang__))
#define PYL_COMPUTED_GOTO 1
#endif

static inline uint32_t type_mro_stamp(VM& vm, Type* t) {
  if (t->mro_epoch != vm.type_dict_epoch) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < t->nmro; i++) {
      Type* c = t->mro[i];
      // 类型不可搬，且 MRO 项被 gc_trav_type 强引用 ⇒ 类存活期间地址稳定；类型死亡后
      // 地址复用由 IC 的 addr 代际守卫（旧槽整批失效），不会出现"旧类指纹命中新类"。
      uint64_t id = (uint64_t)(uintptr_t)c;
      h = (h ^ (uint32_t)(id ^ (id >> 32))) * 16777619u;
      h = (h ^ (c && c->dict ? c->dict->version : 0)) * 16777619u;
    }
    t->mro_stamp = h;
    t->mro_epoch = vm.type_dict_epoch;
  }
  return t->mro_stamp;
}

static inline bool inst_attrs_miss_str(VM& vm, Value obj, Str* name) {
  if (!v_is_ptr(obj) || v_ptr(obj)->tt != T_INSTANCE) return true;
  Instance* in = (Instance*)v_ptr(obj);
  if (in->shape && !in->attrs) return shape_find_slot(in->shape, name) < 0;  // shape 快速模式
  Dict* ad = in->attrs;
  if (!ad || ad->elive == 0) return true;
  uint64_t km = dict_key_bloom_bit(str_hash_lazy(name));
  if ((ad->key_bloom & km) != km) {
#ifdef PYLUA_APICHECK
    if (dict_find_index_str(vm, ::pyl::root_arg(vm, ad), name) >= 0) {
      fprintf(stderr, "pylua apicheck: Dict::key_bloom false negative for '%s'\n", name->data);
      abort();
    }
#endif
    return true;
  }
  return dict_find_index_str(vm, ::pyl::root_arg(vm, ad), name) < 0;
}

static inline Str* kname(VM& vm, Proto* p, uint32_t idx) {
  if (idx >= p->nk)
    pyl_error(vm, EXC_RUNTIME, "invalid bytecode: constant index out of range");
  Value kv = p->k[idx];
  if (!v_is_ptr(kv) || v_ptr(kv)->tt != T_STR)
    pyl_error(vm, EXC_RUNTIME, "invalid bytecode: attribute name is not a string");
  return (Str*)v_ptr(kv);
}

// 首帧懒启动（CO_NEW + gen_func）：复刻 pyl_resume 的实参搬运/kw 拆包/push_pyframe，
// 调用前 vm.co 已切到 g 且 g->status == CO_RUNNING。完成后 g->pc 指向入口首指令。
static void inl_resume_prepare_first_frame(VM& vm, Coroutine* g) {
  List* la = g->gen_args;
  uint32_t n = la ? la->size : 0;
  stack_grow(vm, g, n + 2 + 64);
  g->stack[0] = g->gen_func;
  for (uint32_t i = 0; i < n; i++) g->stack[1 + i] = la->items[i];
  Root<Dict> kwr(vm, VAL_NONE);
  if (g->stack_top == 2 + n && v_is_ptr(g->stack[1 + n]) &&
      v_ptr(g->stack[1 + n])->tt == T_DICT) {
    kwr.set(g->stack[1 + n]);
    g->yield_value = g->stack[1 + n];
    gc_barrier(vm, (GCObject*)g, g->yield_value);
    g->stack[1 + n] = VAL_NONE;
  }
  Handle<Dict> kw = kwr.handle();
  stack_shrink_top(g, 1 + n);
  Function* fn = (Function*)v_ptr(g->gen_func);
  g->gen_func = VAL_NONE;
  g->gen_args = nullptr;
  push_pyframe(vm, 0, fn, n, kw);
  g->yield_value = VAL_NONE;
  g->pc = g->ci->proto->code;
}

static inline bool inl_resume_begin(VM& vm, Coroutine* g, Instruction* pc_at, uint8_t reg,
                                    uint8_t mode, uint8_t op, Value arg, InlineResume** ir_out) {
  const bool first = (g->status == CO_NEW && g->gen_func != VAL_NONE);
  if (first) {
    // 未启动 throw/close（需要原生死亡/GeneratorExit 语义）仍走完整 pyl_resume。
    if (g->pending_exc != VAL_NONE) return false;
    if (op == (uint8_t)PY_RESUME_THROW || op == (uint8_t)PY_RESUME_CLOSE) return false;
  } else {
    if (g->status != CO_SUSPENDED || !g->pc) return false;
    if (g->gen_func != VAL_NONE) return false;
    if (g->pending_exc != VAL_NONE && op != (uint8_t)PY_RESUME_THROW &&
        op != (uint8_t)PY_RESUME_CLOSE)
      return false;
  }
  if (vm.inl_n >= (uint32_t)(sizeof(vm.inl_pool) / sizeof(vm.inl_pool[0]))) return false;
  // 与 pyl_resume 同一条不变式：即将运行 ⇒ 挂起期"无需扫描"的标记作废。内联 resume 绕过
  // pyl_resume，若不在此复位，生成器先前被扫描成 may_young=0 后，内联期间新写入栈/根的幼年
  // 引用会在下次 minor 被 gc_rescan_coroutines 跳扫，young 清空后留下悬垂 Value。
  g->may_young = 1;
  InlineResume* ir = &vm.inl_pool[vm.inl_n++];
  ir->prev = vm.inl_top;
  ir->gen = g;
  ir->caller_pc = pc_at;
  ir->reg = reg;
  ir->mode = mode;
  ir->op = op;
  ir->gen_roots_n0 = g->roots_n;
  ir->rf.prev = vm.resume_top;
  ir->rf.native_depth = vm.native_depth;
  ir->rf.co = g;
  ir->rf.caller = vm.co;
  ir->rf.roots_n0 = vm.co->roots_n;   // 调用方协程的 RootScope 水位
  vm.resume_top = &ir->rf;
  vm.inl_top = ir;
  g->prev = vm.co;
  vm.co->status = CO_NORMAL;
  g->status = CO_RUNNING;
  vm.co = g;
  g->resume_arg = arg;
  if (v_is_ptr(arg)) gc_barrier(vm, (GCObject*)g, arg);
  if (mode == 1) vm.inl_call_count++;
  *ir_out = ir;
  if (first) {
    inl_resume_prepare_first_frame(vm, g);
    return true;
  }
  if (g->pending_exc != VAL_NONE) {
    // throw/close 注入：恢复点即异常点。以 PylThrown 进入当前 pylV_execute 的异常落点，
    // unwind_find 从生成器当前帧（saved_pc 指向 yield 后）按异常表回溯，可被生成器自身
    // try 块捕获，或跨内联边界传播给调用方。
    vm.err = g->pending_exc;
    vm.err_pending = 1;
    vm.mon_throw = 1;
    g->pending_exc = VAL_NONE;
    throw PylThrown{};
  }
  return true;
}

// 内联 close()：构造 GeneratorExit 并注入挂起生成器。返回 true 表示已切入生成器循环
// （调用方应转去执行 vm.co 的 pc）；false 表示回落 native m_gen_close。pyl_genexit_new
// 可能重入（GeneratorExit 构造走 pyl_call），返回后调用方须重取栈/帧指针。
static bool inl_try_close_generator(VM& vm, Value selfv, Instruction* pc_at, uint8_t reg) {
  if (!v_is_ptr(selfv) || v_ptr(selfv)->tt != T_COROUTINE) return false;
  Coroutine* rg = (Coroutine*)v_ptr(selfv);
  const uint32_t pool_cap = (uint32_t)(sizeof(vm.inl_pool) / sizeof(vm.inl_pool[0]));
  if (rg->status != CO_SUSPENDED || rg->gen_func != VAL_NONE || vm.inl_n >= pool_cap)
    return false;
  Root<Coroutine> rgr(vm, rg);
  Value gx = pyl_genexit_new(vm);  // 可重入：重入期间生成器状态可能变化
  {
    NoGCGuard ng(vm);
    rg = rgr.raw(ng);
  }
  if (rg->status != CO_SUSPENDED || rg->gen_func != VAL_NONE) return false;
  rg->pending_exc = gx;
  gc_barrier(vm, (GCObject*)rg, gx);
  InlineResume* ir = nullptr;
  if (inl_resume_begin(vm, rg, pc_at, reg, 1, (uint8_t)PY_RESUME_CLOSE, VAL_NONE, &ir))
    return true;
  rg->pending_exc = VAL_NONE;
  return false;
}

// 内联 resume 切回（生成器 yield / 耗尽 / 异常三种出口共用）。
static inline void inl_resume_end(VM& vm, InlineResume* ir, bool has_value, Value v) {
  Coroutine* g = ir->gen;
  vm.inl_n--;
  vm.inl_top = ir->prev;
  vm.resume_top = ir->rf.prev;
  Coroutine* caller = g->prev;
  caller->status = CO_RUNNING;
  vm.co = caller;
  g->roots_n = ir->gen_roots_n0;      // 生成器内创建、未随返回值上交的临时根
  caller->roots_n = ir->rf.roots_n0;  // 调用方 RootScope 水位恢复
  if (has_value) caller->ci->base[ir->reg] = v;  // 跨 co 栈写：值即将由调用方帧持有
}

// 解释器主循环的返回状态：Returned = 正常返回（含未捕获错误经 err_pending 带出）；
// Yielded = 协程让出（状态已写回协程字段，调用方 pyl_resume 负责收口）。
struct ExecOutcome {
  Value val;
  uint8_t yielded;
};

// ---- OP_CONCAT 冷路径拆出，避免 SbGuard RAII 污染 pylV_execute 主循环 ----
static PYL_MM_NOINLINE void vm_op_concat_slow(VM& vm, uint32_t a, uint32_t b, uint32_t c) {
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // P1-2：迭代中 pyl_strvalue 经 __str__ 可抛（含非 PylThrown）
  for (uint32_t r = b; r <= c; r++) {
    Value rv = vm.co->ci->base[r];  // B 轨：逐项经恒稳 ci 重取（__str__ 可重入搬栈）
    chk_def(vm, rv);
    Str* s = pyl_strvalue(vm, rv);
    sb.put(vm, s->data, s->len);
  }
  Value sv = v_ptrv(sb.finish(vm, false));
  vm.co->ci->base[a] = sv;  // B 轨：写回经恒稳 ci
}

static ExecOutcome pylV_execute(VM& vm, Instruction* pc0, CallInfo* entry_ci) {
  vm.reentry_seq++;  // 传不钉契约：自此可能跑脚本（指令尾 gc_check 可重入）
  uint32_t pause_depth0 = vm.pause_n;  // 活动 GcPause 守卫本层深度：出口断言/落点恢复
  // 内联 resume 池的本层水位：异常会跳过内联切回点的 inl_n--，落点按此行恢复
  uint32_t inl_n0 = vm.inl_n;
  InlineResume* inl_top0 = vm.inl_top;
  ResumeFrame* resume_top0 = vm.resume_top;
  Coroutine* entry_co = vm.co;
  uint32_t roots_n0 = entry_co->roots_n;  // 精确根水位：异常抛弃的 RootScope 在此收口
  uint32_t addr_root_n0 = vm.addr_root_n;   // Root<Value> 水位：落点摘除被抛弃帧的局部根
  CallInfo* ci = vm.co->ci;
  Proto* proto = ci->proto;
  Value* base = ci->base;
  Instruction* pc = pc0;
  uint32_t volatile mon_cb0 = vm.mon ? vm.mon->in_cb_mask : 0;
  uint32_t ext = 0;  // OP_EXTEND 累积的属性名常量下标高位（紧邻属性指令读取后清零）
  bool inject_pending = vm.err_pending != 0;

#ifdef PYL_COMPUTED_GOTO
#define VM_DISPATCH(op) goto *disp[op]
#define VM_CASE(name) L_##name:
#ifndef PYL_VM_TRACE
#define VM_BREAK() { ci = vm.co->ci; base = ci->base; proto = ci->proto; cur_disp = vm.mon_active ? disp_mon : disp_fast; continue; }
#define DISPATCH_NEXT() do { inst = *pc; ci->saved_pc = pc + 1; op = (Op)(inst & 0x7F); pc++; goto *cur_disp[op]; } while (0)
#else
#define VM_BREAK() { ci = vm.co->ci; base = ci->base; proto = ci->proto; continue; }
#define DISPATCH_NEXT() continue
#endif
#else
#define VM_DISPATCH(op) goto switch_dispatch
#define VM_CASE(name) case OP_##name:
#define VM_BREAK() { ci = vm.co->ci; base = ci->base; proto = ci->proto; break; }
#define DISPATCH_NEXT() continue
#endif

#ifdef PYL_COMPUTED_GOTO
  static_assert(OP_COUNT == 92, "sync disp[] and 128-slot padding");
#define BAD8 &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode
  static void* disp[128] = {
    &&L_MOVE, &&L_LOADK, &&L_LOADI, &&L_LOADNIL, &&L_LOADTRUE, &&L_LOADFALSE,
    &&L_GETGLOBAL, &&L_SETGLOBAL, &&L_GETUPVAL, &&L_SETUPVAL,
    &&L_GETFIELD, &&L_SETFIELD, &&L_GETTABLE, &&L_SETTABLE, &&L_SELF,
    &&L_NEWLIST, &&L_LIST_APPEND, &&L_NEWTUPLE, &&L_NEWDICT, &&L_DICT_INSERT, &&L_SETDEF,
    &&L_CLOSURE, &&L_CALL, &&L_CALL_LIST, &&L_RETURN, &&L_CLOSE,
    &&L_ADD, &&L_SUB, &&L_MUL, &&L_DIV, &&L_IDIV, &&L_MOD, &&L_POW, &&L_NEG,
    &&L_BAND, &&L_BOR, &&L_BXOR, &&L_SHL, &&L_SHR, &&L_BNOT, &&L_NOT, &&L_LEN,
    &&L_CONCAT, &&L_IN,
    &&L_ISEQ, &&L_ISNE, &&L_ISLT, &&L_ISLE, &&L_ISGT, &&L_ISGE, &&L_ISID,
    &&L_JMP, &&L_JMPF, &&L_JMPT,
    &&L_GETITER, &&L_FORITER,
    &&L_RAISE, &&L_RERAISE,
    &&L_YIELD, &&L_RESUMEVAL,
    &&L_NEWSET, &&L_SET_INSERT,
    &&L_SETKWDEF,
    &&L_ISNONE,
    &&L_TRYGETFIELD, &&L_TRYGETTABLE,
    &&L_TAILCALL,
    &&L_EXTEND,
    &&L_TOSTR,
    &&L_TOREPR,
    &&L_FCMPLT, &&L_FCMPLE, &&L_FCMPGT, &&L_FCMPGE, &&L_FCMPEQ, &&L_FCMPNE,
    &&L_ADDI, &&L_SUBI, &&L_MULI,
    &&L_IADDI, &&L_ISUBI, &&L_IMULI,
    &&L_FORPREP, &&L_FORLOOP,
    &&L_ADD_II, &&L_SUB_II, &&L_MUL_II,
    &&L_ADD_FF, &&L_SUB_FF, &&L_MUL_FF,
    &&L_GETTABLE_LIST_I,
    &&L_SETTABLE_LIST_I,
    BAD8, BAD8, BAD8, BAD8, &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode,
  };
#undef BAD8
#ifndef PYL_VM_TRACE
#define disp_fast disp
#define MON8 &&L_mon_head, &&L_mon_head, &&L_mon_head, &&L_mon_head, &&L_mon_head, &&L_mon_head, &&L_mon_head, &&L_mon_head
#define MON32 MON8, MON8, MON8, MON8
  static void* disp_mon[128] = { MON32, MON32, MON32, MON32 };
#undef MON32
#undef MON8
  void** cur_disp = vm.mon_active ? disp_mon : disp_fast;
#endif
#endif

#define R(i) base[i]
#if defined(PYL_COMPUTED_GOTO) && !defined(PYL_VM_TRACE)
#define SYNC() do { ci = vm.co->ci; base = ci->base; proto = ci->proto; cur_disp = vm.mon_active ? disp_mon : disp_fast; } while (0)
#else
#define SYNC() do { ci = vm.co->ci; base = ci->base; proto = ci->proto; } while (0)
#endif

  for (;;) {  // 外层重入环：异常展开后回到循环头部重新进入内层 dispatch
    try {
    if (inject_pending) {
      // 生成器 throw/close 注入：恢复点即异常点（直接回溯，不经非局部跳转）
      // unwind_find 内部可分配/写 __traceback__（OOM/用户回调异常）；捕获后保留原异常。
      inject_pending = false;
      const Value injected = vm.err;
      bool handled = false;
      try {
        mon_raise_landing(vm);  // 调试：注入异常同样按 RAISE 分发
        handled = unwind_find(vm, entry_ci, &ci, &base, &proto, &pc);
      } catch (...) {
        vm.err = injected;  // 回溯诊断失败：保留原异常，放弃回溯
        vm.err_pending = 1;
      }
      if (!handled) {
        unwind_inline_resumes_to(vm, inl_top0, inl_n0, resume_top0, entry_co, vm.err);
        if (vm.co == entry_co) entry_co->roots_n = roots_n0;
        pyl_gc_pause_exit_check(vm, pause_depth0, "pylV_execute");
        return ExecOutcome{vm.err, 0};
      }
    }
    ext = 0;  // 重入循环（首进 / 异常展开后 unwind 回跳）复位 EXTEND 累积
    for (;;) {
#if defined(PYL_COMPUTED_GOTO) && !defined(PYL_VM_TRACE)
    Instruction inst = *pc;
    ci->saved_pc = pc + 1;
    Op op = (Op)(inst & 0x7F);
    cur_disp = vm.mon_active ? disp_mon : disp_fast;
    pc++;
    goto *cur_disp[op];
  L_mon_head: {
    uint32_t mon_off = (uint32_t)((pc - 1) - proto->code);
    if (mon_instruction_head(vm, proto, ci, mon_off)) {
      ci = vm.co->ci;
      base = ci->base;
      proto = ci->proto;
    }
    cur_disp = vm.mon_active ? disp_mon : disp_fast;
    goto *disp_fast[op];
  }
#else
    Instruction inst = *pc;
    ci->saved_pc = pc + 1;
    Op op = (Op)(inst & 0x7F);
    // 调试事件：LINE / INSTRUCTION（回调可能执行脚本并搬栈——重载 ci/base 后继续执行本条指令，
    // 不重新分发：INSTRUCTION 重复分发会自我循环）
    if (__builtin_expect(vm.mon_active != 0, 0)) {
      uint32_t mon_off = (uint32_t)(pc - proto->code);
      if (mon_instruction_head(vm, proto, ci, mon_off)) {
        ci = vm.co->ci;
        base = ci->base;
        proto = ci->proto;
      }
    }
#ifdef PYL_VM_TRACE
    {
      char tb[128];
      int tn = snprintf(tb, sizeof(tb), "[vm] pc=%u op=%s A=%d B=%d C=%d\n",
                        (uint32_t)(pc - proto->code), op_name(op), (int)i_a(inst), (int)i_b(inst), (int)i_c(inst));
      if (tn > 0) { if (tn > (int)sizeof(tb) - 1) tn = (int)sizeof(tb) - 1; _write(2, tb, (unsigned)tn); }
    }
    {
      extern thread_local uintptr_t pyl_dbg_dead_ptrs[512];
      extern thread_local unsigned pyl_dbg_dead_n;
      if (pyl_dbg_dead_n) {
        char tb2[192];
        unsigned cnt = pyl_dbg_dead_n < 512 ? pyl_dbg_dead_n : 512;
        Coroutine* c0 = vm.co;
        for (uint32_t si = 0; si < c0->stacksize; si++) {
          Value sv = c0->stack[si];
          if (!v_is_ptr(sv)) continue;
          uintptr_t sp = (uintptr_t)v_ptr(sv);
          for (unsigned di = 0; di < cnt; di++)
            if (pyl_dbg_dead_ptrs[di] == sp) {
              int tn2 = snprintf(tb2, sizeof(tb2),
                  "[vm] SENTINEL-HIT: dead-dict %p referenced by stack[%u]%s top=%u (before op above)\n",
                  (void*)sp, si, (si >= c0->stack_top) ? " (ABOVE TOP)" : "", c0->stack_top);
              if (tn2 > 0) _write(2, tb2, (unsigned)tn2);
              break;
            }
        }
      }
    }
#endif
    pc++;
#ifdef PYL_COMPUTED_GOTO
    goto *disp[op];
#else
    goto switch_dispatch;
#endif
#ifndef PYL_COMPUTED_GOTO
  switch_dispatch:
    switch (op) {
#endif
#endif
    VM_CASE(MOVE) {
      Value v = R(i_b(inst));
      if (v == VAL_UNDEF && !i_k(inst)) chk_def(vm, v);
      R(i_a(inst)) = v;
      DISPATCH_NEXT();  // 纯寄存器操作：无分配/无重入，ci/base/proto 不可能变
    }
    VM_CASE(LOADK) {
      uint32_t bx = i_bx(inst);
      if (bx >= proto->nk) pyl_error(vm, EXC_RUNTIME, "invalid bytecode: constant index out of range");
      R(i_a(inst)) = proto->k[bx];
      DISPATCH_NEXT();  // 纯读常量
    }
    VM_CASE(LOADI) R(i_a(inst)) = v_int48(i_sbx(inst)); DISPATCH_NEXT();
    VM_CASE(LOADNIL) {
      // B=count：语句边界区间清零（B=0 为旧字节码的单寄存器形态，保持兼容）
      uint32_t a = i_a(inst), cnt = i_b(inst);
      if (cnt == 0) { R(a) = VAL_NONE; DISPATCH_NEXT(); }
      for (uint32_t i = 0; i < cnt; i++) base[a + i] = VAL_NONE;
      DISPATCH_NEXT();
    }
    VM_CASE(LOADTRUE) R(i_a(inst)) = VAL_TRUE; DISPATCH_NEXT();
    VM_CASE(LOADFALSE) R(i_a(inst)) = VAL_FALSE; DISPATCH_NEXT();

    VM_CASE(GETGLOBAL) {
      Function* fn = (Function*)v_ptr(*ci->func);
      Dict* env = (Dict*)v_ptr(*fn->upvals[0]->slot);
      Str* name = kname(vm, proto, i_bx(inst));
      ICSlot* ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
      if (env && ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic) && ic->kind == 5 &&
          ic->ver1 == env->gen && ic->key1 == ic_ptr_key((GCObject*)env) &&
          ic->key2 == (uintptr_t)name) {
        uint32_t ei = ic->aux;
        if (env->entries && ei < env->esize && env->entries[ei].k == v_ptrv(name)) {
          R(i_a(inst)) = env->entries[ei].v;
          DISPATCH_NEXT();  // IC 命中：纯寄存器读，无重入
        }
      }
      // IC：env+name+双版本 命中直取（kind3 值缓存——builtins 回退 aux=0 用 env->gen，大 env 溢出 aux=1 用 env->version）
      if (env && ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic) && ic->kind == 3 &&
          ic->key1 == ic_ptr_key((GCObject*)env) &&
          ic->key2 == (uintptr_t)name &&
          ic->ver1 == (ic->aux ? env->version : env->gen) &&
          ic->ver2 == vm.builtins->version) {
        R(i_a(inst)) = ic->val;
        DISPATCH_NEXT();  // 同上
      }
      Value out;
      // globals 为 generic 时 dict_find_index_str 会重入键 __eq__（可清空/缩容/rehash env），
      // 返回的裸下标 ei 在重入后不再可信 → 改用按内容查找并跳过基于下标的 IC 回填
      // （审计-11 H8；builtins 回退路径不变）。
      bool env_generic = env && env->generic;
      int32_t ei = -1;
      if (env_generic) {
        bool got = dict_get_str(vm, ::pyl::root_arg(vm, env), name, &out);
        base = ci->base;
        if (got) {
          R(i_a(inst)) = out;
          continue;
        }
      } else if (env) {
        ei = dict_find_index_str(vm, ::pyl::root_arg(vm, env), name);
      }
      base = ci->base;
      env = (Dict*)v_ptr(*((Function*)v_ptr(*ci->func))->upvals[0]->slot);
      if (!env_generic && ei >= 0 && env && env->entries && (uint32_t)ei < env->esize) {
        out = env->entries[ei].v;
        if (env->esize <= 0xFFFF) {  // 槽位化回填（key1=env 地址 + aux=下标；不持 GC 引用免 barrier）
          ic->key1 = ic_ptr_key((GCObject*)env);
          ic->aux = (uint32_t)ei;
          ic->key2 = (uintptr_t)name;
          ic->ver1 = env->gen;
          ic->val = VAL_NONE;  // 从 kind=3 切换时不滞留旧 GC 引用
          ic->kind = 5;
          ic_fill(vm, ic);
        } else {
          ic->key1 = ic_ptr_key((GCObject*)env);
          ic->key2 = (uintptr_t)name;
          ic->ver1 = env->version;
          ic->ver2 = vm.builtins->version;
          ic->aux = 1;
          ic->val = out;
          ic->kind = 3;
          ic_fill(vm, ic);
          gc_barrier(vm, (GCObject*)proto, out);
        }
        R(i_a(inst)) = out;
      } else if (dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), name, &out)) {
        // builtins->generic 时 dict_get_str 可重入键 __eq__（搬迁 GC + 搬栈）：先重载 base 与
        // env 再回填 IC/写寄存器——旧 env 解引用与旧 base 写都是 from-space 悬垂访问。
        // env 可为空（upvals[0] 未绑定字典）：上方查找已按空处理，回填 IC 也必须跳过，
        // 否则 ic_ptr_key/env->version 直接解引用空指针。
        base = vm.co->ci->base;
        env = (Dict*)v_ptr(*((Function*)v_ptr(*ci->func))->upvals[0]->slot);
        if (env) {
          ic->key1 = ic_ptr_key((GCObject*)env);
          ic->key2 = (uintptr_t)name;
          ic->ver1 = env->gen;
          ic->ver2 = vm.builtins->version;
          ic->aux = 0;
          ic->val = out;
          ic->kind = 3;
          ic_fill(vm, ic);
          gc_barrier(vm, (GCObject*)proto, out);
        }
        R(i_a(inst)) = out;
      } else {
        pyl_error(vm, EXC_NAME, "name '%s' is not defined", name->data);
      }
      continue;
    }
    VM_CASE(SETGLOBAL) {
      Value val = R(i_a(inst));
      chk_def(vm, val);
      Function* fn = (Function*)v_ptr(*ci->func);
      Dict* env = (Dict*)v_ptr(*fn->upvals[0]->slot);
      Str* name = kname(vm, proto, i_bx(inst));
      ICSlot* ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
      // kind9：全局写槽缓存（key1=env 地址，key2=name*，ver1=env->gen，aux=entry 下标）。
      // 同键更新不改 gen（仅新键/清墓碑触发 rehash 才 ++）：命中直写 entries[ei].v，
      // version++ 维持 GETGLOBAL kind3（builtins 值缓存）的失效依据。
      if (env && ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic) && ic->kind == 9 &&
          ic->key1 == ic_ptr_key((GCObject*)env) && ic->key2 == (uintptr_t)name &&
          ic->ver1 == env->gen) {
        uint32_t ei = ic->aux;
        if (ei < env->esize && env->entries[ei].k == v_ptrv(name)) {
          env->entries[ei].v = val;
          env->version++;
          gc_barrier(vm, (GCObject*)env, val);
          continue;  // 纯载荷写 + 屏障：无分配/无重入
        }
      }
      if (!env)
        pyl_error(vm, EXC_NAME, "name '%s' is not defined", name->data);  // upvals[0] 未绑定字典
      dict_set_str(vm, ::pyl::root_arg(vm, env), name, val);
      base = vm.co->ci->base;  // dict_set_str 走既有键时常规路径不重入；泛型键 __eq__ 可重入，恒稳重取
      fn = (Function*)v_ptr(*ci->func);
      env = (Dict*)v_ptr(*fn->upvals[0]->slot);
      if (env && !env->generic && env->esize <= 0xFFFF) {
        // 非 generic：dict_find_index_str 是纯 memcmp 快路径（无重入），裸 env 可安全回填
        int32_t ei = dict_find_index_str(vm, ::pyl::root_arg(vm, env), name);
        if (ei >= 0) {
          ic->key1 = ic_ptr_key((GCObject*)env);
          ic->key2 = (uintptr_t)name;
          ic->ver1 = env->gen;
          ic->aux = (uint32_t)ei;
          ic->val = VAL_NONE;  // 不持 GC 引用
          ic->kind = 9;
          ic_fill(vm, ic);
        }
      }
      VM_BREAK();
    }
    VM_CASE(GETUPVAL) {
      Function* fn = (Function*)v_ptr(*ci->func);
      Value v = *fn->upvals[i_b(inst)]->slot;
      chk_def(vm, v);
      R(i_a(inst)) = v;
      VM_BREAK();
    }
    VM_CASE(SETUPVAL) {
      Value val = R(i_a(inst));
      chk_def(vm, val);
      Function* fn = (Function*)v_ptr(*ci->func);
      Upvalue* u = fn->upvals[i_b(inst)];
      *u->slot = val;
      gc_barrier(vm, (GCObject*)u, val);
      VM_BREAK();
    }

    VM_CASE(GETFIELD) {
      Value obj = R(i_b(inst));
      chk_def(vm, obj);
#ifdef PYLUA_APICHECK
      {
        char wb[80];
        snprintf(wb, sizeof(wb), "GETFIELD.%s.r%u",
                 proto->name ? proto->name->data : "?", (unsigned)i_b(inst));
        gc_apicheck_value(vm, obj, wb, &R(i_b(inst)));
      }
#endif
      uint32_t kx = (ext << 8) | i_c(inst); ext = 0;  // EXTEND 高位拼低 8 位；随即清零
      uintptr_t fp_m = 0, fp_v = 0;
      uint64_t ver_type = 0, ver_attrs = 0;
      Str* name = kname(vm, proto, kx);
      ICSlot* ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
      if (ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic)) {
        switch (ic->kind) {
          case 6:
          case 7: {
            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
              Instance* in0 = (Instance*)v_ptr(obj);
              if (!in0->attrs && ic->key2 == (uintptr_t)name &&
                  ic->key1 == ic_shape_key(in0) &&
                  ic->ver1 == type_mro_stamp(vm, in0->type)) {
                if (ic->kind == 6) {
                  uint32_t sl = (uint32_t)ic->val;
                  Value sv = (in0->slots && sl < inst_cap(in0)) ? in0->slots[sl] : VAL_UNDEF;
                  if (sv != VAL_UNDEF) { R(i_a(inst)) = sv; DISPATCH_NEXT(); }
                } else if (ic->ver2 & 1) {
                  Bound* b = (Bound*)gc_alloc_tmp(vm, T_BOUND, sizeof(Bound));
                  b->self = obj;
                  b->func = ic->val;
                  gc_barrier(vm, (GCObject*)b, b->self);
                  gc_barrier(vm, (GCObject*)b, b->func);
                  vm.co->ci->base[i_a(inst)] = v_ptrv(b);
                  DISPATCH_NEXT();
                } else {
                  R(i_a(inst)) = ic->val;
                  DISPATCH_NEXT();
                }
              }
            }
            break;
          }
          case 12: {
            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
              Instance* in12 = (Instance*)v_ptr(obj);
              Type* t12 = in12->type;
              if (ic->key1 == ic_ptr_key((const GCObject*)t12) &&
                  ic->key2 == (uintptr_t)name &&
                  (uint32_t)(ic->ver1 >> 32) == vm.type_dict_epoch &&
                  (uint32_t)ic->ver1 == (uint32_t)type_mro_stamp(vm, t12)) {
                bool gen12 = in12->attrs && in12->attrs->generic;
                DescrCacheEntry* ce =
                    &t12->descr_cache[str_hash_lazy(name) & (TYPE_DESCR_CACHE_SLOTS - 1)];
                if (!gen12 && !vm_is_special_inst_attr(name) && ce->name == name &&
                    ce->epoch == vm.type_dict_epoch && (ce->kind & TF_HAS_GET)) {
                  bool data12 = (ce->kind & (TF_HAS_SET | TF_HAS_DELETE)) != 0;
                  if (data12 || inst_attrs_miss_str(vm, obj, name)) {
                    Value args[3] = {ce->descr, obj, v_ptrv(t12)};
                    Value r = pyl_call(vm, ce->get_fn, args, 3);
                    base = vm.co->ci->base;
                    vm.co->ci->base[i_a(inst)] = r;
                    continue;
                  }
                }
              }
            }
            break;
          }
          case 1:
          case 4:
          case 2: {
            bool gen_attrs = false;
            if (v_is_ptr(obj)) {
              GCObject* o = v_ptr(obj);
              if (o->tt == T_INSTANCE) {
                Instance* in = (Instance*)o;
                fp_m = ic_ptr_key((const GCObject*)in->type);
                fp_v = ic_ptr_key((GCObject*)in);
                ver_type = type_mro_stamp(vm, in->type);
                ver_attrs = ((uint64_t)in->attrs_version << 32) | (uint64_t)(in->attrs ? in->attrs->gen : 0);
                gen_attrs = in->attrs && in->attrs->generic;
              } else {
                uintptr_t sub = (o->tt == T_DICTVIEW) ? ((DictView*)o)->kind
                              : (o->tt == T_SET)      ? ((Set*)o)->frozen
                              : (o->tt == T_BOUND)    ? (uintptr_t)(v_is_ptr(((Bound*)o)->func) && v_ptr(((Bound*)o)->func)->tt == T_FUNCTION)
                                                      : 0;
                fp_m = fp_v = (((uintptr_t)o->tt + 1) << 8) | (sub << 16) | 1;
              }
            } else {
              fp_m = fp_v = (((uintptr_t)vtag(obj) + 1) << 40) | 2;
            }
            if (ic->kind == 1 && !gen_attrs && ic->key1 == fp_m &&
                ic->key2 == (uintptr_t)name && ic->ver1 == ver_type && ic->ver2 == ver_attrs) {
              bool miss = inst_attrs_miss_str(vm, obj, name);
              base = vm.co->ci->base;
              obj = R(i_b(inst));
              if (miss) {
                Bound* b = (Bound*)gc_alloc_tmp(vm, T_BOUND, sizeof(Bound));
                b->self = obj;
                b->func = ic->val;
                gc_barrier(vm, (GCObject*)b, b->self);
                gc_barrier(vm, (GCObject*)b, b->func);
                vm.co->ci->base[i_a(inst)] = v_ptrv(b);
                continue;
              }
            } else if (ic->kind == 4 && v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE &&
                       ic->key1 == fp_v && ic->key2 == (uintptr_t)name &&
                       ic->ver1 == ver_type && ic->ver2 == ver_attrs) {
              Instance* in = (Instance*)v_ptr(obj);
              uint32_t ei = ic->aux;
              if (in->attrs && ei < in->attrs->esize) {
                Entry& e = in->attrs->entries[ei];
                if (e.k == v_ptrv(name)) {
                  R(i_a(inst)) = e.v;
                  continue;
                }
              }
            } else if (ic->kind == 2 && !gen_attrs && ic->key1 == fp_v &&
                       ic->key2 == (uintptr_t)name && ic->ver1 == ver_type && ic->ver2 == ver_attrs) {
              if (inst_attrs_miss_str(vm, obj, name)) {
                base = vm.co->ci->base;
                R(i_a(inst)) = ic->val;
                continue;
              }
            }
            break;
          }
          default: break;
        }
      }
      // 上方 inst_attrs_miss_str（generic attrs）可能已重入搬迁：寄存器槽是 obj 的唯一真相
      base = vm.co->ci->base;
      obj = base[i_b(inst)];
      Value raw;
      int kind = pyl_lookup_attr(vm, obj, name, &raw);
      // pyl_lookup_attr 可重入（attrs generic 的键 __eq__）：base/obj 须重取后再写回
      base = vm.co->ci->base;
      obj = base[i_b(inst)];
      // 指纹/版本必须以重入后的现地址重算：fp_v/ver_attrs 是裸地址/代内版本，旧值配上
      // 新 ic_addr_epoch 回填会让下一次同址新对象假命中（错值/错方法/写错槽）。
      if (v_is_ptr(obj)) {
        GCObject* o2 = v_ptr(obj);
        if (o2->tt == T_INSTANCE) {
          Instance* in2 = (Instance*)o2;
          fp_m = ic_ptr_key((const GCObject*)in2->type);
          fp_v = ic_ptr_key((GCObject*)in2);
          ver_type = type_mro_stamp(vm, in2->type);
          ver_attrs = ((uint64_t)in2->attrs_version << 32) | (uint64_t)(in2->attrs ? in2->attrs->gen : 0);
        } else {
          uintptr_t sub = (o2->tt == T_DICTVIEW) ? ((DictView*)o2)->kind
                        : (o2->tt == T_SET)      ? ((Set*)o2)->frozen
                        : (o2->tt == T_BOUND)    ? (uintptr_t)(v_is_ptr(((Bound*)o2)->func) && v_ptr(((Bound*)o2)->func)->tt == T_FUNCTION)
                                                : 0;
          fp_m = fp_v = (((uintptr_t)o2->tt + 1) << 8) | (sub << 16) | 1;
        }
      } else {
        fp_m = fp_v = (((uintptr_t)vtag(obj) + 1) << 40) | 2;
      }
      // pyl_lookup_attr 重入后按现对象重判 generic：键 __eq__ 可在查找中把字典置为 generic
      // （或本就在 generic 表上查找），此后任何 IC 回填都会带重入前的陈旧指纹（审计-11 H5）。
      bool gen_now = false;
      if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
        Instance* ing = (Instance*)v_ptr(obj);
        gen_now = ing->attrs && ing->attrs->generic;
      }
      // B 轨：后置域改经恒稳 ci 下标写
      if (kind == 1) {
        Bound* b = (Bound*)gc_alloc_tmp(vm, T_BOUND, sizeof(Bound));  // 建出即写回，不入根
        b->self = obj;
        b->func = raw;
        gc_barrier(vm, (GCObject*)b, b->self);  // OLD Bound → 幼年 self/func
        gc_barrier(vm, (GCObject*)b, b->func);
        vm.co->ci->base[i_a(inst)] = v_ptrv(b);
        if (!gen_now) {
          ic->key1 = fp_m; ic->key2 = (uintptr_t)name; ic->ver1 = ver_type;
          ic->ver2 = ver_attrs;  // 陈旧性修复配套：实例形状代一并入键（命中侧校验）
          ic->val = raw; ic->kind = 1;
          if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE && !vm.gc.shape_off) {
            // shape 快速模式：方法命中且实例布局不含该名 ⇒ kind7（ver2 bit0=绑定）
            Instance* in = (Instance*)v_ptr(obj);
            if (!in->attrs) {
              ic->key1 = ic_shape_key(in);
              ic->ver2 = 1;
              ic->kind = 7;
            }
          }
          ic_fill(vm, ic);
          gc_barrier(vm, (GCObject*)proto, raw);
        }
      } else if (kind == 2) {
        vm.co->ci->base[i_a(inst)] = raw;
        // generic attrs：慢路径查找已重入过用户代码，ic 可能被递归覆写/指纹已陈旧——不回填
        if (gen_now) continue;
        // shape 快速模式：实例布局含该名 → kind6 槽直读；不含 → kind7 类属性值。
        if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE && !vm.gc.shape_off) {
          Instance* in = (Instance*)v_ptr(obj);
          if (!in->attrs) {
            int32_t sl = in->shape ? shape_find_slot(in->shape, name) : -1;
            ic->key1 = ic_shape_key(in);
            ic->key2 = (uintptr_t)name;
            ic->ver1 = ver_type;
            ic->ver2 = 0;
            if (sl >= 0) {
              ic->val = (Value)(uint32_t)sl;
              ic->kind = 6;
            } else {
              ic->val = raw;
              ic->kind = 7;
              gc_barrier(vm, (GCObject*)proto, raw);
            }
            ic_fill(vm, ic);
            base = vm.co->ci->base;  // pyl_lookup_attr 后重取（防御性：与下方慢路径同纪律）
            continue;
          }
        }
        // 实例 attrs 命中 → kind4（下标缓存；>65535 键或类属性命中落 kind2）
        if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE && ((Instance*)v_ptr(obj))->attrs) {
          if (((Instance*)v_ptr(obj))->attrs->esize > 0xFFFF) {

            base = vm.co->ci->base;
            continue;  // esize 超 65535 时不落 kind2，防覆写后返回陈旧值
          }
          int32_t ei = dict_find_index_str(vm, ::pyl::root_arg(vm, ((Instance*)v_ptr(obj))->attrs), name);
          // generic attrs 的键 __eq__ 可重入搬迁：raw 的真相已写入寄存器槽（上方已存）
          raw = vm.co->ci->base[i_a(inst)];
          if (ei >= 0) {
            ic->key1 = fp_v;
            ic->aux = (uint32_t)ei;
            ic->key2 = (uintptr_t)name;
            ic->ver1 = ver_type;
            ic->ver2 = ver_attrs;
            ic->val = VAL_NONE;  // kind4 不持 GC 引用
            ic->kind = 4;
            ic_fill(vm, ic);

            base = vm.co->ci->base;
            continue;
          }
        }
        ic->key1 = fp_v; ic->key2 = (uintptr_t)name;
        ic->ver1 = ver_type; ic->ver2 = ver_attrs;
        ic->val = raw; ic->kind = 2; ic_fill(vm, ic);
        gc_barrier(vm, (GCObject*)proto, raw);
      } else {
        // 首次慢路径：脚本描述符直接调用并回填 kind12（省去 pyl_getattr 的完整分派）。
        // 类 MRO 有 __getattr__ 时不缓存——描述符抛 AttributeError 需要走 __getattr__ 回落。
        bool filled = false;
        if (!gen_now && v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
          Type* td = ((Instance*)v_ptr(obj))->type;
          bool special_attr = vm_is_special_inst_attr(name);
          bool has_ga = type_find_attr(vm, td, pyl_rstr(vm, RID_GETATTR)) != VAL_UNDEF;
          base = vm.co->ci->base;  // pyl_rstr 首用可分配搬迁
          obj = R(i_b(inst));
          if (!special_attr && !has_ga && !pyl_type_has_custom_getattribute(vm, td) &&
              v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE &&
              ((Instance*)v_ptr(obj))->type == td) {
            Value descr, getf, setf, delf;
            uint32_t dk;
            if (pyl_descr_cache_get(vm, td, name, &descr, &getf, &setf, &delf, &dk) &&
                (dk & TF_HAS_GET)) {
              bool data = (dk & (TF_HAS_SET | TF_HAS_DELETE)) != 0;
              if (data || inst_attrs_miss_str(vm, obj, name)) {
                uint32_t ep0 = vm.type_dict_epoch;
                Value args[3] = {descr, obj, v_ptrv(td)};
                Value r = pyl_call(vm, getf, args, 3);
                base = vm.co->ci->base;  // 描述符可搬栈
                obj = base[i_b(inst)];
                vm.co->ci->base[i_a(inst)] = r;
                if (vm.type_dict_epoch == ep0 && v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE &&
                    ((Instance*)v_ptr(obj))->type == td) {
                  ic->key1 = fp_m;
                  ic->key2 = (uintptr_t)name;
                  ic->ver1 = ((uint64_t)ep0 << 32) | (uint64_t)(ver_type & 0xFFFFFFFFu);
                  ic->ver2 = 0;
                  ic->val = VAL_UNDEF;
                  ic->aux = 0;
                  ic->kind = 12;
                  ic_fill(vm, ic);
                }
                filled = true;
              }
            }
          }
        }
        if (!filled) pyl_getattr(vm, obj, name, i_a(inst));  // 慢路径（含异常），不缓存——B 轨 dst 写回
      }

      base = vm.co->ci->base;  // pyl_lookup_attr/pyl_getattr 可能搬栈
      continue;
    }
    VM_CASE(EXTEND) {
      // 属性指令名字常量下标的高位字节（EXTENDED_ARG 同型）。
      if (ext > 0xFFFFu)
        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: extended operand overflow");
      ext = (ext << 8) | i_c(inst);
      VM_BREAK();
    }
    VM_CASE(FCMPLT) {
      Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
      bool t, reentered = false;
      if (v_is_int(av) && v_is_int(bv2)) t = v_int(av) < v_int(bv2);
      else {
        chk_def(vm, av); chk_def(vm, bv2);  // 慢路径不得把未初始化寄存器当值比较
        pyl_cmp(vm, av, bv2, i_c(inst), 0);  // B 轨 dst（ISLT 同款 cmpop=0）
        base = vm.co->ci->base;  // 重取（用户 __lt__ 可搬栈）
        t = base[i_c(inst)] == VAL_TRUE;
        reentered = true;
      }
      if (t) {
        if (__builtin_expect(vm.mon_active != 0, 0)) {
          mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                           (uint32_t)(pc + 1 - proto->code), false);  // 跳过后继 JMP
          reentered = true;
        }
        pc += 1;
      } else {
        base[i_c(inst)] = VAL_FALSE;
      }
      if (reentered) { VM_BREAK(); }  // 回调/__lt__ 后栈基址/监控分发表可能变
      DISPATCH_NEXT();
    }
    VM_CASE(FCMPLE) {
      Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
      bool t, reentered = false;
      if (v_is_int(av) && v_is_int(bv2)) t = v_int(av) <= v_int(bv2);
      else {
        chk_def(vm, av); chk_def(vm, bv2);
        pyl_cmp(vm, av, bv2, i_c(inst), 1);
        base = vm.co->ci->base;
        t = base[i_c(inst)] == VAL_TRUE;
        reentered = true;
      }
      if (t) {
        if (__builtin_expect(vm.mon_active != 0, 0)) {
          mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                           (uint32_t)(pc + 1 - proto->code), false);  // 跳过后继 JMP
          reentered = true;
        }
        pc += 1;
      } else {
        base[i_c(inst)] = VAL_FALSE;
      }
      if (reentered) { VM_BREAK(); }
      DISPATCH_NEXT();
    }
    VM_CASE(FCMPGT) {
      Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
      bool t, reentered = false;
      if (v_is_int(av) && v_is_int(bv2)) t = v_int(av) > v_int(bv2);
      else {
        chk_def(vm, av); chk_def(vm, bv2);
        pyl_cmp(vm, av, bv2, i_c(inst), 2);
        base = vm.co->ci->base;
        t = base[i_c(inst)] == VAL_TRUE;
        reentered = true;
      }
      if (t) {
        if (__builtin_expect(vm.mon_active != 0, 0)) {
          mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                           (uint32_t)(pc + 1 - proto->code), false);  // 跳过后继 JMP
          reentered = true;
        }
        pc += 1;
      } else {
        base[i_c(inst)] = VAL_FALSE;
      }
      if (reentered) { VM_BREAK(); }
      DISPATCH_NEXT();
    }
    VM_CASE(FCMPGE) {
      Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
      bool t, reentered = false;
      if (v_is_int(av) && v_is_int(bv2)) t = v_int(av) >= v_int(bv2);
      else {
        chk_def(vm, av); chk_def(vm, bv2);
        pyl_cmp(vm, av, bv2, i_c(inst), 3);
        base = vm.co->ci->base;
        t = base[i_c(inst)] == VAL_TRUE;
        reentered = true;
      }
      if (t) {
        if (__builtin_expect(vm.mon_active != 0, 0)) {
          mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                           (uint32_t)(pc + 1 - proto->code), false);  // 跳过后继 JMP
          reentered = true;
        }
        pc += 1;
      } else {
        base[i_c(inst)] = VAL_FALSE;
      }
      if (reentered) { VM_BREAK(); }
      DISPATCH_NEXT();
    }
    VM_CASE(FCMPEQ) {
      Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
      bool t, reentered = false;
      if (v_is_int(av) && v_is_int(bv2)) t = v_int(av) == v_int(bv2);
      else {
        chk_def(vm, av); chk_def(vm, bv2);
        pyl_eq(vm, av, bv2, i_c(inst));  // B 轨 dst（ISEQ 同款）
        base = vm.co->ci->base;
        t = base[i_c(inst)] == VAL_TRUE;
        reentered = true;
      }
      if (t) {
        if (__builtin_expect(vm.mon_active != 0, 0)) {
          mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                           (uint32_t)(pc + 1 - proto->code), false);  // 跳过后继 JMP
          reentered = true;
        }
        pc += 1;
      } else {
        base[i_c(inst)] = VAL_FALSE;
      }
      if (reentered) { VM_BREAK(); }
      DISPATCH_NEXT();
    }
    VM_CASE(FCMPNE) {
      Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
      bool t, reentered = false;
      if (v_is_int(av) && v_is_int(bv2)) t = v_int(av) != v_int(bv2);
      else {
        chk_def(vm, av); chk_def(vm, bv2);
        pyl_ne(vm, av, bv2, i_c(inst));  // B 轨 dst（ISNE 同款）
        base = vm.co->ci->base;
        t = base[i_c(inst)] == VAL_TRUE;
        reentered = true;
      }
      if (t) {
        if (__builtin_expect(vm.mon_active != 0, 0)) {
          mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                           (uint32_t)(pc + 1 - proto->code), false);  // 跳过后继 JMP
          reentered = true;
        }
        pc += 1;
      } else {
        base[i_c(inst)] = VAL_FALSE;
      }
      if (reentered) { VM_BREAK(); }
      DISPATCH_NEXT();
    }
    VM_CASE(TOSTR) {
      Value v = R(i_b(inst));
      chk_def(vm, v);
      if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
        R(i_a(inst)) = v;  // str 直通（无 GC 点）
        VM_BREAK();
      }
      Str* s = nullptr;  // R12：创建即 nullptr
      if (v_is_int(v)) s = int_to_str(vm, v_int(v));
      else if (v_is_double(v)) s = dbl_repr(vm, v_dbl(v));
      else s = pyl_strvalue(vm, v);  // 可重入（实例 __str__）——B 轨 dst
      // pyl_strvalue 后 base 可能陈旧：恒稳写（与 GETFIELD kind3 同型）
      vm.co->ci->base[i_a(inst)] = v_ptrv(s);
      VM_BREAK();
    }
    VM_CASE(TOREPR) {
      Value v = R(i_b(inst));
      chk_def(vm, v);
      Str* s = nullptr;  // R12：创建即 nullptr
      if (v_is_int(v)) s = int_to_str(vm, v_int(v));
      else if (v_is_double(v)) s = dbl_repr(vm, v_dbl(v));
      else s = pyl_repr(vm, v);  // 可重入——B 轨 dst
      vm.co->ci->base[i_a(inst)] = v_ptrv(s);

      VM_BREAK();
    }
    VM_CASE(SETFIELD) {
      Value obj = R(i_b(inst));
      chk_def(vm, obj);
      uint32_t kx = (ext << 8) | i_c(inst); ext = 0;  // EXTEND 高位拼低 8 位；随即清零
      Str* name = kname(vm, proto, kx);
      Value val = R(i_a(inst));
      chk_def(vm, val);
      if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
        Instance* in = (Instance*)v_ptr(obj);
        Type* t = in->type;
        ICSlot* ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
        if (ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic)) {
          uint64_t ver_type = type_mro_stamp(vm, t);
          switch (ic->kind) {
            case 6: {
              if (ic->key1 == ic_shape_key(in) && ic->key2 == (uintptr_t)name &&
                  ic->ver1 == ver_type) {
                uint32_t sl = (uint32_t)ic->val;
                if (!in->attrs && in->slots && sl < inst_cap(in)) {
                  in->slots[sl] = val;
                  in->attrs_version++;
                  gc_barrier(vm, (GCObject*)in, val);
                  continue;
                }
              }
              break;
            }
            case 4: {
              uint64_t ver_gen = ((uint64_t)in->attrs_version << 32) |
                                 (uint64_t)(in->attrs ? in->attrs->gen : 0);
              if (ic->key1 == ic_ptr_key((GCObject*)in) && ic->key2 == (uintptr_t)name &&
                  ic->ver1 == ver_type && ic->ver2 == ver_gen &&
                  !(in->attrs && in->attrs->generic)) {
                uint32_t ei = ic->aux;
                if (in->attrs && ei < in->attrs->esize) {
                  Entry& e = in->attrs->entries[ei];
                  if (e.k == v_ptrv(name)) {
                    e.v = val;
                    in->attrs->version++;
                    gc_barrier(vm, (GCObject*)in->attrs, val);
                    continue;
                  }
                }
              }
              break;
            }
            case 13: {
              if (!vm_is_special_inst_attr(name) &&
                  ic->key1 == ic_ptr_key((GCObject*)t) && ic->key2 == (uintptr_t)name &&
                  (uint32_t)(ic->ver1 >> 32) == vm.type_dict_epoch &&
                  (uint32_t)ic->ver1 == (uint32_t)ver_type) {
                DescrCacheEntry* ce =
                    &t->descr_cache[str_hash_lazy(name) & (TYPE_DESCR_CACHE_SLOTS - 1)];
                if (ce->name == name && ce->epoch == vm.type_dict_epoch &&
                    (ce->kind & TF_HAS_SET) && ce->set_fn != VAL_UNDEF) {
                  pyl_descr_set_call_fn(vm, ce->descr, ce->set_fn, obj, val);
                  base = vm.co->ci->base;
                  continue;
                }
              }
              break;
            }
            default: break;
          }
        }
        // 慢路径可重入用户 __setattr__/property setter：obj/val 的寄存器槽可能被闭包改写，
        // 下方 IC 回填还要解引用裸 in —— 钉住接收者与值直到本指令结束。
        // 异常统一走 C++ 展开（M1 起）：调度循环里的根改回 RAII——非 PylThrown（OOM 的 bad_alloc 等）
        // 也由栈展开统一摘链；裸节点依赖落点水位，计数与链分叉时会留脏节点（审核-14 H2）。
        Root<Value> lp_obj(RootLocalTag{}, vm, obj), lp_val(RootLocalTag{}, vm, val);
        pyl_setattr(vm, obj, name, val);  // 慢路径（__setattr__ 钩子 / property setter / 新键插入）
        in = (Instance*)v_ptr(obj);  // 钩子里的 GC 可能搬迁接收者（链节点已就地更新）
        if (!in->attrs && !vm.gc.shape_off) {
          // shape 快速模式回填：当前布局含该名且无数据描述符/自定义钩子 → kind6 槽直写
          Value ta = type_find_attr(vm, in->type, name);
          if (!str_eq(name, pyl_rstr(vm, RID_DICT)) &&
              !str_eq(name, pyl_rstr(vm, RID_CLASS)) &&
              pyl_descr_kind(vm, ta) == 0 &&
              !pyl_type_has_custom_setattr(vm, in->type)) {
            in = (Instance*)v_ptr(obj);  // 描述符标志刷新可能驻留名字/分配：接收者重取
            int32_t sl = in->shape ? shape_find_slot(in->shape, name) : -1;
            if (sl >= 0) {
              ic->key1 = ic_shape_key(in);
              ic->key2 = (uintptr_t)name;
              ic->ver1 = type_mro_stamp(vm, in->type);
              ic->ver2 = 0;
              ic->val = (Value)(uint32_t)sl;
              ic->kind = 6;
              ic_fill(vm, ic);
            }
          }
        }
        if (in->attrs && !in->attrs->generic && in->attrs->esize <= 0xFFFF) {
          Value ta = type_find_attr(vm, in->type, name);
          if (!str_eq(name, pyl_rstr(vm, RID_DICT)) &&
              !str_eq(name, pyl_rstr(vm, RID_CLASS)) &&  // __class__ 赋值走 pyl_setattr 的换类型语义
              pyl_descr_kind(vm, ta) == 0 &&
              !pyl_type_has_custom_setattr(vm, in->type)) {
            in = (Instance*)v_ptr(obj);  // 同上：刷新可能分配，按根槽重取
            int32_t ei = in->attrs ? dict_find_index_str(vm, ::pyl::root_arg(vm, in->attrs), name) : -1;
            in = (Instance*)v_ptr(obj);
            if (ei >= 0 && in->attrs) {
              ic->key1 = ic_ptr_key((GCObject*)in);
              ic->aux = (uint32_t)ei;
              ic->key2 = (uintptr_t)name;
              ic->ver1 = type_mro_stamp(vm, in->type);
              ic->ver2 = ((uint64_t)in->attrs_version << 32) | (uint64_t)in->attrs->gen;
              ic->val = VAL_NONE;
              ic->kind = 4;
              ic_fill(vm, ic);
            }
          }
        }
        // kind13 回填：脚本数据描述符 + 无自定义 __setattr__（直调 setter 不得绕过钩子）。
        if (!pyl_type_has_custom_setattr(vm, in->type) && !vm_is_special_inst_attr(name)) {
          Value descr, gfn, sfn, dfn;
          uint32_t dk;
          if (pyl_descr_cache_get(vm, in->type, name, &descr, &gfn, &sfn, &dfn, &dk) &&
              (dk & TF_HAS_SET) && sfn != VAL_UNDEF) {
            in = (Instance*)v_ptr(obj);  // cache_get 可能刷新名字驻留/搬迁：接收者重取
            ic->key1 = ic_ptr_key((GCObject*)in->type);
            ic->key2 = (uintptr_t)name;
            ic->ver1 = ((uint64_t)vm.type_dict_epoch << 32) |
                       (uint64_t)(type_mro_stamp(vm, in->type) & 0xFFFFFFFFu);
            ic->ver2 = 0;
            ic->val = VAL_UNDEF;
            ic->aux = 0;
            ic->kind = 13;
            ic_fill(vm, ic);
          }
        }
        // lp_obj/lp_val 随作用域（continue/栈展开）自动摘链
        base = vm.co->ci->base;  // pyl_setattr 可重入 __setattr__/setter
        continue;
      }
      Root<Value> lp_obj(RootLocalTag{}, vm, obj), lp_val(RootLocalTag{}, vm, val);  // 同上：慢路径可重入，寄存器槽不可作根
      pyl_setattr(vm, obj, name, val);
      base = vm.co->ci->base;
      continue;
    }
    VM_CASE(GETTABLE) {
      Value ov = base[i_b(inst)], kv = base[i_c(inst)];
      if (v_is_ptr(ov) && v_ptr(ov)->tt == T_LIST && v_is_int(kv)) {
        List* l = (List*)v_ptr(ov);
        int64_t idx = v_int(kv);
        if (idx < 0) idx += l->size;
        if (idx < 0 || idx >= (int64_t)l->size)
          pyl_error(vm, EXC_INDEX, "list index out of range");
        R(i_a(inst)) = l->items[idx];
        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst,
                    OP_GETTABLE_LIST_I, 0);
        continue;  // list+int 快路径：纯寄存器/载荷读
      }
      if (v_is_ptr(ov) && v_ptr(ov)->tt == T_DICT && v_is_ptr(kv) && v_ptr(kv)->tt == T_STR) {
        Dict* d = (Dict*)v_ptr(ov);
        Str* key = (Str*)v_ptr(kv);
        ICSlot* ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
        // kind10：dict[str] 读槽缓存（key1=dict 地址，key2=key*，ver1=dict->gen，aux=entry）。
        // 值变更不 bump gen → 命中直读 entries[ei].v 恒为最新；新键/删除/rehash bump gen，
        // 且命中还要求 entries[ei].k 与当前 key 同一对象——结构变动至多退化为未命中。
        if (ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic) && ic->kind == 10 &&
            ic->key1 == ic_ptr_key((GCObject*)d) && ic->key2 == (uintptr_t)key &&
            ic->ver1 == d->gen) {
          uint32_t ei = ic->aux;
          if (ei < d->esize && d->entries[ei].k == v_ptrv(key)) {
            R(i_a(inst)) = d->entries[ei].v;
            continue;  // 纯寄存器读：无分配/无重入
          }
        }
        pyl_getitem(vm, ov, kv, i_a(inst));  // 慢路径（含 KeyError 语义）
        base = vm.co->ci->base;
        ov = base[i_b(inst)];
        kv = base[i_c(inst)];
        if (v_is_ptr(ov) && v_ptr(ov)->tt == T_DICT && v_is_ptr(kv) && v_ptr(kv)->tt == T_STR) {
          d = (Dict*)v_ptr(ov);
          key = (Str*)v_ptr(kv);
          // generic 表走 dict_find_index → 键 __eq__ 可重入（搬迁 GC + 搬栈）：d 会在调用中失效。
          // 非 generic 是纯 memcmp 快路径（无重入），才可在外层裸指针上回填 IC。
          if (d->generic) continue;
          int32_t ei = dict_find_index_str(vm, ::pyl::root_arg(vm, d), key);
          if (ei >= 0) {
            ic->key1 = ic_ptr_key((GCObject*)d);
            ic->key2 = (uintptr_t)key;
            ic->ver1 = d->gen;
            ic->aux = (uint32_t)ei;
            ic->val = VAL_NONE;  // 值随 entries 变化，槽不持 GC 引用
            ic->kind = 10;
            ic_fill(vm, ic);
          }
        }
        continue;
      }
      chk_def(vm, R(i_b(inst)));
      chk_def(vm, R(i_c(inst)));
      pyl_getitem(vm, ov, kv, i_a(inst));  // B 轨 dst
      base = vm.co->ci->base;  // 用户 __getitem__ 可搬栈
      continue;
    } 
    VM_CASE(GETTABLE_LIST_I) {
      uint32_t _a = i_a(inst);
      Value ov = base[i_b(inst)], kv = base[i_c(inst)];
      if (v_is_ptr(ov) && v_ptr(ov)->tt == T_LIST && v_is_int(kv)) {
        List* l = (List*)v_ptr(ov);
        int64_t idx = v_int(kv);
        if (idx < 0) idx += l->size;
        if (idx < 0 || idx >= (int64_t)l->size)
          pyl_error(vm, EXC_INDEX, "list index out of range");
        R(_a) = l->items[idx];
        DISPATCH_NEXT();
      }
      quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_GETTABLE);
      chk_def(vm, R(i_b(inst)));
      chk_def(vm, R(i_c(inst)));
      pyl_getitem(vm, ov, kv, _a);
      base = vm.co->ci->base;
      continue;
    }
    VM_CASE(SETTABLE) {
      Value ov = R(i_a(inst)), kv = R(i_b(inst)), vv = R(i_c(inst));
      chk_def(vm, vv);
      if (v_is_ptr(ov) && v_ptr(ov)->tt == T_LIST && v_is_int(kv)) {
        List* l = (List*)v_ptr(ov);
        int64_t idx = v_int(kv);
        if (idx < 0) idx += l->size;
        if (idx < 0 || idx >= (int64_t)l->size)
          pyl_error(vm, EXC_INDEX, "list assignment index out of range");
        l->items[idx] = vv;
        gc_barrier_chunk(vm, (GCObject*)l, (uint32_t)(idx >> 6), vv);
        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst,
                    OP_SETTABLE_LIST_I, 0);
        DISPATCH_NEXT();  // list+int 快路径：纯寄存器/载荷写
      }
      if (v_is_ptr(ov) && v_ptr(ov)->tt == T_DICT && v_is_ptr(kv) && v_ptr(kv)->tt == T_STR) {
        Dict* d = (Dict*)v_ptr(ov);
        Str* key = (Str*)v_ptr(kv);
        ICSlot* ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
        // kind11：dict[str] 写槽缓存（字段同 kind10）。命中直写 + version++（保持 dict
        // 内容版本语义）+ 写屏障；结构变动（gen 变/条目身份不符）走 dict_set 慢路径。
        if (ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic) && ic->kind == 11 &&
            ic->key1 == ic_ptr_key((GCObject*)d) && ic->key2 == (uintptr_t)key &&
            ic->ver1 == d->gen) {
          uint32_t ei = ic->aux;
          if (ei < d->esize && d->entries[ei].k == v_ptrv(key)) {
            d->entries[ei].v = vv;
            d->version++;
            gc_barrier_chunk(vm, (GCObject*)d, ei >> 6, vv);
            DISPATCH_NEXT();
          }
        }
        pyl_setitem(vm, ov, kv, vv);
        base = vm.co->ci->base;
        ov = base[i_a(inst)];
        kv = base[i_b(inst)];
        if (v_is_ptr(ov) && v_ptr(ov)->tt == T_DICT && v_is_ptr(kv) && v_ptr(kv)->tt == T_STR) {
          d = (Dict*)v_ptr(ov);
          key = (Str*)v_ptr(kv);
          // 同 GETTABLE kind10：generic 表的查找可重入，裸 d 在调用中会失效
          if (d->generic) continue;
          int32_t ei = dict_find_index_str(vm, ::pyl::root_arg(vm, d), key);
          if (ei >= 0) {
            ic->key1 = ic_ptr_key((GCObject*)d);
            ic->key2 = (uintptr_t)key;
            ic->ver1 = d->gen;
            ic->aux = (uint32_t)ei;
            ic->val = VAL_NONE;
            ic->kind = 11;
            ic_fill(vm, ic);
          }
        }
        continue;
      }
      chk_def(vm, R(i_a(inst)));
      chk_def(vm, R(i_b(inst)));
      pyl_setitem(vm, ov, kv, vv);
      base = vm.co->ci->base;  // 用户 __setitem__ 可搬栈
      continue;
    }
    VM_CASE(SETTABLE_LIST_I) {
      Value ov = R(i_a(inst)), kv = R(i_b(inst)), vv = R(i_c(inst));
      chk_def(vm, vv);
      if (v_is_ptr(ov) && v_ptr(ov)->tt == T_LIST && v_is_int(kv)) {
        List* l = (List*)v_ptr(ov);
        int64_t idx = v_int(kv);
        if (idx < 0) idx += l->size;
        if (idx < 0 || idx >= (int64_t)l->size)
          pyl_error(vm, EXC_INDEX, "list assignment index out of range");
        l->items[idx] = vv;
        gc_barrier_chunk(vm, (GCObject*)l, (uint32_t)(idx >> 6), vv);
        DISPATCH_NEXT();
      }
      quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_SETTABLE);
      chk_def(vm, ov);
      chk_def(vm, kv);
      pyl_setitem(vm, ov, kv, vv);
      base = vm.co->ci->base;
      continue;
    }
    VM_CASE(SELF) {
      Value obj = R(i_b(inst));
      chk_def(vm, obj);
      uint32_t kx = (ext << 8) | i_c(inst); ext = 0;
      Str* name = kname(vm, proto, kx);
      uintptr_t fp_m = 0;
      uint64_t ver_type = 0, ver_attrs = 0;
      ICSlot* ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
      if (ic->valid == vm.ic_epoch && ic_addr_ok(vm, *ic)) {
        switch (ic->kind) {
          case 6:
          case 7: {
            if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
              Instance* in0 = (Instance*)v_ptr(obj);
              if (!in0->attrs && ic->key2 == (uintptr_t)name &&
                  ic->key1 == ic_shape_key(in0) &&
                  ic->ver1 == type_mro_stamp(vm, in0->type)) {
                if (ic->kind == 6) {
                  uint32_t sl = (uint32_t)ic->val;
                  Value sv = (in0->slots && sl < inst_cap(in0)) ? in0->slots[sl] : VAL_UNDEF;
                  if (sv != VAL_UNDEF) {
                    R(i_a(inst)) = sv;
                    R(i_a(inst) + 1) = VAL_NOSELF;
                    DISPATCH_NEXT();
                  }
                } else {
                  R(i_a(inst)) = ic->val;
                  R(i_a(inst) + 1) = (ic->ver2 & 1) ? obj : VAL_NOSELF;
                  DISPATCH_NEXT();
                }
              }
            }
            break;
          }
          case 1: {
            bool gen_attrs = false;
            if (v_is_ptr(obj)) {
              GCObject* o = v_ptr(obj);
              if (o->tt == T_INSTANCE) {
                Instance* in = (Instance*)o;
                fp_m = ic_ptr_key((const GCObject*)in->type);
                ver_type = type_mro_stamp(vm, in->type);
                ver_attrs = ((uint64_t)in->attrs_version << 32) | (uint64_t)(in->attrs ? in->attrs->gen : 0);
                gen_attrs = in->attrs && in->attrs->generic;
              } else {
                uintptr_t sub = (o->tt == T_DICTVIEW) ? ((DictView*)o)->kind
                              : (o->tt == T_SET)      ? ((Set*)o)->frozen
                              : (o->tt == T_BOUND)    ? (uintptr_t)(v_is_ptr(((Bound*)o)->func) && v_ptr(((Bound*)o)->func)->tt == T_FUNCTION)
                                                      : 0;
                fp_m = (((uintptr_t)o->tt + 1) << 8) | (sub << 16) | 1;
              }
            } else {
              fp_m = (((uintptr_t)vtag(obj) + 1) << 40) | 2;
            }
            if (!gen_attrs && ic->key1 == fp_m && ic->key2 == (uintptr_t)name &&
                ic->ver1 == ver_type && ic->ver2 == ver_attrs) {
              bool miss = inst_attrs_miss_str(vm, obj, name);
              base = vm.co->ci->base;
              obj = R(i_b(inst));
              if (miss) {
                R(i_a(inst)) = ic->val;
                R(i_a(inst) + 1) = obj;
                continue;
              }
            }
            break;
          }
          default: break;
        }
      }
      // 上方判断链可能已重入搬迁；进入慢路径前把 base/obj 重取到现态
      base = vm.co->ci->base;
      obj = base[i_b(inst)];
      Value raw;
      int kind = pyl_lookup_attr(vm, obj, name, &raw);
      // pyl_lookup_attr 可重入（attrs generic 的键 __eq__）：写回/绑定前重取 base 与 obj
      base = vm.co->ci->base;
      obj = base[i_b(inst)];
      // 指纹/版本按重入后的现地址重算（同 GETFIELD：旧键 + 新地址代际 = 假命中）
      if (v_is_ptr(obj)) {
        GCObject* o2 = v_ptr(obj);
        if (o2->tt == T_INSTANCE) {
          Instance* in2 = (Instance*)o2;
          fp_m = ic_ptr_key((const GCObject*)in2->type);
          ver_type = type_mro_stamp(vm, in2->type);
          ver_attrs = ((uint64_t)in2->attrs_version << 32) | (uint64_t)(in2->attrs ? in2->attrs->gen : 0);
        } else {
          uintptr_t sub = (o2->tt == T_DICTVIEW) ? ((DictView*)o2)->kind
                        : (o2->tt == T_SET)      ? ((Set*)o2)->frozen
                        : (o2->tt == T_BOUND)    ? (uintptr_t)(v_is_ptr(((Bound*)o2)->func) && v_ptr(((Bound*)o2)->func)->tt == T_FUNCTION)
                                                : 0;
          fp_m = (((uintptr_t)o2->tt + 1) << 8) | (sub << 16) | 1;
        }
      } else {
        fp_m = (((uintptr_t)vtag(obj) + 1) << 40) | 2;
      }
      // pyl_lookup_attr 重入后按现对象重判 generic：generic 表不回填 IC（审计-11 H5/H6）
      bool gen_now = false;
      if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
        Instance* ing = (Instance*)v_ptr(obj);
        gen_now = ing->attrs && ing->attrs->generic;
      }
      if (kind == 1) {  // 类路径函数/native：绑定形态。写回经恒稳 ci
        // 分配可为 GC 点搬栈——R 的缓存 base 在此不可信；与 GETFIELD 同纪律
        vm.co->ci->base[i_a(inst)] = raw;
        vm.co->ci->base[i_a(inst) + 1] = obj;
        if (!gen_now) {
          ic->key1 = fp_m; ic->key2 = (uintptr_t)name;
          ic->ver1 = ver_type; ic->ver2 = ver_attrs;
          ic->val = raw; ic->kind = 1;
          if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE && !vm.gc.shape_off) {
            Instance* in = (Instance*)v_ptr(obj);
            if (!in->attrs) {
              ic->key1 = ic_shape_key(in);
              ic->ver2 = 1;
              ic->kind = 7;
            }
          }
          ic_fill(vm, ic);
          gc_barrier(vm, (GCObject*)proto, raw);
        }
      } else if (kind == 2) {  // 实例值/类值：无绑定（CPython：值调用不传 self）
        vm.co->ci->base[i_a(inst)] = raw;
        vm.co->ci->base[i_a(inst) + 1] = VAL_NOSELF;
        if (!gen_now) {
          if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE && !vm.gc.shape_off) {
            Instance* in = (Instance*)v_ptr(obj);
            if (!in->attrs) {
              int32_t sl = in->shape ? shape_find_slot(in->shape, name) : -1;
              ic->key1 = ic_shape_key(in);
              ic->key2 = (uintptr_t)name;
              ic->ver1 = ver_type;
              ic->ver2 = 0;
              if (sl >= 0) {
                ic->val = (Value)(uint32_t)sl;
                ic->kind = 6;
              } else {
                ic->val = raw;
                ic->kind = 7;
                gc_barrier(vm, (GCObject*)proto, raw);
              }
              ic_fill(vm, ic);
            }
          }
        }
      } else {  // property/classmethod/staticmethod/__getattr__ 等慢路径：全语义取值后无绑定
        pyl_getattr(vm, obj, name, i_a(inst));  // B 轨 dst 写回（含异常）
        vm.co->ci->base[i_a(inst) + 1] = VAL_NOSELF;
      }

      base = vm.co->ci->base;  // 慢路径可重入用户代码
      continue;
    }

    VM_CASE(NEWLIST) {
      List* l = pyl_new_list_tmp(vm);
      uint32_t n = i_b(inst);
      if (n) {
        // 源寄存器可能在构造期未赋值（crafted .plc / 半压帧残留）：不得把 VAL_UNDEF 收进容器
        for (uint32_t i = 0; i < n; i++) chk_def(vm, vm.co->ci->base[i_a(inst) + 1 + i]);
        list_reserve(vm, l, n);
        memcpy(l->items, vm.co->ci->base + i_a(inst) + 1, n * sizeof(Value));
        l->size = n;
        // 列表可能以 OLD 出生（GCS_SWEEP/禁搬窗）：批量拷贝后补 OLD→幼年屏障
        if (!gc_is_young_object(vm, (GCObject*)l))
          for (uint32_t i = 0; i < n; i++) gc_barrier(vm, (GCObject*)l, l->items[i]);
      }
      vm.co->ci->base[i_a(inst)] = v_ptrv(l);
      gc_safepoint_blocked(vm);
      VM_BREAK();
    }
    VM_CASE(LIST_APPEND) {
      Value lv = R(i_a(inst)), ev = R(i_b(inst));
      chk_def(vm, ev);
      if (!(v_is_ptr(lv) && v_ptr(lv)->tt == T_LIST))
        pyl_error(vm, EXC_RUNTIME, "LIST_APPEND expects list");
      list_push(vm, (List*)v_ptr(lv), ev);
      gc_safepoint_blocked(vm);  // 分配 handler 尾随 safepoint（批量字面量逐项仍受控）
      VM_BREAK();
    }
    VM_CASE(NEWTUPLE) {
      uint32_t n = i_b(inst);
      if (n == 0 && vm.empty_tuple) {  // 空元组单例：零分配、无重入
        R(i_a(inst)) = v_ptrv(vm.empty_tuple);
        continue;
      }
      // 分配不搬栈；源与写回经恒稳 vm.co->ci 取（B 轨同型，CLOSURE 先例）
      Tuple* t = (Tuple*)gc_alloc_tmp(vm, T_TUPLE, sizeof(Tuple) + n * sizeof(Value));
      t->len = n; t->hash_ok = 0; t->hash = 0;
      if (n) {
        for (uint32_t i = 0; i < n; i++) chk_def(vm, vm.co->ci->base[i_a(inst) + 1 + i]);
        memcpy(t->items, vm.co->ci->base + i_a(inst) + 1, n * sizeof(Value));
        // 元组可能以 OLD 出生（GCS_SWEEP/禁搬窗/超大）：批量拷贝后补 OLD→幼年屏障
        if (!gc_is_young_object(vm, (GCObject*)t))
          for (uint32_t i = 0; i < n; i++) gc_barrier(vm, (GCObject*)t, t->items[i]);
      }
      vm.co->ci->base[i_a(inst)] = v_ptrv(t);
      gc_safepoint_blocked(vm);
      VM_BREAK();
    }
    VM_CASE(NEWDICT) {
      Dict* d = pyl_new_dict_tmp(vm);
      uint32_t n = i_b(inst);
      uint32_t cap = i_c(inst);  // C=预留条目数（codegen 字面量；crafted .plc 恒 0）
      if (cap) dict_reserve(vm, ::pyl::root_arg(vm, d), cap);  // 纯 payload 分配：无 GC 点，d 不入根
      if (n) {
        // 本循环形态仅 crafted .plc 可达；dict_set 实例键重入下 d 与操作数均须护
        uint32_t pin = gc_pin(vm, v_ptrv(d));
        for (uint32_t i = 0; i < n; i++) {  // B 轨：操作数经恒稳 ci 重取（重入可搬栈）
          Value k = ci->base[i_a(inst) + 1 + i * 2];
          Value v = ci->base[i_a(inst) + 2 + i * 2];
          chk_def(vm, k);
          chk_def(vm, v);
          dict_set(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(vm.co->roots[pin])), k, v);
        }
        d = (Dict*)v_ptr(vm.co->roots[pin]);
        gc_unpin(vm, pin);
        ci->base[i_a(inst)] = v_ptrv(d);
      } else {
        R(i_a(inst)) = v_ptrv(d);
      }
      gc_safepoint_blocked(vm);
      VM_BREAK();
    }
    VM_CASE(NEWSET) {
      Set* s = pyl_new_set_tmp(vm, false);
      if (i_c(inst)) dict_reserve(vm, ::pyl::root_arg(vm, s->items), i_c(inst));  // 字面量已知元素数
      R(i_a(inst)) = v_ptrv(s);  // pyl_new_set 内只有分配——不搬栈，缓存 base 有效
      gc_safepoint_blocked(vm);
      VM_BREAK();
    }
    VM_CASE(DICT_INSERT) {
      Value kv = R(i_b(inst)), vv = R(i_c(inst));
      if (!(i_k(inst) && vv == VAL_UNDEF)) {
        chk_def(vm, kv);
        chk_def(vm, vv);
        Value dv = R(i_a(inst));
        if (!(v_is_ptr(dv) && v_ptr(dv)->tt == T_DICT))
          pyl_error(vm, EXC_RUNTIME, "DICT_INSERT expects dict");
        dict_set(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(dv)), kv, vv);
      }
      gc_safepoint_blocked(vm);  // 分配 handler 尾随 safepoint（dict_set 可 rehash 分配）
      VM_BREAK();
    }
    VM_CASE(SET_INSERT) {
      Value ev = R(i_b(inst));
      chk_def(vm, ev);
      Value sv = R(i_a(inst));
      if (!(v_is_ptr(sv) && v_ptr(sv)->tt == T_SET))
        pyl_error(vm, EXC_RUNTIME, "SET_INSERT expects set");
      set_add(vm, ::pyl::root_arg(vm, (Set*)v_ptr(sv)), ev);
      gc_safepoint_blocked(vm);  // 分配 handler 尾随 safepoint（set_add 可 rehash 分配）
      VM_BREAK();
    }
    VM_CASE(SETDEF) {
      Value fnv = R(i_a(inst)), defv = R(i_b(inst));
      if (!(v_is_ptr(fnv) && v_ptr(fnv)->tt == T_FUNCTION && v_is_ptr(defv) && v_ptr(defv)->tt == T_LIST))
        pyl_error(vm, EXC_RUNTIME, "SETDEF expects function and list");
      Function* fn = (Function*)v_ptr(fnv);
      fn->defaults = (List*)v_ptr(defv);
      gc_barrier(vm, (GCObject*)fn, defv);
      VM_BREAK();
    }
    VM_CASE(SETKWDEF) {
      Value fnv = R(i_a(inst)), defv = R(i_b(inst));
      if (!(v_is_ptr(fnv) && v_ptr(fnv)->tt == T_FUNCTION && v_is_ptr(defv) && v_ptr(defv)->tt == T_LIST))
        pyl_error(vm, EXC_RUNTIME, "SETKWDEF expects function and list");
      Function* fn = (Function*)v_ptr(fnv);
      fn->kw_defaults = (List*)v_ptr(defv);
      gc_barrier(vm, (GCObject*)fn, defv);
      VM_BREAK();
    }

    VM_CASE(CLOSURE) {
      uint32_t bx = i_bx(inst);
      if (bx >= proto->nprotos) pyl_error(vm, EXC_RUNTIME, "invalid bytecode: proto index out of range");
      Proto* child = proto->protos[bx];
      Function* fn = (Function*)gc_alloc_tmp(vm, T_FUNCTION, sizeof(Function) + child->nupvals * sizeof(Upvalue*));
      fn->p = child;
      // fn 可能以 OLD 出生（GCS_PROPAGATE 窗口）：Proto 虽不可搬但可为幼年非 young 对象，
      // 老函数持幼年 Proto 必须走写屏障（PROPAGATE 期同时是标记屏障）。
      gc_barrier(vm, (GCObject*)fn, v_ptrv(child));
      fn->nupvals = child->nupvals;
      fn->defaults = nullptr;
      fn->kw_defaults = nullptr;
      fn->attrs = nullptr;  // 函数属性字典：惰性建
      fn->slots = nullptr;  // 槽位属性覆写：惰性建
      fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
      Function* parent = (Function*)v_ptr(*ci->func);
      // 半建 fn 在 find_open_upval 分配期间无根——分配不触发回收，无需 pin；槽下标经恒稳 ci 取（B 轨同型）
      for (uint32_t i = 0; i < child->nupvals; i++) {
        UpvalDesc* d = &child->upvals[i];
        if (d->instack)
          fn->upvals[i] = find_open_upval(vm, (uint32_t)(ci->base - vm.co->stack) + d->idx);
        else fn->upvals[i] = parent->upvals[d->idx];
      }
      // fn 可能以 OLD 出生（GCS_SWEEP/禁搬窗）：UPVAL 不可搬但可为幼年非 young 对象，
      // 老函数持幼年 Upvalue 必须入记忆集（审计-11 C2）
      if (!gc_is_young_object(vm, (GCObject*)fn))
        for (uint32_t i = 0; i < child->nupvals; i++)
          gc_barrier(vm, (GCObject*)fn, v_ptrv(fn->upvals[i]));
      ci->base[i_a(inst)] = v_ptrv(fn);
      gc_safepoint_blocked(vm);
      VM_BREAK();
    }
    VM_CASE(CALL) {
      // 畸形字节码：B=0 会让 nargs-1 无符号下溢（审计-11 L2）
      if (i_b(inst) == 0)
        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: CALL with zero argument count");
      // 调试：CALL 事件（在 IC/参数整理之前；回调可能搬栈，随后重算 fi）
      if (__builtin_expect(vm.mon_any != 0, 0)) {
        uint32_t fi0 = (uint32_t)(base - vm.co->stack) + i_a(inst);
        uint32_t n0 = (uint32_t)i_b(inst) - 1;
        Value arg0 = vm.mon->missing;
        uint32_t start = 1;
        if (i_k(inst) && vm.co->stack[fi0 + 1] == VAL_NOSELF) start = 2;
        if (n0 >= start) arg0 = vm.co->stack[fi0 + start];
        uint32_t off0 = (uint32_t)(pc - 1 - proto->code);
        if (mon_call_event(vm, proto, off0, vm.co->stack[fi0], arg0)) {
          ci = vm.co->ci;
          base = ci->base;
          proto = ci->proto;
        }
      }
      uint32_t fi = (uint32_t)(base - vm.co->stack) + i_a(inst);  // 相对→绝对
      uint32_t nargs = (uint32_t)i_b(inst) - 1;
      if (nargs > 0 && i_k(inst) && vm.co->stack[fi + 1] == VAL_NOSELF) {
        memmove(vm.co->stack + fi + 1, vm.co->stack + fi + 2, (size_t)(nargs - 1) * sizeof(Value));
        nargs -= 1;
      }
      Value callee = vm.co->stack[fi];
      chk_def(vm, callee);
      if (v_is_ptr(callee) && !mon_c_events_active(vm)) {
        GCObject* co_ = v_ptr(callee);
        if (co_->tt == T_FUNCTION) {
          Function* fn = (Function*)co_;
          if (!(fn->p->flags & PF_GENERATOR)) {
            if (push_pyframe(vm, fi, fn, nargs, Handle<Dict>()) == PRE_PY_FRAME) {
              ci = vm.co->ci; base = ci->base; proto = ci->proto; pc = proto->code;
              continue;
            }
            gc_safepoint_blocked(vm);
            VM_BREAK();
          }
        } else if (co_->tt == T_NATIVE) {
          // 内联 resume：next(gen) / 未绑定 send/throw（OP_SELF 形态）在 CALL 边界直接切进生成器循环。
          PyResumeKind rk = pyl_resume_native_kind(((Native*)co_)->fn);
          if (vm.mon_any == 0 &&
              (rk == PY_RESUME_NEXT || rk == PY_RESUME_SEND || rk == PY_RESUME_THROW ||
               rk == PY_RESUME_CLOSE)) {
            if (rk == PY_RESUME_CLOSE) {
              if (nargs == 1 && v_is_ptr(vm.co->stack[fi + 1]) &&
                  v_ptr(vm.co->stack[fi + 1])->tt == T_COROUTINE &&
                  inl_try_close_generator(vm, vm.co->stack[fi + 1], pc, (uint8_t)i_a(inst))) {
                pc = vm.co->pc;
                VM_BREAK();
              }
              // GeneratorExit 构造可重入：回落前刷新栈/帧与 callee 并复核类型
              ci = vm.co->ci;
              base = ci->base;
              proto = ci->proto;
              fi = (uint32_t)(base - vm.co->stack) + i_a(inst);
              Value cv = vm.co->stack[fi];
              if (!v_is_ptr(cv) || v_ptr(cv)->tt != T_NATIVE) goto call_generic_precall;
              co_ = v_ptr(cv);
            } else {
              Coroutine* rg = nullptr;
              Value rarg = VAL_NONE;
              if (rk == PY_RESUME_NEXT) {
                if (nargs == 1 && v_is_ptr(vm.co->stack[fi + 1]) &&
                    v_ptr(vm.co->stack[fi + 1])->tt == T_COROUTINE)
                  rg = (Coroutine*)v_ptr(vm.co->stack[fi + 1]);
              } else if (rk == PY_RESUME_SEND) {
                if ((nargs == 1 || nargs == 2) && v_is_ptr(vm.co->stack[fi + 1]) &&
                    v_ptr(vm.co->stack[fi + 1])->tt == T_COROUTINE) {
                  rg = (Coroutine*)v_ptr(vm.co->stack[fi + 1]);
                  if (nargs == 2) rarg = vm.co->stack[fi + 2];
                }
              } else {  // OP_SELF 未绑定 throw：ARG(0)=gen, ARG(1)=异常实例
                if (nargs == 2 && v_is_ptr(vm.co->stack[fi + 1]) &&
                    v_ptr(vm.co->stack[fi + 1])->tt == T_COROUTINE &&
                    v_is_ptr(vm.co->stack[fi + 2]) &&
                    v_ptr(vm.co->stack[fi + 2])->tt == T_INSTANCE) {
                  rg = (Coroutine*)v_ptr(vm.co->stack[fi + 1]);
                  rarg = vm.co->stack[fi + 2];
                }
              }
              if (rg && rk == PY_RESUME_THROW) {
                if (rg->status == CO_SUSPENDED && rg->gen_func == VAL_NONE) {
                  rg->pending_exc = rarg;
                  gc_barrier(vm, (GCObject*)rg, rarg);
                } else {
                  rg = nullptr;  // 未启动/已死/异常参数形式留给 native 完整语义
                }
              }
              if (rg) {
                InlineResume* ir = nullptr;
                const Value begin_arg = rk == PY_RESUME_SEND ? rarg : VAL_NONE;
                if (inl_resume_begin(vm, rg, pc, (uint8_t)i_a(inst), 1, (uint8_t)rk, begin_arg, &ir)) {
                  pc = rg->pc;
                  VM_BREAK();
                }
                if (rk == PY_RESUME_THROW) rg->pending_exc = VAL_NONE;
              }
            }
          }
          stack_grow(vm, vm.co, fi + nargs + 2 + 64);
          if (vm.co->stack_top < fi + nargs + 2)
            stack_raise_top(vm.co, fi + nargs + 2, fi + 1 + nargs);
          uint32_t roots0 = vm.co->roots_n;
          Value r = ((Native*)co_)->fn(vm, fi + 1, (int)nargs, Handle<Dict>());
          vm.co->roots_n = roots0;
          vm.co->stack[fi] = r;
          if (vm.co->stack_top > vm.co->ci->frame_top)
            stack_shrink_top(vm.co, vm.co->ci->frame_top);
          gc_safepoint_blocked(vm);
          VM_BREAK();
        } else if (co_->tt == T_BOUND) {
          Bound* b = (Bound*)co_;
          if (v_is_ptr(b->func)) {
            GCObject* f2 = v_ptr(b->func);
            if (f2->tt == T_FUNCTION && !(((Function*)f2)->p->flags & PF_GENERATOR)) {
              stack_grow(vm, vm.co, fi + nargs + 3 + 64);
              if (vm.co->stack_top < fi + nargs + 3)
                stack_raise_top(vm.co, fi + nargs + 3, fi + nargs + 2);
              memmove(vm.co->stack + fi + 2, vm.co->stack + fi + 1, nargs * sizeof(Value));
              vm.co->stack[fi + 1] = b->self;
              vm.co->stack[fi] = b->func;
              if (push_pyframe(vm, fi, (Function*)f2, nargs + 1, Handle<Dict>()) == PRE_PY_FRAME) {
                ci = vm.co->ci; base = ci->base; proto = ci->proto; pc = proto->code;
                continue;
              }
              gc_safepoint_blocked(vm);
              VM_BREAK();
            } else if (f2->tt == T_NATIVE) {
              // 内联 resume：bound send/throw（GETFIELD 形态；await/yield-from/显式 g.send/g.throw）
              // CALL 边界切入。
              PyResumeKind rk = pyl_resume_native_kind(((Native*)f2)->fn);
              if (vm.mon_any == 0 &&
                  (rk == PY_RESUME_SEND || rk == PY_RESUME_THROW || rk == PY_RESUME_CLOSE)) {
                if (rk == PY_RESUME_CLOSE) {
                  if (nargs == 0 && v_is_ptr(b->self) && v_ptr(b->self)->tt == T_COROUTINE) {
                    if (inl_try_close_generator(vm, b->self, pc, (uint8_t)i_a(inst))) {
                      pc = vm.co->pc;
                      VM_BREAK();
                    }
                    // GeneratorExit 构造可重入：回落前刷新栈/帧与 callee 并复核类型
                    ci = vm.co->ci;
                    base = ci->base;
                    proto = ci->proto;
                    fi = (uint32_t)(base - vm.co->stack) + i_a(inst);
                    Value cv = vm.co->stack[fi];
                    if (!v_is_ptr(cv) || v_ptr(cv)->tt != T_BOUND) goto call_generic_precall;
                    b = (Bound*)v_ptr(cv);
                    if (!v_is_ptr(b->func) || v_ptr(b->func)->tt != T_NATIVE) goto call_generic_precall;
                    f2 = v_ptr(b->func);
                  }
                } else {
                  Coroutine* rg = nullptr;
                  Value rarg = VAL_NONE;
                  if (rk == PY_RESUME_SEND) {
                    if (nargs <= 1 && v_is_ptr(b->self) && v_ptr(b->self)->tt == T_COROUTINE) {
                      rg = (Coroutine*)v_ptr(b->self);
                      rarg = nargs == 1 ? vm.co->stack[fi + 1] : VAL_NONE;
                    }
                  } else {
                    if (nargs == 1 && v_is_ptr(b->self) && v_ptr(b->self)->tt == T_COROUTINE &&
                        v_is_ptr(vm.co->stack[fi + 1]) &&
                        v_ptr(vm.co->stack[fi + 1])->tt == T_INSTANCE) {
                      rg = (Coroutine*)v_ptr(b->self);
                      rarg = vm.co->stack[fi + 1];
                      if (!(rg->status == CO_SUSPENDED && rg->gen_func == VAL_NONE)) rg = nullptr;
                    }
                  }
                  if (rg) {
                    if (rk == PY_RESUME_THROW) {
                      rg->pending_exc = rarg;
                      gc_barrier(vm, (GCObject*)rg, rarg);
                    }
                    InlineResume* ir = nullptr;
                    const Value begin_arg = rk == PY_RESUME_SEND ? rarg : VAL_NONE;
                    if (inl_resume_begin(vm, rg, pc, (uint8_t)i_a(inst), 1, (uint8_t)rk, begin_arg,
                                         &ir)) {
                      pc = rg->pc;
                      VM_BREAK();
                    }
                    if (rk == PY_RESUME_THROW) rg->pending_exc = VAL_NONE;
                  }
                }
              }
              stack_grow(vm, vm.co, fi + nargs + 3 + 64);
              if (vm.co->stack_top < fi + nargs + 3)
                stack_raise_top(vm.co, fi + nargs + 3, fi + nargs + 2);
              memmove(vm.co->stack + fi + 2, vm.co->stack + fi + 1, nargs * sizeof(Value));
              vm.co->stack[fi + 1] = b->self;
              vm.co->stack[fi] = b->func;
              uint32_t roots0 = vm.co->roots_n;
              Value r = ((Native*)f2)->fn(vm, fi + 1, (int)nargs + 1, Handle<Dict>());
              vm.co->roots_n = roots0;
              vm.co->stack[fi] = r;
              if (vm.co->stack_top > vm.co->ci->frame_top)
                stack_shrink_top(vm.co, vm.co->ci->frame_top);
              gc_safepoint_blocked(vm);
              VM_BREAK();
            }
          }
        }
      }
    call_generic_precall:;
      int pre_rc = precall(vm, fi, nargs, Handle<Dict>());
      if (pre_rc == PRE_PY_FRAME) {
        ci = vm.co->ci;
        base = ci->base;
        proto = ci->proto;
        pc = proto->code;
        continue;
      }
      if (vm.co->stack_top > vm.co->ci->frame_top)
        stack_shrink_top(vm.co, vm.co->ci->frame_top);
      gc_safepoint_blocked(vm);
      VM_BREAK();
    }
    VM_CASE(CALL_LIST) {
      uint32_t fi = (uint32_t)(base - vm.co->stack) + i_a(inst);
      chk_def(vm, vm.co->stack[fi]);
      // B/C 槽类型校验——合法源码恒为 NEWLIST/NEWDICT 产物
      Value lv = R(i_b(inst));
      if (!(v_is_ptr(lv) && v_ptr(lv)->tt == T_LIST))
        pyl_error(vm, EXC_TYPE, "*args argument must be a list");
      List* la = (List*)v_ptr(lv);
      // 调试：CALL 事件（CALL_LIST 的首个实参取列表首元素；无则 MISSING）
      if (__builtin_expect(vm.mon_any != 0, 0)) {
        Value arg0 = la->size ? la->items[0] : vm.mon->missing;
        uint32_t off0 = (uint32_t)(pc - 1 - proto->code);
        if (mon_call_event(vm, proto, off0, R(i_a(inst)), arg0)) {
          ci = vm.co->ci;
          base = ci->base;
          proto = ci->proto;
          fi = (uint32_t)(base - vm.co->stack) + i_a(inst);
        }
        la = (List*)v_ptr(R(i_b(inst)));
      }
      Root<Dict> kwr(vm, VAL_NONE);
      if (i_c(inst) != 0 && R(i_c(inst) - 1) != VAL_NONE) {
        Value kv = R(i_c(inst) - 1);
        if (!(v_is_ptr(kv) && v_ptr(kv)->tt == T_DICT))
          pyl_error(vm, EXC_TYPE, "**kwargs argument must be a dict");
        kwr.set(kv);
      }
      Handle<Dict> kw = kwr.handle();
      // kw 寄存器会被被调帧覆盖：Root 槽保住到 bind_args/native 调用消费为止。
      stack_grow(vm, vm.co, fi + la->size + 4);
      for (uint32_t i = 0; i < la->size; i++) vm.co->stack[fi + 1 + i] = la->items[i];
      int pre_rc = precall(vm, fi, la->size, kw);
      // precall 已消费 kw：lp_kw 随作用域/栈展开自动摘链
      if (pre_rc == PRE_PY_FRAME) {
        ci = vm.co->ci;
        base = ci->base;
        proto = ci->proto;
        pc = proto->code;
          // 指令边界（进入被调帧）
        continue;
      }
      if (vm.co->stack_top > vm.co->ci->frame_top)
        stack_shrink_top(vm.co, vm.co->ci->frame_top);
      gc_safepoint_blocked(vm);
      VM_BREAK();
    }
    VM_CASE(TAILCALL) {
      // 畸形字节码：B=0 会让 nargs-1 无符号下溢（审计-11 L2）
      if (i_b(inst) == 0)
        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: TAILCALL with zero argument count");
      // 调试：TAILCALL 同样按 CALL 事件分发
      if (__builtin_expect(vm.mon_any != 0, 0)) {
        uint32_t fi0 = (uint32_t)(base - vm.co->stack) + i_a(inst);
        uint32_t n0 = (uint32_t)i_b(inst) - 1;
        Value arg0 = vm.mon->missing;
        uint32_t start = 1;
        if (i_k(inst) && vm.co->stack[fi0 + 1] == VAL_NOSELF) start = 2;
        if (n0 >= start) arg0 = vm.co->stack[fi0 + start];
        uint32_t off0 = (uint32_t)(pc - 1 - proto->code);
        if (mon_call_event(vm, proto, off0, vm.co->stack[fi0], arg0)) {
          ci = vm.co->ci;
          base = ci->base;
          proto = ci->proto;
        }
      }
      uint32_t fi = (uint32_t)(base - vm.co->stack) + i_a(inst);
      uint32_t nargs = (uint32_t)i_b(inst) - 1;
      if (nargs > 0 && i_k(inst) && vm.co->stack[fi + 1] == VAL_NOSELF) {
        memmove(vm.co->stack + fi + 1, vm.co->stack + fi + 2, (size_t)(nargs - 1) * sizeof(Value));
        nargs -= 1;
      }
      Value fv = vm.co->stack[fi];
      chk_def(vm, fv);
      Root<Dict> kwr(vm, VAL_NONE);
      if (i_c(inst) != 0 && R(i_c(inst) - 1) != VAL_NONE) {
        Value kv = R(i_c(inst) - 1);
        if (!(v_is_ptr(kv) && v_ptr(kv)->tt == T_DICT))
          pyl_error(vm, EXC_RUNTIME, "TAILCALL kw expects dict");
        kwr.set(kv);
      }
      Handle<Dict> kw = kwr.handle();
      // 异常统一走 C++ 展开（M1 起）：RAII 根节点，栈展开自动摘链。
      Coroutine* co = vm.co;
      // bound 解包（self 方法递归——状态机主流形态；上限 4 跳防病态链）
      for (int gd = 0; gd < 4 && v_is_ptr(fv) && v_ptr(fv)->tt == T_BOUND; gd++) {
        Bound* b = (Bound*)v_ptr(fv);
        stack_grow(vm, co, fi + nargs + 3 + 64);
        base = co->ci->base;  // 🔴 stack_grow 搬栈（倍增 + 释放旧栈）：裸 base 重取——否则下方
        if (co->stack_top < fi + nargs + 3)
          stack_raise_top(co, fi + nargs + 3, fi + nargs + 2);  // +2 暂存槽清残留（实参区已含 self）
        memmove(co->stack + fi + 2, co->stack + fi + 1, nargs * sizeof(Value));
        co->stack[fi + 1] = b->self;
        co->stack[fi] = b->func;
        fv = b->func;
        nargs += 1;
      }
      if (!v_is_ptr(fv))
        pyl_error(vm, EXC_TYPE, "'%s' object is not callable", pyl_type_name(vm, fv));
      GCObject* fo = v_ptr(fv);
      if (fo->tt == T_NATIVE) {  // native：原地调用，结果落 [fi]——下条 RETURN 收尾
        stack_grow(vm, co, fi + nargs + 2 + 64);
        stack_raise_top(co, fi + nargs + 2, fi + 1 + nargs);  // +2 暂存槽清残留（同 precall）
        uint32_t roots0 = co->roots_n;  // 同 OP_CALL native 分支：native 内 RootScope 水位回收
          Value nr;
        if (__builtin_expect(vm.mon != nullptr && vm.mon->profile_c_active != 0, 0)) {
          uint32_t coff = 0;
          if (proto && proto->code && pc > proto->code) coff = (uint32_t)(pc - proto->code) - 1;
          nr = mon_native_call(vm, ((Native*)fo)->fn, fi + 1, (int)nargs, kw, fv, proto, coff);
        } else {
          nr = ((Native*)fo)->fn(vm, fi + 1, (int)nargs, kw);
        }
        co->roots_n = roots0;
        co->stack[fi] = nr;
        if (co->stack_top > co->ci->frame_top)
          stack_shrink_top(co, co->ci->frame_top);
        // native 已消费 kw：kwr 随作用域/栈展开自动摘链
        gc_safepoint_blocked(vm);
        VM_BREAK();
      }
      if (fo->tt == T_FUNCTION && !((((Function*)fo)->p->flags) & PF_GENERATOR)) {
        // 调试开启时不做尾调用帧复用：保留 f_back 帧链（pdb w/u/d 与 CPython 一致）
        if (__builtin_expect(vm.mon_active != 0, 0)) {
          int mrc = precall(vm, fi, nargs, kw);
          // precall 已消费 kw：lp_kw 随作用域/栈展开自动摘链
          if (mrc == PRE_PY_FRAME) {
            ci = vm.co->ci;
            base = ci->base;
            proto = ci->proto;
            pc = proto->code;
            continue;
          }
          gc_safepoint_blocked(vm);
          VM_BREAK();
        }
        // T_TYPE 原地 __init__ 帧（CI_INIT_RET）不可复用尾调用帧：帧复用会把 self 槽覆盖成
        // 尾调用的实参，且返回值须整体替换为 self。落到下方 C 层完整调用（随后 RETURN 统一改返 self）。
        if (!ci_init_ret(ci)) {
        Function* fn = (Function*)fo;
        Proto* p = fn->p;
        if (__builtin_expect(vm.mon_any != 0, 0)) {
          mon_frame_pop(vm, ci);  // 帧复用：旧函数帧失效
          // last_line+mon_id 相邻，一次 8 字节清零；🔴须先于 bind_args：默认参数 thunk 调
          // sys._getframe(1) 时不得命中上一函数的 FrameObj（否则产生孤立帧）
          uint64_t dbg0 = 0;
          memcpy(&ci->last_line, &dbg0, sizeof dbg0);
        }
        close_upvals_from(vm, base);  // 旧帧开放 upvalue 关闭（RETURN 同款）
        {
          uint32_t base_off = (uint32_t)(base - co->stack);
          // Lua luaD_pretailcall 同型：func+args 下移回本帧 func 槽——否则被调者的callee 寄存器逐层上爬（每层 +A 槽），深递归线性耗栈，TCO 失效
          uint32_t caller_fi = base_off - 1;
          uint32_t old_end = fi + 1 + nargs;  // 旧调用区末（callee+args）
          memmove(co->stack + caller_fi, co->stack + fi, (size_t)(1 + nargs) * sizeof(Value));
          uint32_t new_end = caller_fi + 1 + nargs;
          for (uint32_t i = base_off; i < old_end; i++)
            if (i >= new_end) co->stack[i] = VAL_NONE;  // 旧活动区残槽清（槽死亡契约）
          fi = caller_fi;
        }
        stack_grow(vm, co, fi + 1 + p->maxstack);
        Proto* caller_proto = ci->proto;
        Instruction* caller_saved_pc = ci->saved_pc;
        // 帧复用：CallInfo 不增（深递归 O(1)）；entry_top 保持外层基准（RETURN 收缩语义不变）
        ci->proto = p;
        ci->base = co->stack + fi + 1;
        ci->saved_pc = p->code;
        ci->frame_top = fi + 1 + p->maxstack;
        // 尾调用切入更小 maxstack：收缩旧帧高槽（保留实参区，vararg 实参可超 maxstack）
        {
          uint32_t args_end = fi + 1 + nargs;
          uint32_t shrink_to = args_end > ci->frame_top ? args_end : ci->frame_top;
          if (shrink_to < co->stack_top) stack_shrink_top(co, shrink_to);
        }
        stack_raise_top(co, ci->frame_top, fi + 1 + nargs);  // P0 抬升契约清窗
        for (uint32_t i = fi + 1 + nargs; i < ci->frame_top; i++) co->stack[i] = VAL_UNDEF;
        try {
          bind_args(vm, fi, fn, nargs, kw);
        } catch (...) {
          ci->proto = caller_proto;
          ci->saved_pc = caller_saved_pc;
          throw;
        }
        proto = p;
        base = ci->base;
        pc = p->code;
        ci = vm.co->ci;  // SYNC 展开式（同 CALL_LIST）
        // bind_args 已消费 kw：lp_kw 随作用域/栈展开自动摘链
        gc_safepoint_blocked(vm);  // 安全点（原 CALL 尾同款）
        base = vm.co->ci->base;  // gc_check 可经 drain 回调/缩容搬迁栈
        continue;
        }
      }
      // 生成器（建协程即返回）与构造/__call__/wrapper 等罕见形态：C 层完整调用（生成器无栈深问题；罕见路径不做 TCO，正确性优先）
      {
        Value r;
        // 只有生成器建协程返回；普通函数（含 CI_INIT_RET 帧里的 `return super().__init__()`）
        // 必须真调用——旧代码只看 T_FUNCTION，把普通尾调用误当生成器造了个死 Coroutine。
        if (fo->tt == T_FUNCTION && ((((Function*)fo)->p->flags) & PF_GENERATOR)) {
          List* la = pyl_new_list_tmp(vm);
          // la 到被 g->gen_args 接住之前只有分配——不是 GC 点（precall 生成器分支同型）
          for (uint32_t i = 0; i < nargs; i++) list_push(vm, la, co->stack[fi + 1 + i]);
          Coroutine* g = pyl_new_coroutine_tmp(vm, fv, ::pyl::root_arg<List>(vm, la));
          g->asyncgen = (((Function*)fo)->p->flags & PF_ASYNCGEN) ? 1 : 0;
          if (kw) {
            stack_grow(vm, g, la->size + 3);
            for (uint32_t i = 0; i <= la->size; i++) g->stack[i] = VAL_NONE;
            g->stack[1 + la->size] = kw.value();
            stack_raise_top(g, 2 + la->size, 2 + la->size);
          }
          r = v_ptrv(g);
        } else {
          r = pyl_call_kw(vm, fv, co->stack + fi + 1, nargs, kw);
        }
        co->stack[fi] = r;
        // 调用已消费 kw：lp_kw 随作用域/栈展开自动摘链
        gc_safepoint_blocked(vm);
        VM_BREAK();  // 下条 RETURN 收尾
      }
    }
    VM_CASE(RETURN) {
      Value result = R(i_a(inst));
      chk_def(vm, result);  // 监控事件也不得收到未初始化寄存器
      if (__builtin_expect(vm.mon_any != 0, 0)) {
        ci = vm.co->ci;
        if (vm.mon_active) {
          uint32_t off0 = (uint32_t)(pc - 1 - proto->code);
          mon_return_event(vm, proto, off0, result);
          ci = vm.co->ci;  // 回调可能搬栈/改栈顶：重载后重读返回值
          base = ci->base;
          proto = ci->proto;
          result = R(i_a(inst));
        }
        if (vm.mon_frames) mon_frame_pop(vm, ci);
      }
      close_upvals_from(vm, base);
      CallInfo* done = ci;
      // T_TYPE 原地 __init__ 帧：整体调用结果必须是 self（而非 __init__ 返回值），且 CPython
      // 语义要求 __init__ 返回 None——非 None 必须先抛 TypeError，不能静默丢弃。
      Value out = result;
      char init_err[288];
      init_err[0] = 0;
      if (__builtin_expect(ci_init_ret(done), 0)) {
        if (__builtin_expect(result != VAL_NONE, 0)) {
          const char* tn = "?";
          Value self = done->init_self;
          if (v_is_ptr(self) && v_ptr(self)->tt == T_INSTANCE) {
            Type* st = ((Instance*)v_ptr(self))->type;
            if (st && st->name) tn = st->name->data;
          }
          // 消息在帧仍存活时成型：下面先出栈/清死区再抛——否则异常回溯时 vm.co->ci
          // 仍是已返回的 __init__ 帧，它自己的 except TypeError 能捕获并继续执行（且
          // mon_unwind_frame 会重复弹栈；审计-11 H7）。
          snprintf(init_err, sizeof init_err, "%s() should return None, not '%s'",
                   tn, pyl_type_name(vm, result));
        }
        out = done->init_self;  // 独立根槽：base[0] 可能已被脚本改写/覆盖
      }
      Coroutine* co = vm.co;
      co->ci = done->prev;
      if (co->active_frames) co->active_frames--;
      co->ci->next = nullptr;
      // 先收缩清死区（result 已提入局部；func 槽在清区内），后写回返回值——若先写后清会把刚落位的返回值清成 None（pyl_call 读回 None）。
      if (co->ci == &co->base_ci) {
        stack_shrink_top(co, (uint32_t)(done->func - co->stack));
      } else {
        uint32_t old_top = co->stack_top;
        uint32_t new_top = done->entry_top;
        co->stack_top = new_top;
        uint32_t clear_end = old_top > new_top ? old_top : new_top;
        for (Value* s = done->base; s < co->stack + clear_end; s++) *s = VAL_NONE;
      }
      *done->func = out;  // 写回 func 槽（归还节点前）
      ci_free(vm, done);
      if (init_err[0]) pyl_error(vm, EXC_TYPE, "%s", init_err);
#ifdef PYL_VM_TRACE
      {
        char tb[160];
        int tn = snprintf(tb, sizeof(tb), "[vm] RETURN pop: ci=%p entry=%p base=%p match=%d\n",
                          (void*)co->ci, (void*)entry_ci, (void*)&co->base_ci,
                          (int)(co->ci == entry_ci || co->ci == &co->base_ci));
        if (tn > 0) { if (tn > (int)sizeof(tb) - 1) tn = (int)sizeof(tb) - 1; _write(2, tb, (unsigned)tn); }
      }
#endif
      if (co->ci == &co->base_ci && vm.inl_top && vm.inl_top->gen == co) {
        InlineResume* ir = vm.inl_top;
        uint8_t mode0 = ir->mode;
        uint8_t op0 = ir->op;
        co->status = CO_DEAD;
        co->active_frames = 0;
        co->err_flag = 0;
        co->yield_value = VAL_NONE;
        co->pending_exc = VAL_NONE;
        co->resume_arg = VAL_NONE;
        co->gen_func = VAL_NONE;
        co->gen_args = nullptr;
        if (mode0 == 1) {
          if (op0 == PY_RESUME_NEXT) {
            // next(gen) 耗尽：无返回值，返回调用方后在 CALL 点抛 StopIteration。
            inl_resume_end(vm, ir, false, VAL_NONE);
            ci = vm.co->ci;
            base = ci->base;
            proto = ci->proto;
            pc = ir->caller_pc;
            pyl_error(vm, EXC_STOPITER, "");
          }
          if (op0 == PY_RESUME_CLOSE) {
            // close() 正常完成（含捕获 GeneratorExit 后 return）：恒返回 None。
            inl_resume_end(vm, ir, true, VAL_NONE);
            ci = vm.co->ci;
            base = ci->base;
            proto = ci->proto;
            pc = ir->caller_pc;
            VM_BREAK();
          }
          // send/await/yield-from/throw：耗尽返回生成器 return 值
          inl_resume_end(vm, ir, true, out);
          ci = vm.co->ci;
          base = ci->base;
          proto = ci->proto;
          pc = ir->caller_pc;
          VM_BREAK();
        }
        inl_resume_end(vm, ir, false, VAL_NONE);
        ci = vm.co->ci;
        base = ci->base;
        proto = ci->proto;
        pc = ir->caller_pc;
        VM_BREAK();
      }
      if (co->ci == entry_ci || co->ci == &co->base_ci) {
        pyl_gc_pause_exit_check(vm, pause_depth0, "pylV_execute");
        return ExecOutcome{out, 0};  // init 帧：返回 self（pyl_call_kw(class) 直调路径）
      }
      SYNC();
      // 纯 Python 递归（无循环/无分配）的回收安全点：每层 RETURN 兑现一次回边级轮询。
      // 没有它，深递归拼接/大整数运算在无回边、无大分配时可能一路冲到底直到 OOM。
      if (__builtin_expect(gc_backedge_due(vm), 0)) {
        gc_safepoint_blocked(vm);
        SYNC();  // gc_check 可经 drain 回调/缩容搬栈
      }
      pc = ci->saved_pc;
      continue;
    }
    VM_CASE(CLOSE) close_upvals_from(vm, base + i_a(inst)); VM_BREAK();

    VM_CASE(ADDI) {
      uint32_t _a = i_a(inst);
      Value bv = base[i_a(inst)];  // A=src+dst（B 字段是 iAsBx 立即数编码的一部分）
      int64_t imm = i_sbx(inst);
      bool done = false;
      if (v_is_int(bv)) {
        __int128 rr = (__int128)v_int(bv) + imm;
        if (i_fits48((int64_t)rr)) { R(_a) = v_int48((int64_t)rr); done = true; }
      } else if (v_is_double(bv)) {
        R(_a) = v_dblv(v_dbl(bv) + (double)imm);
        done = true;
      }
      if (done) { DISPATCH_NEXT(); }  // 快路径纯寄存器（慢路径才可能重入）
      Value iv = v_int48(imm);  // 慢路径右操作数（±65535 恒在 int48 域）
      pyl_arith(vm, OP_ADD, bv, iv, _a);  // 🔴k 位在 iAsBx 中=立即数 bit0

      VM_BREAK();
    }
    VM_CASE(SUBI) {
      uint32_t _a = i_a(inst);
      Value bv = base[i_a(inst)];  // A=src+dst（B 字段是 iAsBx 立即数编码的一部分）
      int64_t imm = i_sbx(inst);
      bool done = false;
      if (v_is_int(bv)) {
        __int128 rr = (__int128)v_int(bv) - imm;
        if (i_fits48((int64_t)rr)) { R(_a) = v_int48((int64_t)rr); done = true; }
      } else if (v_is_double(bv)) {
        R(_a) = v_dblv(v_dbl(bv) - (double)imm);
        done = true;
      }
      if (done) { DISPATCH_NEXT(); }  // 快路径纯寄存器（慢路径才可能重入）
      Value iv = v_int48(imm);
      pyl_arith(vm, OP_SUB, bv, iv, _a);  // 🔴k 位不可读（同 ADDI）——原位走 ISUBI

      VM_BREAK();
    }
    VM_CASE(MULI) {
      uint32_t _a = i_a(inst);
      Value bv = base[i_a(inst)];  // A=src+dst（B 字段是 iAsBx 立即数编码的一部分）
      int64_t imm = i_sbx(inst);
      bool done = false;
      if (v_is_int(bv)) {
        // 位宽护栏：|a|*|imm| > 2^62 不走 int48 直算（落慢路径升 bigint）
        int64_t x = v_int(bv);
        unsigned __int128 ux = x < 0 ? (unsigned __int128)(-(x + 1)) + 1 : (unsigned __int128)x;
        unsigned __int128 ui = imm < 0 ? (unsigned __int128)(-imm) : (unsigned __int128)imm;
        if (x == 0 || imm == 0 || ux * ui <= (1ull << 62)) {
          __int128 rr = (__int128)x * imm;
          if (i_fits48((int64_t)rr)) { R(_a) = v_int48((int64_t)rr); done = true; }
        }
      } else if (v_is_double(bv)) {
        R(_a) = v_dblv(v_dbl(bv) * (double)imm);
        done = true;
      }
      if (done) { DISPATCH_NEXT(); }  // 快路径纯寄存器（慢路径才可能重入）
      Value iv = v_int48(imm);
      pyl_arith(vm, OP_MUL, bv, iv, _a);  // 🔴k 位不可读（同 ADDI）——原位走 IMULI

      VM_BREAK();
    }
    // 原位变体：k 位不可用（iAsBx 的 bit15 与 Bx 重叠）——独立操作码。
    VM_CASE(IADDI) {
      uint32_t _a = i_a(inst);
      Value bv = base[i_a(inst)];  // A=src+dst
      Value iv = v_int48(i_sbx(inst));
      if (v_is_int(bv)) {
        __int128 rr = (__int128)v_int(bv) + i_sbx(inst);
        if (i_fits48((int64_t)rr)) { R(_a) = v_int48((int64_t)rr); DISPATCH_NEXT(); }  // 纯寄存器，无重入
      } else if (v_is_double(bv)) {
        R(_a) = v_dblv(v_dbl(bv) + (double)i_sbx(inst));
        DISPATCH_NEXT();
      }
      pyl_arith_inplace(vm, OP_ADD, bv, iv, _a);

      VM_BREAK();
    }
    VM_CASE(ISUBI) {
      uint32_t _a = i_a(inst);
      Value bv = base[i_a(inst)];  // A=src+dst
      Value iv = v_int48(i_sbx(inst));
      if (v_is_int(bv)) {
        __int128 rr = (__int128)v_int(bv) - i_sbx(inst);
        if (i_fits48((int64_t)rr)) { R(_a) = v_int48((int64_t)rr); DISPATCH_NEXT(); }  // 纯寄存器，无重入
      } else if (v_is_double(bv)) {
        R(_a) = v_dblv(v_dbl(bv) - (double)i_sbx(inst));
        DISPATCH_NEXT();
      }
      pyl_arith_inplace(vm, OP_SUB, bv, iv, _a);

      VM_BREAK();
    }
    VM_CASE(IMULI) {
      uint32_t _a = i_a(inst);
      Value bv = base[i_a(inst)];  // A=src+dst
      Value iv = v_int48(i_sbx(inst));
      if (v_is_int(bv)) {
        int64_t x = v_int(bv);
        int64_t imm = i_sbx(inst);
        unsigned __int128 ux = x < 0 ? (unsigned __int128)(-(x + 1)) + 1 : (unsigned __int128)x;
        unsigned __int128 ui = imm < 0 ? (unsigned __int128)(-imm) : (unsigned __int128)imm;
        if (x == 0 || imm == 0 || ux * ui <= (1ull << 62)) {
          __int128 rr = (__int128)x * imm;
          if (i_fits48((int64_t)rr)) { R(_a) = v_int48((int64_t)rr); DISPATCH_NEXT(); }  // 纯寄存器，无重入
        }
      } else if (v_is_double(bv)) {
        R(_a) = v_dblv(v_dbl(bv) * (double)i_sbx(inst));
        DISPATCH_NEXT();
      }
      pyl_arith_inplace(vm, OP_MUL, bv, iv, _a);

      VM_BREAK();
    }
    VM_CASE(ADD) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv) && i_fits48(v_int(bv) + v_int(cv))) {
        R(_a) = v_int48(v_int(bv) + v_int(cv));
        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_ADD_II, 0);
      } else if (v_is_double(bv) && v_is_double(cv)) {
        R(_a) = v_dblv(v_dbl(bv) + v_dbl(cv));
        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_ADD_FF, 1);
      } else if (i_k(inst)) pyl_arith_inplace(vm, OP_ADD, bv, cv, _a);
      else                pyl_arith(vm, OP_ADD, bv, cv, _a);

    } VM_BREAK();
    VM_CASE(SUB) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv) && i_fits48(v_int(bv) - v_int(cv))) {
        R(_a) = v_int48(v_int(bv) - v_int(cv));
        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_SUB_II, 0);
      } else if (v_is_double(bv) && v_is_double(cv)) {
        R(_a) = v_dblv(v_dbl(bv) - v_dbl(cv));
        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_SUB_FF, 1);
      } else if (i_k(inst)) pyl_arith_inplace(vm, OP_SUB, bv, cv, _a);
      else                pyl_arith(vm, OP_SUB, bv, cv, _a);

    } VM_BREAK();
    VM_CASE(MUL) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      bool _fast = false;
      if (v_is_int(bv) && v_is_int(cv)) {
        __int128 r = (__int128)v_int(bv) * v_int(cv);  // 两 int48 积可达 ~2^94：128 位判界，界外回落
        if (r >= -(__int128)(1ll << 47) && r < (__int128)(1ll << 47)) {
          R(_a) = v_int48((int64_t)r); _fast = true;
          quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_MUL_II, 0);
        }
      } else if (v_is_double(bv) && v_is_double(cv)) {
        R(_a) = v_dblv(v_dbl(bv) * v_dbl(cv)); _fast = true;
        quicken_try(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_MUL_FF, 1);
      }
      if (!_fast) {
        if (i_k(inst)) pyl_arith_inplace(vm, OP_MUL, bv, cv, _a);
        else           pyl_arith(vm, OP_MUL, bv, cv, _a);
      }

    } VM_BREAK();
    // ---- 自适应特化变体：int48 直算，失配/越界原位去特化回泛型（k 位随指令保留）----
    VM_CASE(ADD_II) {
      uint32_t _a = i_a(inst);
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) {
        int64_t r = v_int(bv) + v_int(cv);  // 两 int48 之和恒在 i64 域
        if (i_fits48(r)) { R(_a) = v_int48(r); DISPATCH_NEXT(); }  // 纯寄存器：无需重载 ci/base/proto
      }
      quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_ADD);
      if (i_k(inst)) pyl_arith_inplace(vm, OP_ADD, bv, cv, _a);
      else           pyl_arith(vm, OP_ADD, bv, cv, _a);
      VM_BREAK();
    }
    VM_CASE(SUB_II) {
      uint32_t _a = i_a(inst);
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) {
        int64_t r = v_int(bv) - v_int(cv);
        if (i_fits48(r)) { R(_a) = v_int48(r); DISPATCH_NEXT(); }  // 纯寄存器：无需重载 ci/base/proto
      }
      quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_SUB);
      if (i_k(inst)) pyl_arith_inplace(vm, OP_SUB, bv, cv, _a);
      else           pyl_arith(vm, OP_SUB, bv, cv, _a);
      VM_BREAK();
    }
    VM_CASE(MUL_II) {
      uint32_t _a = i_a(inst);
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) {
        __int128 r = (__int128)v_int(bv) * v_int(cv);
        if (r >= -(__int128)(1ll << 47) && r < (__int128)(1ll << 47)) {
          R(_a) = v_int48((int64_t)r); DISPATCH_NEXT();  // 纯寄存器
        }
      }
      quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_MUL);
      if (i_k(inst)) pyl_arith_inplace(vm, OP_MUL, bv, cv, _a);
      else           pyl_arith(vm, OP_MUL, bv, cv, _a);
      VM_BREAK();
    }
    // ---- 浮点特化变体：直接 double 运算，失配原位去特化回泛型 ----
    VM_CASE(ADD_FF) {
      uint32_t _a = i_a(inst);
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_double(bv) && v_is_double(cv)) { R(_a) = v_dblv(v_dbl(bv) + v_dbl(cv)); DISPATCH_NEXT(); }
      quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_ADD);
      if (i_k(inst)) pyl_arith_inplace(vm, OP_ADD, bv, cv, _a);
      else           pyl_arith(vm, OP_ADD, bv, cv, _a);
      VM_BREAK();
    }
    VM_CASE(SUB_FF) {
      uint32_t _a = i_a(inst);
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_double(bv) && v_is_double(cv)) { R(_a) = v_dblv(v_dbl(bv) - v_dbl(cv)); DISPATCH_NEXT(); }
      quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_SUB);
      if (i_k(inst)) pyl_arith_inplace(vm, OP_SUB, bv, cv, _a);
      else           pyl_arith(vm, OP_SUB, bv, cv, _a);
      VM_BREAK();
    }
    VM_CASE(MUL_FF) {
      uint32_t _a = i_a(inst);
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_double(bv) && v_is_double(cv)) { R(_a) = v_dblv(v_dbl(bv) * v_dbl(cv)); DISPATCH_NEXT(); }
      quicken_deopt(vm, proto, (uint32_t)(pc - 1 - proto->code), inst, OP_MUL);
      if (i_k(inst)) pyl_arith_inplace(vm, OP_MUL, bv, cv, _a);
      else           pyl_arith(vm, OP_MUL, bv, cv, _a);
      VM_BREAK();
    }
    VM_CASE(DIV) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_DIV, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_DIV, base[i_b(inst)], base[i_c(inst)], _a);

      } VM_BREAK();
    VM_CASE(IDIV) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_IDIV, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_IDIV, base[i_b(inst)], base[i_c(inst)], _a);

      } VM_BREAK();
    VM_CASE(MOD) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_MOD, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_MOD, base[i_b(inst)], base[i_c(inst)], _a);

      } VM_BREAK();
    VM_CASE(POW) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_POW, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_POW, base[i_b(inst)], base[i_c(inst)], _a);

      } VM_BREAK();
    VM_CASE(NEG) { pyl_unary(vm, i_k(inst) ? OP_ADD : OP_NEG, base[i_b(inst)], i_a(inst));  } VM_BREAK();  // B 轨 dst；k=1 一元 +
    VM_CASE(BAND) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_BAND, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_BAND, base[i_b(inst)], base[i_c(inst)], _a);

      } VM_BREAK();
    VM_CASE(BOR) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_BOR, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_BOR, base[i_b(inst)], base[i_c(inst)], _a);

      } VM_BREAK();
    VM_CASE(BXOR) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_BXOR, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_BXOR, base[i_b(inst)], base[i_c(inst)], _a);

      } VM_BREAK();
    VM_CASE(SHL) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_SHL, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_SHL, base[i_b(inst)], base[i_c(inst)], _a);

      } VM_BREAK();
    VM_CASE(SHR) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_SHR, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_SHR, base[i_b(inst)], base[i_c(inst)], _a);

      } VM_BREAK();
    VM_CASE(BNOT) { pyl_unary(vm, OP_BNOT, base[i_b(inst)], i_a(inst));  } VM_BREAK();  // B 轨 dst
    VM_CASE(NOT) {
      Value bv = R(i_b(inst));
      chk_def(vm, bv);
      pyl_truthy(vm, bv, i_a(inst), true);  // B 轨 dst（invert=true 写反转布尔）

      VM_BREAK();
    }
    VM_CASE(ISNONE) {
      Value bv = R(i_b(inst));
      chk_def(vm, bv);
      R(i_a(inst)) = bv == VAL_NONE ? VAL_TRUE : VAL_FALSE;
      VM_BREAK();
    }
    VM_CASE(TRYGETFIELD) {  // ??. 全吞取属性：None/缺失 → None；其他异常照常上抛
      uint32_t kx = (ext << 8) | i_c(inst); ext = 0;  // EXTEND 高位拼低 8 位；随即清零
      Str* name = kname(vm, proto, kx);
      Value out;
      uint32_t _a = i_a(inst);
      chk_def(vm, base[i_b(inst)]);
      pyl_trygetattr(vm, base[i_b(inst)], name, &out, _a);  // B 轨 dst（ok?out:None）

      VM_BREAK();
    }
    VM_CASE(TRYGETTABLE) {  // ??. 全吞取下标：缺键/越界/不可下标 → None
      Value out;
      uint32_t _a = i_a(inst);
      chk_def(vm, base[i_b(inst)]);
      chk_def(vm, base[i_c(inst)]);
      pyl_trygetitem(vm, base[i_b(inst)], base[i_c(inst)], &out, _a);  // B 轨 dst

      VM_BREAK();
    }
    VM_CASE(LEN) {
      Value v = R(i_b(inst));
      if (v_is_ptr(v)) {
        GCObject* o = v_ptr(v);
        int64_t n = -1;
        switch (o->tt) {
          case T_LIST: n = (int64_t)((List*)o)->size; break;
          case T_TUPLE: n = (int64_t)((Tuple*)o)->len; break;
          case T_DICT: n = (int64_t)((Dict*)o)->elive; break;
          case T_SET: n = (int64_t)((Set*)o)->items->elive; break;
          case T_BYTES: n = (int64_t)((Bytes*)o)->len; break;
          case T_BYTEARRAY: n = (int64_t)((ByteArray*)o)->size; break;
          case T_STR: if (o->marked & GC_ASCII) n = (int64_t)((Str*)o)->len; break;
          default: break;
        }
        if (n >= 0) {
          R(i_a(inst)) = v_int48(n);
          DISPATCH_NEXT();
        }
      }
      pyl_len(vm, v, i_a(inst));
    } VM_BREAK();  // B 轨 dst（重载内物化 int）

    VM_CASE(CONCAT) {
      // k=1：codegen 展平的左结合 + 链（a+b+c）。k=0 保留 f-string 的 str() 拼接语义。
      if (i_k(inst)) {
        uint32_t b0 = i_b(inst), c0 = i_c(inst);
        bool all_str = true, all_int = true;
        uint64_t total = 0;
        for (uint32_t r = b0; r <= c0; r++) {
          Value v = vm.co->ci->base[r];
          chk_def(vm, v);
          if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) total += ((Str*)v_ptr(v))->len;
          else all_str = false;
          if (!v_is_int(v)) all_int = false;
        }
        if (all_str) {  // 一次分配结果串，省掉每个中间串
          if (total > 0x7FFFFFFFu) pyl_error(vm, EXC_MEMORY, "string too large");
          Str* out = (Str*)gc_alloc(vm, T_STR, sizeof(Str) + (size_t)total + 1);
          out->hash = 0;
          out->len = (uint32_t)total;
          bool ascii = true;
          uint32_t off = 0;
          for (uint32_t r = b0; r <= c0; r++) {
            Str* s = (Str*)v_ptr(vm.co->ci->base[r]);
            if (!(s->h.marked & GC_ASCII)) ascii = false;
            if (s->len) memcpy(out->data + off, s->data, s->len);
            off += s->len;
          }
          out->data[(uint32_t)total] = 0;
          if (ascii) out->h.marked |= GC_ASCII;
          vm.co->ci->base[i_a(inst)] = v_ptrv(out);
          gc_safepoint_blocked(vm);
          VM_BREAK();
        }
        if (all_int) {  // 纯整数链：单趟累加（溢出退回两两 pyl_arith 走 bigint）
          int64_t acc = 0;
          bool ovf = false;
          for (uint32_t r = b0; r <= c0; r++)
            if (__builtin_add_overflow(acc, v_int(vm.co->ci->base[r]), &acc)) {
              ovf = true;
              break;
            }
          if (!ovf) {
            vm.co->ci->base[i_a(inst)] = pyl_int(vm, acc);
            gc_safepoint_blocked(vm);
            VM_BREAK();
          }
        }
        // 混合/对象类型：按左结合两两 + 回退（错误顺序与结果类型同原实现）；
        // 局部 Root 保活中间结果，全部完成后再写入 R[A]（避免 A 与 [b0+1..c0] 别名或 b0==c0 漏写）。
        {
          Root<Value> rvr(vm, vm.co->ci->base[b0]);
          for (uint32_t r = b0 + 1; r <= c0; r++) {
            rvr.set(pyl_arith(vm, OP_ADD, rvr.get(), vm.co->ci->base[r]));
          }
          vm.co->ci->base[i_a(inst)] = rvr.get();
        }
        gc_safepoint_blocked(vm);
        VM_BREAK();
      }
      vm_op_concat_slow(vm, i_a(inst), i_b(inst), i_c(inst));
      gc_safepoint_blocked(vm);
      VM_BREAK();
    }
    VM_CASE(IN) {
      chk_def(vm, R(i_b(inst)));
      chk_def(vm, R(i_c(inst)));
      pyl_contains(vm, base[i_b(inst)], base[i_c(inst)], i_a(inst));  // B 轨 dst

      VM_BREAK();
    }

    // pyl_cmp 返回 2 = NaN 无序
    VM_CASE(ISEQ) {
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) {
        R(i_a(inst)) = v_int(bv) == v_int(cv) ? VAL_TRUE : VAL_FALSE;
        continue;  // 纯寄存器
      }
      chk_def(vm, bv); chk_def(vm, cv); pyl_eq(vm, bv, cv, i_a(inst));  // B 轨 dst
      VM_BREAK();
    }
    VM_CASE(ISNE) {
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) {
        R(i_a(inst)) = v_int(bv) != v_int(cv) ? VAL_TRUE : VAL_FALSE;
        continue;
      }
      chk_def(vm, bv); chk_def(vm, cv); pyl_ne(vm, bv, cv, i_a(inst));  // B 轨 dst
      VM_BREAK();
    }
    VM_CASE(ISLT) {
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) {
        R(i_a(inst)) = v_int(bv) < v_int(cv) ? VAL_TRUE : VAL_FALSE;
        continue;
      }
      chk_def(vm, bv); chk_def(vm, cv); pyl_cmp(vm, bv, cv, i_a(inst), 0);  // B 轨 dst（cmpop=0）
      VM_BREAK();
    }
    VM_CASE(ISLE) {
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) {
        R(i_a(inst)) = v_int(bv) <= v_int(cv) ? VAL_TRUE : VAL_FALSE;
        continue;
      }
      chk_def(vm, bv); chk_def(vm, cv); pyl_cmp(vm, bv, cv, i_a(inst), 1);  // B 轨 dst（cmpop=1）
      VM_BREAK();
    }
    VM_CASE(ISGT) {
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) {
        R(i_a(inst)) = v_int(bv) > v_int(cv) ? VAL_TRUE : VAL_FALSE;
        continue;
      }
      chk_def(vm, bv); chk_def(vm, cv); pyl_cmp(vm, bv, cv, i_a(inst), 2);  // B 轨 dst（cmpop=2）
      VM_BREAK();
    }
    VM_CASE(ISGE) {
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) {
        R(i_a(inst)) = v_int(bv) >= v_int(cv) ? VAL_TRUE : VAL_FALSE;
        continue;
      }
      chk_def(vm, bv); chk_def(vm, cv); pyl_cmp(vm, bv, cv, i_a(inst), 3);  // B 轨 dst（cmpop=3）
      VM_BREAK();
    }
    VM_CASE(ISID) {
      Value bv = R(i_b(inst)), cv = R(i_c(inst));
      chk_def(vm, bv);
      chk_def(vm, cv);
      R(i_a(inst)) = bv == cv ? VAL_TRUE : VAL_FALSE;
      continue;  // 纯寄存器
    }

    VM_CASE(JMP) {
      int32_t off = i_sj(inst);
      bool mon_ran = false;
      if (__builtin_expect(vm.mon_any != 0, 0)) {
        uint32_t cur = (uint32_t)(pc - 1 - proto->code);
        uint32_t dest = (uint32_t)(pc + off - proto->code);
        mon_branch_event(vm, proto, cur, dest, true);
        mon_ran = true;
      }
      pc += off;
      if (off < 0 && __builtin_expect(gc_backedge_due(vm), 0)) {
        gc_safepoint_blocked(vm);
        VM_BREAK();
      }
      if (mon_ran) { VM_BREAK(); }  // 回调可触发 stack_grow：须经 SYNC 重取 ci/base/proto
      DISPATCH_NEXT();
    }
    VM_CASE(JMPF) {  // iAsBx：A=条件寄存器，sBx=偏移
      chk_def(vm, R(i_a(inst)));
      if (!pyl_truthy(vm, R(i_a(inst)))) {
        int32_t off = i_sbx(inst);
        if (__builtin_expect(vm.mon_any != 0, 0)) {
          uint32_t cur = (uint32_t)(pc - 1 - proto->code);
          mon_branch_event(vm, proto, cur, (uint32_t)(pc + off - proto->code), false);
        }
        pc += off;
        if (off < 0 && __builtin_expect(gc_backedge_due(vm), 0)) {
          gc_safepoint_blocked(vm);
        }
      }
      VM_BREAK();
    }
    VM_CASE(JMPT) {
      chk_def(vm, R(i_a(inst)));
      if (pyl_truthy(vm, R(i_a(inst)))) {
        int32_t off = i_sbx(inst);
        if (__builtin_expect(vm.mon_any != 0, 0)) {
          uint32_t cur = (uint32_t)(pc - 1 - proto->code);
          mon_branch_event(vm, proto, cur, (uint32_t)(pc + off - proto->code), false);
        }
        pc += off;
        if (off < 0 && __builtin_expect(gc_backedge_due(vm), 0)) {
          gc_safepoint_blocked(vm);
        }
      }
      VM_BREAK();
    }

    VM_CASE(GETITER) {
      chk_def(vm, R(i_b(inst)));
      pyl_getiter(vm, base[i_b(inst)], i_a(inst));  // B 轨 dst

      VM_BREAK();
    }
    VM_CASE(FORITER) {  // 编码约定：iABC {A=迭代器, B=取值寄存器}；后随一条 JMP exit
      if (vm.prof) prof_sample(vm);
      Value out;
      uint32_t _b = i_b(inst);
      {
        Value itv = R(i_a(inst));
        if (v_is_ptr(itv) && v_ptr(itv)->tt == T_ITER) {
          Iter* it = (Iter*)v_ptr(itv);
          if (v_is_ptr(it->src) && v_ptr(it->src)->tt == T_RANGE) {
            Range* r = (Range*)v_ptr(it->src);
            __int128 v = (__int128)r->start + (__int128)it->pos * (__int128)r->step;
            bool done = r->step > 0 ? v >= (__int128)r->stop : v <= (__int128)r->stop;
            if (!done) {
              int64_t iv = (int64_t)v;
              if (i_fits48(iv)) {
                R(_b) = v_int48(iv);  // 免装箱（无 GC 点——R 直写安全）
              } else {
                // 罕见越界：pyl_int 分配可搬栈——恒稳写（R(_b)=pyl_int(...) 在 C++17右先左后序下 lhs 经陈旧 base，REBASE 审计同型陷阱）
                vm.co->ci->base[_b] = pyl_int(vm, iv);

              }
              it->pos += 1;
              if (__builtin_expect(vm.mon_active != 0, 0)) {  // 循环体方向分支（跳过 exit JMP）
                mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                 (uint32_t)(pc + 1 - proto->code), false);
                pc += 1;
                if (__builtin_expect(gc_backedge_due(vm), 0)) gc_safepoint_blocked(vm);
                VM_BREAK();
              }
              pc += 1;
              if (__builtin_expect(gc_backedge_due(vm), 0)) {
                gc_safepoint_blocked(vm);
                VM_BREAK();
              }
              DISPATCH_NEXT();
            }
            // 耗尽：落入下方通用路径（保持单一出口——JMP exit 协议不变）
          } else if (v_is_ptr(it->src)) {
            // 内联直迭代：list/tuple 逐元素读取（免每步跨 TU pyl_iternext + 函数指针分派）。
            // 语义与 iter_builtin_next 逐条对齐：list 按下标/当前 size（无 mutation 检查）、tuple 同型。
            GCObject* src = v_ptr(it->src);
            if (src->tt == T_LIST || src->tt == T_TUPLE) {
              Value ev;
              int64_t n = 0, pos = it->pos;
              bool have = false;
              if (src->tt == T_LIST) {
                List* l = (List*)src;
                n = (int64_t)l->size;
                if (pos < n) { ev = l->items[pos]; have = true; }
              } else {
                Tuple* t = (Tuple*)src;
                n = (int64_t)t->len;
                if (pos < n) { ev = t->items[pos]; have = true; }
              }
              if (have) {
                it->pos = pos + 1;
                R(_b) = ev;  // 纯寄存器写：无分配/无重入（items 读取在 GC 点之前）
                bool reentered = false;
                if (__builtin_expect(vm.mon_active != 0, 0)) {  // 循环体方向分支（跳过 exit JMP）
                  mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                                   (uint32_t)(pc + 1 - proto->code), false);
                  reentered = true;
                }
                pc += 1;
                // 回边 GC 轮询（与 FORLOOP 数值快路径同律：热循环唯一安全点）
                if (__builtin_expect(gc_backedge_due(vm), 0)) {
                  gc_safepoint_blocked(vm);
                  reentered = true;
                }
                if (reentered) { VM_BREAK(); }
                DISPATCH_NEXT();
              }
            }
            // 非 list/tuple 或耗尽：落入下方通用路径
          }
        }
      }
      {
        Value itv = R(i_a(inst));
        if (v_is_ptr(itv) && v_ptr(itv)->tt == T_COROUTINE && vm.mon_any == 0) {
          Coroutine* g = (Coroutine*)v_ptr(itv);
          InlineResume* ir = nullptr;
          if (inl_resume_begin(vm, g, pc, _b, 0, PY_RESUME_NONE, VAL_NONE, &ir)) {
            pc = g->pc;  // 从挂起点续跑（VM_BREAK 的 SYNC 重取 ci/base/proto 为生成器帧）
            VM_BREAK();
          }
        }
      }
      if (pyl_iternext(vm, R(i_a(inst)), &out, _b)) {  // B 轨 dst：命中写 out（shrink 轮实踩位）
        if (__builtin_expect(vm.mon_active != 0, 0))
          mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                           (uint32_t)(pc + 1 - proto->code), false);
        pc += 1;  // 有值：跳过随后的 JMP，进入循环体
      } else if (__builtin_expect(vm.mon_active != 0, 0)) {
        mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
      }

      VM_BREAK();  // 耗尽：落入下一条 JMP（exit）
    }

    VM_CASE(FORPREP) {
      // 数值模式：源 T_RANGE → R[A..A+2] 落 cur/stop/step（int48 免装箱，越界 pyl_int 恒稳写）
      uint32_t _a = i_a(inst);
      Value srcv = R(_a);
      chk_def(vm, srcv);
      if (v_is_ptr(srcv) && v_ptr(srcv)->tt == T_RANGE) {
        Range* r = (Range*)v_ptr(srcv);
        if (r->step > 0 ? r->start >= r->stop : r->start <= r->stop) {
          pc += i_sbx(inst);  // 空循环：直达出口
           VM_BREAK();
        }
        // 三状态槽写回：pyl_int 可分配可搬栈——一律经 ci->base 恒稳写（FORITER 越界同律）
        int64_t vs[3] = {r->start, r->stop, r->step};
        for (int i = 0; i < 3; i++)
          vm.co->ci->base[_a + i] = i_fits48(vs[i]) ? v_int48(vs[i]) : pyl_int(vm, vs[i]);
         VM_BREAK();
      }
      pyl_getiter(vm, srcv, _a);  // B 轨 dst

      VM_BREAK();
    }
    VM_CASE(FORLOOP) {
      // （skip-next：有值 pc+=1 进循环体，耗尽落入该 JMP——FORITER 同协议）
      if (vm.prof) prof_sample(vm);  // 回边采样（FORITER 同律：热循环唯一安全点）
      uint32_t _a = i_a(inst), _b = i_b(inst);
      Value itv = R(_a);
      // 模式判据：cur 为 int48 / Int64 箱 ⟺ 数值模式（FORPREP 数值形态落定；pyl_getiter产物恒非数值——iter(int) 在其层已 TypeError，实例/惰性迭代器等均非数值位型）。🔴不得判 T_ITER：pyl_getiter 对带 __next__ 的实例可原样返回实例本身（冒烟实锤——误判 T_ITER 会让自定义迭代器静默零圈）
      if (v_is_int(itv) || (v_is_ptr(itv) && v_ptr(itv)->tt == T_INT64)) {
        // 数值模式：R[A]=cur R[A+1]=stop R[A+2]=step（FORPREP 落定）
        Value stopv = R(_a + 1), stepv = R(_a + 2);
        if (v_is_int(itv) && v_is_int(stopv) && v_is_int(stepv)) {
          int64_t cur = v_int(itv), stop = v_int(stopv), step = v_int(stepv);
          if (step > 0 ? cur >= stop : cur <= stop) {  // 耗尽：落 JMP exit
            if (__builtin_expect(vm.mon_active != 0, 0)) {
              mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
              base = vm.co->ci->base;  // 回调可搬栈
            }
            continue;
          }
          R(_b) = itv;  // 循环变量 = cur 原值（位型搬运；先于下行 pyl_int，无搬栈风险）
          // cur/step 均在 int48 域（|v| < 2^47）——int64 直加恒不溢出，免 __int128
          int64_t niv = cur + step;
          if (i_fits48(niv)) R(_a) = v_int48(niv);  // 快路径无 GC 点（纯 R 写）——keep_trim 免（FORITER 快路径同律）
          else { vm.co->ci->base[_a] = pyl_int(vm, niv);  }
          bool reentered = false;
          if (__builtin_expect(vm.mon_active != 0, 0)) {  // 循环体方向分支
            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                             (uint32_t)(pc + 1 - proto->code), false);
            reentered = true;
          }
          pc += 1;  // 有值：跳过随后的 JMP（exit）
          if (__builtin_expect(gc_backedge_due(vm), 0)) {
            gc_safepoint_blocked(vm);
            reentered = true;
          }
          if (reentered) { VM_BREAK(); }
          DISPATCH_NEXT();
        }
        // 箱化慢路径（cur/stop/step 任一 Int64 箱）：v_as_int64 读，比较步进同上。
        int64_t cur, stop, step;
        if (v_as_int64(vm, itv, &cur) && v_as_int64(vm, R(_a + 1), &stop) &&
            v_as_int64(vm, R(_a + 2), &step)) {
          if (step > 0 ? cur >= stop : cur <= stop) {
            if (__builtin_expect(vm.mon_active != 0, 0)) {
              mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
              base = vm.co->ci->base;
            }
            continue;
          }
          vm.co->ci->base[_b] = itv;
          __int128 nc = (__int128)cur + (__int128)step;
          if (step > 0 ? nc >= (__int128)stop : nc <= (__int128)stop) {
            // 下一轮必耗尽（含 nc 越 INT64_MAX/INT64_MIN 的回绕边界）：直接置 cur=stop，免溢出与多余装箱
            vm.co->ci->base[_a] = vm.co->ci->base[_a + 1];
          } else {
            int64_t niv = (int64_t)nc;  // 数学保证 INT64_MIN < nc < INT64_MAX
            vm.co->ci->base[_a] = i_fits48(niv) ? v_int48(niv) : pyl_int(vm, niv);  // 恒稳写
          }
          bool reentered = false;
          if (__builtin_expect(vm.mon_active != 0, 0)) {
            mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                             (uint32_t)(pc + 1 - proto->code), false);
            reentered = true;
          }
          pc += 1;
          if (__builtin_expect(gc_backedge_due(vm), 0)) {
            gc_safepoint_blocked(vm);
            reentered = true;
          }
          if (reentered) { VM_BREAK(); }
          DISPATCH_NEXT();
        }
        if (__builtin_expect(vm.mon_active != 0, 0)) {
          mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
          base = vm.co->ci->base;
        }
          // 防御：状态损坏按耗尽退出（pc 不动 → 落入 JMP exit）
        continue;
      }
      // 通用模式：R[A] = FORPREP 物化的迭代器（T_ITER / 实例 / 惰性迭代器等——pyl_iternext 按位型内部分派，与旧 FORITER 完全同律）
      {
        if (v_is_ptr(itv) && v_ptr(itv)->tt == T_COROUTINE && vm.mon_any == 0) {
          Coroutine* g = (Coroutine*)v_ptr(itv);
          InlineResume* ir = nullptr;
          if (inl_resume_begin(vm, g, pc, _b, 0, PY_RESUME_NONE, VAL_NONE, &ir)) {
            pc = g->pc;  // 从挂起点续跑（VM_BREAK 的 SYNC 重取 ci/base/proto）
            VM_BREAK();
          }
        }
      }
      Value out = VAL_NONE;
      if (pyl_iternext(vm, itv, &out, _b)) {  // B 轨 dst：命中写 out（shrink 轮实踩位）
        if (__builtin_expect(vm.mon_active != 0, 0))
          mon_branch_event(vm, proto, (uint32_t)(pc - 1 - proto->code),
                           (uint32_t)(pc + 1 - proto->code), false);
        pc += 1;  // 有值：跳过随后的 JMP（exit）
      } else if (__builtin_expect(vm.mon_active != 0, 0)) {
        mon_stop_iteration(vm, proto, (uint32_t)(pc - 1 - proto->code), VAL_NONE);
      }

      VM_BREAK();  // 耗尽：落入下一条 JMP（exit）
    }

    VM_CASE(RAISE) {
      Value v = R(i_a(inst));
      chk_def(vm, v);
      if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        if (!exc_is(vm, v, EXC_BASE))
          pyl_error(vm, EXC_TYPE, "exceptions must derive from BaseException");
        // 异常统一走 C++ 展开（M1 起）：RAII 在 pyl_throw 展开时自动摘链；exc_link 可经用户 __setattr__
        // 重入并搬迁异常值，Root<Value> 就地更新局部量（审计-11 M4）。
        Root<Value> lp_v(RootLocalTag{}, vm, v);
        if (i_k(inst)) {
          Value cause = R(i_b(inst));
          chk_def(vm, cause);  // 缺省/垃圾槽不得进 exc_link
          Root<Value> lp_cause(RootLocalTag{}, vm, cause);  // exc_link 可重入：cause 随栈展开自动摘链
          if (!v_is_none(cause)) exc_link(vm, v, "__cause__", cause);
          exc_link(vm, v, "__suppress_context__", VAL_TRUE);
        }
        pyl_throw(vm, v);  // 隐式 __context__ 在 pyl_throw 单咽喉挂接
      }
      if (v_is_ptr(v) && v_ptr(v)->tt == T_TYPE) {
        // 🔴局部名不得叫 inst——会遮蔽指令变量致 i_k/i_b 读 Value 位（本轮实踩）
        Value cause = i_k(inst) ? R(i_b(inst)) : VAL_NONE;
        chk_def(vm, cause);  // 同上：缺省槽在 exc_link 前拦截
        Root<Value> lp_cause(RootLocalTag{}, vm, cause);  // 构造异常实例可重入用户 __new__/__init__
        Value exc_inst = pyl_call(vm, v, nullptr, 0);
        Root<Value> lp_exc(RootLocalTag{}, vm, exc_inst);
        if (!(v_is_ptr(exc_inst) && v_ptr(exc_inst)->tt == T_INSTANCE &&
              exc_is(vm, exc_inst, EXC_BASE)))
          pyl_error(vm, EXC_TYPE, "exceptions must derive from BaseException");
        if (i_k(inst)) {
          if (!v_is_none(cause)) exc_link(vm, exc_inst, "__cause__", cause);
          exc_link(vm, exc_inst, "__suppress_context__", VAL_TRUE);
        }
        pyl_throw(vm, exc_inst);
      }
      pyl_error(vm, EXC_TYPE, "exceptions must derive from BaseException");
    }
    VM_CASE(RERAISE) {
      vm.mon_reraise = 1;  // 调试：落点按 RERAISE 事件分发（而非 RAISE）
      Value ev;
      if (i_k(inst)) {
        // 裸 raise：运行期取当前活跃异常（当前帧或调用链上 except/finally 处理中的异常）
        ev = find_active_exc(vm);
        if (ev == VAL_NONE) pyl_error(vm, EXC_RUNTIME, "No active exception to reraise");
      } else {
        ev = R(i_a(inst));
        chk_def(vm, ev);  // 异常寄存器可能未初始化
      }
      pyl_throw(vm, ev);
    }

    VM_CASE(YIELD) {
      Coroutine* co = vm.co;
      if (!co->prev || !vm.resume_top)
        pyl_error(vm, EXC_RUNTIME, "yield outside generator");
      if (vm.resume_top && vm.native_depth > vm.resume_top->native_depth)
        pyl_error(vm, EXC_RUNTIME, "cannot yield across a native call boundary");
      Value yv = R(i_a(inst));
      chk_def(vm, yv);
      if (__builtin_expect(vm.mon_any != 0, 0)) {
        mon_yield_event(vm, proto, (uint32_t)(pc - 1 - proto->code), yv);  // 指令偏移（pc 已指向下一条）
        ci = vm.co->ci;
        base = ci->base;
        proto = ci->proto;
        yv = R(i_a(inst));
      }
      co->pc = pc;
      co->ci = ci;
      co->status = CO_SUSPENDED;
      // 【2026-11-22 结构化退役】gc_suspend_touch 删除
      co->yield_value = yv;
      gc_barrier(vm, (GCObject*)co, co->yield_value);
      co->err_flag = 0;
      if (vm.inl_top && vm.inl_top->gen == co && vm.resume_top == &vm.inl_top->rf) {
        InlineResume* ir = vm.inl_top;
        Value yv = co->yield_value;
        co->yield_value = VAL_NONE;  // 交棒：值由调用方帧持有（先取后清，见 inl_resume_end）
        uint8_t mode0 = ir->mode;
        if (mode0 == 1 && ir->op == (uint8_t)PY_RESUME_CLOSE) {
          // close() 中生成器捕获 GeneratorExit 后仍 yield：同 m_gen_close 报 RuntimeError。
          inl_resume_end(vm, ir, false, VAL_NONE);
          ci = vm.co->ci;
          base = ci->base;
          proto = ci->proto;
          pc = ir->caller_pc;
          pyl_error(vm, EXC_RUNTIME, "generator ignored GeneratorExit");
        }
        inl_resume_end(vm, ir, true, yv);
        ci = vm.co->ci;  // 调用方帧（原 FORITER/FORLOOP 或 CALL 所在 ci）
        base = ci->base;
        proto = ci->proto;
        pc = mode0 ? ir->caller_pc : ir->caller_pc + 1;  // CALL 续下一条；FORITER 跳过 JMP
        VM_BREAK();
      }
      Coroutine* caller = co->prev;
      caller->status = CO_RUNNING;
      vm.co = caller;
      // 正常让出：以状态码返回传递（不再走 C++ 异常展开），由 pyl_resume 统一收口。
      return ExecOutcome{co->yield_value, 1};
    }
    VM_CASE(RESUMEVAL) R(i_a(inst)) = vm.co->resume_arg; VM_BREAK();

#ifdef PYL_COMPUTED_GOTO
  bad_opcode:
    pyl_error(vm, EXC_RUNTIME, "invalid opcode %d", (int)op);
#else
    default:
      pyl_error(vm, EXC_RUNTIME, "invalid opcode %d", (int)op);
    }  // switch
#endif
    }  // inner for (;;)
    } catch (const PylThrown&) {
      // C++ 栈展开已析构 LocalPin/GcPause/StrBuf/Cxx 等 RAII 资源；这里只做 VM 状态收口。
      pyl_addr_root_land(vm, addr_root_n0);
      if (vm.mon) vm.mon->in_cb_mask = mon_cb0;
      const Value unwind_err = vm.err;
      try {
        mon_raise_landing(vm);
      } catch (...) {
        vm.err = unwind_err;
        vm.err_pending = 1;
      }
      if (vm.co == entry_co) vm.co->roots_n = roots_n0;
      else if (vm.inl_top && vm.inl_top->gen == vm.co)
        vm.co->roots_n = vm.inl_top->gen_roots_n0;
      // 同入口路径：unwind_find 的分配/用户回调可能再抛。捕获后保留原异常并走
      // 下方统一状态恢复。
      bool handled = false;
      try {
        handled = unwind_find(vm, entry_ci, &ci, &base, &proto, &pc);
      } catch (...) {
        vm.err = unwind_err;
        vm.err_pending = 1;
      }
      if (handled) {
        ext = 0;  // 处理器入口：EXTEND 累积作废
        continue;
      }
      unwind_inline_resumes_to(vm, inl_top0, inl_n0, resume_top0, entry_co, vm.err);
      if (vm.co == entry_co) entry_co->roots_n = roots_n0;
      vm.err_pending = 1;
      pyl_gc_pause_exit_check(vm, pause_depth0, "pylV_execute");
      return ExecOutcome{vm.err, 0};
    } catch (...) {
      // P0：非 PylThrown（std::bad_alloc/foreign）收口全局状态，再转成 PylThrown(MemoryError) 交给外层落点。
      pyl_addr_root_land(vm, addr_root_n0);
      if (vm.mon) vm.mon->in_cb_mask = mon_cb0;
      if (vm.co == entry_co) vm.co->roots_n = roots_n0;
      else if (vm.inl_top && vm.inl_top->gen == vm.co)
        vm.co->roots_n = vm.inl_top->gen_roots_n0;
      if (!vm.err_pending) {
        vm.err = v_is_ptr(vm.mem_err) ? vm.mem_err : VAL_NONE;
        vm.err_pending = 1;
      }
      unwind_inline_resumes_to(vm, inl_top0, inl_n0, resume_top0, entry_co, vm.err);
      if (vm.co == entry_co) entry_co->roots_n = roots_n0;
      pyl_gc_pause_exit_check(vm, pause_depth0, "pylV_execute");
      throw PylThrown{};
    }
  }  // outer for
#undef R
#undef SYNC
#undef VM_DISPATCH
#undef VM_CASE
#undef VM_BREAK
#undef DISPATCH_NEXT
}

// P0：native/exec 深度 RAII（异常展开自动恢复，替代手写 catch 递减）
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

// ---- 通用调用入口 ----
// 精确根：pyl_call_kw 的返回值在返回后【不再被 VM 保活】。调用方若要在下一个 safepoint
// 之后继续使用，必须写入扫描区或 RootScope。native call 边界由 precall 的 RootScope 收口。
Value pyl_call(VM& vm, Value f, Value* args, uint32_t nargs) {
#ifdef PYLUA_APICHECK
  gc_apicheck_note_caller(__builtin_return_address(0));  // 诊断：pyl_call 的调用点
#endif
  PYL_APICHECK_VALUE(vm, f, "pyl_call.f");
  return pyl_call_kw(vm, f, args, nargs, Handle<Dict>());
}

// 调用状态内核（不抛 Python 错误）：0=成功 out=返回值；1=错误 out=异常值（vm.err 同步）。
// 仅 wrap 真正的 C++ PylThrown（precall/bind_args 等边界错误）为状态；普通脚本错误由
// pylV_execute 以 err_pending 返回，避免 pyl_call_kw→pyl_pcall 的二次 throw/catch。
static int pyl_call_status(VM& vm, Value f, Value* args, uint32_t nargs, Handle<Dict> kw,
                           Value* out) {
  PYL_APICHECK_VALUE(vm, f, "pyl_call_kw.f");
  CallDepthGuard call_depth_guard(vm, "pyl_call_kw");
  ReentryGuard reentry_guard(vm, "pyl_call_kw");
  Coroutine* co = vm.co;
  uint32_t top = co->stack_top;
  // 「传不钉」契约：从进入本函数到下方 stack_raise_top 之间不得有任何重入（脚本执行/GC）——f 与全部实参在那之后才成根。
#ifdef PYLUA_APICHECK
  uint32_t reentry_seq0 = vm.reentry_seq;
#endif
  // ⚠️-5 修复：实参可别名本协程栈内区间（precall T_TYPE/ TAILCALL 传 co->stack+fi+1）
  Value* old_blk = (args && args >= co->stack && args + nargs <= co->stack + co->stacksize)
                       ? co->stack : nullptr;
  stack_grow(vm, co, top + nargs + 2 + 64);
  if (old_blk) args += (co->stack - old_blk);
  co->stack[top] = f;
  for (uint32_t i = 0; i < nargs; i++) co->stack[top + 1 + i] = args[i];
  stack_raise_top(co, top + 1 + nargs, top + 1 + nargs);
  gc_assert_allowed(vm, "pyl_call_kw");  // 实参已成根后才能进入可 GC 调用
#ifdef PYLUA_APICHECK
  if (vm.reentry_seq != reentry_seq0) {  // 传不钉契约：实参成根之前不得有任何重入
    fprintf(stderr, "[apicheck] pyl_call_kw: 实参成根之前发生重入（违反传不钉契约）\n");
    abort();
  }
#endif
  CallInfo* entry = co->ci;
  Value r = VAL_NONE;
  try {
    int pr = precall(vm, top, nargs, kw);
    if (pr == PRE_PY_FRAME) {
      // pylV_execute 正常路径把 PylThrown 收口为返回值；只有回溯诊断等极端路径会再抛。
      // 计数由 RAII 在异常路径也回退，否则 native/exec 深度永久漂移。
      CallExecDepthGuard exec_guard(vm);
      ExecOutcome ex = pylV_execute(vm, co->ci->proto->code, entry);
      if (ex.yielded) {  // 非生成器帧路径不应 yield；防御性按错误处理
        if (!vm.err_pending) {
          vm.err = v_is_ptr(vm.mem_err) ? vm.mem_err : VAL_NONE;
          vm.err_pending = 1;
        }
      }
      r = ex.val;
    } else {
      r = co->stack[top];
    }
    // 脚本帧的 RETURN 把返回值暂居在 *done->func
    if (co->stack_top == top) co->stack[top] = VAL_NONE;
    stack_shrink_top(co, top);
  } catch (const PylThrown&) {
    while (co->ci && co->ci != entry) {
      CallInfo* bad = co->ci;
      if (vm.mon_frames) mon_frame_pop_dead(vm, bad);
      close_upvals_from(vm, bad->base);
      co->ci = bad->prev;
      if (co->active_frames) co->active_frames--;
      if (co->ci) co->ci->next = nullptr;
      ci_free(vm, bad);
    }
    if (co->stack_top > top) stack_shrink_top(co, top);
    *out = vm.err;
    return 1;
  }
  if (vm.err_pending) {
    *out = vm.err;
    return 1;
  }
  *out = r;
  return 0;
}

Value pyl_call_kw(VM& vm, Value f, Value* args, uint32_t nargs, Handle<Dict> kw) {
  Value r = VAL_NONE;
  if (pyl_call_status(vm, f, args, nargs, kw, &r) != 0) {
    pyl_prepare_throw(vm, vm.err);
    throw PylThrown{};
  }
  return r;
}

// 落点收口：catch 到 PylThrown 后调本函数恢复 VM 状态
__attribute__((noinline)) void pyl_land_recover(VM& vm,
                                                Coroutine* entry_co, CallInfo* entry_ci,
                                                uint32_t entry_top, uint32_t entry_roots_n,
                                                uint32_t pause_depth0, uint32_t addr_root_n0) {
  (void)pause_depth0;
  // Root<Value> 先收口：被异常展开抛弃的帧里的 &局部 已失效，必须在任何可能再跑 GC/用户
  // 代码之前摘链（已退栈帧的节点随析构摘除，这里按水位兜底清理落点帧遗留节点）。
  pyl_addr_root_land(vm, addr_root_n0);
  // 注意：不能在这里按 abi_temp_floor 截断。pyl_land_recover 的落点可能在外层插件帧内部
  // （如 f_parse 内的 pcall_native），截断会把外层仍存活的临时句柄作废。各自帧在正常返回
  // 时释放；异常抛弃的帧由最外层插件入口/宿主 pcall 收口。
  // P0/H-12：不在此清空 vm.ext_self——被捕获的引擎内部 pyl_pcall（钩子/描述符/排序回调）
  // 不应破坏外层插件帧的 self 上下文；真正抛弃插件帧时由 ext_trampoline/pyl_ext_plugin_call
  // 的 catch 恢复各自保存的 save_self。
  if (vm.co == entry_co) {  // 防御：协程切换病理下不动（resume 侧自管）
    Coroutine* co = vm.co;
    co->roots_n = entry_roots_n;  // 精确根：被抛弃帧里的 RootScope 全部作废
    while (co->ci != entry_ci && co->ci != &co->base_ci) {  // 弹全部半压帧（unwind 同型）
      CallInfo* bad = co->ci;
      if (vm.mon_frames) mon_frame_pop(vm, bad);  // nogc: 仅 dict 查找/删除，不执行脚本、不入根
      close_upvals_from(vm, bad->base);
      co->ci = bad->prev;
      if (co->active_frames) co->active_frames--;
      co->ci->next = nullptr;
      ci_free(vm, bad);
    }
    stack_shrink_top(co, entry_top);
  }
}

// pcall 落点恢复（pyl_pcall / pyl_pcall_native 共用）：catch 到 PylThrown 后调本函数。
__attribute__((noinline)) static int pcall_land(VM& vm,
                                                Coroutine* entry_co, CallInfo* entry_ci,
                                                uint32_t entry_top, uint32_t entry_roots_n,
                                                Value* out, uint32_t pause_depth0,
                                                uint32_t addr_root_n0) {
  pyl_land_recover(vm, entry_co, entry_ci, entry_top, entry_roots_n, pause_depth0,
                   addr_root_n0);
  *out = vm.err;
  vm_clear_err_pending(vm);  // 错误已被本层消费，防止残留污染后续调用
  pyl_gc_pause_exit_check(vm, pause_depth0, "pyl_pcall");
  return 1;
}

int pyl_pcall(VM& vm, Value f, Value* args, uint32_t nargs, Value* out) {
  CallDepthGuard call_depth_guard(vm, "pyl_pcall");
  ReentryGuard reentry_guard(vm, "pyl_pcall");
  gc_assert_allowed(vm, "pyl_pcall");
  PYL_APICHECK_VALUE(vm, f, "pyl_pcall.f");
  // F1快照：precall/push_pyframe 的 bind_args 抛错窗（缺参/坏 kw/默认值 thunk）未经 execute unwind 直接落本帧
  Coroutine* volatile entry_co = vm.co;
  CallInfo* volatile entry_ci = vm.co->ci;
  uint32_t volatile entry_top = vm.co->stack_top;
  uint32_t volatile entry_roots_n = vm.co->roots_n;
  uint32_t volatile pause_depth0 = vm.pause_n;  // 活动 GcPause 守卫深度
  uint32_t volatile addr_root_n0 = vm.addr_root_n;
  uint32_t volatile mon_cb0 = vm.mon ? vm.mon->in_cb_mask : 0;
  try {
  Value r = VAL_NONE;
  if (pyl_call_status(vm, f, args, nargs, Handle<Dict>(), &r) != 0) {
    if (vm.mon) vm.mon->in_cb_mask = mon_cb0;
    return pcall_land(vm, entry_co, entry_ci, entry_top, entry_roots_n, out,
                      pause_depth0, addr_root_n0);
  }
  *out = r;
  } catch (const PylThrown&) {
    if (vm.mon) vm.mon->in_cb_mask = mon_cb0;
    return pcall_land(vm, entry_co, entry_ci, entry_top, entry_roots_n, out,
                      pause_depth0, addr_root_n0);
  } catch (...) {
    // 非 PylThrown（std::bad_alloc 等）：同一落点收口后原样上抛。
    if (vm.mon) vm.mon->in_cb_mask = mon_cb0;
    pyl_land_recover(vm, entry_co, entry_ci, entry_top, entry_roots_n, pause_depth0,
                     addr_root_n0);
    vm_clear_err_pending(vm);
    throw;
  }
  vm_clear_err_pending(vm);
  pyl_gc_pause_exit_check(vm, pause_depth0, "pyl_pcall");
  return 0;
}

// 原生保护调用：在 pyl_pcall 同款落点下运行一段原生序列 fn(vm, ud)
int pyl_pcall_native(VM& vm, void (*fn)(VM&, void*), void* ud, Value* out) {
  CallDepthGuard call_depth_guard(vm, "pyl_pcall_native");
  ReentryGuard reentry_guard(vm, "pyl_pcall_native");
  gc_assert_allowed(vm, "pyl_pcall_native");
  Coroutine* volatile entry_co = vm.co;
  CallInfo* volatile entry_ci = vm.co->ci;
  uint32_t volatile entry_top = vm.co->stack_top;
  uint32_t volatile entry_roots_n = vm.co->roots_n;
  uint32_t volatile pause_depth0 = vm.pause_n;  // 活动 GcPause 守卫深度
  uint32_t volatile addr_root_n0 = vm.addr_root_n;
  uint32_t volatile mon_cb0 = vm.mon ? vm.mon->in_cb_mask : 0;
  try {
  fn(vm, ud);  // 精确根：fn 内的临时根由调用方 native 帧 / 宿主 RootScope 收口
  // 错误码版 raise：C 回调正常返回但置了 pending —— 必须在清 err_pending 之前转抛，
  // 否则错误被静默吞掉（ctypes 闭包封送、make_struct 构造段都走这条路径）。
  if (vm.err_pending) throw PylThrown{};
  } catch (const PylThrown&) {
    if (vm.mon) vm.mon->in_cb_mask = mon_cb0;
    return pcall_land(vm, entry_co, entry_ci, entry_top, entry_roots_n, out,
                      pause_depth0, addr_root_n0);
  } catch (...) {
    // 同 pyl_pcall：非 PylThrown 也要收口后再抛（回收链路里的 fn 可能抛 bad_alloc）
    if (vm.mon) vm.mon->in_cb_mask = mon_cb0;
    pyl_land_recover(vm, entry_co, entry_ci, entry_top, entry_roots_n, pause_depth0,
                     addr_root_n0);
    vm_clear_err_pending(vm);
    throw;
  }
  vm_clear_err_pending(vm);
  pyl_gc_pause_exit_check(vm, pause_depth0, "pyl_pcall_native");
  return 0;
}

// ---- 协程 / 生成器 ----
Coroutine* pyl_new_coroutine_tmp(VM& vm, Value func, Handle<List> hargs) {
  Coroutine* co = (Coroutine*)gc_alloc_tmp(vm, T_COROUTINE, sizeof(Coroutine));
  // 半建窗防御：gc_alloc 不清零——下方初栈分配失败即异常抛出，对象已在 GC 链上而 base_ci 链指针/值字段全是垃圾
  memset((char*)co + sizeof(GCObject), 0, sizeof(Coroutine) - sizeof(GCObject));
  co->stacksize = 64;
  co->stack_os = 0;
  co->stack = (Value*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, 64 * sizeof(Value));
  if (!co->stack) pyl_throw_oom(vm, 64 * sizeof(Value));
  for (uint32_t i = 0; i < 64; i++) co->stack[i] = VAL_NONE;
  co->stack_top = 0;
  co->dead_wm = 64;
  co->co_roots_idx = UINT32_MAX;
  co->open_upvals = nullptr;
  co->base_ci = CallInfo{};
  co->ci = &co->base_ci;
  co->active_frames = 0;
  co->pc = nullptr;
  co->status = CO_NEW;
  co->gen_func = func;
  const Value argsv = hargs ? hargs.value() : v_ptrv((List*)nullptr);
  List* args = hargs ? (List*)v_ptr(argsv) : nullptr;
  co->gen_args = args;
  // 清扫期 T_COROUTINE 出生即 OLD：gen_func/gen_args 可为幼年（精确记忆集后必需）
  gc_barrier(vm, (GCObject*)co, func);
  if (args) gc_barrier(vm, (GCObject*)co, argsv);
  co->prev = nullptr;
  co->resume_arg = VAL_NONE;
  co->yield_value = VAL_NONE;
  co->pending_exc = VAL_NONE;
  co->err_flag = 0;
  co->asyncgen = 0;
  co->may_young = 1;  // 新建：字段/栈可能持有幼年引用，先按"需要扫描"处理
  gc_track_coroutine(vm, (GCObject*)co);
  // 协程出生即老年代；终结资格随 CO_SUSPENDED 动态变化，先入候选表避免全老年代复活扫描。
  if (vm.gc.heap) vm.gc.heap->note_old_finalizable((GCObject*)co);
  return co;
}
// 生成器/协程死亡出口公共体（pyl_resume 四处：未启动 throw 注入 / 首帧 bind_args错误 / 未捕获错误传播 / 正常耗尽）
static Value co_die_exit(VM& vm, Coroutine* co, ResumeFrame* rf,
                         Value val, bool err, bool* errored, bool pep479 = true) {
  // 先恢复协程/恢复链状态再执行可分配的 PEP 479 转换，避免 OOM 异常 遗留悬垂 resume_top 栈指针
  co->status = CO_DEAD;
  co->active_frames = 0;
  co->roots_n = 0;  // 死亡协程的 RootScope 全部作废
  co->err_flag = err ? 1 : 0;
  if (err) vm_clear_err_pending(vm);
  vm.mon_throw = 0;  // 未进入 execute 的注入（未启动生成器）不产生 PY_THROW 落点
  vm.co = rf->caller;
  vm.co->status = CO_RUNNING;
  vm.co->roots_n = rf->roots_n0;  // 生成器内的 RootScope 随死亡出口作废
  vm.resume_top = rf->prev;
  co->yield_value = VAL_NONE;
  co->pending_exc = VAL_NONE;
  co->resume_arg = VAL_NONE;
  co->gen_func = VAL_NONE;  // 死亡协程不再钉住 Function/参数表
  co->gen_args = nullptr;
  *errored = err;
  if (err && pep479) val = gen_stopiter_to_runtime(vm, val);  // PEP 479：生成器体内逃出的 StopIteration
  return val;  // 未根返回值：调用方必须立即写入扫描区/RootScope
}

static bool mon_py_resume_guarded(VM& vm, CallInfo* ci) {
  // 新轨：monitor 回调抛 PylThrown 时由 pyl_resume 的统一 catch 恢复协程/帧状态。
  mon_py_start(vm, ci, true);
  return true;
}

Value pyl_resume(VM& vm, Coroutine* co, Value arg, bool* errored) {
  // 「传不钉」契约：到下方 `co->resume_arg = arg` 之前不得有任何重入（arg 写入协程字段才成根——gc_trav_coroutine 扫它）。
#ifdef PYLUA_APICHECK
  uint32_t reentry_seq0 = vm.reentry_seq;
#endif
  if (co->status == CO_RUNNING)
    pyl_error(vm, EXC_VALUE, "generator already executing");
  // P0：CO_NORMAL = 该协程正 resume 别的协程、自身挂在其恢复链上（vm.co 被切走时置 CO_NORMAL）。
  if (co->status == CO_NORMAL)
    pyl_error(vm, EXC_VALUE, "generator already executing");
  if (co->status == CO_DEAD) {
    *errored = true;
    return pyl_make_exc(vm, EXC_STOPITER, "");
  }
  // P0：在切换协程/挂恢复帧之前先过深度守卫；失败抛出时本函数尚未改任何全局状态。
  CallDepthGuard call_depth_guard(vm, "pyl_resume");
  ReentryGuard reentry_guard(vm, "pyl_resume");
  co->may_young = 1;  // 即将运行：挂起期跳扫标记作废
  // 【2026-11-22 结构化退役】gc_resume_touch 删除
  ResumeFrame rf;
  rf.prev = vm.resume_top;
  rf.native_depth = vm.native_depth;
  rf.co = co;
  rf.caller = vm.co;
  rf.roots_n0 = rf.caller->roots_n;  // 恢复者的 RootScope 水位：YIELD/死亡出口恢复
  uint32_t volatile co_roots_n0 = co->roots_n;  // 被恢复协程的入口水位：yield 时收口
  vm.resume_top = &rf;
  co->prev = vm.co;
  vm.co->status = CO_NORMAL;
  co->status = CO_RUNNING;
  vm.co = co;
  co->resume_arg = arg;
#ifdef PYLUA_APICHECK
  if (vm.reentry_seq != reentry_seq0) {  // 传不钉契约：send 值成根之前不得有任何重入
    fprintf(stderr, "[apicheck] pyl_resume: resume_arg 成根之前发生重入（违反传不钉契约）\n");
    abort();
  }
#endif
  gc_barrier(vm, (GCObject*)co, arg);
  gc_assert_allowed(vm, "pyl_resume");  // resume_arg 已成根后才能进入可 GC 调用

  uint32_t addr_root_n0 = vm.addr_root_n;  // yield 落点：生成器内被抛弃帧的 Root<Value> 摘链
  uint16_t exec_d0 = vm.gc.exec_depth;
  uint32_t const mon_cb0 = vm.mon ? vm.mon->in_cb_mask : 0;
  // yield 走 pylV_execute 返回值状态（不再需要异常展开）；真正的 Python 异常走 PylThrown。
  try {

  // throw/close 注入：恢复点即异常点（execute 入口的 err_pending 检查接管）
  if (co->pending_exc != VAL_NONE) {
    vm.err = co->pending_exc;
    vm.err_pending = 1;
    vm.mon_throw = 1;  // 调试：本次落点按 PY_THROW（生成器 throw/close 注入）分发
    co->pending_exc = VAL_NONE;
  }

  Value r = VAL_NONE;
  uint8_t yielded = 0;
  if (co->gen_func != VAL_NONE) {  // 惰性首帧
    if (vm.err_pending) {
      // 未启动生成器收到 throw
      co->gen_func = VAL_NONE;
      co->gen_args = nullptr;
      stack_shrink_top(co, 0);
      // 未启动生成器（CO_NEW）收到 throw：异常从未在帧内执行中逃出，不适用 PEP 479 转换（L1）
      return co_die_exit(vm, co, &rf, vm.err, true, errored, false);
    }
    {
      List* la = co->gen_args;
      uint32_t n = la ? la->size : 0;
      stack_grow(vm, co, n + 2 + 64);
      co->stack[0] = co->gen_func;
      for (uint32_t i = 0; i < n; i++) co->stack[1 + i] = la->items[i];
      Root<Dict> kwr(vm, VAL_NONE);
      if (co->stack_top == 2 + n && v_is_ptr(co->stack[1 + n]) &&
          v_ptr(co->stack[1 + n])->tt == T_DICT) {
        kwr.set(co->stack[1 + n]);
        co->yield_value = co->stack[1 + n];
        gc_barrier(vm, (GCObject*)co, co->yield_value);
        co->stack[1 + n] = VAL_NONE;
      }
      Handle<Dict> kw = kwr.handle();
      stack_shrink_top(co, 1 + n);
      Function* fn = (Function*)v_ptr(co->gen_func);
      co->gen_func = VAL_NONE;
      co->gen_args = nullptr;
      push_pyframe(vm, 0, fn, n, kw);
      co->yield_value = VAL_NONE;
    }
    {
      ExecDepthGuard exec_guard(vm);
      ExecOutcome ex = pylV_execute(vm, co->ci->proto->code, &co->base_ci);
      r = ex.val;
      yielded = ex.yielded;
    }
  } else {
    // 调试：生成器恢复（帧已存在且已启动）→ PY_RESUME（加本地落点守卫，防异常跳过 rf 弹栈）
    if (__builtin_expect(vm.mon_any != 0, 0) && co->ci && co->ci->proto && ci_started(co->ci)) {
      if (!mon_py_resume_guarded(vm, co->ci))
        return co_die_exit(vm, co, &rf, vm.err, true, errored);
    }
    {
      ExecDepthGuard exec_guard(vm);
      ExecOutcome ex = pylV_execute(vm, co->pc, &co->base_ci);
      r = ex.val;
      yielded = ex.yielded;
    }
  }
  if (yielded) {
    // 协程 yield：恢复正常者水位并交回 yield_value。
    pyl_addr_root_land(vm, addr_root_n0);
    if (vm.mon) vm.mon->in_cb_mask = mon_cb0;
    co->roots_n = co_roots_n0;
    rf.caller->roots_n = rf.roots_n0;
    vm.resume_top = rf.prev;
    *errored = co->err_flag != 0;
    return co->yield_value;
  }
  if (vm.err_pending)  // 未捕获错误经生成器边界向恢复者传播
    return co_die_exit(vm, co, &rf, vm.err, true, errored);
  // 正常 return：生成器耗尽（返回值已由收养方持有，死生成器不再钉住可达图）
  return co_die_exit(vm, co, &rf, r, false, errored);
  } catch (const PylThrown&) {
    goto resume_err_recover;
  } catch (...) {
    if (!vm.err_pending) {
      vm.err = v_is_ptr(vm.mem_err) ? vm.mem_err : VAL_NONE;
      vm.err_pending = 1;
    }
    goto resume_err_recover;
  }
resume_err_recover:
  // 异常在生成器内部/首帧求值中抛出：先恢复 resume_top/co 再用无异常 mon_frame_pop_dead。
  vm.gc.exec_depth = exec_d0;
  pyl_addr_root_land(vm, addr_root_n0);
  if (vm.mon) vm.mon->in_cb_mask = mon_cb0;
  vm.resume_top = rf.prev;
  vm.co = rf.caller;
  while (co->ci != &co->base_ci) {
    CallInfo* bad = co->ci;
    if (vm.mon_frames) mon_frame_pop_dead(vm, bad);
    close_upvals_from(vm, bad->base);
    co->ci = bad->prev;
    if (co->active_frames) co->active_frames--;
    co->ci->next = nullptr;
    stack_shrink_top(co, (uint32_t)(bad->func - co->stack));
    ci_free(vm, bad);
  }
  co->active_frames = 0;
  co->roots_n = co_roots_n0;
  rf.caller->roots_n = rf.roots_n0;
  *errored = true;
  return co_die_exit(vm, co, &rf, vm.err, true, errored);
}

// ---- 顶层运行 ----
// raise-from：链式回溯——旧段（cause/context）先打、终段最后（CPython同序）
static void print_exc_chain(VM& vm, Value exc, const char* final_frames, int depth) {
  Root<Value> pe(RootLocalTag{}, vm, exc);  // 跨递归打印 cause/context 与 pyl_strvalue(__str__) 保活并更新 exc
  auto current_instance = [&]() -> Instance* {
    Value ev = pe.get();
    return v_is_ptr(ev) && v_ptr(ev)->tt == T_INSTANCE ? (Instance*)v_ptr(ev) : nullptr;
  };
  // 预置 OOM 单例：直接打固定文案
  if (v_is_ptr(vm.mem_err) && exc == vm.mem_err) {
    fprintf(vm.errout, "Traceback (most recent call last):\n");
    if (final_frames) fputs(final_frames, vm.errout);
    fprintf(vm.errout, "MemoryError: out of memory (%llu bytes)\n",
            (unsigned long long)vm.oom_size);
    return;
  }
  Value next = VAL_NONE;
  Root<Value> pnext(RootLocalTag{}, vm, next);
  const char* sep = nullptr;
  Instance* in = current_instance();
  if (in && in->attrs) {
    Value cause = VAL_NONE, ctx = VAL_NONE, sup = VAL_FALSE;
    Root<Value> pcause(RootLocalTag{}, vm, cause), pctx(RootLocalTag{}, vm, ctx), psup(RootLocalTag{}, vm, sup);
    // 异常 attrs 可能是 generic 字典：内部读按 str 键直接探测，不跑用户 __eq__/__hash__；
    // 仍每步从根槽重取 in/attrs（前面的元数据读取/字符串驻留可分配搬迁）。
    dict_get_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "__cause__"), &cause);
    in = current_instance();
    if (in && in->attrs) dict_get_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "__context__"), &ctx);
    in = current_instance();
    if (in && in->attrs)
      dict_get_str_internal(vm, ::pyl::root_arg(vm, in->attrs), pyl_str_c(vm, "__suppress_context__"), &sup);
    const Value ecur = pe.get();
    if (cause != VAL_NONE && cause != ecur) {
      next = pcause.get();
      sep = "The above exception was the direct cause of the following exception:";
    } else if (sup != VAL_TRUE && ctx != VAL_NONE && ctx != ecur) {
      next = pctx.get();
      sep = "During handling of the above exception, another exception occurred:";
    }
  }
  if (next != VAL_NONE && depth < 16) {
    print_exc_chain(vm, pnext.get(), nullptr, depth + 1);
    fprintf(vm.errout, "\n%s\n\n", sep);
  }
  fprintf(vm.errout, "Traceback (most recent call last):\n");
  const Value ev2 = pe.get();  // H-54：递归打印/用户回调后 exc 可能已搬迁，须从根槽重取
  if (final_frames) {
    fputs(final_frames, vm.errout);
  } else if (v_is_ptr(ev2) && v_ptr(ev2)->tt == T_INSTANCE) {
    pyl_materialize_lazy_traceback(vm, pe.get());
    const Value evm = pe.get();
    Instance* in2 = (v_is_ptr(evm) && v_ptr(evm)->tt == T_INSTANCE) ? (Instance*)v_ptr(evm) : nullptr;
    Value tbv;
    if (in2 && in2->attrs && dict_get_str_internal(vm, ::pyl::root_arg(vm, in2->attrs), pyl_rstr(vm, RID_TRACEBACK), &tbv) &&
        v_is_ptr(tbv) && v_ptr(tbv)->tt == T_STR) {
      Str* s = (Str*)v_ptr(tbv);
      fwrite(s->data, 1, s->len, vm.errout);
    }
  }
  const Value ev3 = pe.get();
  Str* msg = pyl_strvalue(vm, ev3);
  fprintf(vm.errout, "%s: %s\n", pyl_type_name(vm, pe.get()), msg ? msg->data : "");
}

struct PrintExcArgs { Value exc; const char* frames; };
static void print_exc_guarded(VM& vm, void* ud) {
  PrintExcArgs* a = (PrintExcArgs*)ud;
  print_exc_chain(vm, a->exc, a->frames, 0);
}
static void print_exc_safe(VM& vm, Value exc, const char* frames) {
  Root<Value> pe(vm, exc);  // 只作 pcall 窗存活根；回退文本从槽重取
  PrintExcArgs pa{exc, frames};
  Value inner_err = VAL_NONE;
  if (pyl_pcall_native(vm, print_exc_guarded, &pa, &inner_err) != 0)
    fprintf(vm.errout, "%s: <exception str() failed>\n", pyl_type_name(vm, pe.get()));
}

struct ExitCodeArgs { Value code; };
static void print_exit_code_guarded(VM& vm, void* ud) {
  ExitCodeArgs* a = (ExitCodeArgs*)ud;
  Str* s = pyl_strvalue(vm, a->code);
  if (s) {
    fwrite(s->data, 1, s->len, vm.errout);
    fputc('\n', vm.errout);
  }
}

// SystemExit.code → 进程退出码（CPython handle_system_exit 语义）：
// 无参/None → 0；int → int；其它类型打印 str 后按 1 退出。
static int system_exit_status(VM& vm, Value exc) {
  Value args_v = VAL_UNDEF;
  if (v_is_ptr(exc) && v_ptr(exc)->tt == T_INSTANCE) {
    // 实例自有属性读取：兼容 shape 快速模式（attrs 为 null 时 args 在槽里）
    pyl_inst_attr_get(vm, exc, pyl_str_c(vm, "args"), &args_v);
  }
  if (args_v == VAL_UNDEF || !v_is_ptr(args_v) || v_ptr(args_v)->tt != T_TUPLE)
    return 0;
  Tuple* t = (Tuple*)v_ptr(args_v);
  if (t->len != 1) return 0;
  Value code = t->items[0];
  if (v_is_none(code)) return 0;
  int64_t ic = 0;
  if (v_as_int64(vm, code, &ic)) return (int)ic;
  Root<Value> pc(vm, code);
  ExitCodeArgs a{code};
  Value inner = VAL_NONE;
  if (pyl_pcall_native(vm, print_exit_code_guarded, &a, &inner) != 0)
    fprintf(vm.errout, "<exception str() failed>\n");
  return 1;
}

int pyl_run_function(VM& vm, Value f) {
  Value out;
  vm.tb.len = 0;   // 空缓冲=新一段输出（StrBuf::need 据此复位不抛错扩容的截断标记）
  tb_pending_clear(vm);
  vm.exit_requested = 0;
  vm.exit_code = 0;
  if (pyl_pcall(vm, f, nullptr, 0, &out) == 0) return 0;
  if (exc_is(vm, out, EXC_SYSTEMEXIT)) {
    int code = system_exit_status(vm, out);
    vm.exit_requested = 1;
    vm.exit_code = code;
    return code;
  }
  // 未捕获异常：展开期只记惰性帧；顶层打印时才格式化到 vm.tb（含首帧源码回显）。
  if (vm.tb_frames_n > 0) {
    tb_format_frames(vm, vm.tb_frames, vm.tb_frames_n, vm.tb);
    tb_pending_clear(vm);
  }
  // StrBuf 不自带终止符，%s 打印前必须补。
  std::string frames_owned;
  const char* frames = "";
  if (vm.tb.p) {
    uint32_t n = vm.tb.len;
    vm.tb.putc1(vm, '\0');
    if (vm.tb.len == n && n) vm.tb.p[n - 1] = '\0';
    if (vm.tb.len) {
      // 递归打印 cause/context 会执行用户 __str__()，内部异常可能 realloc/重置 vm.tb；
      // 拷贝到独立缓冲，避免 fputs(frames) 读已释放/覆盖的 vm.tb.p（堆 UAF）。
      frames_owned.assign(vm.tb.p, vm.tb.len);
      frames = frames_owned.c_str();
    }
  }
  print_exc_safe(vm, out, frames);
  return 1;
}

// 宿主 / CLI 层：按顶层未捕获异常的格式打印一个已捕获的异常（无栈帧段）。
void pyl_print_exc(VM& vm, Value exc) {
  print_exc_safe(vm, exc, "");
}

// 编译并构造模块顶层闭包（env 为模块全局字典）
Value pyl_make_module_fn(VM& vm, Proto* p, Handle<Dict> henv) {
  Function* fn = (Function*)gc_alloc(vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue*));
  fn->p = p;
  gc_barrier(vm, (GCObject*)fn, v_ptrv(p));  // 同 OP_CLOSURE：fn 出生即 OLD / 清扫窗
  fn->nupvals = 1;
  fn->defaults = nullptr;
  fn->kw_defaults = nullptr;
  fn->attrs = nullptr;  // 函数属性字典：惰性建
  fn->slots = nullptr;  // 槽位属性覆写：惰性建
  fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
  fn->upvals[0] = nullptr;  // 先清槽：gc_alloc 不清零
  Upvalue* u = (Upvalue*)gc_alloc(vm, T_UPVAL, sizeof(Upvalue));
  u->closed = henv ? henv.value() : v_ptrv((Dict*)nullptr);
  gc_barrier(vm, (GCObject*)u, u->closed);  // 清扫期 Upvalue 为 OLD、env 可为幼年（PERF 精确记忆集后的必需屏障）
  u->slot = &u->closed;
  u->next_open = nullptr;
  fn->upvals[0] = u;
  // fn 出生可能即 OLD（GCS_SWEEP/禁搬窗）：UPVAL 非搬运类型但可为幼年，老函数持幼年 Upvalue 须登记
  gc_barrier(vm, (GCObject*)fn, v_ptrv(u));
  return v_ptrv(fn);
}

static void register_main_module(VM& vm, Handle<Dict> henv) {
  RootScope scope(vm);
  auto es = scope.slot(henv.value());
  auto ENV = [&]() -> Dict* { return (Dict*)v_ptr(scope.get(es)); };
  Str* kmain = pyl_str_c(vm, "__main__");
  Value nm = VAL_UNDEF;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, ENV()), pyl_str_c(vm, "__name__"), &nm) || nm != v_ptrv(kmain))
    return;  // 不是主脚本环境（宿主自带的 env 另有模块名）
  Value cur = VAL_UNDEF;
  if (dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), kmain, &cur) && v_is_ptr(cur) && v_ptr(cur)->tt == T_MODULE &&
      ((Module*)v_ptr(cur))->globals == ENV())
    return;
  // 构造到登记之间只有分配——不是 GC 点；字段先清（gc_alloc 不清零，半建对象被回收扫到时不读垃圾）
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  Dict* e = ENV();
  m->name = nullptr;
  m->globals = nullptr;
  m->name = kmain;
  m->globals = e;
  gc_barrier(vm, (GCObject*)m, v_ptrv(m->name));  // 清扫期 Module 出生即 OLD、name 可为幼年 Str
  gc_barrier(vm, (GCObject*)m, v_ptrv(ENV()));  // 清扫期 Module 出生即 OLD、env 可为幼年
  dict_set_str(vm, ::pyl::root_arg(vm, vm.modules), kmain, v_ptrv(m));  // 登记（m 转 modules 生根）
}

// 脚本文件入口的 __file__ 注入：file 非空 → 绝对路径写入 env（每次调用按 file 覆写；file 为空不设）
static void set_main_file(VM& vm, Handle<Dict> henv, const char* file) {
  if (!file || !*file) return;
  RootScope scope(vm);
  auto es = scope.slot(henv.value());
  Str* f = pyl_str_abs_path(vm, file);  // 可分配/重入：env 从根槽重取，结果串先成根再写
  if (!f) return;
  auto fs = scope.slot(v_ptrv(f));
  dict_set_str(vm, ::pyl::root_arg(vm, (Dict*)v_ptr(scope.get(es))), pyl_str_c(vm, "__file__"), scope.get(fs));
}

// 执行已编译 Proto（.plc 加载路径；env 为空时新建模块环境）
int pyl_run_proto(VM& vm, Proto* p, Handle<Dict> henv, const char* file) {
  RootScope scope(vm);
  scope.pin(v_ptrv(p));
  auto es = scope.slot(henv.value());
  if (!henv) {
    Dict* ne = pyl_new_dict(vm);
    scope.set(es, v_ptrv(ne));
    dict_set_str(vm, ::pyl::root_arg(vm, ne), pyl_str_c(vm, "__name__"), v_ptrv(pyl_str_c(vm, "__main__")));
  }
  // v8：env 可搬迁；每次可能触发 GC 的调用前后从根槽重取。
  Dict* env = (Dict*)v_ptr(scope.get(es));
  set_main_file(vm, ::pyl::root_arg(vm, env), file);
  env = (Dict*)v_ptr(scope.get(es));
  register_main_module(vm, ::pyl::root_arg(vm, env));
  env = (Dict*)v_ptr(scope.get(es));
  Value f = pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env));
  return pyl_run_function(vm, f);
}
int pyl_run_proto(VM& vm, Proto* p, Handle<Dict> henv) { return pyl_run_proto(vm, p, henv, nullptr); }

// 受保护的顶层运行（traceback + 退出码）；env 版供 REPL 持久化全局
int pyl_run_source_env(VM& vm, const char* src, uint32_t len, const char* chunkname, Handle<Dict> henv,
                       const char* file) {
  RootScope scope(vm);  // 先钉 env：编译期也能 GC，env 可被搬走
  auto es = scope.slot(henv.value());
  Proto* p = pyl_compile(vm, src, len, chunkname, "__main__");
  if (!p) return 2;
  scope.pin(v_ptrv(p));
  Dict* env = (Dict*)v_ptr(scope.get(es));
  Value have;
  if (!dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "__name__"), &have))
    dict_set_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "__name__"), v_ptrv(pyl_str_c(vm, "__main__")));
  env = (Dict*)v_ptr(scope.get(es));
  set_main_file(vm, ::pyl::root_arg(vm, env), file);
  env = (Dict*)v_ptr(scope.get(es));
  register_main_module(vm, ::pyl::root_arg(vm, env));
  env = (Dict*)v_ptr(scope.get(es));
  Value f = pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env));
  return pyl_run_function(vm, f);
}
int pyl_run_source_env(VM& vm, const char* src, uint32_t len, const char* chunkname, Handle<Dict> henv) {
  return pyl_run_source_env(vm, src, len, chunkname, henv, nullptr);
}

// 受保护的顶层运行（traceback + 退出码）；返回 0 成功
int pyl_run_source(VM& vm, const char* src, uint32_t len, const char* chunkname, const char* file) {
  Proto* p = pyl_compile(vm, src, len, chunkname, "__main__");
  if (!p) return 2;
  RootScope scope(vm);
  scope.pin(v_ptrv(p));
  Dict* env = pyl_new_dict(vm);
  auto es = scope.slot(v_ptrv(env));
  env = (Dict*)v_ptr(scope.get(es));
  dict_set_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "__name__"), v_ptrv(pyl_str_c(vm, "__main__")));
  env = (Dict*)v_ptr(scope.get(es));
  set_main_file(vm, ::pyl::root_arg(vm, env), file);
  env = (Dict*)v_ptr(scope.get(es));
  register_main_module(vm, ::pyl::root_arg(vm, env));
  env = (Dict*)v_ptr(scope.get(es));
  Value f = pyl_make_module_fn(vm, p, ::pyl::root_arg<Dict>(vm, env));
  return pyl_run_function(vm, f);
}
int pyl_run_source(VM& vm, const char* src, uint32_t len, const char* chunkname) {
  return pyl_run_source(vm, src, len, chunkname, nullptr);
}

}  // namespace pyl

// vm.cpp — 寄存器 VM：调度循环（computed goto / switch 双路径）、调用协议、
// 算术分发、协程 resume/yield、零开销异常表回溯、traceback。
// 铁律：调度循环内不得创建非平凡析构局部对象（longjmp 穿越）。

#include "../pyl.h"
#include <errno.h>  // pyl_os_error：errno→子类映射 + strerror 文案（2026-11-28 OSError 接线轮）
#include <string.h>  // strerror
#ifdef _WIN32
#include <io.h>           // _write（traceback / 调试输出）
#else
#include <unistd.h>
#define _write write      // POSIX：原先无条件包含 <io.h>，g++ 下编不过（2026-11-26 实测）
#endif

namespace pyl {

// ============================================================
// 指令名（反汇编用）
// ============================================================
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
};
const char* op_name(Op op) { return op < OP_COUNT ? opnames[op] : "?"; }

// ============================================================
// 错误通道
// ============================================================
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

// ---------------- 内联缓存（技术方案 §5.3）----------------
// 侧表懒分配（Proto.ics，长 ncode）；val 是 GC 引用：写入走 barrier，遍历在 gc.cpp T_PROTO
// 冷路径：首次为该 Proto 分配侧表。分配失败返回 null（不抛——2026-11-24 预置 OOM 单例
// 轮：IC 是纯优化，此前走 pyl_realloc_checked 抛 MemoryError，而 except 子句入口的
// __exc_match__ 调用点首次执行即需分配侧表，硬 OOM 下异常处理器根本进不去）
static ICSlot* ics_alloc(VM& vm, Proto* p) {
  ICSlot* t = (ICSlot*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (size_t)p->ncode * sizeof(ICSlot));
  if (t) {
    memset(t, 0, (size_t)p->ncode * sizeof(ICSlot));
    p->ics = t;
  }
  return t;
}
// 热路径保持精简（每条带 IC 的指令都取槽），冷路径拆出不内联。
// 分配失败 → 退化为一格哑槽（恒未命中：每次取用整体清零，慢路径回填写入哑槽无害），
// p->ics 保持 null、下次调用再试——内存恢复后 IC 自动恢复。
// 🔴 哑槽必须按"一格"返回、不得再按 pcidx 索引：首版返回 &scratch[pcidx] 越过哑槽
// 写到 VM 结构体之后的堆内存（POISON 下字典条目被 ICSlot 字段覆盖——动态核验首战抓出）
static __attribute__((always_inline)) inline ICSlot* ics_at(VM& vm, Proto* p, uint32_t pcidx) {
  ICSlot* t = p->ics ? p->ics : ics_alloc(vm, p);
  if (!t) {
    vm.ic_scratch = ICSlot{};
    return &vm.ic_scratch;
  }
  return &t[pcidx];
}

// ---------------- 活动 StrBuf 登记链（P1-2，2026-11-22 审计）----------------
// 局部 StrBuf 处于可被 longjmp 穿越的域（调度循环铁律禁析构）——半成品缓冲曾随
// 异常静默泄漏（CONCAT 迭代中 pyl_strvalue 经 __str__ 可抛，用户可重复触发）。
// 登记=头插 O(1)、正常路径 finish 后摘除 O(n)（链长即并发活动缓冲数，常态 0-2）；
// longjmp 恢复点（pylV_execute/pyl_pcall 的 setjmp 出口）按 owner 匹配清理——
// 跨 execute 层不误伤（内层吞错时外层半成品仍在用）。同帧局部在 raise→longjmp
// 路径中内存不被触碰（嵌套调用用栈位于本帧之下），恢复点读取安全
void pyl_sb_register(VM& vm, StrBuf* sb) {
  sb->owner = vm.recover;
  sb->next_active = vm.active_sbs;
  vm.active_sbs = sb;
}
void pyl_sb_unregister(VM& vm, StrBuf* sb) {
  for (StrBuf** l = &vm.active_sbs; *l; l = &(*l)->next_active)
    if (*l == sb) { *l = sb->next_active; break; }
  sb->next_active = nullptr;
  sb->owner = nullptr;
}
void pyl_sb_cleanup(VM& vm, jmp_buf* owner) {
  StrBuf** l = &vm.active_sbs;
  while (*l) {
    StrBuf* s = *l;
    if (s->owner == owner) {
      *l = s->next_active;
      s->free_buf(vm);
      s->next_active = nullptr;
      s->owner = nullptr;
    } else {
      l = &s->next_active;
    }
  }
}

// ---------------- raise-from（v0.13）：异常因果链 ----------------
// 隐式 __context__ 判据 = pc ∈ [tb->handler, tb->hend)：子句体仅经 unwind 落入
//（静态不可达跳过）→ 区间内 ⟺ 该 try 的 except 正在处理异常（异常值常驻
// R[tb->depth]）。顶帧 pc = saved_pc-1（分发循环每指令刷新——与 unwind_find 的
// fault 同口径，恒新鲜）；native 溢出场景（pyl_error）顶帧 saved_pc 即发起调用
// 的指令，在区间内则正确归属。嵌套 try 取 depth 最大者（内层异常槽水位恒更高）。
// 旧 .plc hend=0 → 区间空恒不命中（安全退化，无隐式链）。
static Value find_active_exc(VM& vm) {
  for (CallInfo* ci = vm.co->ci; ci && ci != &vm.co->base_ci; ci = ci->prev) {
    Proto* p = ci->proto;
    if (!p || !p->tryb) continue;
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
// 异常属性挂接（attrs 惰性建；仅异常路径执行，窗口无安全点——同 pyl_make_exc 形态）
static void exc_link(VM& vm, Value exc, const char* key, Value val) {
  Instance* in = (Instance*)v_ptr(exc);
  if (!in->attrs) {
    in->attrs = pyl_new_dict(vm);
    gc_barrier(vm, (GCObject*)in, v_ptrv(in->attrs));  // 首建边屏障（同 pyl_setattr B2）：被重复 raise 的老实例
  }
  // 键是驻留串：走字符串键变体（不跑用户代码）。原"参数位窗口"的 pin 随 emergency
  // 回收移除而失去理由（2026-11-25）——分配点不是 GC 点
  dict_set_str(vm, in->attrs, pyl_str_c(vm, key), val);
}
static bool exc_linked(VM& vm, Value exc, const char* key) {
  Instance* in = (Instance*)v_ptr(exc);
  Value d;
  return in->attrs && dict_get_str(vm, in->attrs, pyl_str_c(vm, key), &d);
}

// ---- 装载期守护锚（2026-11-23 NTH 收口轮）----
// CLI 顶层一次性锚：recover==null 的致命上抛（bootstrap/编译窗 OOM）跳回 CLI 干净
// 致命错出口。线程约束：仅锚属主线程生效——worker VM 抛错由 pyl_pcall 包裹理论
// 不可达此分支，跨线程 longjmp=UB 故按线程号拒绝
static jmp_buf* pyl_g_fatal_anchor = nullptr;
static unsigned long pyl_g_fatal_tid = 0;
#if defined(_WIN32)
extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentThreadId(void);
#define PYL_CUR_TID() GetCurrentThreadId()
#else
#include <pthread.h>
#define PYL_CUR_TID() ((unsigned long)pthread_self())
#endif
void pyl_set_fatal_anchor(jmp_buf* b) {
  pyl_g_fatal_anchor = b;
  pyl_g_fatal_tid = b ? PYL_CUR_TID() : 0;
}

// 投递尾段（pyl_throw / pyl_throw_oom 共用）：有恢复点则 longjmp；否则装载期守护锚
//（CLI 属主线程）转干净致命错，未设锚/跨线程维持原 fail-fast（库形态零影响）
[[noreturn]] static void throw_deliver(VM& vm) {
  if (vm.recover) longjmp(*vm.recover, 1);
  // 装载期守护锚：bootstrap/编译窗无 execute 帧的致命上抛（OOM 为主）——设锚且
  // 属主线程则转 CLI 干净致命错；未设锚/跨线程维持原 fail-fast（库形态零影响）
  if (pyl_g_fatal_anchor && pyl_g_fatal_tid == PYL_CUR_TID())
    longjmp(*pyl_g_fatal_anchor, 1);
  fprintf(vm.errout, "pylua internal: throw outside execution\n");
  fflush(vm.errout);
  abort();
}

[[noreturn]] void pyl_throw(VM& vm, Value exc) {
  vm.err = exc;
  vm.err_pending = 1;
  // 隐式 __context__：实例异常 + 无既有链 + 正处某 except handler 活跃期 →
  // 挂正在处理的旧异常（≠自身：裸 raise 重抛/自环防；既有链不覆写——穿透重抛
  // 通道保原链，同对象异地重抛保持首链为已知偏差）
  // 预置 OOM 单例跳过（2026-11-24）：find_active_exc/exc_link 会分配（pyl_str_c/
  // dict_set），且单例跨次复用——挂旧异常即跨次残留
  if (!(v_is_ptr(vm.mem_err) && exc == vm.mem_err) &&
      v_is_ptr(exc) && v_ptr(exc)->tt == T_INSTANCE &&
      !exc_linked(vm, exc, "__context__")) {
    Value ctx = find_active_exc(vm);
    if (ctx != VAL_NONE && ctx != exc) exc_link(vm, exc, "__context__", ctx);
  }
#ifdef PYL_VM_TRACE
  {
    char tb[96];
    int tn = snprintf(tb, sizeof(tb), "[throw] recover=%p err_pending=%d\n", (void*)vm.recover, (int)vm.err_pending);
    if (tn > 0) _write(2, tb, sizeof(tb));
  }
#endif
  throw_deliver(vm);
}

// 预置 MemoryError 单例直抛（2026-11-24；CPython PyErr_NoMemory / Lua G(L)->memerr
// 同型）：零分配——硬 OOM 下不再因异常对象建不出来而 abort，脚本可 except。
// 展开路径同步零分配（否则再失败=再 longjmp 回同一落地→同帧重来死循环）：vm.tb
// 不抛错扩容（StrBuf.nofail）、单例跳过 __traceback__ 快照与本函数的 __context__。
// 启动窗口（prelude 未跑、单例未建）：回退构造路径，gc.oom 位防互递归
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
  // 构造序列（实例 → attrs → 消息串 → args 元组 → 入属性）之间只有分配——不是 GC 点，
  // 无需挂根（2026-11-25 起；原"构造窗挂根/建即钉"随 emergency 回收移除而退役）
  Instance* in = (Instance*)gc_alloc(vm, T_INSTANCE, sizeof(Instance));
  in->type = t;
  in->attrs_version = 0;  // 未初始化读修复（2026-11-23）：gc_alloc 不清零
  in->attrs = nullptr;  // 【审计 P2 2026-11-22】先置空再分配：gc_alloc 不清零——attrs 若是
                        // 垃圾指针，已链入 objects 的半建实例被任何一次回收扫到即遍历野
                        // 指针（precall T_TYPE 路径同型）
  in->payload = VAL_UNDEF;  // 无内建载荷（内建继承阶段填充）
  in->attrs = pyl_new_dict(vm);
  Value m = v_ptrv(pyl_str_new(vm, msg, (uint32_t)strlen(msg), false));
  Value at = v_ptrv(pyl_new_tuple(vm, &m, 1));
  dict_set_str(vm, in->attrs, pyl_str_c(vm, "args"), at);
  vm.gc.oom = 0;  // P1-1：异常构造成功——恢复正常 OOM 处理（失败分支见 gc_alloc）
  return v_ptrv(in);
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

// OSError 带 errno 抛出（2026-11-28 OSError errno 接线轮）。CPython Objects/exceptions.c
// 同型三件事：
// · errno → 细分子类（errnomap 同表：ENOENT→FileNotFoundError、EACCES/EPERM→PermissionError、
//   EEXIST→FileExistsError、EINTR/EISDIR/ENOTDIR/ECHILD/ESRCH/EPIPE/ECONN*/EAGAIN 族/
//   ETIMEDOUT；无映射落 OSError 基类）
// · 实例属性：errno=int、strerror=str；args=(errno, strerror)（CPython oserror_init：filename
//   从 args 剔除、单独落 filename 属性——prelude 的 OSError.__str__ 据此拼 "[Errno …] …: '…'"）
// · filename 非 NULL 时再带 filename 属性；不设则实例读类属性 None（prelude OSError.filename）
// 构造序列同 pyl_make_exc：各步只有分配、非 GC 点（emergency GC 已退役），无需挂根。
// 调用方必须在失败点就地取 errno（全局 errno / ec.default_error_condition().value()）——
// 本函数内部的 strerror/字符串构造不得回改调用方的 errno 读数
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
  in->payload = VAL_UNDEF;
  in->attrs = pyl_new_dict(vm);
  Value serr = v_ptrv(pyl_str_new(vm, stext, (uint32_t)strlen(stext), false));
  Value ev[2] = {pyl_int(vm, eno), serr};
  Value at = v_ptrv(pyl_new_tuple(vm, ev, 2));
  dict_set_str(vm, in->attrs, pyl_str_c(vm, "args"), at);
  dict_set_str(vm, in->attrs, pyl_str_c(vm, "errno"), pyl_int(vm, eno));
  dict_set_str(vm, in->attrs, pyl_str_c(vm, "strerror"), serr);
  if (filename) dict_set_str(vm, in->attrs, pyl_str_c(vm, "filename"), v_ptrv(filename));
  vm.gc.oom = 0;  // P1-1：异常构造成功——恢复正常 OOM 处理（同 pyl_make_exc）
  pyl_throw(vm, v_ptrv(in));
}

static void chk_def(VM& vm, Value v) {
  if (v == VAL_UNDEF) pyl_error(vm, EXC_NAME, "local variable referenced before assignment");
}

// ============================================================
// 算术（Python 语义：/ 恒 float、// 地板除、% 符号随除数）
// ============================================================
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
  // idx 7-11：位运算 dunder（2026-11-22 补齐——原先仅 __iXxx__ 原位变体存在，
  // 普通 a & b 不走协议直接 TypeError；r 变体与 CPython 对齐）
  // 名字经驻留缓存直取（批次5B-B1）：热路径每次算术的实例分派免 strtab 探测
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
  Value args[2] = {a, b};
  // NotImplemented 回落（2026-11-26，CPython 二元运算协议）：dunder 返回 NotImplemented = 本侧未
  // 实现——继续试对侧反射，而非把单例当结果。a/b 跨前一次调用后仍要作实参：二者在调用方栈上或
  // 保活表里（创建即入表，本函数无释放点），无需另钉
  if (v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE) {
    Value f = type_find_attr(vm, ((Instance*)v_ptr(a))->type, pyl_rstr(vm, lrids[idx]));
    if (f != VAL_UNDEF) {
      Value r = pyl_call(vm, f, args, 2);
      if (!v_is_notimpl(vm, r)) return r;
    }
  }
  if (v_is_ptr(b) && v_ptr(b)->tt == T_INSTANCE) {
    Value f = type_find_attr(vm, ((Instance*)v_ptr(b))->type, pyl_rstr(vm, rrids[idx]));
    if (f != VAL_UNDEF) { Value rargs[2] = {b, a}; Value r = pyl_call(vm, f, rargs, 2); if (!v_is_notimpl(vm, r)) return r; }
  }
  // 类对象操作符，两层（CPython：C | x 调的是 type(C) 上的 __or__——元类优先于一切）：
  // ① 元类 MRO 上的运算符：元类覆盖了 __or__/__mul__/… 时拦截类对象的运算（以 (cls, x) 调用；
  //    type_find_attr 返回未绑定的原函数，显式传 cls）。元类就是 type 时跳过——type 自己的
  //    默认运算符是原生实现，不在这里查（没有元类的类只多一次指针比较）
  // ② 类自身 attrs 上的运算符（2026-11-23 ctypes 轮）：`c_int * 5` 经类自身 MRO 查 __mul__——
  //    本 VM 对"元类运算符"的近似写法，ctypes 依赖它，保留为回落。反射侧同理 __rXxx__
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
// 内建容器原位族（CPython list/set/dict/bytearray 语义：原位修改、返回 self——
// id 不变、别名可见）；instance 走 __iXxx__ 优先（返回值即新绑定）；数值与不可变
// 类型（str/bytes/tuple）回落 pyl_arith 重绑（现状路径，零语义变化）。
static void inplace_list_iadd(VM& vm, List* l, Value b) {
  // 源是 list/tuple（精确类型，无用户代码）：一次预留 + memcpy（list_extend_bulk 带写屏障）
  //——2026-11-28 批次5A-A10②。其余可迭代对象走物化吸收：先逐个收进临时表再并入（防 l += l
  // 自吸收：直接迭代源会在 push 扩容中悬挂/越读新元素成环）
  if (v_is_ptr(b) && (v_ptr(b)->tt == T_LIST || v_ptr(b)->tt == T_TUPLE)) {
    list_extend_bulk(vm, l, b);
    return;
  }
  // 物化吸收（防 l += l 自吸收：直接迭代源会在 push 扩容中悬挂/越读新元素成环）
  Rooted<List*> tmp(vm, pyl_new_list(vm));
  Value it = pyl_getiter(vm, b);
  PinGuard pi(vm, it);
  Value v;
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点（2026-11-25）：水位在本轮取值之前
    if (!pyl_iternext(vm, it, &v)) break;
    list_push(vm, tmp, v);
  }
  for (uint32_t i = 0; i < tmp->size; i++) list_push(vm, l, tmp->items[i]);
}
static void inplace_list_imul(VM& vm, List* l, Value b) {
  int64_t n;
  if (!v_as_int64(vm, b, &n))
    pyl_error(vm, EXC_TYPE, "can't multiply sequence by non-int of type '%s'",
              pyl_type_name(vm, b));
  if (n <= 0) { l->size = 0; return; }  // 0/负：清空（原位）
  if (l->size == 0) return;             // 空表乘任意大数仍为空（避免 10**18 空转挂死）
  if ((double)l->size * (double)n > 1.0e8)
    pyl_error(vm, EXC_OVERFLOW, "sequence repeat too large");
  uint32_t orig = l->size;
  // 一次预留 + 自前缀倍增拷贝（2026-11-28 批次5A-A10②）：复制的是表内已有的引用——不产生
  // 新的 (持有者, 子对象) 边，分代记忆集与三色不变式的登记状态不变，免写屏障
  uint32_t total = orig * (uint32_t)n;
  list_reserve(vm, l, total);
  while (l->size < total) {
    uint32_t chunk = l->size < total - l->size ? l->size : total - l->size;
    memcpy(l->items + l->size, l->items, (size_t)chunk * sizeof(Value));
    l->size += chunk;
  }
}
static void inplace_bytearray_iadd(VM& vm, ByteArray* ba, Value b) {
  if (v_is_byteslike(b)) {              // bytes/bytearray：直拷
    uint32_t n = v_bl_len(b);
    if (ba->exports && n)  // 本轮：导出期禁变长（+= 空段放行——CPython ba += b'' 同）
      bytearray_check_resize(vm, ba);
    if ((uint64_t)ba->size + n > 0x7FFFFFFFu)  // uint32 相加回绕后 reserve 不扩容、memcpy 越界
      pyl_error(vm, EXC_MEMORY, "bytearray too large");
    bytearray_reserve(vm, ba, ba->size + n);
    // 源指针必须在 reserve 之后取（2026-11-25，审核报告"致命 8"）：b 就是 ba 自己时（ba += ba）
    // reserve 重分配并释放旧块，此前缓存的 p 指向已释放内存——≥64KB 的块释放后页面被撤销，读即崩。
    // 同 m_ba_extend。ba += ba 且被导出时走上方门禁抛 BufferError（CPython 同）
    if (n) memcpy(ba->data + ba->size, v_bl_data(b), n);
    ba->size += n;
    return;
  }
  pyl_error(vm, EXC_TYPE, "can't concat %s to bytearray", pyl_type_name(vm, b));
}
static void inplace_set_ior(VM& vm, Set* s, Value b) {
  IterGuard ig(vm, b);
  Value v;
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点：水位在本轮取值之前
    if (!ig.next(&v)) break;
    set_add(vm, s, v);
  }
}
// 交/差/对称差：物化参数为临时 set 再对本集删留（set_add/dict_del 内部无分配点
// 之外的操作——临时 set 与两份名单进作用域保根）
static void inplace_set_binop(VM& vm, Set* s, Value b, int mode) {  // 0=& 1=- 2=^
  RootScope scope(vm);  // o / snap / keep / add 统一由作用域回收（原四个句柄退役）
  Set* o = pyl_new_set(vm, false);
  scope.keep(v_ptrv(o));
  {
    IterGuard ig(vm, b);
    Value v;
    while (true) {
      KeepRelease kr(vm);  // 保活表释放点：水位在本轮取值之前
      if (!ig.next(&v)) break;
      set_add(vm, o, v);
    }
  }
  if (mode != 2) {
    // B5：快照遍历后删除——原"边删边迭代"下 dict_del 触发 rehash 压缩
    //（dead>elive&&dead>8）会重排 entries，游标继续推进即漏检元素（s&=/s-= 结果错）
    List* snap = pyl_new_list(vm);
    scope.keep(v_ptrv(snap));
    for (uint32_t i = 0; i < s->items->esize; i++) {
      KeepRelease kr(vm);  // 保活表释放点
      Value k = s->items->entries[i].k;
      if (k != VAL_UNDEF) list_push(vm, snap, k);
    }
    for (uint32_t i = 0; i < snap->size; i++) {
      KeepRelease kr(vm);  // 保活表释放点
      Value k = snap->items[i];
      bool in = set_has(vm, o, k);
      bool del = (mode == 0 && !in) || (mode == 1 && in);
      if (del) dict_del(vm, s->items, k);
    }
    return;
  }
  // ^（对称差）：基于原态两轮收集（s 独有 / o 独有）→ 清空 → 灌回（原"删后补入"
  // 会把已删项从 o 拉回——对称差语义错）
  {
    List* keep = pyl_new_list(vm);
    scope.keep(v_ptrv(keep));
    List* add = pyl_new_list(vm);
    scope.keep(v_ptrv(add));
    PinGuard pk(vm, VAL_NONE);
    for (uint32_t i = 0; i < s->items->esize; i++) {
      KeepRelease kr(vm);  // 保活表释放点
      if (!s->items->entries) break;
      Value k = s->items->entries[i].k;
      if (k == VAL_UNDEF) continue;
      pk.rebind(k);
      if (!set_has(vm, o, k)) list_push(vm, keep, k);
    }
    for (uint32_t i = 0; i < o->items->esize; i++) {
      KeepRelease kr(vm);  // 保活表释放点
      if (!o->items->entries) break;
      Value k = o->items->entries[i].k;
      if (k != VAL_UNDEF) {
        pk.rebind(k);
        Value dummy;
        if (!dict_get(vm, s->items, k, &dummy)) list_push(vm, add, k);
      }
    }
    // 清空原集（快照遍历 dict_del；B5 顺带移除两行无副作用占位死循环）
    List* snap = pyl_new_list(vm);
    scope.keep(v_ptrv(snap));
    for (uint32_t i = 0; i < s->items->esize; i++) {
      KeepRelease kr(vm);  // 保活表释放点
      Value k = s->items->entries[i].k;
      if (k != VAL_UNDEF) list_push(vm, snap, k);
    }
    for (uint32_t i = 0; i < snap->size; i++) {
      KeepRelease kr(vm);  // 保活表释放点
      dict_del(vm, s->items, snap->items[i]);
    }
    for (uint32_t i = 0; i < keep->size; i++) {
      KeepRelease kr(vm);  // 保活表释放点
      set_add(vm, s, keep->items[i]);
    }
    for (uint32_t i = 0; i < add->size; i++) {
      KeepRelease kr(vm);  // 保活表释放点
      set_add(vm, s, add->items[i]);
    }
  }
}
static void inplace_dict_ior(VM& vm, Dict* d, Value b) {
  // mappingproxy（类 __dict__ 视图）是映射：按底层字典（视图留在调用方的操作数槽上保活）
  if (v_is_ptr(b) && v_ptr(b)->tt == T_MAPPINGPROXY) b = v_ptrv(((MappingProxy*)v_ptr(b))->d);
  // dict 子类实例（带内建载荷，typing 轮阶段 4）同上，按载荷（实例留在调用方的操作数槽上保活）
  if (v_is_ptr(b) && v_ptr(b)->tt == T_INSTANCE) {
    Instance* ib = (Instance*)v_ptr(b);
    if (ib->payload != VAL_UNDEF && ib->type->payload_kind == PK_DICT) b = ib->payload;
  }
  if (v_is_ptr(b) && v_ptr(b)->tt == T_DICT) {   // mapping：逐键覆写
    IterGuard ig(vm, b);
    PinGuard pv(vm, VAL_NONE);
    Value k;
    while (true) {
      KeepRelease kr(vm);  // 保活表释放点：水位在本轮取值之前
      if (!ig.next(&k)) break;
      Value v;
      if (!dict_get(vm, (Dict*)v_ptr(b), k, &v)) continue;
      pv.rebind(v);
      dict_set(vm, d, k, v);
    }
    return;
  }
  IterGuard ig(vm, b);                           // (k, v) 对迭代
  Value pair;
  while (true) {
    KeepRelease kr(vm);  // 保活表释放点：水位在本轮取值之前
    if (!ig.next(&pair)) break;
    if (!(v_is_ptr(pair) && v_ptr(pair)->tt == T_TUPLE &&
          ((Tuple*)v_ptr(pair))->len == 2))
      pyl_error(vm, EXC_TYPE, "dict update sequence elements must be (key, value) pairs");
    Tuple* t = (Tuple*)v_ptr(pair);
    dict_set(vm, d, t->items[0], t->items[1]);
  }
}
static Rid iop_rid(Op op) {  // 原位 dunder 名（批次5B-B1：改返 Rid 走驻留缓存）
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
    GCObject* o = v_ptr(a);
    switch (op) {
      case OP_ADD:
        if (o->tt == T_LIST) { inplace_list_iadd(vm, (List*)o, b); return a; }
        if (o->tt == T_BYTEARRAY) { inplace_bytearray_iadd(vm, (ByteArray*)o, b); return a; }
        break;
      case OP_MUL:
        if (o->tt == T_LIST) { inplace_list_imul(vm, (List*)o, b); return a; }
        if (o->tt == T_BYTEARRAY) {
          // ba *= n：导出期且实际变长 → BufferError（CPython _canresize；n≤0 或空序列=清空也变长）。
          // 其余情况落下方 pyl_arith 建新对象重绑（与旧行为一致）
          ByteArray* ba = (ByteArray*)o;
          if (ba->exports) {
            int64_t n;
            if (v_as_int64(vm, b, &n)) {
              uint64_t len = ba->size;
              uint64_t total = (n <= 0 || len == 0) ? 0 : (uint64_t)n * len;
              if (total != ba->size) bytearray_check_resize(vm, ba);
            }
          }
        }
        break;
      // 集合原位运算只对可变集做（2026-11-25，审核报告"高危 2"）：frozenset 原先也进这些分支——
      // &=-、^= 经 dict_del 绕过不可变保护，把冻结集合原地改了（作字典键的 frozenset 被改后查不到）；
      // |= 在 set_add 处才抛 AttributeError，此时 ^= 已经把集合清空。冻结集落到下方的 pyl_arith：
      // 它按 frozen 建新集合，结果重新绑定——CPython 语义
      case OP_BOR:
        if (o->tt == T_SET) {
          if (((Set*)o)->frozen) break;
          inplace_set_ior(vm, (Set*)o, b); return a;
        }
        if (o->tt == T_DICT) { inplace_dict_ior(vm, (Dict*)o, b); return a; }
        break;
      case OP_BAND:
        if (o->tt == T_SET && !((Set*)o)->frozen) { inplace_set_binop(vm, (Set*)o, b, 0); return a; }
        break;
      case OP_SUB:
        if (o->tt == T_SET && !((Set*)o)->frozen) { inplace_set_binop(vm, (Set*)o, b, 1); return a; }
        break;
      case OP_BXOR:
        if (o->tt == T_SET && !((Set*)o)->frozen) { inplace_set_binop(vm, (Set*)o, b, 2); return a; }
        break;
      default: break;
    }
    if (o->tt == T_INSTANCE) {
      // 内建载荷（list / dict / set / tuple 子类，typing 轮阶段 4）：类 MRO 上没有脚本定义的 __iXxx__
      // 时，原位运算施于载荷——可变种仍是实例本身（CPython：list.__iadd__ / dict.__ior__ /
      // set.__ior__ 返回 self）；tuple 不可变，结果是新的裸元组（重绑）。对侧同种载荷实例一并
      // 换成载荷。实例经调用方的操作数槽保活，载荷只作为值传下去
      Instance* in = (Instance*)o;
      if (in->payload != VAL_UNDEF) {
        Rid r0 = iop_rid(op);
        Value f0 = r0 == RID_COUNT ? VAL_UNDEF : type_find_attr(vm, in->type, pyl_rstr(vm, r0));
        if (!(v_is_ptr(f0) && v_ptr(f0)->tt == T_FUNCTION)) {
          Value bp = b;
          if (v_is_ptr(b) && v_ptr(b)->tt == T_INSTANCE) {
            Instance* ib = (Instance*)v_ptr(b);
            if (ib->payload != VAL_UNDEF && ib->type->payload_kind == in->type->payload_kind) bp = ib->payload;
          }
          Value r = pyl_arith_inplace(vm, op, in->payload, bp);
          return r == in->payload ? a : r;
        }
      }
    }
    if (o->tt == T_INSTANCE) {          // __iXxx__ 优先（CPython 语义：返回值即新绑定）
      Rid ir = iop_rid(op);
      if (ir != RID_COUNT) {
        Value f = type_find_attr(vm, ((Instance*)o)->type, pyl_rstr(vm, ir));
        if (f != VAL_UNDEF && v_is_ptr(f)) {
          // 传不钉（2026-11-25）：a/b/f 只作为实参传出，调用后不再解引用——无需 pin
          Value args[2] = {a, b};
          Value r = pyl_call(vm, f, args, 2);
          if (!v_is_notimpl(vm, r)) return r;  // NotImplemented：回落普通二元运算（CPython 同）
        }
      }
    }
  }
  return pyl_arith(vm, op, a, b);       // 回落：数值/不可变（str/bytes/tuple）重绑
}

// 序列重复 seq * n / n * seq（2026-11-25 抽出，审核报告"高危 5"）：str / bytes 族 / u32str / list /
// tuple 两个操作数顺序共用一份实现（原先左右各写一遍，右分支漏了 tuple：3 * (1, 2) 报 TypeError）。
//   - 负 n 视作 0（CPython 同；此前 "ab" * -1、[1] * -1 报 TypeError）
//   - 空序列或 n == 0 直接得空序列（'' * 10**9 此前老老实实循环 n 次，1.7 秒；CPython 0 秒）
//   - 总量上限用除法判断：原 (uint64_t)len * n 相乘，回绕成小值后绕过检查（b'abcd' * 2^62 得 b''）
// 不是序列 → VAL_UNDEF，交给调用方走其它路径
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
      out->hash = 0;  // 惰性（批次5B-B3）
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
      pyl_sb_register(vm, &sb);  // P1-2：同 T_STR 拼接——OOM 窗登记
      for (int64_t i = 0; i < n; i++) sb.put(vm, s->data, s->len);
      Value r = v_ptrv(sb.finish(vm, false));
      pyl_sb_unregister(vm, &sb);
      return r;
    }
    case T_U32STR:  // 总量界检在 repeat 内
      return v_ptrv(pyl_u32str_repeat(vm, (U32Str*)o, n));
    case T_LIST: {
      // 按 total 一次预留 + 倍增拷贝（2026-11-28 批次5A-A10②；CPython list_repeat 同型）：
      // 原 list_push 双重循环逐元素扩容+屏障。新建表免写屏障（同 NEWLIST：NEW 龄白色、其间无 GC 点）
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
  // u32str % args（2026-11-24 u32str 轮）：与 str 同规则格式化，产物提升回 u32str。
  // 中间产物逐段挂根：fmt 跨格式化内部分配（str_percent_format 只钉实参源）；
  // 格式化结果 fresh 无根——跨转码点分配窗
  if (op == OP_MOD && v_is_u32str(a)) {
    PinGuard pu(vm, a);
    Rooted<Str*> fmt(vm, pyl_u32str_to_str(vm, (U32Str*)v_ptr(a)));
    Str* r = str_percent_format(vm, fmt, b);
    U32Str* out = pyl_u32str_from_str(vm, r);
    return v_ptrv(out);
  }
  // mappingproxy 参与并集（CPython：mappingproxy 有 __or__/__ror__）：按底层字典。先钉住两个操作数
  //（视图可能只是调用方手里没有根的临时值——解包后字典全靠它保活），再以解包值递归；另一侧不是
  // 字典时按解包后的类型名报错（CPython 报的也是 'dict' and 'list'）
  if (op == OP_BOR && ((v_is_ptr(a) && v_ptr(a)->tt == T_MAPPINGPROXY) ||
                       (v_is_ptr(b) && v_ptr(b)->tt == T_MAPPINGPROXY))) {
    PinGuard pa0(vm, a), pb0(vm, b);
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
    PinGuard pa(vm, a);
    PinGuard pb(vm, b);
    Set* sa = pyl_dictview_as_set(vm, va);
    pa.rebind(v_ptrv(sa));
    Set* sb = nullptr;
    if (v_is_ptr(b) && v_ptr(b)->tt == T_SET) {
      sb = (Set*)v_ptr(b);
    } else if (v_is_ptr(b) && v_ptr(b)->tt == T_DICTVIEW) {
      DictView* vb = (DictView*)v_ptr(b);
      if (vb->kind == 1)
        pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: 'dict_values'",
                  op == OP_BOR ? "|" : op == OP_BAND ? "&" : op == OP_SUB ? "-" : "^");
      sb = pyl_dictview_as_set(vm, vb);
      pb.rebind(v_ptrv(sb));
    }
    Value r;
    if (sb) {
      r = pyl_arith(vm, op, v_ptrv(sa), v_ptrv(sb));
    } else {
      pyl_error(vm, EXC_TYPE, "unsupported operand type(s) for %s: 'dict_keys' and '%s'",
                op == OP_BOR ? "|" : op == OP_BAND ? "&" : op == OP_SUB ? "-" : "^",
                pyl_type_name(vm, b));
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
        pyl_sb_register(vm, &sb);  // P1-2：put 仅 OOM 窗可抛——登记后 longjmp 出口兜底
        sb.put(vm, x->data, x->len);
        sb.put(vm, y->data, y->len);
        Value r = v_ptrv(sb.finish(vm, false));
        pyl_sb_unregister(vm, &sb);
        return r;
      }
      case T_U32STR:  // u + u → u32str（2026-11-24 u32str 轮；单次定长分配无构造窗）
        return v_ptrv(pyl_u32str_concat(vm, (U32Str*)v_ptr(a), (U32Str*)v_ptr(b)));
      case T_LIST: {
        List* x = (List*)v_ptr(a), * y = (List*)v_ptr(b);
        List* out = pyl_new_list(vm);
        for (uint32_t i = 0; i < x->size; i++) list_push(vm, out, x->items[i]);
        for (uint32_t i = 0; i < y->size; i++) list_push(vm, out, y->items[i]);
        return v_ptrv(out);
      }
      case T_TUPLE: {
        Tuple* x = (Tuple*)v_ptr(a), * y = (Tuple*)v_ptr(b);
        List* tmp = pyl_new_list(vm);  // nopin: 到 pyl_new_tuple 之间只有 push 扩容——无 GC 点
        for (uint32_t i = 0; i < x->len; i++) list_push(vm, tmp, x->items[i]);
        for (uint32_t i = 0; i < y->len; i++) list_push(vm, tmp, y->items[i]);
        return v_ptrv(pyl_new_tuple(vm, tmp->items, tmp->size));
      }
      default: break;
    }
  }
  // bytes 族拼接（v0.10）：跨型可拼，结果类型随左操作数（CPython 一致）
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
  // 文本拼接提升（2026-11-24 u32str 轮）：str + u32str / u32str + str → u32str
  //（任一侧为 u32str 即提升；仅不同 tag 的操作数走到这里——同 tag 快路径零成本）
  if (op == OP_ADD && ((v_is_u32str(a) && v_is_ptr(b) && v_ptr(b)->tt == T_STR) ||
                       (v_is_u32str(b) && v_is_ptr(a) && v_ptr(a)->tt == T_STR)))
    return v_ptrv(pyl_u32str_concat_mix(vm, a, b));
  // set 运算：| & - ^（结果 frozen 随左操作数，与 Python 类型规则一致）
  if (v_is_ptr(a) && v_is_ptr(b) && v_ptr(a)->tt == T_SET && v_ptr(b)->tt == T_SET &&
      (op == OP_BOR || op == OP_BAND || op == OP_SUB || op == OP_BXOR)) {
    Set* x = (Set*)v_ptr(a), * y = (Set*)v_ptr(b);
    // 构造窗（2026-11-23）：dict_set 实例键的 __hash__/__eq__ 重入可触发 GC，out 仅存 C 局部
    // 结果类型跟随左操作数（CPython 同：{1, 2} | frozenset({3}) 得 set，反过来才是 frozenset）
    Rooted<Set*> out(vm, pyl_new_set(vm, x->frozen != 0));
    Value vo;
    // 元素先按位拷出并钉住再交给 dict_set / dict_get（2026-11-25，审核报告"致命 28"）：两者都会跑
    // 键的 __hash__ / __eq__，用户代码期间源集合里的这个元素可能被删掉——只存在于 C 局部里的
    // 键随 GC 回收后被存进结果集合
    switch (op) {
      case OP_BOR:
        for (uint32_t i = 0; i < x->items->esize; i++) {  // nokeep: 每轮只调 dict_set，本轮不产出对象
          Value k = x->items->entries[i].k;
          if (k == VAL_UNDEF) continue;
          PinGuard pk(vm, k);
          dict_set(vm, out->items, k, VAL_NONE);
        }
        for (uint32_t i = 0; i < y->items->esize; i++) {  // nokeep: 同上
          Value k = y->items->entries[i].k;
          if (k == VAL_UNDEF) continue;
          PinGuard pk(vm, k);
          dict_set(vm, out->items, k, VAL_NONE);
        }
        break;
      case OP_BAND:
        for (uint32_t i = 0; i < x->items->esize; i++) {  // nokeep: 每轮只调 dict_get，本轮不产出对象
          Value k = x->items->entries[i].k;
          if (k == VAL_UNDEF) continue;
          PinGuard pk(vm, k);
          if (dict_get(vm, y->items, k, &vo)) dict_set(vm, out->items, k, VAL_NONE);
        }
        break;
      case OP_SUB:
        for (uint32_t i = 0; i < x->items->esize; i++) {  // nokeep: 每轮只调 dict_get，本轮不产出对象
          Value k = x->items->entries[i].k;
          if (k == VAL_UNDEF) continue;
          PinGuard pk(vm, k);
          if (!dict_get(vm, y->items, k, &vo)) dict_set(vm, out->items, k, VAL_NONE);
        }
        break;
      case OP_BXOR:
        for (uint32_t i = 0; i < x->items->esize; i++) {  // nokeep: 每轮只调 dict_set，本轮不产出对象
          Value k = x->items->entries[i].k;
          if (k == VAL_UNDEF) continue;
          PinGuard pk(vm, k);
          if (!dict_get(vm, y->items, k, &vo)) dict_set(vm, out->items, k, VAL_NONE);
        }
        for (uint32_t i = 0; i < y->items->esize; i++) {  // nokeep: 每轮只调 dict_set，本轮不产出对象
          Value k = y->items->entries[i].k;
          if (k == VAL_UNDEF) continue;
          PinGuard pk(vm, k);
          if (!dict_get(vm, x->items, k, &vo)) dict_set(vm, out->items, k, VAL_NONE);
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
    PinGuard pa(vm, a);
    PinGuard pb(vm, b);
    Rooted<Dict*> out(vm, pyl_new_dict(vm));
    for (uint32_t i = 0; i < x->esize; i++) {  // nokeep: 每轮只调 dict_set，本轮不产出对象
      if (x->entries[i].k == VAL_UNDEF) continue;
      Value k = x->entries[i].k, v = x->entries[i].v;  // 键、值钉住再进 dict_set（同上）
      PinGuard pk(vm, k);
      PinGuard pv(vm, v);
      dict_set(vm, out, k, v);
    }
    for (uint32_t i = 0; i < y->esize; i++) {  // nokeep: 同上
      if (y->entries[i].k == VAL_UNDEF) continue;
      Value k = y->entries[i].k, v = y->entries[i].v;
      PinGuard pk(vm, k);
      PinGuard pv(vm, v);
      dict_set(vm, out, k, v);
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
  // array 拼接/重复（2026-11-28 批次3b）：+ 仅同型码数组（异型报 CPython 文案）；* 按整数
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
    if (v_is_bigint(a) || v_is_bigint(b)) {  // v0.7：& | ^ 走 bigint 补码位运算；移位既有路径
      if (op == OP_BAND || op == OP_BOR || op == OP_BXOR)
        return big_bitwise_op(vm, op, bi_of_value(vm, a), bi_of_value(vm, b));
      if (op == OP_SHL || op == OP_SHR) {
        // 移位不交换：被移值恒取 a、计数恒取 b（2026-11-25，审核报告"高危 3"）。原先是"谁是
        // bigint 谁当被移值、另一个当计数"——把非交换运算当成交换运算：3 >> (1 << 62) 算成
        // (1 << 62) >> 3 得 576460752303423488（CPython 0），1 << (1 << 100) 算成 (1 << 100) << 1
        if (v_is_int_kind(vm, a) || v_is_bigint(a)) {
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
        // 被移值不是整数：交给下方通用路径（dunder / TypeError）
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
    // 非整数对：实例 __and__ 族 dunder（2026-11-22）——先试协议再报错
    // （原先此处直接 error，普通位运算 dunder 从未可达，仅 __iXxx__ 原位变体存在）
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

  // v0.15：decimal 参与（另一侧 Decimal/int 系——int 精确不舍入；float → TypeError
  // 由 dec_arith 抛，CPython 语义）。置 double 分支之前——杜绝 d+0.5 被静默 float 化
  if ((v_is_decimal(a) || v_is_decimal(b)) &&
      (op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_DIV ||
       op == OP_IDIV || op == OP_MOD || op == OP_POW))
    return dec_arith(vm, op, a, b);

  // 实例操作数不进数值强转——否则实例被 v_as_double 静默转 0（td * 0.5 得 0.0：
  // v0.10 定位），应落至尾部 dunder_arith；数值指针（Int64/BigInt）照常参与。
  // v0.15：T_DECIMAL 同排除（decimal 不经 v_as_double 强转——精度损失零容忍）
  // 2026-11-24 u32str 轮：T_U32STR 同排除——否则 u * 2.0 被 v_as_double 静默转 0.0 得 0.0
  //（应落尾部 dunder_arith → TypeError）
  if ((v_is_double(a) || v_is_double(b)) &&
      !((v_is_ptr(a) && (v_ptr(a)->tt == T_INSTANCE || v_ptr(a)->tt == T_DECIMAL ||
                         v_ptr(a)->tt == T_U32STR)) ||
        (v_is_ptr(b) && (v_ptr(b)->tt == T_INSTANCE || v_ptr(b)->tt == T_DECIMAL ||
                         v_ptr(b)->tt == T_U32STR)))) {
    // 非数值操作数（str / None / list / bytes …）不做数值运算（2026-11-25，审核报告"高危 4"）：
    // 此前 v_as_double 静默给 0.0——1.5 + "abc" 得 1.5、None * 2.0 得 0.0、"ab" * 3.0 得 0.0。
    // 落到尾部的 dunder / TypeError（CPython 同）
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
      case OP_POW: return v_dblv(pow(x, y));
      default: break;
    }
  }

  // v0.5：bigint 参与（另一侧为 float 时已在上方 double 分支处理）→ 大整数路径
  if ((v_is_bigint(a) || v_is_bigint(b)) &&
      (op == OP_ADD || op == OP_SUB || op == OP_MUL || op == OP_DIV ||
       op == OP_IDIV || op == OP_MOD || op == OP_POW))
    return big_arith(vm, op, bi_of_value(vm, a), bi_of_value(vm, b));

  int64_t ia, ib;
  if (v_as_int64(vm, a, &ia) && v_as_int64(vm, b, &ib)) {
    // i64 溢出 → 晋升 bigint（v0.5；原为 OverflowError）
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
            // 平方前界检：|b128|>2^62 则平方溢出 int128（回绕可伪装小值——
            // 2^128 回绕恰为 0 曾绕过事后检测）；界内 r×b128 ≤ 2^125 永不回绕
            if (b128 > ((__int128)1 << 62) || b128 < -((__int128)1 << 62))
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
  if (op == OP_NEG) {
    if (v_is_int(a)) return pyl_int(vm, -v_int(a));
    int64_t i;
    if (v_as_int64(vm, a, &i)) {
      if (i == INT64_MIN)  // -2^63 超 i64 界 → bigint（v0.5）
        return big_arith(vm, OP_MUL, bi_from_i64(vm, i), bi_from_i64(vm, -1));
      return pyl_int(vm, -i);
    }
    if (v_is_bigint(a))  // 符号翻转（canonical：可能降回 i64）
      return big_arith(vm, OP_MUL, bi_of_value(vm, a), bi_from_i64(vm, -1));
    if (v_is_double(a)) return v_dblv(-v_dbl(a));
    if (v_is_decimal(a)) return dec_unary(vm, OP_SUB, a);  // v0.15：符号翻转（不舍入）
    if (v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE) {  // __neg__ 派发（v0.10）
      Instance* in = (Instance*)v_ptr(a);
      Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__neg__"));
      if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION)
        return pyl_call(vm, f, &a, 1);  // NotImplemented 原样返回（CPython 3.12 一元运算不回落不报错）
    }
    pyl_error(vm, EXC_TYPE, "bad operand type for unary -: '%s'", pyl_type_name(vm, a));
  }
  if (op == OP_BNOT) {
    if (v_is_bigint(a)) return big_bnot(vm, (BigInt*)v_ptr(a));  // v0.7
    int64_t i;
    if (v_as_int64(vm, a, &i)) return pyl_int(vm, ~i);
    if (v_is_ptr(a) && v_ptr(a)->tt == T_INSTANCE) {  // __invert__ 派发（2026-11-22）
      Instance* in = (Instance*)v_ptr(a);
      Value self = a;
      Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__invert__"));
      if (f != VAL_UNDEF) return pyl_call(vm, f, &self, 1);  // 同 __neg__：NotImplemented 原样返回
    }
    pyl_error(vm, EXC_TYPE, "bad operand type for unary ~: '%s'", pyl_type_name(vm, a));
  }
  pyl_error(vm, EXC_TYPE, "bad operand type for unary operator");
}

// ============ B 轨 dst 重载（2026-11-23，pyl.h 注）：算毕经恒稳 ci 写回 ============
// 单点写回在函数完全返回之后——核心体内一切重入窗口（元方法/gc_pin/构造）天然
// 覆盖；VM 循环 OP 体据此退化为无指针一行式（REBASE 纪律点退役）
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

// ============================================================
// 栈与调用帧
// ============================================================
#define PYL_MAX_STACK (1024u * 1024u)

// 栈块搬迁公共平移段（grow/shrink 共用，Lua correctstack 同型 + 🔴1 修复）：
// 拷贝 used 段 → 新段 nil 填充 → CallInfo 链平移 → open upvalue 摘段·平移·降序重插。
// 🔴1（2026-11-22 审计定因）：平移改变本协程节点的地址但不改链上位置——realloc 新
// 块与其他协程栈块地址交错时全局降序被破坏（早退漏关/重复节点/漏平移→悬挂）。
// 先按旧区间摘段（全走不依赖链序成立——乱序时即为修复面），平移后逐节点降序重插
static void stack_translate(VM& vm, Coroutine* co, Value* ns, uint32_t nsz) {
  // Lua luaD_reallocstack 同型：整块保留 [0, min(旧,新))——旧块 top 之上可存在
  // "先写后抬"实参暂存（调用方 MOVE 写参 → precall raise 的窗口内，无 GC 点），
  // 按 top 截断会静默丢参（shrink 轮曾致 stress 全 suite "bases must be tuple"）。
  // shrink 侧 [top, nsz) 恒 VAL_NONE（死区清写不变式）——整拷无碍
  uint32_t keep = nsz < co->stacksize ? nsz : co->stacksize;
  if (keep) memcpy(ns, co->stack, keep * sizeof(Value));
  for (uint32_t i = keep; i < nsz; i++) ns[i] = VAL_NONE;  // P0：新暴露段 nil 填充
  intptr_t delta = (intptr_t)(ns - co->stack);
  for (CallInfo* c = &co->base_ci; c; c = c->next) {
    if (c->func) c->func += delta;
    if (c->base) c->base += delta;
  }
  Upvalue* seg = nullptr;
  for (Upvalue** link = &vm.open_upvals; *link; ) {
    Upvalue* u = *link;
    if (!u->slot) { link = &u->next_open; continue; }  // 空防御（不变量下不可达）
    if (u->slot >= co->stack && u->slot < co->stack + co->stacksize) {
      *link = u->next_open;  // 摘下（段内序反转无妨——重插按地址独立定位）
      u->next_open = seg;
      seg = u;
    } else {
      link = &u->next_open;
    }
  }
  for (Upvalue* u = seg; u; ) {
    Upvalue* nxt = u->next_open;
    u->slot += delta;
    Upvalue** link = &vm.open_upvals;
    while (*link && (*link)->slot > u->slot) link = &(*link)->next_open;
    u->next_open = *link;
    *link = u;
    u = nxt;
  }
}

// 旧栈投毒（法证，PYLUA_GC_POISON 门控）：搬迁后旧块释放前整体填充 0xDD——悬垂
// 栈指针读写立即显影而非静默复用（poison×294 族手段常驻化；CPython debug
// allocator 填充 / Lua 硬栈测试同型）。默认关零开销
static void stack_poison_old(VM& vm, Value* old, uint32_t oldsz) {
  if (vm.gc.poison) memset(old, 0xDD, (size_t)oldsz * sizeof(Value));
}

static void stack_grow(VM& vm, Coroutine* co, uint32_t need) {
  if (need <= co->stacksize) return;
  if (need > PYL_MAX_STACK)
    pyl_error(vm, EXC_RUNTIME, "maximum recursion depth exceeded (stack overflow)");
  uint32_t nsz = co->stacksize;
  while (nsz < need) nsz *= 2;
  if (nsz > PYL_MAX_STACK) nsz = PYL_MAX_STACK;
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

// Lua 5.4 luaD_shrinkstack 移植（⑤收官，2026-11-22）：GC 收尾按帧水位收缩栈内存。
// inuse = max(stack_top, 活跃帧链 frame_top)；滞回 >3× 才缩到 2×（防抖，Lua 同
// 参数）；下限 64（初栈规格）。截断段 [nsz, stacksize) 恒 VAL_NONE（dead_wm 不变式
// 保证）——translate 的幂等 nil 填充无碍。调用点=GC 安全点内（gc_clear_dead_
// stack_slices），native ABI 全下标/VM 循环 VM_BREAK 重取纪律使其与 grow 同安全级
void stack_shrink_memory(VM& vm, Coroutine* co) {
  uint32_t inuse = co->stack_top;
  for (CallInfo* c = co->ci; c && c != &co->base_ci; c = c->prev)
    if (c->frame_top > inuse) inuse = c->frame_top;
  if (co->stacksize <= 64 || co->stacksize <= inuse * 3) return;
  uint32_t nsz = inuse * 2;
  if (nsz < 64) nsz = 64;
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
  CallInfo* ci = (CallInfo*)malloc(sizeof(CallInfo));
  // 判空修复（2026-11-23）：push_pyframe 立即写 ci->func/ci->base——OOM 空指针写。
  // 失败→预置 MemoryError 单例直抛（2026-11-24：原 pyl_error 构造路径在硬 OOM 下会再分配）
  if (!ci) pyl_throw_oom(vm, sizeof(CallInfo));
  return ci;
}
static void ci_free(VM& vm, CallInfo* ci) {
  ci->next = vm.free_cis;
  vm.free_cis = ci;
}

// open upvalue 查找/创建（2026-11-22 降序链）：链按 slot 指针降序维护（Lua 每线程
// 降序 openupval 链同型；本仓为全局单链——跨协程 slot 地址交错只影响前缀跳过，
// 不破坏降序全序性）。查找尾部早退（旧实现 O(n) 全扫，闭包密集路径每次 CLOSURE
// 全链走）；创建就地插入保序。slot 全局唯一不变量保持
// slot_idx = 槽相对 vm.co->stack 的下标（搬栈平移不变量；2026-11-23 起改传下标而非
// 裸 Value* 槽指针）。分配后经恒稳 co->stack 重取并重扫——gc_alloc 现不搬栈，这是
// 无害的稳健写法（历史：emergency 回收时期分配可能触发搬栈，裸槽指针随旧块失效）
static Upvalue* find_open_upval(VM& vm, uint32_t slot_idx) {
  Value* slot = vm.co->stack + slot_idx;
  Upvalue** link = &vm.open_upvals;
  while (*link && (*link)->slot > slot) link = &(*link)->next_open;
  if (*link && (*link)->slot == slot) return *link;
  // 开放 upvalue 随即挂进 open_upvals 链（链是根），其间没有 GC 点——不入保活表（2026-11-25）
  Upvalue* u = (Upvalue*)gc_alloc_tmp(vm, T_UPVAL, sizeof(Upvalue));
  u->closed = VAL_NONE;
  slot = vm.co->stack + slot_idx;  // 分配后重取（稳健写法，见函数头注）
  link = &vm.open_upvals;          // 重扫（旧节点已平移）
  while (*link && (*link)->slot > slot) link = &(*link)->next_open;
  u->slot = slot;
  u->next_open = *link;
  *link = u;
  return u;
}

static void close_upvals_from(VM& vm, Value* from) {
  // open_upvals 是全局单链，可能挂着其他（挂起生成器）协程的 upvalue；
  // 不同栈块的指针无序可比，必须限定在当前协程栈区间内判定
  Coroutine* co = vm.co;
  Value* lo = co->stack;
  Value* hi = co->stack + co->stacksize;
    Upvalue** link = &vm.open_upvals;
    while (*link) {
      Upvalue* u = *link;
      if (!u->slot) { link = &u->next_open; continue; }  // 空防御（不变量下不可达）
      if (u->slot < from) break;  // 降序链尾部早退（2026-11-22）：后续 slot 全部更小
      if (u->slot >= lo && u->slot < hi) {
      u->closed = *u->slot;
      u->slot = &u->closed;
      gc_barrier(vm, (GCObject*)u, u->closed);
      *link = u->next_open;
    } else {
      link = &u->next_open;
    }
  }
}

enum { PRE_NATIVE_DONE = 0, PRE_PY_FRAME = 1 };
static int push_pyframe(VM& vm, uint32_t func_idx, Function* fn, uint32_t nargs, Dict* kw);

// 参数绑定：positional/defaults/*args/**kwargs/仅关键字（Python 语义）
// 帧布局契约：base[0..params) 位置形参 | [params] *args | [params+vararg] **kw | 其后 kwonly 形参
// "缺必填实参"报错里的名字清单（CPython 同型）：1 个 → 'a'；2 个 → 'a' and 'b'；
// 3 个起 → 'a', 'b', and 'c'。缓冲区不够时截断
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

static void bind_args(VM& vm, uint32_t func_idx, Function* fn, uint32_t nargs, Dict* kw) {
  Coroutine* co = vm.co;
  Proto* p = fn->p;
  // B 轨（2026-11-23）：全下标访问（fb=帧基下标）——thunk 重入 stack_grow 搬栈免疫，
  // 原局部 Value* base 与两处手工重取退役
  const uint32_t fb = func_idx + 1;
  uint32_t params = p->numparams;

  if (nargs > params && !p->is_vararg)
    pyl_error(vm, EXC_TYPE, "%s() takes %u positional argument%s but %u %s given",
              p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"), params, params == 1 ? "" : "s",
              nargs, nargs == 1 ? "was" : "were");

  uint32_t np = nargs < params ? nargs : params;
  // 快路径：实参恰等于位置形参，无默认/可变/仅关键字——实参已在槽位，零拷贝。带关键字实参时不走
  // （原先漏判 kw：f(1, z=2) 对无形参可匹配的函数被静默接受——多余的关键字实参应在慢路径报错）
  if (nargs == params && !kw && !p->is_vararg && !p->has_kwargs && p->nkwonly == 0 &&
      (!fn->defaults || fn->defaults->size == 0)) {
    for (uint32_t i = params; i < p->maxstack; i++) co->stack[fb + i] = VAL_UNDEF;
    return;
  }
  uint32_t firstfree;
  if (p->is_vararg) {
    uint32_t extra = nargs > params ? nargs - params : 0;
    // 源下标在分配之后才换成栈指针（pyl_new_tuple 拷贝自 co->stack；分配不搬栈，保留为
    // 稳健写法——历史：emergency 回收时期 gc_alloc 可能搬栈）
    Tuple* t = (Tuple*)gc_alloc(vm, T_TUPLE, sizeof(Tuple) + extra * sizeof(Value));
    t->len = extra; t->hash_ok = 0; t->hash = 0;
    if (extra) memcpy(t->items, co->stack + func_idx + 1 + params, extra * sizeof(Value));
    for (uint32_t i = 0; i < np; i++) co->stack[fb + i] = co->stack[func_idx + 1 + i];
    co->stack[fb + params] = v_ptrv(t);
    firstfree = params + 1;
  } else {
    for (uint32_t i = 0; i < np; i++) co->stack[fb + i] = co->stack[func_idx + 1 + i];
    firstfree = params;
  }
  uint32_t ndef = fn->defaults ? fn->defaults->size : 0;
  for (uint32_t i = np; i < params; i++) {  // nokeep: 每轮至多一个缺省值（形参个数为界），求出的值随即写入栈槽
    if (ndef > 0 && i >= params - ndef) {
      Value dv = fn->defaults->items[i - (params - ndef)];
      // v0.11 语义：默认值每次调用时求值——thunk 形参 = base[0..i) 前缀
      //（默认值可引用更早的位置形参，JS/Ruby 同型）；旧 .plc 内联值直取
      if (v_is_ptr(dv) && v_ptr(dv)->tt == T_FUNCTION)
        dv = pyl_call(vm, dv, co->stack + fb, i);  // 别名实参：pyl_call_kw delta 校正承接
      co->stack[fb + i] = dv;  // B 轨：下标写，thunk 重入免疫
    } else {
      // v0.11 修：必填检查延后到 kw 匹配之后——纯 kw 调用 f(x=8) 曾在此
      // 误报 missing 'x'（kw 里明明有；普通/生成器函数同路径，存量）
      co->stack[fb + i] = VAL_UNDEF;  // 必填哨兵（VAL_NONE 是合法默认值 None）
    }
  }
  if (p->has_kwargs) {
    co->stack[fb + firstfree] = v_ptrv(pyl_new_dict(vm));
    firstfree++;
  }
  // 仅关键字形参：kw_defaults = [位掩码, 默认值…]（位 j=第 j 个形参有默认；VAL_UNDEF=必填待填）
  uint32_t nkw = p->nkwonly;
  uint32_t kwmask = 0;
  if (fn->kw_defaults && fn->kw_defaults->size > 0) {
    int64_t m;
    if (v_as_int64(vm, fn->kw_defaults->items[0], &m)) kwmask = (uint32_t)m;
  }
  uint32_t dpos = 1;
  for (uint32_t j = 0; j < nkw; j++) {  // nokeep: 每轮至多一个缺省值（形参个数为界），求出的值随即写入栈槽
    if ((kwmask >> j) & 1u) {
      Value dv = dpos < fn->kw_defaults->size ? fn->kw_defaults->items[dpos] : VAL_NONE;
      if (v_is_ptr(dv) && v_ptr(dv)->tt == T_FUNCTION)  // v0.11：调用期求值
        dv = pyl_call(vm, dv, co->stack + fb, params);  // 前缀 = 全部位置形参（已绑定）
      co->stack[fb + firstfree + j] = dv;  // B 轨：下标写
      dpos++;
    } else {
      co->stack[fb + firstfree + j] = VAL_UNDEF;  // 必填：由下方匹配/校验填充
    }
  }
  if (kw && kw->elive) {
    // 仅位置形参（`/` 之前，PEP 570）不按名匹配关键字实参：没有 **kw 时报错（命中名排序后列全，
    // CPython 同文案 "'a, b'"）；有 **kw 时这样的关键字落进 **kw（下方循环从 nposonly 起按名匹配）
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
    for (uint32_t i = 0; i < kw->esize; i++) {  // nokeep: 每轮只调 dict_set，本轮不产出对象
      if (kw->entries[i].k == VAL_UNDEF) continue;
      Value kk = kw->entries[i].k, vv = kw->entries[i].v;
      if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "keywords must be strings");
      Str* name = (Str*)v_ptr(kk);
      bool matched = false;
      if (p->param_names) {
        for (uint32_t j = p->nposonly; j < params && j < p->nparam_names; j++) {
          if (p->param_names[j] == name || str_eq(p->param_names[j], name)) {
            // 该形参已被位置实参填上：关键字再给一次是调用错误（CPython 同报 TypeError）——
            // 此前静默覆盖（2026-11-25，核实"高危 20"时对照发现：g(1, x=9) 返回 (9, …)）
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
          dict_set(vm, (Dict*)v_ptr(co->stack[fb + params + (p->is_vararg ? 1 : 0)]), kk, vv);
        } else {
          pyl_error(vm, EXC_TYPE, "%s() got an unexpected keyword argument '%s'",
                    p->qualname ? p->qualname->data : (p->name ? p->name->data : "<function>"), name->data);
        }
      }
    }
  }
  // 必填实参复查（kw 匹配之后——纯 kw 调用的 x 等在此已填；哨兵 VAL_UNDEF = 必填，VAL_NONE 是
  // 合法默认值 None）。文案同 CPython：先报缺的位置形参（全部列出），没有才报缺的仅关键字形参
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

static int push_pyframe(VM& vm, uint32_t func_idx, Function* fn, uint32_t nargs, Dict* kw) {
  Coroutine* co = vm.co;
  Proto* p = fn->p;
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
  ci->frame_top = func_idx + 1 + p->maxstack;
  ci->entry_top = co->stack_top;  // 压帧前顶（precall 已保证 ≥ func+nargs+2：调用区完整入根）
  // P0 抬升契约：帧窗 [args_end, frame_top) 即刻清窗——默认值 thunk 嵌套 pyl_call
  //（含 gc_check 安全点）发生在 bind_args 尾清之前，未写区曾以旧帧残留充当活根
  stack_raise_top(co, ci->frame_top, func_idx + 1 + nargs);
  bind_args(vm, func_idx, fn, nargs, kw);
  return PRE_PY_FRAME;
}

// bytes()/bytearray() 共体（v0.10）：无参→空 / str→UTF-8 字节 / bytes 族→拷贝 /
// int n→n 零字节（CPython 语义）/ int 迭代（元素须 0..255）→组装
// v0.11：str + encoding(位置 2[, errors 位置 3]) → 按编码编码（CPython 同形；
// str 无 encoding 的直译 UTF-8 为既有记录在案的简化）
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
    // memoryview 轮：bytes()/bytearray() 对视图跨步也收——C 序拉平拷贝（CPython bytes(mv)
    // 实测收 strided；released ValueError）
    MemView* mv = (MemView*)v_ptr(a0);
    if (mv->released)
      pyl_error(vm, EXC_VALUE, "operation forbidden on released memoryview object");
    uint32_t n = mv->len * mv->itemsize;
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
  {  // buffer 协议拷贝（bytes/bytearray 直通；视图 C 连续限定——zlib/base64 等消费端同判）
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
    b->hash = 0;  // 惰性（批次5B-B3）
    return v_ptrv(b);
  }
  // 迭代组装：先入 bytearray（跨迭代挂根），immutable 收尾一次转 Bytes
  ByteArray* b = pyl_new_bytearray(vm, nullptr, 0);
  PinGuard pb(vm, v_ptrv(b));  // 跨迭代（iternext 可重入）保活
  {
    IterGuard ig(vm, a0);  // it 挂根（2026-11-24 csv 轮审计：n_sorted 同修收编）
    Value out;
    while (true) {
      KeepRelease kr(vm);  // 保活表释放点（2026-11-25）：水位在本轮取值之前
      if (!ig.next(&out)) break;
      int64_t bv;
      if (!v_as_int64(vm, out, &bv) || bv < 0 || bv > 255)
        pyl_error(vm, EXC_VALUE, "bytes must be in range(0, 256)");
      bytearray_push(vm, b, (uint8_t)bv);
      pb.rebind(v_ptrv(b));
    }
  }
  return mut ? v_ptrv(b) : v_ptrv(pyl_new_bytes(vm, b->data, b->size));
}

// memoryview(obj)（本次轮）：bytes|bytearray → 1 维 'B' 视图；memoryview → 共享同一基对象
// 的第二份导出（CPython 托管缓冲共享同型，.obj 指向原基）。其余 TypeError（CPython 同文案）
static Value mv_ctor(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (nargs > 1)
    pyl_error(vm, EXC_TYPE, "memoryview() takes at most 1 argument (%d given)", nargs);
  Value a0 = nargs == 1 ? vm.co->stack[args_base] : VAL_UNDEF;
  if (kw && kw->esize) {
    // P1（2026-11-28 全量审查）：原遍历界是 ecap——[esize,ecap) 是分配器未清零尾段，垃圾
    // 值呈指针形态时 v_is_ptr 通过→野指针读（项目铁律"dict 遍历一律 esize"，全仓唯一违例点）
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
    if (src->released)
      pyl_error(vm, EXC_VALUE, "operation forbidden on released memoryview object");
    MemView* m = (MemView*)gc_alloc(vm, T_MEMVIEW,
                                    sizeof(MemView) + 2 * sizeof(int64_t) * src->ndim);
    m->owner = src->owner;
    m->data = src->data;
    m->hash = 0;
    m->len = src->len;
    m->itemsize = src->itemsize;
    m->ndim = src->ndim;
    m->fmt = src->fmt;
    m->at_prefix = src->at_prefix;
    m->readonly = src->readonly;
    m->released = 0;
    m->hash_ok = 0;
    m->contig = src->contig;
    memcpy(mv_shape(m), mv_shape(src), sizeof(int64_t) * src->ndim * 2);
    if (v_is_ptr(src->owner) && v_ptr(src->owner)->tt == T_BYTEARRAY)
      ((ByteArray*)v_ptr(src->owner))->exports++;  // 全字段写完再计数（alloc 失败不锁死）
    return v_ptrv(m);
  }
  if (v_is_byteslike(a0)) return v_ptrv(pyl_new_memview(vm, a0));
  pyl_error(vm, EXC_TYPE, "memoryview: a bytes-like object is required, not '%s'",
            pyl_type_name(vm, a0));
}

static Value prim_type_call(VM& vm, Type* t, uint32_t args_base, int nargs, Dict* kw = nullptr) {
  Value a0 = nargs > 0 ? vm.co->stack[args_base] : VAL_NONE;
  switch (t->prim_kind) {
    case PK_RANGE: {  // range(stop)/range(a,b)/range(a,b,s)（v0.12：Type 构造器
      // 承接——原 reg_native("range") 后注册覆盖 prim_type，致 isinstance(x, range)
      // 不可用；偏差详解 #4）
      int64_t a[3] = {0, 0, 1};
      if (nargs > 3) pyl_error(vm, EXC_TYPE, "range() takes at most 3 arguments");
      for (int i = 0; i < nargs; i++) {
        if (!v_as_int64(vm, vm.co->stack[args_base + i], &a[i]))
          pyl_error(vm, EXC_TYPE, "'%s' object cannot be interpreted as an integer",
                    pyl_type_name(vm, vm.co->stack[args_base + i]));
      }
      if (nargs == 1) return v_ptrv(pyl_new_range(vm, 0, a[0], 1));
      return v_ptrv(pyl_new_range(vm, a[0], a[1], nargs >= 3 ? a[2] : 1));
    }
    case PK_INT: {
      if (nargs == 0) return pyl_int(vm, 0);
      if (v_is_int(a0)) return a0;
      if (v_is_bigint(a0)) return a0;  // int(bigint) → 原值（v0.5）
      if (v_is_decimal(a0)) return dec_to_int(vm, (Decimal*)v_ptr(a0));  // v0.15：截断向零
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
        bool ok = false;  // 超 i64 界十进制 → bigint（v0.5）
        BigInt* b = bi_from_dec(vm, s->data, s->len, &ok);
        if (ok) return bi_canonical(vm, b);
        pyl_error(vm, EXC_VALUE, "invalid literal for int() with base 10: '%s'", s->data);
      }
      if (v_is_ptr(a0) && v_ptr(a0)->tt == T_INSTANCE) {  // __int__/__index__ 钩子（2026-11-22）
        Instance* in = (Instance*)v_ptr(a0);
        Value self = a0;
        Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__int__"));
        if (f == VAL_UNDEF) f = type_find_attr(vm, in->type, pyl_str_c(vm, "__index__"));
        if (f != VAL_UNDEF) return pyl_call(vm, f, &self, 1);
      }
      pyl_error(vm, EXC_TYPE, "int() argument must be a number or a string, not '%s'", pyl_type_name(vm, a0));
    }
    case PK_FLOAT: {
      if (nargs == 0) return v_dblv(0.0);
      if (v_is_double(a0)) return a0;
      if (v_is_decimal(a0))  // v0.15：经 bigint（超界 OverflowError）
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
      if (v_is_ptr(a0) && v_ptr(a0)->tt == T_INSTANCE) {  // __float__/__int__ 钩子（2026-11-22）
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
      // v0.11：str(bytes, encoding[, errors]) → 按编码解码（CPython 同形；
      // bytes 无 encoding 的 repr 形态为既有记录在案的差异）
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
    case PK_DECIMAL: {  // v0.15：Decimal(v)——str/int(精确)/float(信号+精确)/tuple/Decimal
      if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "Decimal takes at most 1 positional argument");
      if (kw && kw->elive)
        pyl_error(vm, EXC_TYPE, "Decimal takes no keyword arguments");
      if (nargs == 0) return dec_construct(vm, v_ptrv(pyl_str_c(vm, "0")), nullptr);
      return dec_construct(vm, a0, nullptr);
    }
    case PK_DECCTX:  // v0.15：Context(prec=, rounding=, Emin=, Emax=, capitals=, clamp=, flags=, traps=)
      return dec_ctx_construct(vm, args_base, nargs, kw);
    case PK_U32STR:  // 2026-11-24 u32str 轮：u32str() 构造承接（kw 透传——非空即 TypeError）
      return u32str_ctor(vm, args_base, nargs, kw);
    case PK_CSVDIALECT:  // 2026-11-24 csv 轮：_csv.Dialect([dialect], **fmtparams)
      return csv_dialect_construct(vm, args_base, nargs, kw);
    case PK_CSVREADER:
    case PK_CSVWRITER:  // reader/writer 须经 _csv.reader()/_csv.writer() 工厂（CPython DISALLOW_INSTANTIATION 同义）
      pyl_error(vm, EXC_TYPE, "cannot create '%s' instances",
                t->name ? t->name->data : "csv type");
    case PK_LIST: {
      if (nargs == 0) return v_ptrv(pyl_new_list(vm));
      Rooted<List*> l(vm, pyl_new_list(vm));  // 迭代源可为生成器/实例：跨 resume 必须挂根
      IterGuard ig(vm, a0);  // L3：迭代器挂根（循环体现无重入，纵深防御+范式统一）
      Value out;
      while (true) {
        KeepRelease kr(vm);  // 保活表释放点：水位在本轮取值之前
        if (!ig.next(&out)) break;
        list_push(vm, l, out);
      }
      return v_ptrv(l);
    }
    case PK_DICT: {
      // 恒返回新字典（2026-11-25，审核报告"高危 11"）：此前 dict(d) 直接把 d 原样返回——
      // dict(d) is d 为 True，改"副本"影响原件；关键字参数整个丢掉（dict(d, a=1) 里没有 a）。
      // CPython：新字典 = 位置实参的条目 + 关键字参数
      if (nargs > 1) pyl_error(vm, EXC_TYPE, "dict expected at most 1 argument, got %d", nargs);
      Rooted<Dict*> d(vm, pyl_new_dict(vm));  // L3：构造窗守卫化（stress+poison 实证位）
      if (nargs == 1) {
        // mappingproxy（类 __dict__ 视图）：按底层字典拷贝（CPython dict(mp) 同）；视图由实参槽保活
        if (v_is_ptr(a0) && v_ptr(a0)->tt == T_MAPPINGPROXY) a0 = v_ptrv(((MappingProxy*)v_ptr(a0))->d);
        a0 = pyl_payload(vm, a0, PK_DICT);  // dict 子类实例：按载荷（实例留在实参槽上保活）
        if (v_is_ptr(a0) && v_ptr(a0)->tt == T_DICT) {
          Dict* src = (Dict*)v_ptr(a0);
          PinGuard ps(vm, a0);  // 键可能是实例：dict_set 跑 __hash__ / __eq__，期间源字典须保活
          for (uint32_t i = 0; i < src->esize; i++) {  // nokeep: 每轮只调 dict_set，本轮不产出对象
            if (src->entries[i].k == VAL_UNDEF) continue;
            // 键、值先按位拷出并钉住（dict_set 可重入：用户 __hash__ 可能改写源字典）
            Value k = src->entries[i].k, v = src->entries[i].v;
            PinGuard pk(vm, k);
            PinGuard pv(vm, v);
            dict_set(vm, d, k, v);
          }
        } else {
          // dict(iterable_of_pairs)：键值对序列构造（含生成器）
          IterGuard ig(vm, a0);
          PinGuard pk2(vm, VAL_NONE), pv2(vm, VAL_NONE);
          Value kv;
          while (true) {
            KeepRelease kr(vm);  // 保活表释放点：水位在本轮取值之前
            if (!ig.next(&kv)) break;
            if (!(v_is_ptr(kv) && (v_ptr(kv)->tt == T_TUPLE || v_ptr(kv)->tt == T_LIST) &&
                  ((v_ptr(kv)->tt == T_TUPLE) ? ((Tuple*)v_ptr(kv))->len : ((List*)v_ptr(kv))->size) == 2))
              pyl_error(vm, EXC_TYPE, "dict() expects a dict or an iterable of (k, v) pairs");
            Value k2 = v_ptr(kv)->tt == T_TUPLE ? ((Tuple*)v_ptr(kv))->items[0] : ((List*)v_ptr(kv))->items[0];
            Value v2 = v_ptr(kv)->tt == T_TUPLE ? ((Tuple*)v_ptr(kv))->items[1] : ((List*)v_ptr(kv))->items[1];
            pk2.rebind(k2);  // kv 为可变 list 时，k2.__hash__ 可清空该 list 并 GC
            pv2.rebind(v2);
            dict_set(vm, d, k2, v2);
          }
        }
      }
      if (kw) {
        for (uint32_t i = 0; i < kw->esize; i++) {  // nokeep: 每轮只调 dict_set（键为 str，不重入）
          if (kw->entries[i].k == VAL_UNDEF) continue;
          Value kk = kw->entries[i].k, vv = kw->entries[i].v;
          if (!(v_is_ptr(kk) && v_ptr(kk)->tt == T_STR))
            pyl_error(vm, EXC_TYPE, "keywords must be strings");
          dict_set(vm, d, kk, vv);
        }
      }
      return v_ptrv(d);
    }
    case PK_TUPLE: {
      if (nargs == 0) return v_ptrv(pyl_new_tuple(vm, nullptr, 0));
      Rooted<List*> l(vm, pyl_new_list(vm));
      IterGuard ig(vm, a0);  // L3：同 PK_LIST
      Value out;
      while (true) {
        KeepRelease kr(vm);  // 保活表释放点：水位在本轮取值之前
        if (!ig.next(&out)) break;
        list_push(vm, l, out);
      }
      return v_ptrv(pyl_new_tuple(vm, l->items, l->size));
    }
    case PK_SET: {  // set() / frozenset()：类型对象区分 frozen
      bool frozen = t == vm.frozenset_type;
      Rooted<Set*> s(vm, pyl_new_set(vm, frozen));  // L3：构造窗守卫化
      if (nargs > 0) {  // 构造期直接写键表（绕过 frozen 写保护）
        IterGuard ig(vm, a0);
        Value out;
        while (true) {
          KeepRelease kr(vm);  // 保活表释放点：水位在本轮取值之前
          if (!ig.next(&out)) break;
          dict_set(vm, s->items, out, VAL_NONE);
        }
      }
      return v_ptrv(s);
    }
    case PK_BYTES: case PK_BYTEARRAY:  // bytes()/bytearray()（v0.10）
      return bytes_ctor(vm, t->prim_kind == PK_BYTEARRAY, args_base, a0, nargs);
    case PK_MEMVIEW:  // memoryview(obj)（本次轮；kw 仅 object=）
      return mv_ctor(vm, args_base, nargs, kw);
    case PK_ARRAY:  // array.array(typecode[, initializer])（2026-11-28 批次3b）
      return arr_type_construct(vm, args_base, nargs, kw);
    case PK_TYPE: {  // type(x) 取类型 / type(name, bases, dict) 动态建类（2026-11-23：
      // type 改类对象暴露后的构造承接——default 落 VAL_UNDEF 会写空槽，必须显式接住）
      if (nargs == 3) return pyl_create_class_call(vm, args_base, nargs, kw);
      if (nargs != 1) pyl_error(vm, EXC_TYPE, "type() takes 1 or 3 arguments");
      return pyl_type_of(vm, a0);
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

// hops：precall 内部转发（T_BOUND 插 self / wrapper 解包 / 元类 __call__ / 实例 __call__）的
// 递归层数——转发不压 CallInfo 帧，自环（C.__call__ = c; c()）在 -O2 下成纯循环：nargs 每轮
// +1、每次 memmove 全量实参 → O(N²) 搬到 PYL_MAX_STACK 数分钟死挂而非 RecursionError。
// 真实的包装层数是个位数；限 1000 跳，超限按 CPython 文案报调用递归超深
static int precall(VM& vm, uint32_t func_idx, uint32_t nargs, Dict* kw, uint32_t hops = 0) {
  if (hops > 1000)
    pyl_error(vm, EXC_RUNTIME, "maximum recursion depth exceeded while calling a Python object");
  Coroutine* co = vm.co;
  stack_grow(vm, co, func_idx + nargs + 2 + 64);
  // 参数区必须计入 stack_top：native 内部再调 pyl_call 时以 stack_top 为起点，
  // 否则写入错位区（覆盖上层帧寄存器——表现依赖残留值，极不稳定）。
  // P0 抬升契约：只清实参区外的 +2 暂存槽（[fi+1+nargs, fi+nargs+2)）——
  // [old_top, args_end) 是调用方先写的实参（调用约定位于 maxstack 之外），不得清
  stack_raise_top(co, func_idx + nargs + 2, func_idx + 1 + nargs);
  Value f = co->stack[func_idx];
  if (f == VAL_UNDEF) pyl_error(vm, EXC_NAME, "local variable referenced before assignment");
  if (!v_is_ptr(f)) pyl_error(vm, EXC_TYPE, "'%s' object is not callable", pyl_type_name(vm, f));
  GCObject* o = v_ptr(f);
  switch (o->tt) {
    case T_WEAKREF: {  // weakref() 调用 = deref（活→referent；清/死→None；v0.12）
      co->stack[func_idx] = ((WeakRef*)o)->referent;
      return PRE_NATIVE_DONE;
    }
    case T_NATIVE: {
      Value r = ((Native*)o)->fn(vm, func_idx + 1, (int)nargs, kw);
      co->stack[func_idx] = r;
      return PRE_NATIVE_DONE;
    }
    case T_LRU: {  // lru_cache 包装（批次5B-B8）：键查/淘汰/重排全在内核，结果直回
      Value r = lru_call(vm, func_idx, (int)nargs, kw);
      co->stack[func_idx] = r;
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
        // 以下 la / g 建出即写回栈槽（g 引用 la），其间只有分配——不入保活表（_tmp）
        List* la = pyl_new_list_tmp(vm);
        // la 到被 g->gen_args 接住之前只有 push/pyl_new_coroutine 的分配——不是 GC 点
        for (uint32_t i = 0; i < nargs; i++) list_push(vm, la, co->stack[func_idx + 1 + i]);
        Coroutine* g = pyl_new_coroutine_tmp(vm, f, la);
        if (kw) {  // v0.11 修 async kw 静默丢弃：kw 暂驻协程栈 [1+n]（栈即根，
          // 首帧 bind_args 消费——曾整体丢掉致 await a2(1, y=2) 的 y 落默认参）
          stack_grow(vm, g, la->size + 3);
          // P0：初栈/扩容段已 nil 填充（pyl_new_coroutine/stack_grow），占位区
          // [0..size] 不再是未初始化 malloc——纯抬升即可
          g->stack[1 + la->size] = v_ptrv(kw);
          stack_raise_top(g, 2 + la->size, 2 + la->size);
        }
        co->stack[func_idx] = v_ptrv(g);
        gc_check(vm);  // precall 的安全点不截保活表（不用 gc_check_tail）：可能处在 native 调用窗内
        return PRE_NATIVE_DONE;
      }
      return push_pyframe(vm, func_idx, fn, nargs, kw);
    }
    case T_WRAPPER: {
      Wrapper* w = (Wrapper*)o;
      if (w->kind == W_CLASSMETHOD || w->kind == W_STATICMETHOD) {
        co->stack[func_idx] = w->a;
        return precall(vm, func_idx, nargs, kw, hops + 1);
      }
      pyl_error(vm, EXC_TYPE, "'property' object is not callable");
    }
    case T_TYPE: {
      Type* t = (Type*)o;
      // 一次性标记先读后清（H-3）：所有后续出口（prim 构造/建类/实例化）统一在入口消费，
      // 不再遗留脏标记（此前 prim 分支与建类早退读不到下方的清除点——flag 常驻即 GC 根
      // 泄漏）。n_type_call 设置到此处读取之间只有压栈（"传不钉"），不会被中途偷读
      bool skip_meta_call = vm.meta_call_skip == f;
      vm.meta_call_skip = VAL_UNDEF;
      if (t->prim_kind != 0xFF) {
        co->stack[func_idx] = prim_type_call(vm, t, func_idx + 1, (int)nargs, kw);
        return PRE_NATIVE_DONE;
      }
      // 元类覆盖了 __call__：先调元类的 __call__。现场沿元类 MRO 找第一个定义者（H-4：弃
      // 建类末尾置位的 TF_META_CALL——__init_subclass__ 内 cls() 看不到、建类后动态增删
      // __call__ 失步）。🔴分派须先于下方"元类=建类"早退——二级元类（class M(type,
      // metaclass=MM) 的 MM.__call__）在 M 上同时满足 type_is_meta，早退在前则 MM.__call__
      // 永远走不到（CPython：M(...) 分派 type(M).__call__）。默认实现 type.__call__ 经
      // super() 落到 n_type_call，它以 cls 为被调者再调 pyl_call_kw：那时 skip_meta_call
      // 为真，这一跳不再分派（否则无限递归）。分派形状按 CPython lookup_maybe_method：
      // 脚本函数 unbound——右移一格把 cls 挪到首实参位（右移最高写到 func_idx+nargs+1，
      // 在入口已扩的范围内）；非函数可调用（dict / 内建函数——描述符语义不绑 self）原样
      // 换被调者、不插 cls（实测 3.15：M.__call__ = dict; D() → {}）
      Type* mt = t->meta ? t->meta : vm.prim_types[PK_TYPE];
      if (mt != vm.prim_types[PK_TYPE] && !skip_meta_call) {
        Value cf = VAL_UNDEF;
        Type* definer = nullptr;
        for (uint32_t i = 0; i < mt->nmro; i++) {
          if (mt->mro[i]->dict && dict_get_str(vm, mt->mro[i]->dict, pyl_rstr(vm, RID_CALL), &cf)) {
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
      // 元类（class M(type)）：调用它 = 建类——实参 (name, bases, ns, **kwds) 交给建类入口，
      // 由它推导元类并分派 __call__/__new__/__init__（CPython 里这是元类 __call__ 的职责；
      // type 自己的 prim_kind 是 PK_TYPE，由上面 prim_type_call 的 PK_TYPE 分支接住）
      if (type_is_meta(vm, t)) {
        co->stack[func_idx] = pyl_create_class_as(vm, v_ptrv(t), func_idx + 1, (int)nargs, kw);
        return PRE_NATIVE_DONE;
      }
      // UAF 修复（2026-11-23）：下方 stack[func_idx]=instv 会摘除 Type 的唯一
      // 栈根（表达式形态 type('X',(),{})() 直调时 callee 槽即全部引用），
      // 随后 __init__ 内用户代码在指令尾 gc_check 可回收 t → in->type 永久
      // 悬挂。全程钉 t（pin 槽位于 prologue 抬升后的 top=func_idx+nargs+2，
      // 实参移位最高写到 func_idx+nargs+1 不触及；pyl_call 从含 pin 槽的
      // top 之上建帧）。实例建出即写回栈槽，不入保活表（_tmp）
      // nopin: in 经 instv = v_ptrv(in) 写入 co->stack[func_idx]（栈槽即根），其间没有 GC 点
      PinGuard pt(vm, v_ptrv(t));  // 同一 pin 槽（top=func_idx+nargs+2），守卫形态
      Value instv;
      if (t->vm_flags & TF_HAS_NEW) {
        // 用户自定义了 __new__（隐式静态方法，建类时已包成 staticmethod）：以 (cls, *args, **kwds)
        // 调用。返回值是本类实例才接着调 __init__；否则原样返回、不调 __init__（CPython type.__call__
        // 同型）。调用期间 callee 槽仍持有 t（栈根）；结果到手即写回该槽成根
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
          gc_check(vm);
          return PRE_NATIVE_DONE;
        }
        // 实参移回原位（func_idx+1..func_idx+nargs）：下方 __init__ 的移位逻辑按原布局取实参
        for (uint32_t i = 1; i <= nargs; i++) co->stack[func_idx + i] = co->stack[func_idx + 1 + i];
        instv = obj;
      } else {
        Instance* in = (Instance*)gc_alloc_tmp(vm, T_INSTANCE, sizeof(Instance));
        in->type = t;
        in->attrs_version = 0;  // 未初始化读修复（2026-11-23）：gc_alloc 不清零
        in->attrs = nullptr;
        in->payload = VAL_UNDEF;  // 无内建载荷（内建继承阶段填充）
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
        if (kw) pyl_call_kw(vm, init, co->stack + func_idx + 1, nargs + 1, kw);
        else pyl_call(vm, init, co->stack + func_idx + 1, nargs + 1);
      } else if (nargs > 0 && !(t->vm_flags & TF_HAS_NEW)) {
        // CPython object.__init__ 同型：__new__ 与 __init__ 都没覆盖时多余实参才报错；
        // 覆盖了 __new__（没覆盖 __init__）则实参全归 __new__ 处理，这里不报
        pyl_error(vm, EXC_TYPE, "%s() takes no arguments", t->name ? t->name->data : "type");
      }
      gc_check(vm);  // 同上：precall 内不截保活表——native 调用窗里截断会放掉它还在用的根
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
    default:
      pyl_error(vm, EXC_TYPE, "'%s' object is not callable", pyl_type_name(vm, f));
  }
}

// ============================================================
// 异常回溯：查零开销异常表；命中返回 true 并设置入口状态
// ============================================================
// 前向声明（定义在调度循环出口；unwind_find 的内联边界与批次5D 切回点先用到）
static inline void keep_layer_restore(VM& vm, uint32_t mark0, uint32_t depth0);

static bool unwind_find(VM& vm, CallInfo* entry_ci, CallInfo** ci_io, Value** base_io,
                        Proto** proto_io, Instruction** pc_io) {
  // 【隐式不变量声明（2026-11-23 审计）】下方沿途使用/尾端写出的 ci->base 派生
  // 裸指针（base）跨 vm.tb.printfmt / dict_set(__traceback__) 等调用后仍有效，
  // 依赖两条全局事实：(a) stack_shrink_memory 未启用（GC 期间栈只涨不缩——
  // gc.cpp 挂起注释）；(b) 窗口内无用户代码可跑。任一事实被未来变更打破时，此处
  // 须改为恒稳 ci 重取。
  bool tb_echoed = false;  // 仅最内帧回显源码行（错误点）
  for (;;) {
    CallInfo* ci = vm.co->ci;
    if (ci == entry_ci) return false;  // 本层 execute 责任边界
    // 批次5D：内联 resume 边界——本 co 是被内联的生成器且帧已全弹到 base_ci，说明异常
    // 逃出了生成器。置生成器 DEAD（yield_value 存异常，同 co_die_exit 错误路径），切回
    // 调用方，err_pending 保持 1 继续在调用方帧链上找 handler（找不到就弹到 entry_ci 上抛）
    if (ci == &vm.co->base_ci && vm.inl_top && vm.inl_top->gen == vm.co) {
      InlineResume* ir = vm.inl_top;
      Coroutine* gen = vm.co;
      gen->status = CO_DEAD;
      gen->err_flag = 1;
      gen->yield_value = vm.err;
      gc_barrier(vm, (GCObject*)gen, gen->yield_value);
      gen->pending_exc = VAL_NONE;
      gen->resume_arg = VAL_NONE;
      gen->gen_func = VAL_NONE;
      gen->gen_args = nullptr;
      vm.inl_n--;
      vm.inl_top = ir->prev;
      vm.resume_top = ir->rf.prev;
      Coroutine* caller = gen->prev;
      caller->status = CO_RUNNING;
      vm.co = caller;
      keep_layer_restore(vm, ir->rf.keep_mark0, ir->rf.exec_depth0);
      continue;  // 回到循环顶部：ci 取调用方当前帧，继续 unwind
    }
    Proto* p = ci->proto;
    if (p) {
      uint32_t fault = (uint32_t)(ci->saved_pc - p->code) - 1;
      for (int t = (int)p->ntry - 1; t >= 0; t--) {
        TryBlock* tb = &p->tryb[t];
        if (fault >= tb->start && fault < tb->end) {
          close_upvals_from(vm, ci->base);
          stack_shrink_top(vm.co, ci->frame_top);
          Value* base = ci->base;
          for (uint32_t i = tb->depth; i < p->maxstack; i++) base[i] = VAL_UNDEF;
          base[tb->depth] = vm.err;
          // raise-from（v0.13）：补捕获帧自身 File 行（CPython 被捕获异常的
          // traceback 含传播帧——同帧捕获时 tb 尚空，此行即唯一内容）
          if (p->lines && fault < p->ncode) {
            uint32_t line = p->lines[fault];
            uint32_t col = (p->cols && fault < p->ncode) ? p->cols[fault] : 0;
            const char* where = p->name ? p->name->data : "<module>";
            if (line == 0)
              vm.tb.printfmt(vm, "  File \"%s\", line ?, in %s\n",
                             p->source ? p->source->data : "?", where);
            else if (col)
              vm.tb.printfmt(vm, "  File \"%s\", line %u, col %u, in %s\n",
                             p->source ? p->source->data : "?", line, col, where);
            else
              vm.tb.printfmt(vm, "  File \"%s\", line %u, in %s\n",
                             p->source ? p->source->data : "?", line, where);
          }
          // 捕获即快照回溯文本挂 __traceback__（str 形态——与 CPython traceback
          // 对象不同，已知差异）——顶层链式打印回放用
          // 预置 OOM 单例跳过（2026-11-24）：本块新建 dict/Str + dict_set 均分配，
          // 硬 OOM 下再失败=再 longjmp 回同一落地→同帧重来死循环；且单例跨次复用，
          // 挂快照即跨次残留（展开文本仍由 vm.tb 不抛错扩容尽力构建）
          if (v_is_ptr(vm.err) && v_ptr(vm.err)->tt == T_INSTANCE && vm.tb.len > 0 &&
              vm.err != vm.mem_err) {
            Instance* ein = (Instance*)v_ptr(vm.err);
            uint32_t tl = vm.tb.len;
            vm.tb.putc1(vm, '\0');
            if (!ein->attrs) {
              ein->attrs = pyl_new_dict(vm);
              gc_barrier(vm, (GCObject*)ein, v_ptrv(ein->attrs));  // 首建边屏障（同 pyl_setattr B2）
            }
            // 参数位窗口（2026-11-23）：嵌套构造的先求值产物无根（strtab 非
            // 根）——先建值串并钉住，key 串到 dict_set 入口间零分配
            Value tv = v_ptrv(pyl_str_new(vm, vm.tb.p, tl, false));
            dict_set_str(vm, ein->attrs, pyl_str_c(vm, "__traceback__"), tv);
          }
          *ci_io = ci; *base_io = base; *proto_io = p; *pc_io = p->code + tb->handler;
          vm.err_pending = 0;
          vm.tb.len = 0;  // 被捕获：丢弃已收集回溯
          return true;
        }
      }
      if (vm.tb.len < 32000 && p->lines) {
        uint32_t line = fault < p->ncode ? p->lines[fault] : 0;
        uint32_t col = (p->cols && fault < p->ncode) ? p->cols[fault] : 0;
        const char* where = p->name ? p->name->data : "<module>";
        if (line == 0)  // --strip 脱敏产物
          vm.tb.printfmt(vm, "  File \"%s\", line ?, in %s\n",
                         p->source ? p->source->data : "?", where);
        else if (col)
          vm.tb.printfmt(vm, "  File \"%s\", line %u, col %u, in %s\n",
                         p->source ? p->source->data : "?", line, col, where);
        else
          vm.tb.printfmt(vm, "  File \"%s\", line %u, in %s\n",
                         p->source ? p->source->data : "?", line, where);
        // 首帧（错误点）源码回显 + 脱字符：chunkname 为可读文件时；
        // .plc/strip 无有效行号或文件不可读则静默跳过。缓存按路径复用（同文件免重复 IO）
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
            vm.tb.put(vm, "    ", 4);
            vm.tb.put(vm, lbuf, ll);
            vm.tb.putc1(vm, '\n');
            if (col > 0) {  // .plc/strip 无列号：只回显源码行，不打脱字符（避免误导性 ^ 落第 1 列）
              vm.tb.put(vm, "    ", 4);
              for (uint32_t q = 1; q < col && q < 200; q++) vm.tb.putc1(vm, ' ');
              vm.tb.putc1(vm, '^');
              vm.tb.putc1(vm, '\n');
            }
          }
        }
      }
    }
    close_upvals_from(vm, ci->base);
    vm.co->ci = ci->prev;
    vm.co->ci->next = nullptr;
    stack_shrink_top(vm.co, (vm.co->ci == &vm.co->base_ci)
                                ? (uint32_t)(ci->func - vm.co->stack)
                                : ci->entry_top);
    // v0.12 参数区清槽（与 RETURN 路径同契约）：弹出的中间帧实参+临时即死
    if (vm.co->ci != &vm.co->base_ci) {
      for (Value* s = ci->base; s < vm.co->stack + ci->entry_top; s++)
        *s = VAL_NONE;
    }
    ci_free(vm, ci);
  }
}

// ============================================================
// 执行循环
// ============================================================
#if !defined(PYL_NO_COMPUTED_GOTO) && (defined(__GNUC__) || defined(__clang__))
#define PYL_COMPUTED_GOTO 1
#endif

// 类属性缓存戳（2026-11-25，审核报告"高危 6"）：实例属性内联缓存原先只比实例直接类的字典版本——
// 改父类属性不动子类版本，子类实例永久命中陈旧缓存：Base.x = 2 之后 Sub().x 还是旧值；给 Base
// 挂上 property 之后读仍绕过 getter、写仍直进实例字典绕过 setter（CPython 立即生效）。这里把 MRO
// 上每一级的类字典版本按序揉进一个戳：任何一级变了戳就变。类属性写入一律经 dict_set / dict_del
//（版本递增）；类体在缓存存在之前就建完了。每级两三条指令，普通类 MRO 长度 2–3
// 批次5B-B2：戳缓存于 Type——原实现每条实例属性指令（GETFIELD/SETFIELD/SELF，含 IC 命中）
// 都重算 O(MRO)。全局纪元 vm.type_dict_epoch 在类字典变更点递增（type_setattr_default /
// type_delattr_default / create_class 尾；mappingproxy 只读、exec 拒非 T_DICT——脚本旁路
// 闭合，勘察核实），不符才重算。CPython tp_version_tag 的保守全局纪元同型。写回 Type 的
// 两个字段不是 GC 点，无重入窗
static inline uint32_t type_mro_stamp(VM& vm, Type* t) {
  if (t->mro_epoch != vm.type_dict_epoch) {
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < t->nmro; i++) {
      Type* c = t->mro[i];
      h = (h ^ (c && c->dict ? c->dict->version : 0)) * 16777619u;
    }
    t->mro_stamp = h;
    t->mro_epoch = vm.type_dict_epoch;
  }
  return t->mro_stamp;
}

// 属性指令（GETFIELD / SETFIELD / TRYGETFIELD）的常量名：编译器保证下标处是字符串常量
//（kstr8 另查 8 位下标不回绕），但手造 / 损坏的 .plc 可以放任何值——强转 (Str*) 即类型混淆
//（2026-11-25，审核报告"致命 19"的 VM 一侧）。取用的四处统一走这里
static inline Str* kname(VM& vm, Proto* p, uint32_t idx) {
  if (idx >= p->nk)
    pyl_error(vm, EXC_RUNTIME, "invalid bytecode: constant index out of range");
  Value kv = p->k[idx];
  if (!v_is_ptr(kv) || v_ptr(kv)->tt != T_STR)
    pyl_error(vm, EXC_RUNTIME, "invalid bytecode: attribute name is not a string");
  return (Str*)v_ptr(kv);
}

// 内联 resume 准入（2026-11-29，批次5D）：for/FORITER 消费的迭代器可否原地 resume。
// 只放行**已启动**的纯脚本生成器（pc 非空、状态 SUSPENDED、无 throw/close 待注入）：
// 首帧 bind_args（含默认值 thunk / 半压帧回滚）风险面太大，留原 pyl_resume 嵌套路径
// ——N 元素只付 1 次，收益几乎不减。true 时在 *ir 填好边界并已完成切换
static inline bool inl_resume_begin(VM& vm, Coroutine* g, Instruction* pc_at, uint8_t reg,
                                    InlineResume** ir_out) {
  if (g->status != CO_SUSPENDED || !g->pc || g->pending_exc != VAL_NONE) return false;
  if (vm.inl_n >= (uint32_t)(sizeof(vm.inl_pool) / sizeof(vm.inl_pool[0]))) return false;
  if (g->gen_func != VAL_NONE) return false;  // 首帧（懒启动未消费）留原嵌套路径
  InlineResume* ir = &vm.inl_pool[vm.inl_n++];
  ir->prev = vm.inl_top;
  ir->gen = g;
  ir->caller_pc = pc_at;
  ir->reg = reg;
  ir->rf.prev = vm.resume_top;
  ir->rf.native_depth = vm.native_depth;
  ir->rf.co = g;
  ir->rf.caller = vm.co;
  ir->rf.keep_mark0 = vm.keep_mark;
  ir->rf.exec_depth0 = vm.exec_depth;
  vm.resume_top = &ir->rf;
  vm.inl_top = ir;
  g->prev = vm.co;
  vm.co->status = CO_NORMAL;
  g->status = CO_RUNNING;
  vm.co = g;
  g->resume_arg = VAL_NONE;
  *ir_out = ir;
  return true;
}

// 内联 resume 切回（生成器 yield / 耗尽 / 异常三种出口共用）。返回后调用方帧已恢复，
// 由调用方把 pc/base/ci 三个局部重新对齐：pc_at 已在 begin 时存好
// has_value=true → 命中：值写回 R[reg]、pc 前进一格跳过 JMP；false → 耗尽：pc 停住落入 JMP
static inline void inl_resume_end(VM& vm, InlineResume* ir, bool has_value, Value v) {
  Coroutine* g = ir->gen;
  vm.inl_n--;
  vm.inl_top = ir->prev;
  vm.resume_top = ir->rf.prev;
  Coroutine* caller = g->prev;
  caller->status = CO_RUNNING;
  vm.co = caller;
  keep_layer_restore(vm, ir->rf.keep_mark0, ir->rf.exec_depth0);
  if (has_value) caller->ci->base[ir->reg] = v;  // 跨 co 栈写：值即将由调用方帧持有
}

static Value pylV_execute(VM& vm, Instruction* pc0, CallInfo* entry_ci) {
  vm.reentry_seq++;  // 传不钉契约：自此可能跑脚本（指令尾 gc_check 可重入）
  uint32_t pause_depth0 = vm.pause_n;  // GcPause 登记栈的本层水位：落点弹回这里、出口断言回到这里
  // 内联 resume 池的本层水位（批次5D）：longjmp 会跳过内联切回点的 inl_n--，落点按此行恢复
  uint32_t inl_n0 = vm.inl_n;
  InlineResume* inl_top0 = vm.inl_top;
  ResumeFrame* resume_top0 = vm.resume_top;
  CallInfo* ci = vm.co->ci;
  Proto* proto = ci->proto;
  Value* base = ci->base;
  Instruction* pc = pc0;
  jmp_buf rec;
  jmp_buf* saved_recover = vm.recover;
  uint32_t ext = 0;  // OP_EXTEND 累积的属性名常量下标高位（紧邻属性指令读取后清零）

  if (setjmp(rec)) {
    // 本层之下被 longjmp 抛弃的帧里来不及析构的 GcPause 一并作废，禁 GC 计数恢复到进入时的值
    pyl_gc_pause_land(vm, pause_depth0);
    pyl_sb_cleanup(vm, &rec);  // P1-2：本层登记的半成品 StrBuf 确定性释放（先于回溯）
    // 🔴内联 resume 边界不能在此无条件弹掉（批次5D 首版实锤）：生成器内 try 捕获的异常
    // 同样 longjmp 到这里，unwind 命中生成器自己的 handler 后内联仍有效——无条件清 pool
    // 会让随后的 YIELD 走 longjmp 分支去跳一个从未 setjmp 过的 jb（段错误）。
    // 由 unwind_find 的内联边界分支负责"穿过边界时弹出"，此处只在整体失败退出时复原
    if (unwind_find(vm, entry_ci, &ci, &base, &proto, &pc)) { keep_trim(vm); goto enter_loop; }
    vm.inl_n = inl_n0;  // 本层整体退出：池水位与伪 resume_top 一并复原
    vm.inl_top = inl_top0;
    vm.resume_top = resume_top0;
    vm.recover = saved_recover;
    vm.err_pending = 1;
    pyl_gc_pause_exit_check(vm, pause_depth0, "pylV_execute");
    return vm.err;  // 上抛给 pyl_call / pyl_resume
  }
  vm.recover = &rec;
  if (vm.err_pending) {
    // 生成器 throw/close 注入：恢复点即异常点（直接回溯，不经 longjmp——
    // 避免 setjmp 变量快照语义在 O1 下的不确定行为）
    if (unwind_find(vm, entry_ci, &ci, &base, &proto, &pc)) { keep_trim(vm); goto enter_loop; }
    vm.recover = saved_recover;
    pyl_gc_pause_exit_check(vm, pause_depth0, "pylV_execute");
    return vm.err;
  }

enter_loop:;
  ext = 0;  // 重入循环（首进 / longjmp 后 unwind 回跳）复位 EXTEND 累积——不依赖 volatile 快照语义

#ifdef PYL_COMPUTED_GOTO
#define VM_DISPATCH(op) goto *disp[op]
#define VM_CASE(name) L_##name:
#define VM_BREAK() { ci = vm.co->ci; base = ci->base; proto = ci->proto; continue; }
#else
#define VM_DISPATCH(op) goto switch_dispatch
#define VM_CASE(name) case OP_##name:
#define VM_BREAK() { ci = vm.co->ci; base = ci->base; proto = ci->proto; break; }
#endif

#ifdef PYL_COMPUTED_GOTO
  static_assert(OP_COUNT == 84, "sync disp[] and 128-slot padding");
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
    BAD8, BAD8, BAD8, BAD8, BAD8,
    &&bad_opcode, &&bad_opcode, &&bad_opcode, &&bad_opcode,
  };
#undef BAD8
#endif

#define R(i) base[i]
#define SYNC() do { ci = vm.co->ci; base = ci->base; proto = ci->proto; } while (0)
// v0.12 重入安全写回：pyl_arith/pyl_unary/pyl_eq/pyl_cmp/pyl_len/pyl_contains/
// pyl_strvalue 可经用户 dunder（__truediv__/__eq__/__str__...）重入 VM，重入内
// stack_ensure 可 realloc 协程栈——stack_grow 自行平移 CallInfo 链的 func/base，
// 但本循环缓存的 base Value* 不在修补范围 → 先取操作数、调用后重取 base 再写回。
// 触发场景：生成器小栈（pyl_resume 首恢复仅 n+2+64 槽）内 `p / 'x'` 走
// __truediv__ 深链扩栈，结果写往旧缓冲静默丢（R(A) 保持旧值）。CI 节点 malloc
// 独立分配（ci_alloc），指针恒稳——只需重取 base。
// 【B 轨 2026-11-23】上述"调用后重取再写回"已结构化收进被调函数：重入调用族
//（arith/unary/cmp/eq/ne/len/contains/truthy/getattr/getitem/tryget/iter/next）
// 提供 dst 尾参同名重载（pyl.h 注），算毕经恒稳 ci 的 base 写回——OP 体退化为
// 无指针一行式，散装 REBASE 宏已删（零调用；控制流位的裸 continue 重取各带注释，
// 如 TAILCALL gc_check 后）。**新增重入型 OP 纪律：被调函数加 dst 重载，
// OP 体不持跨调用指针**（表达式形态 `R(a) = f(...)` 在 C++17 右先左后序下 lhs
// 经陈旧 base 求值=写旧块——GETATTR 慢路径曾因此漏网，已根治）。
// （历史锚：REBASE() 宏曾为 `ci=vm.co->ci; base=ci->base;` 重取——32 处手工纪律
// 点，2026-11-23 收编归零后删除；勿再按旧纪律新增散装 REBASE 位）

  for (;;) {
#ifdef PYLUA_APICHECK
    if (vm.keep_n != vm.keep_mark) {  // 指令边界不变式（内存管理 §5.7）
      fprintf(stderr, "[apicheck] instruction boundary: keep_n %u != keep_mark %u\n",
              vm.keep_n, vm.keep_mark);
      abort();
    }
#endif
    Instruction inst = *pc;
    ci->saved_pc = pc + 1;
    Op op = (Op)(inst & 0x7F);
#ifdef PYL_VM_TRACE
    {
      char tb[128];
      int tn = snprintf(tb, sizeof(tb), "[vm] pc=%u op=%s A=%d B=%d C=%d\n",
                        (uint32_t)(pc - proto->code), op_name(op), (int)i_a(inst), (int)i_b(inst), (int)i_c(inst));
      if (tn > 0) { if (tn > (int)sizeof(tb) - 1) tn = (int)sizeof(tb) - 1; _write(2, tb, (unsigned)tn); }
    }
    {  // [实验 D] 哨兵：栈槽引用 T_DICT 尸体 → 打印（定位写入者）
      extern uintptr_t pyl_dbg_dead_ptrs[512];
      extern unsigned pyl_dbg_dead_n;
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
    goto *disp[op];  // 线程化分发
#else
    goto switch_dispatch;
  switch_dispatch:
    switch (op) {
#endif
    VM_CASE(MOVE) {
      Value v = R(i_b(inst));
      if (v == VAL_UNDEF && !i_k(inst)) chk_def(vm, v);
      R(i_a(inst)) = v;
      VM_BREAK();
    }
    VM_CASE(LOADK) {
      uint32_t bx = i_bx(inst);
      if (bx >= proto->nk) pyl_error(vm, EXC_RUNTIME, "invalid bytecode: constant index out of range");
      R(i_a(inst)) = proto->k[bx];
      VM_BREAK();
    }
    VM_CASE(LOADI) R(i_a(inst)) = v_int48(i_sbx(inst)); VM_BREAK();
    VM_CASE(LOADNIL) R(i_a(inst)) = VAL_NONE; VM_BREAK();
    VM_CASE(LOADTRUE) R(i_a(inst)) = VAL_TRUE; VM_BREAK();
    VM_CASE(LOADFALSE) R(i_a(inst)) = VAL_FALSE; VM_BREAK();

    VM_CASE(GETGLOBAL) {
      Function* fn = (Function*)v_ptr(*ci->func);
      Dict* env = (Dict*)v_ptr(*fn->upvals[0]->slot);
      Str* name = kname(vm, proto, i_bx(inst));
      ICSlot* ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
      // 批次1c 槽位化 IC（kind5 GLOBAL_SLOT）：缓存 entries 下标而非值——同键覆写只 bump
      // version 不动 gen（dict_set 覆写路径原地写 entries[ei].v），IC 持续命中直读槽位，
      // 写后值即刻可见。根治"模块级循环写全局每轮整表失效重填 + 老 Proto←幼年值记忆集
      // 反复登记"。契约=object.cpp dict_find_index 头注：下标在 gen 不变期间位置稳定
      //（新键插入/删除/引发的 rehash 才递增 gen，届时 IC 失效重探一次即恢复）
      if (env && ic->valid && ic->kind == 5 && ic->ver1 == (uint32_t)env->gen &&
          ic->key2 == (uintptr_t)name) {
        uint32_t ei = (uint32_t)(ic->key1 >> 48);
        if (ei < env->esize && env->entries[ei].k == v_ptrv(name)) {
          R(i_a(inst)) = env->entries[ei].v;
          VM_BREAK();
        }
      }
      // IC：env+name+双版本 命中直取（kind3 值缓存——builtins 回退命中的驻留形态）
      if (ic->valid && ic->kind == 3 && ic->key1 == (uintptr_t)env &&
          ic->key2 == (uintptr_t)name && ic->ver1 == env->version &&
          ic->ver2 == vm.builtins->version) {
        R(i_a(inst)) = ic->val;
        VM_BREAK();
      }
      Value out;
      if (env && dict_get_str(vm, env, name, &out)) {
        int32_t ei = (env->esize <= 0xFFFF) ? dict_find_index_str(vm, env, name) : -1;
        if (ei >= 0) {  // 槽位化回填（key1 高 16 位下标 | 低 48 位 env 指针；不持 GC 引用免 barrier）
          ic->key1 = (uintptr_t)env | ((uintptr_t)(uint32_t)ei << 48);
          ic->key2 = (uintptr_t)name;
          ic->ver1 = (uint32_t)env->gen;
          ic->kind = 5;
          ic->valid = 1;
        } else {
          ic->key1 = (uintptr_t)env;
          ic->key2 = (uintptr_t)name;
          ic->ver1 = env->version;
          ic->ver2 = vm.builtins->version;
          ic->val = out;
          ic->kind = 3;
          ic->valid = 1;
          gc_barrier(vm, (GCObject*)proto, out);
        }
        R(i_a(inst)) = out;
      } else if (dict_get_str(vm, vm.builtins, name, &out)) {
        ic->key1 = (uintptr_t)env;
        ic->key2 = (uintptr_t)name;
        ic->ver1 = env->version;
        ic->ver2 = vm.builtins->version;
        ic->val = out;
        ic->kind = 3;
        ic->valid = 1;
        gc_barrier(vm, (GCObject*)proto, out);
        R(i_a(inst)) = out;
      } else {
        pyl_error(vm, EXC_NAME, "name '%s' is not defined", name->data);
      }
      VM_BREAK();
    }
    VM_CASE(SETGLOBAL) {
      Function* fn = (Function*)v_ptr(*ci->func);
      Dict* env = (Dict*)v_ptr(*fn->upvals[0]->slot);
      dict_set_str(vm, env, kname(vm, proto, i_bx(inst)), R(i_a(inst)));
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
      Function* fn = (Function*)v_ptr(*ci->func);
      Upvalue* u = fn->upvals[i_b(inst)];
      *u->slot = R(i_a(inst));
      gc_barrier(vm, (GCObject*)u, R(i_a(inst)));
      VM_BREAK();
    }

    VM_CASE(GETFIELD) {
      Value obj = R(i_b(inst));
      chk_def(vm, obj);
      uint32_t kx = (ext << 8) | i_c(inst); ext = 0;  // EXTEND 高位拼低 8 位；随即清零
      Str* name = kname(vm, proto, kx);
      // 指纹：kind1(方法)=类型级（与实例无关）；kind2(值)=实例级（值随实例/时间变化）
      uintptr_t fp_m, fp_v;
      uint32_t ver_type = 0, ver_attrs = 0;
      if (v_is_ptr(obj)) {
        GCObject* o = v_ptr(obj);
        if (o->tt == T_INSTANCE) {
          Instance* in = (Instance*)o;
          Type* t = in->type;
          fp_m = (uintptr_t)t;
          fp_v = (uintptr_t)in;
          ver_type = type_mro_stamp(vm, t);
          // v0.6：实例值 IC 失效依据 attrs->gen（形状代）——覆写不失效，读写交替不再抖动
          ver_attrs = in->attrs ? in->attrs->gen : 0;
        } else {
          fp_m = fp_v = (uintptr_t)o->tt << 8;  // 原生类型方法表/属性运行期不变
        }
      } else {
        fp_m = fp_v = (uintptr_t)vtag(obj) << 40;
      }
      ICSlot* ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
      // kind1 陈旧性修复（2026-11-28 批次2 前置）：命中须加验 ver2=实例 attrs 形状代——
      // 原先只验 Type*+mro 戳，kind1 缓存后实例新增同名遮蔽属性（attrs gen++）IC 不失效，
      // 持续返回类方法（实测 c.m=c.m 遮蔽后 probe(c) 仍打 cls，CPython 打 inst）。原生
      // 接收者 ver_attrs 恒 0 不受影响
      if (ic->valid && ic->kind == 1 && ic->key1 == fp_m &&
          ic->key2 == (uintptr_t)name && ic->ver1 == ver_type &&
          ic->ver2 == ver_attrs) {
        // 绑定方法建出即写回寄存器，其间没有 GC 点——不入保活表（指令体产物一律 _tmp）
        Bound* b = (Bound*)gc_alloc_tmp(vm, T_BOUND, sizeof(Bound));
        b->self = obj;
        b->func = ic->val;
        vm.co->ci->base[i_a(inst)] = v_ptrv(b);  // 写回经恒稳 ci（与下方 kind3 慢路径同型）
        VM_BREAK();
      }
      // kind4：entry-index（属性 inline slots，v0.6）——直访 entries[下标]，天然反映覆写
      if (ic->valid && ic->kind == 4 && (ic->key1 & 0x0000FFFFFFFFFFFFull) == fp_v &&
          ic->key2 == (uintptr_t)name && ic->ver1 == ver_type && ic->ver2 == ver_attrs) {
        Instance* in = (Instance*)v_ptr(obj);
        uint32_t ei = (uint32_t)(ic->key1 >> 48);
        // 下标须落在当前 entries 的活区内（2026-11-25，审核报告"致命 9"）：缓存的键只有实例地址
        // 低 48 位 + 类版本 + attrs 代数——实例被回收、新实例复用同一地址且代数碰巧相同时
        //（gen 是每个字典各自的计数，同值很常见），陈旧下标会读到死槽、未初始化槽甚至块外
        if (in->attrs && ei < in->attrs->esize) {
          Entry& e = in->attrs->entries[ei];
          if (e.k == v_ptrv(name)) {  // 廉价复核（gen 同 ⇔ 下标稳定；防御性）
            R(i_a(inst)) = e.v;
            VM_BREAK();
          }
        }
      }
      if (ic->valid && ic->kind == 2 && ic->key1 == fp_v &&
          ic->key2 == (uintptr_t)name && ic->ver1 == ver_type && ic->ver2 == ver_attrs) {
        R(i_a(inst)) = ic->val;
        VM_BREAK();
      }
      Value raw;
      int kind = pyl_lookup_attr(vm, obj, name, &raw);
      // B 轨（2026-11-23）：后置域改经恒稳 ci 下标写；kind3 慢路径 pyl_getattr 走
      // dst 重载——原 `R(a) = pyl_getattr(...)` 在 C++17 右先左后序下 lhs 经陈旧
      // base 求值 = 写旧块（REBASE 审计的表达式形态漏网，本轮根治）
      if (kind == 1) {
        Bound* b = (Bound*)gc_alloc_tmp(vm, T_BOUND, sizeof(Bound));  // 建出即写回，不入表
        b->self = obj;
        b->func = raw;
        vm.co->ci->base[i_a(inst)] = v_ptrv(b);
        ic->key1 = fp_m; ic->key2 = (uintptr_t)name; ic->ver1 = ver_type;
        ic->ver2 = ver_attrs;  // 陈旧性修复配套：实例形状代一并入键（命中侧校验）
        ic->val = raw; ic->kind = 1; ic->valid = 1;
        gc_barrier(vm, (GCObject*)proto, raw);
      } else if (kind == 2) {
        vm.co->ci->base[i_a(inst)] = raw;
        // 实例 attrs 命中 → kind4（下标缓存；>65535 键或类属性命中落 kind2）
        if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE && ((Instance*)v_ptr(obj))->attrs &&
            ((Instance*)v_ptr(obj))->attrs->esize <= 0xFFFF) {
          int32_t ei = dict_find_index_str(vm, ((Instance*)v_ptr(obj))->attrs, name);
          if (ei >= 0) {
            ic->key1 = fp_v | ((uintptr_t)(uint32_t)ei << 48);
            ic->key2 = (uintptr_t)name;
            ic->ver1 = ver_type;
            ic->ver2 = ver_attrs;
            ic->val = VAL_NONE;  // kind4 不持 GC 引用
            ic->kind = 4;
            ic->valid = 1;
            VM_BREAK();
          }
        }
        ic->key1 = fp_v; ic->key2 = (uintptr_t)name;
        ic->ver1 = ver_type; ic->ver2 = ver_attrs;
        ic->val = raw; ic->kind = 2; ic->valid = 1;
        gc_barrier(vm, (GCObject*)proto, raw);
      } else {
        pyl_getattr(vm, obj, name, i_a(inst));  // 慢路径（含异常），不缓存——B 轨 dst 写回
      }
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      VM_BREAK();
    }
    VM_CASE(EXTEND) {
      // 属性指令名字常量下标的高位字节（EXTENDED_ARG 同型）。编译器保证其紧邻前置一条
      // 属性指令（GETFIELD/SETFIELD/SELF/TRYGETFIELD），该指令读取后立即清零 ext。
      if (ext > 0xFFFFu)
        pyl_error(vm, EXC_RUNTIME, "invalid bytecode: extended operand overflow");
      ext = (ext << 8) | i_c(inst);
      VM_BREAK();
    }
    // 批次5C-C1：比较+跳转融合（skip-next）。真 → pc+=1 跳过紧随 JMPF；假 → R(C)=FALSE
    // 落入 JMPF（其 chk_def 需 R(C) 非 UNDEF——快速路径布尔未物化，🔴假路径必须显式写
    // FALSE，否则循环退出那一拍 NameError）。慢路径逐字对照 ISLT/ISLE/ISGT/ISGE/ISEQ/
    // ISNE（cmpop 0-3 / pyl_eq / pyl_ne 的 dst 重载，不自创）：比较可重入（实例 __lt__/
    // __eq__ 跑用户代码搬栈）——恒稳 vm.co->ci->base 读回 + keep_trim 边界
    VM_CASE(FCMPLT) {
      Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
      bool t;
      if (v_is_int(av) && v_is_int(bv2)) t = v_int(av) < v_int(bv2);
      else {
        pyl_cmp(vm, av, bv2, i_c(inst), 0);  // B 轨 dst（ISLT 同款 cmpop=0）
        base = vm.co->ci->base;  // 重取（用户 __lt__ 可搬栈）
        t = base[i_c(inst)] == VAL_TRUE;
      }
      if (t) { pc += 1; keep_trim(vm); VM_BREAK(); }
      base[i_c(inst)] = VAL_FALSE;
      keep_trim(vm);
      VM_BREAK();
    }
    VM_CASE(FCMPLE) {
      Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
      bool t;
      if (v_is_int(av) && v_is_int(bv2)) t = v_int(av) <= v_int(bv2);
      else {
        pyl_cmp(vm, av, bv2, i_c(inst), 1);
        base = vm.co->ci->base;
        t = base[i_c(inst)] == VAL_TRUE;
      }
      if (t) { pc += 1; keep_trim(vm); VM_BREAK(); }
      base[i_c(inst)] = VAL_FALSE;
      keep_trim(vm);
      VM_BREAK();
    }
    VM_CASE(FCMPGT) {
      Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
      bool t;
      if (v_is_int(av) && v_is_int(bv2)) t = v_int(av) > v_int(bv2);
      else {
        pyl_cmp(vm, av, bv2, i_c(inst), 2);
        base = vm.co->ci->base;
        t = base[i_c(inst)] == VAL_TRUE;
      }
      if (t) { pc += 1; keep_trim(vm); VM_BREAK(); }
      base[i_c(inst)] = VAL_FALSE;
      keep_trim(vm);
      VM_BREAK();
    }
    VM_CASE(FCMPGE) {
      Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
      bool t;
      if (v_is_int(av) && v_is_int(bv2)) t = v_int(av) >= v_int(bv2);
      else {
        pyl_cmp(vm, av, bv2, i_c(inst), 3);
        base = vm.co->ci->base;
        t = base[i_c(inst)] == VAL_TRUE;
      }
      if (t) { pc += 1; keep_trim(vm); VM_BREAK(); }
      base[i_c(inst)] = VAL_FALSE;
      keep_trim(vm);
      VM_BREAK();
    }
    VM_CASE(FCMPEQ) {
      Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
      bool t;
      if (v_is_int(av) && v_is_int(bv2)) t = v_int(av) == v_int(bv2);
      else {
        pyl_eq(vm, av, bv2, i_c(inst));  // B 轨 dst（ISEQ 同款）
        base = vm.co->ci->base;
        t = base[i_c(inst)] == VAL_TRUE;
      }
      if (t) { pc += 1; keep_trim(vm); VM_BREAK(); }
      base[i_c(inst)] = VAL_FALSE;
      keep_trim(vm);
      VM_BREAK();
    }
    VM_CASE(FCMPNE) {
      Value av = base[i_a(inst)], bv2 = base[i_b(inst)];
      bool t;
      if (v_is_int(av) && v_is_int(bv2)) t = v_int(av) != v_int(bv2);
      else {
        pyl_ne(vm, av, bv2, i_c(inst));  // B 轨 dst（ISNE 同款）
        base = vm.co->ci->base;
        t = base[i_c(inst)] == VAL_TRUE;
      }
      if (t) { pc += 1; keep_trim(vm); VM_BREAK(); }
      base[i_c(inst)] = VAL_FALSE;
      keep_trim(vm);
      VM_BREAK();
    }
    VM_CASE(TOSTR) {  // 批次5C-C5：f-string/str() 插值转换（iABC：A=dst B=src）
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
      keep_trim(vm);  // 指令边界：截断保活表
      VM_BREAK();
    }
    VM_CASE(TOREPR) {  // 批次5C-C5：repr 插值
      Value v = R(i_b(inst));
      chk_def(vm, v);
      Str* s = nullptr;  // R12：创建即 nullptr
      if (v_is_int(v)) s = int_to_str(vm, v_int(v));
      else if (v_is_double(v)) s = dbl_repr(vm, v_dbl(v));
      else s = pyl_repr(vm, v);  // 可重入——B 轨 dst
      vm.co->ci->base[i_a(inst)] = v_ptrv(s);
      keep_trim(vm);
      VM_BREAK();
    }
    VM_CASE(SETFIELD) {
      Value obj = R(i_b(inst));
      chk_def(vm, obj);
      uint32_t kx = (ext << 8) | i_c(inst); ext = 0;  // EXTEND 高位拼低 8 位；随即清零
      Str* name = kname(vm, proto, kx);
      Value val = R(i_a(inst));
      // v0.6：实例属性写 IC（kind4，与 GETFIELD 同型）——命中直写 entries[下标]
      //（覆写语义：不 bump version/gen；新键/删除 → gen 失效回落慢路径）
      if (v_is_ptr(obj) && v_ptr(obj)->tt == T_INSTANCE) {
        Instance* in = (Instance*)v_ptr(obj);
        Type* t = in->type;
        uint32_t ver_type = type_mro_stamp(vm, t);
        ICSlot* ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
        uint32_t ver_gen = in->attrs ? in->attrs->gen : 0;
        if (ic->valid && ic->kind == 4 &&
            (ic->key1 & 0x0000FFFFFFFFFFFFull) == (uintptr_t)in &&
            ic->key2 == (uintptr_t)name && ic->ver1 == ver_type && ic->ver2 == ver_gen) {
          uint32_t ei = (uint32_t)(ic->key1 >> 48);
          // 同 GETFIELD：下标须在活区内（地址复用后陈旧下标越界写）
          if (in->attrs && ei < in->attrs->esize) {
            Entry& e = in->attrs->entries[ei];
            if (e.k == v_ptrv(name)) {  // 已存在键（property 情形 attrs 无此键 → 复核失败走慢路径）
              e.v = val;
              // 🔴holder 须为直接容器 attrs dict（2026-11-23 防线轮法证，与 pyl_setattr
              // 覆写路径同型洞）：OLD attrs 经 Instance 中转在 minor mark 层被跳过，
              // holder=Instance 时重扫止步于父字段——entries 幼年值漏标被扫
              gc_barrier(vm, (GCObject*)in->attrs, val);
              VM_BREAK();
            }
          }
        }
        pyl_setattr(vm, obj, name, val);  // 慢路径（property setter / 新键插入）
        keep_trim(vm);  // 指令边界：截断保活表
        if (in->attrs && in->attrs->esize <= 0xFFFF) {
          // 跳过类上定义了 property（T_WRAPPER）的属性：setter 写 self.__dict__[name] 时
          // 不得回填直写 IC，否则下次赋值绕过 setter；ver1 在 pyl_setattr 之后重取防陈旧
          Value ta = type_find_attr(vm, in->type, name);
          if (!(v_is_ptr(ta) && v_ptr(ta)->tt == T_WRAPPER)) {
            int32_t ei = dict_find_index_str(vm, in->attrs, name);
            if (ei >= 0) {
              ic->key1 = (uintptr_t)in | ((uintptr_t)(uint32_t)ei << 48);
              ic->key2 = (uintptr_t)name;
              ic->ver1 = type_mro_stamp(vm, in->type);
              ic->ver2 = in->attrs->gen;
              ic->val = VAL_NONE;
              ic->kind = 4;
              ic->valid = 1;
            }
          }
        }
        VM_BREAK();
      }
      pyl_setattr(vm, obj, name, val);
      keep_trim(vm);  // 指令边界：截断保活表
      VM_BREAK();
    }
    VM_CASE(GETTABLE) {
      // 批次1b 下标快路径：T_LIST + int48 下标 OP 体直取——负下标折算/越界报错文案与
      // pyl_getitem 逐字一致；非 int48 键（bool/Int64/bigint/切片）与其它容器回落原路
      //（UNDEF 操作数不入快路径，慢路径 chk_def 照常拦截）
      Value ov = base[i_b(inst)], kv = base[i_c(inst)];
      if (v_is_ptr(ov) && v_ptr(ov)->tt == T_LIST && v_is_int(kv)) {
        List* l = (List*)v_ptr(ov);
        int64_t idx = v_int(kv);
        if (idx < 0) idx += l->size;
        if (idx < 0 || idx >= (int64_t)l->size)
          pyl_error(vm, EXC_INDEX, "list index out of range");
        R(i_a(inst)) = l->items[idx];
      } else {
        chk_def(vm, R(i_b(inst)));
        chk_def(vm, R(i_c(inst)));
        pyl_getitem(vm, ov, kv, i_a(inst));  // B 轨 dst
      }
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      VM_BREAK();
    }
    VM_CASE(SETTABLE) {
      // 批次1b 下标快路径：T_LIST + int48 下标直写 + gc_barrier（照抄 pyl_setitem 语义，
      // 报错文案逐字一致）；非 int48 键与其它容器回落原路
      Value ov = R(i_a(inst)), kv = R(i_b(inst)), vv = R(i_c(inst));
      if (v_is_ptr(ov) && v_ptr(ov)->tt == T_LIST && v_is_int(kv)) {
        List* l = (List*)v_ptr(ov);
        int64_t idx = v_int(kv);
        if (idx < 0) idx += l->size;
        if (idx < 0 || idx >= (int64_t)l->size)
          pyl_error(vm, EXC_INDEX, "list assignment index out of range");
        l->items[idx] = vv;
        gc_barrier(vm, (GCObject*)l, vv);
      } else {
        chk_def(vm, R(i_a(inst)));
        chk_def(vm, R(i_b(inst)));
        pyl_setitem(vm, ov, kv, vv);
      }
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      VM_BREAK();
    }
    VM_CASE(SELF) {
      // 批次2（2026-11-28）复活 v0.2 占位死码：obj.m(args) 方法调用超指令——取方法并保
      // self 同帧（A=裸方法免 Bound 分配，A+1=self；CALL k=1 布局）。IC 与 GETFIELD kind1
      // 同型（Type*+mro 戳+实例 attrs 代——遮蔽修复配套）；无绑定形态（实例值/慢路径产物）
      // A+1 置 VAL_NOSELF 哨兵，CALL 入口 k=1 检测后 callee 下移吃掉——两形态共用 CALL
      // 全部下游（IC 形状 1/2 直达，免 Bound 形状 3/4 的分配与解包）
      Value obj = R(i_b(inst));
      chk_def(vm, obj);
      uint32_t kx = (ext << 8) | i_c(inst); ext = 0;
      Str* name = kname(vm, proto, kx);
      uintptr_t fp_m;
      uint32_t ver_type = 0, ver_attrs = 0;
      if (v_is_ptr(obj)) {
        GCObject* o = v_ptr(obj);
        if (o->tt == T_INSTANCE) {
          Instance* in = (Instance*)o;
          fp_m = (uintptr_t)in->type;
          ver_type = type_mro_stamp(vm, in->type);
          ver_attrs = in->attrs ? in->attrs->gen : 0;
        } else {
          fp_m = (uintptr_t)o->tt << 8;  // 原生类型方法表/属性运行期不变
        }
      } else {
        fp_m = (uintptr_t)vtag(obj) << 40;
      }
      ICSlot* ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
      if (ic->valid && ic->kind == 1 && ic->key1 == fp_m &&
          ic->key2 == (uintptr_t)name && ic->ver1 == ver_type &&
          ic->ver2 == ver_attrs) {
        R(i_a(inst)) = ic->val;   // 裸方法（无 Bound）
        R(i_a(inst) + 1) = obj;   // self 就位
        VM_BREAK();
      }
      Value raw;
      int kind = pyl_lookup_attr(vm, obj, name, &raw);
      if (kind == 1) {  // 类路径函数/native：绑定形态。写回经恒稳 ci（首执行 ics_at 侧表
        // 分配可为 GC 点搬栈——R() 的缓存 base 在此不可信；与 GETFIELD 同纪律）
        vm.co->ci->base[i_a(inst)] = raw;
        vm.co->ci->base[i_a(inst) + 1] = obj;
        ic->key1 = fp_m; ic->key2 = (uintptr_t)name;
        ic->ver1 = ver_type; ic->ver2 = ver_attrs;
        ic->val = raw; ic->kind = 1; ic->valid = 1;
        gc_barrier(vm, (GCObject*)proto, raw);
      } else if (kind == 2) {  // 实例值/类值：无绑定（CPython：值调用不传 self）
        vm.co->ci->base[i_a(inst)] = raw;
        vm.co->ci->base[i_a(inst) + 1] = VAL_NOSELF;
      } else {  // property/classmethod/staticmethod/__getattr__ 等慢路径：全语义取值后无绑定
        pyl_getattr(vm, obj, name, i_a(inst));  // B 轨 dst 写回（含异常）
        vm.co->ci->base[i_a(inst) + 1] = VAL_NOSELF;
      }
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      VM_BREAK();
    }

    VM_CASE(NEWLIST) {
      // 构造到写回之间只有 reserve 扩容——不搬栈、不是 GC 点；源操作数与写回都经缓存 base。
      // 指令体产物一律走 _tmp：建出即写回寄存器，入保活表只是开销（2026-11-25）。
      // 按 N 一次预留 + memcpy（2026-11-28 批次5A-A10②；Lua NEWTABLE 构造器预分配 /
      // CPython BUILD_LIST 精确分配）：原 N 次 list_push 逐个扩容 8→16→32… 且每元素一次
      // 写屏障调用。新建表是 NEW 龄 + 白色——屏障的两个条件（黑持有者 / 老年代持有者）都不
      // 成立，其间又无 GC 点，屏障必然空转：免调（NEWTUPLE 的 memcpy 同型）
      List* l = pyl_new_list_tmp(vm);
      uint32_t n = i_b(inst);
      if (n) {
        list_reserve(vm, l, n);
        memcpy(l->items, vm.co->ci->base + i_a(inst) + 1, n * sizeof(Value));
        l->size = n;
      }
      vm.co->ci->base[i_a(inst)] = v_ptrv(l);
      gc_check_tail(vm);
      VM_BREAK();
    }
    VM_CASE(LIST_APPEND) list_push(vm, (List*)v_ptr(R(i_a(inst))), R(i_b(inst))); VM_BREAK();
    VM_CASE(NEWTUPLE) {
      uint32_t n = i_b(inst);
      // 分配不搬栈；源与写回经恒稳 vm.co->ci 取（B 轨同型，CLOSURE 先例）
      Tuple* t = (Tuple*)gc_alloc_tmp(vm, T_TUPLE, sizeof(Tuple) + n * sizeof(Value));
      t->len = n; t->hash_ok = 0; t->hash = 0;
      if (n) memcpy(t->items, vm.co->ci->base + i_a(inst) + 1, n * sizeof(Value));
      vm.co->ci->base[i_a(inst)] = v_ptrv(t);
      gc_check_tail(vm);
      VM_BREAK();
    }
    VM_CASE(NEWDICT) {
      Dict* d = pyl_new_dict_tmp(vm);
      uint32_t n = i_b(inst);
      if (n) {  // 加固（2026-11-23）：源码恒产 n=0+DICT_INSERT 单发（寄存器有根）——
        // 本循环形态仅 crafted .plc 可达；dict_set 实例键重入下 d 与操作数均须护
        uint32_t pin = gc_pin(vm, v_ptrv(d));
        for (uint32_t i = 0; i < n; i++) {  // B 轨：操作数经恒稳 ci 重取（重入可搬栈）
          Value k = ci->base[i_a(inst) + 1 + i * 2];
          Value v = ci->base[i_a(inst) + 2 + i * 2];
          chk_def(vm, k);
          chk_def(vm, v);
          dict_set(vm, d, k, v);
        }
        gc_unpin(vm, pin);
        ci->base[i_a(inst)] = v_ptrv(d);
      } else {
        R(i_a(inst)) = v_ptrv(d);
      }
      gc_check_tail(vm);
      VM_BREAK();
    }
    VM_CASE(NEWSET) {
      Set* s = pyl_new_set_tmp(vm, false);
      R(i_a(inst)) = v_ptrv(s);  // pyl_new_set 内只有分配——不搬栈，缓存 base 有效
      gc_check_tail(vm);
      VM_BREAK();
    }
    VM_CASE(DICT_INSERT) {
      Value kv = R(i_b(inst)), vv = R(i_c(inst));
      if (!(i_k(inst) && vv == VAL_UNDEF)) {
        chk_def(vm, kv);
        chk_def(vm, vv);
        dict_set(vm, (Dict*)v_ptr(R(i_a(inst))), kv, vv);
      }
      keep_trim(vm);
      VM_BREAK();
    }
    VM_CASE(SET_INSERT) {
      Value ev = R(i_b(inst));
      chk_def(vm, ev);
      set_add(vm, (Set*)v_ptr(R(i_a(inst))), ev);
      keep_trim(vm);
      VM_BREAK();
    }
    VM_CASE(SETDEF) {
      Function* fn = (Function*)v_ptr(R(i_a(inst)));
      fn->defaults = (List*)v_ptr(R(i_b(inst)));
      gc_barrier(vm, (GCObject*)fn, R(i_b(inst)));
      VM_BREAK();
    }
    VM_CASE(SETKWDEF) {
      Function* fn = (Function*)v_ptr(R(i_a(inst)));
      fn->kw_defaults = (List*)v_ptr(R(i_b(inst)));
      gc_barrier(vm, (GCObject*)fn, R(i_b(inst)));
      VM_BREAK();
    }

    VM_CASE(CLOSURE) {
      uint32_t bx = i_bx(inst);
      if (bx >= proto->nprotos) pyl_error(vm, EXC_RUNTIME, "invalid bytecode: proto index out of range");
      Proto* child = proto->protos[bx];
      Function* fn = (Function*)gc_alloc_tmp(vm, T_FUNCTION, sizeof(Function) + child->nupvals * sizeof(Upvalue*));
      fn->p = child;
      fn->nupvals = child->nupvals;
      fn->defaults = nullptr;
      fn->kw_defaults = nullptr;
      fn->attrs = nullptr;  // 函数属性字典：惰性建
      fn->slots = nullptr;  // 槽位属性覆写：惰性建
      fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
      Function* parent = (Function*)v_ptr(*ci->func);
      // 半建 fn 在 find_open_upval 分配期间无根——分配不触发回收，无需 pin；槽下标经
      // 恒稳 ci 取（B 轨同型）
      for (uint32_t i = 0; i < child->nupvals; i++) {
        UpvalDesc* d = &child->upvals[i];
        if (d->instack)
          fn->upvals[i] = find_open_upval(vm, (uint32_t)(ci->base - vm.co->stack) + d->idx);
        else fn->upvals[i] = parent->upvals[d->idx];
      }
      ci->base[i_a(inst)] = v_ptrv(fn);
      gc_check_tail(vm);
      VM_BREAK();
    }
    VM_CASE(CALL) {
      uint32_t fi = (uint32_t)(base - vm.co->stack) + i_a(inst);  // 相对→绝对
      uint32_t nargs = (uint32_t)i_b(inst) - 1;
      // 批次2 SELF 布局归一化（k=1）：A=callee，A+1=self 或 VAL_NOSELF 哨兵，实参自 A+2。
      // B=kids+2：绑定形态 nargs=B-1 已含 self（A+1 计入实参，无需调整、零移动——热路径）；
      // 无绑定哨兵形态实参整体下移一格吃掉哨兵（罕见路径付一次小 memmove；callee 与
      // 结果落点保持在 A——RETURN/native 收尾按 A 读）。下游（IC/precall/异常）零改动
      if (i_k(inst) && vm.co->stack[fi + 1] == VAL_NOSELF) {
        memmove(vm.co->stack + fi + 1, vm.co->stack + fi + 2, (size_t)(nargs - 1) * sizeof(Value));
        nargs -= 1;
      }
      Value callee = vm.co->stack[fi];
      chk_def(vm, callee);
      // CALL 点单态 IC（kind=4）：key1=被调者（BOUND 记内层函数）指针，key2=形状。
      // 命中校验 tt + 生成器标志（地址复用亦安全：路径行为由对象自身字段决定）
      ICSlot* ic = ics_at(vm, proto, (uint32_t)(pc - 1 - proto->code));
      if (ic->valid && ic->kind == 4 && v_is_ptr(callee)) {
        GCObject* co_ = v_ptr(callee);
        if (ic->key2 == 1 && co_->tt == T_FUNCTION) {
          Function* fn = (Function*)co_;
          if (!(fn->p->flags & PF_GENERATOR)) {
            if (push_pyframe(vm, fi, fn, nargs, nullptr) == PRE_PY_FRAME) {
              ci = vm.co->ci; base = ci->base; proto = ci->proto; pc = proto->code;
              keep_trim(vm);  // 指令边界（进入被调帧）
              continue;
            }
            gc_check_tail(vm);
            VM_BREAK();
          }
        } else if (ic->key2 == 2 && co_->tt == T_NATIVE) {
          stack_grow(vm, vm.co, fi + nargs + 2 + 64);
          if (vm.co->stack_top < fi + nargs + 2)
            stack_raise_top(vm.co, fi + nargs + 2, fi + 1 + nargs);  // P0：+2 暂存槽清残留（同 precall）
          Value r = ((Native*)co_)->fn(vm, fi + 1, (int)nargs, nullptr);
          vm.co->stack[fi] = r;
          gc_check_tail(vm);
          VM_BREAK();
        } else if (co_->tt == T_BOUND) {
          Bound* b = (Bound*)co_;
          if (v_is_ptr(b->func) && (uintptr_t)v_ptr(b->func) == ic->key1) {
            GCObject* f2 = v_ptr(b->func);
            if (ic->key2 == 3 && f2->tt == T_FUNCTION &&
                !(((Function*)f2)->p->flags & PF_GENERATOR)) {
              stack_grow(vm, vm.co, fi + nargs + 3 + 64);
              // 先抬升再写实参区（2026-11-25，审核报告"高危 7"；与下方 key2==4 分支和慢路径同序）：
              // 原先 memmove 先于抬升，抬升推迟到 push_pyframe——实参数 + 1 大于被调 maxstack 时
              // frame_top < cleared_from，违背 stack_raise_top 的契约（APICHECK 档可中止）
              if (vm.co->stack_top < fi + nargs + 3)
                stack_raise_top(vm.co, fi + nargs + 3, fi + nargs + 2);
              memmove(vm.co->stack + fi + 2, vm.co->stack + fi + 1, nargs * sizeof(Value));
              vm.co->stack[fi + 1] = b->self;
              vm.co->stack[fi] = b->func;
              if (push_pyframe(vm, fi, (Function*)f2, nargs + 1, nullptr) == PRE_PY_FRAME) {
                ci = vm.co->ci; base = ci->base; proto = ci->proto; pc = proto->code;
                keep_trim(vm);  // 指令边界（进入被调帧）
                continue;
              }
              gc_check_tail(vm);
              VM_BREAK();
            }
            if (ic->key2 == 4 && f2->tt == T_NATIVE) {
              stack_grow(vm, vm.co, fi + nargs + 3 + 64);
              if (vm.co->stack_top < fi + nargs + 3)
                stack_raise_top(vm.co, fi + nargs + 3, fi + nargs + 2);  // P0：+3 暂存槽清残留（实参区已含 self）
              memmove(vm.co->stack + fi + 2, vm.co->stack + fi + 1, nargs * sizeof(Value));
              vm.co->stack[fi + 1] = b->self;
              // 被调槽换成被调的原生函数（与上面脚本函数分支同序）：调用约定——原生件经
              // stack[args_base - 1] 取回自身（插件蹦床、内建继承的槽位转发器 / 方法蹦床依赖它）。
              // 此前这里留着 Bound 对象，是唯一不守约的调用点
              vm.co->stack[fi] = b->func;
              Value r = ((Native*)f2)->fn(vm, fi + 1, (int)nargs + 1, nullptr);
              vm.co->stack[fi] = r;
              gc_check_tail(vm);
              VM_BREAK();
            }
          }
        }
      }
      // 慢路径：precall 全量分发，随后按形状回填缓存（多形/复杂形状不缓存）。
      // UAF 修复（2026-11-23）：形状探测必须前移到 precall 之前——precall 的
      // T_BOUND/T_WRAPPER 分支会以 b->func/w->a 覆盖 callee 的唯一栈根
      // （stack[fi]），其内 bind_args 默认参 thunk / native 转调可跑任意用户
      // 代码（指令尾 gc_check 可回收临时 callee），返回后再解引用局部 callee
      // 即 UAF 读→垃圾指针入 IC（命中校验二次 UAF）。现仅缓存 uintptr 键与
      // 形状码，跨 precall 窗口零解引用。
      uintptr_t ic_key1 = 0;
      uint32_t ic_key2 = 0;
      int ic_valid = 0;
      if (v_is_ptr(callee)) {
        GCObject* co_ = v_ptr(callee);
        if (co_->tt == T_FUNCTION && !(((Function*)co_)->p->flags & PF_GENERATOR)) {
          ic_key1 = (uintptr_t)co_; ic_key2 = 1; ic_valid = 1;
        } else if (co_->tt == T_NATIVE) {
          ic_key1 = (uintptr_t)co_; ic_key2 = 2; ic_valid = 1;
        } else if (co_->tt == T_BOUND && v_is_ptr(((Bound*)co_)->func)) {
          GCObject* f2 = v_ptr(((Bound*)co_)->func);
          if (f2->tt == T_FUNCTION && !(((Function*)f2)->p->flags & PF_GENERATOR)) {
            ic_key1 = (uintptr_t)f2; ic_key2 = 3; ic_valid = 1;
          } else if (f2->tt == T_NATIVE) {
            ic_key1 = (uintptr_t)f2; ic_key2 = 4; ic_valid = 1;
          }
        }
      }
      if (precall(vm, fi, nargs, nullptr) == PRE_PY_FRAME) {
        ic->key1 = ic_key1; ic->key2 = ic_key2; ic->kind = 4; ic->valid = ic_valid;
        ci = vm.co->ci;
        base = ci->base;
        proto = ci->proto;
        pc = proto->code;
        keep_trim(vm);  // 指令边界（进入被调帧）
        continue;
      }
      ic->key1 = ic_key1; ic->key2 = ic_key2; ic->kind = 4; ic->valid = ic_valid;
      gc_check_tail(vm);
      VM_BREAK();
    }
    VM_CASE(CALL_LIST) {
      uint32_t fi = (uint32_t)(base - vm.co->stack) + i_a(inst);
      chk_def(vm, vm.co->stack[fi]);
      // B4：B/C 槽类型校验——合法源码恒为 NEWLIST/NEWDICT 产物，但 crafted .plc 或
      // 未来 codegen 变更错置即裸 cast 跨类型布局读（Tuple 头无 size 字段——巨量
      // 越界拷贝）
      Value lv = R(i_b(inst));
      if (!(v_is_ptr(lv) && v_ptr(lv)->tt == T_LIST))
        pyl_error(vm, EXC_TYPE, "*args argument must be a list");
      List* la = (List*)v_ptr(lv);
      Dict* kw = nullptr;
      if (i_c(inst) != 0 && R(i_c(inst) - 1) != VAL_NONE) {
        Value kv = R(i_c(inst) - 1);
        if (!(v_is_ptr(kv) && v_ptr(kv)->tt == T_DICT))
          pyl_error(vm, EXC_TYPE, "**kwargs argument must be a dict");
        kw = (Dict*)v_ptr(kv);
        // kw 由 NEWDICT 以 _tmp 建、唯一根是 R(kreg)=base[A+2]；下方拷贝位置实参（及 T_BOUND 移位）
        // 会覆盖 R(kreg)，此后 bind_args 默认参 thunk 或 native 重入触发 GC 会释放 kw（第二轮审核 Crit-1）
        gc_keep_push(vm, (GCObject*)kw);
      }
      stack_grow(vm, vm.co, fi + la->size + 4);
      for (uint32_t i = 0; i < la->size; i++) vm.co->stack[fi + 1 + i] = la->items[i];
      if (precall(vm, fi, la->size, kw) == PRE_PY_FRAME) {
        ci = vm.co->ci;
        base = ci->base;
        proto = ci->proto;
        pc = proto->code;
        keep_trim(vm);  // 指令边界（进入被调帧）
        continue;
      }
      gc_check_tail(vm);
      VM_BREAK();
    }
    VM_CASE(TAILCALL) {  // v0.12 语言级 TCO：return f(...) 帧复用不压 CallInfo（Lua 同型）
      uint32_t fi = (uint32_t)(base - vm.co->stack) + i_a(inst);
      uint32_t nargs = (uint32_t)i_b(inst) - 1;
      // 批次2 SELF 布局归一化（k=1，同 CALL）：绑定形态 callee 即裸函数+self 首参
      //（nargs=B-1 已含 self）——下方 Bound 解包环零跳直达；无绑定哨兵实参下移吃掉
      //（callee/结果保持在 A——native 分支结果落 [fi] 由下条 RETURN 按 A 收尾）
      if (i_k(inst) && vm.co->stack[fi + 1] == VAL_NOSELF) {
        memmove(vm.co->stack + fi + 1, vm.co->stack + fi + 2, (size_t)(nargs - 1) * sizeof(Value));
        nargs -= 1;
      }
      Value fv = vm.co->stack[fi];
      chk_def(vm, fv);
      Dict* kw = nullptr;
      if (i_c(inst) != 0 && R(i_c(inst) - 1) != VAL_NONE) {
        kw = (Dict*)v_ptr(R(i_c(inst) - 1));
        // kw 字典由 NEWDICT 以 _tmp 建、不进保活表，唯一引用是它的寄存器。下面帧下移会
        // 盖掉这个寄存器（memmove 清残槽 / stack_raise_top 清窗 / bind_args 写被调帧），
        // 之后 bind_args 求默认值 thunk 会重入（安全点可回收）——先收进保活表，指令尾
        // gc_check_tail 截回（2026-11-25，审核报告"致命 5"第二处）。现行编译器不给
        // OP_CALL / OP_TAILCALL 发 C 位（关键字实参走 CALL_LIST），kw 非空仅手造 .plc 可达
        gc_keep_push(vm, (GCObject*)kw);
      }
      Coroutine* co = vm.co;
      // bound 解包（self 方法递归——状态机主流形态；上限 4 跳防病态链）
      for (int gd = 0; gd < 4 && v_is_ptr(fv) && v_ptr(fv)->tt == T_BOUND; gd++) {
        Bound* b = (Bound*)v_ptr(fv);
        stack_grow(vm, co, fi + nargs + 3 + 64);
        base = co->ci->base;  // 🔴 stack_grow 搬栈（倍增 + 释放旧栈）：裸 base 重取——否则下方
        // close_upvals_from(base) 与 base_off = base - co->stack 用的是已释放的旧栈指针，
        // 算出垃圾偏移做越界 memmove（2026-11-25 审核报告坐实并复现：帧落在栈顶余量 < 67 槽处
        // 的绑定方法尾调用，访问冲突崩溃）
        // 先抬升再写实参区（同 CALL 的 IC 分支与慢路径，2026-11-25）：原先 memmove 先于抬升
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
        co->stack[fi] = ((Native*)fo)->fn(vm, fi + 1, (int)nargs, kw);
        gc_check_tail(vm);
        VM_BREAK();
      }
      if (fo->tt == T_FUNCTION && !((((Function*)fo)->p->flags) & PF_GENERATOR)) {
        Function* fn = (Function*)fo;
        Proto* p = fn->p;
        close_upvals_from(vm, base);  // 旧帧开放 upvalue 关闭（RETURN 同款）
        {
          uint32_t base_off = (uint32_t)(base - co->stack);
          // Lua luaD_pretailcall 同型：func+args 下移回本帧 func 槽——否则被调者的
          // callee 寄存器逐层上爬（每层 +A 槽），深递归线性耗栈，TCO 失效
          uint32_t caller_fi = base_off - 1;
          uint32_t old_end = fi + 1 + nargs;  // 旧调用区末（callee+args）
          memmove(co->stack + caller_fi, co->stack + fi, (size_t)(1 + nargs) * sizeof(Value));
          uint32_t new_end = caller_fi + 1 + nargs;
          for (uint32_t i = base_off; i < old_end; i++)
            if (i >= new_end) co->stack[i] = VAL_NONE;  // 旧活动区残槽清（槽死亡契约）
          fi = caller_fi;
        }
        stack_grow(vm, co, fi + 1 + p->maxstack);
        // 帧复用：CallInfo 不增（深递归 O(1)）；entry_top 保持外层基准（RETURN 收缩语义不变）
        ci->proto = p;
        ci->base = co->stack + fi + 1;
        ci->saved_pc = p->code;
        ci->frame_top = fi + 1 + p->maxstack;
        stack_raise_top(co, ci->frame_top, fi + 1 + nargs);  // P0 抬升契约清窗
        bind_args(vm, fi, fn, nargs, kw);
        proto = p;
        base = ci->base;
        pc = p->code;
        ci = vm.co->ci;  // SYNC 展开式（同 CALL_LIST）
        gc_check_tail(vm);  // 安全点（原 CALL 尾同款）
        base = vm.co->ci->base;  // gc_check 可经 drain 回调/缩容搬迁栈——裸 continue 前重取（REBASE 家族）
        continue;
      }
      // 生成器（建协程即返回）与构造/__call__/wrapper 等罕见形态：C 层完整调用
      //（生成器无栈深问题；罕见路径不做 TCO，正确性优先）
      {
        Value r;
        if (fo->tt == T_FUNCTION) {  // 生成器：同 precall 生成器分支（kw 暂驻协程栈）
          List* la = pyl_new_list_tmp(vm);
          // la 到被 g->gen_args 接住之前只有分配——不是 GC 点（precall 生成器分支同型）
          for (uint32_t i = 0; i < nargs; i++) list_push(vm, la, co->stack[fi + 1 + i]);
          Coroutine* g = pyl_new_coroutine_tmp(vm, fv, la);
          if (kw) {
            stack_grow(vm, g, la->size + 3);
            for (uint32_t i = 0; i <= la->size; i++) g->stack[i] = VAL_NONE;
            g->stack[1 + la->size] = v_ptrv(kw);
            stack_raise_top(g, 2 + la->size, 2 + la->size);
          }
          r = v_ptrv(g);
        } else {
          r = pyl_call_kw(vm, fv, co->stack + fi + 1, nargs, kw);
        }
        co->stack[fi] = r;
        gc_check_tail(vm);
        VM_BREAK();  // 下条 RETURN 收尾
      }
    }
    VM_CASE(RETURN) {
      Value result = R(i_a(inst));
      chk_def(vm, result);
      close_upvals_from(vm, base);
      CallInfo* done = ci;
      Coroutine* co = vm.co;
      co->ci = done->prev;
      co->ci->next = nullptr;
      // 先收缩清死区（result 已提入局部；func 槽在清区内），后写回返回值——
      // 若先写后清会把刚落位的返回值清成 None（pyl_call 读回 None）。
      // 收缩目标 = 本帧 entry_top（压帧前顶）：native 调用链下调用区位于 caller
      // frame_top 之上，按 frame_top 收缩会清掉 native 活动区（v0.9 修复回归点：
      // re.error 实例槽被清 → pyl_call(cls) 得 None → 抛 None）。
      // 返回值暂居 top 之上（非根）：消费者（pyl_call_kw/pyl_resume）紧随读取，中间无分配点
      stack_shrink_top(co, (co->ci == &co->base_ci)
                                ? (uint32_t)(done->func - co->stack)
                                : done->entry_top);
      // v0.12 参数区清槽（槽死亡契约补全）：[base, entry_top) = 本帧实参+调用临时，
      // 返回即死——不清则残值滞留根扫描区保守保活（weakref 死亡判定受扰：函数内
      // del 后对象因首参残槽不回收）。func 槽（base-1）即将写回返回值，不在区间。
      // caller 活跃临时恒低于本帧 func 槽（实参自低向高累积）——区间只含死值
      if (co->ci != &co->base_ci) {
        for (Value* s = done->base; s < co->stack + done->entry_top; s++)
          *s = VAL_NONE;
      }
      *done->func = result;  // 写回 func 槽（归还节点前）
      ci_free(vm, done);
#ifdef PYL_VM_TRACE
      {
        char tb[160];
        int tn = snprintf(tb, sizeof(tb), "[vm] RETURN pop: ci=%p entry=%p base=%p match=%d\n",
                          (void*)co->ci, (void*)entry_ci, (void*)&co->base_ci,
                          (int)(co->ci == entry_ci || co->ci == &co->base_ci));
        if (tn > 0) { if (tn > (int)sizeof(tb) - 1) tn = (int)sizeof(tb) - 1; _write(2, tb, (unsigned)tn); }
      }
#endif
      // 批次5D：内联 resume 的生成器耗尽——帧已全弹到 base_ci，切回调用方（等价 FORITER
      // 返回 false：pc 停在 caller_pc，落入紧随的 JMP exit）。返回值不用（for 耗尽无值）
      if (co->ci == &co->base_ci && vm.inl_top && vm.inl_top->gen == co) {
        InlineResume* ir = vm.inl_top;
        co->status = CO_DEAD;
        co->err_flag = 0;
        co->yield_value = VAL_NONE;
        co->pending_exc = VAL_NONE;
        co->resume_arg = VAL_NONE;
        co->gen_func = VAL_NONE;
        co->gen_args = nullptr;
        inl_resume_end(vm, ir, false, VAL_NONE);
        ci = vm.co->ci;
        base = ci->base;
        proto = ci->proto;
        pc = ir->caller_pc;
        VM_BREAK();
      }
      if (co->ci == entry_ci || co->ci == &co->base_ci) {
        vm.recover = saved_recover;
        pyl_gc_pause_exit_check(vm, pause_depth0, "pylV_execute");
        return result;
      }
      SYNC();
      pc = ci->saved_pc;
      continue;
    }
    VM_CASE(CLOSE) close_upvals_from(vm, base + i_a(inst)); VM_BREAK();

    // 批次5C-C2：立即数算术（iAsBx：A=src+dst sBx=立即数 ±65535；无独立 k 位，
    // 原位增强语义由独立操作码 IADDI/ISUBI/IMULI 承担）。快路径 int48 直算（越界回落后慢路径物化 v_int48(sBx) 走 pyl_arith）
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
      if (done) { keep_trim(vm); VM_BREAK(); }
      Value iv = v_int48(imm);  // 慢路径右操作数（±65535 恒在 int48 域）
      pyl_arith(vm, OP_ADD, bv, iv, _a);  // 🔴k 位在 iAsBx 中=立即数 bit0，读它=按立即数奇偶误分派（base*0 曾跑成 base*=0）——原位走 IADDI
      keep_trim(vm);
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
      if (done) { keep_trim(vm); VM_BREAK(); }
      Value iv = v_int48(imm);
      pyl_arith(vm, OP_SUB, bv, iv, _a);  // 🔴k 位不可读（同 ADDI）——原位走 ISUBI
      keep_trim(vm);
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
      if (done) { keep_trim(vm); VM_BREAK(); }
      Value iv = v_int48(imm);
      pyl_arith(vm, OP_MUL, bv, iv, _a);  // 🔴k 位不可读（同 ADDI）——原位走 IMULI
      keep_trim(vm);
      VM_BREAK();
    }
    // 原位变体（批次5C-C2）：k 位不可用（iAsBx 的 bit15 与 Bx 重叠）——独立操作码。
    // 数值操作数两路恒同（pyl_arith_inplace 对非指针恒回落 pyl_arith）；指针操作数
    //（容器/实例）走 pyl_arith_inplace 的 __iXxx__ 优先协议
    VM_CASE(IADDI) {
      uint32_t _a = i_a(inst);
      Value bv = base[i_a(inst)];  // A=src+dst
      Value iv = v_int48(i_sbx(inst));
      if (v_is_int(bv)) {
        __int128 rr = (__int128)v_int(bv) + i_sbx(inst);
        if (i_fits48((int64_t)rr)) { R(_a) = v_int48((int64_t)rr); keep_trim(vm); VM_BREAK(); }
      } else if (v_is_double(bv)) {
        R(_a) = v_dblv(v_dbl(bv) + (double)i_sbx(inst));
        keep_trim(vm); VM_BREAK();
      }
      pyl_arith_inplace(vm, OP_ADD, bv, iv, _a);
      keep_trim(vm);
      VM_BREAK();
    }
    VM_CASE(ISUBI) {
      uint32_t _a = i_a(inst);
      Value bv = base[i_a(inst)];  // A=src+dst
      Value iv = v_int48(i_sbx(inst));
      if (v_is_int(bv)) {
        __int128 rr = (__int128)v_int(bv) - i_sbx(inst);
        if (i_fits48((int64_t)rr)) { R(_a) = v_int48((int64_t)rr); keep_trim(vm); VM_BREAK(); }
      } else if (v_is_double(bv)) {
        R(_a) = v_dblv(v_dbl(bv) - (double)i_sbx(inst));
        keep_trim(vm); VM_BREAK();
      }
      pyl_arith_inplace(vm, OP_SUB, bv, iv, _a);
      keep_trim(vm);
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
          if (i_fits48((int64_t)rr)) { R(_a) = v_int48((int64_t)rr); keep_trim(vm); VM_BREAK(); }
        }
      } else if (v_is_double(bv)) {
        R(_a) = v_dblv(v_dbl(bv) * (double)i_sbx(inst));
        keep_trim(vm); VM_BREAK();
      }
      pyl_arith_inplace(vm, OP_MUL, bv, iv, _a);
      keep_trim(vm);
      VM_BREAK();
    }
    VM_CASE(ADD) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      // 批次1a 算术快路径前置：int48×int48 / double×double OP 体直算（k 位原位变体同入——
      // pyl_arith_inplace 对非指针操作数恒回落 pyl_arith，同语义）。前置条件与瀑布各前置
      // 分支互斥（序列拼接/集合运算/decimal 均需指针操作数），未命中回落原路，语义零变化
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv) && i_fits48(v_int(bv) + v_int(cv)))
        R(_a) = v_int48(v_int(bv) + v_int(cv));  // 两 int48 之和恒在 i64 域
      else if (v_is_double(bv) && v_is_double(cv))
        R(_a) = v_dblv(v_dbl(bv) + v_dbl(cv));
      else if (i_k(inst)) pyl_arith_inplace(vm, OP_ADD, bv, cv, _a);
      else                pyl_arith(vm, OP_ADD, bv, cv, _a);
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
    } VM_BREAK();
    VM_CASE(SUB) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];  // 批次1a 快路径前置（同 ADD）
      if (v_is_int(bv) && v_is_int(cv) && i_fits48(v_int(bv) - v_int(cv)))
        R(_a) = v_int48(v_int(bv) - v_int(cv));
      else if (v_is_double(bv) && v_is_double(cv))
        R(_a) = v_dblv(v_dbl(bv) - v_dbl(cv));
      else if (i_k(inst)) pyl_arith_inplace(vm, OP_SUB, bv, cv, _a);
      else                pyl_arith(vm, OP_SUB, bv, cv, _a);
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
    } VM_BREAK();
    VM_CASE(MUL) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];  // 批次1a 快路径前置（同 ADD）
      bool _fast = false;
      if (v_is_int(bv) && v_is_int(cv)) {
        __int128 r = (__int128)v_int(bv) * v_int(cv);  // 两 int48 积可达 ~2^94：128 位判界，界外回落
        if (r >= -(__int128)(1ll << 47) && r < (__int128)(1ll << 47)) { R(_a) = v_int48((int64_t)r); _fast = true; }
      } else if (v_is_double(bv) && v_is_double(cv)) {
        R(_a) = v_dblv(v_dbl(bv) * v_dbl(cv)); _fast = true;
      }
      if (!_fast) {
        if (i_k(inst)) pyl_arith_inplace(vm, OP_MUL, bv, cv, _a);
        else           pyl_arith(vm, OP_MUL, bv, cv, _a);
      }
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
    } VM_BREAK();
    VM_CASE(DIV) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_DIV, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_DIV, base[i_b(inst)], base[i_c(inst)], _a);
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      } VM_BREAK();
    VM_CASE(IDIV) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_IDIV, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_IDIV, base[i_b(inst)], base[i_c(inst)], _a);
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      } VM_BREAK();
    VM_CASE(MOD) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_MOD, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_MOD, base[i_b(inst)], base[i_c(inst)], _a);
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      } VM_BREAK();
    VM_CASE(POW) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_POW, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_POW, base[i_b(inst)], base[i_c(inst)], _a);
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      } VM_BREAK();
    VM_CASE(NEG) { pyl_unary(vm, OP_NEG, base[i_b(inst)], i_a(inst)); keep_trim(vm); } VM_BREAK();  // B 轨 dst
    VM_CASE(BAND) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_BAND, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_BAND, base[i_b(inst)], base[i_c(inst)], _a);
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      } VM_BREAK();
    VM_CASE(BOR) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_BOR, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_BOR, base[i_b(inst)], base[i_c(inst)], _a);
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      } VM_BREAK();
    VM_CASE(BXOR) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_BXOR, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_BXOR, base[i_b(inst)], base[i_c(inst)], _a);
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      } VM_BREAK();
    VM_CASE(SHL) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_SHL, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_SHL, base[i_b(inst)], base[i_c(inst)], _a);
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      } VM_BREAK();
    VM_CASE(SHR) { uint32_t _a = i_a(inst);  // B 轨：dst 重载内写回（操作数按值先取）
      if (i_k(inst)) pyl_arith_inplace(vm, OP_SHR, base[i_b(inst)], base[i_c(inst)], _a);
      else            pyl_arith(vm, OP_SHR, base[i_b(inst)], base[i_c(inst)], _a);
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      } VM_BREAK();
    VM_CASE(BNOT) { pyl_unary(vm, OP_BNOT, base[i_b(inst)], i_a(inst)); keep_trim(vm); } VM_BREAK();  // B 轨 dst
    VM_CASE(NOT) { pyl_truthy(vm, base[i_b(inst)], i_a(inst), true); keep_trim(vm); } VM_BREAK();  // B 轨 dst（invert=true 写反转布尔）
    VM_CASE(ISNONE) R(i_a(inst)) = R(i_b(inst)) == VAL_NONE ? VAL_TRUE : VAL_FALSE; VM_BREAK();
    VM_CASE(TRYGETFIELD) {  // ??. 全吞取属性：None/缺失 → None；其他异常照常上抛
      uint32_t kx = (ext << 8) | i_c(inst); ext = 0;  // EXTEND 高位拼低 8 位；随即清零
      Str* name = kname(vm, proto, kx);
      Value out;
      uint32_t _a = i_a(inst);
      pyl_trygetattr(vm, base[i_b(inst)], name, &out, _a);  // B 轨 dst（ok?out:None）
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      VM_BREAK();
    }
    VM_CASE(TRYGETTABLE) {  // ??. 全吞取下标：缺键/越界/不可下标 → None
      Value out;
      uint32_t _a = i_a(inst);
      pyl_trygetitem(vm, base[i_b(inst)], base[i_c(inst)], &out, _a);  // B 轨 dst
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      VM_BREAK();
    }
    VM_CASE(LEN) { pyl_len(vm, base[i_b(inst)], i_a(inst)); keep_trim(vm); } VM_BREAK();  // B 轨 dst（重载内物化 int）

    VM_CASE(CONCAT) {
      StrBuf sb;
      sb.init();
      pyl_sb_register(vm, &sb);  // P1-2：迭代中 pyl_strvalue 经 __str__ 可抛——longjmp
                                 // 出口按 owner 清理半成品缓冲（曾随异常静默泄漏）
      for (uint32_t r = i_b(inst); r <= i_c(inst); r++) {
        Value rv = vm.co->ci->base[r];  // B 轨：逐项经恒稳 ci 重取（__str__ 可重入搬栈）
        chk_def(vm, rv);
        Str* s = pyl_strvalue(vm, rv);
        sb.put(vm, s->data, s->len);
      }
      Value sv = v_ptrv(sb.finish(vm, false));
      pyl_sb_unregister(vm, &sb);
      vm.co->ci->base[i_a(inst)] = sv;  // B 轨：写回经恒稳 ci
      gc_check_tail(vm);
      VM_BREAK();
    }
    VM_CASE(IN) {
      chk_def(vm, R(i_b(inst)));
      chk_def(vm, R(i_c(inst)));
      pyl_contains(vm, base[i_b(inst)], base[i_c(inst)], i_a(inst));  // B 轨 dst
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      VM_BREAK();
    }

    // pyl_cmp 返回 2 = NaN 无序：四个有序比较一律 False（Python 语义；==/!= 走 pyl_eq）
    // 批次1a 比较快路径：int48×int48 直比返回单例（True==1 等跨型等值、双精度含 NaN 无序、
    // 指针类型走 __eq__/富比较——单例/非 int48 均不入此路，回落 pyl_eq/pyl_cmp 原路）
    VM_CASE(ISEQ) {
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) R(i_a(inst)) = v_int(bv) == v_int(cv) ? VAL_TRUE : VAL_FALSE;
      else pyl_eq(vm, bv, cv, i_a(inst));  // B 轨 dst
      keep_trim(vm); VM_BREAK();
    }
    VM_CASE(ISNE) {
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) R(i_a(inst)) = v_int(bv) != v_int(cv) ? VAL_TRUE : VAL_FALSE;
      else pyl_ne(vm, bv, cv, i_a(inst));  // B 轨 dst
      keep_trim(vm); VM_BREAK();
    }
    VM_CASE(ISLT) {
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) R(i_a(inst)) = v_int(bv) < v_int(cv) ? VAL_TRUE : VAL_FALSE;
      else pyl_cmp(vm, bv, cv, i_a(inst), 0);  // B 轨 dst（cmpop=0）
      keep_trim(vm); VM_BREAK();
    }
    VM_CASE(ISLE) {
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) R(i_a(inst)) = v_int(bv) <= v_int(cv) ? VAL_TRUE : VAL_FALSE;
      else pyl_cmp(vm, bv, cv, i_a(inst), 1);  // B 轨 dst（cmpop=1）
      keep_trim(vm); VM_BREAK();
    }
    VM_CASE(ISGT) {
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) R(i_a(inst)) = v_int(bv) > v_int(cv) ? VAL_TRUE : VAL_FALSE;
      else pyl_cmp(vm, bv, cv, i_a(inst), 2);  // B 轨 dst（cmpop=2）
      keep_trim(vm); VM_BREAK();
    }
    VM_CASE(ISGE) {
      Value bv = base[i_b(inst)], cv = base[i_c(inst)];
      if (v_is_int(bv) && v_is_int(cv)) R(i_a(inst)) = v_int(bv) >= v_int(cv) ? VAL_TRUE : VAL_FALSE;
      else pyl_cmp(vm, bv, cv, i_a(inst), 3);  // B 轨 dst（cmpop=3）
      keep_trim(vm); VM_BREAK();
    }
    VM_CASE(ISID) R(i_a(inst)) = R(i_b(inst)) == R(i_c(inst)) ? VAL_TRUE : VAL_FALSE; VM_BREAK();

    VM_CASE(JMP) pc += i_sj(inst); continue;
    VM_CASE(JMPF) {  // iAsBx：A=条件寄存器，sBx=偏移
      chk_def(vm, R(i_a(inst)));
      if (!pyl_truthy(vm, R(i_a(inst)))) pc += i_sbx(inst);
      keep_trim(vm);  // 指令边界：截断保活表
      VM_BREAK();
    }
    VM_CASE(JMPT) {
      chk_def(vm, R(i_a(inst)));
      if (pyl_truthy(vm, R(i_a(inst)))) pc += i_sbx(inst);
      keep_trim(vm);  // 指令边界：截断保活表
      VM_BREAK();
    }

    VM_CASE(GETITER) {
      chk_def(vm, R(i_b(inst)));
      pyl_getiter(vm, base[i_b(inst)], i_a(inst));  // B 轨 dst
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      VM_BREAK();
    }
    VM_CASE(FORITER) {  // 编码约定：iABC {A=迭代器, B=取值寄存器}；后随一条 JMP exit
      // v0.12 cProfile：回边采样（无分配热循环 gc_check 不达——回边是唯一安全点；
      // prof 空时一次可预测分支，纯 C++ 无 GC/无重入）
      if (vm.prof) prof_sample(vm);
      Value out;
      uint32_t _b = i_b(inst);
      // 批次3a（2026-11-28）range 数值快路径：Iter{src=T_RANGE} 免 pyl_iternext 调用链
      // 直取。值判据与 iter_builtin_next 同数学（value=start+pos*step 128 位算，
      // 越过 stop 即耗尽）；int48 界内 v_int48 免装箱零分配（无 GC 点——R() 直写安全）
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
                R(_b) = v_int48(iv);  // 免装箱（无 GC 点——R() 直写安全）
              } else {
                // 罕见越界：pyl_int 分配可搬栈——恒稳写（R(_b)=pyl_int(...) 在 C++17
                // 右先左后序下 lhs 经陈旧 base，REBASE 审计同型陷阱）
                vm.co->ci->base[_b] = pyl_int(vm, iv);
                // pyl_int 入了保活表：值已在栈寄存器（栈即根），边界前截断——与下方通用
                // 出口同律。漏这一句 release 档只是多留一项到下次截断，apicheck 档则违反
                // 指令边界不变式 keep_n==keep_mark（批次3a 存量；套件 461 big_val 段实锤）
                keep_trim(vm);
              }
              it->pos += 1;
              pc += 1;
              VM_BREAK();
            }
            // 耗尽：落入下方通用路径（保持单一出口——JMP exit 协议不变）
          }
        }
      }
      // 批次5D：纯脚本生成器内联 resume——免嵌套调度循环 + setjmp/longjmp（每元素一次）
      {
        Value itv = R(i_a(inst));
        if (v_is_ptr(itv) && v_ptr(itv)->tt == T_COROUTINE) {
          Coroutine* g = (Coroutine*)v_ptr(itv);
          InlineResume* ir = nullptr;
          if (inl_resume_begin(vm, g, pc, _b, &ir)) {
            pc = g->pc;  // 从挂起点续跑（VM_BREAK 的 SYNC 重取 ci/base/proto 为生成器帧）
            VM_BREAK();
          }
        }
      }
      if (pyl_iternext(vm, R(i_a(inst)), &out, _b)) {  // B 轨 dst：命中写 out（shrink 轮实踩位）
        pc += 1;  // 有值：跳过随后的 JMP，进入循环体
      }
      keep_trim(vm);  // 指令边界：截断保活表（2026-11-25）
      VM_BREAK();  // 耗尽：落入下一条 JMP（exit）
    }

    VM_CASE(FORPREP) {  // iAsBx {A=源槽 sBx=空循环出口偏移}——批次5C-C3 range 寄存器化
      // 数值模式：源 T_RANGE → R[A..A+2] 落 cur/stop/step（int48 免装箱，越界 pyl_int 恒稳写），
      // 空循环（step>0 ? start>=stop : start<=stop，判据与 FORITER range 快路径同数学）
      // → pc += sBx 直达出口。通用模式：pyl_getiter 物化 Iter 入 R[A]（B 轨 dst）——
      // range 重绑 / 自定义 __iter__ / 列表·字符串等一律照旧，正确性由此保住
      uint32_t _a = i_a(inst);
      Value srcv = R(_a);
      chk_def(vm, srcv);
      if (v_is_ptr(srcv) && v_ptr(srcv)->tt == T_RANGE) {
        Range* r = (Range*)v_ptr(srcv);
        if (r->step > 0 ? r->start >= r->stop : r->start <= r->stop) {
          pc += i_sbx(inst);  // 空循环：直达出口
          keep_trim(vm); VM_BREAK();
        }
        // 三状态槽写回：pyl_int 可分配可搬栈——一律经 ci->base 恒稳写（FORITER 越界同律）
        int64_t vs[3] = {r->start, r->stop, r->step};
        for (int i = 0; i < 3; i++)
          vm.co->ci->base[_a + i] = i_fits48(vs[i]) ? v_int48(vs[i]) : pyl_int(vm, vs[i]);
        keep_trim(vm); VM_BREAK();
      }
      pyl_getiter(vm, srcv, _a);  // B 轨 dst
      keep_trim(vm);
      VM_BREAK();
    }
    VM_CASE(FORLOOP) {  // iABC {A=状态块 B=循环变量槽}——批次5C-C3；后随一条 JMP exit
      // （skip-next：有值 pc+=1 进循环体，耗尽落入该 JMP——FORITER 同协议）
      if (vm.prof) prof_sample(vm);  // 回边采样（FORITER 同律：热循环唯一安全点）
      uint32_t _a = i_a(inst), _b = i_b(inst);
      Value itv = R(_a);
      // 模式判据：cur 为 int48 / Int64 箱 ⟺ 数值模式（FORPREP 数值形态落定；pyl_getiter
      // 产物恒非数值——iter(int) 在其层已 TypeError，实例/惰性迭代器等均非数值位型）。
      // 🔴不得判 T_ITER：pyl_getiter 对带 __next__ 的实例可原样返回实例本身（冒烟实锤——
      // 误判 T_ITER 会让自定义迭代器静默零圈）
      if (v_is_int(itv) || (v_is_ptr(itv) && v_ptr(itv)->tt == T_INT64)) {
        // 数值模式：R[A]=cur R[A+1]=stop R[A+2]=step（FORPREP 落定）
        Value stopv = R(_a + 1), stepv = R(_a + 2);
        if (v_is_int(itv) && v_is_int(stopv) && v_is_int(stepv)) {
          int64_t cur = v_int(itv), stop = v_int(stopv), step = v_int(stepv);
          if (step > 0 ? cur >= stop : cur <= stop) { keep_trim(vm); VM_BREAK(); }  // 耗尽：落 JMP exit
          R(_b) = itv;  // 循环变量 = cur 原值（位型搬运；先于下行 pyl_int，无搬栈风险）
          // cur/step 均在 int48 域（|v| < 2^47）——int64 直加恒不溢出，免 __int128
          int64_t niv = cur + step;
          if (i_fits48(niv)) R(_a) = v_int48(niv);  // 快路径无 GC 点（纯 R() 写）——keep_trim 免（FORITER 快路径同律）
          else vm.co->ci->base[_a] = pyl_int(vm, niv);  // 升箱恒稳写（可搬栈——FORITER 越界同律）
          pc += 1;  // 有值：跳过随后的 JMP（exit）
          VM_BREAK();
        }
        // 箱化慢路径（cur/stop/step 任一 Int64 箱）：v_as_int64 读，比较步进同上。
        // FORPREP 只落 int48/Int64，v_as_int64 失败=状态损坏（不可达）——防御按耗尽退出
        int64_t cur, stop, step;
        if (v_as_int64(vm, itv, &cur) && v_as_int64(vm, R(_a + 1), &stop) &&
            v_as_int64(vm, R(_a + 2), &step)) {
          if (step > 0 ? cur >= stop : cur <= stop) { keep_trim(vm); VM_BREAK(); }
          vm.co->ci->base[_b] = itv;
          __int128 nc = (__int128)cur + (__int128)step;
          if (step > 0 ? nc >= (__int128)stop : nc <= (__int128)stop) {
            // 下一轮必耗尽（含 nc 越 INT64_MAX/INT64_MIN 的回绕边界）：直接置 cur=stop，免溢出与多余装箱
            vm.co->ci->base[_a] = vm.co->ci->base[_a + 1];
          } else {
            int64_t niv = (int64_t)nc;  // 数学保证 INT64_MIN < nc < INT64_MAX
            vm.co->ci->base[_a] = i_fits48(niv) ? v_int48(niv) : pyl_int(vm, niv);  // 恒稳写
          }
          pc += 1;
          keep_trim(vm);
          VM_BREAK();
        }
        keep_trim(vm);  // 防御：状态损坏按耗尽退出（pc 不动 → 落入 JMP exit）
        VM_BREAK();
      }
      // 通用模式：R[A] = FORPREP 物化的迭代器（T_ITER / 实例 / 惰性迭代器等——
      // pyl_iternext 按位型内部分派，与旧 FORITER 完全同律）
      {
        // 批次5D：纯脚本生成器内联 resume（同 FORITER 分支）
        if (v_is_ptr(itv) && v_ptr(itv)->tt == T_COROUTINE) {
          Coroutine* g = (Coroutine*)v_ptr(itv);
          InlineResume* ir = nullptr;
          if (inl_resume_begin(vm, g, pc, _b, &ir)) {
            pc = g->pc;  // 从挂起点续跑（VM_BREAK 的 SYNC 重取 ci/base/proto）
            VM_BREAK();
          }
        }
      }
      Value out = VAL_NONE;
      if (pyl_iternext(vm, itv, &out, _b)) {  // B 轨 dst：命中写 out（shrink 轮实踩位）
        pc += 1;  // 有值：跳过随后的 JMP（exit）
      }
      keep_trim(vm);
      VM_BREAK();  // 耗尽：落入下一条 JMP（exit）
    }

    VM_CASE(RAISE) {
      Value v = R(i_a(inst));
      chk_def(vm, v);
      if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        if (i_k(inst)) {  // raise A from B（v0.13）：cause 链 + 抑制位（from None → 仅抑制）
          Value cause = R(i_b(inst));
          if (!v_is_none(cause)) exc_link(vm, v, "__cause__", cause);
          exc_link(vm, v, "__suppress_context__", VAL_TRUE);
        }
        pyl_throw(vm, v);  // 隐式 __context__ 在 pyl_throw 单咽喉挂接
      }
      if (v_is_ptr(v) && v_ptr(v)->tt == T_TYPE) {
        // 🔴局部名不得叫 inst——会遮蔽指令变量致 i_k/i_b 读 Value 位（本轮实踩）；
        // cause 先取操作数：pyl_call 重入可 realloc 平移协程栈——cached base 失效
        Value cause = i_k(inst) ? R(i_b(inst)) : VAL_NONE;
        Value exc_inst = pyl_call(vm, v, nullptr, 0);
        if (i_k(inst)) {
          // exc_inst 是 pyl_call 产物（仅存 C 局部）：到 pyl_throw 首行把它存进 vm.err
          //（根）之间只有分配——exc_link 走 dict_set_str、不跑用户代码——没有 GC 点，
          // 无需 pin（2026-11-25；原"链接期 pin 且不摘"随之退役）
          if (!v_is_none(cause)) exc_link(vm, exc_inst, "__cause__", cause);
          exc_link(vm, exc_inst, "__suppress_context__", VAL_TRUE);
        }
        pyl_throw(vm, exc_inst);
      }
      pyl_error(vm, EXC_TYPE, "exceptions must derive from BaseException");
    }
    VM_CASE(RERAISE) pyl_throw(vm, R(i_a(inst)));

    VM_CASE(YIELD) {
      Coroutine* co = vm.co;
      if (vm.resume_top && vm.native_depth > vm.resume_top->native_depth)
        pyl_error(vm, EXC_RUNTIME, "cannot yield across a native call boundary");
      co->pc = pc;
      co->ci = ci;
      co->status = CO_SUSPENDED;
      // 【2026-11-22 结构化退役】gc_suspend_touch 删除：永续重扫下龄/色不再门控
      // 挂起协程栈的重扫（gc_mark_roots 结构规则，Lua grayagain 同型）
      co->yield_value = R(i_a(inst));
      gc_barrier(vm, (GCObject*)co, co->yield_value);  // OLD 挂起协程持幼年值（v0.10）
      co->err_flag = 0;
      // 批次5D：内联 resume——不 longjmp，原地切回调用方帧继续同一调度循环
      if (vm.inl_top && vm.inl_top->gen == co && vm.resume_top == &vm.inl_top->rf) {
        InlineResume* ir = vm.inl_top;
        Value yv = co->yield_value;
        co->yield_value = VAL_NONE;  // 交棒：值由调用方帧持有（先取后清，见 inl_resume_end）
        inl_resume_end(vm, ir, true, yv);
        ci = vm.co->ci;  // 调用方帧（原 FORITER/FORLOOP 所在 ci）
        base = ci->base;
        proto = ci->proto;
        pc = ir->caller_pc + 1;  // 命中：跳过紧随的 JMP，进入循环体
        VM_BREAK();
      }
      Coroutine* caller = co->prev;
      caller->status = CO_RUNNING;
      vm.co = caller;
      vm.recover = saved_recover;  // 本 execute 帧即将被 rf.jb 弹出（局部 saved，勿用会被嵌套覆盖的全局槽）
      longjmp(vm.resume_top->jb, 1);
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
  }  // for
#undef R
#undef SYNC
#undef VM_DISPATCH
#undef VM_CASE
#undef VM_BREAK
}

// ============================================================
// 通用调用入口
// ============================================================
// 保活表层水位（内存管理 §5.7）：进入一次 pylV_execute 之前 enter——这次调度的每条指令在写回
// 寄存器之后把表截到 keep_mark（keep_trim / gc_check_tail）。纯宿主层进来的实例（下面既没有别的
// 调度循环、也没有 native 调用在跑）取 0，并把宿主层入表的项就地放掉：保活表不为宿主层服务
//（宿主在脚本调用之外持有的值靠 hold / release 或显式守卫），否则"宿主建对象 → 调脚本"的循环
// 会让表无限增长。这些项本来就只保活到第一条会截断的指令，提前到入口，不变式"每条指令开始与
// 结束时表长等于本层水位"就从第一条指令起成立。其余取当前表长：调进来的 native 已入表的对象
// 不会被内层指令边界放掉。返回后 restore。不做 RAII：生成器经 YIELD 的 longjmp 退出
// pylV_execute，析构不会跑——pyl_resume 把保存值放进 ResumeFrame，在落点处手工 restore
static inline void keep_layer_enter(VM& vm) {
  if (!(vm.exec_depth || vm.host_calls)) vm.keep_n = 0;  // 纯宿主层
  vm.keep_mark = vm.keep_n;
  vm.exec_depth++;
}
static inline void keep_layer_restore(VM& vm, uint32_t mark0, uint32_t depth0) {
  vm.exec_depth = depth0;
  vm.keep_mark = mark0;
}
// 返回值收养：脚本回到 native（或宿主）手里的指针值入保活表——它可能只存在于调用方的 C 局部
static inline Value keep_adopt(VM& vm, Value v) {
  if (v_is_ptr(v)) gc_keep_push(vm, v_ptr(v));
  return v;
}

Value pyl_call(VM& vm, Value f, Value* args, uint32_t nargs) {
  return pyl_call_kw(vm, f, args, nargs, nullptr);
}

Value pyl_call_kw(VM& vm, Value f, Value* args, uint32_t nargs, Dict* kw) {
  Coroutine* co = vm.co;
  uint32_t top = co->stack_top;
  // 「传不钉」契约（2026-11-25）：从进入本函数到下方 stack_raise_top 之间不得有任何
  // 重入（脚本执行/GC）——f 与全部实参在那之后才成根。调用方据此不必为"只作为实参
  // 传出"的值设 pin。静态执法 R18（trav_check）；动态面：APICHECK 档取重入序号快照、
  // 压栈后断言未变。改本函数前序时保持这条：压栈之前只许调 stack_grow
#ifdef PYLUA_APICHECK
  uint32_t reentry_seq0 = vm.reentry_seq;
#endif
  // ⚠️-5 修复（2026-11-22 审计）：实参可别名本协程栈内区间（precall T_TYPE/
  // TAILCALL 传 co->stack+fi+1）——grow 先行搬迁后 args 指旧块即悬挂读；随 delta 校正
  Value* old_blk = (args && args >= co->stack && args + nargs <= co->stack + co->stacksize)
                       ? co->stack : nullptr;
  stack_grow(vm, co, top + nargs + 2 + 64);
  if (old_blk) args += (co->stack - old_blk);
  co->stack[top] = f;
  for (uint32_t i = 0; i < nargs; i++) co->stack[top + 1 + i] = args[i];
  stack_raise_top(co, top + 1 + nargs, top + 1 + nargs);  // P0：func+args 已全写——纯抬升
#ifdef PYLUA_APICHECK
  if (vm.reentry_seq != reentry_seq0) {  // 传不钉契约：实参成根之前不得有任何重入
    fprintf(stderr, "[apicheck] pyl_call_kw: 实参成根之前发生重入（违反传不钉契约）\n");
    abort();
  }
#endif
  CallInfo* entry = co->ci;
  Value r;
  // 纯宿主层的调用（下面没有调度循环在跑）：precall 可能直接跑 native（T_NATIVE / 用户类
  // 构造 / __call__）。记一笔 host_calls，回收入口据此知道"有 native 帧在跑"而不清保活表
  //（见 VM::keep 注释）。precall 返回即恢复到入口值——每次正常返回都把内层可能因 longjmp
  // 漏掉的计数一并复原，漏计最多活到外层调用返回；整个 pyl_call_kw 被 longjmp 穿过时由
  // pcall_land 按快照恢复
  uint32_t host_calls0 = vm.host_calls;
  if (vm.exec_depth == 0) vm.host_calls = host_calls0 + 1;
  int pr = precall(vm, top, nargs, kw);
  vm.host_calls = host_calls0;
  if (pr == PRE_PY_FRAME) {
    vm.native_depth++;
    // 保活表层水位：见上方 keep_layer_enter
    uint32_t saved_mark = vm.keep_mark, saved_depth = vm.exec_depth;
    keep_layer_enter(vm);
    r = pylV_execute(vm, co->ci->proto->code, entry);
    keep_layer_restore(vm, saved_mark, saved_depth);
    vm.native_depth--;
  } else {
    r = co->stack[top];
  }
  // 脚本帧的 RETURN 把返回值暂居在 *done->func——正是这一格，而此时栈顶已退到这里（2026-11-25
  // APICHECK 实跑抓到）：读完就清，否则这个残值留在活窗之上，下一次参数更少的调用经
  // stack_raise_top 把清水位压到它之下时，它就暴露在"恒为 NONE"的死区里（下面的 shrink 在
  // 栈顶没变时什么都不清）
  if (co->stack_top == top) co->stack[top] = VAL_NONE;
  stack_shrink_top(co, top);
  if (vm.err_pending) pyl_throw(vm, vm.err);  // 上抛到外层
  return keep_adopt(vm, r);  // 返回值收养
}

// 落点收口（2026-11-26 从 pcall_land 抽出，pyl_pcall / pyl_pcall_native 与宿主侧保护帧共用）：
// 抛错 longjmp 回到 setjmp 之后调本函数——GcPause 作废、StrBuf 清理、recover 与 host_calls 按
// 快照复原、弹掉本层之下全部半压帧、收缩栈顶。不消费 vm.err（调用方自取）。冷路径不内联；
// 快照由调用帧读取 volatile 后按值传入
__attribute__((noinline)) void pyl_land_recover(VM& vm, jmp_buf* jb, jmp_buf* saved,
                                                Coroutine* entry_co, CallInfo* entry_ci,
                                                uint32_t entry_top, uint32_t host_calls0,
                                                uint32_t pause_depth0) {
  // 本层之下被 longjmp 抛弃的帧里来不及析构的 GcPause 一并作废（禁 GC 计数恢复到进入时的值）
  pyl_gc_pause_land(vm, pause_depth0);
  pyl_sb_cleanup(vm, jb);  // P1-2：本层登记的半成品 StrBuf（native 域 sb 场景）
  vm.recover = saved;
  vm.host_calls = host_calls0;  // 纯宿主层的 native 调用计数按快照复原（longjmp 会跳过 pyl_call_kw 的恢复）
  if (vm.co == entry_co) {  // 防御：协程切换病理下不动（resume 侧自管）
    Coroutine* co = vm.co;
    while (co->ci != entry_ci && co->ci != &co->base_ci) {  // 弹全部半压帧（unwind 同型）
      CallInfo* bad = co->ci;
      close_upvals_from(vm, bad->base);
      co->ci = bad->prev;
      co->ci->next = nullptr;
      ci_free(vm, bad);
    }
    stack_shrink_top(co, entry_top);
  }
}

// pcall 落点恢复（pyl_pcall / pyl_pcall_native 共用）：抛错 longjmp 回到 setjmp 之后
// 调本函数。冷路径不内联；volatile 快照由调用帧读取后按值传入
__attribute__((noinline)) static int pcall_land(VM& vm, jmp_buf* jb, jmp_buf* saved,
                                                Coroutine* entry_co, CallInfo* entry_ci,
                                                uint32_t entry_top, Value* out,
                                                uint32_t host_calls0, uint32_t pause_depth0) {
  pyl_land_recover(vm, jb, saved, entry_co, entry_ci, entry_top, host_calls0, pause_depth0);
  *out = vm.err;
  vm.err_pending = 0;  // 错误已被本层消费，防止残留污染后续调用
  pyl_gc_pause_exit_check(vm, pause_depth0, "pyl_pcall");
  return 1;
}

int pyl_pcall(VM& vm, Value f, Value* args, uint32_t nargs, Value* out) {
  jmp_buf jb;
  jmp_buf* volatile saved = vm.recover;
  // F1（2026-11-23 NTH 收口轮）快照：precall/push_pyframe 的 bind_args 抛错窗
  //（缺参/坏 kw/默认值 thunk）未经 execute unwind 直接落本帧——半压帧与抬高的
  // 水位残留（后续 VM_BREAK 按残留帧的寄存器窗执行调用方字节卡；CallInfo 累积
  // 泄漏，宿主 try_call 实参不匹配循环每轮加一层）。照 pyl_resume 首启接管先例弹帧
  Coroutine* volatile entry_co = vm.co;
  CallInfo* volatile entry_ci = vm.co->ci;
  uint32_t volatile entry_top = vm.co->stack_top;
  uint32_t volatile host_calls0 = vm.host_calls;
  uint32_t volatile pause_depth0 = vm.pause_n;  // GcPause 登记栈水位
  if (setjmp(jb)) return pcall_land(vm, &jb, saved, entry_co, entry_ci, entry_top, out, host_calls0,
                                    pause_depth0);
  vm.recover = &jb;
  *out = pyl_call_kw(vm, f, args, nargs, nullptr);
  vm.recover = saved;
  vm.err_pending = 0;
  pyl_gc_pause_exit_check(vm, pause_depth0, "pyl_pcall");
  return 0;
}

// 原生保护调用（2026-11-25）：在 pyl_pcall 同款落点下运行一段原生序列 fn(vm, ud)——
// 供"没有脚本可调对象、但整段都可能抛"的场合（threads worker 子 VM 引导：模块装载、
// 实参构造、调 __th_main、异常转文本）。协议同 pyl_pcall：fn 内抛错（分配失败 / 脚本
// 异常上抛）被本层接住，*out=异常值并返回 1；正常走完返回 0（*out 不写，产物经 ud 交回）。
// 半压帧弹除 / 水位回退 / StrBuf 清理同 pyl_pcall
int pyl_pcall_native(VM& vm, void (*fn)(VM&, void*), void* ud, Value* out) {
  jmp_buf jb;
  jmp_buf* volatile saved = vm.recover;
  Coroutine* volatile entry_co = vm.co;
  CallInfo* volatile entry_ci = vm.co->ci;
  uint32_t volatile entry_top = vm.co->stack_top;
  uint32_t volatile host_calls0 = vm.host_calls;
  uint32_t volatile pause_depth0 = vm.pause_n;  // GcPause 登记栈水位
  if (setjmp(jb)) return pcall_land(vm, &jb, saved, entry_co, entry_ci, entry_top, out, host_calls0,
                                    pause_depth0);
  vm.recover = &jb;
  vm.host_calls++;  // fn 是一段原生代码：按 native 帧对待——它建的对象在保活表里不被纯宿主层清表放掉
  fn(vm, ud);
  vm.host_calls = host_calls0;
  vm.recover = saved;
  vm.err_pending = 0;
  pyl_gc_pause_exit_check(vm, pause_depth0, "pyl_pcall_native");
  return 0;
}

// ============================================================
// 协程 / 生成器
// ============================================================
// _tmp 版本（2026-11-25）：对象建成后由 gc_track_coroutine 挂进协程弱枚举
// （co_roots 2026-11-28 回收轮起不再标活成员——枚举给重扫/摘除用，活性交可达性），
// 其间没有 GC 点，不必再入保活表——调度循环与 precall 的生成器分支用它
Coroutine* pyl_new_coroutine_tmp(VM& vm, Value func, List* args) {
  Coroutine* co = (Coroutine*)gc_alloc_tmp(vm, T_COROUTINE, sizeof(Coroutine));
  // 半建窗防御（2026-11-24 u32str 轮，分配失败注入扫描实锤）：gc_alloc 不清零——下方
  // 初栈分配失败即 longjmp 抛出，对象已在 GC 链上而 base_ci 链指针/值字段全是垃圾；
  // 此前注释称"交 GC 回收"，实际回收/遍历路径读 base_ci.next 即解引用垃圾（关停期
  // gc_free_coroutine 访问违例）。先整体清零：栈空、链空、值位非指针（trav 忽略）→ 可安全回收
  memset((char*)co + sizeof(GCObject), 0, sizeof(Coroutine) - sizeof(GCObject));
  co->stacksize = 64;
  co->stack = (Value*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, 64 * sizeof(Value));
  // 判空修复（2026-11-23）：初栈分配失败即填充循环=空指针写（对齐 vm_create
  // fail-fast；gc_alloc 已成活的 co 交 GC 回收）——2026-11-24 改抛预置单例
  if (!co->stack) pyl_throw_oom(vm, 64 * sizeof(Value));
  for (uint32_t i = 0; i < 64; i++) co->stack[i] = VAL_NONE;  // P0：初栈 nil 填充——未初始化 malloc 禁入可抬升区（洞①根治）
  co->stack_top = 0;
  co->dead_wm = 64;  // 初栈全 NONE——清水位满格（[wm, stacksize) 恒 VAL_NONE）
  co->base_ci = CallInfo{};
  co->ci = &co->base_ci;
  co->pc = nullptr;
  co->status = CO_NEW;
  co->gen_func = func;
  co->gen_args = args;
  co->prev = nullptr;
  co->resume_arg = VAL_NONE;
  co->yield_value = VAL_NONE;
  co->pending_exc = VAL_NONE;
  co->err_flag = 0;
  gc_track_coroutine(vm, (GCObject*)co);  // v0.12 P1-4：协程根链登记（sweep 释放摘除）
  return co;
}
Coroutine* pyl_new_coroutine(VM& vm, Value func, List* args) {
  Coroutine* co = pyl_new_coroutine_tmp(vm, func, args);
  gc_keep_push(vm, (GCObject*)co);  // 同名函数创建即入保活表（内存管理 §5.7）
  return co;
}

// 生成器/协程死亡出口公共体（pyl_resume 四处：未启动 throw 注入 / 首帧 bind_args
// 错误 / 未捕获错误传播 / 正常耗尽）：置 DEAD、值挂 barrier、切回恢复者、死亡即清
// 三连、收养值返回。err=true 走错误路径（err_flag=1、errored 复位、*errored=true）
static Value co_die_exit(VM& vm, Coroutine* co, Coroutine* caller, ResumeFrame* prev,
                         Value val, bool err, bool* errored) {
  co->status = CO_DEAD;
  co->yield_value = val;
  gc_barrier(vm, (GCObject*)co, val);
  co->err_flag = err ? 1 : 0;
  if (err) vm.err_pending = 0;
  vm.co = caller;
  vm.co->status = CO_RUNNING;
  vm.resume_top = prev;
  *errored = err;
  // 死亡即清（2026-11-28 协程回收轮·提交1）：收养后返回值只活在调用方——被引用的
  // 死生成器不再钉住返回值可达图；pending_exc/resume_arg 同清（死后无读点，已核实）
  Value r = keep_adopt(vm, co->yield_value);
  co->yield_value = VAL_NONE;
  co->pending_exc = VAL_NONE;
  co->resume_arg = VAL_NONE;
  return r;
}

Value pyl_resume(VM& vm, Coroutine* co, Value arg, bool* errored) {
  // 「传不钉」契约（2026-11-25）：到下方 `co->resume_arg = arg` 之前不得有任何重入
  //（arg 写入协程字段才成根——gc_trav_coroutine 扫它）。此前只许 pyl_error / pyl_make_exc
  //（零重入）；静态执法 R18，动态面 APICHECK 断言
#ifdef PYLUA_APICHECK
  uint32_t reentry_seq0 = vm.reentry_seq;
#endif
  if (co->status == CO_RUNNING)
    pyl_error(vm, EXC_VALUE, "generator already executing");
  // P0（2026-11-28 全量审查）：CO_NORMAL = 该协程正 resume 别的协程、自身挂在其恢复链上
  //（vm.co 被切走时置 CO_NORMAL）。此刻再 resume 它 = 重入活跃执行上下文：prev 被覆盖断链、
  // 未 yield 过的协程 pc==nullptr 重放首启分支即空指针解引用（6 行交叉生成器 0xc0000005）。
  // CPython 同场景 ValueError: generator already executing（gen_send_ex 查 running 态）
  if (co->status == CO_NORMAL)
    pyl_error(vm, EXC_VALUE, "generator already executing");
  if (co->status == CO_DEAD) {
    *errored = true;
    return pyl_make_exc(vm, EXC_STOPITER, "");
  }
  // 【2026-11-22 结构化退役】gc_resume_touch 删除：去龄失去意义（龄不再门控重扫），
  // 增量窗口重灰由 atomic 根重扫覆盖（gc_mark_roots 永续重扫结构规则）
  ResumeFrame rf;
  rf.prev = vm.resume_top;
  rf.native_depth = vm.native_depth;
  rf.co = co;
  rf.caller = vm.co;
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
  gc_barrier(vm, (GCObject*)co, arg);  // OLD 协程收幼年 send 值（v0.10）
  rf.keep_mark0 = vm.keep_mark;  // 保活表层水位：setjmp 之前写好，YIELD 落点据此恢复
  rf.exec_depth0 = vm.exec_depth;

  if (setjmp(rf.jb)) {  // YIELD 已切回调用方
    keep_layer_restore(vm, rf.keep_mark0, rf.exec_depth0);  // 生成器经 longjmp 退出，不走正常返回
    vm.resume_top = rf.prev;
    *errored = co->err_flag != 0;
    return keep_adopt(vm, co->yield_value);  // 返回值收养
  }

  // throw/close 注入：恢复点即异常点（execute 入口的 err_pending 检查接管）
  if (co->pending_exc != VAL_NONE) {
    vm.err = co->pending_exc;
    vm.err_pending = 1;
    co->pending_exc = VAL_NONE;
  }

  Value r;
  if (co->gen_func != VAL_NONE) {  // 惰性首帧
    if (vm.err_pending) {
      // 未启动生成器收到 throw()：直接置 DEAD 并回传注入异常，不进入 push_pyframe/bind_args
      //（避免在 err_pending==1 时执行默认值 thunk 或进入生成器首帧）
      co->gen_func = VAL_NONE;
      co->gen_args = nullptr;
      stack_shrink_top(co, 0);
      return co_die_exit(vm, co, rf.caller, rf.prev, vm.err, true, errored);
    }
    // 【审计 P0 2026-11-22】首启 bind_args 错误窗口接管：此刻 vm.co 已切到本协程、
    // rf 已压栈，pyl_error（缺参/坏 kw/默认值 thunk 抛）若落**恢复者** recover，
    // unwind 会按生成器的 ci 链走到 base_ci.prev==nullptr 空写（确定性段错误，
    // 4 行脚本复现），且 vm.resume_top 悬挂。本地 setjmp 接管：弹半压帧 → 与
    // err_pending 同型的死亡传播路径（Lua lua_resume 对 precall 期错误置协程
    // DEAD、状态码返回恢复者，同型）
    // 2026-11-25（审核报告"致命 7"）：整段上提到 stack_grow **之前**。首启的 stack_grow 必然
    // 分配（need ≥ 66 > 初栈 64），OOM 抛向调用方 recover 时 vm.co 已是本协程——同样的
    // 空指针解引用与悬挂（分配失败注入复现：落点在 unwind_find）
    jmp_buf jb;
    jmp_buf* volatile saved_recover0 = vm.recover;
    uint32_t volatile host_calls0 = vm.host_calls;
    uint32_t pause_depth0 = vm.pause_n;  // GcPause 登记栈水位（setjmp 之后不再改）
    vm.recover = &jb;
    if (setjmp(jb)) {
      pyl_sb_cleanup(vm, &jb);  // 以本 jmp_buf 为 owner 登记的 StrBuf 一并作废（与 pylV_execute 落点同序）
      pyl_gc_pause_land(vm, pause_depth0);  // 默认值 thunk 里被抛弃的 GcPause 一并作废
      vm.recover = saved_recover0;
      vm.host_calls = host_calls0;  // 纯宿主层首启 bind_args 抛错时复原 host_calls
      CallInfo* bad = co->ci;  // 半压帧弹出（unwind 同型：upval 关闭+水位收缩+回收）
      if (bad != &co->base_ci) {
        close_upvals_from(vm, bad->base);
        co->ci = bad->prev;
        co->ci->next = nullptr;
        stack_shrink_top(co, (uint32_t)(bad->func - co->stack));
        ci_free(vm, bad);
      }
      // 首帧出错在进入调度之前，层水位没切过，不用恢复
      return co_die_exit(vm, co, rf.caller, rf.prev, vm.err, true, errored);
    }
    List* la = co->gen_args;
    uint32_t n = la ? la->size : 0;
    stack_grow(vm, co, n + 2 + 64);
    co->stack[0] = co->gen_func;
    for (uint32_t i = 0; i < n; i++) co->stack[1 + i] = la->items[i];
    // v0.11 修 async kw 丢弃：kw 曾由 precall 暂驻 [1+n]（栈即根），首帧取出
    // 进 bind_args 前移存到 co->yield_value 保活（防止默认值 thunk 触发 GC 回收 kw），
    // push_pyframe 完成后再清回 VAL_NONE（不滞留根集）
    Dict* kw = nullptr;
    if (co->stack_top == 2 + n && v_is_ptr(co->stack[1 + n]) &&
        v_ptr(co->stack[1 + n])->tt == T_DICT) {
      kw = (Dict*)v_ptr(co->stack[1 + n]);
      co->yield_value = co->stack[1 + n];
      gc_barrier(vm, (GCObject*)co, co->yield_value);
      co->stack[1 + n] = VAL_NONE;
    }
    stack_shrink_top(co, 1 + n);  // P0：收缩清残留（kw 槽 [1+n] 摘除后的死区）
    Function* fn = (Function*)v_ptr(co->gen_func);
    co->gen_func = VAL_NONE;
    co->gen_args = nullptr;
    push_pyframe(vm, 0, fn, n, kw);
    co->yield_value = VAL_NONE;
    vm.recover = saved_recover0;
    keep_layer_enter(vm);  // 保活表层水位（见 keep_layer_enter）
    r = pylV_execute(vm, co->ci->proto->code, &co->base_ci);
    keep_layer_restore(vm, rf.keep_mark0, rf.exec_depth0);
  } else {
    keep_layer_enter(vm);
    r = pylV_execute(vm, co->pc, &co->base_ci);
    keep_layer_restore(vm, rf.keep_mark0, rf.exec_depth0);
  }
  if (vm.err_pending)  // 未捕获错误经生成器边界向恢复者传播
    return co_die_exit(vm, co, rf.caller, rf.prev, vm.err, true, errored);
  // 正常 return：生成器耗尽（返回值已由收养方持有，死生成器不再钉住可达图）
  return co_die_exit(vm, co, rf.caller, rf.prev, r, false, errored);
}

// ============================================================
// 顶层运行
// ============================================================
// raise-from（v0.13）：链式回溯——旧段（cause/context）先打、终段最后（CPython
// 同序）；cause 存在走 cause 分隔句，否则未抑制的 context 走 During handling 句。
// 旧段 frames 用捕获时 __traceback__ 快照（Str 无终止符——fwrite 按长度），
// 终段用 vm.tb 现场（调用方已补 NUL）。环防护（next==exc）+ 深度上限 16。
static void print_exc_chain(VM& vm, Value exc, const char* final_frames, int depth) {
  PinGuard pe(vm, exc);  // 跨递归打印 cause/context 与 pyl_strvalue(__str__) 保活 exc
  Instance* in = v_is_ptr(exc) && v_ptr(exc)->tt == T_INSTANCE ? (Instance*)v_ptr(exc)
                                                               : nullptr;
  // 预置 OOM 单例（2026-11-24）：直接打固定文案——下方 pyl_str_c/dict_get 会分配、
  // pyl_strvalue 会执行异常类的 __str__（脚本），硬 OOM 下均可能再抛（顶层无 recover
  // =致命锚）。字节数取 vm.oom_size 直出
  if (v_is_ptr(vm.mem_err) && exc == vm.mem_err) {
    fprintf(vm.errout, "Traceback (most recent call last):\n");
    if (final_frames) fputs(final_frames, vm.errout);
    fprintf(vm.errout, "MemoryError: out of memory (%llu bytes)\n",
            (unsigned long long)vm.oom_size);
    return;
  }
  Value next = VAL_NONE;
  const char* sep = nullptr;
  if (in && in->attrs) {
    Value cause = VAL_NONE, ctx = VAL_NONE, sup = VAL_FALSE;
    dict_get_str(vm, in->attrs, pyl_str_c(vm, "__cause__"), &cause);
    dict_get_str(vm, in->attrs, pyl_str_c(vm, "__context__"), &ctx);
    dict_get_str(vm, in->attrs, pyl_str_c(vm, "__suppress_context__"), &sup);
    if (cause != VAL_NONE && cause != exc) {
      next = cause;
      sep = "The above exception was the direct cause of the following exception:";
    } else if (sup != VAL_TRUE && ctx != VAL_NONE && ctx != exc) {
      next = ctx;
      sep = "During handling of the above exception, another exception occurred:";
    }
  }
  if (next != VAL_NONE && depth < 16) {
    print_exc_chain(vm, next, nullptr, depth + 1);
    fprintf(vm.errout, "\n%s\n\n", sep);
  }
  fprintf(vm.errout, "Traceback (most recent call last):\n");
  if (final_frames) {
    fputs(final_frames, vm.errout);
  } else if (in && in->attrs) {
    Value tbv;
    if (dict_get_str(vm, in->attrs, pyl_str_c(vm, "__traceback__"), &tbv) &&
        v_is_ptr(tbv) && v_ptr(tbv)->tt == T_STR) {
      Str* s = (Str*)v_ptr(tbv);
      fwrite(s->data, 1, s->len, vm.errout);
    }
  }
  Str* msg = pyl_strvalue(vm, exc);
  fprintf(vm.errout, "%s: %s\n", pyl_type_name(vm, exc), msg ? msg->data : "");
}

struct PrintExcArgs { Value exc; const char* frames; };
static void print_exc_guarded(VM& vm, void* ud) {
  PrintExcArgs* a = (PrintExcArgs*)ud;
  print_exc_chain(vm, a->exc, a->frames, 0);
}
static void print_exc_safe(VM& vm, Value exc, const char* frames) {
  PinGuard pe(vm, exc);
  PrintExcArgs pa{exc, frames};
  Value inner_err = VAL_NONE;
  if (pyl_pcall_native(vm, print_exc_guarded, &pa, &inner_err) != 0)
    fprintf(vm.errout, "%s: <exception str() failed>\n", pyl_type_name(vm, exc));
}

int pyl_run_function(VM& vm, Value f) {
  Value out;
  vm.tb.len = 0;   // 空缓冲=新一段输出（StrBuf::need 据此复位不抛错扩容的截断标记）
  if (pyl_pcall(vm, f, nullptr, 0, &out) == 0) return 0;
  // StrBuf 不自带终止符，%s 打印前必须补。vm.tb 为不抛错扩容（2026-11-24）：补 NUL
  // 失败（硬 OOM）=写入被丢弃（len 不推进）——退而覆写末字节，保证已有文本有终止符
  const char* frames = "";
  if (vm.tb.p) {
    uint32_t n = vm.tb.len;
    vm.tb.putc1(vm, '\0');
    if (vm.tb.len == n && n) vm.tb.p[n - 1] = '\0';
    if (vm.tb.len) frames = vm.tb.p;
  }
  print_exc_safe(vm, out, frames);
  return 1;
}

// 宿主 / CLI 层：按顶层未捕获异常的格式打印一个已捕获的异常（无栈帧段）。
// 内部经 pyl_pcall_native 保护，异常类的 __str__ 再抛不会撞致命锚（High-2）
void pyl_print_exc(VM& vm, Value exc) {
  print_exc_safe(vm, exc, "");
}

// 编译并构造模块顶层闭包（env 为模块全局字典）——公共化（runtime.cpp 的
// compile/eval/exec 内建同型复用；eval 族以"同一 Proto 换 env 重建"实现 code 对象
// 的 env 无关性）
Value pyl_make_module_fn(VM& vm, Proto* p, Dict* env) {
  Function* fn = (Function*)gc_alloc(vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue*));
  fn->p = p;
  fn->nupvals = 1;
  fn->defaults = nullptr;
  fn->kw_defaults = nullptr;
  fn->attrs = nullptr;  // 函数属性字典：惰性建
  fn->slots = nullptr;  // 槽位属性覆写：惰性建
  fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
  fn->upvals[0] = nullptr;  // 先清槽：gc_alloc 不清零——半建 fn 被回收扫到时不读垃圾
                           // upvals[0]（gc_trav_function 判空化为第二道防线）
  Upvalue* u = (Upvalue*)gc_alloc(vm, T_UPVAL, sizeof(Upvalue));
  u->closed = v_ptrv(env);
  u->slot = &u->closed;
  u->next_open = nullptr;
  fn->upvals[0] = u;
  return v_ptrv(fn);
}

// 主脚本的模块对象登记进 sys.modules['__main__']（CPython 同；typing 轮阶段 5 顺带补——模块级注解要经
// 模块对象的 __annotations__ 取）。模块的 globals 就是主脚本的全局表，所以 `sys.modules['__main__'].__dict__
// is globals()` 成立。REPL 多次调用沿用同一 env → 同一模块对象；换了 env 就换登记
static void register_main_module(VM& vm, Dict* env) {
  Str* kmain = pyl_str_c(vm, "__main__");
  Value nm = VAL_UNDEF;
  if (!dict_get_str(vm, env, pyl_str_c(vm, "__name__"), &nm) || nm != v_ptrv(kmain))
    return;  // 不是主脚本环境（宿主自带的 env 另有模块名）
  Value cur = VAL_UNDEF;
  if (dict_get_str(vm, vm.modules, kmain, &cur) && v_is_ptr(cur) && v_ptr(cur)->tt == T_MODULE &&
      ((Module*)v_ptr(cur))->globals == env)
    return;
  // 构造到登记之间只有分配——不是 GC 点；字段先清（gc_alloc 不清零，半建对象被回收扫到时不读垃圾）
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  m->name = nullptr;
  m->globals = nullptr;
  m->name = kmain;
  m->globals = env;
  dict_set_str(vm, vm.modules, kmain, v_ptrv(m));  // 登记（m 转 modules 生根）
}

Value pyl_call_string(VM& vm, const char* src, uint32_t len, const char* chunkname) {
  Proto* p = pyl_compile(vm, src, len, chunkname, "__main__");
  if (!p) pyl_error(vm, EXC_VALUE, "compilation failed: %s", chunkname ? chunkname : "<string>");
  // p 与 env 到入闭包（pyl_make_module_fn）之前仅存 C 局部——入作用域（原 OOM 构造窗
  // 的两个句柄退役；compile_roots 已撤）。env 跨下面的脚本调用
  RootScope scope(vm);
  scope.keep(v_ptrv(p));
  Dict* env = pyl_new_dict(vm);
  scope.keep(v_ptrv(env));
  dict_set_str(vm, env, pyl_str_c(vm, "__name__"), v_ptrv(pyl_str_c(vm, "__main__")));
  register_main_module(vm, env);
  return pyl_call(vm, pyl_make_module_fn(vm, p, env), nullptr, 0);
}

// 执行已编译 Proto（.plc 加载路径；env 为 NULL 时新建模块环境）
int pyl_run_proto(VM& vm, Proto* p, Dict* env) {
  RootScope scope(vm);  // 同 pyl_call_string；env 由调用方持有时只钉本函数新建的那份
  scope.keep(v_ptrv(p));
  if (!env) {
    env = pyl_new_dict(vm);
    scope.keep(v_ptrv(env));
    dict_set_str(vm, env, pyl_str_c(vm, "__name__"), v_ptrv(pyl_str_c(vm, "__main__")));
  }
  register_main_module(vm, env);
  return pyl_run_function(vm, pyl_make_module_fn(vm, p, env));
}

// 受保护的顶层运行（traceback + 退出码）；env 版供 REPL 持久化全局
int pyl_run_source_env(VM& vm, const char* src, uint32_t len, const char* chunkname, Dict* env) {
  Proto* p = pyl_compile(vm, src, len, chunkname, "__main__");
  if (!p) return 2;
  RootScope scope(vm);  // 同上（env 为调用方持有，仍跨下面的脚本调用——入作用域）
  scope.keep(v_ptrv(p));
  scope.keep(v_ptrv(env));
  Value have;
  if (!dict_get_str(vm, env, pyl_str_c(vm, "__name__"), &have))
    dict_set_str(vm, env, pyl_str_c(vm, "__name__"), v_ptrv(pyl_str_c(vm, "__main__")));
  register_main_module(vm, env);
  return pyl_run_function(vm, pyl_make_module_fn(vm, p, env));
}

// 受保护的顶层运行（traceback + 退出码）；返回 0 成功
int pyl_run_source(VM& vm, const char* src, uint32_t len, const char* chunkname) {
  Proto* p = pyl_compile(vm, src, len, chunkname, "__main__");
  if (!p) return 2;
  RootScope scope(vm);  // 同上
  scope.keep(v_ptrv(p));
  Dict* env = pyl_new_dict(vm);
  scope.keep(v_ptrv(env));
  dict_set_str(vm, env, pyl_str_c(vm, "__name__"), v_ptrv(pyl_str_c(vm, "__main__")));
  register_main_module(vm, env);
  return pyl_run_function(vm, pyl_make_module_fn(vm, p, env));
}

}  // namespace pyl

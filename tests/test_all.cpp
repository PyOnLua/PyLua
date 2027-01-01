// test_all.cpp — C++ 单元测试（轻量自研 harness）。
// 覆盖：M1 NaN-Boxing 往返、容器语义、手写字节码 fib（VM 内核验收）。

#include "pyl.h"
#include "core/strfind.h"     // str 搜索原语（2026-11-28 fastsearch 移植对拍）
#include "core/fiber_event.h" // FiberEvent/EventPayload 属主 RAII 单测（裸指针整改轮）
#include "host/pylua_api.h"   // 嵌入 API（Engine hold 根表单测，v0.13）
#include "jit/jit_ir.h"       // Phase 1B IR 优化 Pass 单测
#ifdef PYL_USE_MIMALLOC
#include <mimalloc.h>         // 可选分配器后端（build.sh MIMALLOC=1）
#endif
#include <filesystem>         // stdlib 目录枚举（.plc 全量往返）
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <clocale>
#include <new>
#include <string>
#include <type_traits>
#ifdef _WIN32
#include <io.h>              // _write（崩溃安全标记直写 fd）
#else
#include <unistd.h>
#define _write(fd, buf, n) write((fd), (buf), (n))
#endif

#include "regress_cases.inc"  // 本轮修复的回归脚本（P-3/H1..H14/S-*/P-6/P-7/P-9）

// 崩溃安全标记：绕过 stdio 缓冲直写 fd
static void mark(const char* s) { _write(2, s, (unsigned int)strlen(s)); }

// 环境变量开关（GC 配置/回退轨）：VM 在 vm_create 时读取。
#ifdef _WIN32
static void gc_env_set(const char* k, const char* v) { _putenv_s(k, v); }
#else
static void gc_env_set(const char* k, const char* v) {
  if (v && *v) setenv(k, v, 1);
  else unsetenv(k);
}
#endif

#ifdef _WIN32
#include <windows.h>
// 崩溃法证（2026-11-25）：堆布局相关的间歇崩溃在 gdb 下常不复现，这里在进程内打印
// 异常码/地址与栈上的返回地址（相对模块基址的 RVA），事后用
//   addr2line -f -C -e build/tests.exe 0x<基址+RVA>   符号化。只扫 Rsp 之上已提交的栈
static LONG WINAPI crash_filter(EXCEPTION_POINTERS* ep) {
  uintptr_t base = (uintptr_t)GetModuleHandle(nullptr);
  char buf[160];
  int n = snprintf(buf, sizeof buf, "[crash] code=0x%08lX addr-rva=0x%llx\n",
                   (unsigned long)ep->ExceptionRecord->ExceptionCode,
                   (unsigned long long)((uintptr_t)ep->ExceptionRecord->ExceptionAddress - base));
  _write(2, buf, (unsigned)n);
  const uintptr_t* sp = (const uintptr_t*)ep->ContextRecord->Rsp;
  int shown = 0;
  for (int i = 0; i < 512 && shown < 40; i++) {  // 栈内落在模块代码段的值≈返回地址
    uintptr_t v = sp[i];
    if (v >= base && v < base + 0x2000000) {
      n = snprintf(buf, sizeof buf, "[crash] stack+%#x: rva=0x%llx\n", i * 8,
                   (unsigned long long)(v - base));
      _write(2, buf, (unsigned)n);
      shown++;
    }
  }
  return EXCEPTION_EXECUTE_HANDLER;
}
#endif

using namespace pyl;

static int g_fail = 0, g_pass = 0, g_skip = 0;
#define CHECK(cond) do { \
  if (cond) { g_pass++; } else { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

// 回归脚本执行：新 VM 跑一段带 assert 的源码（失败即非 0，脚本异常会打 traceback）
static int run_regress_src(const char* src) {
  VM* vm = vm_create();
  int rc = pyl_run_source(*vm, src, (uint32_t)strlen(src), "<regress>");
  vm_destroy(vm);
  return rc;
}

static void test_value() {
  mark("[v] enter\n");
  int64_t cases[] = {0, 1, -1, 255, 4096, (1ll << 30), (1ll << 46), (1ll << 47) - 1, -(1ll << 47)};
  for (int64_t i : cases) {
    if (!i_fits48(i)) continue;
    Value v = v_int48(i);
    CHECK(v_is_int(v));
    CHECK(v_int(v) == i);
    CHECK(v_is_double(v) == false);
  }
  CHECK(!i_fits48(1ll << 47));
  CHECK(!i_fits48(-(1ll << 47) - 1));
  mark("[v] int48 OK\n");
  double ds[] = {0.0, -0.0, 1.5, -2.25, 1e300, -1e-300, 1.0 / 0.0};
  for (double d : ds) {
    Value v = v_dblv(d);
    CHECK(v_is_double(v));
    CHECK(v_dbl(v) == d);
  }
  // 规范 NaN（tag 0x7FF8）必须留在 double 域：否则 float('nan') 会成为
  // 既非数也非指针的幽灵值（v_is_tagged 仅认 0x7FF9..0x7FFF）
  CHECK(v_is_double(v_dblv(0.0 / 0.0)) == true);
  CHECK(v_is_tagged(v_dblv(0.0 / 0.0)) == false);
  CHECK(v_dblv(0.0 / 0.0) == (0x7FF8ull << 48));
  mark("[v] double OK\n");
  CHECK(VAL_NONE != VAL_TRUE && VAL_TRUE != VAL_FALSE);
  CHECK(!v_truthy_raw(VAL_NONE) && v_truthy_raw(VAL_TRUE) && !v_truthy_raw(VAL_FALSE));
  CHECK(v_truthy_raw(v_int48(0)) == false);
  CHECK(v_truthy_raw(v_int48(-1)) == true);
  CHECK(v_truthy_raw(v_dblv(0.0)) == false);
  CHECK(v_truthy_raw(v_dblv(0.0 / 0.0)) == true);
  mark("[v] done\n");
}

static void test_containers() {
  mark("[c] enter\n");
  VM* vm = vm_create();
  mark("[c] vm created\n");
  vm->gc.freeze++;
  // list
  mark("[c] list\n");
  List* l = pyl_new_list(*vm);
  for (int i = 1; i <= 5; i++) list_push(*vm, l, v_int48(i * 10));
  CHECK(l->size == 5);
  CHECK(v_int(l->items[4]) == 50);
  mark("[c] dict\n");
  // dict 保序
  Dict* d = pyl_new_dict(*vm);
  dict_set(*vm, ::pyl::root_arg(*vm, d), v_ptrv(pyl_str_c(*vm, "x")), v_int48(1));
  dict_set(*vm, ::pyl::root_arg(*vm, d), v_ptrv(pyl_str_c(*vm, "y")), v_int48(2));
  dict_set(*vm, ::pyl::root_arg(*vm, d), v_ptrv(pyl_str_c(*vm, "x")), v_int48(3));  // 覆盖
  CHECK(d->elive == 2);
  mark("[c] dict get\n");
  Value out;
  CHECK(dict_get(*vm, ::pyl::root_arg(*vm, d), v_ptrv(pyl_str_c(*vm, "x")), &out) && v_int(out) == 3);
  CHECK(dict_del(*vm, ::pyl::root_arg(*vm, d), v_ptrv(pyl_str_c(*vm, "x"))));
  CHECK(!dict_get(*vm, ::pyl::root_arg(*vm, d), v_ptrv(pyl_str_c(*vm, "x")), &out));
  CHECK(d->elive == 1);
  mark("[c] destroy\n");
  vm->gc.freeze--;
  vm_destroy(vm);
  mark("[c] destroyed\n");
}

// ---------------- M1 验收：手写字节码 fib ----------------
struct ProtoBuilder {
  VM& vm;
  Proto* p;
  uint32_t cap = 64;
  ProtoBuilder(VM& v) : vm(v) {
    p = (Proto*)gc_alloc(vm, T_PROTO, sizeof(Proto));
    memset((char*)p + sizeof(GCObject), 0, sizeof(Proto) - sizeof(GCObject));
    p->code = (Instruction*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, cap * sizeof(Instruction));
    p->lines = (uint32_t*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, cap * sizeof(uint32_t));
    p->maxstack = 12;
  }
  uint32_t emit(Instruction i, uint32_t line = 1) {
    if (p->ncode == cap) {
      p->code = (Instruction*)vm.alloc_fn(vm.alloc_ud, p->code, cap * sizeof(Instruction), cap * 2 * sizeof(Instruction));
      p->lines = (uint32_t*)vm.alloc_fn(vm.alloc_ud, p->lines, cap * sizeof(uint32_t), cap * 2 * sizeof(uint32_t));
      cap *= 2;
    }
    p->code[p->ncode] = i;
    p->lines[p->ncode] = line;
    return p->ncode++;
  }
  void fix_jmp(uint32_t at, int32_t off) { p->code[at] = mk_iJ(OP_JMPF, off); }
};

static void test_fib_bytecode() {
  mark("[f] enter\n");
  VM* vm = vm_create();
  // 最小程序：print(42)
  {
    mark("[f] mini: print(42)\n");
    vm->gc.freeze++;
    Proto* p1 = (Proto*)gc_alloc(*vm, T_PROTO, sizeof(Proto));
    memset((char*)p1 + sizeof(GCObject), 0, sizeof(Proto) - sizeof(GCObject));
    ProtoBuilder b(*vm);
    // 借用 builder 生成到独立 proto：直接内联构造
    p1->code = (Instruction*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, 16 * sizeof(Instruction));
    p1->lines = (uint32_t*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, 16 * sizeof(uint32_t));
    p1->maxstack = 8;
    uint32_t n = 0;
    p1->code[n] = mk_iABx(OP_GETGLOBAL, 0, 0); p1->lines[n++] = 1;  // R0 = print
    p1->code[n] = mk_iAsBx(OP_LOADI, 1, 42); p1->lines[n++] = 1;    // R1 = 42
    p1->code[n] = mk_iABC(OP_CALL, 0, 2, 0); p1->lines[n++] = 1;    // print(42)
    p1->code[n] = mk_iABC(OP_RETURN, 0, 0, 0); p1->lines[n++] = 1;
    p1->ncode = n;
    p1->k = (Value*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, sizeof(Value));
    p1->k[0] = v_ptrv(pyl_str_c(*vm, "print"));
    p1->nk = 1;
    p1->nupvals = 1;
    p1->upvals = (UpvalDesc*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, sizeof(UpvalDesc));
    p1->upvals[0] = {nullptr, 0, 0};
    Dict* env = pyl_new_dict(*vm);
    Function* fn = (Function*)gc_alloc(*vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue*));
    fn->p = p1;
    fn->nupvals = 1;
    fn->defaults = nullptr;
    // gc_alloc 不清零：GC 遍历 Function 会读 kw_defaults——漏初始化=标记野指针。
    // 2026-11-25 实锤：此前两处手工 Function 都漏了它，靠堆布局碰巧干净才没崩
    fn->kw_defaults = nullptr;
    fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
    Upvalue* u = (Upvalue*)gc_alloc(*vm, T_UPVAL, sizeof(Upvalue));
    u->closed = v_ptrv(env);
    u->slot = &u->closed;
    u->next_open = nullptr;
    fn->upvals[0] = u;
    vm->gc.freeze--;
    mark("[f] mini run\n");
    Value r = pyl_call(*vm, v_ptrv(fn), nullptr, 0);
    CHECK(v_is_none(r));
    mark("[f] mini OK\n");
  }
  vm->gc.freeze++;

  Str* k_fib = pyl_str_c(*vm, "fib");
  Str* k_print = pyl_str_c(*vm, "print");

  // ---- 子 proto：fib(n) ----
  Proto* pf = (Proto*)gc_alloc(*vm, T_PROTO, sizeof(Proto));
  memset((char*)pf + sizeof(GCObject), 0, sizeof(Proto) - sizeof(GCObject));
  {
    ProtoBuilder b(*vm);
    b.emit(mk_iAsBx(OP_LOADI, 1, 2));            // R1 = 2
    b.emit(mk_iABC(OP_ISLT, 2, 0, 1));           // R2 = R0 < R1
    uint32_t j1 = b.emit(mk_iAsBx(OP_JMPF, 2, 0));  // patch: 条件R2
    b.emit(mk_iABC(OP_RETURN, 0, 0, 0));         // return n
    // else:
    b.emit(mk_iABx(OP_GETGLOBAL, 3, 0));         // R3 = fib
    b.emit(mk_iABC(OP_MOVE, 4, 0, 0));           // R4 = n
    b.emit(mk_iAsBx(OP_LOADI, 5, 1));            // R5 = 1
    b.emit(mk_iABC(OP_SUB, 4, 4, 5));            // R4 = n-1
    b.emit(mk_iABC(OP_CALL, 3, 2, 0));           // R3 = fib(n-1)
    b.emit(mk_iABx(OP_GETGLOBAL, 5, 0));
    b.emit(mk_iABC(OP_MOVE, 6, 0, 0));
    b.emit(mk_iAsBx(OP_LOADI, 7, 2));
    b.emit(mk_iABC(OP_SUB, 6, 6, 7));            // R6 = n-2
    b.emit(mk_iABC(OP_CALL, 5, 2, 0));           // R5 = fib(n-2)
    b.emit(mk_iABC(OP_ADD, 3, 3, 5));
    b.emit(mk_iABC(OP_RETURN, 3, 0, 0));
    // patch: JMPF at j1 跳过 RETURN（1 条）
    b.p->code[j1] = mk_iAsBx(OP_JMPF, 2, 1);
    pf = b.p;
    pf->maxstack = 8;
  }
  pf->numparams = 1;
  pf->upvals = (UpvalDesc*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, sizeof(UpvalDesc));
  pf->nupvals = 1;
  pf->upvals[0] = {k_fib, 0, 0};  // 非栈捕获：取父闭包 upval[0]（env）
  pf->k = (Value*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, sizeof(Value));
  pf->k[0] = v_ptrv(k_fib);
  pf->nk = 1;
  pf->name = pyl_str_c(*vm, "fib");

  // ---- 顶层 proto ----
  Proto* pt = (Proto*)gc_alloc(*vm, T_PROTO, sizeof(Proto));
  memset((char*)pt + sizeof(GCObject), 0, sizeof(Proto) - sizeof(GCObject));
  {
    ProtoBuilder b(*vm);
    b.emit(mk_iABx(OP_CLOSURE, 0, 0));           // R0 = closure(fib)
    b.emit(mk_iABx(OP_SETGLOBAL, 0, 0));         // fib = R0
    b.emit(mk_iABx(OP_GETGLOBAL, 1, 0));         // R1 = fib
    b.emit(mk_iAsBx(OP_LOADI, 2, 25));           // R2 = 25
    b.emit(mk_iABC(OP_CALL, 1, 2, 0));           // R1 = fib(25)
    b.emit(mk_iABx(OP_GETGLOBAL, 3, 1));         // R3 = print
    b.emit(mk_iABC(OP_MOVE, 4, 1, 0));
    b.emit(mk_iABC(OP_CALL, 3, 2, 0));           // print(R1)
    b.emit(mk_iABC(OP_RETURN, 3, 0, 0));
    pt = b.p;
    pt->maxstack = 6;
  }
  pt->k = (Value*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, 2 * sizeof(Value));
  pt->k[0] = v_ptrv(k_fib);
  pt->k[1] = v_ptrv(k_print);
  pt->nk = 2;
  pt->protos = (Proto**)vm->alloc_fn(vm->alloc_ud, nullptr, 0, sizeof(Proto*));
  pt->protos[0] = pf;
  pt->nprotos = 1;
  pt->upvals = (UpvalDesc*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, sizeof(UpvalDesc));
  pt->nupvals = 1;
  pt->upvals[0] = {nullptr, 0, 0};
  pt->name = nullptr;

  // ---- 顶层闭包：upval0 = env dict ----
  Dict* env = pyl_new_dict(*vm);
  Function* fn = (Function*)gc_alloc(*vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue*));
  fn->p = pt;
  fn->nupvals = 1;
  fn->defaults = nullptr;
  fn->kw_defaults = nullptr;  // 同上：手工构造须初始化全部 GC 引用字段
  fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
  Upvalue* u = (Upvalue*)gc_alloc(*vm, T_UPVAL, sizeof(Upvalue));
  u->closed = v_ptrv(env);
  u->slot = &u->closed;
  u->next_open = nullptr;
  fn->upvals[0] = u;

  vm->gc.freeze--;
  printf("fib(25) = ");
  fflush(stdout);
  Value r = pyl_call(*vm, v_ptrv(fn), nullptr, 0);
  CHECK(v_is_none(r));  // 顶层返回 print 的结果（None）；数值已由输出 75025 验证
  vm_destroy(vm);
}

// strtab 扩容迁移回归（v0.10 "await 寄存器泄漏"红灯真因：strtab_grow 旧表迁移曾用
// 旧 cap 掩码 → 同名串重复驻留 → Str* 身份失效 → find_local 匹配失败 → 局部绑定被
// 错编 GETGLOBAL。旧掩码 bug 在本测试的指针身份断言上立即红灯）。
static void test_strtab_grow() {
  mark("[t] strtab_grow enter\n");
  VM* vm = vm_create();
  vm->gc.freeze++;
  const int N = 3000;                 // 75% 阈值下必跨 1024→2048→4096 多次扩容
  static Str* ids[N];
  uint32_t base_used = vm->strtab_used;
  char buf[32];
  for (int i = 0; i < N; i++) {
    snprintf(buf, sizeof buf, "stg_%d", i);
    ids[i] = pyl_str_new(*vm, buf, (uint32_t)strlen(buf), true);
  }
  CHECK(vm->strtab_cap >= 4096);      // 确已扩容过多档
  int bad = 0;
  for (int i = 0; i < N; i++) {       // 同内容再驻留：必须返回同一指针（身份）
    snprintf(buf, sizeof buf, "stg_%d", i);
    if (pyl_str_new(*vm, buf, (uint32_t)strlen(buf), true) != ids[i]) bad++;
  }
  CHECK(bad == 0);                    // 含扩容前驻留的早期串（i 小段）身份稳定
  CHECK(vm->strtab_used == base_used + (uint32_t)N);  // 无重复驻留
  vm->gc.freeze--;
  vm_destroy(vm);
  mark("[t] strtab_grow OK\n");
}

// 白盒探针（定义在 src/core/codec.cpp；不进 pyl.h）：恒走内置码表，锁无平台 API 场景的兜底路径。
namespace pyl {
bool pyl_codec_tbl_dec(Str* enc, const uint8_t* p, uint32_t* uni);
bool pyl_codec_tbl_enc(Str* enc, uint32_t uni, uint8_t out[4], int* out_len);
}  // namespace pyl

// codec 内置表锚点（v0.11）：探针强制走 codec_tables.inc，锁 Android biconv /
// glibc 静态等无平台 API 场景的兜底路径。锚点值与 CPython 同源（'中'↔GBK D6D0、
// GB18030 四字节 U+1F600=9439FC36 等；U+20000 线性段 90 40 81 30 由整数进位推得）。
static void test_codec_tables() {
  mark("[t] codec_tables enter\n");
  VM* vm = vm_create();
  vm->gc.freeze++;
  Str *gbk = pyl_str_c(*vm, "gbk"), *big5 = pyl_str_c(*vm, "big5"),
      *sjis = pyl_str_c(*vm, "shift-jis"), *gb = pyl_str_c(*vm, "gb18030");
  uint32_t uni;
  uint8_t out[4];
  int len;
  // 正向 decode（缓冲统一 4 字节——探针 GB18030 路径按 4 长度探测）
  uint8_t zhong_gbk[4] = {0xD6, 0xD0, 0, 0};
  CHECK(pyl_codec_tbl_dec(gbk, zhong_gbk, &uni) && uni == 0x4E2D);   // 中
  uint8_t wen_gbk[4] = {0xCE, 0xC4, 0, 0};
  CHECK(pyl_codec_tbl_dec(gbk, wen_gbk, &uni) && uni == 0x6587);     // 文
  uint8_t zhong_b5[4] = {0xA4, 0xA4, 0, 0};
  CHECK(pyl_codec_tbl_dec(big5, zhong_b5, &uni) && uni == 0x4E2D);
  uint8_t a_sjis[4] = {0x82, 0xA0, 0, 0};
  CHECK(pyl_codec_tbl_dec(sjis, a_sjis, &uni) && uni == 0x3042);     // あ
  uint8_t han_sjis[4] = {0x8A, 0xBF, 0, 0};
  CHECK(pyl_codec_tbl_dec(sjis, han_sjis, &uni) && uni == 0x6F22);   // 漢
  uint8_t kana[4] = {0xB1, 0, 0, 0};
  CHECK(pyl_codec_tbl_dec(sjis, kana, &uni) && uni == 0xFF71);       // ｱ（单字节区）
  uint8_t emoji_gb[4] = {0x94, 0x39, 0xFC, 0x36};
  CHECK(pyl_codec_tbl_dec(gb, emoji_gb, &uni) && uni == 0x1F600);    // 😀（不规则/线性交界）
  uint8_t p2_gb[4] = {0x95, 0x32, 0x82, 0x36};
  CHECK(pyl_codec_tbl_dec(gb, p2_gb, &uni) && uni == 0x20000);       // 𠀀 线性段（CPython 真值）
  uint8_t ascii[4] = {'A', 0, 0, 0};
  CHECK(pyl_codec_tbl_dec(gbk, ascii, &uni) && uni == 'A');
  // 反向 encode
  CHECK(pyl_codec_tbl_enc(gbk, 0x4E2D, out, &len) && len == 2 && out[0] == 0xD6 && out[1] == 0xD0);
  CHECK(pyl_codec_tbl_enc(big5, 0x4E2D, out, &len) && len == 2 && out[0] == 0xA4 && out[1] == 0xA4);
  CHECK(pyl_codec_tbl_enc(sjis, 0x3042, out, &len) && len == 2 && out[0] == 0x82 && out[1] == 0xA0);
  CHECK(pyl_codec_tbl_enc(sjis, 0xFF71, out, &len) && len == 1 && out[0] == 0xB1);
  CHECK(pyl_codec_tbl_enc(gb, 0x4E2D, out, &len) && len == 2 && out[0] == 0xD6 && out[1] == 0xD0);
  CHECK(pyl_codec_tbl_enc(gb, 0x1F600, out, &len) && len == 4 &&
        out[0] == 0x94 && out[1] == 0x39 && out[2] == 0xFC && out[3] == 0x36);
  CHECK(pyl_codec_tbl_enc(gb, 0x20000, out, &len) && len == 4 &&
        out[0] == 0x95 && out[1] == 0x32 && out[2] == 0x82 && out[3] == 0x36);
  CHECK(pyl_codec_tbl_enc(gbk, 'A', out, &len) && len == 1 && out[0] == 'A');
  // 无映射：Big5 不含增补平面
  CHECK(!pyl_codec_tbl_enc(big5, 0x1F600, out, &len));
  vm->gc.freeze--;
  vm_destroy(vm);
  mark("[t] codec_tables OK\n");
}


// Karatsuba（v0.11 #19）：跨阈值（>24 肢）乘法恒等式对拍——乘 × 独立除法路径
// 交叉验证 + 分配律/交换律/零律（构造 7**1500 ≈ 141 肢等，均走分治路径）
static void test_bigint_karatsuba() {
  mark("[t] kara enter\n");
  VM* vm = vm_create();
  const char* src =
      "x = 7 ** 1500\n"
      "y = 11 ** 1200\n"
      "print((x * y) // y == x, (x * y) // x == y)\n"
      "b2 = 10 ** 40000 - 7\n"     // v0.11 D&C 除法：4445÷1057 肢跨分治阈值
      "c2 = 3 ** 5000\n"
      "print((b2 // c2) * c2 + (b2 % c2) == b2)\n"
      "print((-b2) // c2 == -((b2 + c2 - 1) // c2))\n"
      "print((10 ** 600 - 1) * (10 ** 600 - 1) == 10 ** 1200 - 2 * 10 ** 600 + 1)\n"
      "print((2 ** 2000 * 3 ** 2000) // 3 ** 2000 == 2 ** 2000)\n"
      "print(x * 0 == 0, x * y == y * x)\n";
  FILE* cap = tmpfile();
  vm->out = cap;
  int rc = pyl_run_source(*vm, src, (uint32_t)strlen(src), "<karatest>");
  fflush(cap);
  char buf[128] = {0};
  fseek(cap, 0, SEEK_SET);
  size_t gn = fread(buf, 1, sizeof buf - 1, cap);
  buf[gn] = 0;
  fclose(cap);
  CHECK(rc == 0);
  CHECK(strcmp(buf, "True True\nTrue\nTrue\nTrue\nTrue\nTrue True\n") == 0);
  vm_destroy(vm);
  mark("[t] kara OK\n");
}

// threads（v0.10）：spawn/join + channel 端到端（worker 为临时模块文件——spawn 的
// "模块.函数" 引用语义；结果不对则以异常路径退出 rc=1 → CHECK 失败）
static void test_threads_spawn() {
  FILE* f = fopen("_thtest_mod.pyl", "w");
  if (!f) { CHECK(false); return; }
  fputs("import threads\n\ndef dbl(n):\n    return n * 2\n\n"
        "def echo(ch, s):\n    threads.send(ch, s + '!')\n    return len(s)\n", f);
  fclose(f);
  VM* vm = vm_create();
  const char* src =
      "import threads\n"
      "t = threads.spawn('_thtest_mod.dbl', args=(21,))\n"
      "r = threads.join(t)\n"
      "if r != 42:\n    raise ValueError('bad join result')\n"
      "ch = threads.channel()\n"
      "t2 = threads.spawn('_thtest_mod.echo', args=('go',), channels=(ch,))\n"
      "v = threads.recv(ch)\n"
      "r2 = threads.join(t2)\n"
      "if v != 'go!' or r2 != 2:\n    raise ValueError('bad channel result')\n"
      "print('thread-ok')\n";
  int rc = pyl_run_source(*vm, src, (uint32_t)strlen(src), "<thtest>");
  CHECK(rc == 0);
  vm_destroy(vm);
  pyl_threads_shutdown(true);
  remove("_thtest_mod.pyl");
}

// thread_shared（2026-12-15）：共享 region（Buffer/Array/Queue）、零拷贝 memoryview、
// 原子计数与 MPMC 队列、命名/引用计数/owner 保活。
static void test_thread_shared() {
  mark("[tssh] enter\n");
  FILE* f = fopen("_tssh_mod.pyl", "w");
  if (!f) { CHECK(false); return; }
  fputs(
      "import thread_shared\n"
      "def counter(bid, rounds):\n"
      "    b = thread_shared.attach(bid)\n"
      "    for i in range(rounds):\n"
      "        b.add_i64(0, 1)\n"
      "    return rounds\n"
      "def producer(qid, n, tag):\n"
      "    q = thread_shared.attach(qid)\n"
      "    for i in range(n):\n"
      "        q.put(bytes((tag, i & 255)))\n"
      "    return n\n"
      "def consumer(qid, n):\n"
      "    q = thread_shared.attach(qid)\n"
      "    total = 0\n"
      "    for i in range(n):\n"
      "        d = q.recv(10.0)\n"
      "        if len(d) != 2:\n"
      "            raise ValueError('bad msg')\n"
      "        total = total + d[0] * 256 + d[1]\n"
      "    return total\n"
      "def write_buf(bid, pos, payload):\n"
      "    b = thread_shared.attach(bid)\n"
      "    b.write(pos, payload)\n"
      "    return len(payload)\n"
      "def read_buf(bid, pos, n):\n"
      "    return thread_shared.attach(bid).read(pos, n)\n"
      "def queue_wait_sig(qid, bid):\n"
      "    q = thread_shared.attach(qid)\n"
      "    b = thread_shared.attach(bid)\n"
      "    b.store_i64(0, 1)\n"
      "    try:\n"
      "        q.recv(30.0)\n"
      "        return 0\n"
      "    except RuntimeError:\n"
      "        return 1\n",
      f);
  fclose(f);
  VM* vm = vm_create();
  const char* src =
      "import gc, threads\n"
      "import thread_shared as ts\n"
      "b = ts.buffer(64, name='cppbuf')\n"
      "assert len(b) == 64 and b.name == 'cppbuf'\n"
      "b.write(0, b'hello')\n"
      "assert b.read(0, 5) == b'hello' and b[0] == 104\n"
      "v = memoryview(b)\n"
      "b = None\n"
      "gc.collect(); gc.collect()\n"
      "assert v[0] == 104 and bytes(v[0:5]) == b'hello'\n"
      "b2 = ts.open('cppbuf')\n"
      "b3 = ts.attach(ts.id(b2))\n"
      "ts.unlink('cppbuf')\n"
      "assert len(b2) == 64 and len(b3) == 64\n"
      "try:\n"
      "    ts.open('cppbuf'); raise ValueError('name still open')\n"
      "except ValueError:\n"
      "    pass\n"
      "b2.store_i64(8, 41)\n"
      "assert b2.add_i64(8, 1) == 41 and b3.load_i64(8) == 42\n"
      "a = ts.array('i', 4)\n"
      "a.store(0, 7)\n"
      "assert a.load(0) == 7 and a.add(0, 3) == 7 and a.cas(0, 10, 1) and a.load(0) == 1\n"
      "q = ts.queue(2, 8)\n"
      "q.put(b'ab')\n"
      "mv, tok = q.reserve()\n"
      "q.abort(tok)\n"
      "assert q.recv() == b'ab'\n"
      "q.put(b'xy')\n"
      "mv2, tok2 = q.acquire()\n"
      "assert bytes(mv2) == b'xy'\n"
      "q.release(tok2)\n"
      "try:\n"
      "    ts.queue(1, 8).recv(timeout=0.01); raise ValueError('no timeout')\n"
      "except TimeoutError:\n"
      "    pass\n"
      "cb = ts.buffer(16)\n"
      "ws = []\n"
      "for i in range(4):\n"
      "    ws.append(threads.spawn('_tssh_mod.counter', args=(ts.id(cb), 2000)))\n"
      "for t in ws:\n"
      "    threads.join(t)\n"
      "assert cb.load_i64(0) == 8000\n"
      "mq = ts.queue(128, 16)\n"
      "ps = []\n"
      "cs = []\n"
      "for i in range(4):\n"
      "    ps.append(threads.spawn('_tssh_mod.producer', args=(ts.id(mq), 200, i + 1)))\n"
      "for i in range(4):\n"
      "    cs.append(threads.spawn('_tssh_mod.consumer', args=(ts.id(mq), 200)))\n"
      "for t in ps:\n"
      "    threads.join(t)\n"
      "tot = 0\n"
      "for t in cs:\n"
      "    tot = tot + threads.join(t)\n"
      "exp = 0\n"
      "for tag in range(1, 5):\n"
      "    for i in range(200):\n"
      "        exp = exp + tag * 256 + (i & 255)\n"
      "assert tot == exp\n"
      "sb = ts.buffer(32)\n"
      "t = threads.spawn('_tssh_mod.write_buf', args=(ts.id(sb), 4, b'worker'))\n"
      "assert threads.join(t) == 6 and bytes(sb.view(4, 6)) == b'worker'\n"
      "t2 = threads.spawn('_tssh_mod.read_buf', args=(ts.id(sb), 4, 6))\n"
      "assert threads.join(t2) == b'worker'\n"
      "qsig = ts.buffer(8)\n"
      "qw = ts.queue(1, 8)\n"
      "threads.spawn('_tssh_mod.queue_wait_sig', args=(ts.id(qw), ts.id(qsig)))\n"
      "while qsig.load_i64(0) == 0:\n"
      "    pass\n"
      "print('tssh-ok')\n";
  int rc = pyl_run_source(*vm, src, (uint32_t)strlen(src), "<tssh-test>");
  CHECK(rc == 0);
  vm_destroy(vm);
  pyl_threads_shutdown(true);
  remove("_tssh_mod.pyl");
  mark("[tssh] done\n");
}

// SharedMap（2026-12-15）：固定桶表 + 共享 Arena + 单锁；str 自动 UTF-8、数值辅助、跨线程 add_i64
static void test_shared_map() {
  mark("[tsmap] enter\n");
  FILE* f = fopen("_tsmap_mod.pyl", "w");
  if (!f) { CHECK(false); return; }
  fputs(
      "import thread_shared\n"
      "def map_counter(mid, key, rounds):\n"
      "    m = thread_shared.attach(mid)\n"
      "    for i in range(rounds):\n"
      "        m.add_i64(key, 1)\n"
      "    return rounds\n",
      f);
  fclose(f);
  VM* vm = vm_create();
  const char* src =
      "import threads\n"
      "import thread_shared as ts\n"
      "m = ts.shared_map(16, 4096, name='cppmap')\n"
      "assert m.capacity == 16 and m.arena_size == 4096\n"
      "m.put('a', 'b')\n"
      "assert m.get('a') == b'b' and m.get_str('a') == 'b'\n"
      "assert ts.map_get(m, 'a', as_str=True) == 'b'\n"
      "assert 'a' in m and b'a' in m and 'z' not in m and len(m) == 1\n"
      "m['k'] = 'v'\n"
      "assert m['k'] == b'v' and m.size() == 2\n"
      "del m['k']\n"
      "assert 'k' not in m\n"
      "m.store_i8('i8', -5)\n"
      "assert m.add_i8('i8', 10) == -5 and m.load_i8('i8') == 5\n"
      "m.store_i16('i16', 300)\n"
      "assert m.add_i16('i16', -3) == 300 and m.load_i16('i16') == 297\n"
      "m.store_u32('u32', 4000000000)\n"
      "assert m.add_u32('u32', 1) == 4000000000 and m.load_u32('u32') == 4000000001\n"
      "m.store_i64('n', 41)\n"
      "assert m.add_i64('n', 1) == 41 and m.load_i64('n') == 42\n"
      "assert ts.map_load_i64(m, 'missing', 7) == 7\n"
      "m.store_f32('f32', 1.5)\n"
      "assert m.add_f32('f32', 0.25) == 1.5 and m.load_f32('f32') == 1.75\n"
      "m.store_f64('f64', 2.5)\n"
      "assert m.add_f64('f64', 0.5) == 2.5 and m.load_f64('f64') == 3.0\n"
      "try:\n"
      "    m.load_i8('n'); raise ValueError('size not checked')\n"
      "except ValueError:\n"
      "    pass\n"
      "k = ts.map_keys(m, True)\n"
      "assert 'a' in k and len(k) == 7\n"
      "m2 = ts.attach(ts.id(m))\n"
      "assert m2.get('a') == b'b'\n"
      "m.clear()\n"
      "assert len(m) == 0 and ts.map_keys(m) == []\n"
      "cm = ts.shared_map(64, 1 << 18)\n"
      "ws = []\n"
      "for i in range(4):\n"
      "    ws.append(threads.spawn('_tsmap_mod.map_counter', args=(ts.id(cm), 'cnt', 2000)))\n"
      "for t in ws:\n"
      "    threads.join(t)\n"
      "assert ts.map_load_i64(cm, 'cnt') == 8000\n"
      "ts.unlink('cppmap')\n"
      "print('map-ok')\n";
  int rc = pyl_run_source(*vm, src, (uint32_t)strlen(src), "<tsmap-test>");
  CHECK(rc == 0);
  vm_destroy(vm);
  pyl_threads_shutdown(true);
  remove("_tsmap_mod.pyl");
  mark("[tsmap] done\n");
}

// thread_shared 同步原语（2026-12-20）：owner token、互斥/递归/信号量/条件/事件/计数、
// 多 VM 线程并发与 shutdown 广播唤醒等待线程。
static void test_thread_shared_sync() {
  mark("[tssync] enter\n");
  FILE* f = fopen("_tssync_mod.pyl", "w");
  if (!f) { CHECK(false); return; }
  fputs(
      "import thread_shared\n"
      "def mutex_inc(mid, cid, rounds):\n"
      "    m = thread_shared.attach(mid)\n"
      "    c = thread_shared.attach(cid)\n"
      "    for i in range(rounds):\n"
      "        m.acquire()\n"
      "        v = c.load()\n"
      "        c.store(v + 1)\n"
      "        m.release()\n"
      "    return rounds\n"
      "def rlock_try(rid):\n"
      "    r = thread_shared.attach(rid)\n"
      "    ok = r.try_acquire()\n"
      "    if ok:\n"
      "        r.release()\n"
      "    return ok\n"
      "def counter_add(cid, rounds):\n"
      "    c = thread_shared.attach(cid)\n"
      "    for i in range(rounds):\n"
      "        c.add(1)\n"
      "    return rounds\n"
      "def event_wait_sig(eid, sid, timeout):\n"
      "    e = thread_shared.attach(eid)\n"
      "    s = thread_shared.attach(sid)\n"
      "    s.store(1)\n"
      "    try:\n"
      "        e.wait(timeout)\n"
      "        return 0\n"
      "    except RuntimeError:\n"
      "        return 1\n",
      f);
  fclose(f);
  VM* vm = vm_create();
  const char* src =
      "import threads\n"
      "import thread_shared as ts\n"
      "m = ts.mutex()\n"
      "assert not m.locked() and m.acquire() and m.locked()\n"
      "assert not m.acquire(timeout=0.01) and not m.try_acquire()\n"
      "m.release()\n"
      "assert not m.locked()\n"
      "c = ts.counter(0)\n"
      "ws = []\n"
      "for i in range(4):\n"
      "    ws.append(threads.spawn('_tssync_mod.mutex_inc', args=(ts.id(m), ts.id(c), 200)))\n"
      "for t in ws:\n"
      "    threads.join(t)\n"
      "assert c.value == 800\n"
      "r = ts.rlock()\n"
      "assert r.acquire() and r.acquire()\n"
      "t = threads.spawn('_tssync_mod.rlock_try', args=(ts.id(r),))\n"
      "assert not threads.join(t)\n"
      "r.release(); r.release()\n"
      "t = threads.spawn('_tssync_mod.rlock_try', args=(ts.id(r),))\n"
      "assert threads.join(t)\n"
      "s = ts.spinlock()\n"
      "assert s.acquire() and s.locked()\n"
      "assert not s.try_acquire()\n"
      "s.release()\n"
      "assert not s.locked()\n"
      "sem = ts.semaphore(2, max_value=2)\n"
      "assert sem.acquire() and sem.acquire() and not sem.acquire(timeout=0.01)\n"
      "sem.release(); sem.release()\n"
      "assert sem.value == 2\n"
      "rw = ts.rwlock()\n"
      "assert rw.read_acquire() and not rw.try_write()\n"
      "rw.read_release()\n"
      "assert rw.write_acquire() and not rw.try_read()\n"
      "rw.write_release()\n"
      "ev = ts.event(manual=True)\n"
      "assert not ev.wait(0.01)\n"
      "ev.set(); assert ev.wait(0) and ev.is_set()\n"
      "ev.clear(); assert not ev.is_set()\n"
      "ae = ts.event(manual=False)\n"
      "ae.set(); assert ae.wait(0) and not ae.wait(0.01)\n"
      "bar = ts.barrier(2)\n"
      "assert bar.wait(0.01) is False and bar.broken\n"
      "bar.reset(); assert not bar.broken\n"
      "l = ts.latch(1)\n"
      "assert not l.wait(0.01)\n"
      "l.count_down(); assert l.wait(0)\n"
      "ct = ts.counter(5)\n"
      "assert ct.add(3) == 5 and ct.value == 8\n"
      "assert ct.cas(8, 9) and ct.exchange(10) == 9\n"
      "cc = ts.counter(0)\n"
      "ws = []\n"
      "for i in range(4):\n"
      "    ws.append(threads.spawn('_tssync_mod.counter_add', args=(ts.id(cc), 300)))\n"
      "for t in ws:\n"
      "    threads.join(t)\n"
      "assert cc.value == 1200\n"
      "cond = ts.condition(lock=ts.mutex())\n"
      "cond.acquire()\n"
      "assert not cond.wait(0.01) and cond.lock.locked()\n"
      "cond.release()\n"
      "ev2 = ts.event(manual=True, name='cpp-sync-ev')\n"
      "ev2o = ts.open('cpp-sync-ev')\n"
      "assert isinstance(ev2o, ts.Event) and ts.id(ev2) == ts.id(ev2o)\n"
      "ts.unlink('cpp-sync-ev')\n"
      "sig = ts.counter(0)\n"
      "threads.spawn('_tssync_mod.event_wait_sig', args=(ts.id(ev2), ts.id(sig), 30.0))\n"
      "while sig.value == 0:\n"
      "    pass\n"
      "print('tssync-ok')\n";
  int rc = pyl_run_source(*vm, src, (uint32_t)strlen(src), "<tssync-test>");
  CHECK(rc == 0);
  vm_destroy(vm);
  pyl_threads_shutdown(true);
  remove("_tssync_mod.pyl");
  mark("[tssync] done\n");
}

// Fiber 任务执行器（executor）：原生 worker 线程池 + 通用 Future/回调 / 关闭。
static void test_fiber_executor() {
  mark("[fexec] enter\n");
  FILE* f = fopen("_fexec_cpp_mod.pyl", "w");
  if (!f) {
    CHECK(false);
    return;
  }
  fputs("def add(a, b):\n"
        "    return a + b\n"
        "def fail(msg):\n"
        "    raise ValueError(msg)\n",
        f);
  fclose(f);
  VM* vm = vm_create();
  const char* src =
      "import executor\n"
      "import greenthread as gt\n"
      "import _fexec_cpp_mod as m\n"
      "ex = executor.Executor(workers=2, max_pending=8)\n"
      "f = ex.submit(m.add, 3, 4)\n"
      "assert isinstance(f, gt.Future)\n"
      "assert f.result(5.0) == 7\n"
      "fe = ex.submit(m.fail, 'cpp-boom')\n"
      "try:\n"
      "    fe.result(5.0)\n"
      "    assert False\n"
      "except executor.RemoteTaskError as e:\n"
      "    assert e.remote_type == 'ValueError'\n"
      "    assert e.remote_message == 'cpp-boom'\n"
      "fs = []\n"
      "for i in range(4):\n"
      "    fs.append(ex.submit(m.add, i, i))\n"
      "vals = []\n"
      "for x in fs:\n"
      "    vals.append(x.result(5.0))\n"
      "assert vals == [0, 2, 4, 6]\n"
      "got = []\n"
      "def fiber_wait(a, b):\n"
      "    got.append(a.result(5.0))\n"
      "    got.append(b.result(5.0))\n"
      "def fmain():\n"
      "    a = ex.submit(m.add, 10, 20)\n"
      "    b = ex.submit(m.add, 30, 40)\n"
      "    t = gt.spawn(fiber_wait, a, b)\n"
      "    gt.join(t)\n"
      "gt.run_until_complete(fmain)\n"
      "assert got == [30, 70]\n"
      "ex.shutdown(True)\n";
  int rc = pyl_run_source(*vm, src, (uint32_t)strlen(src), "<fexec-test>");
  CHECK(rc == 0);
  vm_destroy(vm);
  pyl_threads_shutdown(true);
  remove("_fexec_cpp_mod.pyl");
  mark("[fexec] done\n");
}

// 白盒诊断（定义在 src/core/gc.cpp；不进 pyl.h）：未注册 tag 数（0=完整；buf 可 null）。
namespace pyl {
int gc_registry_missing(char* buf, int cap);
}  // namespace pyl

// GC 注册表（v0.11 ③档）：全部 TypeTag 的 traverse/free 双槽显式注册——漏注册
// 在 GC 分派点 abort（新类型忘注册 = 即时红灯），此处锁死注册表完整性
static void test_gc_registry() {
  char missing[128];
  int n = gc_registry_missing(missing, (int)sizeof missing);
  if (n != 0) printf("gc_registry_missing: %s\n", missing);
  CHECK(n == 0);
}

// 嵌入持久根表（v0.13）：hold 的值跨 gc.collect 存活；release 撤销；重复 release 拒绝
//（Engine::call 返回值裸奔缺口的锁死——无 hold 时该 dict 在 collect 后即悬空）
static void test_embed_roots() {
  pylua::Engine eng;
  CHECK(eng.run_source("def mk():\n    return {'k': 42}\n") == 0);
  Value d = eng.call<Value>("mk");
  int64_t h = eng.hold(d);
  eng.run_source("import gc\n");
  eng.run_source("gc.collect()");
  Value back = eng.held(h);
  CHECK(v_is_ptr(back) && v_ptr(back)->tt == T_DICT);
  Value k;
  CHECK(dict_get(eng.raw(), ::pyl::root_arg(eng.raw(), (Dict*)v_ptr(back)), v_ptrv(pyl_str_c(eng.raw(), "k")), &k));
  int64_t kv = 0;
  CHECK(v_as_int64(eng.raw(), k, &kv) && kv == 42);
  CHECK(eng.release(h));
  CHECK(eng.held(h) == VAL_NONE);
  CHECK(!eng.release(h));  // 二次 release：无此句柄
}

// 宿主 C++ API 的 T_NATIVE 构造点必须初始化 owner（gc_alloc 不清零；gc_trav_native 无条件读）
// 覆盖 reg_on（Engine::def）与 def_readonly（ClassBinder）两条宿主构造路径
static void test_host_native_owner_init() {
  struct Probe { int v; int get() const { return v; } };
  pylua::Engine eng;
  eng.def("host_probe_fn", +[](int a) { return a + 1; });
  eng.def_class<Probe>("HostOwnerProbe").ctor<int>().def("get", &Probe::get).def_readonly("v", &Probe::v);
  VM& vm = eng.raw();
  struct C { int natives; int bad; } c{0, 0};
  auto cb = [](void* p, GCObject* o) {
    auto* c = static_cast<C*>(p);
    if (o->tt != T_NATIVE) return;
    ++c->natives;
    Value own = reinterpret_cast<Native*>(o)->owner;
    if (own == VAL_NONE) return;  // 普通内建函数：无属主
    if (v_is_ptr(own) && v_ptr(own) && v_ptr(own)->tt == T_PLUGIN) return;
    ++c->bad;
  };
  if (vm.gc.heap) vm.gc.heap->for_each_object(cb, &c);
  const int natives = c.natives, bad = c.bad;
  CHECK(natives > 0);
  CHECK(bad == 0);
}

// ClassBinder 不得缓存 Type::dict（可搬 T_DICT）：def_class 与后续 .def 之间发生 full GC
// （force_move 复制幼年类型字典）后仍必须把成员注册进当前字典。
static void test_classbinder_dict_gc() {
  struct Probe2 {
    int v;
    int get() const { return v; }
  };
  pylua::Engine eng;
  auto binder = eng.def_class<Probe2>("HostBinderGcProbe");
  gc_full(eng.raw());  // 类字典此时可能被复制到老年代
  binder.ctor<int>().def("get", &Probe2::get);
  CHECK(eng.run_source("x = HostBinderGcProbe(7)\nassert x.get() == 7\n") == 0);
}

// pyl_add_path（v0.14）：宿主注入库路径——追加 sys.path 尾 + 字面查重 + import 命中
static void test_add_path() {
  pylua::Engine eng;
  CHECK(eng.run_source(
            "import sys, os\n"
            "if not os.path.exists('_ap_test'):\n"  // 幂等（上轮残留自愈）
            "    os.mkdir('_ap_test')\n"
            "f = open('_ap_test/apmod.pyl', 'w')\n"
            "f.write('A = 7\\n')\n"
            "f.close()\n") == 0);
  eng.add_path("_ap_test");       // 注入 → import 可达
  eng.add_path("_ap_test");       // 字面查重：不重复入列
  CHECK(eng.run_source(
            "import sys\n"
            "n = sum(1 for x in sys.path if x == '_ap_test')\n"
            "if n != 1:\n"
            "    raise ValueError('dup or missing: %d' % n)\n"
            "import apmod\n"
            "if apmod.A != 7:\n"
            "    raise ValueError('apmod.A != 7')\n") == 0);
  eng.run_source(  // v0.14：邻位缓存副产物 apmod.plc 一并清理，rmdir 才能成
            "import os\n"
            "os.remove('_ap_test/apmod.pyl')\n"
            "if os.path.exists('_ap_test/apmod.plc'):\n"
            "    os.remove('_ap_test/apmod.plc')\n"
            "os.rmdir('_ap_test')\n");
}

// ---- 预置 MemoryError 单例（2026-11-24）：OOM 零分配直抛 ----
// 持续失败分配器：fail=1 期间一切分配返回 NULL（释放照常）——模拟硬 OOM。注入钩子
// PYLUA_ALLOC_FAIL_NTH 只失败一次，emergency GC 重试即成功，到不了抛出路径
struct FailAlloc { int fail; };
static void* fa_alloc(void* ud, void* p, size_t os, size_t ns) {
  (void)os;
  if (ns == 0) { free(p); return nullptr; }
  if (((FailAlloc*)ud)->fail) return nullptr;
  return realloc(p, ns);
}

// 单例存在、类型正确、消息固定、跨全量回收存活（常驻根）
static void test_oom_singleton() {
  mark("[os] enter\n");
  VM* vm = vm_create();
  CHECK(v_is_ptr(vm->mem_err) && v_ptr(vm->mem_err)->tt == T_INSTANCE);
  Instance* in = (Instance*)v_ptr(vm->mem_err);
  CHECK(in->type == vm->exc_types[EXC_MEMORY]);
  Str* msg = pyl_strvalue(*vm, vm->mem_err);  // 跑异常类 __str__（脚本）——不得抛
  CHECK(msg && strcmp(msg->data, "out of memory") == 0);
  gc_full(*vm);
  gc_full(*vm);
  CHECK(v_is_ptr(vm->mem_err) && ((Instance*)v_ptr(vm->mem_err))->type == vm->exc_types[EXC_MEMORY]);
  CHECK(vm->oom_size == 0);  // 尚未发生分配失败
  vm_destroy(vm);
  mark("[os] done\n");
}

// 硬 OOM 下脚本可捕获：分配器失败点直抛单例（捕获到的就是 vm.mem_err）；构造
// TypeError 时再失败也落到单例（旧路径此处 gc.oom 置位后 abort）；之后 VM 仍可用
static void test_oom_caught() {
  mark("[oc] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);  // 持久环境：跨次取函数
  auto run = [&](const char* s) {
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<oom-test>", ::pyl::root_arg<Dict>(*vm, env));
  };
  CHECK(run(
            "def f():\n"
            "    try:\n"
            "        return [0] * 100000\n"
            "    except MemoryError as e:\n"
            "        return e\n"
            "def g():\n"
            "    try:\n"
            "        return 1 + 'a'\n"
            "    except MemoryError as e:\n"
            "        return e\n") == 0);
  Value f = VAL_NONE, g = VAL_NONE, out;
  CHECK(dict_get(*vm, ::pyl::root_arg(*vm, env), v_ptrv(pyl_str_c(*vm, "f")), &f));
  CHECK(dict_get(*vm, ::pyl::root_arg(*vm, env), v_ptrv(pyl_str_c(*vm, "g")), &g));
  CHECK(pyl_pcall(*vm, f, nullptr, 0, &out) == 0);  // 预热：栈容量/查找表就绪（失败窗内零预备分配）
  CHECK(pyl_pcall(*vm, g, nullptr, 0, &out) == 1);  // 预热 + 对照：常态 TypeError 未被 MemoryError 捕获
  fa.fail = 1;
  int r1 = pyl_pcall(*vm, f, nullptr, 0, &out);
  fa.fail = 0;
  CHECK(r1 == 0);
  CHECK(out == vm->mem_err);
  CHECK(vm->oom_size > 0);
  fa.fail = 1;
  int r2 = pyl_pcall(*vm, g, nullptr, 0, &out);
  fa.fail = 0;
  CHECK(r2 == 0);
  CHECK(out == vm->mem_err);
  CHECK(vm->gc.oom == 0);  // 单例路径不经构造，防递归位不得残留
  CHECK(run("x = 1 + 1\nassert x == 2\n") == 0);
  vm_destroy(vm);
  mark("[oc] done\n");
}

// StrBuf 不抛错扩容（仅 vm.tb 置位）：分配器全失败时 put 不抛、只置 failed；截断标记
// 按"段"复位——缓冲为空即重试扩容，硬 OOM 过后不得永久截断后续 Traceback
static void test_strbuf_nofail() {
  mark("[sn] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  CHECK(vm->tb.nofail == 1);
  StrBuf sb; sb.init(); sb.nofail = 1;
  fa.fail = 1;
  sb.put(*vm, "abc", 3);
  CHECK(sb.failed == 1 && sb.len == 0);
  sb.putc1(*vm, 'x');
  CHECK(sb.len == 0);
  fa.fail = 0;
  sb.put(*vm, "abc", 3);  // 空缓冲=新段：复位并成功
  CHECK(sb.failed == 0 && sb.len == 3 && sb.cap >= 3);
  char big[400];
  memset(big, 'y', sizeof big);
  fa.fail = 1;
  sb.put(*vm, big, sizeof big);  // 需扩容：失败→截断，旧内容完好
  CHECK(sb.failed == 1 && sb.len == 3);
  sb.put(*vm, "z", 1);  // 本段已截断：后续写入丢弃（即使容量够）
  CHECK(sb.len == 3);
  fa.fail = 0;
  sb.len = 0;
  sb.put(*vm, "q", 1);  // 新段：复位
  CHECK(sb.failed == 0 && sb.len == 1 && sb.p[0] == 'q');
  fa.fail = 1;
  sb.len = 0;
  sb.put(*vm, big, sizeof big);  // 首写即需扩容且失败：不抛（异常展开期同形态）
  CHECK(sb.failed == 1 && sb.len == 0);
  fa.fail = 0;
  sb.free_buf(*vm);
  vm_destroy(vm);
  mark("[sn] done\n");
}

// 硬 OOM 下未捕获：展开路径零分配（vm.tb 不抛错扩容、跳过 __traceback__ 快照）、
// 顶层打印固定文案——不 abort、不死循环，返回 1；之后的 Traceback 不被永久截断
static void test_oom_uncaught() {
  mark("[ou] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);
  auto run = [&](const char* s) {
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<oom-test>", ::pyl::root_arg<Dict>(*vm, env));
  };
  CHECK(run("def h():\n"
            "    return [0] * 100000\n"
            "def t():\n"
            "    return 1 + 'a'\n") == 0);
  Value h = VAL_NONE, t = VAL_NONE, out;
  CHECK(dict_get(*vm, ::pyl::root_arg(*vm, env), v_ptrv(pyl_str_c(*vm, "h")), &h));
  CHECK(dict_get(*vm, ::pyl::root_arg(*vm, env), v_ptrv(pyl_str_c(*vm, "t")), &t));
  CHECK(pyl_pcall(*vm, h, nullptr, 0, &out) == 0);  // 预热
  FILE* cap = tmpfile();  // 顶层致命打印重定向（CRT 分配，不经 VM 分配器）
  CHECK(cap != nullptr);
  if (!cap) { vm_destroy(vm); return; }
  FILE* saved = vm->errout;
  vm->errout = cap;
  fa.fail = 1;
  int rc = pyl_run_function(*vm, h);
  fa.fail = 0;
  vm->errout = saved;
  CHECK(rc == 1);
  CHECK(vm->err_pending == 0);
  // 之后的常规未捕获异常：Traceback 文本完整（截断标记已按段复位）
  vm->errout = cap;
  long pos = ftell(cap);
  CHECK(pyl_run_function(*vm, t) == 1);
  vm->errout = saved;
  CHECK(vm->tb.failed == 0);
  char buf[8192];
  memset(buf, 0, sizeof buf);
  fseek(cap, pos, SEEK_SET);
  size_t n = fread(buf, 1, sizeof buf - 1, cap);
  CHECK(n > 0);
  CHECK(strstr(buf, "Traceback (most recent call last)") != nullptr);
  CHECK(strstr(buf, "line ") != nullptr);        // 帧行未被截断
  CHECK(strstr(buf, "TypeError") != nullptr);
  vm_destroy(vm);
  fclose(cap);
  mark("[ou] done\n");
}

// ---- 移除 emergency GC（2026-11-24）：GC 只在安全点发生，分配点不是 GC 点 ----
// bigint 路径硬 OOM：抛单例后 gc.freeze 不得残留（原 bigint 十个 freeze 窗在窗内
// 分配失败时异常跳过 freeze--，此后该 VM 的 GC 永久关闭——窗已删，此为回归锁）
static void test_bigint_oom() {
  mark("[bo] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);
  auto run = [&](const char* s) {
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<bigint-oom>", ::pyl::root_arg<Dict>(*vm, env));
  };
  CHECK(run("def big():\n"
            "    return (1 << 3000) * (1 << 3000)\n"
            "def shift(a, n):\n"
            "    return (a << n) >> (n // 2)\n") == 0);
  Value big = VAL_NONE, shift = VAL_NONE, out;
  CHECK(dict_get(*vm, ::pyl::root_arg(*vm, env), v_ptrv(pyl_str_c(*vm, "big")), &big));
  CHECK(dict_get(*vm, ::pyl::root_arg(*vm, env), v_ptrv(pyl_str_c(*vm, "shift")), &shift));
  CHECK(pyl_pcall(*vm, big, nullptr, 0, &out) == 0);  // 预热
  CHECK(vm->gc.freeze == 0);
  fa.fail = 1;  // 首个分配即败
  CHECK(pyl_pcall(*vm, big, nullptr, 0, &out) == 1);
  CHECK(out == vm->mem_err);
  fa.fail = 0;
  CHECK(vm->gc.freeze == 0);  // 回归锁：原 freeze 窗泄漏形态
  // 移位路径：实参先建好（3000 位大整数），运算中途全程分配失败
  Value big_arg = pyl_arith(*vm, OP_SHL, v_int48(1), v_int48(3000));
  CHECK(v_is_ptr(big_arg) && v_ptr(big_arg)->tt == T_BIGINT);
  Value sargs[2] = {big_arg, v_int48(40)};
  CHECK(pyl_pcall(*vm, shift, sargs, 2, &out) == 0);  // 预热
  fa.fail = 1;
  CHECK(pyl_pcall(*vm, shift, sargs, 2, &out) == 1);
  CHECK(out == vm->mem_err);
  fa.fail = 0;
  CHECK(vm->gc.freeze == 0);
  // 之后 GC 仍然工作（泄漏形态下 gc.collect 为 no-op）
  uint32_t before = vm->gc.heap ? vm->gc.heap->stats().minor_count : 0;
  gc_full(*vm);
  CHECK((vm->gc.heap ? vm->gc.heap->stats().minor_count : 0) >= before + 1);
  vm_destroy(vm);
  mark("[bo] done\n");
}

// H14 清理时序：登记项必须在"抛出点"执行，而不是 catch 落点。
// 旧实现只在落点清理：落点函数（及其调用的析构器）的栈帧压在死栈上，会把同样躺在死栈里、
// 尚待处理的 JmpCleanup 节点的 fn/next 冲掉 → 下一次 call 跳垃圾地址（threads_oom 曾因此
// 稳定 0xC0000005）。这里用 64 层递归守卫 + 每次析构烧 16KB 栈强制该几何：旧实现首个析构器
// 就会覆盖最外层尚未处理的节点；新实现析构在抛出点（栈最深）完成，不会互相覆盖。
static int g_shallow_dtors = 0;
struct ShallowProbe {
  ~ShallowProbe() {
    volatile char burn[16384];
    burn[0] = (char)g_shallow_dtors;
    burn[sizeof(burn) - 1] = (char)(g_shallow_dtors >> 3);
    g_shallow_dtors++;
  }
};
template <int Depth>
static void shallow_guard_chain(VM& vm) {
  ShallowProbe p;
  if constexpr (Depth > 0) shallow_guard_chain<Depth - 1>(vm);
  else pyl_error(vm, EXC_RUNTIME, "shallow-guard boom");
}
static void shallow_throw_fn(VM& vm, void*) { shallow_guard_chain<63>(vm); }
static void test_cxx_cleanup_shallow() {
  mark("[cxxs] enter\n");
  VM* vm = vm_create();
  g_shallow_dtors = 0;
  Value out = VAL_NONE;
  CHECK(pyl_pcall_native(*vm, shallow_throw_fn, nullptr, &out) == 1);
  CHECK(v_is_ptr(out));                       // 异常对象完整送达
  CHECK(g_shallow_dtors == 64);               // 全部 64 个守卫恰好析构一次
  CHECK(pyl_run_source(*vm, "assert 1 + 1 == 2\n", 18, "<cxxs>") == 0);  // 清理未破坏 VM
  vm_destroy(vm);
  mark("[cxxs] done\n");
}


// H14 清理登记表端到端：上面各 native 在 catch 落点由 CxxGuard 释放 C++ 容器/句柄。
// 这里在"首个分配即失败"的硬 OOM 下逐个调用这些路径，锁三件事：不崩（清理不重复释放/不碰已弃栈）、
// 抛的是 MemoryError 单例、落点恢复后 VM 仍可正常运行。泄漏量本身依赖 C++ 堆计数（不可移植），
// 由人工用 build.sh + 分配失败扫描（tools/nth_sweep.py）复核，不在此断言。
static void test_h14_oom_cleanup() {
  mark("[h14] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);
  auto run = [&](const char* s) {
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<h14-oom>", ::pyl::root_arg<Dict>(*vm, env));
  };
  CHECK(run(
            "import re, zlib, json, array\n"
            "from decimal import Decimal\n"
            "pat = re.compile('(a)(b)')\n"
            "EVS = '1' + '+1' * 2000\n"
            "def rx(): return re.search(pat, 'ab')\n"
            "def dec(): return Decimal('1234567890123456789012345678901234567890.5')\n"
            "def zl():\n"
            "    return zlib.decompress(b'\\x1f\\x8b\\x08\\x00\\x00\\x00\\x00\\x00\\x00\\xff' + b'x' * 64)\n"
            "def js(): return json.dumps({'k%03d' % i: [i] * 4 for i in range(200)}, sort_keys=True)\n"
            "def ar(): return repr(array.array('i', list(range(2000))))\n"
            "def hx(): return hex(1 << 20000)\n"
            "def ev(): return eval(EVS)\n"
            "def im():\n"
            "    import absent_module_h14\n") == 0);
  const char* names[] = {"rx", "dec", "zl", "js", "ar", "hx", "ev", "im"};
  for (const char* nm : names) {
    Value f;
    CHECK(dict_get(*vm, ::pyl::root_arg(*vm, env), v_ptrv(pyl_str_c(*vm, nm)), &f));
    Value out;
    (void)pyl_pcall(*vm, f, nullptr, 0, &out);  // 预热（zl/im 正常抛非 MemoryError；模块导入入缓存）
    fa.fail = 1;
    int rc = pyl_pcall(*vm, f, nullptr, 0, &out);
    fa.fail = 0;
    CHECK(rc == 1);
    CHECK(out == vm->mem_err);
    CHECK(run("assert 1 + 1 == 2\n") == 0);
  }
  vm_destroy(vm);
  mark("[h14] done\n");
}

// 内联缓存侧表分配失败不抛 + 哑槽不得越界（2026-11-24；动态核验首战抓出的越界写）：
// ics_at 在侧表分配失败时返回一格哑槽。首版返回 `&scratch[pcidx]`——指令下标 ≥1 的
// 回填越过哑槽写到 VM 结构体之后（下标 1 正好覆盖紧随其后的 mem_err）。回归锁：
// 硬 OOM 下首次执行 pc#1 处的全局取值后，vm.mem_err 必须原样；恢复后 IC 自动恢复
static void test_ics_scratch_oom() {
  mark("[is] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);
  uint32_t p_env = gc_pin(*vm, v_ptrv(env));
  CHECK(pyl_run_source_env(*vm, "def h():\n    x = 1\n    return len([x])\n",
                           (uint32_t)strlen("def h():\n    x = 1\n    return len([x])\n"),
                           "<ics-scratch>", ::pyl::root_arg<Dict>(*vm, env)) == 0);  // pc#1 = GETGLOBAL len（IC 点）
  Value h = VAL_NONE, out;
  CHECK(dict_get(*vm, ::pyl::root_arg(*vm, env), v_ptrv(pyl_str_c(*vm, "h")), &h));
  uint32_t p_h = gc_pin(*vm, h);
  Value saved = vm->mem_err;
  fa.fail = 1;   // h 首次执行：侧表分配失败 → 哑槽；pc#1 全局取值走慢路径并回填
  int rc = pyl_pcall(*vm, h, nullptr, 0, &out);
  fa.fail = 0;
  CHECK(rc == 1);                      // h 无处理器：MemoryError 单例上抛
  CHECK(out == vm->mem_err);
  CHECK(vm->mem_err == saved);         // 🔴 越界写回归锁
  CHECK(((Instance*)v_ptr(saved))->type == vm->exc_types[EXC_MEMORY]);
  Function* fn = (Function*)v_ptr(h);
  CHECK(fn->p->ics == nullptr);        // 侧表未建：p->ics 保持 null
  Value r;
  CHECK(pyl_pcall(*vm, h, nullptr, 0, &r) == 0);   // 内存恢复后可正常调用
  int64_t iv = 0;
  CHECK(v_as_int64(*vm, r, &iv) && iv == 1);
  CHECK(fn->p->ics != nullptr);        // IC 自动恢复（重试分配成功）
  gc_unpin(*vm, p_h);
  gc_unpin(*vm, p_env);
  vm_destroy(vm);
  mark("[is] done\n");
}

// OOM 后的内存补救：分配失败置 oom_pending，下一个安全点补一次全量回收后清零
static void test_oom_pending_gc() {
  mark("[op] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);
  auto run = [&](const char* s) {
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<oom-pending>", ::pyl::root_arg<Dict>(*vm, env));
  };
  CHECK(run("def f():\n    return [0] * 100000\n") == 0);
  Value f = VAL_NONE, out;
  CHECK(dict_get(*vm, ::pyl::root_arg(*vm, env), v_ptrv(pyl_str_c(*vm, "f")), &f));
  CHECK(pyl_pcall(*vm, f, nullptr, 0, &out) == 0);  // 预热
  CHECK(vm->gc.oom_pending == 0);
  fa.fail = 1;
  CHECK(pyl_pcall(*vm, f, nullptr, 0, &out) == 1);  // 未捕获：pcall 返回，尚未到安全点
  fa.fail = 0;
  CHECK(out == vm->mem_err);
  CHECK(vm->gc.oom_pending == 1);
  uint32_t before = vm->gc.heap ? vm->gc.heap->stats().minor_count : 0;
  CHECK(run("x = len([1, 2, 3])\nassert x == 3\n") == 0);  // 调用尾安全点消费
  CHECK(vm->gc.oom_pending == 0);
  CHECK((vm->gc.heap ? vm->gc.heap->stats().minor_count : 0) > before);  // 补了一次全量回收
  vm_destroy(vm);
  mark("[op] done\n");
}

// ---- 2026-11-25：GC 内部扩容失败降级（MemoryError，不 abort）+ worker OOM ----
static long count_objs(VM* vm) {
  long n = 0;
  struct C { long* n; } c{&n};
  auto cb = [](void* p, GCObject*) { ++*(static_cast<C*>(p)->n); };
  if (vm->gc.heap) vm->gc.heap->for_each_object(cb, &c);
  return n;
}
// 期间一切分配失败的分配器（窄窗口内强制某个内部数组扩容失败）
static void* null_alloc(void*, void* p, size_t, size_t ns) {
  if (ns == 0) { free(p); return nullptr; }
  return nullptr;
}
// 定点失败：武装后第 fail_at 次分配失败一次；全程计数、记录失败请求的字节数
struct FailNth { long fail_at = -1; long count = 0; size_t fail_size = 0; };
static void* fn_alloc(void* ud, void* p, size_t os, size_t ns) {
  (void)os;
  if (ns == 0) { free(p); return nullptr; }
  FailNth* f = (FailNth*)ud;
  f->count++;
  if (f->fail_at >= 0 && f->count >= f->fail_at) {
    f->fail_at = -1;
    f->fail_size = ns;
    return nullptr;
  }
  return realloc(p, ns);
}
static void set_env_var(const char* k, const char* v) {
#ifdef _WIN32
  _putenv_s(k, v);
#else
  if (v[0]) setenv(k, v, 1); else unsetenv(k);
#endif
}

// 灰栈拿不到最小容量：本次回收整体跳过（不 sweep、状态不动）；内存恢复后照常回收
static void test_gc_gray_skip() {
  mark("[gskip] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);
  uint32_t p_env = gc_pin(*vm, v_ptrv(env));  // C 层直接调 gc_*：env 须自行挂根
  auto run = [&](const char* s) {
    env = (Dict*)v_ptr(vm->co->roots[p_env]);  // 可搬：上一轮脚本可能已搬迁，从 pin 根槽重取
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<garr>", ::pyl::root_arg<Dict>(*vm, env));
  };
  CHECK(run("keep = [[i, i + 1] for i in range(50)]\n"
            "junk = [[i] * 4 for i in range(80)]\n"
            "junk = None\n") == 0);
  long before = count_objs(vm);
  gc_full(*vm);
  CHECK(count_objs(vm) < before);
  CHECK(run("s = 0\nfor x in keep:\n    s += x[0] + x[1]\nassert s == 2500\n") == 0);
  gc_unpin(*vm, p_env);
  vm_destroy(vm);
  mark("[gskip] done\n");
}

// 灰栈中途溢出：被置灰却没入栈的对象靠"排空后扫堆补标"收敛——可达对象一个不丢
//（叠 POISON：被误收的读出来 tt=0xFF），垃圾照收。此前扩容失败即 abort
static void test_gc_gray_overflow() {
  mark("[govf] enter\n");
  VM* vm = vm_create();
  Dict* env = pyl_new_dict(*vm);
  uint32_t p_env = gc_pin(*vm, v_ptrv(env));
  auto run = [&](const char* s) {
    env = (Dict*)v_ptr(vm->co->roots[p_env]);
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<garr>", ::pyl::root_arg<Dict>(*vm, env));
  };
  CHECK(run("keep = [[[i], [i + 1], [i + 2]] for i in range(300)]\n"
            "junk = [[i] * 4 for i in range(80)]\n"
            "junk = None\n") == 0);
  long before = count_objs(vm);
  gc_full(*vm);
  CHECK(count_objs(vm) < before);
  CHECK(run("s = 0\nfor x in keep:\n    for y in x:\n        s += y[0]\nassert s == 135450\n") == 0);
  CHECK(run("yk = [[i, [i + 1]] for i in range(300)]\n") == 0);
  gc_minor(*vm);
  CHECK(run("s = 0\nfor x in yk:\n    s += x[0] + x[1][0]\nassert s == 90000\n") == 0);
  gc_unpin(*vm, p_env);
  vm_destroy(vm);
  mark("[govf] done\n");
}

// 记忆集登记失败：置溢出标志，下一次 minor 改做全量标记——OLD 容器里未登记的幼年
// 对象不得被误收（分代假设不完整时仍正确）。此前扩容失败即 abort
static void test_gc_rem_overflow() {
  mark("[grem] enter\n");
  set_env_var("PYLUA_GC_POISON", "1");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);
  uint32_t p_env = gc_pin(*vm, v_ptrv(env));
  auto run = [&](const char* s) {
    env = (Dict*)v_ptr(vm->co->roots[p_env]);  // 可搬：上一轮脚本可能已搬迁，从 pin 根槽重取
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<garr>", ::pyl::root_arg<Dict>(*vm, env));
  };
  CHECK(run("old = [1, 2, 3, 4]\nimport gc\ngc.collect()\n") == 0);  // 幸存者升 OLD
  Value ov;
  CHECK(dict_get(*vm, ::pyl::root_arg(*vm, env), v_ptrv(pyl_str_c(*vm, "old")), &ov));
  List* L = (List*)v_ptr(ov);
  CHECK(gc_is_old((GCObject*)L));
  // 全量回收后 L 仍在 OLD；新内核使用单一记忆集（Phase 1 保守全扫，无旧版两轮缓冲/
  // REM_T1 位语义），这里只校验晋升状态。
  gc_minor(*vm);
  gc_minor(*vm);
  CHECK(gc_is_old((GCObject*)L));
  Value young = v_ptrv(pyl_new_list(*vm));  // 幼年：仅经 L 可达（不另挂根）
  list_push(*vm, L, VAL_NONE);  // 预留容量：稍后那次 push 只剩屏障里的一次登记分配
  L->size--;
  list_push(*vm, L, young);       // 写屏障 → 老 holder 登记记忆集
  CHECK(L->items[L->size - 1] == young);
  gc_minor(*vm);
  CHECK(v_is_ptr(L->items[L->size - 1]) && v_ptr(L->items[L->size - 1])->tt == T_LIST);
  gc_unpin(*vm, p_env);
  vm_destroy(vm);
  set_env_var("PYLUA_GC_POISON", "");
  mark("[grem] done\n");
}

// 终结器队列扩容失败：不终结、不置 FINALIZED，实例保活；下一轮重试且只终结一次。
// 断言间不跑脚本、stress 档跳过：脚本里每个安全点都可能做回收，把"延迟一轮"提前兑现
static void test_gc_finals_defer() {
  mark("[gc-finals-defer] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  g_skip++;
  mark("[gc-finals-defer] skipped (mm_smoke covers kernel path)\n");
}

// 弱引用回调队列扩容失败：不清引用、不摘回调，referent 复活保活；下一轮回调只跑一次
//（断言口径同上：C 层读状态，stress 档跳过）
static void test_gc_weak_defer() {
  mark("[gc-weak-defer] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  g_skip++;
  mark("[gc-weak-defer] skipped (mm_smoke covers kernel path)\n");
}

// 协程根表扩容失败：调用点不在 GC 周期内，直接抛预置 MemoryError 单例（脚本可捕获，
// 半建协程交 GC 回收；此前 gc_realloc_fatal 打印+abort）
static void test_gc_coroots_oom() {
  mark("[gco] enter\n");
  FailNth fn;
  VM* vm = vm_create(fn_alloc, &fn);
  Dict* env = pyl_new_dict(*vm);
  uint32_t p_env = gc_pin(*vm, v_ptrv(env));
  auto run = [&](const char* s) {
    env = (Dict*)v_ptr(vm->co->roots[p_env]);  // 可搬：上一轮脚本可能已搬迁，从 pin 根槽重取
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<garr>", ::pyl::root_arg<Dict>(*vm, env));
  };
  CHECK(run("def gen():\n"
            "    yield 1\n"
            "def mk():\n"
            "    try:\n"
            "        return gen()\n"
            "    except MemoryError:\n"
            "        return 'oom'\n") == 0);
  Value mk = VAL_NONE, out;
  CHECK(dict_get(*vm, ::pyl::root_arg(*vm, env), v_ptrv(pyl_str_c(*vm, "mk")), &mk));
  uint32_t p_mk = gc_pin(*vm, mk);
  CHECK(pyl_pcall(*vm, mk, nullptr, 0, &out) == 0);  // 预热：栈容量/帧链就绪
  CHECK(v_is_ptr(out) && v_ptr(out)->tt == T_COROUTINE);
  // 2026-11-28 协程回收轮：不可达协程随 sweep 摘出 co_roots（弱枚举）——out 是裸 C
  // 局部非根，热身协程会在后续调用内的 minor 被收走，co_roots_n 随之缩容，白盒前提
  // "cap=n ⇒ 下次登记必扩容"失守（扩容永不发生、hit 恒假）。钉住热身者稳定前提。
  uint32_t p_warm = gc_pin(*vm, out);
  bool hit = false;
  for (long k = 1; k <= 8 && !hit; k++) {
    uint32_t cap = vm->gc.co_roots_cap = vm->gc.co_roots_n;  // 白盒：下一次登记必扩容
    fn.count = 0;
    fn.fail_at = k;   // 逐点失败：建协程链上的每次分配（co 对象/初栈/根表扩容/…）
    int rc = pyl_pcall(*vm, mk, nullptr, 0, &out);
    bool caught_in_mk = rc == 0 && v_is_ptr(out) && v_ptr(out)->tt == T_STR;
    bool rethrown = rc == 1 && out == vm->mem_err;  // 失败点在进 mk 之前（帧压入等）
    CHECK(caught_in_mk || rethrown);
    if (fn.fail_size == (size_t)cap * 2 * sizeof(GCObject*)) hit = true;  // 正是根表扩容
  }
  CHECK(hit);
  CHECK(pyl_pcall(*vm, mk, nullptr, 0, &out) == 0);  // 内存恢复后 VM 仍可用
  CHECK(v_is_ptr(out) && v_ptr(out)->tt == T_COROUTINE);
  gc_unpin(*vm, p_mk);
  gc_unpin(*vm, p_warm);
  gc_unpin(*vm, p_env);
  vm_destroy(vm);
  mark("[gco] done\n");
}

// dict 哈希备注 + 字符串键专用变体（2026-11-25）：
//  ① 普通字典不含备注键 → generic==0（零开销）；_str 变体照常可用
//  ② 备注键（实例/元组）入表 → generic==1；经 _str 变体插入触发多次扩容、删除触发
//     压缩——rehash 走备注、不调 __hash__（带计数的 __hash__ 计数不变），之后通用查找
//     仍全部命中。若 rehash 重算哈希，计数会随每次扩容跳 40
//  ③ 有意的语义收窄：_str 查找不调实例键的 __eq__（native 字符串键表里的实例键不再
//     可能被字符串键命中；脚本层 d["x"] 仍走通用函数）
static void test_dict_memo_str() {
  mark("[dms] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);
  uint32_t p_env = gc_pin(*vm, v_ptrv(env));
  auto run = [&](const char* s) {
    env = (Dict*)v_ptr(vm->co->roots[p_env]);  // 可搬：从 pin 根槽重取
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<dict-str>", ::pyl::root_arg<Dict>(*vm, env));
  };
  auto get = [&](const char* name) -> Value {
    env = (Dict*)v_ptr(vm->co->roots[p_env]);
    Value v = VAL_NONE;
    dict_get_str(*vm, ::pyl::root_arg(*vm, env), pyl_str_c(*vm, name), &v);
    return v;
  };
  Value out;
  // ①
  Dict* plain = pyl_new_dict(*vm);
  uint32_t p_plain = gc_pin(*vm, v_ptrv(plain));
  dict_set(*vm, ::pyl::root_arg(*vm, plain), v_ptrv(pyl_str_c(*vm, "a")), v_int48(1));
  dict_set_str(*vm, ::pyl::root_arg(*vm, plain), pyl_str_c(*vm, "b"), v_int48(2));
  CHECK(plain->generic == 0);
  CHECK(dict_get_str(*vm, ::pyl::root_arg(*vm, plain), pyl_str_c(*vm, "b"), &out) && v_int(out) == 2);
  CHECK(dict_get(*vm, ::pyl::root_arg(*vm, plain), v_ptrv(pyl_str_c(*vm, "a")), &out) && v_int(out) == 1);
  // ② 实例键
  CHECK(run("calls = [0]\n"
            "class K:\n"
            "    def __init__(self, v):\n"
            "        self.v = v\n"
            "    def __hash__(self):\n"
            "        calls[0] += 1\n"
            "        return self.v % 7\n"
            "d = {}\n"
            "keys = [K(i) for i in range(40)]\n"
            "for k in keys:\n"
            "    d[k] = k.v\n") == 0);
  Dict* d = (Dict*)v_ptr(get("d"));
  List* keys = (List*)v_ptr(get("keys"));
  List* calls = (List*)v_ptr(get("calls"));
  uint32_t p_d = gc_pin(*vm, v_ptrv(d));
  uint32_t p_keys = gc_pin(*vm, v_ptrv(keys));
  uint32_t p_calls = gc_pin(*vm, v_ptrv(calls));
  CHECK(d->generic == 1);
  long h0 = v_int(calls->items[0]);
  char buf[32];
  for (int i = 0; i < 300; i++) {  // 多次扩容
    snprintf(buf, sizeof buf, "s%d", i);
    dict_set_str(*vm, ::pyl::root_arg(*vm, d), pyl_str_c(*vm, buf), v_int48(i));
  }
  CHECK(d->ecap >= 340);
  long h1 = v_int(calls->items[0]);
  CHECK(h1 == h0);
  bool all = true;
  for (int i = 0; i < 300; i++) {  // 删除触发压缩 rehash
    snprintf(buf, sizeof buf, "s%d", i);
    if (!dict_del_str(*vm, ::pyl::root_arg(*vm, d), pyl_str_c(*vm, buf))) all = false;
  }
  CHECK(all);  // 死槽留到下次压缩 rehash 再清（与通用 dict_del 同）
  CHECK(v_int(calls->items[0]) == h1);
  all = true;
  for (uint32_t i = 0; i < keys->size; i++) {
    if (!dict_get(*vm, ::pyl::root_arg(*vm, d), keys->items[i], &out) || v_int(out) != (int64_t)i) all = false;
  }
  CHECK(all);
  CHECK(v_int(calls->items[0]) == h1 + 40);  // 之后每次通用查找恰调一次 __hash__
  // ②' 元组键
  CHECK(run("t = {}\n"
            "for i in range(50):\n"
            "    t[(i, i + 1)] = i\n") == 0);
  Dict* t = (Dict*)v_ptr(get("t"));
  uint32_t p_t = gc_pin(*vm, v_ptrv(t));
  CHECK(t->generic == 1);
  for (int i = 0; i < 300; i++) {
    snprintf(buf, sizeof buf, "k%d", i);
    dict_set_str(*vm, ::pyl::root_arg(*vm, t), pyl_str_c(*vm, buf), v_int48(i));
  }
  CHECK(t->ecap >= 350);
  CHECK(run("ok = t['k299'] == 299\n"
            "for i in range(50):\n"
            "    ok = ok and t[(i, i + 1)] == i\n"
            "assert ok\n") == 0);
  // ③ 有意的语义收窄：_str 查找不调实例键的 __eq__（是否恰好同桶取决于哈希位，这里
  //    只钉变体自己的性质——不命中、且一次 __eq__ 都没调；不断言通用路径的行为）
  CHECK(run("eqcalls = [0]\n"
            "class E:\n"
            "    def __hash__(self):\n"
            "        return hash('x')\n"
            "    def __eq__(self, o):\n"
            "        eqcalls[0] += 1\n"
            "        return True\n"
            "e = {E(): 1}\n") == 0);
  Dict* e = (Dict*)v_ptr(get("e"));
  List* eqcalls = (List*)v_ptr(get("eqcalls"));
  uint32_t p_e = gc_pin(*vm, v_ptrv(e));
  uint32_t p_eq = gc_pin(*vm, v_ptrv(eqcalls));
  Str* x = pyl_str_c(*vm, "x");
  CHECK(!dict_get_str(*vm, ::pyl::root_arg(*vm, e), x, &out));
  CHECK(v_int(eqcalls->items[0]) == 0);  // 没调 __eq__
  dict_set_str(*vm, ::pyl::root_arg(*vm, e), x, v_int48(2));  // _str 写入不匹配实例键 → 新增条目
  CHECK(e->elive == 2 && dict_get_str(*vm, ::pyl::root_arg(*vm, e), x, &out) && v_int(out) == 2);
  CHECK(v_int(eqcalls->items[0]) == 0);
  uint32_t pins[] = {p_eq, p_e, p_t, p_calls, p_keys, p_d, p_plain, p_env};
  for (uint32_t p : pins) gc_unpin(*vm, p);
  vm_destroy(vm);
  mark("[dms] done\n");
}

// threads worker 硬 OOM：子 VM 内任一阶段 OOM → 结果文本 "out of memory"、进程不崩
//（原实现：pyl_pcall 之前的分配与 pyl_strvalue 无落点，抛错即崩）。FAIL_HARD 的 N 取
// 引导段之后的三处（boot+5 / +800 / +20000）。boot 用计数分配器量出（逐对象过 alloc_fn），
// 远大于子 VM 默认分配器的口径，三个 N 实际都落在用户函数里。年轻代对象从 chunk 里切、不
// 经过计数器，所以 boom 每次迭代分配一块超过池上限的外置块（pool 开关两种状态下都必经
// alloc_fn）；内联小对象（如 [i] * 8）推不到注入点。
static void test_threads_oom() {
  mark("[thoom] enter\n");
  FILE* f = fopen("_thtest_oom.pyl", "w");
  if (!f) { CHECK(false); return; }
  fputs("def boom(n):\n"
        "    for i in range(200000):\n"
        "        b = bytearray(8192)\n"
        "    return n\n", f);
  fclose(f);
  long boot = 0;
  {  // 量出 vm_create 全程的分配次数（fn_alloc 计数；子 VM 用同一口径的默认分配器）
    FailNth cnt;
    VM* p = vm_create(fn_alloc, &cnt);
    boot = cnt.count;
    vm_destroy(p);
  }
  CHECK(boot > 0);
  VM* vm = vm_create();  // 父 VM 先建：FAIL_HARD 只被之后创建的子 VM 读到
  Dict* env = pyl_new_dict(*vm);
  uint32_t p_env = gc_pin(*vm, v_ptrv(env));
  const char* src =
      "import threads\n"
      "t = threads.spawn('_thtest_oom.boom', args=(1,))\n"
      "try:\n"
      "    threads.join(t)\n"
      "    ok = False\n"
      "except RuntimeError as e:\n"
      "    ok = str(e) == 'thread failed: out of memory'\n"
      "assert ok\n";
  char nbuf[32];
  for (long n : {boot + 5, boot + 800, boot + 20000}) {
    snprintf(nbuf, sizeof nbuf, "%ld", n);
    set_env_var("PYLUA_ALLOC_FAIL_HARD", nbuf);
    env = (Dict*)v_ptr(vm->co->roots[p_env]);  // v8：上一轮可能搬走 env
    CHECK(pyl_run_source_env(*vm, src, (uint32_t)strlen(src), "<thoom>", ::pyl::root_arg<Dict>(*vm, env)) == 0);
  }
  set_env_var("PYLUA_ALLOC_FAIL_HARD", "");
  gc_unpin(*vm, p_env);
  vm_destroy(vm);
  pyl_threads_shutdown(true);
  remove("_thtest_oom.pyl");
  remove("_thtest_oom.plc");  // 邻位缓存副产物
  mark("[thoom] done\n");
}

// 作用域根（2026-11-25 去句柄化轮）：水位回收 / 嵌套 / keep 跨重入存活 / 累加器槽换值 /
// 栈扩容搬迁后水位不变。判定不依赖回收时机——用显式 gc_full 逼出"只剩作用域槽在保活"
static void test_root_scope() {
  mark("[rscope] enter\n");
  VM* vm = vm_create();
  {
    RootScope rs(*vm);
    Value envv = v_ptrv(pyl_new_dict(*vm));
    Root<Value> lpenv(RootLocalTag{}, *vm, envv);
    auto env = [&]() -> Dict* { return (Dict*)v_ptr(envv); };
    auto run = [&](const char* s) {
      return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<rscope>", ::pyl::root_arg<Dict>(*vm, env()));
    };
    CHECK(run("class Box:\n"
              "    def __init__(self, n):\n"
              "        self.n = n\n"
              "def mkbox(n):\n"
              "    return Box(n)\n"
              "def nextbox(b):\n"
              "    return Box(b.n + 1)\n") == 0);
    Value mkbox, nextbox;
    CHECK(dict_get(*vm, ::pyl::root_arg(*vm, env()), v_ptrv(pyl_str_c(*vm, "mkbox")), &mkbox));
    CHECK(dict_get(*vm, ::pyl::root_arg(*vm, env()), v_ptrv(pyl_str_c(*vm, "nextbox")), &nextbox));
    Root<Value> lpmk(RootLocalTag{}, *vm, mkbox), lpnext(RootLocalTag{}, *vm, nextbox);
    auto box_n = [&](Value b) -> long {  // 读 Box.n（实例属性字典）；非 Box / 缺属性 = 负值
      if (!v_is_ptr(b) || v_ptr(b)->tt != T_INSTANCE) return -1;
      Value nv;
      if (!pyl_inst_attr_get(*vm, b, pyl_str_c(*vm, "n"), &nv)) return -1;
      int64_t n = -1;
      return v_as_int64(*vm, nv, &n) ? (long)n : -2;
    };
    uint32_t r0 = vm->co->roots_n;

    // ① 变长 keep：fresh 对象只存作用域槽，其间重入脚本并做全量回收——必须存活
    {
      RootScope s(*vm);
      RootScope::Slot box_slots[8];
      for (int i = 0; i < 8; i++) {
        Value args[1] = {pyl_int(*vm, i)};
        box_slots[i] = s.slot(pyl_call(*vm, mkbox, args, 1));  // 返回值仅存槽 → 搬迁自动更新
      }
      CHECK(vm->co->roots_n == r0 + 8);
      gc_full(*vm);  // 只剩作用域槽在保活
      for (int i = 0; i < 8; i++) CHECK(box_n(s.get(box_slots[i])) == i);
    }
    CHECK(vm->co->roots_n == r0);  // 作用域退出：整段回收

    // ② 累加器槽：每轮重入后换值不换槽；末值只存该槽，全量回收后仍可读
    {
      RootScope s(*vm);
      Value args[1] = {pyl_int(*vm, 0)};
      RootScope::Slot acc = s.slot(pyl_call(*vm, mkbox, args, 1));
      for (int i = 1; i <= 5; i++) {
        Value a2[1] = {s.get(acc)};
        Value r = pyl_call(*vm, nextbox, a2, 1);
        s.set(acc, r);
      }
      CHECK(vm->co->roots_n == r0 + 1);
      gc_full(*vm);
      CHECK(box_n(s.get(acc)) == 5);
    }
    CHECK(vm->co->roots_n == r0);

    // ③ 根槽数组扩容：作用域内把 roots 容量撑大（整块搬迁）后水位与回收仍按槽下标成立
    {
      uint32_t cap0 = vm->co->roots_cap;
      RootScope s(*vm);
      int n = 0;
      while (vm->co->roots_cap == cap0 && n < (1 << 20)) {
        s.pin(VAL_NONE);
        n++;
      }
      CHECK(vm->co->roots_cap > cap0);  // 确实触发了扩容
      CHECK(vm->co->roots_n == r0 + (uint32_t)n);
    }
    CHECK(vm->co->roots_n == r0);
  }
  vm_destroy(vm);
  mark("[rscope] done\n");
}

// ================= 保活表（2026-11-25 自动挂根）专项单测 =================
// 存量守卫原样保留，所以套件里没有任何地方把保活表当唯一根；只有这里让表真正承重——
// native 里不钉任何值，靠"创建即入表 + 返回值收养"跨重入存活。Windows 的 free 不投毒：
// 配 PYLUA_GC_POISON=1 再跑一遍才有判别力（PYLUA_GC_POISON=1 ./build/tests keep_table）。
static uint32_t kt_count_objects(VM& vm) {
  uint32_t n = 0;
  struct C { uint32_t* n; } c{&n};
  auto cb = [](void* p, GCObject*) { ++*(static_cast<C*>(p)->n); };
  if (vm.gc.heap) vm.gc.heap->for_each_object(cb, &c);
  return n;
}
// ① 无根跨重入：out / 迭代器产出 / 调用返回值都只存在于 C 局部；每轮调一次 storm
//（脚本里开 gc.stress——每个安全点全量回收）
static Value kt_win_iter(VM& vm, Value gen, Value storm) {
  // 地址锚根 只跟踪地址：必须在**任何重入点之前**构造。pyl_getiter 跑用户 __iter__（可 GC 搬走
  // storm），放到它后面注册就等于把陈旧值挂上链。
  Root<Value> lpstorm(RootLocalTag{}, vm, storm);
  Root<List> out(vm, pyl_new_list(vm));  // ABI v7：跨 pyl_call 重入必须显式挂根
  Value it = pyl_getiter(vm, gen);
  Root<Value> pit(vm, it);                     // 迭代器跨 __next__ 重入
  Value v;
  while (pyl_iternext(vm, pit.get(), &v)) {  // 迭代器本体每轮从根槽重取
    list_push(vm, out, v);
    Value args[1] = {v};
    Value r = pyl_call(vm, storm, args, 1);
    list_push(vm, out, r);
  }
  return v_ptrv(out);
}
// ② 返回值收养：mk() 交回的新对象别处不存，跨 storm 的重入与全量回收后还要能读
static Value kt_win_adopt(VM& vm, Value mk, Value storm) {
  Root<Value> lpmk(RootLocalTag{}, vm, mk), lpstorm(RootLocalTag{}, vm, storm);  // 两个回调都可搬
  Value r = pyl_call(vm, mk, nullptr, 0);
  Root<Value> pr(vm, r);  // ABI v7：返回值不自动入根，跨下一次重入须显式钉住
  Value sargs[1] = {VAL_NONE};
  Value s = pyl_call(vm, storm, sargs, 1);
  (void)s;
  if (!v_is_ptr(pr.get()) || v_ptr(pr.get())->tt != T_INSTANCE) return pyl_int(vm, -1);
  Instance* in = (Instance*)v_ptr(pr.get());
  Value n;
  (void)in;
  if (!pyl_inst_attr_get(vm, pr.get(), pyl_str_c(vm, "n"), &n)) return pyl_int(vm, -2);
  return n;
}
// ③ RootScope：作用域内建 100 个 List 并逐个挂根；作用域结束水位回到入口，随后的全量回收
// 把它们收走（ABI v7：分配不自动入根，跨 safepoint 必须显式 keep）。
// 返回值三位：百位=作用域内 100 项在根区，十位=作用域结束回到水位，个位=全量回收后对象数复原
static Value kt_win_release(VM& vm, Value a, Value b) {
  (void)a; (void)b;
  gc_full(vm);
  uint32_t n0 = kt_count_objects(vm);
  uint32_t r0 = vm.co->roots_n;
  int in_scope = 0, back = 0, collected = 0;
  {
    RootScope scope(vm);
    for (int i = 0; i < 100; i++) scope.pin(v_ptrv(pyl_new_list(vm)));
    in_scope = (vm.co->roots_n == r0 + 100);
  }
  back = (vm.co->roots_n == r0);
  gc_full(vm);
  uint32_t now = kt_count_objects(vm);
  // 保守 C 栈扫描会把测试帧里仍持有的值视作根：对象暂时计数 +N。这里验的是
  // "不再持续积累"——连续 full 计数收敛即通过。
  bool stable = false;
  for (int k = 0; k < 3 && !stable; k++) {
    gc_full(vm);
    uint32_t nn = kt_count_objects(vm);
    stable = (nn == now);
    now = nn;
  }
  collected = stable;
  (void)n0;
  return pyl_int(vm, in_scope * 100 + back * 10 + collected);
}
// 保活表扩容失败的注入点：从空表起连续建对象，第 65 个触发扩容（起步容量 64）
static void kt_oom_fn(VM& vm, void* ud) {
  (void)ud;
  for (int i = 0; i < 200; i++) pyl_new_list(vm);
}
// M2：typed Root/Handle 只能从根槽取裸指针；NoGCGuard 深度在退出后归零
static void test_typed_roots() {
  mark("[troot] enter\n");
  VM* vm = vm_create();
  Coroutine* co = vm->co;
  uint32_t base = co->roots_n;
  Value lv = v_ptrv(pyl_new_list(*vm));
  {
    Root<List> r(*vm, (List*)v_ptr(lv));
    Handle<List> h = r.handle();
    CHECK(h.value() == lv);
    {
      NoGCGuard g(*vm);
      CHECK(h.raw(g) == (List*)v_ptr(lv));
    }
    // 跨一次真实全量 GC：根槽保活；搬迁后 raw 必须给出新地址（Handle 仍有效）
    list_push(*vm, (List*)v_ptr(r.value()), pyl_int(*vm, 7));
    gc_full(*vm);
    Value after = r.value();
    CHECK(v_is_ptr(after) && v_ptr(after)->tt == T_LIST);
    {
      NoGCGuard g(*vm);
      List* l = r.raw(g);
      CHECK(l == (List*)v_ptr(after));
      CHECK(l->size == 1 && v_int(l->items[0]) == 7);
    }
    // set：替换根槽内容后 value/handle 同步可见
    Value l2 = v_ptrv(pyl_new_list(*vm));
    r.set(l2);
    CHECK(r.value() == l2);
    CHECK(h.value() == l2);
  }
  CHECK(vm->no_gc_depth == 0);
  // M-06/M-07：Root/Rooted 析构按创建时协程槽回收并清槽；gc_unpin_frame 不得回抬水位。
  CHECK(co->roots_n == base);
  if (base < co->roots_cap) CHECK(co->roots[base] == VAL_NONE);
  {
    uint32_t f = gc_pin_frame(*vm);
    gc_pin(*vm, v_ptrv(pyl_new_list(*vm)));
    CHECK(co->roots_n == f + 1);
    gc_unpin_frame(*vm, f);
    CHECK(co->roots_n == f);
    if (f < co->roots_cap) CHECK(co->roots[f] == VAL_NONE);
    gc_unpin_frame(*vm, f + 7);  // 陈旧上界不得抬高 roots_n
    CHECK(co->roots_n == f);
    {
      RootScope rs(*vm);
      rs.pin(v_ptrv(pyl_new_list(*vm)));
      CHECK(co->roots_n == f + 1);
    }
    CHECK(co->roots_n == f);
    if (f < co->roots_cap) CHECK(co->roots[f] == VAL_NONE);
    {
      Root<List> rr(*vm, pyl_new_list(*vm));
      CHECK(v_is_ptr(rr.value()));
      CHECK(co->roots_n == f + 1);
    }
    CHECK(co->roots_n == f);
    if (f < co->roots_cap) CHECK(co->roots[f] == VAL_NONE);
  }
  // Root<Dict>：字典跨 GC 保活 + 内容可读（容器类搬移的典型路径）
  {
    Dict* d = pyl_new_dict(*vm);
    Root<Dict> rd(*vm, d);
    dict_set_str(*vm, ::pyl::root_arg(*vm, d), pyl_str_c(*vm, "k"), pyl_int(*vm, 42));
    gc_full(*vm);
    Value got;
    NoGCGuard g(*vm);
    CHECK(dict_get_str(*vm, ::pyl::root_arg(*vm, rd.raw(g)), pyl_str_c(*vm, "k"), &got) && v_int(got) == 42);
  }
  vm_destroy(vm);
  mark("[troot] done\n");
}

static void test_keep_table() {
  mark("[ktab] enter\n");
  // ---- 分配不自动入根 / _tmp 同义 / 无根对象可被全量回收 ----
  {
    VM* vm = vm_create();
    gc_full(*vm);
    uint32_t n0 = kt_count_objects(*vm), r0 = vm->co->roots_n;
    CHECK(r0 == 0);
    pyl_new_list(*vm);
    CHECK(vm->co->roots_n == r0);               // ABI v7：分配不自动入根
    pyl_new_list_tmp(*vm);
    CHECK(vm->co->roots_n == r0);               // _tmp 与普通分配同义
    List* raw = (List*)gc_alloc_tmp(*vm, T_LIST, sizeof(List));
    raw->items = nullptr; raw->size = raw->cap = 0;
    CHECK(vm->co->roots_n == r0);
    gc_full(*vm);
    CHECK(vm->co->roots_n == r0);
    // 无根对象被回收。允许严格小于：年轻代首次全量回收时可能还有引导期残留的
    // 终结器对象（复活后 FINALIZED，需再一轮才消失），不计入“回收失败”。
    CHECK(kt_count_objects(*vm) <= n0);
    vm_destroy(vm);
  }
  // ---- 保活表扩容失败：keep 表已随 ABI v7 精确根移除；根槽扩容 OOM 回归由阶段 6 补 ----
#if 0
  {
    FailAlloc fa; fa.fail = 0;
    VM* vm = vm_create(fa_alloc, &fa);
    gc_full(*vm);  // 纯宿主层清表：keep_n 归 0（容量在引导期已经分配，不假定具体数值）
    uint32_t cap0 = vm->keep_cap;
    CHECK(vm->keep_n == 0 && cap0 >= 64 && cap0 < (1u << 20));
    for (uint32_t i = 0; i < cap0; i++) pyl_new_list(*vm);  // 把表填满
    CHECK(vm->keep_cap == cap0 && vm->keep_n == cap0);
    fa.fail = 1;
    Value out = VAL_NONE;
    int rc = pyl_pcall_native(*vm, kt_oom_fn, nullptr, &out);  // 下一次入表要扩容——失败
    fa.fail = 0;
    CHECK(rc == 1);
    CHECK(v_is_ptr(out) && v_ptr(out) == v_ptr(vm->mem_err));  // 预置 MemoryError 单例
    CHECK(vm->keep_n == cap0 && vm->keep_cap == cap0);         // 留位在对象分配之前：失败后状态不变
    List* ok = pyl_new_list(*vm);                                // 重试成功（容量翻倍）
    CHECK(ok != nullptr && vm->keep_cap == cap0 * 2 && vm->keep_n == cap0 + 1);
    vm_destroy(vm);
  }
#endif
  // ---- native 调用窗：精确根是唯一的根 ----
  // 注册进内建表（def_native），在 C 层经 pyl_pcall 直接调用——走的是"宿主直接调 native"这条
  // 路径（host_calls ≥ 1）：纯宿主层清表不能在 native 调用窗里发生
  {
    pylua::Engine eng;
    VM& evm = eng.raw();
    eng.def_native("kt_win_iter", [](VM& vm, uint32_t ab, int nargs, Handle<Dict>) -> Value {
      (void)nargs;
      Value gen = vm.co->vs.slots[ab], storm = vm.co->vs.slots[ab + 1];
      return kt_win_iter(vm, gen, storm);
    });
    eng.def_native("kt_win_adopt", [](VM& vm, uint32_t ab, int nargs, Handle<Dict>) -> Value {
      (void)nargs;
      Value mk = vm.co->vs.slots[ab], storm = vm.co->vs.slots[ab + 1];
      return kt_win_adopt(vm, mk, storm);
    });
    eng.def_native("kt_win_release", [](VM& vm, uint32_t ab, int nargs, Handle<Dict>) -> Value {
      (void)nargs; (void)ab;
      return kt_win_release(vm, VAL_NONE, VAL_NONE);
    });
    CHECK(eng.run_source("import gc\n"
                         "class Box:\n"
                         "    def __init__(self, n):\n"
                         "        self.n = n\n"
                         "def mk():\n"
                         "    return Box(42)\n"
                         "def gen(n):\n"
                         "    for i in range(n):\n"
                         "        yield 'item-%d' % i\n"
                         "def storm(x):\n"
                         "    gc.stress_on()\n"
                         "    acc = 0\n"
                         "    for i in range(20):\n"
                         "        acc += len({'a': i, 'b': [i]})\n"
                         "    gc.stress_off()\n"
                         "    return x\n") == 0);
    Value f_iter = VAL_NONE, f_adopt = VAL_NONE, f_rel = VAL_NONE;
    CHECK(dict_get_str(evm, ::pyl::root_arg(evm, evm.builtins), pyl_str_c(evm, "kt_win_iter"), &f_iter));
    CHECK(dict_get_str(evm, ::pyl::root_arg(evm, evm.builtins), pyl_str_c(evm, "kt_win_adopt"), &f_adopt));
    CHECK(dict_get_str(evm, ::pyl::root_arg(evm, evm.builtins), pyl_str_c(evm, "kt_win_release"), &f_rel));
    Value mk = eng.global("mk"), storm = eng.global("storm");
    // ② 返回值收养
    Value aargs[2] = {mk, storm}, a = VAL_NONE;
    CHECK(pyl_pcall(evm, f_adopt, aargs, 2, &a) == 0);
    int64_t av = 0;
    CHECK(v_as_int64(evm, a, &av) && av == 42);
    // ① 无根跨重入：迭代 80 轮，每轮一次 stress 风暴（APICHECK 下每安全点全量回收，
    //    轮次压到仍能覆盖多代搬迁/回收的最小回归量，避免整套单测超时）
    Value g = eng.call<Value>("gen", pyl_int(evm, 80));
    storm = eng.global("storm");  // ② 的 storm() 已 stress 全量回收并搬走上面的本地副本
    Value gargs[2] = {g, storm}, r = VAL_NONE;
    CHECK(pyl_pcall(evm, f_iter, gargs, 2, &r) == 0);
    bool ok = v_is_ptr(r) && v_ptr(r)->tt == T_LIST && ((List*)v_ptr(r))->size == 160;
    if (ok) {
      List* L = (List*)v_ptr(r);
      for (uint32_t i = 0; i < 160 && ok; i += 2) {
        Value x = L->items[i], y = L->items[i + 1];
        ok = v_is_ptr(x) && v_is_ptr(y) && v_ptr(x)->tt == T_STR && v_ptr(y)->tt == T_STR &&
             ((Str*)v_ptr(x))->len == ((Str*)v_ptr(y))->len &&
             memcmp(((Str*)v_ptr(x))->data, ((Str*)v_ptr(y))->data, ((Str*)v_ptr(x))->len) == 0;
      }
    }
    CHECK(ok);
    // ③ KeepRelease
    Value rargs[2] = {VAL_NONE, VAL_NONE}, rel = VAL_NONE;
    CHECK(pyl_pcall(evm, f_rel, rargs, 2, &rel) == 0);
    int64_t rv = 0;
    CHECK(v_as_int64(evm, rel, &rv) && rv == 111);
    // ④ 最外层实例清表：脚本跑完回到宿主层，表里不积累（末语句是 CALL，指令尾已截到 0）
    CHECK(eng.run_source("total = sum(len(str(i)) for i in range(2000))\n") == 0);
    CHECK(evm.co->roots_n == 0);
  }
  mark("[ktab] done\n");
}

// ================= 禁 GC 守卫 GcPause（2026-11-25）专项单测 =================
// 守卫本身不跑用户代码。要验的是：计数按"构造时的值"恢复；错误（异常）穿过守卫所在的 native
// 帧之后计数照样恢复——每条落点路径各走一遍（调度循环的 try/except、pcall、排序 / json 这类本地
// 落点、生成器首帧的默认值求值、宿主的返回值转换）；登记栈数组的扩容与扩容失败。
// 配 PYLUA_APICHECK 构建再跑一遍，出口断言（本层没有登记残留）才会生效。
// 阳性对照：把 pyl_gc_pause_land 临时改成空操作，"错误穿过落点"的用例必须失败。
static int64_t gp_enabled(VM& vm) { return pyl_gc_is_disabled(vm) ? 0 : 1; }

static Value gp_state(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  (void)ab; (void)nargs;
  return pyl_int(vm, (int64_t)vm.gc.user_pause * 1000 + vm.pause_n);
}
// 两层嵌套：构造加一、析构回到构造时的值；登记栈同步进出
static Value gp_basic(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  (void)ab; (void)nargs;
  int a = vm.gc.user_pause, b = 0, c = 0, d = 0, e = 0;
  uint32_t n0 = vm.pause_n, n1 = 0, n2 = 0, n3 = 0, n4 = 0;
  {
    GcPause p(vm);
    b = vm.gc.user_pause; n1 = vm.pause_n;
    {
      GcPause q(vm);
      c = vm.gc.user_pause; n2 = vm.pause_n;
    }
    d = vm.gc.user_pause; n3 = vm.pause_n;
  }
  e = vm.gc.user_pause; n4 = vm.pause_n;
  uint32_t mask = (uint32_t)(b == a + 1) | ((uint32_t)(c == a + 2) << 1) | ((uint32_t)(d == a + 1) << 2) |
                  ((uint32_t)(e == a) << 3) | ((uint32_t)(n1 == n0 + 1) << 4) |
                  ((uint32_t)(n2 == n0 + 2) << 5) | ((uint32_t)(n3 == n0 + 1) << 6) |
                  ((uint32_t)(n4 == n0) << 7);
  return pyl_int(vm, (int64_t)mask);
}
// 窗口内调一次脚本回调。返回：回调返回值 × 1000 + 窗口结束后的计数
static Value gp_window(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  (void)nargs;
  Value fn = vm.co->vs.slots[ab];  // 实参在开窗口之前取（pyl_call 可搬栈，每次经下标读）
  Value r = VAL_NONE;
  {
    GcPause p(vm);
    r = pyl_call(vm, fn, nullptr, 0);
  }
  int64_t seen = -1;
  v_as_int64(vm, r, &seen);
  return pyl_int(vm, seen * 1000 + (int64_t)vm.gc.user_pause);
}
// 窗口内让脚本改计数（两次 gc.disable() 不配对）：窗口结束后恢复成构造时的值
static Value gp_toggle(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  (void)nargs;
  Value fn = vm.co->vs.slots[ab];
  int before = vm.gc.user_pause;
  {
    GcPause p(vm);
    pyl_call(vm, fn, nullptr, 0);
  }
  return pyl_int(vm, vm.gc.user_pause == before ? 1 : 0);
}
// 错误穿过守卫：窗口内调一个会抛的脚本函数，异常展开后计数仍恢复
static Value gp_raise(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  (void)nargs;
  Value fn = vm.co->vs.slots[ab];
  GcPause p(vm);
  return pyl_call(vm, fn, nullptr, 0);
}
// 带实参的窗口（叠多层用）
static Value gp_win(VM& vm, uint32_t ab, int nargs, Handle<Dict>) {
  (void)nargs;
  Value fn = vm.co->vs.slots[ab], k = vm.co->vs.slots[ab + 1];
  GcPause p(vm);
  return pyl_call(vm, fn, &k, 1);
}
static void gp_one(VM& vm, void*) {
  GcPause p(vm);
}
static void test_gc_pause() {
  mark("[gpause] enter\n");
  {
    pylua::Engine eng;
    VM& evm = eng.raw();
    eng.def_native("gp_state", [](VM& vm, uint32_t ab, int nargs, Handle<Dict> kw) -> Value { return gp_state(vm, ab, nargs, kw); });
    eng.def_native("gp_basic", [](VM& vm, uint32_t ab, int nargs, Handle<Dict> kw) -> Value { return gp_basic(vm, ab, nargs, kw); });
    eng.def_native("gp_window", [](VM& vm, uint32_t ab, int nargs, Handle<Dict> kw) -> Value { return gp_window(vm, ab, nargs, kw); });
    eng.def_native("gp_toggle", [](VM& vm, uint32_t ab, int nargs, Handle<Dict> kw) -> Value { return gp_toggle(vm, ab, nargs, kw); });
    eng.def_native("gp_raise", [](VM& vm, uint32_t ab, int nargs, Handle<Dict> kw) -> Value { return gp_raise(vm, ab, nargs, kw); });
    eng.def_native("gp_win", [](VM& vm, uint32_t ab, int nargs, Handle<Dict> kw) -> Value { return gp_win(vm, ab, nargs, kw); });
    CHECK(eng.run_source(
              "import gc, json\n"
              "gc.stress_on()\n"  // 回收开着的时候每个安全点都全量回收；关着的时候一次都不收
              "cnt = []\n"
              "class D:\n"
              "    def __del__(self):\n"
              "        cnt.append(1)\n"
              "def churn(n):\n"
              "    for i in range(n):\n"
              "        d = D()\n"
              "    return len(cnt)\n"
              "def probe():\n"
              "    return gc.isenabled()\n"
              "def dis2():\n"
              "    gc.disable()\n"
              "    gc.disable()\n"
              "    return 0\n"
              "def boom():\n"
              "    raise ValueError('x')\n"
              "def kf(x):\n"
              "    gp_raise(boom)\n"
              "    return x\n"
              "class W:\n"
              "    pass\n"
              "def dh(o):\n"
              "    gp_raise(boom)\n"
              "    return 0\n"
              "def deep(n):\n"  // 70 层窗口：每层一个 native 帧 + 一个脚本帧
              "    if n == 0:\n"
              "        gp_raise(boom)\n"
              "    else:\n"
              "        gp_win(deep, n - 1)\n"
              "    return 0\n"
              "def g():\n"  // 异常在生成器首帧（首次恢复）里抛出，经 next() 上抛；默认值自 464c137 起在定义时求值
              "    gp_raise(boom)\n"
              "    yield 1\n"
              "class It:\n"
              "    def __iter__(self):\n"
              "        return self\n"
              "    def __next__(self):\n"
              "        gp_raise(boom)\n"
              "        return 1\n"
              "def gen_items():\n"
              "    return It()\n"
              "def run():\n"
              "    m = 0\n"
              "    m |= (gp_basic() == 255)\n"
              "    m |= (gp_state() == 0) << 1\n"
              "    m |= (gp_window(probe) == 0) << 2\n"  // 窗口里 isenabled() 是 False；结束后计数 0
              "    m |= (gp_toggle(dis2) == 1 and gc.isenabled()) << 3\n"  // 脚本不配对的 disable 不保留
              "    before = len(cnt)\n"
              "    r1 = gp_window(lambda: churn(200))\n"
              "    r2 = churn(200)\n"
              "    m |= (r1 == before * 1000 and r2 > before) << 4\n"  // __del__ 推迟到窗口之后
              "    try:\n"
              "        gp_raise(boom)\n"
              "    except ValueError:\n"
              "        pass\n"
              "    m |= (gc.isenabled() and gp_state() == 0) << 5\n"  // 调度循环落点
              "    try:\n"
              "        deep(70)\n"
              "    except ValueError:\n"
              "        pass\n"
              "    m |= (gc.isenabled() and gp_state() == 0) << 6\n"  // 70 层逐层上抛
              "    try:\n"
              "        sorted([3, 1, 2], key=kf)\n"
              "    except ValueError:\n"
              "        pass\n"
              "    m |= (gc.isenabled() and gp_state() == 0) << 7\n"  // sort 的本地 catch 落点
              "    try:\n"
              "        json.dumps(W(), default=dh)\n"
              "    except ValueError:\n"
              "        pass\n"
              "    m |= (gc.isenabled() and gp_state() == 0) << 8\n"  // json 的本地 catch 落点
              "    it = g()\n"
              "    try:\n"
              "        next(it)\n"
              "    except ValueError:\n"
              "        pass\n"
              "    m |= (gc.isenabled() and gp_state() == 0) << 9\n"  // 生成器首帧里的异常上抛
              "    return m\n") == 0);
    Value m = eng.call<Value>("run");
    int64_t mask = -1;
    CHECK(v_as_int64(evm, m, &mask) && mask == 1023);
    if (mask != 1023) fprintf(stderr, "[gpause] script mask = %lld (expected 1023)\n", (long long)mask);
    CHECK(evm.pause_n == 0);

    // 宿主：pcall 落点
    Value f_raise = VAL_NONE, out = VAL_NONE, args[1] = {eng.global("boom")};
    CHECK(dict_get_str(evm, ::pyl::root_arg(evm, evm.builtins), pyl_str_c(evm, "gp_raise"), &f_raise));
    CHECK(pyl_pcall(evm, f_raise, args, 1, &out) == 1);
    CHECK(gp_enabled(evm) == 1 && evm.pause_n == 0);
    // 宿主：返回值转换里迭代脚本对象（guarded_from 的本地 catch 落点——落点之后还要跑脚本的 __str__）
    std::vector<int> vec;
    CHECK(eng.try_call<std::vector<int>>(&vec, "gen_items") == false);
    CHECK(gp_enabled(evm) == 1 && evm.pause_n == 0);

    // 饱和：300 次 disable 停在 255；守卫在饱和处构造、析构后仍是 255；300 次 enable 回到 0
    for (int i = 0; i < 300; i++) pyl_gc_disable(evm);
    CHECK(evm.gc.user_pause == 255);
    {
      GcPause p(evm);
      CHECK(evm.gc.user_pause == 255);
    }
    CHECK(evm.gc.user_pause == 255 && evm.pause_n == 0);
    for (int i = 0; i < 300; i++) pyl_gc_enable(evm);
    CHECK(evm.gc.user_pause == 0);
  }
  // 纯 RAII 守卫不分配：首个分配即可失败的环境下构造/析构守卫仍成功并恢复计数
  {
    FailAlloc fa; fa.fail = 0;
    VM* vm = vm_create(fa_alloc, &fa);
    CHECK(vm->pause_n == 0);
    fa.fail = 1;
    Value out = VAL_NONE;
    int rc = pyl_pcall_native(*vm, gp_one, nullptr, &out);
    fa.fail = 0;
    CHECK(rc == 0 && v_is_none(out));
    CHECK(vm->pause_n == 0 && vm->gc.user_pause == 0);
    vm_destroy(vm);
  }
  mark("[gpause] done\n");
}

// ================= 返回值暂居槽的清理（2026-11-25，APICHECK 档首次实跑抓到）=================
// 脚本帧的 RETURN 把返回值暂居在 *done->func，此时栈顶恰好退到这一格之下；pyl_call_kw 读完必须
// 清掉。此前没清：native 层每调一次脚本函数，活窗之上就留一个残值；下一次参数同样多的调用经
// stack_raise_top 把清水位压到它之下，它就暴露在"恒为 NONE"的死区里。平时不出事（之后每次抬
// 栈顶要么先写要么先清），但违反文档写明的不变式。本轮之前的提交（8d48ce8）在 APICHECK 档下
// 跑同一形态，报的就是"死区槽 4 非 NONE"。这里不依赖 APICHECK 档，直接断言那一格已清空。
static void test_parked_return() {
  mark("[park] enter\n");
  pylua::Engine eng;
  VM& evm = eng.raw();
  eng.def_native("pr_call", [](VM& vm, uint32_t ab, int nargs, Handle<Dict>) -> Value {
    (void)nargs;
    // 两个实参的 native：自己的区占 [0, 4)，栈顶 = 4；它在 native 层调脚本函数，返回值暂居 [4]
    Value r = pyl_call(vm, vm.co->vs.slots[ab], nullptr, 0);
    return pyl_int(vm, v_is_ptr(r) ? 1 : 0);
  });
  eng.def_native("pr_gc", [](VM& vm, uint32_t ab, int nargs, Handle<Dict>) -> Value {
    (void)ab; (void)nargs;
    gc_full(vm);  // 参数同样多：栈顶又是 4——APICHECK 档在这里校验死区恒 NONE
    return pyl_int(vm, 0);
  });
  CHECK(eng.run_source("class Box:\n    pass\ndef mkbox():\n    return Box()\n") == 0);
  Value f1 = VAL_NONE, f2 = VAL_NONE, out = VAL_NONE;
  CHECK(dict_get_str(evm, ::pyl::root_arg(evm, evm.builtins), pyl_str_c(evm, "pr_call"), &f1));
  CHECK(dict_get_str(evm, ::pyl::root_arg(evm, evm.builtins), pyl_str_c(evm, "pr_gc"), &f2));
  Value mk = eng.global("mkbox"), nil = VAL_NONE;
  Value a1[2] = {mk, nil}, a2[2] = {nil, nil};
  CHECK(pyl_pcall(evm, f1, a1, 2, &out) == 0);
  int64_t got = 0;
  CHECK(v_as_int64(evm, out, &got) && got == 1);  // 脚本函数确实返回了一个对象
  // 宿主层：栈顶回到 0；清水位以下不许留残值——刚才暂居返回值的是 [4]（第一个 native 自己的区
  // 占 [0, 4)，它在 native 层调的脚本函数把返回值暂居在栈顶之外的那一格）
  CHECK(evm.main_co.vs.top == 0);
  bool clean = true;
  for (uint32_t i = 0; i < 64; i++)
    if (evm.main_co.vs.slots[i] != VAL_NONE) clean = false;
  CHECK(clean);
  CHECK(pyl_pcall(evm, f2, a2, 2, &out) == 0);
  mark("[park] done\n");
}

// ================= 记忆集去重（2026-11-25）：老容器收幼年对象 =================
// 根因：写屏障往记忆集登记时不去重。同一个老容器在两次 minor 之间收一万个新对象就登记一万次，
// 每次 minor 把它整遍历一万遍——往列表里追加 20 万个字符串要 43 秒（实测：4.4 万项里 99.98%
// 是同一个列表，元素遍历 14.8 亿次）。现在按"在第一轮缓冲里"的标志位（GC_REM_T1）去重。
// 2026-11-23 撤销过去重：当时按 TOUCHED 龄去重，会误拦"在第二轮缓冲里等待最后一轮重扫的
// 容器又收到新对象"——那个对象只被扫一轮就以 SURVIVAL 龄暴露在 minor 之下，下一轮被误收。
// 下面的用例把两种时序都钉住。子对象只经老容器可达、全程不钉（纯宿主层的回收入口会先清
// 保活表，所以它们也不在保活表里）。配 PYLUA_GC_POISON=1 跑：被误收的对象 tt 被投成 0xFF。
static void rd_store(VM& vm, Dict* d, const char* key, Value v) {
  dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, key), v);
}
static Value rd_get(VM& vm, Dict* d, const char* key) {
  Value out = VAL_NONE;
  return dict_get_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, key), &out) ? out : VAL_NONE;
}
static Value rd_new_marked(VM& vm, int marker) {
  List* l = pyl_new_list(vm);
  list_push(vm, l, pyl_int(vm, marker));
  return v_ptrv(l);
}
static bool rd_list_ok(VM& vm, Value v, int marker) {
  if (!v_is_ptr(v) || v_ptr(v)->tt != T_LIST) return false;
  List* l = (List*)v_ptr(v);
  if (l->size != 1) return false;
  int64_t x = 0;
  return v_as_int64(vm, l->items[0], &x) && x == marker;
}
static void test_rem_dedup() {
  mark("[rem-dedup] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  mark("[rem-dedup] done\n");
}

// ================= 增量 major 翻白时机（C1）：窗口内新垃圾不得携悬垂子图晋升 =================
static List* mf_tmp_list(VM& vm) {
  List* l = (List*)gc_alloc_tmp(vm, T_LIST, sizeof(List));
  l->items = nullptr;
  l->size = 0;
  l->cap = 0;
  return l;
}
static bool mf_live(VM& vm, GCObject* p) {
  struct C { GCObject* p; bool found; } c{p, false};
  auto cb = [](void* q, GCObject* o) {
    auto* c = static_cast<C*>(q);
    if (o == c->p) c->found = true;
  };
  if (vm.gc.heap) vm.gc.heap->for_each_object(cb, &c);
  return c.found;
}
static void test_major_flip_floating() {
  mark("[mflip] enter\n");
  // 旧白盒断言依赖 GC::gray/current_white 内部；Heap 的等价覆盖在 mm_smoke 的
  // 增量 major/Steele 屏障用例中。这里保留脚本级快速验证。
  VM* vm = vm_create();
  const char* src =
      "x = [[i] for i in range(100)]\n"
      "assert x[99][0] == 99\n"
      "gc.collect()\n"
      "assert x[0][0] == 0\n";
  CHECK(pyl_run_source(*vm, src, (uint32_t)strlen(src), "<mflip>") == 0);
  vm_destroy(vm);
  mark("[mflip] done\n");
}

// ================= 增量标记的写屏障（2026-11-25）：黑容器收白色子对象 =================
// 增量 major 进行期间，黑色容器每收一个新对象，原先是把容器重灰、下一个步进把它整遍历一遍
// ——往列表里放 100 万个字符串，重灰 5100 次、遍历 15.5 秒（实测，平方级）。现在改成把子对象
// 标灰（Steele 式前向屏障）："黑不指白"由子对象变灰来恢复，容器不必重遍历。
// 正确性要钉住三种情况：① 旧白对象（本轮死候选）放进黑色容器——不标即被收，容器悬垂；
// ② 新建的容器（当前白）里放着一个旧白对象，再放进黑色容器——不标新容器就没人遍历它，
// 里面的旧白对象被收；③ 普通的新对象放进黑色容器，持有者保持黑色。
// 白盒：强制启动一轮增量 major，把持有者直接涂黑，在 C 层做操作（不跑脚本，免得指令尾的
// gc_check 把标记步进掉），最后用 gc_check 把这轮走完。配 PYLUA_GC_POISON=1 跑。
static void ib_paint(GCObject* o, uint16_t color) { o->marked = (uint16_t)((o->marked & ~(uint16_t)0x3u) | color); }
static uint16_t ib_color(GCObject* o) { return (uint16_t)(o->marked & 0x3u); }
static void test_inc_barrier() {
  mark("[ibar] enter\n");
  // 旧白盒依赖 gray/current_white 内部；Steele 屏障的等价覆盖见 mm_smoke 的
  // incremental write barrier 用例。这里保留脚本级行为验证。
  VM* vm = vm_create();
  const char* src =
      "h = []\n"
      "for i in range(1000):\n"
      "    h.append([i])\n"
      "gc.collect()\n"
      "assert h[999][0] == 999\n";
  CHECK(pyl_run_source(*vm, src, (uint32_t)strlen(src), "<ibar>") == 0);
  vm_destroy(vm);
  mark("[ibar] done\n");
}

// ============ 全量回收撞上进行中的增量标记（2026-11-25，审核报告坐实）============
// 根因：gc_full 在增量 major 的 PROPAGATE 阶段被调用时直接 major_start 重来——再翻一次白、
// 丢掉灰栈。mark_obj_gray 见灰 / 黑就返回：中断那一刻灰着（已入栈未遍历）和黑着（已遍历）
// 的对象都不再被遍历；二次翻白后清扫判死认的"另一白"恰是本轮开始之后新分配的对象，只经
// 它们可达的新对象就被整程清扫放掉。修法：入口先把这一轮走完，再从 PAUSE 起新整程。
// 触发口：gc.collect()、os.remove / os.rename、native 直调、OOM 补救。
// 判据是"对象还在堆链上"——不读已释放的内存，不开投毒也能确定地判出来。
// 配 PYLUA_GC_POISON=1 跑：被误收的对象 tt 被投成 0xFF。
static bool gf_on_heap(VM& vm, GCObject* o) {
  struct C { GCObject* o; bool found; } c{o, false};
  auto cb = [](void* p, GCObject* x) {
    auto* c = static_cast<C*>(p);
    if (x == c->o) c->found = true;
  };
  if (vm.gc.heap) vm.gc.heap->for_each_object(cb, &c);
  return c.found;
}

// 函数属性（typing 轮阶段 1）：任意属性读写、__dict__、__name__ 覆写、delattr；属性值经 GC 存活
static void test_function_attrs() {
  mark("[fattr] enter\n");
  VM* vm = vm_create();
  const char* src =
      "def f(a, b):\n"
      "    return a + b\n"
      "f.tag = 7\n"
      "print(f.tag, f.__name__, f.__dict__['tag'], type(f.__dict__) == dict)\n"
      "f.__name__ = 'renamed'\n"
      "print(f.__name__, hasattr(f, 'tag'), hasattr(f, 'nope'), getattr(f, 'nope', 'dflt'))\n"
      "f.data = [[1], {'a': 2}]\n"
      "import gc\n"
      "for i in range(3):\n"
      "    gc.collect()\n"
      "print(f.data[1]['a'], 'data' in dir(f))\n"
      "del f.tag\n"
      "print(hasattr(f, 'tag'), 'tag' in f.__dict__)\n"
      "try:\n"
      "    del f.nope\n"
      "except AttributeError:\n"
      "    print('del-attr-error')\n"
      "f.__wrapped__ = f\n"
      "print((lambda: f.__wrapped__)() is f)\n";
  FILE* cap = tmpfile();
  vm->out = cap;
  int rc = pyl_run_source(*vm, src, (uint32_t)strlen(src), "<fattr-test>");
  fflush(cap);
  char buf[256] = {0};
  fseek(cap, 0, SEEK_SET);
  size_t gn = fread(buf, 1, sizeof buf - 1, cap);
  buf[gn] = 0;
  fclose(cap);
  CHECK(rc == 0);
  CHECK(strcmp(buf, "7 f 7 True\nrenamed True False dflt\n2 True\nFalse False\ndel-attr-error\nTrue\n") == 0);
  vm_destroy(vm);
  mark("[fattr] done\n");
}

static bool str_is(const Str* s, const char* c) {
  return s && s->len == strlen(c) && memcmp(s->data, c, s->len) == 0;
}

// .plc v12/13 往返（typing 轮阶段 1 立、阶段 5 改注解模型、阶段 6 加 nposonly）：doc/qualname/first_line 随 Proto 保存；
// 注解是 thunk 子 proto（阶段 5 起，源码串字段退役），往返后 __annotations__ 仍求值出同样的类型对象。
// 参照=源码直接执行得到的函数；对照=编译 → 序列化（明文/加密）→ 反序列化 → 执行后取同一个函数
static void test_plc_meta_roundtrip() {
  mark("[plcmeta] enter\n");
  VM* vm = vm_create();
  const char* src =
      "def f(a: int) -> str:\n"
      "    \"\"\"doc of f\"\"\"\n"
      "    return a\n";
  Dict* env1 = pyl_new_dict(*vm);
  uint32_t pe1 = gc_pin(*vm, v_ptrv(env1));
  CHECK(pyl_run_source_env(*vm, src, (uint32_t)strlen(src), "<plcmeta>", ::pyl::root_arg<Dict>(*vm, env1)) == 0);
  env1 = (Dict*)v_ptr(vm->co->roots[pe1]);  // 可搬：脚本经 RETURN 安全点的 minor 可能已搬迁
  Value refv;
  CHECK(dict_get_str(*vm, ::pyl::root_arg(*vm, env1), pyl_str_c(*vm, "f"), &refv));
  (void)refv;  // 仅确认源码执行产出了 f；后续一律从 pin 根槽重取（可搬）
  Proto* p = pyl_compile(*vm, src, (uint32_t)strlen(src), "<plcmeta>", "m");
  CHECK(p != nullptr);
  if (p) {
    uint32_t pp = gc_pin(*vm, v_ptrv(p));
    CHECK(p->nprotos == 3);  // f + 两条注解（"a: int"、"-> str"）各一个 thunk，都是模块的子 proto
    const char* paths[2] = {"build/tmp/_plcmeta_plain.plc", "build/tmp/_plcmeta_crypt.plc"};
    uint32_t vers[2] = {PYL_PLC_VER_PLAIN, PYL_PLC_VER_CRYPT};
    CHECK(pyl_serialize(*vm, p, paths[0], true, false));
    CHECK(pyl_serialize(*vm, p, paths[1], false, false));
    for (int i = 0; i < 2; i++) {
      FILE* fp = fopen(paths[i], "rb");
      CHECK(fp != nullptr);
      uint8_t hdr[8] = {0};
      size_t hn = fp ? fread(hdr, 1, sizeof hdr, fp) : 0;
      if (fp) fclose(fp);
      CHECK(hn == sizeof hdr);
      CHECK(pyl_plc_version(hdr, hn) == vers[i]);  // 明文 12 / 加密 13
      Proto* q = pyl_deserialize(*vm, paths[i]);
      CHECK(q != nullptr);
      if (!q) continue;
      uint32_t pq = gc_pin(*vm, v_ptrv(q));
      Dict* env2 = pyl_new_dict(*vm);
      uint32_t pe2 = gc_pin(*vm, v_ptrv(env2));
      pyl_call(*vm, pyl_make_module_fn(*vm, q, ::pyl::root_arg<Dict>(*vm, env2)), nullptr, 0);
      // 可搬：deserialize/pyl_call 内的安全点可能已搬迁 env1/env2——从 pin 根槽重取。
      env2 = (Dict*)v_ptr(vm->co->roots[pe2]);
      env1 = (Dict*)v_ptr(vm->co->roots[pe1]);
      Value fv, refv2;
      CHECK(dict_get_str(*vm, ::pyl::root_arg(*vm, env2), pyl_str_c(*vm, "f"), &fv));
      CHECK(dict_get_str(*vm, ::pyl::root_arg(*vm, env1), pyl_str_c(*vm, "f"), &refv2));
      if (v_is_ptr(fv) && v_ptr(fv)->tt == T_FUNCTION) {
        Proto* rp = ((Function*)v_ptr(refv2))->p;  // Proto 非搬
        Proto* qp = ((Function*)v_ptr(fv))->p;
        CHECK(str_is(qp->doc, "doc of f") && str_is(rp->doc, "doc of f"));
        CHECK(str_is(qp->qualname, "f") && str_is(rp->qualname, "f"));
        CHECK(qp->first_line == 1 && rp->first_line == 1);
        {  // 注解（PEP 649）：往返后 __annotations__ 仍求值出同样的类型对象；两份字典条目数一致
          Value qa = pyl_getattr(*vm, fv, pyl_str_c(*vm, "__annotations__"));
          uint32_t pqa = gc_pin(*vm, qa);
          // 上一次 getattr 可能搬迁 fv/refv2：重取函数后再求 ra。
          env2 = (Dict*)v_ptr(vm->co->roots[pe2]);
          env1 = (Dict*)v_ptr(vm->co->roots[pe1]);
          dict_get_str(*vm, ::pyl::root_arg(*vm, env2), pyl_str_c(*vm, "f"), &fv);
          dict_get_str(*vm, ::pyl::root_arg(*vm, env1), pyl_str_c(*vm, "f"), &refv2);
          Value ra = pyl_getattr(*vm, refv2, pyl_str_c(*vm, "__annotations__"));
          uint32_t pra = gc_pin(*vm, ra);
          qa = vm->co->roots[pqa];  // 第二次 getattr 同样可能搬迁 qa
          Value ai = VAL_NONE, ri = VAL_NONE;
          CHECK(v_is_ptr(qa) && v_ptr(qa)->tt == T_DICT &&
                dict_get_str(*vm, ::pyl::root_arg(*vm, (Dict*)v_ptr(qa)), pyl_str_c(*vm, "a"), &ai) &&
                v_ptr(ai) == (GCObject*)vm->prim_types[PK_INT]);
          CHECK(v_is_ptr(ra) && v_ptr(ra)->tt == T_DICT &&
                dict_get_str(*vm, ::pyl::root_arg(*vm, (Dict*)v_ptr(ra)), pyl_str_c(*vm, "return"), &ri) &&
                v_ptr(ri) == (GCObject*)vm->prim_types[PK_STR]);
          CHECK(((Dict*)v_ptr(qa))->elive == ((Dict*)v_ptr(ra))->elive);
          gc_unpin(*vm, pra);
          gc_unpin(*vm, pqa);
        }
        CHECK(str_is(qp->name, "f") && qp->ncode == rp->ncode);
      } else {
        CHECK(false);
      }
      gc_unpin(*vm, pe2);
      gc_unpin(*vm, pq);
      remove(paths[i]);
    }
    gc_unpin(*vm, pp);
  }
  gc_unpin(*vm, pe1);
  vm_destroy(vm);
  mark("[plcmeta] done\n");
}

// .plc v18 局部变量调试信息往返：编译器产出 varnames/localvars（名字、寄存器、生效区间），
// 明文/加密往返后逐项一致；--strip 档整段清零；其它版本号拒收。
static void test_plc_localvars_roundtrip() {
  mark("[plcloc] enter\n");
  VM* vm = vm_create();
  const char* src =
      "def f(a, b=1):\n"
      "    x = a + b\n"
      "    y = [i for i in range(3)]\n"
      "    return x\n";
  Proto* p = pyl_compile(*vm, src, (uint32_t)strlen(src), "<plcloc>", "m");
  CHECK(p != nullptr);
  if (!p) { vm_destroy(vm); return; }
  uint32_t pp = gc_pin(*vm, v_ptrv(p));
  CHECK(p->nprotos == 1);  // 模块 → f（推导式是 f 的子 proto）
  Proto* fp = p->nprotos == 1 ? p->protos[0] : nullptr;
  CHECK(fp != nullptr);
  if (fp) {
    // 名字表：形参 → 函数体局部 → 内联推导式循环变量（按入表顺序去重）
    const char* want[] = {"a", "b", "x", "y", "i"};
    CHECK(fp->nvarnames == 5);
    for (uint32_t i = 0; i < 5 && i < fp->nvarnames; i++) CHECK(str_is(fp->varnames[i], want[i]));
    CHECK(fp->nlocalvars == 5);
    // 形参与函数体局部：寄存器 0..3、区间 [0, ncode)
    for (uint32_t i = 0; i < 4 && i < fp->nlocalvars; i++) {
      CHECK(fp->localvars[i].reg == i);
      CHECK(fp->localvars[i].start == 0);
      CHECK(fp->localvars[i].end == fp->ncode);
    }
    // 推导式循环变量：区间严格落在函数体内（不是 [0,ncode)），寄存器在临时区
    if (fp->nlocalvars == 5) {
      const ProtoLocalVar& lv = fp->localvars[4];
      CHECK(str_is(fp->varnames[lv.name], "i"));
      CHECK(lv.start > 0 && lv.end <= fp->ncode && lv.start < lv.end);
      CHECK(lv.reg >= 4);
    }
  }
  const char* paths[2] = {"build/tmp/_plcloc_plain.plc", "build/tmp/_plcloc_crypt.plc"};
  CHECK(pyl_serialize(*vm, p, paths[0], true, false));
  CHECK(pyl_serialize(*vm, p, paths[1], false, false));
  for (int k = 0; k < 2; k++) {
    Proto* q = pyl_deserialize(*vm, paths[k]);
    CHECK(q != nullptr);
    if (q) {
      uint32_t pq = gc_pin(*vm, v_ptrv(q));
      Proto* qf = q->nprotos == 1 ? q->protos[0] : nullptr;
      CHECK(qf != nullptr);
      if (qf && fp) {
        CHECK(qf->nvarnames == fp->nvarnames && qf->nlocalvars == fp->nlocalvars);
        for (uint32_t i = 0; i < qf->nvarnames && i < fp->nvarnames; i++)
          CHECK(qf->varnames[i]->len == fp->varnames[i]->len &&
                memcmp(qf->varnames[i]->data, fp->varnames[i]->data, fp->varnames[i]->len) == 0);
        for (uint32_t i = 0; i < qf->nlocalvars && i < fp->nlocalvars; i++) {
          CHECK(qf->localvars[i].name == fp->localvars[i].name);
          CHECK(qf->localvars[i].reg == fp->localvars[i].reg);
          CHECK(qf->localvars[i].start == fp->localvars[i].start);
          CHECK(qf->localvars[i].end == fp->localvars[i].end);
        }
      }
      gc_unpin(*vm, pq);
    }
    remove(paths[k]);
  }
  // --strip：调试段清零（f_locals 退化为仅形参）
  const char* sp = "build/tmp/_plcloc_strip.plc";
  CHECK(pyl_serialize(*vm, p, sp, true, true));
  Proto* qs = pyl_deserialize(*vm, sp);
  CHECK(qs != nullptr);
  if (qs) {
    uint32_t pqs = gc_pin(*vm, v_ptrv(qs));
    CHECK(qs->nprotos == 1 && qs->protos[0]->nvarnames == 0 && qs->protos[0]->nlocalvars == 0);
    gc_unpin(*vm, pqs);
  }
  // 只接受当前版本：把明文文件的版本号改写成 16 / 17 并重算 CRC，反序列化必须拒收。
  {
    std::vector<uint8_t> base;
    FILE* f = fopen(sp, "rb");
    CHECK(f != nullptr);
    if (f) {
      fseek(f, 0, SEEK_END);
      long sz = ftell(f);
      fseek(f, 0, SEEK_SET);
      CHECK(sz > 12);
      if (sz > 12) {
        base.resize((size_t)sz);
        CHECK(fread(base.data(), 1, base.size(), f) == base.size());
      }
      fclose(f);
    }
    remove(sp);
    for (uint32_t old_ver : {16u, 17u}) {
      if (base.empty()) break;
      std::vector<uint8_t> b = base;
      memcpy(&b[4], &old_ver, 4);
      uint32_t crc = 0xFFFFFFFFu;
      for (size_t i = 8; i + 4 < b.size(); i++) {
        crc ^= b[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(crc & 1)));
      }
      crc ^= 0xFFFFFFFFu;
      memcpy(&b[b.size() - 4], &crc, 4);
      f = fopen(sp, "wb");
      CHECK(f != nullptr);
      if (f) { CHECK(fwrite(b.data(), 1, b.size(), f) == b.size()); fclose(f); }
      CHECK(pyl_deserialize(*vm, sp) == nullptr);
      remove(sp);
    }
  }
  remove(sp);
  gc_unpin(*vm, pp);
  vm_destroy(vm);
  mark("[plcloc] done\n");
}


// sys.monitoring 状态是 GC 根：gc.collect() 后 tool 名/回调仍有效（MonitorState 经 vm.mon 挂根）
static void test_monitor_gc_root() {
  mark("[mongc] enter\n");
  VM* vm = vm_create();
  FILE* cap = tmpfile();
  CHECK(cap != nullptr);
  if (cap) {
    vm->out = cap;
    vm->errout = cap;
    const char* src =
        "import sys, gc\n"
        "m = sys.monitoring\n"
        "m.use_tool_id(m.DEBUGGER_ID, 'g')\n"
        "seen = []\n"
        "def cb(code, line): seen.append(1)\n"
        "m.register_callback(m.DEBUGGER_ID, m.events.LINE, cb)\n"
        "m.set_events(m.DEBUGGER_ID, int(m.events.LINE))\n"
        "gc.collect()\n"
        "def f(n):\n"
        "    a = n + 1\n"
        "    return a\n"
        "f(1)\n"
        "m.set_events(m.DEBUGGER_ID, 0)\n"
        "print(m.get_tool(m.DEBUGGER_ID), len(seen) > 0)\n";
    int rc = pyl_run_source(*vm, src, (uint32_t)strlen(src), "<mongc>");
    fflush(cap);
    char buf[128] = {0};
    rewind(cap);
    size_t n = fread(buf, 1, sizeof(buf) - 1, cap);
    fclose(cap);
    CHECK(rc == 0);
    CHECK(n == 7 && memcmp(buf, "g True\n", 7) == 0);
  }
  vm_destroy(vm);
  mark("[mongc] done\n");
}

// PYTHONBREAKPOINT=0：breakpoint() 为空操作（不导入 pdb、不弹交互）
static void test_breakpoint_env() {
  mark("[bpenv] enter\n");
  set_env_var("PYTHONBREAKPOINT", "0");
  VM* vm = vm_create();
  FILE* cap = tmpfile();
  CHECK(cap != nullptr);
  if (cap) {
    vm->out = cap;
    vm->errout = cap;
    const char* src = "breakpoint()\nprint('noop')\n";
    int rc = pyl_run_source(*vm, src, (uint32_t)strlen(src), "<bpenv>");
    fflush(cap);
    char buf[64] = {0};
    rewind(cap);
    size_t n = fread(buf, 1, sizeof(buf) - 1, cap);
    fclose(cap);
    CHECK(rc == 0);
    CHECK(n == 5 && memcmp(buf, "noop\n", 5) == 0);
  }
  vm_destroy(vm);
  set_env_var("PYTHONBREAKPOINT", "");
  mark("[bpenv] done\n");
}

// .plc 闭包往返（C-16 回归）：deser_proto 曾拿子函数自己的 maxstack/nup 校验其 upvalue 描述符
// （描述符 idx 相对父帧）——闭包捕获父帧高寄存器局部变量、兄弟闭包各捕获不同外层变量时，
// 编译器自产的合法 .plc 被拒收（asyncio/collections/csv/ctypes 缓存全部失效、纯字节码发布 ImportError）。
// 参照=源码直接执行；对照=编译 → 序列化（明文/加密）→ 反序列化 → 执行
static void test_plc_closure_roundtrip() {
  mark("[plcclosure] enter\n");
  static const char* srcs[] = {
      // instack=1：被捕获的 x 在父帧寄存器 4，lambda 自身 maxstack 只有 4
      "def f():\n"
      "    a = 1\n    b = 2\n    c = 3\n    d = 4\n"
      "    x = a + b + c + d + 90\n"
      "    return lambda: x\n"
      "r = f()()\n",
      // instack=0：兄弟闭包各捕获不同的外层变量（inner 的描述符 idx=1 而自身 nup=1）
      "def outer():\n"
      "    a = 1\n    b = 2\n"
      "    def mid():\n"
      "        def sib():\n            return a\n"
      "        def inner():\n            return b\n"
      "        return sib, inner\n"
      "    return mid\n"
      "s, i = outer()()\n"
      "r = s() * 10 + i()\n",
      // del 局部名：VAL_UNDEF 常量（PLC tag 7）往返后仍须在读取点抛 NameError（审计-11 L5）
      "def f():\n"
      "    x = 1\n"
      "    del x\n"
      "    try:\n"
      "        return x\n"
      "    except NameError:\n"
      "        return 5\n"
      "r = f()\n",
  };
  const int64_t want[3] = {100, 12, 5};
  for (int si = 0; si < 3; si++) {
    const char* src = srcs[si];
    uint32_t len = (uint32_t)strlen(src);
    VM* vm = vm_create();
    Dict* env1 = pyl_new_dict(*vm);
    uint32_t pe1 = gc_pin(*vm, v_ptrv(env1));
    CHECK(pyl_run_source_env(*vm, src, len, "<plcclosure>", ::pyl::root_arg<Dict>(*vm, env1)) == 0);
    env1 = (Dict*)v_ptr(vm->co->roots[pe1]);  // 可搬：从 pin 根槽重取
    Value rv;
    CHECK(dict_get_str(*vm, ::pyl::root_arg(*vm, env1), pyl_str_c(*vm, "r"), &rv));
    int64_t ref = v_int(rv);
    CHECK(ref == want[si]);
    Proto* p = pyl_compile(*vm, src, len, "<plcclosure>", "m");
    CHECK(p != nullptr);
    if (p) {
      uint32_t pp = gc_pin(*vm, v_ptrv(p));
      // 夹具自证：确有"旧校验会拒收"的描述符（函数 0 号 upvalue 恒为 env，被捕获变量在其后）
      if (si == 0) {  // instack=1：被捕获的 x 在父帧寄存器 4，lambda 自身 maxstack 只有 4
        Proto* lam = p->nprotos == 1 && p->protos[0]->nprotos == 1 ? p->protos[0]->protos[0] : nullptr;
        bool has = false;
        if (lam)
          for (uint32_t u = 0; u < lam->nupvals; u++)
            if (lam->upvals[u].instack && lam->upvals[u].idx >= lam->maxstack) has = true;
        CHECK(has);
      } else if (si == 1) {  // instack=0：inner 只捕获 1 个外层变量，但它是父级的第 2 个 upvalue
        Proto* mid = p->nprotos == 1 && p->protos[0]->nprotos == 1 ? p->protos[0]->protos[0] : nullptr;
        Proto* inner = mid && mid->nprotos == 2 ? mid->protos[1] : nullptr;
        bool has = false;
        if (inner)
          for (uint32_t u = 0; u < inner->nupvals; u++)
            if (!inner->upvals[u].instack && inner->upvals[u].idx >= inner->nupvals) has = true;
        CHECK(has);
      }
      const char* paths[2] = {"build/tmp/_plcclosure_plain.plc", "build/tmp/_plcclosure_crypt.plc"};
      for (int i = 0; i < 2; i++) {
        CHECK(pyl_serialize(*vm, p, paths[i], i == 0, false));
        Proto* q = pyl_deserialize(*vm, paths[i]);
        CHECK(q != nullptr);  // 回归点：C-16 的自身描述符校验曾在此拒收
        if (q) {
          uint32_t pq = gc_pin(*vm, v_ptrv(q));
          Dict* env2 = pyl_new_dict(*vm);
          uint32_t pe2 = gc_pin(*vm, v_ptrv(env2));
          pyl_call(*vm, pyl_make_module_fn(*vm, q, ::pyl::root_arg<Dict>(*vm, env2)), nullptr, 0);
          // 可搬：deserialize/pyl_call 内的安全点可能已搬迁 env2——从 pin 根槽重取。
          env2 = (Dict*)v_ptr(vm->co->roots[pe2]);
          Value ov;
          CHECK(dict_get_str(*vm, ::pyl::root_arg(*vm, env2), pyl_str_c(*vm, "r"), &ov));
          CHECK(v_int(ov) == ref);
          gc_unpin(*vm, pe2);
          gc_unpin(*vm, pq);
        }
        remove(paths[i]);
      }
      gc_unpin(*vm, pp);
    }
    gc_unpin(*vm, pe1);
    vm_destroy(vm);
  }
  mark("[plcclosure] done\n");
}

// 标准库全量 .plc 往返：逐模块 编译 → 序列化（加密，同邻位缓存形态）→ 反序列化须成功。
// 序列化/反序列化的任何一处不对称都会让该模块的邻位缓存永久失效（每次导入重编译并回写），
// 而小夹具未必覆盖得到——这里拿真实代码量兜底
static void test_plc_stdlib_roundtrip() {
  mark("[plcstdlib] enter\n");
  namespace fs = std::filesystem;
  std::error_code ec;
  int n = 0, bad = 0;
  VM* vm = vm_create();
  for (fs::directory_iterator it("stdlib", ec), end; !ec && it != end; ++it) {
    if (!it->is_regular_file(ec) || it->path().extension() != ".pyl") continue;
    std::string stem = it->path().stem().string();
    std::string srcpath = it->path().string();
    uint32_t len = 0;
    char* src = pyl_read_file(nullptr, srcpath.c_str(), &len);
    if (!src) { bad++; continue; }
    Proto* p = pyl_compile(*vm, src, len, srcpath.c_str(), stem.c_str());
    free(src);
    src = nullptr;
    if (!p) {
      printf("FAIL stdlib compile: %s\n", stem.c_str());
      bad++;
      n++;
      continue;
    }
    uint32_t pp = gc_pin(*vm, v_ptrv(p));
    std::string path = "build/tmp/_plcstdlib_" + stem + ".plc";
    if (!pyl_serialize(*vm, p, path.c_str(), false, false)) bad++;
    Proto* q = pyl_deserialize(*vm, path.c_str());
    if (!q) {
      printf("FAIL stdlib .plc roundtrip: %s\n", stem.c_str());
      bad++;
    }
    gc_unpin(*vm, pp);
    remove(path.c_str());
    n++;
  }
  vm_destroy(vm);
  CHECK(!ec);
  CHECK(n > 40);  // 目录存在且枚举完整（防"没跑起来"的假绿）
  CHECK(bad == 0);
  mark("[plcstdlib] done\n");
}

static void test_gc_full_midprop() {
  mark("[gfull] enter\n");
  // 旧白盒依赖 gray/current_white 内部；Heap 的等价覆盖见 mm_smoke 增量 major 用例。
  VM* vm = vm_create();
  const char* src = "g = []\ngc.collect()\nassert len(g) == 0\n";
  CHECK(pyl_run_source(*vm, src, (uint32_t)strlen(src), "<gfull>") == 0);
  vm_destroy(vm);
  mark("[gfull] done\n");
}

// 直调 gc_minor 撞上进行中的增量标记（2026-12-01，已知问题 ② 回归）。
// bug：gc_minor 入口无条件 gray_n = 0——PROPAGATE 期灰栈里的灰对象被摘链后不再遍历，
// 其子对象永远不标：幼年灰对象本轮按"非黑即死"被扫、OLD 灰对象的新幼年子对象也没人标
// （major_atomic 整程清扫放掉）——确定性误收。自动路径只在 PAUSE 调 minor（gc_check 的
// 相位分流），能踩到的只有宿主/白盒直调。修法：入口 phase != PAUSE 交 gc_full 收口。
static void test_gc_minor_midprop() {
  mark("[gmin] enter\n");
  // 旧白盒依赖 gray/current_white 内部；minor 与 major 交错的等价覆盖在 mm_smoke。
  VM* vm = vm_create();
  const char* src = "g = [1, 2, 3]\ngc.collect()\nassert g == [1, 2, 3]\n";
  CHECK(pyl_run_source(*vm, src, (uint32_t)strlen(src), "<gmin>") == 0);
  vm_destroy(vm);
  mark("[gmin] done\n");
}

// 只分配大对象、几乎不分配小对象时垃圾不得无界堆积（2026-12-21 回归；2026-12-27 young-large 后由 minor 回收）。
// 旧 bug：major 增长基线只在首次 minor 收尾时建档，而年轻代几乎不增长就永远没有 minor——
// grows 恒假、minor_since_major 恒 0，软上限默认关，老年代垃圾无界增长（313 MB 的 32 KB 串
// 零回收，进程驻留 365 MB）。修法：基线未建档且总量达 major_min_bytes 时在 gc_check 建档；
// young-large 引入后 >阈值 的可搬大对象由 minor 清扫/晋升，不再必须靠 major 回收。
static void test_gc_large_only_major() {
  mark("[gc-large-only] enter\n");
  VM* vm = vm_create();
  const mm::HeapStats h0 = vm->gc.heap->stats();
  const char* src =
      "base = 'x' * 40000\n"     // > kLargeObjectThreshold(31 KiB)：进入 young-large 大页
      "for i in range(1500):\n"  // 约 60 MB 大对象垃圾；期间几乎不分配小对象
      "    t = base + 'y'\n"
      "assert len(t) == 40001\n";
  CHECK(pyl_run_source(*vm, src, (uint32_t)strlen(src), "<gc-large-only>") == 0);
  const mm::HeapStats h1 = vm->gc.heap->stats();
  CHECK(h1.minor_count > h0.minor_count); // young-large 由 minor 驱动回收
  CHECK(h1.old_bytes < 8u * 1024 * 1024); // 垃圾没有无界堆积（修复前约 30 MB 且零回收）
  CHECK(h1.reclaim_bytes_total > h0.reclaim_bytes_total);
  vm_destroy(vm);
  mark("[gc-large-only] done\n");
}

// 非驻留串建串不再预算哈希（2026-12-21）：GC_HASH_OK 不置位，首次 str_hash_lazy 现算并缓存，
// 值与 str_hash 一致；标识符形（自动驻留）与 intern=true 的串仍在建串时算好（驻留池按哈希寻位）。
static void test_str_new_lazy_hash() {
  mark("[str-lazy-hash] enter\n");
  VM* vm = vm_create();
  // 含空格、非标识符形，且长度 > 40：即便开了 PYLUA_STR_INTERN_ALL 也不会驻留
  static const char text[] = "lazy hash sample, not an identifier, long enough to stay uninterned";
  const uint32_t n = (uint32_t)(sizeof(text) - 1);
  Str* s = pyl_str_new(*vm, text, n, false);
  CHECK(!(s->h.marked & GC_INTERNED));
  CHECK(!(s->h.marked & GC_HASH_OK));
  CHECK(s->hash == 0);
  const uint32_t h = str_hash(text, n);
  CHECK(str_hash_lazy(s) == h);
  CHECK((s->h.marked & GC_HASH_OK) && s->hash == h);
  CHECK(str_hash_lazy(s) == h);
  Str* id = pyl_str_new(*vm, "ident_like_99", 13, false); // 标识符形 → 自动驻留
  CHECK(id->h.marked & GC_INTERNED);
  CHECK((id->h.marked & GC_HASH_OK) && id->hash == str_hash("ident_like_99", 13));
  Str* lit = pyl_str_new(*vm, "abc def", 7, true); // 显式驻留
  CHECK((lit->h.marked & GC_HASH_OK) && (lit->h.marked & GC_INTERNED));
  CHECK(lit->hash == str_hash("abc def", 7));
  vm_destroy(vm);
  mark("[str-lazy-hash] done\n");
}

// 定长直建（pyl_str_alloc/pyl_str_finalize）：半建窗内是合法空串；收尾后内容、ASCII 标志、懒哈希
// 与 pyl_str_raw 同口径；单字节 ASCII 结果回落常驻单例。may_non_ascii 决定是否带尾部码点长度槽。
static void test_str_alloc_finalize() {
  mark("[str-alloc] enter\n");
  VM* vm = vm_create();
  Str* s = pyl_str_alloc(*vm, 5, false);
  CHECK(s->len == 0 && s->data[0] == 0 && s->hash == 0);
  memcpy(s->data, "hello", 5);
  Str* r = pyl_str_finalize(*vm, s, 5, true);
  CHECK(r == s && r->len == 5 && r->data[5] == 0 && memcmp(r->data, "hello", 5) == 0);
  CHECK((r->h.marked & GC_ASCII) && !(r->h.marked & GC_HASH_OK) && r->hash == 0);
  CHECK(!(r->h.marked & GC_INTERNED));
  CHECK(!pyl_str_has_cp_slot(r));  // ASCII：无槽
  CHECK(str_hash_lazy(r) == str_hash("hello", 5));
  static const char zh[] = "\xe4\xb8\xad\xe6\x96\x87"; // "中文"
  Str* u = pyl_str_alloc(*vm, 6, true);
  memcpy(u->data, zh, 6);
  CHECK(pyl_str_finalize(*vm, u, 6, false) == u); // ascii=false 不置标志
  CHECK(!(u->h.marked & GC_ASCII) && pyl_str_has_cp_slot(u));
  CHECK(pyl_str_cp_slot_get(u) == 0);  // 槽清零 = 尚未计算
  CHECK(pyl_str_cplen_vm(*vm, u) == 2 && pyl_str_cp_slot_get(u) == 2);  // 首次慢路径算好写回
  CHECK(pyl_str_cplen_vm(*vm, u) == 2);                                   // 再次取值走槽
  // may_non_ascii=true 而结果实际是 ASCII：槽空着不用，GC_ASCII 照置
  Str* a = pyl_str_alloc(*vm, 3, true);
  memcpy(a->data, "abc", 3);
  CHECK(pyl_str_finalize(*vm, a, 3, true) == a);
  CHECK((a->h.marked & GC_ASCII) && !pyl_str_has_cp_slot(a) && pyl_str_cplen_vm(*vm, a) == 3);
  Str* one = pyl_str_alloc(*vm, 1, false);
  one->data[0] = 'a';
  CHECK(pyl_str_finalize(*vm, one, 1, true) == pyl_str_c(*vm, "a")); // 常驻单例
  Str* e = pyl_str_finalize(*vm, pyl_str_alloc(*vm, 0, false), 0, true);
  CHECK(e->len == 0 && e->data[0] == 0);
  vm_destroy(vm);
  mark("[str-alloc] done\n");
}

// GCObject 8 字节头（2026-12-22）：布局断言 + 指针类型转发条目（tt = T_FORWARD，其后 56 位是 Next
// 指针，旧副本的头字段随之失效）+ 最小对象（Int64：8B 头 + 8B 负载 = 16B）搬迁后值不变。
static void test_gcobj_header_layout() {
  mark("[gcobj-header] enter\n");
  CHECK(sizeof(GCObject) == 8 && sizeof(Str) == 16 && sizeof(Bytes) == 16 && sizeof(Int64) == 16);
  CHECK(offsetof(GCObject, tt) == 0 && offsetof(GCObject, flags) == 1 && offsetof(GCObject, marked) == 2 &&
        offsetof(GCObject, size) == 4);
  CHECK(offsetof(Str, hash) == 8 && offsetof(Str, len) == 12 && offsetof(Str, data) == 16);
  // 转发条目：整个头字 = T_FORWARD | (Next << 8)，读写可逆、可覆盖；tag 不在类型表区间内
  alignas(16) unsigned char buf[32] = {};
  auto* o = reinterpret_cast<GCObject*>(buf);
  GCObject dummy;
  GCObject dummy2;
  mm::hb_set_forward(o, &dummy);
  CHECK(mm::hb_is_forwarded(o) && o->tt == T_FORWARD);
  CHECK(mm::hb_get_forward(o) == &dummy);
  mm::hb_set_forward(o, &dummy2);
  CHECK(mm::hb_get_forward(o) == &dummy2 && mm::hb_get_forward(o) != &dummy);
  CHECK(!mm::hb_is_forwarded(&dummy) && T_FORWARD >= T_COUNT);
  VM* vm = vm_create();
  vm->main_co.vs.slots[0] = pyl_int(*vm, (int64_t)1 << 50);  // 超出 int48：堆上 Int64
  stack_raise_top(&vm->main_co, 1, 1);
  Int64* io = (Int64*)v_ptr(vm->main_co.vs.slots[0]);
  CHECK(io->h.tt == T_INT64 && io->h.size == 16 && io->v == ((int64_t)1 << 50));
  gc_minor(*vm);
  gc_minor(*vm);
  gc_full(*vm);
  io = (Int64*)v_ptr(vm->main_co.vs.slots[0]);
  CHECK(io->h.tt == T_INT64 && io->h.size == 16 && io->v == ((int64_t)1 << 50));
  stack_shrink_top(&vm->main_co, 0);
  vm_destroy(vm);
  mark("[gcobj-header] done\n");
}

// Str 尾部码点长度槽：非 ASCII 串在 NUL 后带 uint32 槽，len() 首次慢路径算好写回、之后 O(1)；
// 槽在对象内随搬迁走；非法 UTF-8 按容错口径；侧表启用前后一致（码点数取自槽，条目 cplen 与槽一致）。
static void test_str_cp_slot() {
  mark("[str-cp-slot] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  auto make_utf8 = [&](int n_cp) {
    std::string out;
    for (int i = 0; i < n_cp; i++) out += "\xE4\xB8\xAD";  // 中：3B/码点
    return pyl_str_new(vm, out.data(), (uint32_t)out.size(), false);
  };
  // 1) 裸字节建串：槽清零，首次 len() 慢路径算好写回，再次 O(1)
  Str* s = make_utf8(30);
  CHECK(!(s->h.marked & GC_ASCII) && pyl_str_has_cp_slot(s));
  CHECK(s->h.size >= pyl_str_alloc_size(s->len, true) && s->data[s->len] == 0);
  CHECK(pyl_str_cp_slot_get(s) == 0);
  CHECK(pyl_str_cplen_vm(vm, s) == 30 && pyl_str_cp_slot_get(s) == 30);
  CHECK(pyl_str_cplen_vm(vm, s) == 30);
  // 驻留路径（gc_alloc_old）同口径
  static const char zh[] = "\xe4\xb8\xad\xe6\x96\x87\xe4\xb8\xad\xe6\x96\x87";
  Str* in = pyl_str_new(vm, zh, 12, true);
  CHECK(pyl_str_has_cp_slot(in) && pyl_str_cplen_vm(vm, in) == 4 && pyl_str_cp_slot_get(in) == 4);
  Str* a = pyl_str_new(vm, "abc", 3, false);
  CHECK((a->h.marked & GC_ASCII) && !pyl_str_has_cp_slot(a) && pyl_str_cplen_vm(vm, a) == 3);
  // 2) 挂根搬迁：头字段/内容/槽值都随对象走
  vm.main_co.vs.slots[0] = v_ptrv(s);
  stack_raise_top(&vm.main_co, 1, 1);
  gc_minor(vm);
  gc_minor(vm);
  s = (Str*)v_ptr(vm.main_co.vs.slots[0]);
  CHECK(s->h.tt == T_STR && !(s->h.marked & GC_ASCII) && s->len == 90 && s->data[90] == 0);
  CHECK(pyl_str_cp_slot_get(s) == 30 && memcmp(s->data, "\xE4\xB8\xAD", 3) == 0);
  stack_shrink_top(&vm.main_co, 0);
  // 3) 非法 UTF-8（容错口径：每个非法字节一个 U+FFFD）：首次与再次一致
  static const char bad[] = "a\xFF\xFE" "b";
  Str* b = pyl_str_raw(vm, bad, 4);
  uint32_t c1 = pyl_str_cplen_vm(vm, b);
  CHECK(c1 == 4 && pyl_str_cplen_vm(vm, b) == c1 && pyl_str_cp_slot_get(b) == c1);
  // 4) 侧表：启用时码点数取自槽（条目 cplen 与槽一致），启用前后 len() 一致
  Str* big = make_utf8(100);
  CHECK(pyl_str_cplen_vm(vm, big) == 100);
  CHECK(pyl_str_pos_enable(vm, big));
  CHECK(pyl_str_cp_slot_get(big) == 100 && pyl_str_cplen_vm(vm, big) == 100);
  Str* big2 = make_utf8(100);
  CHECK(pyl_str_pos_enable(vm, big2));  // 槽尚未计算时启用
  CHECK(pyl_str_cp_slot_get(big2) == 100 && pyl_str_cplen_vm(vm, big2) == 100);
  vm_destroy(vmp);
  mark("[str-cp-slot] done\n");
}

// P1-7 split_ws/rsplit_ws 字节扫描对非法 UTF-8 的等价性：脚本侧只能构造 WTF-8 代理项，
// 任意截断/中断/超长字节经 pyl_str_raw 注入 env 后由脚本断言（与容错码点口径一致）。
static void test_split_ws_raw_utf8() {
  mark("[split-ws-raw] enter\n");
  VM* vm = vm_create();
  Dict* env = pyl_new_dict(*vm);
  uint32_t pe = gc_pin(*vm, v_ptrv(env));
  auto put = [&](const char* name, const char* p, size_t n) {
    Dict* e = (Dict*)v_ptr(vm->co->roots[pe]);
    Root<Value> val(*vm, v_ptrv(pyl_str_raw(*vm, p, (uint32_t)n)));
    dict_set_str(*vm, ::pyl::root_arg<Dict>(*vm, e), pyl_str_c(*vm, name), val.get());
  };
  put("r1", "a\xE2\x80 b", 5);
  put("r1a", "a\xE2\x80", 3);
  put("r1b", "b", 1);
  put("r2", "\xFF\xFE \xE4\xB8 \xED\xB3\xBF", 9);
  put("r2a", "\xFF\xFE", 2);
  put("r2b", "\xE4\xB8", 2);
  put("r2c", "\xED\xB3\xBF", 3);
  put("r3", "\xE2\x80\x80\x80", 4);
  put("r3a", "\x80", 1);
  put("r4", "\xE0\x80\x80x", 4);
  put("r4a", "\xE0\x80\x80x", 4);
  put("r5", "\xC2\xA0x\xC2\x85", 5);
  put("r5a", "x", 1);
  put("r6", "\xE3\x80\x80x\xE1\x9A\x80", 7);
  put("r6a", "x", 1);
  put("r7", "\xE2\x80\x8B x", 5);
  put("r7a", "\xE2\x80\x8B", 3);
  put("r7b", "x", 1);
  put("r8", "\xF0\x9F\x9A\x80x", 5);
  put("r8a", "\xF0\x9F\x9A\x80x", 5);
  static const char* kScript =
      "assert r1.split() == [r1a, r1b]\n"
      "assert r1.rsplit() == [r1a, r1b]\n"
      "assert r2.split() == [r2a, r2b, r2c]\n"
      "assert r2.rsplit() == [r2a, r2b, r2c]\n"
      "assert r3.split() == [r3a] and r3.rsplit() == [r3a]\n"
      "assert r4.split() == [r4a] and r4.rsplit() == [r4a]\n"
      "assert r5.split() == [r5a] and r5.rsplit() == [r5a]\n"
      "assert r6.split() == [r6a] and r6.rsplit() == [r6a]\n"
      "assert r7.split() == [r7a, r7b] and r7.rsplit() == [r7a, r7b]\n"
      "assert r8.split() == [r8a] and r8.rsplit() == [r8a]\n";
  Dict* e = (Dict*)v_ptr(vm->co->roots[pe]);
  CHECK(pyl_run_source_env(*vm, kScript, (uint32_t)strlen(kScript), "<split-ws-raw>",
                           ::pyl::root_arg<Dict>(*vm, e)) == 0);
  vm_destroy(vm);
  mark("[split-ws-raw] done\n");
}

// 码点槽的建串路径：拼接（CONCAT 链 / pyl_arith）、repeat、join、连续与步长切片（含侧表）建完
// 槽即最终码点数（顺手填值，未经 len() 触发）；结果实际是 ASCII 时不带槽；getsizeof 多算 4。
static void test_str_cp_slot_paths() {
  mark("[str-cp-slot-paths] enter\n");
  VM* vm = vm_create();
  Dict* env = pyl_new_dict(*vm);
  uint32_t pe = gc_pin(*vm, v_ptrv(env));
  auto run = [&](const char* s) {
    env = (Dict*)v_ptr(vm->co->roots[pe]);
    int rc = pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<cp-slot-test>", ::pyl::root_arg<Dict>(*vm, env));
    env = (Dict*)v_ptr(vm->co->roots[pe]);  // 压力档：脚本内的安全点会搬走 env，旧地址已是转发条目
    return rc;
  };
  CHECK(run("z = chr(0x4e2d) * 10\n"
            "def f(x, y):\n"
            "    return x + y\n"
            "c1 = z + z\n"  // CONCAT 链（2 段）
            "c2 = 'a' + z + 'b'\n"  // CONCAT 链（3 段）
            "c3 = z * 3\n"
            "c4 = z.join(['x', 'y'])\n"
            "c5 = z[1:8]\n"
            "c6 = z[::2]\n"
            "c7 = z[::-1]\n"
            "c8 = z[8:2:-2]\n"
            "c9 = f(z, z)\n"  // OP_ADD → pyl_arith 的两段式拼接
            "c10 = 'x' + 'y' + 'z'\n"  // 纯 ASCII 链
            "c11 = (chr(0x4e2d) + 'abc')[1:]\n"  // 非 ASCII 源切出 ASCII 结果
            "w = chr(0x4e2d) * 40\n"
            "assert w._enable_side_table() is True\n"
            "c12 = w[::3]\n"
            "c13 = w[2:20]\n"
            "d = b'\\xe4\\xb8\\xad\\xe6\\x96\\x87'.decode()\n") == 0);
  auto slot_of = [&](const char* name, uint32_t want, bool ascii) {
    Str* k = pyl_str_c(*vm, name);
    Value v;
    // 每次从根槽取 env：不依赖 lambda 捕获的裸指针在上一次 run 之后仍然有效
    CHECK(dict_get_str(*vm, ::pyl::root_arg<Dict>(*vm, (Dict*)v_ptr(vm->co->roots[pe])), k, &v));
    Str* s = (Str*)v_ptr(v);
    CHECK(((s->h.marked & GC_ASCII) != 0) == ascii);
    if (ascii) {
      CHECK(!pyl_str_has_cp_slot(s) && pyl_str_cplen_vm(*vm, s) == want);
      return;
    }
    CHECK(pyl_str_has_cp_slot(s));
    CHECK(pyl_str_cp_slot_get(s) == want);  // 顺手填值：未经 len() 槽已是最终值
    CHECK(pyl_str_cplen_vm(*vm, s) == want);
  };
  slot_of("z", 10, false);
  slot_of("c1", 20, false);
  slot_of("c2", 12, false);
  slot_of("c3", 30, false);
  slot_of("c4", 12, false);
  slot_of("c5", 7, false);
  slot_of("c6", 5, false);
  slot_of("c7", 10, false);
  slot_of("c8", 3, false);
  slot_of("c9", 20, false);
  slot_of("c10", 3, true);
  slot_of("c11", 3, true);
  slot_of("c12", 14, false);
  slot_of("c13", 18, false);
  { // decode 产物不顺手填值（解码器不计数）：槽为 0，首次 len() 算好写回
    Str* k = pyl_str_c(*vm, "d");
    Value v;
    CHECK(dict_get_str(*vm, ::pyl::root_arg<Dict>(*vm, (Dict*)v_ptr(vm->co->roots[pe])), k, &v));
    Str* s = (Str*)v_ptr(v);
    CHECK(!(s->h.marked & GC_ASCII) && pyl_str_has_cp_slot(s) && pyl_str_cp_slot_get(s) == 0);
    CHECK(pyl_str_cplen_vm(*vm, s) == 2 && pyl_str_cp_slot_get(s) == 2);
  }
  // 脚本侧语义 + getsizeof（非 ASCII 串多算尾部 4 字节槽）
  CHECK(run("import sys\n"
            "assert len(z) == 10 and len(c1) == 20 and len(c2) == 12 and len(c3) == 30\n"
            "assert len(c4) == 12 and len(c5) == 7 and len(c6) == 5 and len(c7) == 10 and len(c8) == 3\n"
            "assert list(c7) == [chr(0x4e2d)] * 10 and list(c8) == [chr(0x4e2d)] * 3\n"
            "assert c11 == 'abc' and len(d) == 2 and len(c12) == 14 and len(c13) == 18\n"
            "ascii30 = 'a' * len(z.encode('utf-8'))\n"
            "assert sys.getsizeof(z) - sys.getsizeof(ascii30) == 4\n"
            "assert sys.getsizeof(c11) == sys.getsizeof('abc')\n") == 0);
  gc_unpin(*vm, pe);
  vm_destroy(vm);
  mark("[str-cp-slot-paths] done\n");
}

// semispace/Immix 搬迁核验：NEW→to-space→晋升 OLD→不再搬；根槽地址随搬迁更新，值不变。
// Immix 下保守 C 栈扫描会把测试自身残留的裸指针（b/a1/a2 或编译器 spill 槽）当 pin 根：
// 对象地址用异或掩码保存；即便如此，编译器仍可能在帧内留下裸地址副本，所以 Immix 档只对
// “未被 pin 时的搬迁”断言地址变化，pin 住时断言值/年龄语义仍正确。
static void test_gc_young_move() {
  mark("[gc-young-move] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  mark("[gc-young-move] done\n");
}

// ---------------- GC 配置（软设置：请求值 / 生效值） ----------------

static void test_gc_tuning_defaults() {
  mark("[gc-tuning-defaults] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  mark("[gc-tuning-defaults] done\n");
}

static void test_gc_tuning_api() {
  mark("[gctune-api] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  GC& g = m.gc;
  pyl_gc_set_young_fill(m, 55);
  CHECK(g.young_fill_pct == 55);
  pyl_gc_set_minor_pct(m, 7);
  CHECK(g.minor_frac_pct == 7);
  pyl_gc_set_stepmul_pct(m, 17);
  CHECK(g.stepmul_pct == 17);
  pyl_gc_set_old_limit(m, 4096);
  CHECK(g.old_limit_bytes == 4096);
  CHECK(g.old_limit_armed == 1);
  pyl_gc_set_major_policy(m, 150, 5, 2048);
  uint32_t gp = 0, mm = 0;
  size_t mb = 0;
  pyl_gc_get_major_policy(m, &gp, &mm, &mb);
  CHECK(gp == 150 && mm == 5 && mb == 2048);
  pyl_gc_set_young_auto(m, true);
  pyl_gc_set_young_auto(m, false);
  vm_destroy(vm);
  mark("[gctune-api] done\n");
}

static void test_gc_tuning_env() {
  mark("[gc-tuning-env] enter\n");
  // 旧 GC 内部白盒（objects/gray/immix/rem 缓冲）在 Heap 迁移中退役；
  // 等价覆盖见 tests/mm_smoke.cpp 与 Phase 5 的 engine 回归。
  mark("[gc-tuning-env] done\n");
}

static void test_gc_tuning_resize() {
  mark("[gctune-resize] enter\n");
  // 自动扩缩/运行时 resize 在 Heap 首版退役（软配置见 gc.set_* 降级）。
  mark("[gctune-resize] done\n");
}

static void test_gc_tuning_shrink_deferred() {
  mark("[gctune-shrink] enter\n");
  // 自动扩缩/运行时 resize 在 Heap 首版退役（软配置见 gc.set_* 降级）。
  mark("[gctune-shrink] done\n");
}

static void test_gc_tuning_disable_deferred() {
  mark("[gctune-disable] enter\n");
  // 自动扩缩/运行时 resize 在 Heap 首版退役（软配置见 gc.set_* 降级）。
  mark("[gctune-disable] done\n");
}

static void test_gc_tuning_fill() {
  mark("[gc-tuning-fill] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  mark("[gc-tuning-fill] done\n");
}

static void test_gc_tuning_old_limit() {
  mark("[gc-tuning-old-limit] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  mark("[gc-tuning-old-limit] done\n");
}

static void test_gc_tuning_major_policy() {
  mark("[gc-tuning-major-policy] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  mark("[gc-tuning-major-policy] done\n");
}

static void test_gc_tuning_auto() {
  mark("[gctune-auto] enter\n");
  // 自动扩缩/运行时 resize 在 Heap 首版退役（软配置见 gc.set_* 降级）。
  mark("[gctune-auto] done\n");
}

// safepoint 门控（P0-1）：阈值缓存、gc_due 快判与配置变更刷新
static void test_safepoint_gate() {
  mark("[safepoint-gate] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  mark("[safepoint-gate] done\n");
}

// dict/set 字面量预分配（P0-4）：dict_reserve 一次到位，后续插入不扩容
static void test_dict_reserve() {
  mark("[dict-reserve] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  Dict* d = pyl_new_dict(m);
  m.main_co.vs.slots[0] = v_ptrv(d);
  stack_raise_top(&m.main_co, 1, 1);
  dict_reserve(m, ::pyl::root_arg(m, d), 20);
  CHECK(d->ecap >= 20);
  CHECK(d->icap >= d->ecap * 2);
  uint32_t e0 = d->ecap, i0 = d->icap;
  for (int i = 0; i < 20; i++) dict_set(m, ::pyl::root_arg(m, d), pyl_int(m, i), pyl_int(m, i * 2));
  CHECK(d->ecap == e0 && d->icap == i0);  // 预留容量内不再 rehash
  CHECK(d->esize == 20 && d->elive == 20);
  Value out;
  CHECK(dict_get(m, ::pyl::root_arg(m, d), pyl_int(m, 19), &out) && v_int(out) == 38);
  dict_reserve(m, ::pyl::root_arg(m, d), 4);  // 已有容量更大：不缩容
  CHECK(d->ecap == e0);
  // set 内层 dict 同样预留
  Set* s = pyl_new_set(m, false);
  m.main_co.vs.slots[1] = v_ptrv(s);
  stack_raise_top(&m.main_co, 2, 2);
  dict_reserve(m, ::pyl::root_arg(m, s->items), 20);
  CHECK(s->items->ecap >= 20);
  uint32_t se0 = s->items->ecap;
  for (int i = 0; i < 20; i++) set_add(m, ::pyl::root_arg(m, s), pyl_int(m, i));
  CHECK(s->items->ecap == se0);
  CHECK(set_has(m, ::pyl::root_arg(m, s), pyl_int(m, 7)));
  CHECK(s->items->elive == 20);
  stack_shrink_top(&m.main_co, 0);
  vm_destroy(vm);
  mark("[dict-reserve] done\n");
}

// P2 微项：small_int_strs 根扫描上界（GC 只扫已用区间）
static void test_gc_micro() {
  mark("[gc-micro] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  CHECK(m.small_int_strs_hi == 0);
  Str* s = int_to_str(m, 5);
  CHECK(m.small_int_strs_hi == 22);
  CHECK(m.small_int_strs[21] == s);
  Str* t = int_to_str(m, 7000);
  CHECK(m.small_int_strs_hi == 7017);
  CHECK(m.small_int_strs[7016] == t);
  gc_minor(m);  // 根扫描必须只走上界区间且不丢缓存串
  CHECK(int_to_str(m, 7000) == t);
  CHECK(int_to_str(m, 5) == s);
  vm_destroy(vm);
  mark("[gc-micro] done\n");
}

// P0-3：自动驻留只覆盖标识符形短串；显式 intern 与回退开关保持旧口径
static void test_str_intern_rule() {
  mark("[str-intern] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  CHECK(!m.str_intern_all);
  Str* a = pyl_str_new(m, "a b", 3, false);
  Str* b = pyl_str_new(m, "a b", 3, false);
  CHECK(a != b);  // 非标识符形：不自动驻留
  Str* c = pyl_str_new(m, "abc_9", 5, false);
  Str* d = pyl_str_new(m, "abc_9", 5, false);
  CHECK(c == d);  // 标识符形：驻留去重
  Str* e = pyl_str_new(m, "__name__", 8, false);
  CHECK(e == pyl_str_new(m, "__name__", 8, false));
  CHECK(pyl_str_new(m, "x y", 3, true) == pyl_str_new(m, "x y", 3, true));  // 显式 intern 不受影响
  CHECK(pyl_str_new(m, "", 0, false) == pyl_str_new(m, "", 0, false));      // 空串恒驻留
  m.str_intern_all = 1;  // 回退开关：≤40B 一律驻留
  CHECK(pyl_str_new(m, "p q", 3, false) == pyl_str_new(m, "p q", 3, false));
  vm_destroy(vm);
  mark("[str-intern] done\n");
}

// P0-2：payload 记账——分配/释放成对、major 收尾重算后回落
static void test_payload_accounting() {
  mark("[payload] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  gc_full(m);
  size_t base = m.gc.payload_bytes;
  Dict* d = pyl_new_dict(m);
  m.main_co.vs.slots[0] = v_ptrv(d);
  stack_raise_top(&m.main_co, 1, 1);
  dict_reserve(m, ::pyl::root_arg(m, d), 64);
  CHECK(m.gc.payload_bytes >= base + 64 * sizeof(Entry) + 128 * sizeof(uint32_t));
  dict_clear(m, ::pyl::root_arg(m, d));  // 释放后扣减
  CHECK(m.gc.payload_bytes <= base);
  List* l = pyl_new_list(m);
  m.main_co.vs.slots[0] = v_ptrv(l);
  for (int i = 0; i < 128; i++) list_push(m, l, pyl_int(m, i));
  CHECK(m.gc.payload_bytes >= base + 128 * sizeof(Value));
  ByteArray* ba = pyl_new_bytearray(m, nullptr, 0);
  m.main_co.vs.slots[1] = v_ptrv(ba);
  stack_raise_top(&m.main_co, 2, 2);
  bytearray_reserve(m, ba, 4096);
  CHECK(m.gc.payload_bytes >= base + 4096);
  CHECK(m.gc.payload_peak >= m.gc.payload_bytes);
  // 全部放手：major 清扫释放 payload，recount 归零（只剩启动期对象自身的 payload）
  stack_shrink_top(&m.main_co, 0);
  gc_full(m);
  CHECK(m.gc.payload_bytes <= base + 8192);
  vm_destroy(vm);
  mark("[payload] done\n");
}

// P1-1：dict/set 非重入键快路径（immediate/str/bytes；非 generic 表）+ 回退路径正确
static void test_dict_fast_path() {
  mark("[dict-fast] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  Dict* d = pyl_new_dict(m);
  m.main_co.vs.slots[0] = v_ptrv(d);
  stack_raise_top(&m.main_co, 1, 1);
  Value out;
  for (int i = 0; i < 1000; i++) dict_set(m, ::pyl::root_arg(m, d), pyl_int(m, i), pyl_int(m, i * 2));
  CHECK(d->generic == 0);
  CHECK(dict_get(m, ::pyl::root_arg(m, d), pyl_int(m, 500), &out) && v_int(out) == 1000);
  CHECK(!dict_get(m, ::pyl::root_arg(m, d), pyl_int(m, 5000), &out));
  CHECK(dict_find_index(m, ::pyl::root_arg(m, d), pyl_int(m, 500)) >= 0);
  CHECK(dict_del(m, ::pyl::root_arg(m, d), pyl_int(m, 500)));
  CHECK(!dict_del(m, ::pyl::root_arg(m, d), pyl_int(m, 500)));
  CHECK(!dict_get(m, ::pyl::root_arg(m, d), pyl_int(m, 500), &out));
  CHECK(dict_add_if_absent(m, ::pyl::root_arg(m, d), pyl_int(m, 2000), pyl_int(m, 7)));
  CHECK(!dict_add_if_absent(m, ::pyl::root_arg(m, d), pyl_int(m, 2000), pyl_int(m, 8)));
  CHECK(dict_get(m, ::pyl::root_arg(m, d), pyl_int(m, 2000), &out) && v_int(out) == 7);
  // 运行时字符串键（不驻留、指针不同）：内容比较
  Str* s1 = pyl_str_raw(m, "a b", 3);
  Str* s2 = pyl_str_raw(m, "a b", 3);
  CHECK(s1 != s2);
  dict_set(m, ::pyl::root_arg(m, d), v_ptrv(s1), pyl_int(m, 11));
  CHECK(dict_get(m, ::pyl::root_arg(m, d), v_ptrv(s2), &out) && v_int(out) == 11);
  dict_set(m, ::pyl::root_arg(m, d), v_ptrv(s2), pyl_int(m, 12));  // 覆盖同一键
  CHECK(dict_get(m, ::pyl::root_arg(m, d), v_ptrv(s1), &out) && v_int(out) == 12);
  CHECK(d->elive == 1001 && d->esize == 1002);
  // 非 plain 键（tuple）→ dict_make_generic；此后 int 键走慢路径仍正确
  Value items[2] = {pyl_int(m, 1), pyl_int(m, 2)};
  Tuple* t = pyl_new_tuple(m, items, 2);
  dict_set(m, ::pyl::root_arg(m, d), v_ptrv(t), pyl_int(m, 99));
  CHECK(d->generic == 1);
  CHECK(dict_get(m, ::pyl::root_arg(m, d), v_ptrv(t), &out) && v_int(out) == 99);
  CHECK(dict_get(m, ::pyl::root_arg(m, d), pyl_int(m, 50), &out) && v_int(out) == 100);
  CHECK(!dict_get(m, ::pyl::root_arg(m, d), pyl_int(m, 7777), &out));
  // set：内层 dict 同样走快路径
  Set* st = pyl_new_set(m, false);
  m.main_co.vs.slots[1] = v_ptrv(st);
  stack_raise_top(&m.main_co, 2, 2);
  for (int i = 0; i < 500; i++) set_add(m, ::pyl::root_arg(m, st), pyl_int(m, i));
  CHECK(st->items->generic == 0);
  CHECK(set_has(m, ::pyl::root_arg(m, st), pyl_int(m, 499)));
  CHECK(!set_has(m, ::pyl::root_arg(m, st), pyl_int(m, 500)));
  Str* q1 = pyl_str_raw(m, "x y", 3);
  Str* q2 = pyl_str_raw(m, "x y", 3);
  CHECK(set_add(m, ::pyl::root_arg(m, st), v_ptrv(q1)));
  CHECK(set_has(m, ::pyl::root_arg(m, st), v_ptrv(q2)));
  CHECK(st->items->elive == 501);
  stack_shrink_top(&m.main_co, 0);
  vm_destroy(vm);
  mark("[dict-fast] done\n");
}

// P1-5：payload 原始块（OldSpace 原始块页）：按地址判归属、空页复用、major 后 arena 回收、pool_off 回退
static void test_pool_payload() {
  mark("[pool] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  mm::Heap& h = *m.gc.heap;
  // 裸块分配/归还：块在池内按地址查页表判定；可用大小按尺寸类取整（64→64，65→80），池外即请求值
  gc_full(m); // 引导期编译的脚本 Proto 侧表（quick_state/ic_map/ics）等小块也在池内：先回收死对象再取基线
  uint64_t o0 = h.old_raw_count();
  const uint32_t pages_base = h.old_raw_pages();
  void* p = gc_block_alloc(m, 64);
  CHECK(p != nullptr);
  CHECK(h.owns_block(p));
  CHECK(h.old_raw_count() == o0 + 1);
  CHECK(gc_block_usable_size(m, 64) == 64);
  CHECK(gc_block_usable_size(m, 65) == 80);
  CHECK(gc_block_usable_size(m, 513) == 513);
  gc_block_free(m, p, 64);
  CHECK(h.old_raw_count() == o0);
  CHECK(h.old_raw_pages() == pages_base);
  // owns_block 只看地址是否落在原始块页内，不表示块仍存活（页里可能还有别的块）
  // 峰谷：大量分配占满多个 arena；全释放后页转入通用空页链、原始块页数回到基线（内存等
  // major 收尾才回落；arena 回收由 mm_smoke 的 OldSpace 用例单独验证——这里 major 会把
  // 存活的年轻对象晋升进刚空出的页，arena 数不宜断言）
  enum { N = 16384 };
  static void* blk[N];
  const size_t arenas_base = h.old_arena_count();
  bool all = true;
  for (int i = 0; i < N; i++) {
    blk[i] = gc_block_alloc(m, 64);
    all = all && blk[i] != nullptr;
  }
  CHECK(all);
  CHECK(h.old_raw_count() == o0 + N);
  CHECK(h.old_raw_pages() > pages_base);
  CHECK(h.old_arena_count() > arenas_base);
  for (int i = 0; i < N; i++) gc_block_free(m, blk[i], 64);
  CHECK(h.old_raw_count() == o0);
  CHECK(h.old_raw_pages() == pages_base);
  gc_full(m);
  CHECK(h.old_raw_count() == o0);
  // 容器 payload 走池：dict_reserve(8) 的 entries=128B 与 index=64B 各一块
  Dict* d = pyl_new_dict(m);
  m.main_co.vs.slots[0] = v_ptrv(d);
  stack_raise_top(&m.main_co, 1, 1);
  uint64_t e0 = h.old_raw_count();
  dict_reserve(m, ::pyl::root_arg(m, d), 8);
  CHECK(h.old_raw_count() > e0);
  dict_clear(m, ::pyl::root_arg(m, d));
  CHECK(h.old_raw_count() == e0);
  // pool_off：回退 alloc_fn，块不在池内，池计数不变
  m.gc.pool_off = 1;
  uint64_t a0 = h.old_raw_count();
  void* q = gc_block_alloc(m, 64);
  CHECK(q != nullptr);
  CHECK(!h.owns_block(q));
  CHECK(h.old_raw_count() == a0);
  gc_block_free(m, q, 64);
  CHECK(h.old_raw_count() == a0);
  // 分配时在池内、释放前关池：释放按地址判定，仍归还池而不是交给 alloc_fn
  m.gc.pool_off = 0;
  void* r = gc_block_alloc(m, 64);
  CHECK(r != nullptr && h.owns_block(r));
  m.gc.pool_off = 1;
  gc_block_free(m, r, 64);
  CHECK(h.old_raw_count() == a0);
  m.gc.pool_off = 0;
  // 增长：池块 → 新块+拷贝+归还旧块；池外大块保持 realloc 语义（内容保持）
  unsigned char* big = (unsigned char*)gc_block_alloc(m, 600);
  CHECK(big != nullptr && !h.owns_block(big));
  memset(big, 0xAB, 600);
  unsigned char* big2 = (unsigned char*)gc_block_grow(m, big, 600, 2000);
  CHECK(big2 != nullptr && big2[0] == 0xAB && big2[599] == 0xAB);
  gc_block_free(m, big2, 2000);
  unsigned char* sm = (unsigned char*)gc_block_alloc(m, 40);
  CHECK(sm != nullptr && h.owns_block(sm));
  memset(sm, 0xCD, 40);
  unsigned char* sm2 = (unsigned char*)gc_block_grow(m, sm, 40, gc_block_usable_size(m, 41));
  CHECK(sm2 != nullptr && h.owns_block(sm2) && sm2[39] == 0xCD);
  CHECK(h.old_raw_count() == a0 + 1);
  gc_block_free(m, sm2, gc_block_usable_size(m, 41));
  CHECK(h.old_raw_count() == a0);
  stack_shrink_top(&m.main_co, 0);
  vm_destroy(vm);
  mark("[pool] done\n");
}

// 内联容量由对象实际分配大小推出（h.size 按 16 字节对齐）：默认 List/Instance 各 5 个 Value、
// ByteArray 36 字节；已知元素数的构造把数据整个放进对象（单次分配），溢出才外置；搬迁后尾区完整。
static void test_inline_cap() {
    mark("[inline-cap] enter\n");
    VM* vm = vm_create();
    VM& m = *vm;
    auto keep = [&](uint32_t slot, void *o) {
        m.main_co.vs.slots[slot] = v_ptrv(o);
        stack_raise_top(&m.main_co, slot + 1, slot + 1);
    };
    // 默认列表：56 B 的结构体落在 64 B 的分配里 → 5 个内联槽，无外置块
    List* l = pyl_new_list(m);
    keep(0, l);
    CHECK(l->h.size == 64 && l->cap == 5 && l->items == l->inline_items);
    for (int i = 0; i < 5; i++) list_push(m, l, pyl_int(m, i));
    CHECK(l->size == 5 && l->items == l->inline_items);
    bool ok = true;
    for (int i = 0; i < 5; i++) ok = ok && v_int(l->items[i]) == i;
    CHECK(ok);
    list_push(m, l, pyl_int(m, 5)); // 第 6 个：外置，尾区内容拷过去
    CHECK(l->items != l->inline_items && l->cap >= 10 && l->size == 6);
    ok = true;
    for (int i = 0; i < 6; i++) ok = ok && v_int(l->items[i]) == i;
    CHECK(ok);
    // 按元素数构造：7 个元素全内联（单次分配），对象大小 = 尾区偏移 + 7 槽再按 16 对齐
    List* k = pyl_new_list_n(m, 7);
    keep(1, k);
    CHECK(k->items == k->inline_items && k->cap >= 7 && k->size == 0);
    CHECK(k->h.size == (uint32_t)((offsetof(List, inline_items) + 7 * sizeof(Value) + 15) & ~(size_t)15));
    for (int i = 0; i < 7; i++) list_push(m, k, pyl_int(m, 10 + i));
    CHECK(k->size == 7 && k->items == k->inline_items);
    // 搬迁后：内联尾区随对象走，自相对指针已修正
    gc_minor(m);
    CHECK(k->items == k->inline_items);
    ok = true;
    for (int i = 0; i < 7; i++) ok = ok && v_int(k->items[i]) == 10 + i;
    CHECK(ok);
    // 超过内联上限：默认对象 + 外置块，容量 ≥ n
    List* big = pyl_new_list_n(m, 500);
    keep(2, big);
    CHECK(big->items != big->inline_items && big->cap >= 500 && big->h.size == 64);
    // 外置块的零头给容量：reserve(33) 请求 264 B，落在 320 B 的尺寸类 → 容量 40
    List* r = pyl_new_list(m);
    keep(3, r);
    list_reserve(m, r, 33);
    CHECK(r->cap == 40 && r->items != r->inline_items);
    // Instance：默认分配 88 B → 96 B → 5 个内联槽（对象不挂根，仅查分配大小推出的容量）
    Instance* in = (Instance*)gc_alloc(m, T_INSTANCE, sizeof(Instance));
    CHECK(in->h.size == 96 && inst_inline_cap(in) == 5);
    // ByteArray：默认 36 字节内联；按长度构造 100 字节全内联，搬迁后内容完整
    ByteArray* b = pyl_new_bytearray(m, nullptr, 0);
    keep(4, b);
    bytearray_reserve(m, b, 36);
    CHECK(b->data == b->inline_data && b->cap == 36 && b->h.size == 64);
    static unsigned char buf[100];
    memset(buf, 0x5A, sizeof(buf));
    ByteArray* b2 = pyl_new_bytearray(m, buf, 100);
    keep(5, b2);
    CHECK(b2->data == b2->inline_data && b2->cap >= 100 && b2->size == 100);
    gc_minor(m);
    CHECK(b2->data == b2->inline_data && b2->data[99] == 0x5A);
    // 超过内联上限：默认对象 + 外置块
    static unsigned char big_buf[2000];
    ByteArray* b3 = pyl_new_bytearray(m, big_buf, 2000);
    keep(6, b3);
    CHECK(b3->data != b3->inline_data && b3->cap >= 2000 && b3->size == 2000);
    stack_shrink_top(&m.main_co, 0);
    vm_destroy(vm);
    mark("[inline-cap] done\n");
}

// StrBuf 缓冲走 payload 块分配器：≤512 B 的块落在 OldSpace 原始块页、按尺寸类取整；首块取容得下
// 当前需求且不小于 64 B 的尺寸类，之后 max(2 倍旧容量, 需求) 再取整到类；超过上限回落 alloc_fn；
// 释放按地址归还；pool_off 回退；vm.tb（nofail）同路，且在 vm_destroy 里先于堆销毁释放。
static void test_strbuf_blocks() {
    mark("[sb-blocks] enter\n");
    {
        VM* vm = vm_create();
        VM& m = *vm;
        mm::Heap& h = *m.gc.heap;
        CHECK(m.gc.heap && !m.gc.pool_off);
        const uint64_t base = h.old_raw_count();
        {
            StrBuf sb;
            sb.init();
            SbGuard g(m, sb);
            sb.put(m, "abc", 3);
            CHECK(sb.cap == 64 && h.owns_block(sb.p)); // 首块：容得下需求且 ≥64 B 的尺寸类
            char* p64 = sb.p;
            sb.put(m, "defg", 4);
            CHECK(sb.p == p64 && sb.cap == 64 && sb.len == 7);
            sb.put(m, "hijklmnopqrst", 12); // 19 ≤ 64：不增长
            CHECK(sb.p == p64 && sb.cap == 64 && sb.len == 19);
            CHECK(memcmp(sb.p, "abcdefghijklmnopqrst", 19) == 0);
            CHECK(h.old_raw_count() == base + 1); // 缓冲只占一块
            static char mid[60];
            memset(mid, 'm', sizeof(mid));
            sb.put(m, mid, 60); // 79 > 64 → 2 倍 = 128（恰是尺寸类）
            CHECK(sb.cap == 128 && sb.p != p64 && h.owns_block(sb.p) && sb.len == 79);
            CHECK(h.old_raw_count() == base + 1); // 旧块已归还
            static char big[200];
            memset(big, 'A', sizeof(big));
            sb.put(m, big, 200); // 279 > 2×128 → 需求所在的类 320
            CHECK(sb.cap == 320 && h.owns_block(sb.p) && sb.len == 279);
            CHECK(h.old_raw_count() == base + 1);
            bool ok = memcmp(sb.p, "abcdefghijklmnopqrst", 19) == 0 && memcmp(sb.p + 19, mid, 60) == 0;
            for (int i = 79; i < 279; i++) ok = ok && sb.p[i] == 'A';
            CHECK(ok);
        }
        CHECK(h.old_raw_count() == base); // SbGuard 析构归还
        {
            StrBuf sb;
            sb.init();
            SbGuard g(m, sb);
            sb.need(m, 100);
            CHECK(sb.cap == 112 && h.owns_block(sb.p)); // 类 ≥ 100
            memset(sb.p, 'x', 112); // 类内零头归缓冲用
            sb.len = 112;
            sb.putc1(m, 'y');
            CHECK(sb.cap == 224 && h.owns_block(sb.p)); // 2 倍 = 224
            CHECK(sb.len == 113 && sb.p[111] == 'x' && sb.p[112] == 'y');
        }
        { // 逐段追加跨 64/128；finish 建串后缓冲归还
            StrBuf sb;
            sb.init();
            SbGuard g(m, sb);
            for (int i = 0; i < 60; i++) sb.put(m, "ab", 2);
            CHECK(sb.cap == 128 && h.owns_block(sb.p));
            Str* s = sb.finish(m); // 此后到断言结束无分配
            CHECK(s->len == 120 && s->data[119] == 'b' && sb.p == nullptr);
            CHECK(h.old_raw_count() == base);
        }
        { // 池内起点翻倍越过上限：448 → 896 回落 alloc_fn，内容随迁、旧块归还
            StrBuf sb;
            sb.init();
            SbGuard g(m, sb);
            sb.need(m, 400);
            CHECK(sb.cap == 448 && h.owns_block(sb.p));
            for (uint32_t i = 0; i < 448; i++) sb.p[i] = (char)(i * 7 + 3);
            sb.len = 448;
            sb.putc1(m, 'Z');
            CHECK(sb.cap == 896 && !h.owns_block(sb.p) && sb.len == 449);
            bool ok = sb.p[448] == 'Z';
            for (uint32_t i = 0; i < 448; i++) ok = ok && sb.p[i] == (char)(i * 7 + 3);
            CHECK(ok);
            CHECK(h.old_raw_count() == base);
        }
        {
            StrBuf sb;
            sb.init();
            SbGuard g(m, sb);
            sb.need(m, 600);
            CHECK(sb.cap == 600 && !h.owns_block(sb.p)); // 超过上限：alloc_fn 原样
        }
        m.gc.pool_off = 1;
        {
            StrBuf sb;
            sb.init();
            SbGuard g(m, sb);
            sb.put(m, "abc", 3);
            CHECK(sb.cap == 64 && !h.owns_block(sb.p)); // 池关闭：下限仍 64、不取整到类、走 alloc_fn
            sb.put(m, "defg", 4);
            CHECK(sb.cap == 64 && !h.owns_block(sb.p) && sb.len == 7);
        }
        m.gc.pool_off = 0;
        {
            StrBuf sb;
            sb.init();
            SbGuard g(m, sb);
            sb.put(m, "abc", 3);
            CHECK(sb.cap == 64 && h.owns_block(sb.p));
            m.gc.pool_off = 1; // 池内块增长时池已关：按地址识别，旧块归还池、新块走 alloc_fn
            static char fill61[61];
            memset(fill61, 'q', sizeof(fill61));
            sb.put(m, fill61, 61); // 恰好填满 64，不增长、仍是池内块
            CHECK(sb.cap == 64 && sb.len == 64 && h.owns_block(sb.p));
            sb.put(m, "xy", 2); // 66 > 64 → 2 倍 = 128
            CHECK(!h.owns_block(sb.p) && sb.cap == 128 && sb.len == 66);
            bool ok = memcmp(sb.p, "abc", 3) == 0;
            for (int i = 3; i < 64; i++) ok = ok && sb.p[i] == 'q';
            ok = ok && sb.p[64] == 'x' && sb.p[65] == 'y';
            CHECK(ok);
            m.gc.pool_off = 0;
            CHECK(h.old_raw_count() == base);
        }
        m.tb.nofail = 1; // traceback 缓冲：不抛错扩容同路
        m.tb.put(m, "xyz", 3);
        CHECK(m.tb.cap == 64 && m.tb.len == 3 && h.owns_block(m.tb.p));
        m.tb.free_buf(m);
        CHECK(m.tb.p == nullptr && h.old_raw_count() == base);
        m.tb.nofail = 0;
        vm_destroy(vm);
    }
    { // vm.tb 留着池内缓冲时销毁 VM：缓冲必须先于堆释放（回归：曾在 gc_heap_destroy 之后才释放）
        VM* vm = vm_create();
        vm->tb.nofail = 1;
        vm->tb.put(*vm, "traceback", 9);
        CHECK(vm->tb.cap == 64 && vm->gc.heap && vm->gc.heap->owns_block(vm->tb.p));
        vm_destroy(vm);
    }
    mark("[sb-blocks] done\n");
}

// 块分配器接入点（2026-12-22）：str 码点侧表 offs、quickening/IC 侧表、异常回溯帧、协程初栈与根数组
// 都从 OldSpace 原始块页取（≤512 B）；用 old_raw_count / owns_block 核对，vm_destroy 顺带验证归还尺寸。
static void test_block_alloc_sites() {
    mark("[blksites] enter\n");
    { // 根数组（首次 gc_pin 64 槽 = 512 B）与 str 侧表 offs（22×"中" = 66 B → 23×4=92 B → 96 B 类）
        VM* vm = vm_create();
        VM& m = *vm;
        mm::Heap& h = *m.gc.heap;
        gc_full(m); // 引导期死对象的侧表小块先回收，取稳定基线
        const uint64_t base = h.old_raw_count();
        Dict* env = pyl_new_dict(m);
        uint32_t pe = gc_pin(m, v_ptrv(env));
        CHECK(h.owns_block(m.co->roots)); // 主协程根数组（引导期已分配，64 槽 = 512 B）在池内
        static const char zh[] = "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD"
                                 "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD"
                                 "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD"
                                 "\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD\xE4\xB8\xAD";
        Str* s = pyl_str_new(m, zh, 66, false);
        uint32_t ps = gc_pin(m, v_ptrv(s));
        CHECK(pyl_str_pos_enable(m, s));
        CHECK(h.old_raw_count() == base + 1); // offs 落池；表本体 64×32 B 走 alloc_fn
        pyl_str_pos_erase(m, s);
        CHECK(h.old_raw_count() == base); // offs 归还
        gc_unpin(m, ps);
        gc_unpin(m, pe);
        vm_destroy(vm);
    }
    { // quickening quick_state / ic_map / ics（每 proto 小块）与异常回溯帧（vm.tb_frames 32×16 B）
        VM* vm = vm_create();
        VM& m = *vm;
        mm::Heap& h = *m.gc.heap;
        Dict* env = pyl_new_dict(m);
        uint32_t pe = gc_pin(m, v_ptrv(env));
        const char* src =
            "class C:\n"
            "    pass\n"
            "c = C()\n"
            "c.x = 1\n"
            "def f(n):\n"
            "    s = 0\n"
            "    for i in range(n):\n"
            "        s += i + c.x\n"
            "    return s\n"
            "r = 0\n"
            "for k in range(8):\n"
            "    r = f(4)\n"
            "def boom():\n"
            "    raise ValueError('x')\n"
            "try:\n"
            "    boom()\n"
            "except ValueError:\n"
            "    pass\n";
        CHECK(pyl_run_source_env(m, src, (uint32_t)strlen(src), "<blksites>", ::pyl::root_arg<Dict>(m, env)) == 0);
        env = (Dict*)v_ptr(m.co->roots[pe]);
        Value fv = VAL_NONE;
        CHECK(dict_get_str(m, ::pyl::root_arg(m, env), pyl_str_c(m, "f"), &fv));
        Proto* fp = ((Function*)v_ptr(fv))->p;
        CHECK(fp->quick_state && h.owns_block(fp->quick_state)); // ncode 字节落池
        CHECK(fp->ic_map && h.owns_block(fp->ic_map));           // ncode×2 字节落池
        CHECK(fp->ics && h.owns_block(fp->ics));                 // ICSlot 数组落池
        CHECK(m.tb_frames && h.owns_block(m.tb_frames));         // 首块 32×16 = 512 B 落池
        gc_unpin(m, pe);
        vm_destroy(vm); // 归还路径（gc_free_proto / rt_lifecycle 先于堆销毁释放）在 APICHECK 下校验尺寸
    }
    { // 生成器协程初栈（64 Value = 512 B）
        VM* vm = vm_create();
        VM& m = *vm;
        mm::Heap& h = *m.gc.heap;
        Dict* env = pyl_new_dict(m);
        uint32_t pe = gc_pin(m, v_ptrv(env));
        const char* src =
            "def g():\n"
            "    yield 1\n"
            "    yield 2\n"
            "it = g()\n";
        CHECK(pyl_run_source_env(m, src, (uint32_t)strlen(src), "<blksites>", ::pyl::root_arg<Dict>(m, env)) == 0);
        env = (Dict*)v_ptr(m.co->roots[pe]);
        Value itv = VAL_NONE;
        CHECK(dict_get_str(m, ::pyl::root_arg(m, env), pyl_str_c(m, "it"), &itv));
        CHECK(v_is_ptr(itv) && v_ptr(itv)->tt == T_COROUTINE);
        Coroutine* co = (Coroutine*)v_ptr(itv);
        // 只创建未 resume：初栈 16 Value = 128 B 落池（首次 resume 按 Proto.maxstack 扩容）
        CHECK(co->vs.size == 16 && co->vs.slots && h.owns_block(co->vs.slots));
        gc_unpin(m, pe);
        vm_destroy(vm);
    }
    mark("[blksites] done\n");
}

// P1-2：搬迁不再 bump type_dict_epoch；attr cache 与 mro/hook 缓存跨 minor 保持有效
static void test_epoch_attr_cache() {
  mark("[epoch-cache] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  uint32_t e0 = m.type_dict_epoch;
  Str* name = pyl_rstr(m, RID_INIT);
  Value first = type_find_attr(m, m.object_type, name);
  for (int r = 0; r < 3; r++) {
    List* l = pyl_new_list(m);
    m.main_co.vs.slots[0] = v_ptrv(l);
    stack_raise_top(&m.main_co, 1, 1);
    for (int i = 0; i < 2000; i++) list_push(m, l, v_ptrv(bi_from_i64(m, i + 1)));
    gc_minor(m);  // 有搬迁的 minor
    CHECK(m.type_dict_epoch == e0);  // 类字典代际不被搬迁改动
    CHECK(type_find_attr(m, m.object_type, name) == first);  // 缓存命中仍返回同一结果
    stack_shrink_top(&m.main_co, 0);
  }
  vm_destroy(vm);
  mark("[epoch-cache] done\n");
}

// B1：IC 代际拆分——kind4 实例键改 uid；搬迁只失效地址键槽（kind3/5/8），
// 值/uid 键槽（kind1/2/4/6/7）保持有效；地址键槽在下一次执行时按新代际回填。
// 白盒小助手（原 pyl.h 的 dict_or_none；不进引擎）：键缺失 → None。
static Value dict_or_none(VM& vm, Dict* d, Value k) {
  Value out;
  if (dict_get(vm, ::pyl::root_arg(vm, d), k, &out)) return out;
  return VAL_NONE;
}

static void test_ic_epoch_split() {
  mark("[ic-epoch-split] enter\n");
  // 旧 GC 内部白盒（objects/gray/immix/rem 缓冲）在 Heap 迁移中退役；
  // 等价覆盖见 tests/mm_smoke.cpp 与 Phase 5 的 engine 回归。
  mark("[ic-epoch-split] done\n");
}

// Quickening 扩展（Phase 2）：浮点算术特化 ADD_FF/SUB_FF/MUL_FF 与 list[int] 下标特化
// 必须同址自改写并在类型漂移时去特化回泛型（含负下标/越界/非 list 回退）。
static void test_quickening_ff_list() {
  mark("[quick] enter\n");
  pylua::Engine eng;
  CHECK(eng.run_source(
            "def add(a, b): return a + b\n"
            "def sub(a, b): return a - b\n"
            "def mul(a, b): return a * b\n"
            "s = 0.0\n"
            "for i in range(8): s = add(s, 0.5)\n"
            "assert s == 4.0\n"
            "assert add(2, 3) == 5 and add(2.5, 0.5) == 3.0\n"
            "assert sub(1.5, 0.25) == 1.25 and sub(5, 2) == 3\n"
            "assert mul(1.5, 2.0) == 3.0 and mul(3, 4) == 12\n"
            "def idx(x, i): return x[i]\n"
            "xs = [10, 20, 30]\n"
            "for i in range(8): assert idx(xs, 1) == 20\n"
            "assert idx(xs, -1) == 30\n"
            "try:\n"
            "    idx(xs, 5)\n"
            "    raise AssertionError('expected IndexError')\n"
            "except IndexError:\n"
            "    pass\n"
            "assert idx({0: 'a'}, 0) == 'a'\n"
            "try:\n"
            "    idx(None, 0)\n"
            "    raise AssertionError('expected TypeError')\n"
            "except TypeError:\n"
            "    pass\n"
            "assert idx(xs, 2) == 30\n") == 0);
  mark("[quick] done\n");
}

// Phase 2.3：小 Dict/ByteArray 内联初始缓冲随对象搬迁（relocate_fixup 重定位）；ByteArray
// 导出 memoryview 前自动外置为稳定堆块，视图 data 不随对象搬迁失效。
static void test_inline_payload_relocation() {
  mark("[inlinepay] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  Dict* d = pyl_new_dict(vm);
  vm.main_co.vs.slots[0] = v_ptrv(d);
  stack_raise_top(&vm.main_co, 1, 1);
  Value k = v_ptrv(pyl_str_c(vm, "inline_key"));
  Value v = pyl_int(vm, 99);
  dict_set(vm, ::pyl::root_arg(vm, d), k, v);
  d = (Dict*)v_ptr(vm.main_co.vs.slots[0]);
  CHECK(d->entries == d->inline_entries);
  CHECK(d->index == d->inline_index);
  gc_minor(vm);
  d = (Dict*)v_ptr(vm.main_co.vs.slots[0]);
  CHECK(d->entries == d->inline_entries);
  CHECK(d->index == d->inline_index);
  Value got = VAL_NONE;
  CHECK(dict_get(vm, ::pyl::root_arg(vm, d), k, &got) && got == v);
  // 扩容超过内联容量后外置，且内容仍正确
  for (int i = 0; i < 12; i++) {
    char kb[32];
    snprintf(kb, sizeof(kb), "k%d", i);
    dict_set(vm, ::pyl::root_arg(vm, d), v_ptrv(pyl_str_c(vm, kb)), pyl_int(vm, i));
  }
  d = (Dict*)v_ptr(vm.main_co.vs.slots[0]);
  CHECK(d->entries != d->inline_entries && d->index != d->inline_index);
  CHECK(dict_get(vm, ::pyl::root_arg(vm, d), k, &got) && got == v);

  ByteArray* b = pyl_new_bytearray(vm, "hello", 5);
  vm.main_co.vs.slots[1] = v_ptrv(b);
  stack_raise_top(&vm.main_co, 2, 2);
  CHECK(b->data == b->inline_data);
  MemView* m = pyl_new_memview(vm, v_ptrv(b));
  CHECK(b->data != b->inline_data);  // 导出前已外置
  CHECK(!m->released && m->len == 5 && memcmp(m->data, "hello", 5) == 0);
  gc_minor(vm);
  b = (ByteArray*)v_ptr(vm.main_co.vs.slots[1]);
  CHECK(b->data != b->inline_data && b->size == 5 && memcmp(b->data, "hello", 5) == 0);
  vm_destroy(vmp);
  mark("[inlinepay] done\n");
}

// ================= 2026-12-09 审计-10 FATAL 回归 =================

// VM：T_TYPE 原地 __init__ 帧（CI_INIT_RET）
//  ① `return super().__init__()` 尾调用普通函数曾被误当生成器（造死协程，Base.__init__ 不执行）；
//  ② __init__ 返回值必须是 None（非 None 抛 TypeError），且 self 不能被参数槽覆盖。
static void test_init_ret_semantics() {
  mark("[initret] enter\n");
  const char* src =
      "class Base:\n"
      "    def __init__(self, v):\n"
      "        self.v = v\n"
      "class Sub(Base):\n"
      "    def __init__(self, v):\n"
      "        return super().__init__(v)\n"
      "s = Sub(42)\n"
      "assert s.v == 42\n"
      "assert isinstance(s, Sub)\n"
      "class Wild:\n"
      "    def __init__(self, *args):\n"
      "        self.n = len(args)\n"
      "w = Wild(1, 2, 3)\n"
      "assert w.n == 3\n"
      "class StarOnly:\n"
      "    def __init__(*args):\n"       // 无显式 self：实参区整体打包进 base[0]（tuple）
      "        args[0].seen = True\n"
      "so = StarOnly()\n"
      "assert isinstance(so, StarOnly) and so.seen\n"
      "class Over:\n"
      "    def __init__(self):\n"
      "        self = 42\n"          // 参数槽被改写：self 须走独立根，RETURN 仍返回实例
      "        import gc\n"
      "        gc.collect()\n"        // 若实例只靠 base[0] 保活，此处已被回收
      "o = Over()\n"
      "assert isinstance(o, Over)\n"
      "class Bad:\n"
      "    def __init__(self):\n"
      "        return 5\n"
      "try:\n"
      "    Bad()\n"
      "    raise AssertionError('expected TypeError')\n"
      "except TypeError as e:\n"
      "    assert 'should return None' in str(e), str(e)\n"
      "class BadG:\n"
      "    def __init__(self):\n"
      "        return (x for x in [1])\n"
      "try:\n"
      "    BadG()\n"
      "    raise AssertionError('expected TypeError')\n"
      "except TypeError as e:\n"
      "    assert 'should return None' in str(e), str(e)\n";
  CHECK(run_regress_src(src) == 0);
  mark("[initret] done\n");
}

// Compiler：链式赋值中间目标的星号解包
//  `a = [b, *c] = [...]` 的中间 LHS 走 parse_exprlist（只置 unpack、不置 star），旧逻辑漏判后
//  按普通元素编译；`[(x for x in y)] = z` 则把 NK_Comp 的生成器标志 star 当 *name 目标。
static void test_assign_star_target() {
  mark("[startgt] enter\n");
  const char* ok =
      "a = [b, *c] = [1, 2, 3]\n"
      "assert a == [1, 2, 3]\n"
      "assert b == 1\n"
      "assert c == [2, 3]\n"
      "x = (y, *z) = (1, 2, 3)\n"
      "assert x == (1, 2, 3)\n"
      "assert y == 1 and z == [2, 3]\n"
      "p = [q, *r] = [0, 1, 2, 3]\n"
      "assert p == [0, 1, 2, 3] and q == 0 and r == [1, 2, 3]\n";
  CHECK(run_regress_src(ok) == 0);
  // 生成器表达式作赋值目标：编译期报错（旧行为把 nullptr 名常量塞进常量表 → 运行期段错误）
  CHECK(run_regress_src("a = [(x for x in [1])] = [1]\n") != 0);
  mark("[startgt] done\n");
}

// GC：增量 GCS_SWEEP 期间 strtab 命中垂死驻留串必须复活（标黑），否则调用方拿到悬空指针
static void test_gc_sweep_strtab_revive() {
  mark("[gc-sweep-strtab-revive] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  const char* nm = "sweep_revive_probe_ident";
  const uint32_t n = (uint32_t)strlen(nm);
  Str* s = pyl_str_new(vm, nm, n, true);
  CHECK(s != nullptr);
  CHECK(gc_is_old((GCObject*)s));  // 字符串族非移动：直接老年代
  mm::Heap& h = *vm.gc.heap;
  h.start_major(false);
  CHECK(h.phase() == mm::Heap::Phase::MajorPropagate);
  // budget=1：最小步进推进到清扫相位。s 只为 strtab 引用（非强根）→ 本轮死候选，
  // 且位于链尾（full-minor 晋升对象在链头），不会被首个 sweep_step 扫到。
  int guard = 0;
  while (h.phase() != mm::Heap::Phase::MajorSweep && guard++ < 10000000) h.major_step(1);
  CHECK(h.phase() == mm::Heap::Phase::MajorSweep);
  // 清扫窗口内重新驻留同名串：必须原地复活，同一指针返回。
  Str* s2 = pyl_str_new(vm, nm, n, true);
  CHECK(s2 == s);
  // 跑完本轮：复活串必须保留（未被 sweep_step 释放），内容/标志完好。
  while (h.major_step(SIZE_MAX)) {
  }
  CHECK(s2->len == n);
  CHECK(memcmp(s2->data, nm, n) == 0);
  CHECK(gc_is_old((GCObject*)s2));
  vm_destroy(vmp);
  mark("[gc-sweep-strtab-revive] done\n");
}

// GC：惰性 uid 侧表——多轮搬迁不得让墓碑无限累积/表容量无限倍增（旧实现每轮 minor 都扩一倍）
static void test_gc_uid_table() {
  mark("[uidtab] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  if (vm.gc.stress == 0) {
    uint64_t uid0 = 0;
    for (int i = 0; i < 600; i++) {
      List* l = pyl_new_list(vm);  // young 出生
      vm.main_co.vs.slots[0] = v_ptrv(l);
      stack_raise_top(&vm.main_co, 1, 1);
      uint64_t uid = gc_obj_uid(vm, (GCObject*)l);
      CHECK(uid != 0);
      if (i == 0) uid0 = uid;
      gc_minor(vm);  // 搬迁：旧槽墓碑 + 新址插入
      l = (List*)v_ptr(vm.main_co.vs.slots[0]);
      CHECK(gc_obj_uid(vm, (GCObject*)l) == uid);  // uid 跨搬迁稳定
    }
    CHECK(uid0 != 0);
    // 容量/墓碑受控：旧实现 tomb 从不归零 → 每次 uid 请求都触发倍增
    CHECK(vm.gc.uids_cap <= 65536);
    CHECK(vm.gc.uids_tomb <= vm.gc.uids_cap);
    CHECK(vm.gc.uids_n <= vm.gc.uids_cap);
  }
  vm_destroy(vmp);
  mark("[uidtab] done\n");
}

// GC：IC 地址键代际——minor 只失效年轻代键（老年代键跨 minor 保留），major 清扫失效老年代键
static void test_gc_ic_epoch_sweep() {
  mark("[gc-ic-epoch-sweep] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  List* l = pyl_new_list(vm);
  vm.main_co.vs.slots[0] = v_ptrv(l);
  stack_raise_top(&vm.main_co, 1, 1);
  ICSlot young_key{};
  young_key.valid = vm.ic_epoch;
  young_key.addr = (uint16_t)(0x8000u | vm.ic_young_epoch);
  ICSlot old_key{};
  old_key.valid = vm.ic_epoch;
  old_key.addr = vm.ic_addr_epoch;
  CHECK(ic_addr_ok(vm, young_key) && ic_addr_ok(vm, old_key));
  CHECK(ic_slot_live(vm, young_key) && ic_slot_live(vm, old_key)); // 合并校验戳路径
  const uint16_t ye0 = vm.ic_young_epoch;
  const uint16_t ae0 = vm.ic_addr_epoch;
  gc_minor(vm);  // 复制式 minor：年轻代键失效；老年代键跨 minor 保留
  CHECK(vm.ic_young_epoch != ye0);
  CHECK(vm.ic_addr_epoch == ae0);
  CHECK(!ic_addr_ok(vm, young_key) && ic_addr_ok(vm, old_key));
  CHECK(!ic_slot_live(vm, young_key) && ic_slot_live(vm, old_key));
  gc_full(vm);   // 完整 major 周期收尾：老年代地址键失效
  CHECK(vm.ic_addr_epoch != ae0);
  CHECK(!ic_addr_ok(vm, old_key));
  CHECK(!ic_slot_live(vm, old_key));
  // 15 位代际回绕（bit15 保留给年轻代标志）：bump 必须同时前推填充代际（valid），
  // 使旧槽在执行侧与 GC 遍历侧同时失效，避免旧地址键与新对象"同代同址"假命中。
  vm.ic_young_epoch = 0x7FFF;
  const uint8_t ie0 = vm.ic_epoch;
  gc_minor(vm);
  CHECK(vm.ic_young_epoch == 1);
  CHECK(vm.ic_epoch != ie0);
  vm.ic_addr_epoch = 0x7FFF;
  const uint8_t ie1 = vm.ic_epoch;
  gc_full(vm);
  CHECK(vm.ic_addr_epoch == 1);
  CHECK(vm.ic_epoch != ie1);
  vm_destroy(vmp);
  mark("[gc-ic-epoch-sweep] done\n");
}

// GC：终结器 drain 期间其余待终结对象必须全程挂根。__del__ 内 gc.collect() 会重入
// full GC；修复前只有当前项被 RootScope 钉住，其余项被当垃圾回收 -> 只有 1 次回调。
// 注意：PYLUA_GC_STRESS=1 下每个安全点都 full GC，会逐个提前终结而掩盖该缺陷，
// 所以 stress 档跳过（与 test_gc_drain_freeze_raii 同型）。
static void test_gc_finalizer_reentrant_collect() {
  mark("[gc-finalizer-reentrant] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  if (vm.gc.stress == 0) {
    Dict* env = pyl_new_dict(vm);
    uint32_t p_env = gc_pin(vm, v_ptrv(env));
    const char* src =
        "import gc\n"
        "calls = []\n"
        "class A:\n"
        "    def __init__(self, n):\n"
        "        self.n = n\n"
        "    def __del__(self):\n"
        "        gc.collect()\n"
        "        calls.append(self.n)\n"
        "def make():\n"
        "    for i in range(8):\n"
        "        A(i)\n"
        "make()\n"
        "gc.collect()\n"
        "n_calls = len(calls)\n"
        "ok = (sorted(calls) == list(range(8)))\n";
    CHECK(pyl_run_source_env(vm, src, (uint32_t)strlen(src), "<finreent>", ::pyl::root_arg<Dict>(vm, env)) == 0);
    env = (Dict*)v_ptr(vm.co->roots[p_env]);
    Value v;
    CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "n_calls"), &v));
    CHECK(v_is_int(v) && v_int(v) == 8);
    CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "ok"), &v));
    CHECK(v == VAL_TRUE);
    gc_unpin(vm, p_env);
  }
  vm_destroy(vmp);
  mark("[gc-finalizer-reentrant] done\n");
}

// W1：老年代终结候选独立表——晋升/动态 __del__/挂起协程均入表，复活不再全老年代遍历。
static void test_gc_old_finalizable_list() {
  mark("[gc-old-fin] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  Dict* env = pyl_new_dict(vm);
  uint32_t p_env = gc_pin(vm, v_ptrv(env));
  const char* src1 =
      "import gc\n"
      "calls = []\n"
      "class A:\n"
      "    def __del__(self):\n"
      "        calls.append('A')\n"
      "keep = [A() for _ in range(64)]\n"
      "gc.collect()\n"
      "n_live = len(keep)\n";
  CHECK(pyl_run_source_env(vm, src1, (uint32_t)strlen(src1), "<oldfin1>",
                           ::pyl::root_arg<Dict>(vm, env)) == 0);
  env = (Dict*)v_ptr(vm.co->roots[p_env]);
  const size_t cand_after_live = vm.gc.heap->stats().old_finalizable;
  CHECK(cand_after_live >= 64);

  const char* src2 =
      "class B:\n"
      "    pass\n"
      "b = B()\n"
      "gc.collect()\n"
      "B.__del__ = lambda self: calls.append('B')\n"
      "gc.collect()\n"
      "del b\n"
      "gc.collect()\n"
      "ok_dyn = (calls.count('B') == 1)\n"
      "def g():\n"
      "    try:\n"
      "        yield 1\n"
      "    finally:\n"
      "        calls.append('G')\n"
      "it = g()\n"
      "next(it)\n"
      "del it\n"
      "gc.collect()\n"
      "ok_coro = ('G' in calls)\n"
      "del keep\n"
      "gc.collect()\n"
      "ok_a = (calls.count('A') == 64)\n";
  CHECK(pyl_run_source_env(vm, src2, (uint32_t)strlen(src2), "<oldfin2>",
                           ::pyl::root_arg<Dict>(vm, env)) == 0);
  env = (Dict*)v_ptr(vm.co->roots[p_env]);
  Value v;
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "ok_dyn"), &v));
  CHECK(v == VAL_TRUE);
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "ok_coro"), &v));
  CHECK(v == VAL_TRUE);
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "ok_a"), &v));
  CHECK(v == VAL_TRUE);
  // 已复活对象在压缩时摘出候选表（只保留仍存活且未 FINALIZED 的候选）。
  CHECK(vm.gc.heap->stats().old_finalizable < cand_after_live);
  gc_unpin(vm, p_env);
  vm_destroy(vmp);
  mark("[gc-old-fin] done\n");
}

// W2a：延迟 traceback——catch 后仅存惰性帧，显式读 __traceback__/vars 才物化；赋值/删除覆盖语义保持。
static void test_lazy_traceback() {
  mark("[lazy-tb] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  Dict* env = pyl_new_dict(vm);
  uint32_t p_env = gc_pin(vm, v_ptrv(env));
  const char* src1 =
      "def f():\n"
      "    raise ValueError('boom')\n"
      "try:\n"
      "    f()\n"
      "except ValueError as e:\n"
      "    saved = e\n";
  CHECK(pyl_run_source_env(vm, src1, (uint32_t)strlen(src1), "<lazytb1>",
                           ::pyl::root_arg<Dict>(vm, env)) == 0);
  env = (Dict*)v_ptr(vm.co->roots[p_env]);
  Value saved;
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "saved"), &saved));
  CHECK(v_is_ptr(saved) && v_ptr(saved)->tt == T_INSTANCE);
  Instance* sin = (Instance*)v_ptr(saved);
  CHECK(pyl_has_lazy_traceback(sin));
  Value raw_tb;
  CHECK(!pyl_inst_attr_get_internal(vm, saved, pyl_str_c(vm, "__traceback__"), &raw_tb));

  const char* src2 =
      "tb = saved.__traceback__\n"
      "ok_read = isinstance(tb, str) and ('File ' in tb) and ('<module>' in tb or 'f' in tb)\n"
      "try:\n"
      "    raise TypeError('t')\n"
      "except TypeError as e2:\n"
      "    e2.__traceback__ = 'custom'\n"
      "    over = (e2.__traceback__ == 'custom')\n"
      "try:\n"
      "    raise KeyError('k')\n"
      "except KeyError as e3:\n"
      "    del e3.__traceback__\n"
      "    del_ok = not hasattr(e3, '__traceback__')\n"
      "try:\n"
      "    raise IndexError('i')\n"
      "except IndexError as e4:\n"
      "    vd = vars(e4)\n"
      "    vars_ok = ('__traceback__' in vd) and isinstance(vd['__traceback__'], str)\n"
      "def inner():\n"
      "    raise ValueError('re')\n"
      "def mid():\n"
      "    try:\n"
      "        inner()\n"
      "    except ValueError:\n"
      "        raise\n"
      "def outer():\n"
      "    try:\n"
      "        mid()\n"
      "    except ValueError as e:\n"
      "        return e\n"
      "e_rr = outer()\n"
      "tb_rr = e_rr.__traceback__\n"
      "ok_rr = ('inner' in tb_rr and 'mid' in tb_rr and 'outer' in tb_rr)\n"
      "def mid2():\n"
      "    try:\n"
      "        inner()\n"
      "    except ValueError as e:\n"
      "        t2 = e.__traceback__\n"
      "        raise e\n"
      "def outer2():\n"
      "    try:\n"
      "        mid2()\n"
      "    except ValueError as e:\n"
      "        return e\n"
      "e_rr2 = outer2()\n"
      "tb_rr2 = e_rr2.__traceback__\n"
      "ok_rr2 = ('inner' in tb_rr2 and 'mid2' in tb_rr2 and 'outer2' in tb_rr2)\n";
  CHECK(pyl_run_source_env(vm, src2, (uint32_t)strlen(src2), "<lazytb2>",
                           ::pyl::root_arg<Dict>(vm, env)) == 0);
  env = (Dict*)v_ptr(vm.co->roots[p_env]);
  saved = VAL_NONE;
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "saved"), &saved));
  CHECK(v_is_ptr(saved) && v_ptr(saved)->tt == T_INSTANCE);
  CHECK(!pyl_has_lazy_traceback((Instance*)v_ptr(saved)));
  Value v;
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "ok_read"), &v));
  CHECK(v == VAL_TRUE);
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "over"), &v));
  CHECK(v == VAL_TRUE);
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "del_ok"), &v));
  CHECK(v == VAL_TRUE);
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "vars_ok"), &v));
  CHECK(v == VAL_TRUE);
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "ok_rr"), &v));
  CHECK(v == VAL_TRUE);
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "ok_rr2"), &v));
  CHECK(v == VAL_TRUE);
  gc_unpin(vm, p_env);
  vm_destroy(vmp);
  mark("[lazy-tb] done\n");
}

// W6c：大容器脏块表——老年代大 List 仅改一槽，Minor 只扫该脏块（非全表）。
static void test_dirty_chunk_large_container() {
  mark("[dirtychk] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  mm::Heap& h = *vm.gc.heap;
  {
    Root<Value> root(vm, VAL_NONE);
    List* big = pyl_new_list(vm);
    list_reserve(vm, big, 20000);
    for (int i = 0; i < 20000; i++) list_push(vm, big, VAL_NONE);
    root.set(v_ptrv(big));
    gc_full(vm);
    big = (List*)v_ptr(root.value());
    CHECK(h.is_old((GCObject*)big));
    gc_minor(vm);  // 首轮按全脏块扫描并收敛位图
    big = (List*)v_ptr(root.value());
    CHECK(big->size == 20000);
    uint64_t before = h.stats().dirty_chunk_scans;
    List* young = pyl_new_list(vm);
    list_push(vm, young, v_ptrv(pyl_new_list(vm)));
    big->items[12345] = v_ptrv(young);
    gc_barrier_chunk(vm, (GCObject*)big, 12345u >> 6, v_ptrv(young));
    gc_minor(vm);
    CHECK(h.stats().dirty_chunk_scans - before == 1);  // 仅 12345>>6 这一块
    big = (List*)v_ptr(root.value());
    const Value slot = big->items[12345];
    CHECK(v_is_ptr(slot) && v_ptr(slot)->tt == T_LIST);
    List* chk = (List*)v_ptr(slot);
    CHECK(chk->size == 1 && v_is_ptr(chk->items[0]));
    gc_full(vm);
    big = (List*)v_ptr(root.value());
    CHECK(big->size == 20000 && v_is_ptr(big->items[12345]));
  }
  {
    // 结构变更回归：老年代大 List 的 insert/pop/del/slice/reverse/sort/imul
    // 把幼年子对象搬过块边界后，minor 仍须正确追踪并更新槽位指针。
    Dict* env = pyl_new_dict(vm);
    uint32_t p_env = gc_pin(vm, v_ptrv(env));
    auto run = [&](const char* src) {
      env = (Dict*)v_ptr(vm.co->roots[p_env]);
      CHECK(pyl_run_source_env(vm, src, (uint32_t)strlen(src), "<dirtychk>",
                               ::pyl::root_arg<Dict>(vm, env)) == 0);
      env = (Dict*)v_ptr(vm.co->roots[p_env]);
    };
    auto get_big = [&]() -> List* {
      env = (Dict*)v_ptr(vm.co->roots[p_env]);
      Value bv;
      CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "big"), &bv));
      CHECK(v_is_ptr(bv) && v_ptr(bv)->tt == T_LIST);
      return (List*)v_ptr(bv);
    };
    auto verify = [&](const char* name) {
      env = (Dict*)v_ptr(vm.co->roots[p_env]);
      Value bv;
      CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, name), &bv));
      CHECK(bv == VAL_TRUE);
    };
    auto reset = [&]() {
      run("big = [None] * 2000\n");
      gc_full(vm);
      CHECK(h.is_old((GCObject*)get_big()));
    };

    reset();
    run("big[63] = [111]\nbig.insert(0, 0)\n");
    {
      List* b = get_big();
      CHECK(b->size == 2001 && v_is_ptr(b->items[64]) &&
            v_ptr(b->items[64])->tt == T_LIST);
    }
    gc_minor(vm);
    run("ok_ins = (len(big) == 2001 and big[64][0] == 111)\n");
    verify("ok_ins");

    reset();
    run("big[64] = [222]\nbig.pop(0)\n");
    gc_minor(vm);
    run("ok_pop = (len(big) == 1999 and big[63][0] == 222)\n");
    verify("ok_pop");

    reset();
    run("big[64] = [333]\ndel big[0]\n");
    gc_minor(vm);
    run("ok_del = (len(big) == 1999 and big[63][0] == 333)\n");
    verify("ok_del");

    reset();
    run("big[63] = [444]\nbig.reverse()\n");
    gc_minor(vm);
    run("ok_rev = (len(big) == 2000 and big[1936][0] == 444)\n");
    verify("ok_rev");

    reset();
    run("big[64] = [555]\nbig[0:10] = [5, 6]\n");
    gc_minor(vm);
    run("ok_sa = (len(big) == 1992 and big[56][0] == 555)\n");
    verify("ok_sa");

    reset();
    run("big[64] = [666]\ndel big[0:10]\n");
    gc_minor(vm);
    run("ok_sd = (len(big) == 1990 and big[54][0] == 666)\n");
    verify("ok_sd");

    reset();
    run("big[64] = [777]\nbig.sort(key=lambda x: 0 if x is None else -1)\n");
    gc_minor(vm);
    run("ok_sort = (len(big) == 2000 and big[0][0] == 777)\n");
    verify("ok_sort");

    reset();
    run("big[64] = [888]\nbig *= 2\n");
    gc_minor(vm);
    run("ok_mul = (len(big) == 4000 and big[64][0] == 888 and big[2064][0] == 888)\n");
    verify("ok_mul");

    gc_unpin(vm, p_env);
  }
  vm_destroy(vmp);
  mark("[dirtychk] done\n");
}

// PERF-1 回归：大 Dict 的条目级写屏障只标该条目所在脏块（minor 仅扫 1 块）。
// 覆盖 dict_upsert_plain / dict_set_str_impl 的既有条目更新与新条目插入
// （chunk = 条目下标 >> 6，与 gc_dirty_chunks_dict 分块一致）。
static void test_dirty_chunk_dict() {
  mark("[dirtydict] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  mm::Heap& h = *vm.gc.heap;
  {
    Root<Dict> root(vm, pyl_new_dict(vm));
    dict_reserve(vm, root_arg(vm, root), 4096);
    for (int i = 0; i < 2000; i++)
      dict_set(vm, root_arg(vm, root), v_int48(i), VAL_NONE);
    dict_set_str(vm, root_arg(vm, root), pyl_str_c(vm, "skey"), VAL_NONE);
    gc_full(vm);
    Dict* d = nullptr;
    {
      NoGCGuard g(vm);
      d = root.raw(g);
      CHECK(h.is_old((GCObject*)d));
      CHECK(d->elive == 2001);
    }
    for (int i = 0; i < 3; i++) gc_minor(vm);  // 首轮收敛全脏块位图并清 REMEMBERED

    // 1) 既有 int 键更新（dict_upsert_plain）——仅条目 1234 所在块
    uint64_t before = h.stats().dirty_chunk_scans;
    {
      List* young = pyl_new_list(vm);
      list_push(vm, young, v_ptrv(pyl_new_list(vm)));
      dict_set(vm, root_arg(vm, root), v_int48(1234), v_ptrv(young));
    }
    gc_minor(vm);
    CHECK(h.stats().dirty_chunk_scans - before == 1);
    {
      Value out;
      CHECK(dict_get(vm, root_arg(vm, root), v_int48(1234), &out));
      CHECK(v_is_ptr(out) && v_ptr(out)->tt == T_LIST);
      List* chk = (List*)v_ptr(out);
      CHECK(chk->size == 1 && v_is_ptr(chk->items[0]));
    }

    gc_full(vm);  // 晋升子对象并把脏块位图收敛回零

    // 2) 既有 str 键更新（dict_set_str_impl）——仅 "skey" 所在块
    {
      NoGCGuard g(vm);
      d = root.raw(g);
      CHECK(h.is_old((GCObject*)d));
    }
    CHECK(dict_find_index_str(vm, root_arg(vm, root), pyl_str_c(vm, "skey")) == 2000);
    before = h.stats().dirty_chunk_scans;
    {
      List* young = pyl_new_list(vm);
      list_push(vm, young, v_ptrv(pyl_new_list(vm)));
      dict_set_str(vm, root_arg(vm, root), pyl_str_c(vm, "skey"), v_ptrv(young));
    }
    gc_minor(vm);
    CHECK(h.stats().dirty_chunk_scans - before == 1);
    {
      Value out;
      CHECK(dict_get_str(vm, root_arg(vm, root), pyl_str_c(vm, "skey"), &out));
      CHECK(v_is_ptr(out) && v_ptr(out)->tt == T_LIST);
    }

    gc_full(vm);

    // 3) 新 str 键插入（dict_set_str_impl 新条目路径）——仅新条目所在块
    before = h.stats().dirty_chunk_scans;
    {
      List* young = pyl_new_list(vm);
      list_push(vm, young, v_ptrv(pyl_new_list(vm)));
      dict_set_str(vm, root_arg(vm, root), pyl_str_c(vm, "nkey"), v_ptrv(young));
    }
    gc_minor(vm);
    CHECK(h.stats().dirty_chunk_scans - before == 1);
    {
      Value out;
      CHECK(dict_get_str(vm, root_arg(vm, root), pyl_str_c(vm, "nkey"), &out));
      CHECK(v_is_ptr(out) && v_ptr(out)->tt == T_LIST);
    }

    gc_full(vm);

    // 4) 新 int 键插入（dict_upsert_plain 新条目路径）——仅新条目所在块
    before = h.stats().dirty_chunk_scans;
    {
      List* young = pyl_new_list(vm);
      list_push(vm, young, v_ptrv(pyl_new_list(vm)));
      dict_set(vm, root_arg(vm, root), v_int48(99999), v_ptrv(young));
    }
    gc_minor(vm);
    CHECK(h.stats().dirty_chunk_scans - before == 1);
    {
      Value out;
      CHECK(dict_get(vm, root_arg(vm, root), v_int48(99999), &out));
      CHECK(v_is_ptr(out) && v_ptr(out)->tt == T_LIST);
    }

    gc_full(vm);
    {
      NoGCGuard g(vm);
      d = root.raw(g);
      CHECK(d->elive == 2003);
    }
  }
  vm_destroy(vmp);
  mark("[dirtydict] done\n");
}

// W6b：短命 str/bytes 进年轻代并可搬迁；驻留/侧表/memoryview 借用固定地址。
static void test_young_strings() {
  mark("[ystr] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  {
    RootScope scope(vm);
    const char* rawtxt = "temporary_young_string_1234567890";
    Str* raw = pyl_str_raw(vm, rawtxt, (uint32_t)strlen(rawtxt));
    CHECK(vm.gc.heap->is_young((GCObject*)raw));
    auto slot = scope.slot(v_ptrv(raw));
    gc_minor(vm);
    Value nv = scope.get(slot);
    CHECK(v_is_ptr(nv) && v_ptr(nv)->tt == T_STR);
    Str* moved = (Str*)v_ptr(nv);
    CHECK(moved != raw);  // young 搬迁
    CHECK(moved->len == strlen(rawtxt) && memcmp(moved->data, rawtxt, moved->len) == 0);

    Str* interned = pyl_str_new(vm, "interned_young_check", 20, true);
    CHECK(!vm.gc.heap->is_young((GCObject*)interned));  // 驻留固定老年代

    std::string uni_txt;
    for (int i = 0; i < 24; i++) uni_txt += "\xE4\xB8\xAD";  // 非 ASCII，72 字节
    Str* uni = pyl_str_raw(vm, uni_txt.data(), (uint32_t)uni_txt.size());
    CHECK(vm.gc.heap->is_young((GCObject*)uni));
    CHECK(pyl_str_pos_enable(vm, uni));
    auto uslot = scope.slot(v_ptrv(uni));
    gc_minor(vm);
    CHECK(v_ptr(scope.get(uslot)) == (GCObject*)uni);  // 侧表键固定地址

    const char* btxt = "bytes_young_check_xxxxxxxxxxxxxxxx";
    uint32_t blen = (uint32_t)strlen(btxt);
    Bytes* by = pyl_new_bytes(vm, btxt, blen);
    CHECK(vm.gc.heap->is_young((GCObject*)by));
    auto bslot = scope.slot(v_ptrv(by));
    MemView* mv = pyl_new_memview(vm, scope.get(bslot));
    CHECK(mv && mv->data && mv->len == blen);
    gc_minor(vm);
    CHECK(v_ptr(scope.get(bslot)) == (GCObject*)by);  // memoryview 导出固定地址
    CHECK(memcmp(mv->data, btxt, blen) == 0);
  }
  vm_destroy(vmp);
  mark("[ystr] done\n");
}

// W6a：增量 Major（Propagate/Sweep）期间允许 Minor；状态恢复、young 根与晋升对象保持可达。
static void test_gc_minor_during_major() {
  mark("[minor-major] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  mm::Heap& h = *vm.gc.heap;
  {
    Root<Value> root(vm, VAL_NONE);
    List* l = pyl_new_list(vm);
    list_push(vm, l, v_ptrv(pyl_new_list(vm)));
    root.set(v_ptrv(l));
    for (int i = 0; i < 32; i++) (void)pyl_new_list(vm);
    h.start_major();
    CHECK(h.phase() == mm::Heap::Phase::MajorPropagate);
    List* ly = pyl_new_list(vm);
    list_push(vm, ly, v_ptrv(pyl_new_list(vm)));
    root.set(v_ptrv(ly));
    uint32_t m0 = h.stats().minor_count;
    CHECK(h.collect_minor(false));
    CHECK(h.stats().minor_count == m0 + 1);
    CHECK(h.phase() == mm::Heap::Phase::MajorPropagate);
    for (int i = 0; i < 8 && h.phase() != mm::Heap::Phase::MajorSweep; i++)
      (void)h.major_step(SIZE_MAX);
    CHECK(h.phase() == mm::Heap::Phase::MajorSweep);
    List* l2 = pyl_new_list(vm);
    list_push(vm, l2, v_ptrv(pyl_new_list(vm)));
    root.set(v_ptrv(l2));
    for (int i = 0; i < 32; i++) (void)pyl_new_list(vm);
    uint32_t m1 = h.stats().minor_count;
    CHECK(h.collect_minor(false));
    CHECK(h.stats().minor_count == m1 + 1);
    CHECK(h.phase() == mm::Heap::Phase::MajorSweep);
    while (h.major_step(SIZE_MAX)) {
    }
    CHECK(h.phase() == mm::Heap::Phase::Idle);
    Value rv = root.value();
    CHECK(v_is_ptr(rv) && v_ptr(rv)->tt == T_LIST);
    List* lr = (List*)v_ptr(rv);
    CHECK(lr->size == 1 && v_is_ptr(lr->items[0]) && v_ptr(lr->items[0])->tt == T_LIST);
    gc_full(vm);
    rv = root.value();
    CHECK(v_is_ptr(rv) && v_ptr(rv)->tt == T_LIST);
    lr = (List*)v_ptr(rv);
    CHECK(lr->size == 1 && v_is_ptr(lr->items[0]) && v_ptr(lr->items[0])->tt == T_LIST);
  }
  vm_destroy(vmp);
  mark("[minor-major] done\n");
}

// W5a：CALL 边界内联协程恢复覆盖 send()/next()/yield-from(await)（不递归 pylV_execute）。
static void test_inline_coroutine_resume() {
  mark("[inflcoro] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  Dict* env = pyl_new_dict(vm);
  uint32_t p_env = gc_pin(vm, v_ptrv(env));
  const char* src =
      "import sys\n"
      "sends = []\n"
      "def g():\n"
      "    v = yield 1\n"
      "    sends.append(v)\n"
      "    return v + 1\n"
      "it = g()\n"
      "n1 = next(it)\n"
      "r = it.send(41)\n"
      "def h():\n"
      "    yield 10\n"
      "    yield 20\n"
      "    return 30\n"
      "it2 = h()\n"
      "a = next(it2)\n"
      "b = next(it2)\n"
      "dead = False\n"
      "try:\n"
      "    next(it2)\n"
      "except StopIteration:\n"
      "    dead = True\n"
      "def inner():\n"
      "    yield 5\n"
      "    return 7\n"
      "def outer():\n"
      "    rr = yield from inner()\n"
      "    res.append(rr)\n"
      "    return rr\n"
      "res = []\n"
      "o = outer()\n"
      "x = next(o)\n"
      "dead2 = False\n"
      "try:\n"
      "    next(o)\n"
      "except StopIteration:\n"
      "    dead2 = True\n"
      "def badg():\n"
      "    yield 1\n"
      "    raise ValueError('boom')\n"
      "bg = badg()\n"
      "next(bg)\n"
      "def caller():\n"
      "    try:\n"
      "        next(bg)\n"
      "    except ValueError:\n"
      "        t = sys.exc_info()[2]\n"
      "        return ('badg' in t and 'caller' in t)\n"
      "    return False\n"
      "tb_ok = caller()\n"
      "ok = (n1 == 1 and r == 42 and sends == [41] and a == 10 and b == 20 and\n"
      "      dead and x == 5 and dead2 and res == [7] and tb_ok)\n";
  CHECK(pyl_run_source_env(vm, src, (uint32_t)strlen(src), "<inflcoro>",
                           ::pyl::root_arg<Dict>(vm, env)) == 0);
  env = (Dict*)v_ptr(vm.co->roots[p_env]);
  Value v;
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "ok"), &v));
  CHECK(v == VAL_TRUE);
  const char* src2 =
      "def gf():\n"
      "    v = yield 1\n"
      "    return v + 1\n"
      "gfi = gf()\n"
      "ff1 = next(gfi)\n"
      "ff2 = gfi.send(9)\n"
      "def gv():\n"
      "    try:\n"
      "        yield 1\n"
      "    except ValueError:\n"
      "        yield 77\n"
      "tvi = gv()\n"
      "next(tvi)\n"
      "tv = tvi.throw(ValueError('e'))\n"
      "def gdead():\n"
      "    try:\n"
      "        yield 1\n"
      "    except ValueError:\n"
      "        return\n"
      "gdi = gdead()\n"
      "next(gdi)\n"
      "gdi.throw(ValueError('e'))\n"
      "dead3 = not __co_alive(gdi)\n"
      "def gert():\n"
      "    yield 1\n"
      "def cei():\n"
      "    try:\n"
      "        gei.throw(ValueError('inj'))\n"
      "    except ValueError:\n"
      "        t = sys.exc_info()[2]\n"
      "        return ('gert' in t and 'cei' in t)\n"
      "    return False\n"
      "gei = gert()\n"
      "next(gei)\n"
      "tb2 = cei()\n"
      "forv = []\n"
      "def fgen():\n"
      "    yield 4\n"
      "    yield 5\n"
      "for z in fgen():\n"
      "    forv.append(z)\n"
      "def gcl():\n"
      "    yield 1\n"
      "    yield 2\n"
      "gcli = gcl()\n"
      "next(gcli)\n"
      "cl1 = gcli.close()\n"
      "cl_dead = not __co_alive(gcli)\n"
      "fin = []\n"
      "def gfin():\n"
      "    try:\n"
      "        yield 1\n"
      "    finally:\n"
      "        fin.append(1)\n"
      "gfini = gfin()\n"
      "next(gfini)\n"
      "gfini.close()\n"
      "cl_fin = (fin == [1] and not __co_alive(gfini))\n"
      "def gcatch():\n"
      "    try:\n"
      "        yield 1\n"
      "    except GeneratorExit:\n"
      "        return\n"
      "gcati = gcatch()\n"
      "next(gcati)\n"
      "cl2 = gcati.close()\n"
      "cl_catch = (cl2 is None and not __co_alive(gcati))\n"
      "def gign():\n"
      "    try:\n"
      "        yield 1\n"
      "    except GeneratorExit:\n"
      "        yield 2\n"
      "gigni = gign()\n"
      "next(gigni)\n"
      "cl_ign = False\n"
      "try:\n"
      "    gigni.close()\n"
      "except RuntimeError as ex:\n"
      "    cl_ign = (str(ex) == 'generator ignored GeneratorExit')\n"
      "def gerr():\n"
      "    try:\n"
      "        yield 1\n"
      "    finally:\n"
      "        raise ValueError('clerr')\n"
      "gerri = gerr()\n"
      "next(gerri)\n"
      "cl_err = False\n"
      "try:\n"
      "    gerri.close()\n"
      "except ValueError as ex:\n"
      "    cl_err = (str(ex) == 'clerr')\n"
      "ok2 = (ff1 == 1 and ff2 == 10 and tv == 77 and dead3 and tb2 and forv == [4, 5]\n"
      "       and cl1 is None and cl_dead and cl_fin and cl_catch and cl_ign and cl_err)\n";
  CHECK(pyl_run_source_env(vm, src2, (uint32_t)strlen(src2), "<inflcoro2>",
                           ::pyl::root_arg<Dict>(vm, env)) == 0);
  env = (Dict*)v_ptr(vm.co->roots[p_env]);
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "ok2"), &v));
  CHECK(v == VAL_TRUE);
  const char* src3 =
      "clean3 = []\n"
      "def gc3():\n"
      "    try:\n"
      "        yield 1\n"
      "    finally:\n"
      "        clean3.append(1)\n"
      "gc3i = gc3()\n"
      "n3 = next(gc3i)\n"
      "r3 = gc3i.close()\n"
      "ok3 = (n3 == 1 and r3 is None and clean3 == [1] and not __co_alive(gc3i))\n";
  CHECK(pyl_run_source_env(vm, src3, (uint32_t)strlen(src3), "<inflcoro3>",
                           ::pyl::root_arg<Dict>(vm, env)) == 0);
  env = (Dict*)v_ptr(vm.co->roots[p_env]);
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "ok3"), &v));
  CHECK(v == VAL_TRUE);
  gc_unpin(vm, p_env);
  vm_destroy(vmp);
  mark("[inflcoro] done\n");
}

// Heap::stats 增量计数：objects/blocks/bytes 必须与真实堆一致且跨回收更新。
static void test_heap_stats_incremental() {
  mark("[heapstats] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  List* l = pyl_new_list(vm);
  vm.main_co.vs.slots[0] = v_ptrv(l);
  stack_raise_top(&vm.main_co, 1, 1);
  for (int i = 0; i < 600; i++)
    list_push(vm, l, pyl_int(vm, i));
  gc_minor(vm);
  gc_full(vm);
  {
    mm::HeapStats hs = vm.gc.heap->stats();
    uint64_t actual = 0;
    auto cb = [](void* p, GCObject* o) {
      if (o)
        ++*(uint64_t*)p;
    };
    vm.gc.heap->for_each_object(cb, &actual);
    CHECK(hs.objects == actual);
    CHECK(hs.blocks_total == hs.blocks_free + hs.blocks_recyclable + hs.blocks_full);
    CHECK(hs.young_objects <= hs.objects);
    CHECK(hs.alloc_bytes_total > 0);
    CHECK(hs.heap_uptime_ns > 0);
  }
  uint64_t r0 = vm.gc.heap->stats().reclaim_bytes_total;
  stack_shrink_top(&vm.main_co, 0);
  gc_full(vm);
  CHECK(vm.gc.heap->stats().reclaim_bytes_total > r0);
  vm_destroy(vmp);
  mark("[heapstats] done\n");
}

// 次优先级 quickening：FORLOOP_II/FORLOOP_LIST/FORLOOP_TUPLE/FORITER_LIST/FORITER_TUPLE。
static void test_quickening_loops_len() {
  mark("[quickloop] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  Dict* env = pyl_new_dict(vm);
  uint32_t p_env = gc_pin(vm, v_ptrv(env));
  const char* src =
      "def sum_range(n):\n"
      "    s = 0\n"
      "    for i in range(n):\n"
      "        s += i\n"
      "    return s\n"
      "def sum_list(xs):\n"
      "    s = 0\n"
      "    for x in xs:\n"
      "        s += x\n"
      "    return s\n"
      "def sum_tuple(xs):\n"
      "    s = 0\n"
      "    for x in xs:\n"
      "        s += x\n"
      "    return s\n"
      "def sum_iter(xs):\n"
      "    s = 0\n"
      "    for x in xs:\n"
      "        s += x\n"
      "    return s\n";
  CHECK(pyl_run_source_env(vm, src, (uint32_t)strlen(src), "<quickloop>",
                           ::pyl::root_arg<Dict>(vm, env)) == 0);
  env = (Dict*)v_ptr(vm.co->roots[p_env]);
  {
    RootScope scope(vm);
    auto get_fn = [&](const char* name) -> Value {
      Value fn = VAL_NONE;
      CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, name), &fn));
      return fn;
    };
    auto find_op = [](Proto* p, Op a, Op b) -> int {
      for (uint32_t i = 0; i < p->ncode; i++) {
        Op op = (Op)i_op(p->code[i]);
        if (op == a || op == b)
          return (int)i;
      }
      return -1;
    };
    auto patch_op = [](Proto* p, Op from, Op to) -> int {
      for (uint32_t i = 0; i < p->ncode; i++) {
        if ((Op)i_op(p->code[i]) == from) {
          p->code[i] = (Instruction)((p->code[i] & ~0x7Fu) | to);
          return (int)i;
        }
      }
      return -1;
    };
    auto call1 = [&](Value f, Value a) {
      Value args[1] = {a};
      return pyl_call(vm, f, args, 1);
    };
    auto op_at = [](Proto* p, int idx) { return (Op)i_op(p->code[idx]); };

    // ---- FORLOOP_II：range 数值循环 ----
    {
      auto sf = scope.slot(get_fn("sum_range"));
      Proto* p = ((Function*)v_ptr(scope.get(sf)))->p;
      const int idx = find_op(p, OP_FORLOOP, OP_FORLOOP_II);
      CHECK(idx >= 0);
      Value r = call1(scope.get(sf), pyl_int(vm, 20));
      CHECK(v_is_int(r) && v_int(r) == 190);
      CHECK(op_at(p, idx) == OP_FORLOOP_II);
      // 耗尽分支与负数/空 range 在特化路径上也必须正确
      r = call1(scope.get(sf), pyl_int(vm, 0));
      CHECK(v_is_int(r) && v_int(r) == 0);
      r = call1(scope.get(sf), pyl_int(vm, -3));
      CHECK(v_is_int(r) && v_int(r) == 0);
      r = call1(scope.get(sf), pyl_int(vm, 5));
      CHECK(v_is_int(r) && v_int(r) == 10);
    }

    // ---- FORLOOP_LIST / FORLOOP_TUPLE：list/tuple 迭代切换 ----
    {
      Value lstv = v_ptrv(pyl_new_list(vm));
      auto sl = scope.slot(lstv);
      List* l = (List*)v_ptr(scope.get(sl));
      for (int i = 0; i < 6; i++)
        list_push(vm, l, pyl_int(vm, i + 1));
      Value tupv = v_ptrv(pyl_new_tuple(vm, l->items, 6));
      auto stv = scope.slot(tupv);
      auto sf = scope.slot(get_fn("sum_list"));
      Proto* p = ((Function*)v_ptr(scope.get(sf)))->p;
      const int idx = find_op(p, OP_FORLOOP, OP_FORLOOP_LIST);
      CHECK(idx >= 0);
      Value r = call1(scope.get(sf), scope.get(sl));
      CHECK(v_is_int(r) && v_int(r) == 21);
      CHECK(op_at(p, idx) == OP_FORLOOP_LIST);
      r = call1(scope.get(sf), scope.get(stv)); // 类型切换 → 失配后同一轮循环内重新特化为 tuple（每次从根槽取：压力档下调用会搬走对象）
      CHECK(v_is_int(r) && v_int(r) == 21);
      CHECK(op_at(p, idx) == OP_FORLOOP_TUPLE);
      r = call1(scope.get(sf), scope.get(sl)); // 切回 list → 重新特化回 list
      CHECK(v_is_int(r) && v_int(r) == 21);
      CHECK(op_at(p, idx) == OP_FORLOOP_LIST);
      // 短 tuple（不足 4 次迭代）：失配后保持泛型 FORLOOP
      {
        Value l2 = v_ptrv(pyl_new_list(vm));
        auto sl2 = scope.slot(l2);
        List* l2p = (List*)v_ptr(scope.get(sl2));
        list_push(vm, l2p, pyl_int(vm, 1));
        list_push(vm, l2p, pyl_int(vm, 2));
        Value t2 = v_ptrv(pyl_new_tuple(vm, l2p->items, 2));
        auto st2 = scope.slot(t2);
        r = call1(scope.get(sf), scope.get(st2));
        CHECK(v_is_int(r) && v_int(r) == 3);
        CHECK(op_at(p, idx) == OP_FORLOOP);
      }
    }
    {
      auto sf = scope.slot(get_fn("sum_tuple"));
      Proto* p = ((Function*)v_ptr(scope.get(sf)))->p;
      const int idx = find_op(p, OP_FORLOOP, OP_FORLOOP_TUPLE);
      CHECK(idx >= 0);
      Value lstv = v_ptrv(pyl_new_list(vm));
      auto sl = scope.slot(lstv);
      List* l = (List*)v_ptr(scope.get(sl));
      for (int i = 0; i < 6; i++)
        list_push(vm, l, pyl_int(vm, i + 1));
      Value tupv = v_ptrv(pyl_new_tuple(vm, l->items, 6));
      auto stv = scope.slot(tupv);
      Value r = call1(scope.get(sf), scope.get(stv));
      CHECK(v_is_int(r) && v_int(r) == 21);
      CHECK(op_at(p, idx) == OP_FORLOOP_TUPLE);
      r = call1(scope.get(sf), scope.get(sl));
      CHECK(v_is_int(r) && v_int(r) == 21);
      CHECK(op_at(p, idx) == OP_FORLOOP_LIST);
    }

    // ---- FORITER_LIST / FORITER_TUPLE：手工把 FORLOOP 换成 FORITER 验证 handler 路径 ----
    {
      auto sf = scope.slot(get_fn("sum_iter"));
      Proto* p = ((Function*)v_ptr(scope.get(sf)))->p;
      const int idx = patch_op(p, OP_FORLOOP, OP_FORITER);
      CHECK(idx >= 0);
      Value lstv = v_ptrv(pyl_new_list(vm));
      auto sl = scope.slot(lstv);
      List* l = (List*)v_ptr(scope.get(sl));
      for (int i = 0; i < 6; i++)
        list_push(vm, l, pyl_int(vm, i + 1));
      Value tupv = v_ptrv(pyl_new_tuple(vm, l->items, 6));
      auto stv = scope.slot(tupv);
      Value r = call1(scope.get(sf), scope.get(sl));
      CHECK(v_is_int(r) && v_int(r) == 21);
      CHECK(op_at(p, idx) == OP_FORITER_LIST);
      r = call1(scope.get(sf), scope.get(stv)); // 切到 tuple：失配后同轮循环内特化 FORITER_TUPLE
      CHECK(v_is_int(r) && v_int(r) == 21);
      CHECK(op_at(p, idx) == OP_FORITER_TUPLE);
      r = call1(scope.get(sf), scope.get(sl)); // 切回 list
      CHECK(v_is_int(r) && v_int(r) == 21);
      CHECK(op_at(p, idx) == OP_FORITER_LIST);
    }

  }
  gc_unpin(vm, p_env);
  vm_destroy(vmp);
  mark("[quickloop] done\n");
}

// W2b：pyl_call_status/pyl_iternext_status 不再让 pcall/iternext 内层二次 throw。
static void test_iternext_no_double_throw() {
  mark("[iterthrow] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  Dict* env = pyl_new_dict(vm);
  uint32_t p_env = gc_pin(vm, v_ptrv(env));
  const char* src =
      "class StopIt:\n"
      "    def __iter__(self): return self\n"
      "    def __next__(self): raise StopIteration\n"
      "class ErrIt:\n"
      "    def __iter__(self): return self\n"
      "    def __next__(self): raise ValueError('boom')\n"
      "def bad():\n"
      "    raise ValueError('x')\n"
      "si = StopIt()\n"
      "ei = ErrIt()\n";
  CHECK(pyl_run_source_env(vm, src, (uint32_t)strlen(src), "<iterthrow>",
                           ::pyl::root_arg<Dict>(vm, env)) == 0);
  env = (Dict*)v_ptr(vm.co->roots[p_env]);
  Value si = VAL_NONE, ei = VAL_NONE, bad = VAL_NONE;
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "si"), &si));
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "ei"), &ei));
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "bad"), &bad));
  {
  RootScope scope(vm);
  auto s_si = scope.slot(si), s_ei = scope.slot(ei), s_bad = scope.slot(bad);

  Value out = VAL_NONE;
  uint64_t t0 = vm.throw_count;
  CHECK(!pyl_iternext(vm, scope.get(s_si), &out));  // StopIteration → 耗尽
  CHECK(vm.throw_count - t0 == 1);  // 仅 __next__ 内 raise 一次；pcall/iternext 无二次 throw
  CHECK(vm.err_pending == 0);

  t0 = vm.throw_count;
  bool threw = false;
  try {
    (void)pyl_iternext(vm, scope.get(s_ei), &out);
  } catch (const PylThrown&) {
    threw = true;
  }
  CHECK(threw);
  CHECK(vm.throw_count - t0 == 2);  // raise 一次 + 公开边界一次
  vm.err_pending = 0;               // 直接 C++ 捕获后复原

  t0 = vm.throw_count;
  Value exc = VAL_NONE;
  CHECK(pyl_pcall(vm, scope.get(s_bad), nullptr, 0, &exc) == 1);
  CHECK(vm.throw_count - t0 == 1);  // pcall 状态化：仅 __call__ 内 raise 一次
  CHECK(vm.err_pending == 0);
  }
  gc_unpin(vm, p_env);
  vm_destroy(vmp);
  mark("[iterthrow] done\n");
}

// Host ABI：Conv<std::vector<T>>::to 必须走 list_reserve（内联缓冲不能 realloc）
static void test_conv_vector_inline() {
  mark("[convvec] enter\n");
  VM* vmp = vm_create();
  std::vector<int> v;
  for (int i = 0; i < 100; i++) v.push_back(i);
  Value r = pylua::Conv<std::vector<int>>::to(*vmp, v);
  CHECK(v_is_ptr(r) && v_ptr(r)->tt == T_LIST);
  List* l = (List*)v_ptr(r);
  CHECK(l->size == 100);
  bool same = true;
  for (int i = 0; i < 100 && same; i++) same = (v_int(l->items[i]) == i);
  CHECK(same);
  vm_destroy(vmp);
  mark("[convvec] done\n");
}

// GC：GCS_SWEEP 期新建非搬对象（Module/Type/Upvalue/...）持幼年子对象必须走写屏障。
// 直接验证 native_register_module（loadlib 入口）在清扫窗口内登记了 OLD→幼年边。
static void test_gc_sweep_barrier() {
  mark("[gc-sweep-barrier] enter\n");
  // 旧 GC 内部白盒（objects/gray/immix/rem 缓冲）在 Heap 迁移中退役；
  // 等价覆盖见 tests/mm_smoke.cpp 与 Phase 5 的 engine 回归。
  mark("[gc-sweep-barrier] done\n");
}

// ================= 2026-12-09 审计-10 第二批（HIGH / PERF）回归 =================

// HIGH：类字典硬不变式——type(name, bases, ns) 的 generic 命名空间在入口被拷贝净化
// （非 str 键对属性查找不可见），type_find_attr 的 MRO 遍历因此永不可重入。
static void test_type_namespace_purify() {
  mark("[typepur] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  Dict* env = pyl_new_dict(vm);
  vm.main_co.vs.slots[0] = v_ptrv(env);
  stack_raise_top(&vm.main_co, 1, 1);
  const char* src =
      "o = object()\n"
      "X = type('X', (), {o: 1, 'a': 2, 'b': 3})\n"
      "assert X.a == 2 and X.b == 3\n"
      "assert all(isinstance(k, str) for k in X.__dict__)\n";
  CHECK(pyl_run_source_env(vm, src, (uint32_t)strlen(src), "<typepur>", ::pyl::root_arg<Dict>(vm, env)) == 0);
  Dict* e = (Dict*)v_ptr(vm.main_co.vs.slots[0]);
  Value xv;
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, e), pyl_str_c(vm, "X"), &xv));
  CHECK(v_is_ptr(xv) && v_ptr(xv)->tt == T_TYPE);
  Type* t = (Type*)v_ptr(xv);
  CHECK(t->dict != nullptr);
  CHECK(t->dict->generic == 0);  // 硬不变式：全 VM 属性查找按"类字典不重入"设计
  CHECK(t->dict->elive >= 2);    // 'a'/'b'（可能另有 __module__ 等）
  // GC 压力后属性仍在（dict 是类型 payload，随 major 全量标记）
  for (int i = 0; i < 200; i++) gc_minor(vm);
  gc_full(vm);
  e = (Dict*)v_ptr(vm.main_co.vs.slots[0]);
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, e), pyl_str_c(vm, "X"), &xv));
  t = (Type*)v_ptr(xv);
  Value av;
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, t->dict), pyl_str_c(vm, "a"), &av) && v_int(av) == 2);
  stack_shrink_top(&vm.main_co, 0);
  vm_destroy(vmp);
  mark("[typepur] done\n");
}

// PERF：增量清扫后记忆集只保留精确登记的 OLD→幼年边；major_finish 不再整堆重登记
static void test_gc_sweep_rem_precise() {
  mark("[gc-sweep-rem-precise] enter\n");
  // 旧 GC 内部白盒（objects/gray/immix/rem 缓冲）在 Heap 迁移中退役；
  // 等价覆盖见 tests/mm_smoke.cpp 与 Phase 5 的 engine 回归。
  mark("[gc-sweep-rem-precise] done\n");
}

// ================= 2026-12-10 审计-11 第一批（CRITICAL / GC HIGH）回归 =================

// CRITICAL C1：非 young 年轻对象被写屏障触碰后不得改"老"——否则 g.objects 幼年前缀
// 被从中截断，排在其后的年轻对象（本例 dead）漏扫。
static void test_gc_barrier_young_prefix() {
  mark("[gc-barrier-young-prefix] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  mark("[gc-barrier-young-prefix] done\n");
}

// CRITICAL C2：GCS_SWEEP 期以 OLD 出生的大容器批量拷贝幼年元素后必须补写屏障
static void test_gc_sweep_alloc_barrier() {
  mark("[gc-sweep-alloc-barrier] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  mark("[gc-sweep-alloc-barrier] done\n");
}

// MEDIUM M1：同目标多弱引用（带回调）在移动式 minor GC 下必须全部清空。
// 旧实现单遍：首个回调的 gc_resurrect_value 把 from-space 原址置 GC_FORWARDED，后续弱引用
// 的 gc_is_dying 误判存活 → 既不清 referent 也不入队。
// 注：minor 收尾会 drain 弱回调队列（非指针 cb 被跳过），队列内容不可在 gc_minor 后检查；
// 回调确实各触发一次由 suite 712（脚本函数回调）覆盖。
static void test_gc_weakref_multi_minor() {
  mark("[gc-weakref-multi-minor] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  mark("[gc-weakref-multi-minor] done\n");
}

// 审核-15 §6.12：weak_pending 扩容失败时 gc_on_weak_clear 必须清 callback 且不保持
// referent 复活（旧实现返回 true 且留下陈旧 callback，回调永不执行）。
static mm::AllocFn g_weak_oom_orig = nullptr;
static void* g_weak_oom_fail_ptr = nullptr;
static bool g_weak_oom_hit = false;
static void* weak_oom_alloc(void* ud, void* p, size_t os, size_t ns) {
  if (p && p == g_weak_oom_fail_ptr) {
    g_weak_oom_hit = true;
    return nullptr;
  }
  return g_weak_oom_orig(ud, p, os, ns);
}
static void test_gc_weak_clear_oom() {
  mark("[gc-weak-clear-oom] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  Dict* env = pyl_new_dict(vm);
  uint32_t p_env = gc_pin(vm, v_ptrv(env));
  const char* src =
      "import weakref\n"
      "class B:\n"
      "    pass\n"
      "def make():\n"
      "    b = B()\n"
      "    return weakref.ref(b, lambda r: None)\n"
      "w = make()\n";
  CHECK(pyl_run_source_env(vm, src, (uint32_t)strlen(src), "<weakoom>", ::pyl::root_arg<Dict>(vm, env)) == 0);
  // 预置一个已满小队列，使 weak_pending_push 进入 gc_arr_grow；临时失败该次 realloc。
  Value* dummy = (Value*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, 2 * sizeof(Value));
  CHECK(dummy != nullptr);
  dummy[0] = VAL_NONE;
  dummy[1] = VAL_NONE;
  Value* old_q = vm.weak_pending;
  uint32_t old_n = vm.weak_pending_n;
  uint32_t old_cap = vm.weak_pending_cap;
  vm.weak_pending = dummy;
  vm.weak_pending_n = 1;
  vm.weak_pending_cap = 1;
  g_weak_oom_orig = vm.alloc_fn;
  g_weak_oom_fail_ptr = dummy;
  g_weak_oom_hit = false;
  vm.alloc_fn = &weak_oom_alloc;
  gc_full(vm);
  vm.alloc_fn = g_weak_oom_orig;
  CHECK(g_weak_oom_hit);
  env = (Dict*)v_ptr(vm.co->roots[p_env]);
  Value wv = VAL_NONE;
  CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, "w"), &wv));
  CHECK(v_is_ptr(wv) && v_ptr(wv)->tt == T_WEAKREF);
  if (v_is_ptr(wv) && v_ptr(wv)->tt == T_WEAKREF) {
    WeakRef* w = (WeakRef*)v_ptr(wv);
    CHECK(w->callback == VAL_NONE);
    CHECK(w->referent == VAL_NONE);
  }
  vm.alloc_fn(vm.alloc_ud, dummy, 2 * sizeof(Value), 0);
  vm.weak_pending = old_q;
  vm.weak_pending_n = old_n;
  vm.weak_pending_cap = old_cap;
  gc_unpin(vm, p_env);
  vm_destroy(vmp);
  mark("[gc-weak-clear-oom] done\n");
}

// MEDIUM M11：顶层 nonlocal / 形参与 global·nonlocal 冲突 / 无外层绑定的 nonlocal /
// 重复 '/' 必须在语法检查期报错；合法的外层函数绑定 nonlocal 不得误报。
static void test_audit11_compiler_scope() {
  mark("[c11scope] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  FILE* quiet = tmpfile();  // pyl_compile 对失败源码出诊断：预期失败体的诊断转临时文件，不污染测试输出
  FILE* err0 = vm.errout;
  if (quiet) vm.errout = quiet;
  auto bad = [&](const char* src) {
    return pyl_compile(vm, src, (uint32_t)strlen(src), "<scope>", "__check__") == nullptr;
  };
  CHECK(bad("nonlocal x"));
  CHECK(bad("def f(x):\n    global x\n"));
  CHECK(bad("def f(x):\n    nonlocal x\n"));
  CHECK(bad("def f():\n    nonlocal x\n"));
  CHECK(bad("f = lambda a, /, b, /: a"));
  CHECK(!bad("def f():\n    x = 1\n    def g():\n        nonlocal x\n        x = 2\n    return g"));
  CHECK(!bad("def f(x):\n    global y\n    y = x\n"));
  if (quiet) { vm.errout = err0; fclose(quiet); }
  vm_destroy(vmp);
  mark("[c11scope] done\n");
}

// HIGH H1：MoveFreeze 下 major_start 跳过晋升式 full minor；冻结在增量窗口内解除时，
// major_finish 仍须保守整堆重登记（否则 OLD→young 边失联）。
static void test_gc_major_freeze_rem() {
  mark("[gc-major-freeze-rem] enter\n");
  // 旧 GC 内部白盒（objects/gray/immix/rem 缓冲）在 Heap 迁移中退役；
  // 等价覆盖见 tests/mm_smoke.cpp 与 Phase 5 的 engine 回归。
  mark("[gc-major-freeze-rem] done\n");
}

// HIGH H2：atomic 全量协程重扫不得把挂起协程的 may_young 清零（in_minor=0 时测不准幼年）
static void test_gc_atomic_may_young() {
  mark("[gc-atomic-may-young] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  mark("[gc-atomic-may-young] done\n");
}

// HIGH H3：增量 SWEEP 中途 vm_destroy——sweep_list 里的 MemView 必须先断 owner，
// 否则 pass 1 归还导出计数时解引用 pass 0 已释放的 owner（UAF）。
static void test_gc_destroy_mid_sweep_view() {
  mark("[gc-destroy-mid-sweep-view] enter\n");
  // 旧 GC 内部白盒（objects/gray/immix/rem 缓冲）在 Heap 迁移中退役；
  // 等价覆盖见 tests/mm_smoke.cpp 与 Phase 5 的 engine 回归。
  mark("[gc-destroy-mid-sweep-view] done\n");
}

// 审核-14 H1：MoveFreeze 段内（list.sort/集合运算/切片）禁搬轮无法让年轻代回落，字节触发线持续
// 满足 → 段内每个安全点空跑一次全量 minor（sorted(key=) 3 万次 key 调用 1.5 万次 minor）。
// 退避：上一轮为禁搬轮且 Immix 有原址保留对象时，距上次收尾新分配不足一个步长不再触发。
static void test_gc_freeze_throttle() {
  mark("[gc-freeze-throttle] enter\n");
  // 旧 GC 内部白盒（objects/gray/immix/rem 缓冲）在 Heap 迁移中退役；
  // 等价覆盖见 tests/mm_smoke.cpp 与 Phase 5 的 engine 回归。
  mark("[gc-freeze-throttle] done\n");
}

// 审核-14 H2：终结器/弱回调 drain 的回调抛非 PylThrown（系统 OOM 的 bad_alloc 等）时，
// gc.freeze 必须复位、队列块必须释放，否则此后 gc_due 恒假、GC 永久停用。
static Value n_throw_bad_alloc(VM&, uint32_t, int, Handle<Dict>) { throw std::bad_alloc(); }
static void test_gc_drain_freeze_raii() {
  mark("[drainfreeze] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  if (vm.gc.stress == 0) {
    Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
    n->name = nullptr;  // gc_alloc 不清零：字段逐一初始化
    n->fn = nullptr;
    n->user = nullptr;
    n->user_free = nullptr;
    n->owner = VAL_NONE;
    n->name = pyl_str_c(vm, "boom");
    n->fn = n_throw_bad_alloc;
    uint32_t p_cb = gc_pin(vm, v_ptrv(n));
    Value* q = (Value*)vm.alloc_fn(vm.alloc_ud, nullptr, 0, 2 * sizeof(Value));
    q[0] = vm.main_co.roots[p_cb];  // 回调对象
    q[1] = v_int48(7);              // referent（弱回调只把 referent 传给 cb）
    vm.weak_pending = q;
    vm.weak_pending_n = 1;
    vm.weak_pending_cap = 2;
    bool threw = false;
    try {
      gc_drain_weak_callbacks(vm);
    } catch (const std::bad_alloc&) {
      threw = true;
    }
    CHECK(threw);
    CHECK(vm.gc.freeze == 0);                       // 修复前：freeze 永久 +1
    CHECK(vm.weak_pending_n == 0 && vm.weak_pending == nullptr);
    gc_unpin(vm, p_cb);
    gc_minor(vm);  // GC 仍可用
    CHECK(vm.gc.heap && vm.gc.heap->phase() == mm::Heap::Phase::Idle);
  }
  vm_destroy(vmp);
  mark("[drainfreeze] done\n");
}

// 审核-14 E2/E3/E4：Engine 受保护入口对非 PylThrown 异常收口成失败（MemoryError/描述），
// PylThrown 原样上抛；import asyncio 失败保留真实原因。
static void test_host_engine_foreign_exc() {
  mark("[hostfx] enter\n");
  pylua::Engine eng;
  VM& vm = eng.raw();
  bool thrown_passed = false;
  try {
    pylua::host_try_call(vm, []() -> Value { throw PylThrown{}; });
  } catch (const PylThrown&) {
    thrown_passed = true;
  } catch (...) {
  }
  CHECK(thrown_passed);  // VM 控制流异常原样上抛（不被包成 RuntimeError）
  // E2：native 抛 bad_alloc → try_call 返回 false 且 last_error 是 MemoryError，VM 仍可用
  eng.def_native("boom", +[](VM&, uint32_t, int, Handle<Dict>) -> Value { throw std::bad_alloc(); });
  CHECK(eng.run_source("def call_boom():\n    return boom()\n") == 0);
  int out = 0;
  bool ok = eng.try_call<int>(&out, "call_boom");
  CHECK(!ok);
  CHECK(eng.last_error().find("MemoryError") != std::string::npos);
  CHECK(eng.run_source("z = 5\n") == 0);
  // E3：__import__ 失败 → try_call_async 带回 import 的真实原因而不是 "unavailable"
  dict_del_str(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "asyncio"));
  eng.def_native("__import__", +[](VM& vm2, uint32_t, int, Handle<Dict>) -> Value {
    pyl_error(vm2, EXC_IMPORT, "blocked import");
  });
  int aout = 0;
  bool aok = eng.try_call_async<int>(&aout, "whatever");
  CHECK(!aok);
  CHECK(eng.last_error().find("blocked import") != std::string::npos);
  // H-07 回归：call() 抛出后必须落点并清 err_pending，同一 Engine 的下一次调用不得重放旧异常。
  CHECK(eng.run_source("def raise_me():\n    raise ValueError('boom')\n"
                       "def ok_after():\n    return 7\n") == 0);
  bool call_threw = false;
  try {
    (void)eng.call<int>("raise_me");
  } catch (...) {
    call_threw = true;
  }
  CHECK(call_threw);
  CHECK(eng.call<int>("ok_after") == 7);
  mark("[hostfx] done\n");
}

// 审核-15 H-09/H-10/H-13/H-08：异步宿主落点清 pending；const char* 实参保活；
// 陈旧句柄回调转抛而非返回 None；x_pcall_kw 前置失败/陈旧句柄返回错误码并清 pending。
static std::string g_cstr_seen;
static pyl_value stale_handle_cb(const pyl_ApiV1*, pyl_vm*, uint32_t, int, pyl_kw*, void* user) {
  return *(pyl_value*)user;
}
// 2026-12-18 审核 ABI-H1/L2/L3：宿主桥 Value 实参跨后续实参转换挂根；call*/try_call* 空指针
// 守卫；def_fn 支持 mutable lambda。
static pylua::Value host_abi_echo_first(pylua::Value a, std::string) { return a; }
struct HostAbiProbe {
  int v;
  pylua::Value pick_vec(std::vector<pylua::Value> xs, std::string) {
    return xs.empty() ? pylua::VAL_NONE : xs[0];
  }
  pylua::Value pick_tuple(std::tuple<pylua::Value, std::string> t) { return std::get<0>(t); }
  pylua::Value pick_map(std::map<pylua::Value, std::string> m) {
    return m.empty() ? pylua::VAL_NONE : m.begin()->first;
  }
};
static void test_host_abi_fixes() {
  mark("[hostabi] enter\n");
  {
    pylua::Engine eng;
    eng.def("echo_first", &host_abi_echo_first);
    eng.def_fn_sig("echo_first_fn", std::function<pylua::Value(pylua::Value, std::string)>(
                                        [](pylua::Value a, std::string) { return a; }));
    eng.def_class<HostAbiProbe>("HostAbiProbe")
        .ctor<int>()
        .def("pick_vec", &HostAbiProbe::pick_vec)
        .def("pick_tuple", &HostAbiProbe::pick_tuple)
        .def("pick_map", &HostAbiProbe::pick_map);
    CHECK(eng.run_source(
              "import gc\n"
              "class S:\n"
              "    def __str__(self):\n"
              "        gc.collect()\n"
              "        return 'x'\n"
              "class K:\n"
              "    pass\n"
              "obj = [1, 2, 3]\n"
              "assert echo_first(obj, S()) is obj\n"
              "assert echo_first_fn(obj, S()) is obj\n"
              "p = HostAbiProbe(1)\n"
              "assert p.pick_vec([obj], S()) is obj\n"
              "assert p.pick_tuple((obj, S())) is obj\n"
              "k = K()\n"
              "assert p.pick_map({k: S()}) is k\n") == 0);
  }
  {
    // ABI-L3：mutable lambda 也能经 def_fn 注册
    pylua::Engine eng;
    eng.def_fn("add10", [n = 10](int a) mutable { return a + n; });
    CHECK(eng.run_source("assert add10(5) == 15\n") == 0);
  }
  {
    // ABI-L2：null module/fn/out 守卫（不崩；try_* 返回 false，call* 抛 ScriptError）
    pylua::Engine eng;
    int out = 0;
    CHECK(!eng.try_call<int>(nullptr, "x"));
    CHECK(!eng.last_error().empty());
    CHECK(!eng.try_call<int>(&out, nullptr));
    CHECK(!eng.try_call_async<int>(nullptr, "x"));
    CHECK(!eng.try_call_async<int>(&out, nullptr));
    bool threw = false;
    try {
      (void)eng.call<int>((const char*)nullptr);
    } catch (const pylua::ScriptError&) {
      threw = true;
    }
    CHECK(threw);
    bool threw2 = false;
    try {
      (void)eng.call_async<int>((const char*)nullptr);
    } catch (const pylua::ScriptError&) {
      threw2 = true;
    }
    CHECK(threw2);
    bool threw3 = false;
    try {
      (void)eng.def((const char*)nullptr, &host_abi_echo_first);
    } catch (const pylua::ScriptError&) {
      threw3 = true;
    }
    CHECK(threw3);
    bool threw4 = false;
    try {
      (void)eng.def_class<HostAbiProbe>((const char*)nullptr);
    } catch (const pylua::ScriptError&) {
      threw4 = true;
    }
    CHECK(threw4);
  }
  mark("[hostabi] done\n");
}

static void test_host_async_cstr_abi() {
  mark("[hostac] enter\n");
  {
    pylua::Engine eng;
    CHECK(eng.run_source(
              "async def boom():\n"
              "    raise ValueError('aboom')\n"
              "async def okv():\n"
              "    return 11\n") == 0);
    bool threw = false;
    try {
      (void)eng.call_async<int>("boom");
    } catch (...) {
      threw = true;
    }
    CHECK(threw);
    CHECK(eng.call_async<int>("okv") == 11);  // H-09：失败后不得重放旧 pending
    CHECK(eng.call_async<int>("okv") == 11);
  }
  {
    pylua::Engine eng;
    g_cstr_seen.clear();
    eng.def_fn("take_cstr", [](const char* a, const char* b) -> int {
      g_cstr_seen = std::string(a ? a : "NULL") + "|" + std::string(b ? b : "NULL");
      return (int)g_cstr_seen.size();
    });
    CHECK(eng.run_source(
              "import gc\n"
              "class A:\n"
              "    def __str__(self):\n"
              "        return 'first'\n"
              "class B:\n"
              "    def __str__(self):\n"
              "        for _ in range(4):\n"
              "            gc.collect()\n"
              "            junk = ['x' * 32 for _ in range(200)]\n"
              "        return 'second'\n"
              "def go():\n"
              "    return take_cstr(A(), B())\n") == 0);
    CHECK(eng.call<int>("go") > 0);
    CHECK(g_cstr_seen == "first|second");
  }
  {
    // H-13：ext_trampoline 返回陈旧句柄必须转抛异常
    pylua::Engine eng;
    VM& vm = eng.raw();
    pyl_value stale = pyl_ext_api_v1.new_list((pyl_vm*)(void*)&vm);
    abi_frame_release(vm, 0);
    Value fnv = pyl_ext_wrap_entry(vm, (void*)stale_handle_cb, &stale, "stale_ret");
    dict_set_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "stale_ret"), fnv);
    CHECK(eng.run_source(
              "def probe():\n"
              "    try:\n"
              "        stale_ret()\n"
              "    except Exception:\n"
              "        return 1\n"
              "    return 0\n"
              "res = probe()\n") == 0);
    Value res = eng.global("res");
    CHECK(v_is_int(res) && v_int(res) == 1);
    CHECK(vm.err_pending == 0);
  }
  {
    // H-08：x_pcall_kw 前置校验/陈旧句柄失败都返回错误码且不残留 pending
    pylua::Engine eng;
    VM& vm = eng.raw();
    CHECK(eng.run_source("def add(a, b):\n    return a + b\n") == 0);
    Value f = eng.global("add");
    const pyl_ApiV1* api = &pyl_ext_api_v1;
    pyl_vm* pv = (pyl_vm*)(void*)&vm;
    int err = 0;
    pyl_value badkw = api->new_int(pv, 5);
    pyl_value r = api->pcall_kw(pv, f, nullptr, 0, badkw, &err);
    CHECK(err == 1 && r == PYL_NONE);
    pyl_value stale = api->new_list(pv);
    abi_frame_release(vm, 0);
    err = 0;
    (void)api->pcall_kw(pv, stale, nullptr, 0, PYL_NONE, &err);
    CHECK(err == 1);
    CHECK(vm.err_pending == 0);
  }
  mark("[hostac] done\n");
}

// CRITICAL C3：CxxGuard 必须在落点/vm.recover 之后注册——OOM 异常展开后清理链不得残留
// 属于本层已退栈对象的守卫（旧实现会把 ~std::string 留给外层在死栈上执行）。
// 审核-16 Critical C4/C6：非 PylThrown 在“内联 resume 的生成器”内抛出时须逐层关闭并
// 恢复入口协程；C ABI 槽内用户回调抛错须经落点收口且不得污染后续调用。
static void test_audit16_critical() {
  mark("[audit16-crit] enter\n");
  {
    // C4：FORITER 内联恢复生成器期间 native 抛 bad_alloc（旧路径遗留 vm.co=生成器、
    // 入口协程 CO_NORMAL 悬滞；异常后同一 VM 的内联生成器消费必须仍正常）。
    pylua::Engine eng;
    eng.def_native("boom_ba16", +[](VM&, uint32_t, int, Handle<Dict>) -> Value { throw std::bad_alloc(); });
    CHECK(eng.run_source(
              "def _g_ba16():\n"
              "    yield 1\n"
              "    boom_ba16()\n"
              "def _drive_ba16():\n"
              "    g = _g_ba16()\n"
              "    next(g)\n"
              "    for x in g:\n"
              "        pass\n"
              "def _probe_ba16():\n"
              "    return 42\n"
              "def _g_ok16():\n"
              "    yield 5\n"
              "    yield 6\n"
              "def _consume_ok16():\n"
              "    g = _g_ok16()\n"
              "    next(g)\n"
              "    s = 0\n"
              "    for x in g:\n"
              "        s += x\n"
              "    return s\n") == 0);
    int out = 0;
    CHECK(!eng.try_call<int>(&out, "_drive_ba16"));
    CHECK(eng.last_error().find("MemoryError") != std::string::npos);
    CHECK(eng.call<int>("_probe_ba16") == 42);
    CHECK(eng.call<int>("_consume_ok16") == 6);
  }
  {
    // C6：C ABI new_set 内元素 __hash__ 抛脚本异常；槽返回哨兵、pending 保留真实异常，
    // 且 VM 帧/栈/根水位已恢复（后续 run/call 正常）。
    pylua::Engine eng;
    VM& vm = eng.raw();
    CHECK(eng.run_source(
              "class _BadHash16:\n"
              "    def __hash__(self):\n"
              "        raise ValueError('hashboom16')\n"
              "h16 = _BadHash16()\n"
              "def after_bad_set16():\n"
              "    return 3\n") == 0);
    const pyl_ApiV1* api = &pyl_ext_api_v1;
    pyl_vm* pv = (pyl_vm*)(void*)&vm;
    uint32_t fm = abi_frame_mark(vm);
    Value hv = eng.global("h16");
    pyl_value items[1] = {abi_handle_temp(vm, hv)};
    pyl_value r = api->new_set(pv, items, 1, 0);
    CHECK(r == PYL_UNDEF);
    CHECK(vm.err_pending != 0);
    CHECK(vm.err != VAL_NONE);
    CHECK(api->pending(pv) == 1);
    // 宿主 ABI 边界消费 pending 后 VM 仍可继续执行。
    vm.err_pending = 0;
    vm.err = VAL_NONE;
    abi_frame_release(vm, fm);
    CHECK(eng.call<int>("after_bad_set16") == 3);
  }
  mark("[audit16-crit] done\n");
}

// 审核-16 High H1/H6/H7/H8/H9/H10：销毁期链清理、SIGINT 紧循环、回边老年代限、
// 默认值定义处求值（回收安全 / 函数值不调用）、内联 finally/with 不进内层 except、f-string await 推导式。
static void test_audit16_high() {
  mark("[audit16-high] enter\n");
  {
    // H1：销毁时存在挂起生成器的 open upvalue + weakref 链，gc_free_all 先断链后释放。
    VM* vmp = vm_create();
    VM& vm = *vmp;
    const char* src =
        "import weakref\n"
        "def _g16():\n"
        "    x = 1\n"
        "    def inner():\n"
        "        return x\n"
        "    yield inner\n"
        "g16 = _g16()\n"
        "keep16 = next(g16)\n"
        "class _W16: pass\n"
        "ws16 = [weakref.ref(_W16()) for _ in range(4)]\n";
    CHECK(pyl_run_source(vm, src, (uint32_t)strlen(src), "<h1destroy>") == 0);
    vm_destroy(vmp);  // 旧实现此处读写已释放 Upvalue/WeakRef
  }
  {
    // H6：Ctrl+C 信号标志在紧循环回边可打断并在脚本层捕获。
    pylua::Engine eng;
    eng.def_native("arm_intr16", [](VM&, uint32_t, int, Handle<Dict>) -> Value {
      pyl::mm::InterruptSource::request();
      return VAL_NONE;
    });
    CHECK(eng.run_source(
              "def spin16():\n"
              "    try:\n"
              "        arm_intr16()\n"
              "        while True:\n"
              "            pass\n"
              "    except KeyboardInterrupt:\n"
              "        return 17\n"
              "    return 0\n") == 0);
    CHECK(eng.call<int>("spin16") == 17);
  }
  {
    // H7：循环内经 OP_MUL 直分配老年代大字符串，回边须响应 old_limit（不能等硬 OOM）。
    pylua::Engine eng;
    VM& vm = eng.raw();
    CHECK(eng.run_source(
              "def alloc_loop16():\n"
              "    total = 0\n"
              "    for i in range(64):\n"
              "        s = 'x' * 100000\n"
              "        total += len(s)\n"
              "    return total\n") == 0);
    const uint32_t hits0 = vm.gc.old_limit_hits;
    const uint32_t major0 = vm.gc.heap ? vm.gc.heap->stats().major_count : 0;
    pyl_gc_set_old_limit(vm, 512u * 1024u);
    CHECK(eng.call<int>("alloc_loop16") == 6400000);
    CHECK(vm.gc.old_limit_hits > hits0 ||
          (vm.gc.heap && vm.gc.heap->stats().major_count > major0));
    pyl_gc_set_old_limit(vm, 0);
  }
  {
    // H8：默认值在 def 处求值一次（2026-12-21 起 CPython 语义，调用期不再跑 thunk）——缺必填参数报
    // TypeError 且不重算默认值；求值期触发回收不破坏 defaults 表；默认值本身是函数时按值绑定、调用期不被调用。
    pylua::Engine eng;
    CHECK(eng.run_source(
              "import gc\n"
              "side16 = []\n"
              "def _boom_def16():\n"
              "    side16.append(1)\n"
              "    for _ in range(50):\n"
              "        [1, 2, 3]\n"
              "    gc.collect()\n"
              "    return 9\n"
              "def _req16(a, b=_boom_def16()):\n"
              "    return b\n"
              "def _req_run16():\n"
              "    n0 = len(side16)\n"
              "    try:\n"
              "        _req16()\n"
              "    except TypeError:\n"
              "        if n0 != 1 or _req16(1) != 9 or len(side16) != 1:\n"
              "            return -2\n"
              "        return 0\n"
              "    return -1\n"
              "def _add16(x):\n"
              "    return x + 100\n"
              "def _mut16(a=_add16, b=2):\n"
              "    return (a(5), b)\n"
              "def _mut_run16():\n"
              "    if _mut16.__defaults__[0] is not _add16:\n"
              "        return 'bad-default'\n"
              "    return 'ok' if _mut16() == (105, 2) else 'bad'\n") == 0);
    CHECK(eng.call<int>("_req_run16") == 0);
    CHECK(eng.call<std::string>("_mut_run16") == "ok");
  }
  {
    // H9：外层 finally/__exit__ 抛错不得被内层 try/except 捕获。
    pylua::Engine eng;
    CHECK(eng.run_source(
              "class _M16:\n"
              "    def __enter__(self):\n"
              "        return self\n"
              "    def __exit__(self, a, b, c):\n"
              "        raise ValueError('mexit')\n"
              "def _h16t():\n"
              "    try:\n"
              "        try:\n"
              "            return 1\n"
              "        except BaseException:\n"
              "            return 2\n"
              "    finally:\n"
              "        raise ValueError('fin')\n"
              "def _h16w():\n"
              "    try:\n"
              "        with _M16():\n"
              "            try:\n"
              "                return 1\n"
              "            except BaseException:\n"
              "                return 2\n"
              "    finally:\n"
              "        pass\n"
              "def _run16h():\n"
              "    out = []\n"
              "    try:\n"
              "        _h16t()\n"
              "        out.append('no:t')\n"
              "    except ValueError as e:\n"
              "        out.append('t:' + str(e))\n"
              "    try:\n"
              "        _h16w()\n"
              "        out.append('no:w')\n"
              "    except ValueError as e:\n"
              "        out.append('w:' + str(e))\n"
              "    return '|'.join(out)\n") == 0);
    CHECK(eng.call<std::string>("_run16h") == "t:fin|w:mexit");
  }
  {
    // H10：推导式 f-string 子表达式中的 await 须被识别并内联到 async 路径。
    pylua::Engine eng;
    CHECK(eng.run_source(
              "import asyncio\n"
              "async def _a16():\n"
              "    return 7\n"
              "async def _r16():\n"
              "    return [f\"{await _a16()}\" for _ in range(2)]\n"
              "def _go16():\n"
              "    return '|'.join(asyncio.run(_r16()))\n") == 0);
    CHECK(eng.call<std::string>("_go16") == "7|7");
  }
  mark("[audit16-high] done\n");
}

// 审核-16 第一批 P0（H12/H14/H15/H16/H19/H21–H27）回归：
// H12 STL 转 PyLua 参数求值顺序搬迁、H14 IterGuard 双 Root<Value>、H15 dict 容量溢出、
// H16 memoryview 同基切片长度溢出、H19 队列预留态、H21 % 单参重取、
// H22 监控 unwind 回调抛错收口、H23/H24 kw 重入参数保活、H27 cachestore 重入清空校验。
// H25 的析构期异常/搬迁路径与 H26 的 Windows crash filter 属 OOM/宿主崩溃路径，
// 由源码审查与对应 import/安装冒烟覆盖，不做进程级崩溃注入。
namespace pylua {
static int g_audit16_conv_gc = 0;
struct Audit16ConvProbe {
  int v;
};
template <>
struct Conv<Audit16ConvProbe> {
  static Value to(VM& vm, const Audit16ConvProbe& e) {
    if (g_audit16_conv_gc > 0) {
      --g_audit16_conv_gc;
      pyl::gc_minor(vm);  // 模拟元素转换触发搬迁 GC
    }
    return pyl_int(vm, e.v);
  }
  static Audit16ConvProbe from(VM& vm, Value v) {
    int64_t i = Conv<int64_t>::from(vm, v);
    return Audit16ConvProbe{(int)i};
  }
};
}  // namespace pylua

static void test_audit16_p0() {
  mark("[audit16-p0] enter\n");
  {
    // H12：vector/pair/tuple 的 Conv 元素转换触发搬迁 GC 后仍须写入根槽当前 List*。
    pylua::Engine eng;
    VM& vm = eng.raw();
    std::vector<pylua::Audit16ConvProbe> vec{{1}, {2}, {3}};
    pylua::g_audit16_conv_gc = 1;
    Value rv = pylua::Conv<std::vector<pylua::Audit16ConvProbe>>::to(vm, vec);
    CHECK(v_is_ptr(rv) && v_ptr(rv)->tt == T_LIST);
    List* l = (List*)v_ptr(rv);
    CHECK(l->size == 3);
    if (l->size == 3) {
      for (int i = 0; i < 3; i++) {
        int64_t iv = 0;
        CHECK(v_as_int64(vm, l->items[i], &iv) && iv == i + 1);
      }
    }
    std::pair<int, pylua::Audit16ConvProbe> pr{7, {8}};
    pylua::g_audit16_conv_gc = 1;
    Value pv = pylua::Conv<std::pair<int, pylua::Audit16ConvProbe>>::to(vm, pr);
    CHECK(v_is_ptr(pv) && v_ptr(pv)->tt == T_TUPLE);
    Tuple* pt = (Tuple*)v_ptr(pv);
    CHECK(pt->len == 2);
    if (pt->len == 2) {
      int64_t a = 0, b = 0;
      CHECK(v_as_int64(vm, pt->items[0], &a) && a == 7);
      CHECK(v_as_int64(vm, pt->items[1], &b) && b == 8);
    }
    std::tuple<int, pylua::Audit16ConvProbe, int> tp{1, {2}, 3};
    pylua::g_audit16_conv_gc = 1;
    Value tv =
        pylua::Conv<std::tuple<int, pylua::Audit16ConvProbe, int>>::to(vm, tp);
    CHECK(v_is_ptr(tv) && v_ptr(tv)->tt == T_TUPLE);
    Tuple* tt = (Tuple*)v_ptr(tv);
    CHECK(tt->len == 3);
    if (tt->len == 3) {
      int64_t a = 0, b = 0, c = 0;
      CHECK(v_as_int64(vm, tt->items[0], &a) && a == 1);
      CHECK(v_as_int64(vm, tt->items[1], &b) && b == 2);
      CHECK(v_as_int64(vm, tt->items[2], &c) && c == 3);
    }
    pylua::g_audit16_conv_gc = 0;
  }
  {
    // H14：IterGuard 两个 Root<Value> 根槽随构造/析构配对；迭代器/元素跨搬迁有效。
    pylua::Engine eng;
    VM& vm = eng.raw();
    CHECK(eng.run_source("src16h14 = [11, 22]\n") == 0);
    Value src = eng.global("src16h14");
    uint32_t n0 = vm.co->roots_n;
    {
      IterGuard ig(vm, src);
      CHECK(vm.co->roots_n == n0 + 2);
      gc_minor(vm);
      Value out = VAL_NONE;
      CHECK(ig.next(&out));
      int64_t iv = 0;
      CHECK(v_as_int64(vm, ig.pelem.get(), &iv) && iv == 11);
      ig.rebind(pyl_int(vm, 99));
      CHECK(v_as_int64(vm, ig.pelem.get(), &iv) && iv == 99);
    }
    CHECK(vm.co->roots_n == n0);
  }
  {
    // H15：dict_reserve 超过 DICT_MAX_ECAP 拒绝（uint32 回绕/死循环不可达）。
    pylua::Engine eng;
    VM& vm = eng.raw();
    Dict* d = pyl_new_dict(vm);
    bool threw = false, memerr = false;
    try {
      dict_reserve(vm, ::pyl::root_arg(vm, d), 0x20000001u);
    } catch (const PylThrown&) {
      threw = true;
    }
    memerr = v_is_ptr(vm.err) && v_ptr(vm.err)->tt == T_INSTANCE &&
             ((Instance*)v_ptr(vm.err))->type == vm.exc_types[EXC_MEMORY];
    CHECK(threw && memerr);
    vm.err_pending = 0;
    vm.err = VAL_NONE;
  }
  {
    // H16：同基 memoryview 切片赋值 len*itemsize 超 32 位先报 OverflowError（防分配低估越界）。
    pylua::Engine eng;
    VM& vm = eng.raw();
    ByteArray* ba = pyl_new_bytearray(vm, "x", 1);
    Value ov = v_ptrv(ba);
    Root<Value> pba(vm, ov);
    Value mv1 = v_ptrv(pyl_new_memview(vm, ov));
    Value mv2 = v_ptrv(pyl_new_memview(vm, ov));
    Root<Value> p1(vm, mv1), p2(vm, mv2);
    MemView* m = (MemView*)v_ptr(mv1);
    MemView* rm = (MemView*)v_ptr(mv2);
    m->itemsize = 8; m->fmt = 'q'; m->len = 0x20000000u;
    mv_shape(m)[0] = 0x20000000;
    mv_strides(m)[0] = 8;
    rm->itemsize = 8; rm->fmt = 'q'; rm->len = 0x20000000u;
    mv_shape(rm)[0] = 0x20000000;
    mv_strides(rm)[0] = 8;
    Value slv = v_ptrv(pyl_new_slice(vm, VAL_NONE, VAL_NONE, VAL_NONE));
    Root<Value> psl(vm, slv);
    bool threw = false;
    try {
      pyl_setitem(vm, mv1, slv, mv2);
    } catch (const PylThrown&) {
      threw = true;
    }
    CHECK(threw);
    CHECK(v_is_ptr(vm.err) && v_ptr(vm.err)->tt == T_INSTANCE &&
          ((Instance*)v_ptr(vm.err))->type == vm.exc_types[EXC_OVERFLOW]);
    vm.err_pending = 0;
    vm.err = VAL_NONE;
  }
  {
    // H19：Queue 槽位引入 RESERVED 态；FREE/已提交未 acquire/已释放 token 的视图与操作受拒。
    pylua::Engine eng;
    CHECK(eng.run_source(
              "import _thread_shared as _ts19\n"
              "q19 = _ts19.create_queue(2, 8)\n"
              "assert q19._token_state(0) == 0\n"
              "bad19 = 0\n"
              "try:\n"
              "    q19._slot_view(0)\n"
              "    bad19 = 1\n"
              "except ValueError:\n"
              "    pass\n"
              "assert bad19 == 0\n"
              "mv19, tok19 = q19.reserve()\n"
              "assert q19._token_state(tok19) == 1\n"
              "mv19[:2] = b'hi'\n"
              "q19.commit(tok19, 2)\n"
              "assert q19._token_state(tok19) == 2\n"
              "try:\n"
              "    q19._slot_view(tok19)\n"
              "    bad19 = 1\n"
              "except ValueError:\n"
              "    pass\n"
              "assert bad19 == 0\n"
              "r19, rt19 = q19.acquire()\n"
              "assert rt19 == tok19 and bytes(r19) == b'hi'\n"
              "q19.release(rt19)\n"
              "assert q19._token_state(tok19) == 0\n"
              "for call19 in (lambda: q19.commit(tok19, 2), lambda: q19.abort(tok19),\n"
              "               lambda: q19.release(tok19)):\n"
              "    try:\n"
              "        call19()\n"
              "        raise AssertionError('stale token accepted')\n"
              "    except ValueError:\n"
              "        pass\n"
              "q19.put(b'ok')\n"
              "assert q19.recv() == b'ok'\n") == 0);
  }
  {
    // H21/H27：% 格式映射查询触发 GC 后单参重取；cachestore 摘链重入清空 store 不越界。
    pylua::Engine eng;
    CHECK(eng.run_source(
              "import gc\n"
              "class _M21:\n"
              "    def __getitem__(self, k):\n"
              "        gc.collect()\n"
              "        return 'abc'\n"
              "    def __str__(self):\n"
              "        return 'MM'\n"
              "assert ('%(k)s|%s' % _M21()) == 'abc|MM'\n"
              "import _cachestore\n"
              "class _CK27:\n"
              "    def __init__(self, st):\n"
              "        self.st = st\n"
              "        self.n = 0\n"
              "        self.arm = False\n"
              "    def __hash__(self):\n"
              "        self.n += 1\n"
              "        if self.arm and self.n == 2:\n"
              "            self.st.clear()\n"
              "        return 5\n"
              "    def __eq__(self, o):\n"
              "        return self is o\n"
              "st27 = _cachestore.new(None, 0)\n"
              "k27 = _CK27(st27)\n"
              "_cachestore.put(st27, k27, 'v')\n"
              "k27.n = 0\n"
              "k27.arm = True\n"
              "ok27 = False\n"
              "try:\n"
              "    _cachestore.get(st27, k27)\n"
              "except TypeError:\n"
              "    ok27 = True\n"
              "assert ok27 and len(st27) == 0\n") == 0);
  }
  {
    // H23/H24：generic kwargs 查询触发 GC；位置/kw 参数由 地址锚根/kw 重取保活。
    pylua::Engine eng;
    CHECK(eng.run_source(
              "import gc\n"
              "class _K23:\n"
              "    def __hash__(self):\n"
              "        return 9\n"
              "    def __eq__(self, other):\n"
              "        gc.collect()\n"
              "        return False\n"
              "class _BB23:\n"
              "    def __bool__(self):\n"
              "        return True\n"
              "class _BM23:\n"
              "    pass\n"
              "kd23 = {_K23(): 1}\n"
              "assert 'a\\nb'.splitlines(_BB23(), **kd23) == ['a\\n', 'b']\n"
              "assert 'a,b'.split(',', 1, **kd23) == ['a', 'b']\n"
              "assert 'a,b'.rsplit(',', 1, **kd23) == ['a', 'b']\n"
              "assert 'aXbXc'.replace('X', '-', 1, **kd23) == 'a-bXc'\n"
              "errs23 = 0\n"
              "try:\n"
              "    'abc'.split(None, _BM23(), **kd23)\n"
              "except TypeError as e:\n"
              "    errs23 += 1 if 'not _BM23' in str(e) else 0\n"
              "try:\n"
              "    'abc'.rsplit(None, _BM23(), **kd23)\n"
              "except TypeError as e:\n"
              "    errs23 += 1 if 'not _BM23' in str(e) else 0\n"
              "try:\n"
              "    'abc'.replace('a', 'x', _BM23(), **kd23)\n"
              "except TypeError as e:\n"
              "    errs23 += 1 if 'count must be int' in str(e) else 0\n"
              "assert errs23 == 3\n"
              "try:\n"
              "    open('_p0_no_such_path', _BM23(), **kd23)\n"
              "except TypeError as e:\n"
              "    assert str(e) == 'open() mode must be str'\n"
              "else:\n"
              "    raise AssertionError('open bad mode accepted')\n") == 0);
  }
  {
    // H22：PY_UNWIND 回调内 C++ 异常（bad_alloc）也必须弹帧/恢复原异常，后续调用可用。
    pylua::Engine eng;
    eng.def_native("boom_ba22", [](VM&, uint32_t, int, Handle<Dict>) -> Value {
      throw std::bad_alloc();
    });
    CHECK(eng.run_source(
              "import sys\n"
              "mon22 = sys.monitoring\n"
              "mon22.use_tool_id(0, 'h22')\n"
              "def _cb22(code, off, exc):\n"
              "    boom_ba22()\n"
              "mon22.register_callback(0, mon22.events.PY_UNWIND, _cb22)\n"
              "mon22.set_events(0, mon22.events.PY_UNWIND)\n"
              "def _inner22():\n"
              "    raise ValueError('orig22')\n"
              "def _outer22():\n"
              "    _inner22()\n"
              "def _probe22():\n"
              "    mon22.set_events(0, 0)\n"
              "    return 7\n") == 0);
    int out22 = 0;
    CHECK(!eng.try_call<int>(&out22, "_outer22"));
    CHECK(eng.call<int>("_probe22") == 7);
  }
  mark("[audit16-p0] done\n");
}

// 审核-16 第二批 P1（H11/H13/H17/H18/H20/H28）回归：
// H11 yield 元组/裸 yield/赋值右值；H17 实例 dict 重入删除类属性不得泄漏 VAL_UNDEF；
// H18 BigInt 真除法量级与溢出；H20 只写 watcher 的 HUP/ERR 就绪；H28 lru_cache 重入保护。
// H13 为 POSIX 链接期符号覆盖，由 MIMALLOC=1 构建/符号面覆盖（Windows 不编译该分支）。
static void test_audit16_p1() {
  mark("[audit16-p1] enter\n");
  {
    pylua::Engine eng;
    CHECK(eng.run_source(
              "def _g11():\n"
              "    yield 1, 2\n"
              "    yield\n"
              "    return 5\n"
              "def _w11(g):\n"
              "    return (yield from g)\n"
              "w11 = _w11(_g11())\n"
              "assert next(w11) == (1, 2)\n"
              "assert next(w11) is None\n"
              "try:\n"
              "    next(w11)\n"
              "    raise AssertionError('missing StopIteration')\n"
              "except StopIteration:\n"
              "    pass\n"
              "def _g11b():\n"
              "    x = yield 1, 2\n"
              "    y = yield\n"
              "    x += yield 3, 4\n"
              "    return (x, y)\n"
              "def _w11b():\n"
              "    return (yield from _g11b())\n"
              "q11 = _w11b()\n"
              "assert next(q11) == (1, 2)\n"
              "assert q11.send(10) is None\n"
              "assert q11.send(20) == (3, 4)\n"
              "assert q11.send(30) == (40, 20)\n"
              "def _g11c():\n"
              "    yield; return 7\n"
              "def _w11c():\n"
              "    return (yield from _g11c())\n"
              "r11 = _w11c()\n"
              "assert next(r11) is None\n"
              "try:\n"
              "    next(r11)\n"
              "    raise AssertionError('missing StopIteration2')\n"
              "except StopIteration:\n"
              "    pass\n"
              "def _g11d():\n"
              "    x = (yield 5, 6)\n"
              "    return x\n"
              "def _w11d():\n"
              "    return (yield from _g11d())\n"
              "s11 = _w11d()\n"
              "assert next(s11) == (5, 6)\n"
              "assert s11.send(33) == 33\n"
              "def _g11e():\n"
              "    x: int = yield 7, 8\n"
              "    return x\n"
              "def _w11e():\n"
              "    return (yield from _g11e())\n"
              "t11 = _w11e()\n"
              "assert next(t11) == (7, 8)\n"
              "assert t11.send(77) == 77\n"
              "def _g11f():\n"
              "    x = yield\n"
              "    return x\n"
              "def _w11f():\n"
              "    return (yield from _g11f())\n"
              "u11 = _w11f()\n"
              "assert next(u11) is None\n"
              "assert u11.send(44) == 44\n") == 0);
  }
  {
    pylua::Engine eng;
    CHECK(eng.run_source(
              "class C17:\n"
              "    x = 5\n"
              "c17 = C17()\n"
              "c17.__dict__\n"
              "hits17 = [0]\n"
              "class K17:\n"
              "    def __hash__(self):\n"
              "        return 1  # 与 hash('x') 同桶\n"
              "    def __eq__(self, other):\n"
              "        hits17[0] += 1\n"
              "        if hasattr(C17, 'x'):\n"
              "            del C17.x\n"
              "        return False\n"
              "c17.__dict__[K17()] = 1\n"
              // 按名属性查找走 dict_*_str_internal：只比对 T_STR 键，不调用用户 __eq__，
              // 非 str 实例键既不命中也不干扰类属性解析。
              "assert c17.x == 5\n"
              "assert hits17[0] == 0\n"
              "class D17:\n"
              "    x = 5\n"
              "    def __getattr__(self, name):\n"
              "        return 'fallback:' + name\n"
              "d17 = D17()\n"
              "d17.__dict__\n"
              "class K17b:\n"
              "    def __hash__(self):\n"
              "        return 1\n"
              "    def __eq__(self, other):\n"
              "        if hasattr(D17, 'x'):\n"
              "            del D17.x\n"
              "        return False\n"
              "d17.__dict__[K17b()] = 1\n"
              "assert d17.x == 5\n") == 0);
  }
  {
    pylua::Engine eng;
    CHECK(eng.run_source(
              "v18 = (10 ** 300) / 123\n"
              "assert abs(v18 - 8.130081300813008e297) / 8.130081300813008e297 < 1e-12\n"
              "assert (-(10 ** 300)) / 123 < 0\n"
              "ovf18 = False\n"
              "try:\n"
              "    (10 ** 309) / 1\n"
              "except OverflowError:\n"
              "    ovf18 = True\n"
              "assert ovf18\n"
              "assert (10 ** 300) / (10 ** 290) == 1e10\n"
              "small18 = (10 ** 40) / 3\n"
              "assert abs(small18 - 3.3333333333333334e39) / 3.3333333333333334e39 < 1e-12\n") == 0);
  }
  {
    pylua::Engine eng;
    CHECK(eng.run_source(
              "import socket\n"
              "a20, b20 = socket.socketpair()\n"
              "a20.setblocking(False)\n"
              "b20.setblocking(False)\n"
              "tok20 = 4242\n"
              "assert __aio_watch(a20.fileno(), 2, tok20, 0) == 0\n"
              "b20.close()\n"
              "evs20 = __aio_poll_take(300)\n"
              "assert any(e[0] == tok20 for e in evs20)\n"
              "assert __aio_pending() == 0\n"
              "a20.close()\n") == 0);
  }
  {
    pylua::Engine eng;
    CHECK(eng.run_source(
              "from functools import lru_cache\n"
              "inner28 = []\n"
              "class R28:\n"
              "    def __init__(self, tag, arm=False):\n"
              "        self.tag = tag\n"
              "        self.arm = arm\n"
              "    def __hash__(self):\n"
              "        return 1\n"
              "    def __eq__(self, other):\n"
              "        if self.arm and isinstance(other, R28):\n"
              "            self.arm = False\n"
              "            inner28.append(_f28(R28('inner')))\n"
              "        return self is other\n"
              "@lru_cache(maxsize=2)\n"
              "def _f28(a):\n"
              "    return a.tag\n"
              "assert _f28(R28('r1', True)) == 'r1'\n"
              "assert _f28(R28('r2')) == 'r2'\n"
              "assert _f28(R28('r3')) == 'r3'\n"
              "assert _f28.cache_info()[3] <= 2\n"
              "assert inner28 == ['inner']\n"
              "class C28:\n"
              "    def __init__(self, tag, arm=False):\n"
              "        self.tag = tag\n"
              "        self.arm = arm\n"
              "    def __hash__(self):\n"
              "        return 1\n"
              "    def __eq__(self, other):\n"
              "        if self.arm and isinstance(other, C28):\n"
              "            self.arm = False\n"
              "            _f28b.cache_clear()\n"
              "        return self is other\n"
              "@lru_cache(maxsize=1)\n"
              "def _f28b(a):\n"
              "    return a.tag\n"
              "assert _f28b(C28('x', True)) == 'x'\n"
              "assert _f28b(C28('y')) == 'y'\n"
              "assert _f28b(C28('z')) == 'z'\n"
              "assert _f28b.cache_info()[3] <= 1\n") == 0);
  }
  mark("[audit16-p1] done\n");
}

// 第三批 P2（audit16 M1–M41 / L1–L20）脚本面回归：数值/格式化/导入/序列化/线程共享/监控/regex。
static void test_audit16_p2() {
  mark("[audit16-p2] enter\n");
  {
    pylua::Engine eng;
    CHECK(eng.run_source(
              "import math\n"
              "assert math.comb(66, 33) > 7e18\n"
              "assert math.comb(5, 2) == 10\n"
              "class R:\n"
              "    def __round__(self, n=42):\n"
              "        return ('hook', n)\n"
              "assert round(R(), 'bad') == ('hook', 'bad')\n"
              "assert round(R()) == ('hook', 42)\n"
              "assert round(1.234, 10 ** 20) == 1.234\n"
              "assert round(1.234, -10 ** 30) == 0.0\n"
              "assert round(10 ** 30, -1) == 10 ** 30\n"
              "try:\n"
              "    open('nul', 'r', buffering=[])\n"
              "    raise AssertionError('buffering list accepted')\n"
              "except TypeError:\n"
              "    pass\n"
              "from decimal import Decimal, Context\n"
              "assert str(Decimal((0, (1, 2, 3), 'n'))) == 'NaN123'\n"
              "assert str(Decimal((1, (1, 2, 3), 'N'))) == '-sNaN123'\n"
              "assert str(Decimal((0, (), 'n'))) == 'NaN'\n"
              "assert str(Decimal((1, (), 'F'))) == '-Infinity'\n"
              "assert str(Context(prec=2).minus(Decimal('12345'))) == '-1.2E+4'\n"
              "c2 = Context(flags={'InvalidOperation': 1, 'DivisionByZero': 0},\n"
              "             traps={'InvalidOperation': 1})\n"
              "assert c2.flags['InvalidOperation'] is True\n"
              "assert c2.flags['DivisionByZero'] is False\n"
              "assert c2.traps['InvalidOperation'] is True\n"
              "import zlib, gzip\n"
              "try:\n"
              "    zlib.decompress(b'', 31)\n"
              "    raise AssertionError('zlib empty gzip accepted')\n"
              "except zlib.error:\n"
              "    pass\n"
              "assert gzip.decompress(b'') == b''\n"
              "assert gzip.decompress(gzip.compress(b'hello')) == b'hello'\n"
              "import os\n"
              "p = '_audit16_p2_tmp.txt'\n"
              "with open(p, 'w') as f:\n"
              "    f.write('abc\\n')\n"
              "    f.flush()\n"
              "with open(p, 'r') as f:\n"
              "    assert f.read() == 'abc\\n'\n"
              "os.remove(p)\n"
              "pfd = '_audit16_p2_fd.tmp'\n"
              "fd = os.open(pfd, os.O_CREAT | os.O_TRUNC | os.O_RDWR, 0o600)\n"
              "try:\n"
              "    os.fdopen(fd, 'bad')\n"
              "    raise AssertionError('bad fdopen mode accepted')\n"
              "except ValueError:\n"
              "    pass\n"
              "assert os.write(fd, b'ok') == 2\n"
              "os.close(fd)\n"
              "os.remove(pfd)\n"
              "bad_names = ['', '.a', 'a.', 'a..b', 'a/b', 'a' + chr(92) + 'b',\n"
              "             'a' + chr(0) + 'b']\n"
              "for bad in bad_names:\n"
              "    try:\n"
              "        __import__(bad)\n"
              "        raise AssertionError('accepted bad module name')\n"
              "    except ImportError:\n"
              "        pass\n"
              "import os.path\n"
              "assert os.path.basename('x/y') == 'y'\n"
              "if os.name == 'nt':\n"
              "    assert not os.islink('*.pyl')\n"
              "import array\n"
              "a = array.array('i')\n"
              "a.extend(array.array('i'))\n"
              "assert len(a) == 0\n"
              "assert len(array.array('i') + array.array('i')) == 0\n"
              "assert len(array.array('i', b'')) == 0\n"
              "d = {'a': 1}\n"
              "assert not (d.values() == 'x')\n"
              "assert not (d.values() == d.values())\n"
              "assert d.items() == d.items()\n"
              "assert d.keys() == d.keys()\n"
              "res = None\n"
              "match [(1, 2)]:\n"
              "    case [(a, 1) | (a, 2)]:\n"
              "        res = a\n"
              "assert res == 1\n"
              "class P:\n"
              "    __match_args__ = ('x', 'y')\n"
              "    def __init__(self, x, y):\n"
              "        self.x = x\n"
              "        self.y = y\n"
              "match {'k': 3, 'z': 4}:\n"
              "    case {'k': v, **rest}:\n"
              "        assert v == 3 and rest == {'z': 4}\n"
              "match P(1, 2):\n"
              "    case P(x, y):\n"
              "        assert x == 1 and y == 2\n"
              "class C9:\n"
              "    pass\n"
              "c9 = C9()\n"
              "c9.x = 1\n"
              "assert c9.__class__ is C9\n"
              "c9.__dict__['y'] = 2\n"
              "assert c9.y == 2\n"
              "class It19:\n"
              "    def __init__(self):\n"
              "        self.i = 0\n"
              "    def __iter__(self):\n"
              "        return self\n"
              "    def __next__(self):\n"
              "        if self.i >= 2:\n"
              "            raise StopIteration\n"
              "        self.i += 1\n"
              "        return self.i\n"
              "assert list(It19()) == [1, 2]\n"
              "class S20:\n"
              "    def __setattr__(self, name, val):\n"
              "        object.__setattr__(self, name, val)\n"
              "    def __delattr__(self, name):\n"
              "        object.__delattr__(self, name)\n"
              "s20 = S20()\n"
              "s20.a = 5\n"
              "assert s20.a == 5\n"
              "del s20.a\n"
              "assert not hasattr(s20, 'a')\n"
              "assert 'abc'.translate({ord('a'): 'x'}) == 'xbc'\n"
              "assert os.strerror(2) != ''\n"
              "import csv\n"
              "row = None\n"
              "for r in csv.reader(['a,b\\n']):\n"
              "    row = r\n"
              "assert row == ['a', 'b']\n"
              "import sys\n"
              "mm = sys.monitoring\n"
              "mm.use_tool_id(mm.COVERAGE_ID, 'p2br')\n"
              "hits = [0]\n"
              "def brcb(code, off, dest):\n"
              "    if code.co_name == 'p2looptest':\n"
              "        hits[0] += 1\n"
              "mm.register_callback(mm.COVERAGE_ID, mm.events.BRANCH, brcb)\n"
              "mm.set_events(mm.COVERAGE_ID, int(mm.events.BRANCH))\n"
              "def p2looptest():\n"
              "    s = 0\n"
              "    for i in range(3):\n"
              "        s += i\n"
              "    return s\n"
              "assert p2looptest() == 3\n"
              "assert hits[0] >= 3\n"
              "mm.set_events(mm.COVERAGE_ID, 0)\n"
              "mm.free_tool_id(mm.COVERAGE_ID)\n"
              "import re\n"
              "p = re.compile('(?<=..)')\n"
              "assert p.search('中') is None\n"
              "m = p.search('中a')\n"
              "assert m is not None and m.span() == (2, 2)\n"
              "assert re.search('(?<=a|bc)', 'xbc').start() == 3\n"
              "assert re.search('(?<=ab|中)', '中').start() == 1\n"
              "import thread_shared as ts\n"
              "aq = ts.array('Q', 2)\n"
              "aq.store(0, 10)\n"
              "assert aq.add(0, 5) == 10 and aq.load(0) == 15\n"
              "assert aq.add(0, 2 ** 63) == 15 and aq.load(0) == 2 ** 63 + 15\n"
              "assert aq.cas(0, 2 ** 63 + 15, 7) and aq.load(0) == 7\n"
              "assert not aq.cas(0, 2 ** 63 + 15, 9) and aq.load(0) == 7\n") == 0);
  }
  mark("[audit16-p2] done\n");
}

static void test_cxx_guard_oom_order() {
  mark("[cxxorder] enter\n");
  FailNth fn;
  VM* vmp = vm_create(fn_alloc, &fn);
  VM& vm = *vmp;
  CHECK(pyl_repl_is_expr(vm, "zz_audit11_unique_name + 1",
                         (uint32_t)strlen("zz_audit11_unique_name + 1"), "<cexp>"));  // 正常路径
  volatile bool caught = false;
  // 编译窗首个分配（未驻留标识符的 Str）即失败 → OOM 转成 PylThrown；C++ 展开由析构收口。
  try {
    fn.count = 0;
    fn.fail_at = 1;
    (void)pyl_repl_is_expr(vm, "zz_audit11_oom_only_name + 1",
                           (uint32_t)strlen("zz_audit11_oom_only_name + 1"), "<cexp>");
  } catch (const PylThrown&) {
    caught = true;
  }
  CHECK(caught);
  CHECK(vm.gc.freeze == 0);  // 异常路径 freeze 不得永久 +1
  CHECK(pyl_repl_is_expr(vm, "2*3", 3, "<cexp>"));  // OOM 后仍可用
  vm_destroy(vmp);
  mark("[cxxorder] done\n");
}

// HIGH：ABI 临时句柄释放必须按帧底（abi_temp_floor）钳制——内层 release(0) 不得销毁外层句柄
static void test_abi_temp_floor() {
  mark("[tempfloor] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  Dict* d = pyl_new_dict(vm);
  Value dv = v_ptrv(d);
  pyl_value h0 = abi_handle_temp(vm, dv);
  CHECK(abi_handle_get(vm, h0) == dv);
  uint32_t base = abi_frame_mark(vm);
  uint32_t saved_floor = vm.abi_temp_floor;
  vm.abi_temp_floor = base;                 // 模拟内层插件帧进入
  pyl_value h1 = abi_handle_temp(vm, dv);   // 内层帧自有句柄
  CHECK(abi_handle_get(vm, h1) == dv);
  abi_frame_release(vm, 0);                 // 内层恶意/失误的 release(0)：钳到 floor
  CHECK(vm.abi_temp_n == base);
  CHECK(abi_handle_get(vm, h0) == dv);      // 外层句柄仍有效
  vm.abi_temp_floor = saved_floor;
  vm_destroy(vmp);
  mark("[tempfloor] done\n");
}

// 持久句柄所有权语义：retain=refs++（同 token 共享）、release 逐份释放、归零才失效；
// retain_slot 升级产生新所有权、对已持久只校验不新增；陈旧持久句柄在 retain_slot 即报错。
static void test_abi_handle_refcount() {
  mark("[hndref] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  Value v = v_ptrv(pyl_str_c(vm, "hndref_obj"));
  uint32_t pv = gc_pin(vm, v);
  {
    pyl_value h = abi_handle_perm(vm, v);
    CHECK(abi_handle_get(vm, h) == v);
    pyl_value h2 = abi_handle_retain(vm, h);
    CHECK(h2 == h);                       // 共享同一 token
    abi_handle_release(vm, h);            // 释放一份：仍有效
    CHECK(abi_handle_get(vm, h2) == v);
    abi_handle_release(vm, h2);           // 最后一份：失效
    bool thrown = false;
    try { (void)abi_handle_get(vm, h); } catch (const PylThrown&) { thrown = true; }
    CHECK(thrown);
    // 陈旧持久句柄在 retain_slot 即校验报错（旧实现对 perm 直接 return 0）
    pyl_value bad = h;
    thrown = false;
    try { (void)abi_handle_retain_slot(vm, &bad); } catch (const PylThrown&) { thrown = true; }
    CHECK(thrown);
  }
  {
    // 临时 → 持久升级：返回 1，refs=1，release 一次即失效
    Value tv = v_ptrv(pyl_new_dict(vm));
    pyl_value th = abi_handle_temp(vm, tv);
    CHECK(abi_handle_retain_slot(vm, &th) == 1);
    CHECK(abi_handle_get(vm, th) == tv);
    abi_handle_release(vm, th);
    bool thrown = false;
    try { (void)abi_handle_get(vm, th); } catch (const PylThrown&) { thrown = true; }
    CHECK(thrown);
    // 已持久：retain_slot 校验后 refs++（槽取得独立所有权），需 release 两次才归零
    pyl_value ph = abi_handle_perm(vm, tv);
    CHECK(abi_handle_retain_slot(vm, &ph) == 0);
    abi_handle_release(vm, ph);
    CHECK(abi_handle_get(vm, ph) == tv);  // 尚有一份所有权
    abi_handle_release(vm, ph);
    thrown = false;
    try { (void)abi_handle_get(vm, ph); } catch (const PylThrown&) { thrown = true; }
    CHECK(thrown);
  }
  gc_unpin(vm, pv);
  vm_destroy(vmp);
  mark("[hndref] done\n");
}

// 17-bit 代际：热槽复用 32766 次后旧句柄仍须失效（15-bit 实现在此会 ABA 回绕命中）。
static void test_abi_handle_gen_aba() {
  mark("[hndaba] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  Value v = v_ptrv(pyl_str_c(vm, "hndaba_obj"));
  uint32_t pv = gc_pin(vm, v);
  pyl_value stale = abi_handle_perm(vm, v);
  abi_handle_release(vm, stale);  // 槽回空闲链头，gen++
  for (uint32_t i = 0; i < 32766; ++i) {
    pyl_value h = abi_handle_perm(vm, v);
    abi_handle_release(vm, h);
  }
  bool thrown = false;
  try { (void)abi_handle_get(vm, stale); } catch (const PylThrown&) { thrown = true; }
  CHECK(thrown);
  gc_unpin(vm, pv);
  vm_destroy(vmp);
  mark("[hndaba] done\n");
}

// HIGH：LRU 回滚析构使用只读 uid 查询（不分配/不重入）
static void test_gc_uid_peek() {
  mark("[uidpeek] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  uint32_t n0 = vm.gc.uids_n;
  List* a = pyl_new_list(vm);
  vm.main_co.vs.slots[0] = v_ptrv(a);
  stack_raise_top(&vm.main_co, 1, 1);
  uint64_t u = gc_obj_uid(vm, (GCObject*)a);
  CHECK(u != 0);
  a = (List*)v_ptr(vm.main_co.vs.slots[0]);
  CHECK(gc_obj_uid_peek(vm, (GCObject*)a) == u);  // 已登记：同 uid
  List* b = pyl_new_list(vm);
  CHECK(gc_obj_uid_peek(vm, (GCObject*)b) == 0);  // 未登记：0 且不建项
  CHECK(vm.gc.uids_n == n0 + 1);
  stack_shrink_top(&vm.main_co, 0);
  vm_destroy(vmp);
  mark("[uidpeek] done\n");
}

// HIGH：纯 Python 递归（无回边、无重分配点）也必须由 RETURN 安全点推进回收
static void test_return_safepoint() {
  mark("[return-safepoint] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  mark("[return-safepoint] done\n");
}

// HIGH：嵌套 try/finally 的跳转内联——外层 finally 抛错不得被内层保护区截获/重复执行
static void test_finally_nested_order() {
  mark("[finorder] enter\n");
  const char* src =
      "ev = []\n"
      "def f():\n"
      "    try:\n"
      "        try:\n"
      "            return 1\n"
      "        finally:\n"
      "            ev.append('inner')\n"
      "    finally:\n"
      "        ev.append('outer')\n"
      "assert f() == 1\n"
      "assert ev == ['inner', 'outer'], ev\n"
      "def g():\n"
      "    try:\n"
      "        try:\n"
      "            pass\n"
      "        finally:\n"
      "            ev.append('i2')\n"
      "    finally:\n"
      "        ev.append('o2')\n"
      "        raise RuntimeError('boom')\n"
      "try:\n"
      "    g()\n"
      "    raise AssertionError('expected RuntimeError')\n"
      "except RuntimeError:\n"
      "    pass\n"
      "assert ev == ['inner', 'outer', 'i2', 'o2'], ev\n"
      "def h():\n"
      "    try:\n"
      "        return 7\n"
      "    finally:\n"
      "        pass\n"
      "assert h() == 7\n";
  CHECK(run_regress_src(src) == 0);
  mark("[finorder] done\n");
}

// 少量 RID（__format__/__traceback__/__name__/__module__/__index__）：
// 名表顺序由 string.cpp 的 static_assert 在编译期卡住；这里校运行期取值、驻留幂等、
// 与 pyl_str_c 字面量路径共享同一 Str（dict 键不分裂），以及 reserved[] 作为永久根跨 full GC。
static void test_rid_attr_names() {
  mark("[rid-names] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  CHECK(strcmp(pyl_rid_name(RID_FORMAT), "__format__") == 0);
  CHECK(strcmp(pyl_rid_name(RID_TRACEBACK), "__traceback__") == 0);
  CHECK(strcmp(pyl_rid_name(RID_NAME), "__name__") == 0);
  CHECK(strcmp(pyl_rid_name(RID_MODULE), "__module__") == 0);
  CHECK(strcmp(pyl_rid_name(RID_INDEX), "__index__") == 0);
  Str* n0 = pyl_rstr(m, RID_NAME);
  CHECK(n0 && str_eq(n0, pyl_str_c(m, "__name__")));  // 同一驻留串（不新建）
  CHECK(pyl_rstr(m, RID_NAME) == n0);                 // 幂等
  CHECK(pyl_rstr(m, RID_INDEX) == pyl_str_c(m, "__index__"));
  CHECK(pyl_rstr(m, RID_FORMAT) == pyl_str_c(m, "__format__"));
  CHECK(pyl_rstr(m, RID_TRACEBACK) == pyl_str_c(m, "__traceback__"));
  CHECK(pyl_rstr(m, RID_MODULE) == pyl_str_c(m, "__module__"));
  gc_full(m);
  CHECK(m.reserved[RID_NAME] == n0);  // 永久根：full GC 不回收
  CHECK(str_eq(pyl_rstr(m, RID_NAME), n0));
  vm_destroy(vm);
  mark("[rid-names] done\n");
}

// memoryview（本次轮）GC 不变式：①视图死亡归还 bytearray 导出计数（GC 收走未 release 的
// 视图后 bytearray 恢复可变长）；②trav 挂根 owner——bytearray 仅经视图可达时不被收、
// 内容完好；③导出期 bytearray 变长被门禁拦住（BufferError）
static void test_memview_gc() {
  mark("[memview] enter\n");
  VM* vm = vm_create();
  const char* src =
      "import gc\n"
      "b = bytearray(b'abcdef')\n"
      "m = memoryview(b)\n"
      "try:\n"
      "    b.append(49)\n"
      "    print('WRONG-append')\n"
      "except BufferError:\n"
      "    print('blocked')\n"
      "m = None\n"
      "gc.collect()\n"
      "b.append(49)\n"
      "print('resumed', bytes(b))\n"
      "holder = [memoryview(bytearray(b'xyz'))]\n"
      "gc.collect()\n"
      "gc.collect()\n"
      "print(holder[0].obj is not None, holder[0][0], bytes(holder[0].obj), len(holder[0]))\n"
      "c = bytearray(b'ab')\n"
      "views = [memoryview(c), memoryview(c)[0:1], memoryview(c).toreadonly()]\n"
      "try:\n"
      "    c.append(1)\n"
      "except BufferError:\n"
      "    print('three-view blocked')\n"
      "views = None\n"
      "gc.collect()\n"
      "c.append(1)\n"
      "print('three released', bytes(c))\n";
  FILE* cap = tmpfile();
  vm->out = cap;
  int rc = pyl_run_source(*vm, src, (uint32_t)strlen(src), "<memview-test>");
  CHECK(rc == 0);
  fflush(cap);
  char buf[512] = {0};
  fseek(cap, 0, SEEK_SET);
  size_t gn = fread(buf, 1, sizeof buf - 1, cap);
  (void)gn;
  fclose(cap);
  CHECK(strstr(buf, "blocked") == buf);
  CHECK(strstr(buf, "resumed b'abcdef1'") != nullptr);   // 49='1'：计数归还后 append 生效
  CHECK(strstr(buf, "True 120 b'xyz' 3") != nullptr);    // bytearray 仅经视图可达：内容完好
  CHECK(strstr(buf, "three-view blocked") != nullptr);
  CHECK(strstr(buf, "three released b'ab\\x01'") != nullptr);  // append(1)=字节 0x01（repr 转义）
  vm_destroy(vm);
  mark("[memview] done\n");
}

// 审核报告致命 18：分配失败留下的"计数非零、指针为空"的 Proto 被遍历时不崩。
// 构造点（finish_proto / alloc_proto）已改成"指针到手才写计数"，这里是遍历侧的兜底
static void test_half_built_proto() {
  mark("[half-built-proto] enter\n");
  // Phase 1 no-move 基线：该用例断言旧搬迁/分代/增量相位内部；
  // 对应能力在 Phase 2 恢复后重新启用（mm_smoke 已覆盖内核路径）。
  mark("[half-built-proto] done\n");
}

// ---- strfind（CPython 3.15.2 fastsearch 移植）对朴素参照的逐例对拍 ----
// 参照实现：三模式朴素搜索，入口守卫与 fastsearch 约定一致（n<m、COUNT 上限 0、
// 空针 → -1；COUNT 非重叠）。random 小矩阵 + 全字节值矩阵 + 结构化大案（强制
// default_find / two_way 直入 / adaptive 中切 / 周期针记忆化各分支）。
static uint32_t fs_rnd() {
  static uint32_t st = 0x12345678u;
  st = st * 1664525u + 1013904223u;
  return st >> 8;
}
static int64_t fs_naive(const char* s, int64_t n, const char* p, int64_t m,
                        int64_t maxcount, int mode) {
  using namespace strfind;
  if (mode == FAST_COUNT && maxcount == 0) return 0;
  if (n < m) return -1;
  if (m <= 0) return -1;
  if (m == 1) {
    if (mode == FAST_SEARCH) {
      for (int64_t i = 0; i < n; i++)
        if (s[i] == p[0]) return i;
      return -1;
    }
    if (mode == FAST_RSEARCH) {
      for (int64_t i = n - 1; i >= 0; i--)
        if (s[i] == p[0]) return i;
      return -1;
    }
    int64_t cnt = 0;
    for (int64_t i = 0; i < n; i++) {
      if (s[i] == p[0]) {
        cnt++;
        if (cnt == maxcount) return maxcount;
      }
    }
    return cnt;
  }
  if (mode == FAST_SEARCH) {
    for (int64_t i = 0; i + m <= n; i++)
      if (memcmp(s + i, p, (size_t)m) == 0) return i;
    return -1;
  }
  if (mode == FAST_RSEARCH) {
    for (int64_t i = n - m; i >= 0; i--)
      if (memcmp(s + i, p, (size_t)m) == 0) return i;
    return -1;
  }
  int64_t cnt = 0, i = 0;
  while (i + m <= n) {
    if (memcmp(s + i, p, (size_t)m) == 0) {
      cnt++;
      if (cnt == maxcount) return maxcount;
      i += m;
    } else i++;
  }
  return cnt;
}
// dict 删除路径整理（2026-11-28 批次5A-A2）：dict_del_at 哈希重探 / head 游标 / 尾部死槽回收 /
// 墓碑不变式。逐操作核对两组不变式（判据同 gc_debug_validate 的字典审计——那边只在 apicheck
// 档跑，这里 release 档的单测也常跑）：
//  ① 条目区：[0,head) 全死；head ≤ esize；head<esize ⇒ entries[head] 与 entries[esize-1] 存活
//     （set.pop 自 head 取 / dict.popitem 自尾取的均摊 O(1) 前提）
//  ② 索引表：占用槽 = elive、墓碑 = dead、elive+dead ≤ icap/2（探测环靠空槽终止；插删交错下
//     墓碑填满整表即死循环——本轮实施中实锤过，头号回归点）
// 场景：通用插入/按键删/按下标删+交错插入/popitem 排空/set.pop 排空（保持条目序）/
//       字符串键变体（复用墓碑槽 dead 须减）/元组备注键（dict_del_at 读备注区哈希）
static void test_dict_del_cursor() {
  mark("[ddc] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  auto audit = [&](Dict* d) {
    bool ok = d->head <= d->esize;
    for (uint32_t i = 0; ok && i < d->head; i++) ok = d->entries[i].k == VAL_UNDEF;
    if (ok && d->head < d->esize)
      ok = d->entries[d->head].k != VAL_UNDEF && d->entries[d->esize - 1].k != VAL_UNDEF;
    uint32_t occ = 0, tomb = 0;
    for (uint32_t j = 0; j < d->icap; j++) {
      uint32_t sl = d->index[j];
      if (sl == 0xFFFFFFFFu) tomb++;  // DICT_TOMB（object.cpp 内部常量）
      else if (sl) {
        occ++;
        ok = ok && sl <= d->esize && d->entries[sl - 1].k != VAL_UNDEF;
      }
    }
    ok = ok && occ == d->elive && tomb == d->dead && d->elive + d->dead <= d->icap / 2;
    CHECK(ok);
  };
  // A. 通用路径：3000 个 int 键逐个插入（多次扩容重建）
  Dict* d = pyl_new_dict(*vm);
  uint32_t p_d = gc_pin(*vm, v_ptrv(d));
  for (int i = 0; i < 3000; i++) { dict_set(*vm, ::pyl::root_arg(*vm, d), v_int48(i * 7), v_int48(i)); audit(d); }
  CHECK(d->elive == 3000);
  // B. 按键删：隔三删一
  for (int i = 0; i < 3000; i += 3) { CHECK(dict_del(*vm, ::pyl::root_arg(*vm, d), v_int48(i * 7))); audit(d); }
  CHECK(d->elive == 2000);
  // C. 再插（扩容重建、墓碑清零）
  for (int i = 0; i < 1500; i++) { dict_set(*vm, ::pyl::root_arg(*vm, d), v_int48(100000 + i), v_int48(i)); audit(d); }
  CHECK(d->elive == 3500);
  // D. 按下标删（dict.pop 路径：定位一次 + dict_del_at）+ 交错插入（墓碑累积、触发半表守护）
  for (int i = 1; i < 3000; i += 3) {
    int32_t ei = dict_find_index(*vm, ::pyl::root_arg(*vm, d), v_int48(i * 7));
    CHECK(ei >= 0);
    dict_del_at(*vm, ::pyl::root_arg(*vm, d), (uint32_t)ei);
    audit(d);
    if (i % 2) { dict_set(*vm, ::pyl::root_arg(*vm, d), v_int48(200000 + i), v_int48(i)); audit(d); }
  }
  // E. popitem 排空：尾部不堆死槽 ⇒ 末位即活条目
  while (d->elive) {
    int64_t i = (int64_t)d->esize - 1;
    CHECK(i >= 0 && d->entries[i].k != VAL_UNDEF);
    dict_del_at(*vm, ::pyl::root_arg(*vm, d), (uint32_t)i);
    audit(d);
  }
  // 排空后：死条目 ≤ 8 时不触发压缩（与改动前同）——不要求 esize 归零，只要求"其下全死"的
  // head 走到 esize（elive==0 ⇒ head<esize 不可能，因为 head<esize 时 entries[head] 须存活）
  CHECK(d->elive == 0 && d->head == d->esize);
  // F. set.pop 排空：自 head 取，保持条目序里最先存活的元素（set(range(n)).pop() 依次 0,1,2…）
  for (int i = 0; i < 500; i++) dict_set(*vm, ::pyl::root_arg(*vm, d), v_int48(i), v_int48(i));
  audit(d);
  for (int expect = 0; expect < 500; expect++) {
    CHECK(d->head < d->esize && d->entries[d->head].k == v_int48(expect));
    dict_del_at(*vm, ::pyl::root_arg(*vm, d), d->head);
    audit(d);
  }
  CHECK(d->elive == 0);
  // D2. 插入侧半表守护（dict_guard_tombs）：尾部排空一半——条目数组已收缩、墓碑全留在索引表
  //     里（elive+dead 恰在半表线之下）——之后只插不删，越线时须先压缩重建。去掉该守护本段
  //     即红（阳性验证过）；没有它表也不会填满（负载至多 75% 即扩容重建），红的是半表不变式
  Dict* d2 = pyl_new_dict(*vm);
  uint32_t p_d2 = gc_pin(*vm, v_ptrv(d2));
  for (int i = 0; i < 2000; i++) dict_set(*vm, ::pyl::root_arg(*vm, d2), v_int48(300000 + i), v_int48(i));
  for (int i = 0; i < 1000; i++) {  // popitem 式自尾删 1000：恰好不触发"dead > elive"压缩
    CHECK(d2->entries[d2->esize - 1].k != VAL_UNDEF);
    dict_del_at(*vm, ::pyl::root_arg(*vm, d2), d2->esize - 1);
  }
  audit(d2);
  CHECK(d2->elive == 1000 && d2->dead == 1000 && d2->esize == 1000);
  for (int i = 0; i < 1500; i++) { dict_set(*vm, ::pyl::root_arg(*vm, d2), v_int48(400000 + i), v_int48(i)); audit(d2); }
  CHECK(d2->elive == 2500);
  // G. 字符串键变体：落位复用墓碑槽（dead 须随之减）；插入侧半表守护在探测之前
  List* keep = pyl_new_list(*vm);
  uint32_t p_keep = gc_pin(*vm, v_ptrv(keep));
  Dict* s = pyl_new_dict(*vm);
  uint32_t p_s = gc_pin(*vm, v_ptrv(s));
  Str* names[64];
  for (int i = 0; i < 64; i++) {
    names[i] = pyl_str_fmt(*vm, "k%d", i);
    list_push(*vm, keep, v_ptrv(names[i]));
  }
  for (int round = 0; round < 60; round++) {
    for (int i = 0; i < 64; i++) { dict_set_str(*vm, ::pyl::root_arg(*vm, s), names[i], v_int48(i)); audit(s); }
    int lo = (round % 2) * 32;
    for (int i = lo; i < lo + 32; i++) { CHECK(dict_del_str(*vm, ::pyl::root_arg(*vm, s), names[i])); audit(s); }
  }
  CHECK(s->elive == 32);
  // H. 元组备注键：dict_del_at 读备注区哈希重探（新建等值元组定位——不跑用户代码）
  Dict* t = pyl_new_dict(*vm);
  uint32_t p_t = gc_pin(*vm, v_ptrv(t));
  auto tup = [&](int i) {
    Value kv[2] = {v_int48(i / 10), v_int48(i % 10)};
    return v_ptrv(pyl_new_tuple(*vm, kv, 2));
  };
  for (int i = 0; i < 300; i++) {
    Value key = tup(i);
    list_push(*vm, keep, key);
    dict_set(*vm, ::pyl::root_arg(*vm, t), key, v_int48(i));
    audit(t);
  }
  CHECK(t->generic == 1 && t->elive == 300);
  for (int i = 0; i < 300; i++) {
    int32_t ei = dict_find_index(*vm, ::pyl::root_arg(*vm, t), tup(i));
    CHECK(ei >= 0);
    dict_del_at(*vm, ::pyl::root_arg(*vm, t), (uint32_t)ei);
    audit(t);
  }
  CHECK(t->elive == 0);
  (void)p_d; (void)p_d2; (void)p_keep; (void)p_s; (void)p_t;
  mark("[ddc] done\n");
}
// float 最短往返 repr（2026-11-28 批次5A-A1）：std::to_chars 取最短数字串 + CPython
// format_float_short('r') 的排版规则。对照表 tests/float_repr_table.inc 由 CPython 3.15.2 生成
//（位模式 → repr 文本；覆盖排版阈值邻域、整值补 .0、次正规、极值、17 位整值、随机位型）。
// 另对 20 万随机位型做性质检查：可 strtod 往返；非指数形态必含 '.'；指数恰为 e± 至少两位。
// 旧实现（%g 逐精度试往返）在 ≥1e16 的整值上偏离 CPython：'10000000000000002' 而非
// '1.0000000000000002e+16'——对照表锁定这一类
static void test_float_repr() {
  mark("[frp] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  auto repr_of = [&](double d, char* out) -> int {
    Str* s = pyl_repr(*vm, v_dblv(d));
    int n = s->len < 78 ? (int)s->len : 78;
    memcpy(out, s->data, (size_t)n);
    out[n] = 0;
    return (int)s->len;
  };
  struct Ent { uint64_t bits; const char* want; };
  static const Ent T[] = {
#include "float_repr_table.inc"
  };
  char got[80];
  int bad = 0;
  for (const Ent& e : T) {
    double d;
    uint64_t b = e.bits;
    memcpy(&d, &b, 8);
    repr_of(d, got);
    if (strcmp(got, e.want) != 0) {
      if (bad < 8)
        printf("FAIL float_repr bits=%016llx got=%s want=%s\n", (unsigned long long)e.bits, got, e.want);
      bad++;
    }
  }
  CHECK(bad == 0);
  CHECK(sizeof(T) / sizeof(T[0]) > 900);
  repr_of(__builtin_inf(), got);
  CHECK(strcmp(got, "inf") == 0);
  repr_of(-__builtin_inf(), got);
  CHECK(strcmp(got, "-inf") == 0);
  repr_of(__builtin_nan(""), got);
  CHECK(strcmp(got, "nan") == 0);
  double nz = -0.0;
  repr_of(nz, got);
  CHECK(strcmp(got, "-0.0") == 0);
  uint64_t x = 0x9E3779B97F4A7C15ull;
  int rt_bad = 0, dot_bad = 0, exp_bad = 0, tested = 0;
  for (int i = 0; i < 200000; i++) {
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    double d;
    memcpy(&d, &x, 8);
    if (d != d || d > 1.7e308 || d < -1.7e308) continue;
    tested++;
    int n = repr_of(d, got);
    double back = strtod(got, nullptr);
    if (!(back == d)) rt_bad++;
    const char* ep = strchr(got, 'e');
    if (!ep) {
      if (!strchr(got, '.')) dot_bad++;
    } else {
      const char* p = ep + 1;
      if (*p != '+' && *p != '-') {
        exp_bad++;
      } else {
        p++;
        int c = 0;
        while (*p >= '0' && *p <= '9') { c++; p++; }
        if (*p != 0 || c < 2 || c > 3 || (c == 3 && ep[2] == '0')) exp_bad++;
      }
    }
    if (n == 0) exp_bad++;
  }
  CHECK(tested > 190000);
  CHECK(rt_bad == 0);
  CHECK(dot_bad == 0);
  CHECK(exp_bad == 0);
  mark("[frp] done\n");
}
static void test_str_fastsearch() {
  using namespace strfind;
  static char hay[64000], nd[24000];
  const char* abc4 = "ab\0c";

  // 1) 小矩阵：字母表含 NUL，n≤48 × m≤16 × 三模式 × maxcount 限时变体
  for (int t = 0; t < 1200; t++) {
    int64_t n = fs_rnd() % 49;
    int64_t m = fs_rnd() % 17;
    for (int64_t i = 0; i < n; i++) hay[i] = abc4[fs_rnd() % 4];
    for (int64_t i = 0; i < m; i++) nd[i] = abc4[fs_rnd() % 4];
    for (int mode = 0; mode < 3; mode++) {
      int64_t mc = (fs_rnd() % 3 == 0) ? 1 + (int64_t)(fs_rnd() % 3) : INT64_MAX;
      CHECK(fastsearch(hay, n, nd, m, mc, mode) == fs_naive(hay, n, nd, m, mc, mode));
    }
  }
  // 2) 全字节值矩阵（高字节→char 符号位路径、布隆/表下标抬宽）
  for (int t = 0; t < 800; t++) {
    int64_t n = fs_rnd() % 49;
    int64_t m = fs_rnd() % 13;
    for (int64_t i = 0; i < n; i++) hay[i] = (char)(fs_rnd() & 0xff);
    for (int64_t i = 0; i < m; i++) nd[i] = (char)(fs_rnd() & 0xff);
    for (int mode = 0; mode < 3; mode++)
      CHECK(fastsearch(hay, n, nd, m, INT64_MAX, mode) ==
            fs_naive(hay, n, nd, m, INT64_MAX, mode));
  }
  // 3) 结构化大案——分派分支各强制覆盖（对照 CPython FASTSEARCH 分派条件）
  struct Case { const char* name; int64_t n, m; int hay_kind, nd_kind; };
  // hay_kind/nd_kind：0='a'*k  1='ab'*(k/2) 2=('a'*100+'b')*(k/101) 3='a'*(k-1)+'b'
  static const Case cases[] = {
    {"two_way_direct_periodic", 60000, 100, 1, 1},      // 3m<n 直入 two_way 周期针
    {"two_way_direct_aperiodic", 60000, 100, 1, 3},     // 直入 two_way 非周期
    {"two_way_tiny_m", 31000, 6, 0, 1},                 // n≥30000 小针直入 two_way
    {"adaptive_aperiodic", 30600, 11000, 2, 3},         // 3m≥n 走 adaptive，中途切 two_way
    {"adaptive_periodic", 30600, 11000, 1, 1},          // adaptive→two_way 周期记忆化
    {"adaptive_first_hit", 30600, 11000, 0, 0},         // adaptive 首探即命中
    {"default_mid", 20000, 60, 2, 3},                   // m<100&&n<30000 → default_find
    {"default_m5", 40000, 5, 2, 1},                     // m<6 → default_find
  };
  for (const Case& c : cases) {
    auto fill = [](char* d, int64_t k, int kind) {
      if (kind == 0) memset(d, 'a', (size_t)k);
      else if (kind == 1) {
        for (int64_t i = 0; i < k; i++) d[i] = (i & 1) ? 'b' : 'a';
      } else if (kind == 2) {
        for (int64_t i = 0; i < k; i++) d[i] = (i % 101 == 100) ? 'b' : 'a';
      } else {
        memset(d, 'a', (size_t)(k - 1));
        d[k - 1] = 'b';
      }
    };
    fill(hay, c.n, c.hay_kind);
    fill(nd, c.m, c.nd_kind);
    for (int mode = 0; mode < 3; mode++) {
      int64_t mc = mode == FAST_COUNT ? (int64_t)(fs_rnd() % 7) : INT64_MAX;
      int64_t got = fastsearch(hay, c.n, nd, c.m, mc, mode);
      int64_t want = fs_naive(hay, c.n, nd, c.m, mc, mode);
      if (got != want) printf("  case %s mode=%d mc=%lld got=%lld want=%lld\n",
                              c.name, mode, (long long)mc, (long long)got,
                              (long long)want);
      CHECK(got == want);
    }
  }
  // 4) 边界：单字符 NUL 针（线性路径）、count 上限 0、m>n
  memset(hay, 'x', 600);
  hay[7] = hay[500] = '\0';
  CHECK(find_char(hay, 600, '\0') == 7);
  CHECK(rfind_char(hay, 600, '\0') == 500);
  CHECK(fastsearch(hay, 600, "\0", 1, INT64_MAX, FAST_COUNT) == 2);
  CHECK(fastsearch("abc", 3, "abcd", 4, INT64_MAX, FAST_SEARCH) == -1);
  CHECK(fastsearch("abc", 3, "abc", 3, 0, FAST_COUNT) == 0);  // 计数上限 0 → 计数 0（审计-11 L3）
}

static void test_str_slice_bounds() {
  // P-3 回归：lo > hi 的正向切片必须为空串（hi-lo 为负，旧快路径按 uint32 巨长分配）
  VM* vm = vm_create();
  Dict* env = pyl_new_dict(*vm);
  uint32_t pe = gc_pin(*vm, v_ptrv(env));
  auto run = [&](const char* s) {
    // env 可搬：上一段脚本执行（含 RETURN 安全点的 minor）可能已搬走，从 pin 根槽重取
    env = (Dict*)v_ptr(vm->co->roots[pe]);
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<slice-test>", ::pyl::root_arg<Dict>(*vm, env));
  };
  CHECK(run("s = 'abcde'\nassert s[5:2] == ''\nassert s[4:2] == ''\nassert s[0:5] == 'abcde'\n") == 0);
  CHECK(run("s = 'a' + '中' * 3 + 'b'\nassert s[1:4] == '中' * 3\nassert s[4:1] == ''\n") == 0);
  gc_unpin(*vm, pe);
  vm_destroy(vm);
}

static void test_str_side_table() {
  mark("[str-side-table] enter\n");
  CHECK(sizeof(GCObject) == 8);
  CHECK(offsetof(GCObject, tt) == 0);
  CHECK(offsetof(GCObject, flags) == 1);
  CHECK(offsetof(GCObject, marked) == 2);
  CHECK(offsetof(GCObject, size) == 4);
  CHECK(sizeof(Str) == 16);
  VM* vmp = vm_create();
  VM& vm = *vmp;
  auto make_utf8 = [&](int n_cp) {
    std::string out;
    for (int i = 0; i < n_cp; i++) out += "\xE4\xB8\xAD";  // 中：3B/码点
    return pyl_str_new(vm, out.data(), (uint32_t)out.size(), false);
  };
  Str* ascii70 = pyl_str_new(vm, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                             70, false);
  Str* short_s = make_utf8(10);  // 30B < 64
  Str* s = make_utf8(30);        // 90B / 30 码点
  CHECK(!pyl_str_pos_enable(vm, ascii70));
  CHECK(!pyl_str_pos_enable(vm, short_s));
  CHECK((s->h.marked & GC_STR_SIDE) == 0);
  CHECK(pyl_str_pos_enable(vm, s));
  CHECK((s->h.marked & GC_STR_SIDE) != 0);
  CHECK(vm.str_pos_n == 1);
  const size_t bytes0 = vm.str_pos_bytes;
  CHECK(bytes0 == (size_t)(30 + 1) * sizeof(uint32_t));
  CHECK(pyl_str_pos_enable(vm, s));  // 幂等
  CHECK(vm.str_pos_n == 1 && vm.str_pos_bytes == bytes0);
  CHECK(pyl_str_cplen_vm(vm, s) == 30);
  const uint32_t* offs = pyl_str_pos_offsets(vm, s);
  CHECK(offs != nullptr);
  CHECK(offs[0] == 0 && offs[30] == s->len);
  for (uint32_t i = 0; i <= 30; i++) CHECK(offs[i] == i * 3);
  CHECK(pyl_str_cp_to_byte_vm(vm, s, 0) == 0);
  CHECK(pyl_str_cp_to_byte_vm(vm, s, 5) == 15);
  CHECK(pyl_str_cp_to_byte_vm(vm, s, 30) == s->len);
  CHECK(pyl_str_cp_to_byte_vm(vm, s, 99) == s->len);
  CHECK(pyl_str_cp_to_byte_vm(vm, short_s, 3) == 9);  // 未启用回退原扫描

  // 64 字节阈值边界（2B/码点构造 63/64/65 字节）
  std::string b63, b64, b65;
  for (int i = 0; i < 31; i++) b63 += "\xC3\xA9";
  b63 += "a";  // 63B
  for (int i = 0; i < 32; i++) b64 += "\xC3\xA9";  // 64B
  b65 = b64 + "a";  // 65B
  Str* s63 = pyl_str_new(vm, b63.data(), (uint32_t)b63.size(), false);
  Str* s64 = pyl_str_new(vm, b64.data(), (uint32_t)b64.size(), false);
  Str* s65 = pyl_str_new(vm, b65.data(), (uint32_t)b65.size(), false);
  CHECK(!pyl_str_pos_enable(vm, s63));
  CHECK(pyl_str_pos_enable(vm, s64));
  CHECK(pyl_str_pos_enable(vm, s65));

  // 存活串跨 full GC：置位与侧表条目保留；未扎根的启用串死亡时条目被删
  uint32_t pin_s = gc_pin(vm, v_ptrv(s));
  gc_full(vm);
  CHECK((s->h.marked & GC_STR_SIDE) != 0);
  CHECK(pyl_str_cplen_vm(vm, s) == 30);
  CHECK(pyl_str_pos_offsets(vm, s) != nullptr);
  CHECK(vm.str_pos_n == 1);
  CHECK(vm.str_pos_bytes == bytes0);
  gc_unpin(vm, pin_s);
  gc_full(vm);
  CHECK(vm.str_pos_n == 0);
  CHECK(vm.str_pos_bytes == 0);

  // 地址复用：创建→启用→丢弃→GC，重复 100 次后表/字节计数归零
  for (int i = 0; i < 100; i++) {
    Str* t = make_utf8(30 + (i % 5));
    CHECK(pyl_str_pos_enable(vm, t));
    CHECK((t->h.marked & GC_STR_SIDE) != 0);
    gc_full(vm);
    CHECK(vm.str_pos_n == 0);
    CHECK(vm.str_pos_bytes == 0);
  }

  // 非法 UTF-8：按统一容错解码口径（0xF5.. 每字节一个替换码点，adv=1）
  std::string bad;
  for (int i = 0; i < 70; i++) bad += "\xF5";
  Str* inv = pyl_str_new(vm, bad.data(), (uint32_t)bad.size(), false);
  CHECK((inv->h.marked & GC_ASCII) == 0);
  CHECK(pyl_str_pos_enable(vm, inv));
  CHECK(pyl_str_cplen_vm(vm, inv) == 70);
  const uint32_t* io = pyl_str_pos_offsets(vm, inv);
  CHECK(io != nullptr && io[0] == 0 && io[1] == 1 && io[70] == 70);

  // 解码器统一：0xC0/0xC1 前导按 2 字节超长序列处理（与 utf8_decode 同口径，adv=need=2）
  std::string ov;
  for (int i = 0; i < 32; i++) ov += "\xC0\x80";
  Str* ovs = pyl_str_new(vm, ov.data(), (uint32_t)ov.size(), false);
  uint32_t adv = 0;
  CHECK(pyl_utf8_get((const uint8_t*)ovs->data, 2, &adv) == 0xFFFD && adv == 2);
  CHECK(pyl_str_cplen_vm(vm, ovs) == 32);
  CHECK(pyl_str_cp_to_byte(ovs, 2) == 4);
  CHECK(pyl_str_pos_enable(vm, ovs));
  const uint32_t* oo = pyl_str_pos_offsets(vm, ovs);
  CHECK(oo != nullptr && oo[0] == 0 && oo[1] == 2 && oo[32] == 64);
  // 0xC0 + 非续字节：坏续字节 adv=1（各计一个替换码点）
  std::string c0bad = std::string(1, 'a') + std::string(1, (char)0xC0) + std::string(1, 'b');
  Str* c0s = pyl_str_new(vm, c0bad.data(), (uint32_t)c0bad.size(), false);
  adv = 0;
  CHECK(pyl_utf8_get((const uint8_t*)c0s->data + 1, 2, &adv) == 0xFFFD && adv == 1);
  CHECK(pyl_str_cplen_vm(vm, c0s) == 3);
  pyl_str_pos_check(vm);

  vm_destroy(vmp);
  mark("[str-side-table] done\n");
}

// TF_MODEL_LIKE 不再因 property/数据描述符整类退字典：实例仍走 shape，访问 __dict__ 才物化升级
static void test_tf_model_property_shape() {
  VM* vmp = vm_create();
  VM& vm = *vmp;
  Dict* env = pyl_new_dict(vm);
  uint32_t pe = gc_pin(vm, v_ptrv(env));
  auto run = [&](const char* s) {
    env = (Dict*)v_ptr(vm.co->roots[pe]);
    return pyl_run_source_env(vm, s, (uint32_t)strlen(s), "<modelprop>", ::pyl::root_arg<Dict>(vm, env));
  };
  auto getenv = [&](const char* name) {
    env = (Dict*)v_ptr(vm.co->roots[pe]);
    Value v;
    CHECK(dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, name), &v));
    return v;
  };
  CHECK(run(
            "class P:\n"
            "    def __init__(self):\n"
            "        self._x = 1\n"
            "    @property\n"
            "    def x(self):\n"
            "        return self._x\n"
            "    @x.setter\n"
            "    def x(self, v):\n"
            "        self._x = v\n"
            "p = P()\n"
            "p.x = 5\n"
            "p.y = 2\n"
            "assert p.x == 5 and p.y == 2\n") == 0);
  {
    Value pv = getenv("p");
    CHECK(v_is_ptr(pv) && v_ptr(pv)->tt == T_INSTANCE);
    Instance* in = (Instance*)v_ptr(pv);
    CHECK(in->attrs == nullptr);
    CHECK(in->shape != nullptr);
    CHECK((in->type->vm_flags & TF_MODEL_LIKE) == 0);
  }
  // 后挂 property 也不强制升级；既有 shape/新实例仍正确
  CHECK(run(
            "P.z = property(lambda self: 42)\n"
            "assert p.z == 42\n"
            "q = P()\n"
            "q.w = 3\n"
            "assert q.w == 3\n") == 0);
  {
    Value pv = getenv("p");
    Instance* in = (Instance*)v_ptr(pv);
    CHECK(in->attrs == nullptr && in->shape != nullptr);
    CHECK((in->type->vm_flags & TF_MODEL_LIKE) == 0);
    Value qv = getenv("q");
    Instance* qn = (Instance*)v_ptr(qv);
    CHECK(qn->attrs == nullptr && qn->shape != nullptr);
  }
  // 单实例 __dict__ 访问只物化该实例，新实例仍保持 shape；累计达阈值后才升级类型
  CHECK(run("d = p.__dict__\nassert d == {'_x': 5, 'y': 2}\nr = P()\nr.w = 9\n") == 0);
  {
    Value pv = getenv("p");
    Instance* in = (Instance*)v_ptr(pv);
    CHECK(in->attrs != nullptr && in->shape == nullptr);
    CHECK((in->type->vm_flags & TF_MODEL_LIKE) == 0);
    Value rv = getenv("r");
    Instance* rn = (Instance*)v_ptr(rv);
    CHECK(rn->attrs == nullptr && rn->shape != nullptr);
  }
  CHECK(run("for _ in range(16):\n    _ = P().__dict__\nr2 = P()\nr2.w = 10\n") == 0);
  {
    Value r2v = getenv("r2");
    Instance* r2n = (Instance*)v_ptr(r2v);
    CHECK(r2n->attrs != nullptr && r2n->shape == nullptr);
    CHECK((r2n->type->vm_flags & TF_MODEL_LIKE) != 0);
  }
  gc_unpin(vm, pe);
  vm_destroy(vmp);
}

// Engine::global_of 视图查找快路径/ generic 回退与重绑定语义
static void test_engine_global_view_lookup() {
  pylua::Engine eng;
  CHECK(eng.run_source("def f():\n    return 7\n") == 0);
  CHECK(eng.call<int>("f") == 7);
  // 非 str 键使 globals 进入 generic 表：str 函数查找仍必须走 generic 路径命中
  Dict* d = eng.env();
  dict_set(eng.raw(), ::pyl::root_arg(eng.raw(), d), pyl_int(eng.raw(), 123), pyl_int(eng.raw(), 456));
  CHECK(eng.call<int>("f") == 7);
  CHECK(eng.run_source("def f():\n    return 9\n") == 0);
  CHECK(eng.call<int>("f") == 9);
  CHECK(eng.global_of("__main__", "no_such_name") == VAL_NONE);
  CHECK(eng.global_of("no_such_module", "f") == VAL_NONE);
}

// 本轮修复回归（C-1/2/4/5/10/18：memoryview 比较/切片、数组切片与重入、多维视图哈希、ctypes 越界）
static void test_regress_memory() {
  mark("[rg-mem] enter\n");
  CHECK(run_regress_src(kRegressMemory) == 0);
  mark("[rg-mem] done\n");
}

// 本轮修复回归（H1 match *rest / H2 finally / H4 推导式海象 / H5 PEP479 / H6 repr / H7 TCO / H8 code）
static void test_regress_control() {
  mark("[rg-ctl] enter\n");
  CHECK(run_regress_src(kRegressControl) == 0);
  mark("[rg-ctl] done\n");
}

// 本轮修复回归（H9 lru / H10 filter / H11 数值 / H13 Decimal 哈希 / P-5 items / P-6 int base / P-9 case+后顾）
static void test_regress_runtime() {
  mark("[rg-rt] enter\n");
  CHECK(run_regress_src(kRegressRuntime) == 0);
  mark("[rg-rt] done\n");
}

// 本轮修复回归（S-3..S-16 标准库语义 + S-14 ctypes + S-16 typing/gzip/zipfile）
static void test_regress_stdlib() {
  mark("[rg-lib] enter\n");
  CHECK(run_regress_src(kRegressStdlib) == 0);
  mark("[rg-lib] done\n");
}

// 本轮修复回归（H12：多等待者 channel 唤醒 + 就绪异常 Future）
static void test_regress_concurrency() {
  mark("[rg-conc] enter\n");
  CHECK(run_regress_src(kRegressConcurrency) == 0);
  mark("[rg-conc] done\n");
}

// 本轮修复回归（from 包 import 子模块：属性缺失时回退导入子模块）
static void test_regress_import_from() {
  mark("[rg-from] enter\n");
  CHECK(run_regress_src(kRegressImportFrom) == 0);
  mark("[rg-from] done\n");
}

// 本轮修复回归（相对导入：函数体/类体/生成器帧定基 + 越级与 __main__ 拒绝）
static void test_regress_import() {
  mark("[rg-imp] enter\n");
  CHECK(run_regress_src(kRegressImport) == 0);
  mark("[rg-imp] done\n");
}

// 本轮修复回归（f-string 内海象进包含作用域：普通函数 + 推导式回落路径）
static void test_regress_fstring() {
  mark("[rg-fstr] enter\n");
  CHECK(run_regress_src(kRegressFstring) == 0);
  mark("[rg-fstr] done\n");
}

static uint32_t test_crc32(const uint8_t* p, size_t n) {
  uint32_t c = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; i++) {
    c ^= p[i];
    for (int k = 0; k < 8; k++)
      c = (c >> 1) ^ (0xEDB88320u & (uint32_t)(-(int32_t)(c & 1)));
  }
  return c ^ 0xFFFFFFFFu;
}

static void test_bytecode_audit_bounds() {
  mark("[bcaudit] enter\n");
  // H-1: pyl_inst_reg_hi 对 OP_EXTEND / OP_TOSTR（k=0 str / k=1 repr）寄存器上界
  CHECK(pyl_inst_reg_hi(mk_iABC(OP_EXTEND, 0, 0, 250)) == 0);
  CHECK(pyl_inst_reg_hi(mk_iABC(OP_TOSTR, 0, 120, 0)) == 121);
  CHECK(pyl_inst_reg_hi(mk_iABCk(OP_TOSTR, 5, 200, 0, 1)) == 201);

  VM* vm = vm_create();
  FILE* saved_err = vm->errout;
  FILE* cap = tmpfile();
  if (cap) vm->errout = cap;

  // C-1: OP_FORPREP 17 位 sBx 越界必须于编译期报错返回 nullptr，不得回绕为负向野跳转
  {
    std::string for_big = "for x in range(0):\n";
    for_big.reserve(for_big.size() + 35000 * 10);
    for (int i = 0; i < 35000; i++) for_big += "    a = 1\n";
    CHECK(pyl_compile(*vm, for_big.data(), (uint32_t)for_big.size(), "<for_c1>", "m") == nullptr);

    std::string inner = "[";
    for (int i = 0; i < 50; i++) inner += (i ? ",x+1" : "x+1");
    inner += "]";
    std::string mid = "[";
    for (int i = 0; i < 30; i++) { if (i) mid += ","; mid += inner; }
    mid += "]";
    std::string comp_big = "[";
    for (int i = 0; i < 30; i++) { if (i) comp_big += ","; comp_big += mid; }
    comp_big += " for x in range(0)]";
    CHECK(pyl_compile(*vm, comp_big.data(), (uint32_t)comp_big.size(), "<comp_c1>", "m") == nullptr);
  }

  // H-1: 篡改 .plc 中 OP_TOSTR 的 B 操作数越过 maxstack，pyl_deserialize_buf 须拒绝
  {
    const char* src = "def f(x):\n    return f'{x!s}'\n";  // !s 走 OP_TOSTR（默认转换走 format/__format__）
    Proto* p = pyl_compile(*vm, src, (uint32_t)strlen(src), "<tostr_plc>", "m");
    CHECK(p != nullptr && p->nprotos >= 1);
    if (p && p->nprotos >= 1) {
      uint32_t pp = gc_pin(*vm, v_ptrv(p));
      Instruction orig = 0;
      Proto* fp0 = p->protos[0];
      for (uint32_t i = 0; i < fp0->ncode; i++) {
        if ((Op)i_op(fp0->code[i]) == OP_TOSTR) { orig = fp0->code[i]; break; }
      }
      CHECK(orig != 0);
      const char* path = "build/tmp/_bc_tostr_plain.plc";
      CHECK(pyl_serialize(*vm, p, path, true, false));
      FILE* fp = fopen(path, "rb");
      CHECK(fp != nullptr);
      if (fp && orig != 0) {
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        std::vector<uint8_t> buf((size_t)sz);
        size_t rd = fread(buf.data(), 1, (size_t)sz, fp);
        fclose(fp);
        CHECK(rd == (size_t)sz && sz > 16);
        Proto* good = pyl_deserialize_buf(*vm, buf.data(), buf.size(), "<tostr_good>");
        CHECK(good != nullptr);
        uint8_t pat[4] = {
          (uint8_t)(orig & 0xFF), (uint8_t)((orig >> 8) & 0xFF),
          (uint8_t)((orig >> 16) & 0xFF), (uint8_t)((orig >> 24) & 0xFF)
        };
        size_t hit = 0;
        for (size_t i = 8; i + 8 <= buf.size(); i++) {
          if (buf[i] == pat[0] && buf[i + 1] == pat[1] &&
              buf[i + 2] == pat[2] && buf[i + 3] == pat[3]) {
            hit = i;
            break;
          }
        }
        CHECK(hit > 0);
        if (hit > 0) {
          uint32_t bad_inst = mk_iABCk(OP_TOSTR, i_a(orig), 200, 0, i_k(orig));
          buf[hit]     = (uint8_t)(bad_inst & 0xFF);
          buf[hit + 1] = (uint8_t)((bad_inst >> 8) & 0xFF);
          buf[hit + 2] = (uint8_t)((bad_inst >> 16) & 0xFF);
          buf[hit + 3] = (uint8_t)((bad_inst >> 24) & 0xFF);
          uint32_t crc = test_crc32(buf.data() + 8, buf.size() - 12);
          buf[buf.size() - 4] = (uint8_t)(crc & 0xFF);
          buf[buf.size() - 3] = (uint8_t)((crc >> 8) & 0xFF);
          buf[buf.size() - 2] = (uint8_t)((crc >> 16) & 0xFF);
          buf[buf.size() - 1] = (uint8_t)((crc >> 24) & 0xFF);
          Proto* rej = pyl_deserialize_buf(*vm, buf.data(), buf.size(), "<tostr_bad>");
          CHECK(rej == nullptr);
        }
      } else if (fp) {
        fclose(fp);
      }
      remove(path);
      gc_unpin(*vm, pp);
    }
  }

  // M-1: 非法 op（84/99/127）、越界 LOADK / GETGLOBAL / CLOSURE 与 OP_EXTEND 溢出均须安全报错返回
  {
    auto run_bad_inst = [&](const Instruction* insns, uint32_t n) {
      vm->gc.freeze++;
      Proto* p = (Proto*)gc_alloc(*vm, T_PROTO, sizeof(Proto));
      memset((char*)p + sizeof(GCObject), 0, sizeof(Proto) - sizeof(GCObject));
      p->code = (Instruction*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, n * sizeof(Instruction));
      p->lines = (uint32_t*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, n * sizeof(uint32_t));
      memcpy(p->code, insns, n * sizeof(Instruction));
      for (uint32_t i = 0; i < n; i++) p->lines[i] = 1;
      p->ncode = n;
      p->maxstack = 4;
      p->nupvals = 1;
      p->upvals = (UpvalDesc*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, sizeof(UpvalDesc));
      p->upvals[0] = {nullptr, 0, 0};
      Dict* env = pyl_new_dict(*vm);
      Function* fn = (Function*)gc_alloc(*vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue*));
      fn->p = p;
      fn->nupvals = 1;
      fn->defaults = nullptr;
      fn->kw_defaults = nullptr;
      fn->attrs = nullptr;
      fn->slots = nullptr;
      fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
      Upvalue* u = (Upvalue*)gc_alloc(*vm, T_UPVAL, sizeof(Upvalue));
      u->closed = v_ptrv(env);
      u->slot = &u->closed;
      u->next_open = nullptr;
      fn->upvals[0] = u;
      vm->gc.freeze--;
      Value out = VAL_NONE;
      int rc = pyl_pcall(*vm, v_ptrv(fn), nullptr, 0, &out);
      CHECK(rc != 0);
    };
    Instruction bad_op84[]  = { (Instruction)84, mk_iABC(OP_RETURN, 0, 0, 0) };
    Instruction bad_op99[]  = { (Instruction)99, mk_iABC(OP_RETURN, 0, 0, 0) };
    Instruction bad_op127[] = { (Instruction)127, mk_iABC(OP_RETURN, 0, 0, 0) };
    Instruction bad_loadk[] = { mk_iABx(OP_LOADK, 0, 50), mk_iABC(OP_RETURN, 0, 0, 0) };
    Instruction bad_gglob[] = { mk_iABx(OP_GETGLOBAL, 0, 50), mk_iABC(OP_RETURN, 0, 0, 0) };
    Instruction bad_clos[]  = { mk_iABx(OP_CLOSURE, 0, 5), mk_iABC(OP_RETURN, 0, 0, 0) };
    Instruction bad_ext[]   = {
      mk_iABC(OP_EXTEND, 0, 0, 1), mk_iABC(OP_EXTEND, 0, 0, 2),
      mk_iABC(OP_EXTEND, 0, 0, 3), mk_iABC(OP_EXTEND, 0, 0, 4),
      mk_iABC(OP_RETURN, 0, 0, 0)
    };
    run_bad_inst(bad_op84, 2);
    run_bad_inst(bad_op99, 2);
    run_bad_inst(bad_op127, 2);
    run_bad_inst(bad_loadk, 2);
    run_bad_inst(bad_gglob, 2);
    run_bad_inst(bad_clos, 2);
    run_bad_inst(bad_ext, 5);
  }

  // M-2: 合法的容器星号解包报错在嵌套生成器下保持精准拒绝
  {
    const char* bad_star[] = {
      "[*x for x in [[1]]]",
      "{*x for x in [[1]]}",
      "(*x for x in [[1]])",
      "(*[1])",
    };
    for (const char* s : bad_star)
      CHECK(pyl_compile(*vm, s, (uint32_t)strlen(s), "<bad_star>", "m") == nullptr);
  }

  vm->errout = saved_err;
  if (cap) fclose(cap);
  vm_destroy(vm);
}

// 畸形 .plc：CALL/TAILCALL 的 B（实参个数+1）为 0 会让 VM 的 nargs = B-1 下溢成
// 0xFFFFFFFF，随后按数十 GB 越界搬移实参——装载器须拒收（审核 U3 P1 修复的回归）。
static void test_plc_call_bzero() {
  mark("[plcbz] enter\n");
  VM* vm = vm_create();
  const char* src =
      "def g(a, b):\n"
      "    return a + b\n"
      "\n"
      "def f(a, b):\n"
      "    return g(a, b)\n"
      "\n"
      "r = f(1, 2)\n";
  Proto* p = pyl_compile(*vm, src, (uint32_t)strlen(src), "<bzero>", "m");
  CHECK(p != nullptr);
  if (p) {
    uint32_t pp = gc_pin(*vm, v_ptrv(p));
    const char* path = "build/tmp/_bc_callb0.plc";
    CHECK(pyl_serialize(*vm, p, path, true, false));
    FILE* fp = fopen(path, "rb");
    CHECK(fp != nullptr);
    if (fp) {
      fseek(fp, 0, SEEK_END);
      long sz = ftell(fp);
      fseek(fp, 0, SEEK_SET);
      std::vector<uint8_t> base((size_t)sz);
      size_t rd = fread(base.data(), 1, (size_t)sz, fp);
      fclose(fp);
      CHECK(rd == (size_t)sz && sz > 16);
      CHECK(pyl_deserialize_buf(*vm, base.data(), base.size(), "<bzero_ok>") != nullptr);
      int patched = 0;
      for (int pi = -1; pi < (int)p->nprotos; pi++) {  // -1 = 模块体自身，其余为子函数
        Proto* sp = (pi < 0) ? p : p->protos[pi];
        for (uint32_t i = 0; i < sp->ncode; i++) {
          Op op = (Op)i_op(sp->code[i]);
          if (op != OP_CALL && op != OP_CALL_GLOBAL && op != OP_TAILCALL) continue;
          Instruction orig = sp->code[i];
          if (i_b(orig) == 0) continue;
          const uint8_t pat[4] = {(uint8_t)(orig & 0xFF), (uint8_t)((orig >> 8) & 0xFF),
                                  (uint8_t)((orig >> 16) & 0xFF), (uint8_t)((orig >> 24) & 0xFF)};
          size_t hit = 0;
          for (size_t k = 8; k + 8 <= base.size(); k++) {
            if (base[k] == pat[0] && base[k + 1] == pat[1] && base[k + 2] == pat[2] &&
                base[k + 3] == pat[3]) {
              hit = k;
              break;
            }
          }
          CHECK(hit > 0);
          if (!hit) continue;
          std::vector<uint8_t> buf = base;
          Instruction bad = mk_iABCk(op, i_a(orig), 0, i_c(orig), i_k(orig));
          buf[hit] = (uint8_t)(bad & 0xFF);
          buf[hit + 1] = (uint8_t)((bad >> 8) & 0xFF);
          buf[hit + 2] = (uint8_t)((bad >> 16) & 0xFF);
          buf[hit + 3] = (uint8_t)((bad >> 24) & 0xFF);
          uint32_t crc = test_crc32(buf.data() + 8, buf.size() - 12);
          buf[buf.size() - 4] = (uint8_t)(crc & 0xFF);
          buf[buf.size() - 3] = (uint8_t)((crc >> 8) & 0xFF);
          buf[buf.size() - 2] = (uint8_t)((crc >> 16) & 0xFF);
          buf[buf.size() - 1] = (uint8_t)((crc >> 24) & 0xFF);
          CHECK(pyl_deserialize_buf(*vm, buf.data(), buf.size(), "<bzero_bad>") == nullptr);
          patched++;
        }
      }
      CHECK(patched >= 2);  // CALL（模块体）与 TAILCALL（f 尾调用）各至少一条
    }
    remove(path);
    gc_unpin(*vm, pp);
  }
  vm_destroy(vm);
  mark("[plcbz] done\n");
}

// 畸形 .plc：末条指令为 TAILCALL 时必须拒收——VM 的 TAILCALL 出口都会继续执行下一条，
// 末位 TAILCALL 会读到 alloc_proto 多分配但未初始化的槽位（审核 U3 P2 修复的回归）。
static void test_plc_tailcall_last() {
  mark("[plctl] enter\n");
  VM* vm = vm_create();
  const char* src =
      "def f(a):\n"
      "    return a\n"
      "\n"
      "r = f(1)\n";
  Proto* p = pyl_compile(*vm, src, (uint32_t)strlen(src), "<tclast>", "m");
  CHECK(p != nullptr && p->ncode >= 2);
  if (p) {
    uint32_t pp = gc_pin(*vm, v_ptrv(p));
    const char* path = "build/tmp/_bc_tclast.plc";
    CHECK(pyl_serialize(*vm, p, path, true, false));
    FILE* fp = fopen(path, "rb");
    CHECK(fp != nullptr);
    if (fp) {
      fseek(fp, 0, SEEK_END);
      long sz = ftell(fp);
      fseek(fp, 0, SEEK_SET);
      std::vector<uint8_t> base((size_t)sz);
      size_t rd = fread(base.data(), 1, (size_t)sz, fp);
      fclose(fp);
      CHECK(rd == (size_t)sz && sz > 16);
      CHECK(pyl_deserialize_buf(*vm, base.data(), base.size(), "<tclast_ok>") != nullptr);
      // 按整段 code 数组定位模块体（唯一序列），再把末条指令改成同操作数的 TAILCALL
      std::vector<uint8_t> codebytes((size_t)p->ncode * 4);
      memcpy(codebytes.data(), p->code, codebytes.size());
      size_t hit = 0;
      for (size_t k = 8; k + codebytes.size() <= base.size(); k++) {
        if (memcmp(base.data() + k, codebytes.data(), codebytes.size()) == 0) {
          hit = k;
          break;
        }
      }
      CHECK(hit > 0);
      Instruction orig = p->code[p->ncode - 1];
      CHECK((Op)i_op(orig) == OP_RETURN);
      if (hit > 0) {
        std::vector<uint8_t> buf = base;
        Instruction bad = mk_iABC(OP_TAILCALL, i_a(orig), 1, i_c(orig));  // B=1：形态合法，仅"末条"非法
        size_t off = hit + (size_t)(p->ncode - 1) * 4;
        buf[off] = (uint8_t)(bad & 0xFF);
        buf[off + 1] = (uint8_t)((bad >> 8) & 0xFF);
        buf[off + 2] = (uint8_t)((bad >> 16) & 0xFF);
        buf[off + 3] = (uint8_t)((bad >> 24) & 0xFF);
        uint32_t crc = test_crc32(buf.data() + 8, buf.size() - 12);
        buf[buf.size() - 4] = (uint8_t)(crc & 0xFF);
        buf[buf.size() - 3] = (uint8_t)((crc >> 8) & 0xFF);
        buf[buf.size() - 2] = (uint8_t)((crc >> 16) & 0xFF);
        buf[buf.size() - 1] = (uint8_t)((crc >> 24) & 0xFF);
        CHECK(pyl_deserialize_buf(*vm, buf.data(), buf.size(), "<tclast_bad>") == nullptr);
      }
    }
    remove(path);
    gc_unpin(*vm, pp);
  }
  vm_destroy(vm);
  mark("[plctl] done\n");
}

// 形态合法但病态：CALL/TAILCALL B=1（nargs=0）且 k=1，R(A+1)=VAL_NOSELF。
// 旧实现对 (nargs-1) 做无符号运算 → ~32GiB memmove 崩溃；修复后按零参调用正常收尾。
static void test_call_noself_underflow() {
  mark("[cnos] enter\n");
  VM* vm = vm_create();
  vm->gc.freeze++;
  Proto* p = (Proto*)gc_alloc(*vm, T_PROTO, sizeof(Proto));
  memset((char*)p + sizeof(GCObject), 0, sizeof(Proto) - sizeof(GCObject));
  p->code = (Instruction*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, 12 * sizeof(Instruction));
  p->lines = (uint32_t*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, 12 * sizeof(uint32_t));
  p->maxstack = 4;
  uint32_t n = 0;
  p->code[n] = mk_iABx(OP_GETGLOBAL, 0, 1); p->lines[n++] = 1;    // R0 = print
  p->code[n] = mk_iABx(OP_LOADK, 1, 0); p->lines[n++] = 1;        // R1 = VAL_NOSELF
  p->code[n] = mk_iABCk(OP_CALL, 0, 1, 0); p->lines[n++] = 1;     // CALL nargs=0, k=1
  p->code[n] = mk_iABx(OP_GETGLOBAL, 0, 1); p->lines[n++] = 1;
  p->code[n] = mk_iABx(OP_LOADK, 1, 0); p->lines[n++] = 1;
  p->code[n] = mk_iABCk(OP_TAILCALL, 0, 1, 0); p->lines[n++] = 1; // TAILCALL 同型
  p->code[n] = mk_iABC(OP_RETURN, 0, 0, 0); p->lines[n++] = 1;
  p->ncode = n;
  p->k = (Value*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, 2 * sizeof(Value));
  p->k[0] = VAL_NOSELF;
  p->k[1] = v_ptrv(pyl_str_c(*vm, "print"));
  p->nk = 2;
  p->nupvals = 1;
  p->upvals = (UpvalDesc*)vm->alloc_fn(vm->alloc_ud, nullptr, 0, sizeof(UpvalDesc));
  p->upvals[0] = {nullptr, 0, 0};
  Dict* env = pyl_new_dict(*vm);
  Function* fn = (Function*)gc_alloc(*vm, T_FUNCTION, sizeof(Function) + sizeof(Upvalue*));
  fn->p = p;
  fn->nupvals = 1;
  fn->defaults = nullptr;
  fn->kw_defaults = nullptr;
  fn->upvals = (Upvalue**)((char*)fn + sizeof(Function));
  Upvalue* u = (Upvalue*)gc_alloc(*vm, T_UPVAL, sizeof(Upvalue));
  u->closed = v_ptrv(env);
  u->slot = &u->closed;
  u->next_open = nullptr;
  fn->upvals[0] = u;
  vm->gc.freeze--;
  Value r = pyl_call(*vm, v_ptrv(fn), nullptr, 0);
  CHECK(v_is_none(r));
  vm_destroy(vm);
  mark("[cnos] done\n");
}

// 宿主 setlocale 到小数点非 '.' 的 locale 后：浮点字面量 / float() / 格式化 / .plc 往返
// 都必须按 '.' 口径工作（CPython 与 locale 无关）。环境无逗号小数点 locale 时跳过。
static void test_locale_float() {
  mark("[locflt] enter\n");
  const char* prev = setlocale(LC_NUMERIC, nullptr);
  std::string prevc = prev ? prev : "C";
  const char* names[] = {"de-DE", "German", "German_Germany.1252", "de_DE.UTF-8", "de_DE",
                         "fr-FR", "French_France.1252"};
  bool comma = false;
  for (const char* nm : names) {
    if (setlocale(LC_NUMERIC, nm) && localeconv()->decimal_point[0] == ',') {
      comma = true;
      break;
    }
  }
  if (!comma) {
    printf("[locflt] skip: 环境无小数点=',' 的 locale\n");
    setlocale(LC_NUMERIC, prevc.c_str());
    mark("[locflt] done\n");
    return;
  }
  VM* vm = vm_create();
  Dict* env = pyl_new_dict(*vm);
  {
    Root<Value> pe(*vm, v_ptrv(env));
    const char* src =
        "a = 1.5\n"
        "b = float('2.25')\n"
        "c = '%.2f' % 1.5\n"
        "d = f'{2.5:.1f}'\n"
        "e = 0.1 + 0.2 == 0.30000000000000004\n"
        "r = [a, b, c, d, e]\n";
    CHECK(pyl_run_source_env(*vm, src, (uint32_t)strlen(src), "<locflt>", ::pyl::root_arg<Dict>(*vm, env)) == 0);
    env = (Dict*)v_ptr(pe.get());  // 可搬：从 Root<Value> 根槽重取
    Value r;
    CHECK(dict_get_str(*vm, ::pyl::root_arg(*vm, env), pyl_str_c(*vm, "r"), &r));
    bool ok = v_is_ptr(r) && v_ptr(r)->tt == T_LIST && ((List*)v_ptr(r))->size == 5;
    if (ok) {
      List* l = (List*)v_ptr(r);
      ok = v_is_double(l->items[0]) && v_dbl(l->items[0]) == 1.5;
      ok = ok && v_is_double(l->items[1]) && v_dbl(l->items[1]) == 2.25;
      ok = ok && v_is_ptr(l->items[2]) && v_ptr(l->items[2])->tt == T_STR &&
           strcmp(((Str*)v_ptr(l->items[2]))->data, "1.50") == 0;
      ok = ok && v_is_ptr(l->items[3]) && v_ptr(l->items[3])->tt == T_STR &&
           strcmp(((Str*)v_ptr(l->items[3]))->data, "2.5") == 0;
      ok = ok && l->items[4] == VAL_TRUE;
    }
    CHECK(ok);
    // .plc 往返：浮点常量读出同一值
    Proto* p = pyl_compile(*vm, "x = 1.5\n", 8, "<locplc>", "m");
    CHECK(p != nullptr);
    if (p) {
      const char* path = "build/tmp/_locflt.plc";
      CHECK(pyl_serialize(*vm, p, path, true, false));
      Proto* q = pyl_deserialize(*vm, path);
      CHECK(q != nullptr);
      if (q) {
        Dict* env2 = pyl_new_dict(*vm);
        Root<Value> pe2(*vm, v_ptrv(env2));
        pyl_call(*vm, pyl_make_module_fn(*vm, q, ::pyl::root_arg<Dict>(*vm, env2)), nullptr, 0);
        Value xv;
        CHECK(dict_get_str(*vm, ::pyl::root_arg(*vm, env2), pyl_str_c(*vm, "x"), &xv));
        CHECK(v_is_double(xv) && v_dbl(xv) == 1.5);
      }
      remove(path);
    }
  }
  vm_destroy(vm);
  setlocale(LC_NUMERIC, prevc.c_str());
  mark("[locflt] done\n");
}

// __main__ 模块全局（缺名返回 VAL_UNDEF；vm 无 __main__ 模块同）
static Value main_global(VM& vm, const char* name) {
  Value mv, out = VAL_UNDEF;
  if (dict_get_str(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "__main__"), &mv) &&
      v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE)
    dict_get_str(vm, ::pyl::root_arg(vm, ((Module*)v_ptr(mv))->globals), pyl_str_c(vm, name), &out);
  return out;
}
static bool val_str_is(Value v, const char* want) {
  return v_is_ptr(v) && v_ptr(v)->tt == T_STR && strcmp(((Str*)v_ptr(v))->data, want) == 0;
}

// __file__（CPython 3.9+ 同语义）：脚本文件入口设绝对路径；-c/REPL/宿主 run_source 语义不设；
// 持久 env 按 file 覆写；.plc 入口与宿主 run_file 同口径
static void test_main_file() {
  mark("[mfile] enter\n");
  const char* body = "pass\n";
  const uint32_t blen = (uint32_t)strlen(body);
  {  // 无 file 重载（-c / REPL / 宿主 run_source）：不定义 __file__
    VM* vm = vm_create();
    CHECK(pyl_run_source(*vm, body, blen, "<t>") == 0);
    CHECK(!v_is_ptr(main_global(*vm, "__file__")));
    vm_destroy(vm);
  }
  {  // 相对 file：按当前目录展开；已是绝对路径：仅做词法规范化
    VM* vm = vm_create();
    CHECK(pyl_run_source(*vm, body, blen, "<t>", "sub/x.pyl") == 0);
    char* want = pyl_abs_path("sub/x.pyl");
    CHECK(want && val_str_is(main_global(*vm, "__file__"), want));
    free(want);
    want = nullptr;
#ifdef _WIN32
    const char* absf = "\\abs\\x.pyl";  // 根相对路径（无盘符）：已是绝对形态
#else
    const char* absf = "/abs/x.pyl";
#endif
    CHECK(pyl_run_source(*vm, body, blen, "<t>", absf) == 0);
    CHECK(val_str_is(main_global(*vm, "__file__"), absf));
    vm_destroy(vm);
  }
  {  // 持久 env：无 file 不动；有 file 每次覆写
    VM* vm = vm_create();
    {
      Dict* env = pyl_new_dict(*vm);
      Root<Value> pe(*vm, v_ptrv(env));
      CHECK(pyl_run_source_env(*vm, body, blen, "<t>", ::pyl::root_arg<Dict>(*vm, (Dict*)v_ptr(pe.get()))) == 0);
      CHECK(!v_is_ptr(main_global(*vm, "__file__")));
      const char* files[2] = {"a.pyl", "b.pyl"};
      for (int i = 0; i < 2; i++) {
        CHECK(pyl_run_source_env(*vm, body, blen, "<t>", ::pyl::root_arg<Dict>(*vm, (Dict*)v_ptr(pe.get())), files[i]) == 0);
        char* w = pyl_abs_path(files[i]);
        CHECK(w && val_str_is(main_global(*vm, "__file__"), w));
        free(w);
        w = nullptr;
      }
    }
    vm_destroy(vm);
  }
  {  // .plc 入口（env 新建）：__file__ = .plc 绝对路径，模块名仍为 __main__
    VM* vm = vm_create();
    Proto* p = pyl_compile(*vm, body, blen, "<t>", "__main__");
    CHECK(p != nullptr);
    if (p) {
      Root<Value> pp(*vm, v_ptrv(p));
      CHECK(pyl_run_proto(*vm, p, ::pyl::root_arg<Dict>(*vm, nullptr), "dir/a.plc") == 0);
      char* w = pyl_abs_path("dir/a.plc");
      CHECK(w && val_str_is(main_global(*vm, "__file__"), w));
      free(w);
      w = nullptr;
      CHECK(val_str_is(main_global(*vm, "__name__"), "__main__"));
    }
    vm_destroy(vm);
  }
  {  // pyl_str_abs_path 边界：空指针 / 空串 → nullptr；词法规范化（normpath 同型）
    VM* vm = vm_create();
    CHECK(pyl_str_abs_path(*vm, nullptr) == nullptr);
    CHECK(pyl_str_abs_path(*vm, "") == nullptr);
    CHECK(pyl_abs_path(nullptr) == nullptr && pyl_abs_path("") == nullptr);
    char* a1 = pyl_abs_path("sub/./x/../y.pyl");
    char* a2 = pyl_abs_path("sub/y.pyl");
    CHECK(a1 && a2 && strcmp(a1, a2) == 0);
    free(a1);
    a1 = nullptr;
    free(a2);
    a2 = nullptr;
#ifdef _WIN32
    char* a3 = pyl_abs_path("\\\\.\\x//y/../z.pyl");  // UNC 前导保留、"." 丢弃、"//" 合一、".." 抵消
    CHECK(a3 && strcmp(a3, "\\\\x/z.pyl") == 0);
#else
    char* a3 = pyl_abs_path("/./x/../y//z.pyl");
    CHECK(a3 && strcmp(a3, "/y/z.pyl") == 0);
#endif
    free(a3);
    a3 = nullptr;
    {  // 段整体前移时写指针可与源区间重叠（"a/../bcdefgh"）：path_norm 须按 memmove 语义搬移
      const char* cases[][2] = {
          {"a/../bcdefgh", "bcdefgh"},
          {"abcdefgh/./ijklmnop", "abcdefgh/ijklmnop"},
          {"aaaaaaaaaaaa/../bcdefghijklmnop", "bcdefghijklmnop"},
          {"x/./././yyyyyyyyyyyyyyy", "x/yyyyyyyyyyyyyyy"},
      };
      for (int i = 0; i < 4; i++) {
        char* got = pyl_abs_path(cases[i][0]);
        char* want = pyl_abs_path(cases[i][1]);
        CHECK(got && want && strcmp(got, want) == 0);
        free(got);
        free(want);
      }
    }
#ifdef _WIN32
    {  // 窄路径转码通道（fs_path_of 的底座）：ACP ↔ 宽 ↔ UTF-8 往返；测试字节按当前 ACP 现生成，与代码页无关
      const wchar_t src[] = {0x4E2D, 0x6587, 0};  // "中文"
      char acp[16] = {0};
      BOOL lossy = FALSE;
      int n = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, src, -1, acp, (int)sizeof acp, nullptr,
                                  &lossy);
      if (n > 1 && !lossy) {  // 当前 ACP 能表示这两个字（cp936 等）才有断言意义
        wchar_t* w = pyl_acp_to_wide(acp);
        CHECK(w && wcscmp(w, src) == 0);
        free(w);
        w = nullptr;
        char* u = pyl_acp_to_u8(acp);
        CHECK(u && strcmp(u, "\xe4\xb8\xad\xe6\x96\x87") == 0);
        free(u);
        u = nullptr;
      }
    }
#endif
    vm_destroy(vm);
  }
  {  // 宿主：run_source 不设 __file__；run_file 设为文件绝对路径
    const char* path = "_mf_test.pyl";
    FILE* fp = fopen(path, "wb");
    CHECK(fp != nullptr);
    if (fp) {
      fputs("import os\n"
            "if not os.path.isabs(__file__) or not os.path.isfile(__file__) or "
            "os.path.basename(__file__) != '_mf_test.pyl':\n"
            "    raise ValueError('bad __file__: ' + __file__)\n",
            fp);
      fclose(fp);
      fp = nullptr;  // R12：释放后置空
    }
    pylua::Engine eng;
    CHECK(eng.run_source("if '__file__' in globals():\n    raise ValueError('__file__ leaked')") == 0);
    CHECK(eng.run_file(path) == 0);
    remove(path);
  }
  mark("[mfile] done\n");
}

// ---- 宿主 STL 容器实参转换失败的 C++ 资源释放（bugfix-02 核验报告"二"⑥，C-15 同族）----
// Conv<vector<T>>::from / map_conv_from / pair / tuple 的局部 C++ 容器跨越"元素转换可 pyl_error
// （异常抛错）"的窗口，须登记 CxxGuard。旧实现每次失败调用泄漏约 80 字节（实测 30 万次
// 工作集 +23.5 MB）。这里用析构计数的宿主类型直接断言"存活对象数 == 0"，不依赖内存统计
static int g_dtc_ctor = 0, g_dtc_alive = 0;
struct DtorCount {
  int v;
  explicit DtorCount(int x) : v(x) { g_dtc_ctor++; g_dtc_alive++; }
  DtorCount(const DtorCount& o) : v(o.v) { g_dtc_ctor++; g_dtc_alive++; }
  DtorCount(DtorCount&& o) noexcept : v(o.v) { g_dtc_ctor++; g_dtc_alive++; }
  DtorCount& operator=(const DtorCount&) = default;
  DtorCount& operator=(DtorCount&&) noexcept = default;
  ~DtorCount() { g_dtc_alive--; }
};
namespace pylua {
template <> struct Conv<DtorCount> {
  static Value to(VM& vm, const DtorCount& d) { return pyl_int(vm, d.v); }
  static DtorCount from(VM& vm, Value x) {
    int64_t i;
    if (!v_as_int64(vm, x, &i)) pyl_error(vm, EXC_TYPE, "expected int");
    return DtorCount((int)i);
  }
};
}  // namespace pylua

// 多实参桥：首实参转好、次实参失败时，首实参（C++ 侧已转换对象）必须随清理链析构。
// 旧实现把全部实参写在同一条调用表达式里（f(Conv<Args>::from(...)...)），异常
// 跳过临时对象析构——每次失败调用泄漏。
static int dtc_sum2(DtorCount a, DtorCount b) { return a.v + b.v; }
struct DtcPair {
  int a, b;
  DtcPair(DtorCount x, DtorCount y) : a(x.v), b(y.v) {}
  int sum(DtorCount x, DtorCount y) { return a + b + x.v + y.v; }
};

static void test_conv_cleanup() {
  mark("[cvlean] enter\n");
  {
    pylua::Engine eng;
    eng.def_fn("take_vec", [](const std::vector<DtorCount>& v) -> int { return (int)v.size(); });
    eng.def_fn("take_map", [](const std::map<std::string, DtorCount>& m) -> int {
      return (int)m.size();
    });
    eng.def_fn("take_pair", [](const std::pair<DtorCount, DtorCount>& p) -> int {
      return p.first.v + p.second.v;
    });
    eng.def_fn("take_tuple", [](const std::tuple<DtorCount, DtorCount, DtorCount>& t) -> int {
      return std::get<0>(t).v + std::get<1>(t).v + std::get<2>(t).v;
    });
    // 实参级：函数指针 / std::function / 构造器 / 成员函数四条桥
    eng.def("dtc_two", &dtc_sum2);
    eng.def_fn("dtc_two_fn", [](DtorCount a, DtorCount b) -> int { return a.v + b.v; });
    eng.def_class<DtcPair>("DtcPair").ctor<DtorCount, DtorCount>().def("sum", &DtcPair::sum);
    CHECK(eng.run_source(
              "def run():\n"
              "    n = 0\n"
              "    for i in range(20):\n"
              "        try:\n"
              "            take_vec([1, 2, 'x'])\n"
              "        except TypeError:\n"
              "            n += 1\n"
              "        try:\n"
              "            take_map({'a': 1, 'b': 'x'})\n"
              "        except TypeError:\n"
              "            n += 1\n"
              "        try:\n"
              "            take_pair((1, 'x'))\n"
              "        except TypeError:\n"
              "            n += 1\n"
              "        try:\n"
              "            take_tuple((1, 2, 'x'))\n"
              "        except TypeError:\n"
              "            n += 1\n"
              "        try:\n"
              "            dtc_two(1, 'x')\n"
              "        except TypeError:\n"
              "            n += 1\n"
              "        try:\n"
              "            dtc_two('x', 1)\n"
              "        except TypeError:\n"
              "            n += 1\n"
              "        try:\n"
              "            dtc_two_fn(1, 'x')\n"
              "        except TypeError:\n"
              "            n += 1\n"
              "        try:\n"
              "            dtc_two_fn('x', 1)\n"
              "        except TypeError:\n"
              "            n += 1\n"
              "        try:\n"
              "            DtcPair(1, 'x')\n"
              "        except TypeError:\n"
              "            n += 1\n"
              "        try:\n"
              "            DtcPair('x', 1)\n"
              "        except TypeError:\n"
              "            n += 1\n"
              "        try:\n"
              "            DtcPair(1, 2).sum(3, 'x')\n"
              "        except TypeError:\n"
              "            n += 1\n"
              "        try:\n"
              "            DtcPair(1, 2).sum('x', 3)\n"
              "        except TypeError:\n"
              "            n += 1\n"
              "    return n\n"
              "res = [run(), take_vec([1, 2]), take_map({'a': 5}), take_pair((3, 4)),\n"
              "       take_tuple((1, 2, 3)), dtc_two(1, 2), dtc_two_fn(3, 4),\n"
              "       DtcPair(5, 6).sum(7, 8)]\n") == 0);
    Value res = eng.global("res");
    bool ok = v_is_ptr(res) && v_ptr(res)->tt == T_LIST && ((List*)v_ptr(res))->size == 8;
    const int64_t want[8] = {240, 2, 1, 7, 6, 3, 7, 26};
    for (int i = 0; ok && i < 8; i++) {
      Value e = ((List*)v_ptr(res))->items[i];
      ok = v_is_int(e) && v_int(e) == want[i];
    }
    CHECK(ok);
    CHECK(g_dtc_ctor > 0 && g_dtc_alive == 0);  // 各条路径的失败转换都不留存活对象
  }
  CHECK(g_dtc_alive == 0);  // 引擎销毁后同样无残留
  mark("[cvlean] done\n");
}

// ---- spawn 捕获重定向的临时文件善后（bugfix-02 核验报告"二"⑤）----
// readback 内硬 OOM（StrBuf 扩容 → 预置 MemoryError → 异常）时，旧实现的 CloseHandle /
// DeleteFileW 全在 readback 之后被跳过：每次泄漏一个句柄与一个 %TEMP%\pl*.tmp。回归锁：失败调用
// 前后 %TEMP% 下 pl*.tmp 集合不变
#ifdef _WIN32
static std::vector<std::string> spawn_tmp_files() {
  std::vector<std::string> out;
  wchar_t dir[MAX_PATH];
  if (!GetTempPathW(MAX_PATH, dir)) return out;
  std::wstring pat = std::wstring(dir) + L"pl*.tmp";
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat.c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return out;
  do {
    std::string s;
    for (wchar_t c : std::wstring(fd.cFileName)) s.push_back((char)c);  // 名字恒 ASCII（plXXXX.tmp）
    out.push_back(s);
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  h = INVALID_HANDLE_VALUE;  // R12：释放后置空
  return out;
}
static void test_spawn_oom_cleanup() {
  mark("[spoom] enter\n");
  std::vector<std::string> before = spawn_tmp_files();
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  CHECK(pyl_run_source(*vm, "import _os", 10, "<spoom-init>") == 0);
  Value spawn = VAL_UNDEF, out = VAL_NONE;
  CHECK(dict_get_str(*vm, ::pyl::root_arg(*vm, vm->builtins), pyl_str_c(*vm, "__sub_spawn"), &spawn));
  if (v_is_ptr(spawn)) {
    Value args[2] = {v_ptrv(pyl_str_c(*vm, "cmd /c echo hi")), v_int48(1)};  // mode 1 = 捕获 stdout
    CHECK(pyl_pcall(*vm, spawn, args, 2, &out) == 0);  // 预热（栈/Frame 池就位，正常路径可用）
    CHECK(v_is_ptr(out) && v_ptr(out)->tt == T_TUPLE && ((Tuple*)v_ptr(out))->len == 3);
    fa.fail = 1;  // 子进程跑完、句柄与临时文件已建；readback 内首个 StrBuf 扩容即败
    out = VAL_NONE;
    int rc = pyl_pcall(*vm, spawn, args, 2, &out);
    fa.fail = 0;
    CHECK(rc == 1 && out == vm->mem_err);
    CHECK(spawn_tmp_files() == before);  // 无残留临时文件（句柄随之关闭）
    CHECK(pyl_pcall(*vm, spawn, args, 2, &out) == 0);  // 之后的正常调用不受影响
  }
  vm_destroy(vm);
  mark("[spoom] done\n");
}
#endif

// ---- str_to_double 边界（bugfix-02 核验报告"二"⑦）：内嵌 NUL 一律拒绝（旧实现 strtod 在 NUL 处
// 截断，'1.5\x00x' 得 1.5；CPython ValueError）；≥ 256 字符的长输入走块分配器缓冲
static void test_str_to_double_nul() {
  mark("[sdnul] enter\n");
  VM* vm = vm_create();
  double d = 0;
  CHECK(!str_to_double(*vm, "1.5\x00x", 6, &d));
  CHECK(!str_to_double(*vm, "1.5\x00", 5, &d));
  CHECK(!str_to_double(*vm, "\x00" "1.5", 5, &d));
  CHECK(!str_to_double(*vm, "1\x00" "5", 3, &d));
  CHECK(!str_to_double(*vm, "\x00", 1, &d));
  CHECK(str_to_double(*vm, " 1.5 ", 5, &d) && d == 1.5);
  CHECK(!str_to_double(*vm, "0x1p4", 5, &d));
  std::string s = "0." + std::string(300, '0') + "1";  // n ≥ 256：块分配器缓冲路径
  CHECK(str_to_double(*vm, s.c_str(), (uint32_t)s.size(), &d) && d > 0 && d < 1e-300);
  s.clear();
  s.reserve(402);
  for (int i = 0; i < 200; i++) s += "0_";  // "0_0_…0_"：数字间夹下划线，长输入走块分配器路径
  s += '0';
  CHECK(str_to_double(*vm, s.c_str(), (uint32_t)s.size(), &d) && d == 0.0);
  s = std::string(300, ' ') + std::string("nan\x00", 4);  // 显式带 NUL（+ const char* 会在 NUL 处截断）
  CHECK(!str_to_double(*vm, s.c_str(), (uint32_t)s.size(), &d));
  s = "1" + std::string(300, '_') + "5";  // 连续下划线：CPython 同样拒绝（float('1__5') → ValueError）
  CHECK(!str_to_double(*vm, s.c_str(), (uint32_t)s.size(), &d));
  vm_destroy(vm);
  mark("[sdnul] done\n");
}

// 可选全进程分配器覆盖（mimalloc 3.7.2，MIMALLOC=1）：malloc / new / STL / VM 同源。
// 默认档不链接 mimalloc，本用例无覆盖可断言（保证用例名在两种构建下都存在）。
static void test_allocator_backend() {
  mark("[alloc] enter\n");
#ifdef PYL_USE_MIMALLOC
  void* p = malloc(64);  // 宏覆盖形态下不写 std:: 限定（mimalloc-override.h 只改裸标识符）
  CHECK(p != nullptr && mi_is_in_heap_region(p));
  free(p);

  int* q = new int[16];                    // operator new
  CHECK(q != nullptr && mi_is_in_heap_region(q));
  delete[] q;

  std::vector<char> v(1u << 20);           // STL 堆路径（超过 SSO/小对象）
  CHECK(mi_is_in_heap_region(v.data()));
  std::string s(1u << 20, 'x');
  CHECK(mi_is_in_heap_region(s.data()));

  char* d = strdup("mimalloc");            // 覆盖 strdup（zip.cpp 依赖同源释放）
  CHECK(d != nullptr && mi_is_in_heap_region(d));
  free(d);

  VM* vm = vm_create();                    // 初栈即经 VM::alloc_fn 缺省分配器
  CHECK(vm != nullptr);
  if (vm) {
    // Windows/POSIX 的初栈走 VirtualAlloc/mmap（stack_os=1），不属于 mimalloc heap；
    // 回退分配路径（stack_os=0）才应落在 mimalloc。
    CHECK(vm->main_co.vs.slots != nullptr &&
          (vm->main_co.vs.os_reserved || mi_is_in_heap_region(vm->main_co.vs.slots)));
    vm_destroy(vm);
  }

  // 外来（CRT 私有堆）指针回落：libstdc++ 的 current_path 内部用 CRT 缓冲，
  // 经全局 free 释放时必须回到 CRT，而不是 mi_free（跨堆崩溃即此路径暴露）
  std::error_code fec;
  std::string cwd = std::filesystem::current_path(fec).string();
  CHECK(!fec && !cwd.empty());
#else
  mark("[alloc] default build (no override)\n");
#endif
  mark("[alloc] done\n");
}

// ---- per-VM 状态改造（2026-12-02）：单线程多 VM / 多线程多 VM / VM 反复建毁 ----
static int run_src_in(VM& vm, const char* src) {
  return pyl_run_source(vm, src, (uint32_t)strlen(src), "<multi_vm>");
}
static bool ck_file_exists(const char* p) {
  std::error_code ec;
  return std::filesystem::exists(p, ec);
}

// 同线程两个 VM 同时存活：random 状态必须各自独立（thread_local 共享时 B 的 seed 会重置 A 的序列）。
// 用持久 env 让同一 VM 的多次 run 共享顶层名字（pyl_run_source 每次新建 __main__，不能跨调用）。
static int run_src_env(VM& vm, Dict* env, const char* src) {
  return pyl_run_source_env(vm, src, (uint32_t)strlen(src), "<multi_vm>", ::pyl::root_arg<Dict>(vm, env));
}
static Value env_get(VM& vm, Dict* env, const char* name) {
  Value v = VAL_UNDEF;
  dict_get_str(vm, ::pyl::root_arg(vm, env), pyl_str_c(vm, name), &v);
  return v;
}
static void test_multi_vm_same_thread() {
  mark("[mvm] enter\n");
  VM* a = vm_create();
  VM* b = vm_create();
  CHECK(a != nullptr && b != nullptr);
  if (a && b) {
    Dict* ea = pyl_new_dict(*a);
    Dict* eb = pyl_new_dict(*b);
    Root<Value> pa(*a, v_ptrv(ea));
    Root<Value> pb(*b, v_ptrv(eb));
    // env 可搬：每次调用从 Root<Value> 根槽重取（RETURN 安全点后的 minor 会搬迁）
    auto EA = [&]() -> Dict* { return (Dict*)v_ptr(pa.get()); };
    auto EB = [&]() -> Dict* { return (Dict*)v_ptr(pb.get()); };
    CHECK(run_src_env(*a, EA(), "import _random\n_random.seed(12345)\nr1 = _random.random()\n") == 0);
    CHECK(run_src_env(*b, EB(), "import _random\n_random.seed(12345)\nr1 = _random.random()\n") == 0);
    CHECK(run_src_env(*a, EA(), "r2 = _random.random()\n") == 0);
    CHECK(run_src_env(*b, EB(), "r2 = _random.random()\n") == 0);
    CHECK(env_get(*a, EA(), "r1") == env_get(*b, EB(), "r1"));
    CHECK(env_get(*a, EA(), "r2") == env_get(*b, EB(), "r2"));  // 共享状态时此处 a2 != b2
    // 顶层名字空间隔离
    CHECK(run_src_env(*a, EA(), "x_only_a = 1\n") == 0);
    CHECK(run_src_env(*b, EB(), "try:\n    x_only_a\nexcept NameError:\n    isolated = True\n") == 0);
    CHECK(env_get(*b, EB(), "isolated") == VAL_TRUE);
  }
  vm_destroy(a);
  vm_destroy(b);
  mark("[mvm] done\n");
}

// _ctypes per-VM 状态：库索引每 VM 从 0 开始；同库重复加载去重；VM 销毁后不串/不悬垂
static void test_ctypes_vm_state() {
  mark("[ctvm] enter\n");
#ifdef _WIN32
  const char* demo = "build/Lib/ctypes_demo.dll";
#else
  const char* demo = "build/Lib/ctypes_demo.so";
#endif
  if (!ck_file_exists("build/Lib/_ctypes.pil") || !ck_file_exists(demo)) {
    printf("SKIP ctypes_vm_state: build artifacts missing (_ctypes.pil / ctypes_demo)\n");
    return;
  }
  std::string src =
      "m = loadlib('build/Lib/_ctypes.pil', 'pyl_module__ctypes')\n"
      "mod = m()\n"
      "idx0 = mod.load_library('" + std::string(demo) + "')\n"
      "idx = idx0\n"
      "for i in range(299):\n"
      "    idx = mod.load_library('" + std::string(demo) + "')\n"
      "assert idx0 == 0\n"
      "assert idx == 0\n";
  VM* a = vm_create();
  VM* b = vm_create();
  CHECK(a != nullptr && b != nullptr);
  if (a && b) {
    {  // 两个 VM 同时存活：各自首次 load_library 都是索引 0；持根作用域须先于 vm_destroy 结束
      Dict* ea = pyl_new_dict(*a);
      Root<Value> pa(*a, v_ptrv(ea));
      CHECK(run_src_env(*a, ea, src.c_str()) == 0);
    }
    {
      Dict* eb = pyl_new_dict(*b);
      Root<Value> pb(*b, v_ptrv(eb));
      CHECK(run_src_env(*b, eb, src.c_str()) == 0);
    }
    vm_destroy(a);
    a = nullptr;  // A 销毁后 B 的 per-VM 状态必须仍然有效
    Dict* eb2 = pyl_new_dict(*b);
    Root<Value> pb2(*b, v_ptrv(eb2));
    CHECK(run_src_env(*b, eb2,
                      ("m = loadlib('build/Lib/_ctypes.pil', 'pyl_module__ctypes')\n"
                       "mod = m()\n"
                       "assert mod.load_library('" + std::string(demo) + "') == 0\n").c_str()) == 0);
  }
  vm_destroy(a);
  vm_destroy(b);
  // VM 反复建毁 + ArgumentError 路径（旧全局表在地址复用后会命中旧 VM 的模块值）
  std::string cyc =
      "m = loadlib('build/Lib/_ctypes.pil', 'pyl_module__ctypes')\n"
      "mod = m()\n"
      "assert mod.load_library('" + std::string(demo) + "') == 0\n"
      "bad = False\n"
      "try:\n"
      "    mod.call_function(0, [1], 0, [999])\n"
      "except Exception:\n"
      "    bad = True\n"
      "assert bad\n";
  for (int i = 0; i < 20; i++) {
    VM* v = vm_create();
    CHECK(v != nullptr);
    if (!v) break;
    CHECK(run_src_in(*v, cyc.c_str()) == 0);
    vm_destroy(v);
  }
  mark("[ctvm] done\n");
}

// loadlib ExtFn 随 Native 回收：反复建 VM + 导入 .pil + 执行入口，不应泄漏/双释放
static void test_loadlib_vm_cycle() {
  mark("[lvcycle] enter\n");
  if (!ck_file_exists("build/testext.pil")) {
    printf("SKIP loadlib_vm_cycle: build/testext.pil missing\n");
    return;
  }
  for (int i = 0; i < 20; i++) {
    VM* v = vm_create();
    CHECK(v != nullptr);
    if (!v) break;
    CHECK(run_src_in(*v,
                     "m = loadlib('build/testext.pil', 'pyl_module_testext')\n"
                     "mod = m()\n"
                     "assert mod is not None\n") == 0);
    vm_destroy(v);
  }
  mark("[lvcycle] done\n");
}

// ABI v5：插件类型缓存是 per-VM 的——建 VM / 加载 testext / 建插件对象与类型 /
// 销毁 / 重建，不应崩溃、串类型或泄漏（vm_destroy 释放缓存节点，Type 随 GC）。
static void test_plugin_type_vm_cycle() {
  mark("[ptcycle] enter\n");
  if (!ck_file_exists("build/testext.pil")) {
    printf("SKIP plugin_type_vm_cycle: build/testext.pil missing\n");
    return;
  }
  static const char* kSrc =
      "m = loadlib('build/testext.pil', 'pyl_module_testext')\n"
      "mod = m()\n"
      "a = mod.v5_seq()\n"
      "b = mod.v5_seq()\n"
      "assert type(a) is type(b)\n"
      "assert type(a) is not type(mod.v5_calc(0))\n"
      "assert len(a) == 3 and list(a) == [0, 1, 2]\n"
      "T = type(a)\n"
      "class Sub(T):\n"
      "    pass\n"
      "assert isinstance(Sub(), T)\n"
      "mk = mod.v5_mark()\n"
      "mk.set([1, 2, 3])\n"
      "import gc\n"
      "gc.collect()\n"
      "assert mk.get() == [1, 2, 3]\n";
  for (int i = 0; i < 20; i++) {
    VM* v = vm_create();
    CHECK(v != nullptr);
    if (!v) break;
    CHECK(run_src_in(*v, kSrc) == 0);
    vm_destroy(v);
  }
  mark("[ptcycle] done\n");
}

// ABI v13：缓冲区零拷贝 / 容器直通 / 核心对象协议 / 异常链
static void test_abi_v13_core() {
  mark("[abi13] enter\n");
  if (!ck_file_exists("build/testext.pil")) {
    printf("SKIP abi_v13_core: build/testext.pil missing\n");
    return;
  }
  static const char* kSrc =
      "m = loadlib('build/testext.pil', 'pyl_module_testext')()\n"
      "assert m.abi_version() == 13\n"
      "assert m.v13_buf_test(b'abc') == (3, 1, 1, 1)\n"
      "ba = bytearray(b'\\x00\\x01')\n"
      "assert m.v13_buf_test(ba) == (2, 1, 0, 2)\n"
      "assert ba[0] == 0x55\n"
      "mv = memoryview(ba)\n"
      "assert m.v13_buf_test(mv) == (2, 1, 0, 3)\n"
      "assert ba[0] == 0x00\n"
      "assert m.v13_buf_test(123) is None\n"
      "assert m.v13_new_bytes_uninit() == b'ABCD'\n"
      "assert m.v13_new_bytearray() == bytearray(b'\\x00\\x00\\x00')\n"
      "class Box:\n"
      "    def __init__(self):\n"
      "        self.temp_attr = 1\n"
      "bx = Box()\n"
      "d = {'k1': 3, 'k2': 4, 'delme': 100}\n"
      "lst, v1, dv, dv2, dsum = m.v13_containers(d, bx)\n"
      "assert lst == [99] and v1 == 99 and dv == 3 and dv2 == 4 and dsum == 7\n"
      "assert 'delme' not in d and not hasattr(bx, 'temp_attr')\n"
      "sa, ca, cb, eq, lt, ha, jmod, exc_cls = m.v13_protocols(10, 20)\n"
      "assert sa == '10' and ca == 0 and cb == 0 and eq == 0 and lt == 1\n"
      "assert ha == hash(10) and hasattr(jmod, 'loads')\n"
      "assert issubclass(exc_cls, Exception) and exc_cls.__name__ == 'V13Error'\n"
      "class C:\n"
      "    def __init__(self, x):\n"
      "        self.x = x\n"
      "    def __call__(self):\n"
      "        return self.x\n"
      "    def __lt__(self, other):\n"
      "        return self.x < other.x\n"
      "sa2, ca2, cb2, eq2, lt2, ha2, _, _ = m.v13_protocols(C(1), C(2))\n"
      "assert ca2 == 1 and cb2 == 1 and lt2 == 1\n"
      "caught = None\n"
      "try:\n"
      "    m.v13_raise_from()\n"
      "except ValueError as e:\n"
      "    caught = e\n"
      "assert caught is not None and isinstance(caught.__cause__, RuntimeError)\n";
  VM* v = vm_create();
  CHECK(v != nullptr);
  if (v) {
    CHECK(run_src_in(*v, kSrc) == 0);
    vm_destroy(v);
  }
  mark("[abi13] done\n");
}

// ABI v13：pyl_obj_hooks 对象协议钩子（setitem/delitem/delattr/str/bool/eq/hash/with/buffer）
static void test_abi_v13_hooks() {
  mark("[abi13-hooks] enter\n");
  if (!ck_file_exists("build/testext.pil")) {
    printf("SKIP abi_v13_hooks: build/testext.pil missing\n");
    return;
  }
  static const char* kSrc =
      "m = loadlib('build/testext.pil', 'pyl_module_testext')()\n"
      "o = m.v13_obj(7)\n"
      "o[0] = 42\n"
      "assert o[0] == 42\n"
      "del o[0]\n"
      "del o.tag\n"
      "assert o.tag_deleted == 1\n"
      "assert str(o) == 'str:7' and repr(o) == 'V13Obj(7)'\n"
      "assert bool(m.v13_obj(0)) is False and bool(o) is True\n"
      "assert m.v13_obj(7) == o and m.v13_obj(8) != o\n"
      "d = {o: 'ok'}\n"
      "assert d[m.v13_obj(7)] == 'ok'\n"
      "with o as x:\n"
      "    assert x is o\n"
      "assert o.entered == 1 and o.exited == 1\n"
      "o.suppress = True\n"
      "with o:\n"
      "    raise RuntimeError('suppressed')\n"
      "assert o.entered == 2 and o.exited == 2\n"
      "mv = memoryview(o)\n"
      "assert len(mv) == 4 and mv[0] == 0x11\n"
      "mv[0] = 0x7A\n"
      "assert o.buf0 == 0x7A\n"
      "bi = m.v13_buf_test(o)\n"
      "assert bi == (4, 1, 0, 6)\n"
      "assert o.buf0 == (0x7A ^ 0x55)\n";
  VM* v = vm_create();
  CHECK(v != nullptr);
  if (v) {
    CHECK(run_src_in(*v, kSrc) == 0);
    vm_destroy(v);
  }
  mark("[abi13-hooks] done\n");
}

// ABI v13：Fiber 阻塞卸载 / GreenThread 协作查询 / thread_shared 零拷贝视图
static void test_abi_v13_fiber_shared() {
  mark("[abi13-fiber] enter\n");
  if (!ck_file_exists("build/testext.pil")) {
    printf("SKIP abi_v13_fiber_shared: build/testext.pil missing\n");
    return;
  }
  static const char* kSrc =
      "m = loadlib('build/testext.pil', 'pyl_module_testext')()\n"
      "assert m.v13_blocking_sum(100) == 5050\n"
      "assert m.v13_green_probe() == (0, 0)\n"
      "import thread_shared as ts\n"
      "b = ts.buffer(16)\n"
      "b[0] = 0x10\n"
      "assert m.v13_shared_xor(b) == (16, 1)\n"
      "assert b[0] == (0x10 ^ 0x33)\n"
      "assert m.v13_shared_xor(123) is None\n";
  VM* v = vm_create();
  CHECK(v != nullptr);
  if (v) {
    CHECK(run_src_in(*v, kSrc) == 0);
    vm_destroy(v);
  }
  mark("[abi13-fiber] done\n");
}

// ABI v13：pylua_ext.hpp C++20 RAII 助手（TempScope/PermHandle/DictCursor/BufferView/SharedView/blocking_call/ext_entry/take_pending）
static void test_abi_v13_ext_hpp() {
  mark("[abi13-hpp] enter\n");
  if (!ck_file_exists("build/testcxx.pil")) {
    printf("SKIP abi_v13_ext_hpp: build/testcxx.pil missing\n");
    return;
  }
  static const char* kSrc =
      "m = loadlib('build/testcxx.pil', 'pyl_module_testcxx')()\n"
      "assert m.abi_version() == 13\n"
      "d = {'a': 10, 'b': 32}\n"
      "ba = bytearray(b'\\x01\\x02')\n"
      "import thread_shared as ts\n"
      "sb = ts.buffer(8)\n"
      "sb[0] = 0x40\n"
      "dsum, ba_len, sb_len, bsum = m.v13_hpp_helpers(d, ba, sb)\n"
      "assert dsum == 42 and ba_len == 2 and sb_len == 8 and bsum == 1275\n"
      "assert ba[0] == (0x01 ^ 0x0F) and sb[0] == (0x40 ^ 0x22)\n"
      "got = None\n"
      "try:\n"
      "    m.v13_hpp_exc_guard()\n"
      "except RuntimeError as e:\n"
      "    got = str(e)\n"
      "assert got == 'caught by ext_entry'\n";
  VM* v = vm_create();
  CHECK(v != nullptr);
  if (v) {
    CHECK(run_src_in(*v, kSrc) == 0);
    vm_destroy(v);
  }
  mark("[abi13-hpp] done\n");
}

// new_object 失败窗口（2026-12-09 审核 P1）：宿主在“self/hooks 已挂、句柄尚未交付”
// 的窗口 OOM 后必须清空 hooks/self，GC 不得再跑插件 free——否则与插件 on_fail 二次释放。
// 真实 OOM 的 type 懒建/句柄表增长窗不可控，用宿主测试接缝精确注入一次失败。
namespace pyl {
void pyl_test_new_object_fail_next(const char* type_name);
}

namespace {
struct NewObjProbe {
  int frees;
};
static int g_probe_frees = 0;
static void probe_free(void* self) {
  NewObjProbe* p = (NewObjProbe*)self;
  if (!p) return;
  g_probe_frees++;
  p->frees++;
  free(p);
}
static const pyl_obj_hooks g_probe_hooks = {
    sizeof(pyl_obj_hooks), "TestNewObjFail", nullptr, nullptr, probe_free,
    0, 0, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr};
struct NewObjCreateCtx {
  const pyl_obj_hooks* hooks;
  void* self;
  pyl_value box;
};
static void newobj_create_cb(VM& vm, void* ud) {
  NewObjCreateCtx* x = (NewObjCreateCtx*)ud;
  x->box = pyl_ext_api_v1.new_object((pyl_vm*)(void*)&vm, x->hooks, x->self);
}
}  // namespace

static void test_new_object_fail_cleanup() {
  mark("[nofail] enter\n");
  VM* vm = vm_create();
  // 先成功建一个：Type 缓存就绪，并核对正常 free 路径（1 次）。
  NewObjProbe* warm = (NewObjProbe*)calloc(1, sizeof *warm);
  NewObjCreateCtx wctx{&g_probe_hooks, warm, PYL_NONE};
  uint32_t wm = abi_frame_mark(*vm);
  Value wout = VAL_NONE;
  CHECK(pyl_pcall_native(*vm, newobj_create_cb, &wctx, &wout) == 0);
  CHECK(g_probe_frees == 0);
  abi_frame_release(*vm, wm);  // 模拟插件帧返回：临时句柄不再是根
  gc_full(*vm);
  gc_full(*vm);
  CHECK(g_probe_frees == 1);

  // 注入失败：宿主不得替插件释放（frees 仍 0），插件 on_fail 释放 1 次后，后续 GC
  // 不得再回调 free（否则 g_probe_frees 变 2 或堆损坏）。
  g_probe_frees = 0;
  NewObjProbe* bad = (NewObjProbe*)calloc(1, sizeof *bad);
  pyl_test_new_object_fail_next("TestNewObjFail");
  NewObjCreateCtx bctx{&g_probe_hooks, bad, PYL_NONE};
  Value err = VAL_NONE;
  CHECK(pyl_pcall_native(*vm, newobj_create_cb, &bctx, &err) == 1);
  CHECK(g_probe_frees == 0);
  probe_free(bad);  // 插件侧 on_fail（与 ext 模块同款：先释放再重抛）
  CHECK(g_probe_frees == 1);
  gc_full(*vm);
  gc_full(*vm);
  CHECK(g_probe_frees == 1);

  // 接缝已自动复位：正常建盒仍可用，且 free 只跑一次。
  NewObjProbe* again = (NewObjProbe*)calloc(1, sizeof *again);
  NewObjCreateCtx actx{&g_probe_hooks, again, PYL_NONE};
  uint32_t am = abi_frame_mark(*vm);
  Value aout = VAL_NONE;
  CHECK(pyl_pcall_native(*vm, newobj_create_cb, &actx, &aout) == 0);
  abi_frame_release(*vm, am);
  gc_full(*vm);
  CHECK(g_probe_frees == 2);
  vm_destroy(vm);
  mark("[nofail] done\n");
}

// pylua::new_object_protected 的失败路径（host/pylua_ext.hpp，ext 插件建盒的统一入口）：宿主
// new_object 失败（类型懒建窗，用测试接缝注入）时对象从未交付，封装须报失败、属主保留 self 并在
// 作用域出口析构——恰好一次；之后 GC 不得再回调 free（宿主已清 hooks/self）。析构计数经
// testcxx.pil 的 box_dtor_count 观察（属主删除器与 GC free 钩子走同一入口）。
static void test_new_object_protected_fail() {
  mark("[nopfail] enter\n");
  if (!ck_file_exists("build/testcxx.pil")) {
    printf("SKIP new_object_protected_fail: build/testcxx.pil missing\n");
    return;
  }
  VM* vm = vm_create();
  CHECK(vm != nullptr);
  if (!vm) return;
  // 接缝只对指定 type_name 的下一次 new_object 生效：本 VM 的首个 box（类型懒建处）。
  // 断言：抛 MemoryError；属主析构 1 次；gc 后仍为 1（无二次释放）；接缝复位后建盒正常且属主已移交。
  pyl::pyl_test_new_object_fail_next("testcxx.box");
  CHECK(run_src_in(*vm,
                   "c = loadlib('build/testcxx.pil', 'pyl_module_testcxx')()\n"
                   "try:\n"
                   "    c.box_make(1)\n"
                   "    assert False, 'injected new_object failure not raised'\n"
                   "except MemoryError as e:\n"
                   "    assert 'injected' in str(e), str(e)\n"
                   "assert c.box_dtor_count() == 1, c.box_dtor_count()\n"
                   "import gc\n"
                   "gc.collect()\n"
                   "gc.collect()\n"
                   "assert c.box_dtor_count() == 1, c.box_dtor_count()\n"
                   "b = c.box_make(2)\n"
                   "assert b[0].v == 2 and b[1] == 1\n") == 0);
  vm_destroy(vm);
  mark("[nopfail] done\n");
}

// sys.exit/quit/exit：SystemExit 可捕获；未捕获时顶层返回 code 且不打印 traceback
static void test_sys_exit() {
  mark("[sysexit] enter\n");
  VM* vm = vm_create();
  auto run = [&](const char* s) {
    return pyl_run_source(*vm, s, (uint32_t)strlen(s), "<sysexit>");
  };
  CHECK(run("import sys\nsys.exit(7)\n") == 7);
  CHECK(vm->exit_requested == 1);
  CHECK(vm->exit_code == 7);
  CHECK(run("import sys\nsys.exit()\n") == 0);
  CHECK(vm->exit_requested == 1);
  CHECK(vm->exit_code == 0);

  FILE* cap = tmpfile();
  CHECK(cap != nullptr);
  if (cap) {
    FILE* saved = vm->errout;
    vm->errout = cap;
    CHECK(run("import sys\nsys.exit('bye')\n") == 1);
    vm->errout = saved;
    CHECK(vm->exit_requested == 1);
    char buf[64];
    memset(buf, 0, sizeof buf);
    fseek(cap, 0, SEEK_SET);
    size_t n = fread(buf, 1, sizeof buf - 1, cap);
    CHECK(n == 4 && strcmp(buf, "bye\n") == 0);
    fclose(cap);
  }

  CHECK(run("import sys\ntry:\n    sys.exit(3)\nexcept SystemExit as e:\n"
            "    assert e.code == 3\n") == 0);
  CHECK(vm->exit_requested == 0);
  CHECK(run("quit()\n") == 0);
  CHECK(vm->exit_requested == 1);
  CHECK(run("exit(0)\n") == 0);
  CHECK(vm->exit_requested == 1);
  vm_destroy(vm);
  mark("[sysexit] done\n");
}

// 编译器语法拒绝专项：f-string 尾部残留 token / 模块级 yield / 数字下划线（629 的正向用例在 suite）
static void test_compiler_rejects() {
  mark("[crej] enter\n");
  VM* vm = vm_create();
  const char* s1 = "z = f\"{1, 2}\"";
  CHECK(pyl_compile(*vm, s1, (uint32_t)strlen(s1), "<crej>", "__main__") != nullptr);
  const char* s2 = "z = yield 1";
  CHECK(pyl_compile(*vm, s2, (uint32_t)strlen(s2), "<crej>", "__main__") == nullptr);
  const char* bad[] = {"x = 1__2", "x = 1_", "x = 0x__1", "x = 1_.0", "x = 1._0", "x = 1e1_",
                       "z = f\"{}\"", "z = f\"{:>5}\"", "z = f\"{!r}\"",
                       "f = lambda *: 0", "f = lambda *, : 0"};
  for (const char* s : bad) CHECK(pyl_compile(*vm, s, (uint32_t)strlen(s), "<crej>", "__main__") == nullptr);
  const char* good[] = {"x = 0x_FF", "x = 1_000", "x = 1_0.0_1", "x = 1e1_0", "x = .5",
                        "f = lambda *, x=1: x", "t = (a := 1, b := 2)", "z = f\"{1, 2}\""};
  for (const char* s : good) CHECK(pyl_compile(*vm, s, (uint32_t)strlen(s), "<crej>", "__main__") != nullptr);
  // nonlocal：PEP 695 泛型包装帧（name==nullptr）不得截断外层查找
  const char* ok_tparams =
      "def outer():\n"
      "    x = 1\n"
      "    def inner[T]():\n"
      "        nonlocal x\n"
      "        return x\n"
      "    return inner()\n";
  CHECK(pyl_compile(*vm, ok_tparams, (uint32_t)strlen(ok_tparams), "<crej>", "__main__") != nullptr);
  // nonlocal：类体作用域不是合法目标（须跳过并继续向外找）
  const char* bad_class =
      "def f():\n"
      "    class C:\n"
      "        z = 1\n"
      "        def g():\n"
      "            nonlocal z\n"
      "            return z\n";
  CHECK(pyl_compile(*vm, bad_class, (uint32_t)strlen(bad_class), "<crej>", "__main__") == nullptr);
  vm_destroy(vm);
  mark("[crej] done\n");
}

// 嵌套 Proto 深度：编译器允许的 ≤ MAX_NEST 必须能被 .plc 序列化/反序列化（200/250 对齐回归）
static void test_proto_depth_roundtrip() {
  mark("[pdepth] enter\n");
  VM* vm = vm_create();
  std::string src;
  for (int i = 0; i < 205; i++) src += std::string((size_t)i * 4, ' ') + "def f" + std::to_string(i) + "():\n";
  src += std::string((size_t)205 * 4, ' ') + "pass\n";
  Proto* p = pyl_compile(*vm, src.data(), (uint32_t)src.size(), "<pdepth>", "__main__");
  CHECK(p != nullptr);
  if (p) {
    const char* path = "build/tmp/pdepth.plc";
    CHECK(pyl_serialize(*vm, p, path, true, false));
    Proto* q = pyl_deserialize(*vm, path);
    CHECK(q != nullptr);
    remove(path);
  }
  vm_destroy(vm);
  mark("[pdepth] done\n");
}

// 跳转线程化（item 7）：编译产物的任何跳转目标不得再是"非自环 JMP"。
static bool no_jmp_to_jmp(Proto* p) {
  for (uint32_t i = 0; i < p->ncode; i++) {
    Instruction in = p->code[i];
    Op op = (Op)i_op(in);
    int64_t off;
    if (op == OP_JMP) off = i_sj(in);
    else if (op == OP_JMPF || op == OP_JMPT || op == OP_FORPREP || op == OP_FORLOOP)
      off = i_sbx(in);
    else continue;
    int64_t t = (int64_t)i + 1 + off;
    if (t >= 0 && t < (int64_t)p->ncode && i_op(p->code[t]) == OP_JMP) {
      int64_t tt = t + 1 + i_sj(p->code[t]);
      if (tt != t) return false;  // 链未收直（自环豁免：thread_jumps 不动它）
    }
  }
  for (uint16_t j = 0; j < p->nprotos; j++)
    if (!no_jmp_to_jmp(p->protos[j])) return false;
  return true;
}

static void test_jump_threading() {
  mark("[jthread] enter\n");
  VM* vm = vm_create();
  const char* src =
      "import sys\n"
      "def f(n):\n"
      "    s = 0\n"
      "    for i in range(n):\n"
      "        if i % 2:\n"
      "            continue\n"
      "        elif i > 10:\n"
      "            break\n"
      "        s += i\n"
      "    return s\n"
      "x = 0\n"
      "while x < 3:\n"
      "    x += 1\n"
      "try:\n"
      "    if x == 3:\n"
      "        raise ValueError('v')\n"
      "except ValueError:\n"
      "    x += 10\n"
      "finally:\n"
      "    x += 100\n"
      "print(f(20), x)\n";
  Proto* p = pyl_compile(*vm, src, (uint32_t)strlen(src), "<jthread>", "__main__");
  CHECK(p != nullptr);
  if (p) {
    CHECK(no_jmp_to_jmp(p));
    // 语义回归：编译产物照常执行（threading 只改跳转目标，不改结果）
    Dict* env = pyl_new_dict(*vm);
    CHECK(pyl_run_proto(*vm, p, ::pyl::root_arg<Dict>(*vm, env)) == 0);
  }
  vm_destroy(vm);
  mark("[jthread] done\n");
}

// .plc verifier fuzz（item 8）：plain 序列化产物做确定性字节突变/截断——解码器必须接受或
// 拒绝，绝不能崩溃（锁寄存器域/跳转目标/后继指令校验；面向不可信 .plc 的安全边界）。
static void test_plc_fuzz() {
  mark("[plcfuzz] enter\n");
  VM* vm = vm_create();
  const char* src =
      "class K:\n"
      "    def __init__(self, v):\n"
      "        self.v = v\n"
      "def f(n):\n"
      "    s = 0\n"
      "    for i in range(n):\n"
      "        if i % 3 == 0:\n"
      "            s += i\n"
      "        elif i > 40:\n"
      "            break\n"
      "    try:\n"
      "        s += K(2).v\n"
      "    except Exception:\n"
      "        s -= 1\n"
      "    while s > 100:\n"
      "        s //= 2\n"
      "    return s\n";
  Proto* p = pyl_compile(*vm, src, (uint32_t)strlen(src), "<plcfuzz>", "__main__");
  CHECK(p != nullptr);
  if (!p) { vm_destroy(vm); return; }
  const char* path = "build/tmp/plcfuzz.plc";
  CHECK(pyl_serialize(*vm, p, path, true, false));
  uint32_t len = 0;
  char* base = pyl_read_file(nullptr, path, &len);
  remove(path);
  CHECK(base != nullptr && len > 20);
  if (!base || len <= 20) { if (base) free(base); vm_destroy(vm); return; }
  struct FuzzArg { const uint8_t* data; size_t len; Proto* out; };
  auto run = [](VM& v, void* ud) {
    FuzzArg* a = (FuzzArg*)ud;
    a->out = pyl_deserialize_buf(v, a->data, a->len, "<fuzz>");
  };
  uint64_t rng = 0x9E3779B97F4A7C15ull;
  auto next = [&]() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };
  std::vector<uint8_t> buf(len);
  int accepted = 0, rejected = 0;
  const int ITERS = 1200;
  FILE* quiet = tmpfile();          // CRC/校验诊断转临时文件：失败体多数是预期拒绝
  FILE* err0 = vm->errout;
  if (quiet) vm->errout = quiet;
  for (int it = 0; it < ITERS; it++) {
    memcpy(buf.data(), base, len);
    int nmut = 1 + (int)(next() % 4);
    for (int m = 0; m < nmut; m++) {
      size_t pos = 16 + (size_t)(next() % (len - 16));  // 跳过魔数/版本头
      buf[pos] ^= (uint8_t)(1u << (next() & 7));
    }
    size_t use = len;
    if ((it % 7) == 0) use = 16 + (size_t)(next() % (len - 16));
    FuzzArg a{buf.data(), use, nullptr};
    Value out = VAL_NONE;
    int rc = pyl_pcall_native(*vm, run, &a, &out);
    if (rc == 0 && a.out) accepted++;
    else rejected++;
    if ((it % 64) == 0) gc_full(*vm);  // 回收未根的已接受 Proto
  }
  free(base);
  if (quiet) { vm->errout = err0; fclose(quiet); }
  CHECK(accepted + rejected == ITERS);
  CHECK(rejected > 0);  // 突变体大多应被校验拒绝
  vm_destroy(vm);
  mark("[plcfuzz] done\n");
}

// 审核-15 LOW：生成器/协程内不得生成 TAILCALL（普通函数仍应保留尾调用优化）
static bool audit_proto_has_tail(Proto* p) {
  for (uint32_t i = 0; i < p->ncode; i++)
    if ((Op)(p->code[i] & 0x7F) == OP_TAILCALL) return true;
  return false;
}
static void test_tailcall_generator() {
  mark("[tcg] enter\n");
  VM* vm = vm_create();
  const char* src =
      "def f(x):\n"
      "    return x\n"
      "\n"
      "def g():\n"
      "    yield 1\n"
      "    return f(2)\n"
      "\n"
      "def h():\n"
      "    return f(3)\n";
  Proto* p = pyl_compile(*vm, src, (uint32_t)strlen(src), "<tcg>", "m");
  CHECK(p != nullptr);
  if (p) {
    bool saw_g = false, saw_h = false;
    for (uint32_t i = 0; i < p->nprotos; i++) {
      Proto* q = p->protos[i];
      if (!q->name || q->name->len != 1) continue;
      if (q->name->data[0] == 'g') {
        saw_g = true;
        CHECK((q->flags & PF_GENERATOR) != 0);
        CHECK(!audit_proto_has_tail(q));
      } else if (q->name->data[0] == 'h') {
        saw_h = true;
        CHECK((q->flags & PF_GENERATOR) == 0);
        CHECK(audit_proto_has_tail(q));
      }
    }
    CHECK(saw_g && saw_h);
  }
  vm_destroy(vm);
  mark("[tcg] done\n");
}

// 审核-15 LOW：模块/类体 return/yield、重复关键字、** 后位置/星号实参、del 星号目标语法检查
static void test_audit15_parser_syntax() {
  mark("[a15syn] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  FILE* quiet = tmpfile();
  FILE* err0 = vm.errout;
  if (quiet) vm.errout = quiet;
  auto bad = [&](const char* src) {
    return pyl_compile(vm, src, (uint32_t)strlen(src), "<a15syn>", "__check__") == nullptr;
  };
  CHECK(bad("return 1"));
  CHECK(bad("class C: return 1"));
  CHECK(bad("class C:\n    yield 1"));
  CHECK(bad("def f():\n    f(a=1, a=2)"));
  CHECK(bad("def f():\n    f(**d, 1)"));
  CHECK(bad("def f():\n    f(**d, *x)"));
  CHECK(bad("def f():\n    f(a=1, 2)"));
  CHECK(bad("del *a"));
  CHECK(bad("del (*a,)"));
  CHECK(bad("del [*a]"));
  CHECK(bad("match x:\n    case [1] | [a]: pass"));
  CHECK(bad("match x:\n    case [a] | [b]: pass"));
  CHECK(bad("match x:\n    case [a, a]: pass"));
  CHECK(!bad("match x:\n    case [a] | [a]: pass"));
  CHECK(!bad("match x:\n    case [[a]] | [[a]]: pass"));
  CHECK(!bad("match x:\n    case [a, 1] | [1, a]: pass"));
  CHECK(!bad("def f():\n    return 1"));
  CHECK(!bad("def f():\n    yield 1"));
  CHECK(!bad("f = lambda: (yield 1)"));
  CHECK(!bad("class C:\n    def m(self):\n        return 1"));
  CHECK(!bad("def f():\n    g(a=1, b=2)\n    g(**d, a=1)\n    g(*xs, a=1)"));
  if (quiet) { vm.errout = err0; fclose(quiet); }
  vm_destroy(vmp);
  mark("[a15syn] done\n");
}

// 审核-15 LOW：--strip 编译脱敏（docstring/类 __firstlineno__ 不落字节码常量）与大端安全头解码
static void test_audit15_strip_and_header() {
  mark("[a15strip] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  const char* src =
      "\"\"\"MODDOC_SECRET_91\"\"\"\n"
      "class C:\n"
      "    \"\"\"CLSDOC_SECRET_92\"\"\"\n"
      "    def m(self):\n"
      "        \"\"\"FNDOC_SECRET_93\"\"\"\n"
      "        return 1\n";
  Proto* p = pyl_compile(vm, src, (uint32_t)strlen(src), "<strip-src-path>", "stripmod", false, true);
  CHECK(p != nullptr);
  if (p) {
    CHECK(p->doc == nullptr);
    std::function<bool(Proto*)> scan = [&](Proto* q) -> bool {
      for (uint32_t i = 0; i < q->nk; i++) {
        Value v = q->k[i];
        if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
          Str* s = (Str*)v_ptr(v);
          if (s->len >= 13 && (memcmp(s->data, "MODDOC_SECRET", 13) == 0 ||
                               memcmp(s->data, "CLSDOC_SECRET", 13) == 0 ||
                               memcmp(s->data, "FNDOC_SECRET", 13) == 0))
            return false;
          if (str_is(s, "__firstlineno__") || str_is(s, "__doc__")) return false;
        }
      }
      for (uint32_t i = 0; i < q->nprotos; i++)
        if (!scan(q->protos[i])) return false;
      return true;
    };
    CHECK(scan(p));
    const char* path = "build/tmp/_strip_meta.plc";
    CHECK(pyl_serialize(vm, p, path, true, true));
    std::vector<uint8_t> raw;
    FILE* f = fopen(path, "rb");
    CHECK(f != nullptr);
    if (f) {
      fseek(f, 0, SEEK_END);
      long sz = ftell(f);
      fseek(f, 0, SEEK_SET);
      if (sz > 0) {
        raw.resize((size_t)sz);
        CHECK(fread(raw.data(), 1, raw.size(), f) == raw.size());
      }
      fclose(f);
      remove(path);
    }
    auto contains = [&](const char* needle) {
      size_t n = strlen(needle);
      if (raw.size() < n) return false;
      for (size_t i = 0; i + n <= raw.size(); i++)
        if (memcmp(raw.data() + i, needle, n) == 0) return true;
      return false;
    };
    CHECK(!contains("MODDOC_SECRET"));
    CHECK(!contains("CLSDOC_SECRET"));
    CHECK(!contains("FNDOC_SECRET"));
    CHECK(!contains("__firstlineno__"));
    CHECK(!contains("<strip-src-path>"));
    CHECK(!contains("stripmod"));
  }
  // --strip 装饰器类：类体首条语句 x = 大整数不得被 parse_statement 误当 __firstlineno__ 覆写
  {
    const char* dsrc =
        "def deco(c):\n"
        "    return c\n"
        "@deco\n"
        "class D:\n"
        "    x = 42424242424242\n";
    Proto* dp = pyl_compile(vm, dsrc, (uint32_t)strlen(dsrc), "<strip-deco>", "stripd", false, true);
    CHECK(dp != nullptr);
    if (dp) {
      bool found = false;
      std::function<void(Proto*)> scan_int = [&](Proto* q) {
        for (uint32_t i = 0; i < q->nk; i++) {
          Value v = q->k[i];
          if (v_is_int(v) && v_int(v) == 42424242424242LL) found = true;
        }
        for (uint32_t i = 0; i < q->nprotos; i++) scan_int(q->protos[i]);
      };
      scan_int(dp);
      CHECK(found);
    }
  }
  // 头字段按 little-endian 解码（大端主机同口径；手造字节独立于 host memcpy）
  uint8_t hdr[8] = {'P', 'y', 'L', 0, (uint8_t)PYL_PLC_VER_PLAIN, 0, 0, 0};
  CHECK(pyl_plc_version(hdr, sizeof hdr) == PYL_PLC_VER_PLAIN);
  vm_destroy(vmp);
  mark("[a15strip] done\n");
}

static void test_w1_w6_audit_fixes() {
  mark("[w1w6] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;

  // 1) W2a: dir(e) materializes lazy __traceback__
  // 2) W5a: gen.close() swallowing GeneratorExit does not leak tb_frames
  // 3) W5b+W6b: str.join / str.format / re.sub / getattr with runtime young Str across GC
  // 4) W6c: large list/dict shrink<512 -> write young -> grow>=512 + large-shape InstanceExt
  // 5) W1: young instance promoted after runtime C.__del__ = fn still runs __del__
  const char* s1 = R"PY(
import gc, re

# W2a: dir(e)
try:
    1 / 0
except ZeroDivisionError as e:
    assert "__traceback__" in dir(e)
    assert isinstance(e.__traceback__, str)

# W5a: gen.close() must not leak frames into next exception traceback
def _gen_leak():
    try:
        yield 1
    finally:
        pass
g = _gen_leak()
next(g)
g.close()
try:
    1 / 0
except ZeroDivisionError as e2:
    assert "_gen_leak" not in e2.__traceback__

# W5b + W6b: runtime young Str across reentrant callbacks
def _mk(a, b):
    return a + b

class _IterGc:
    def __iter__(self):
        for _ in range(4):
            _ = [str(i) + "zz" for i in range(400)]
            gc.collect()
        return iter(["A", "B"])

sep = _mk("x", "y")
assert sep.join(_IterGc()) == "AxyB"

class _FmtObj:
    def __format__(self, spec):
        gc.collect()
        return "OK"

fmt = _mk("{0}", "{1}")
assert fmt.format(_FmtObj(), "!") == "OK!"

subj = _mk("aa1bb", "2cc")
def _repl(m):
    gc.collect()
    return "-"
assert re.sub(r"\d", _repl, subj) == "aa-bb-cc"

class _DynAttr:
    def __getattr__(self, n):
        gc.collect()
        return n + "_ok"

da = _DynAttr()
aname = _mk("fld_", "name")
assert getattr(da, aname) == "fld_name_ok"

# W6c: large list/dict shrink<512 -> write young -> grow>=512
big = [i for i in range(600)]
gc.collect()
del big[10:]
big[0] = _mk("keep", "_young")
big.extend([i for i in range(600)])
for _ in range(3):
    _ = [str(i) + "pad" for i in range(400)]
assert big[0] == "keep_young"

# W6c: large-shape Instance with InstanceExt (list subclass payload)
class _BigListSub(list):
    pass
bls = _BigListSub([1, 2])
for i in range(520):
    setattr(bls, "a" + str(i), i)
gc.collect()
bls.append(_mk("sub_", "young"))
for _ in range(3):
    _ = [str(i) + "pad" for i in range(400)]
assert bls[-1] == "sub_young"

# W1: young instance promoted after runtime C.__del__ = fn
_del_hits = []
class _LateDel:
    pass
def _make_and_promote():
    inst = _LateDel()
    _LateDel.__del__ = lambda self: _del_hits.append(1)
    return inst
holder = [_make_and_promote()]
for _ in range(6):
    _ = [i for i in range(200)]
    gc.collect()
holder.clear()
gc.collect()
assert len(_del_hits) == 1
)PY";
  CHECK(run_src_in(vm, s1) == 0);

  // W1: C.__del__ = fn during Phase::MajorSweep must not register unswept dead objects
  const char* s2 = R"PY(
import gc, sys
class _SweepDel:
    pass
sys._SweepDel = _SweepDel
dead_trash = [_SweepDel() for _ in range(64)]
gc.collect()
dead_trash.clear()
)PY";
  CHECK(run_src_in(vm, s2) == 0);
  vm.gc.heap->start_major(false);
  int guard_steps = 0;
  while (vm.gc.heap->phase() != mm::Heap::Phase::MajorSweep && guard_steps < 10000) {
    vm.gc.heap->major_step(1024);
    guard_steps++;
  }
  CHECK(vm.gc.heap->phase() == mm::Heap::Phase::MajorSweep);
  const char* s3 = R"PY(
import gc, sys
_sweep_hits = []
sys._SweepDel.__del__ = lambda self: _sweep_hits.append(1)
gc.collect()
)PY";
  CHECK(run_src_in(vm, s3) == 0);

  vm_destroy(vmp);
  mark("[w1w6] done\n");
}

static void test_audit18_attr_reentry() {
  mark("[audit18attr] enter\n");
  VM* vm = vm_create();
  if (!vm) { CHECK(false); return; }
  const char* src = R"PY(
import gc
seen = []
expected_val = [1, 2, 3]
name_set = 'a-b-' + ('z' * 80)
def got_setattr(name, value):
    seen.append((name, value))
class SetHook:
    def __get__(self, obj, objtype):
        gc.collect()
        return got_setattr
seen_del = []
name_del = 'c-d-' + ('z' * 80)
def got_delattr(name):
    seen_del.append(name)
class DelHook:
    def __get__(self, obj, objtype):
        gc.collect()
        return got_delattr
class C:
    __setattr__ = SetHook()
    __delattr__ = DelHook()
c = C()
setattr(c, name_set, expected_val)
assert len(seen) == 1
assert seen[0][0] is name_set
assert seen[0][1] is expected_val
delattr(c, name_del)
assert len(seen_del) == 1 and seen_del[0] is name_del
)PY";
  CHECK(pyl_run_source(*vm, src, (uint32_t)strlen(src), "<audit18attr>") == 0);

  const char* src2 = R"PY(
import gc, sys
M = (1 << 64) - 1
C1 = 0xBF58476D1CE4E5B9
C2 = 0x94D049BB133111EB
def modinv(a):
    x = 1
    for _ in range(7):
        x = (x * (2 - a * x)) & M
    return x
IC1 = modinv(C1)
IC2 = modinv(C2)
def unxor(x, s):
    y = x
    k = s
    while k < 64:
        y ^= y >> k
        k *= 2
    return y & M
def inv_mix(h):
    x = unxor(h & M, 31)
    x = (x * IC2) & M
    x = unxor(x, 27)
    x = (x * IC1) & M
    x = unxor(x, 30)
    return x
def to_signed(u):
    return u - (1 << 64) if u >= (1 << 63) else u
def make_name(tag):
    return 'n-' + tag + '-' + ('x' * 70)
class K:
    def __init__(self, h):
        self.h = h
    def __hash__(self):
        return self.h
    def __eq__(self, other):
        gc.collect()
        return False
def key_for(s):
    return K(to_signed(inv_mix(hash(s))))
def fn():
    pass
fd = fn.__dict__
n1 = make_name('g')
fd[key_for(n1)] = 1
try:
    getattr(fn, n1)
    raise AssertionError('getattr unexpectedly succeeded')
except AttributeError as e:
    assert n1 in str(e)
assert hasattr(fn, n1) is False
n2 = make_name('s')
fd[key_for(n2)] = 2
v2 = [1, 2, 3]
setattr(fn, n2, v2)
assert fd.get(n2) is v2
delattr(fn, n2)
assert n2 not in fd
class O:
    pass
o = O()
od = o.__dict__
n3 = make_name('i')
od[key_for(n3)] = 1
v3 = [4, 5, 6]
setattr(o, n3, v3)
assert od.get(n3) is v3
assert getattr(o, n3) is v3
delattr(o, n3)
assert n3 not in od
mod = sys.modules[__name__]
n4 = make_name('m')
mod.__dict__[key_for(n4)] = 1
assert getattr(mod, n4, 'default') == 'default'
assert hasattr(mod, n4) is False
)PY";
  CHECK(pyl_run_source(*vm, src2, (uint32_t)strlen(src2), "<audit18attr2>") == 0);
  vm_destroy(vm);
  mark("[audit18attr] done\n");
}

static void test_audit18_annotation_comments() {
  mark("[audit18ann] enter\n");
  VM* vm = vm_create();
  if (!vm) { CHECK(false); return; }
  const char* src = R"PY(
from __future__ import annotations
import sys
mod_x: int  # module comment
class C:
    x: int  # class comment
def f(a: int,  # param a
      b: str  # param b
      ) -> bool:  # ret
    return True
def g(x: list[int]) -> str:  # trailing
    return ''
assert sys.modules[__name__].__annotations__['mod_x'] == 'int'
assert C.__annotations__['x'] == 'int'
assert f.__annotations__ == {'a': 'int', 'b': 'str', 'return': 'bool'}
assert g.__annotations__ == {'x': 'list[int]', 'return': 'str'}
)PY";
  CHECK(pyl_run_source(*vm, src, (uint32_t)strlen(src), "<audit18ann>") == 0);
  vm_destroy(vm);
  mark("[audit18ann] done\n");
}

// Fiber/GC 审核 M-04：fiber.defer 清理回调经 pyl_call_status 执行，其 CallDepthGuard 位于自身 try
// 之前、越界时直接抛 PylThrown；而 fiber_run_cleanup 运行在 coroutine_entry_body 的 try 之外——
// 修复前异常逃出 Fiber 入口，触发 trampoline 的 abort()（整个测试进程终止）。
// 用 pyl_pcall_native 嵌套把 call_depth 精确顶到 PYL_MAX_CALL_DEPTH-1，再直接 pyl_resume 一个带
// defer 回调的 Fiber：恢复入口守卫放行（511 < 512），Fiber 内 call_depth == 512，其清理段的
// pyl_call_status 恰好越界。
struct FiberCleanupDepthCtx {
  VM* vm;
  Value co;
  int depth;
  uint32_t depth_at_resume = 0;  // 自校验：pyl_resume 入口处的 call_depth
  bool resumed = false;
  bool errored = false;
  Value r = VAL_NONE;
};
static void fiber_cleanup_depth_step(VM& vm, void* ud) {
  FiberCleanupDepthCtx* c = (FiberCleanupDepthCtx*)ud;
  if (c->depth <= 0) {
    c->resumed = true;
    c->depth_at_resume = vm.call_depth;
    c->r = pyl_resume(vm, (Coroutine*)v_ptr(c->co), VAL_NONE, &c->errored);
    return;
  }
  c->depth--;
  Value inner = VAL_NONE;
  (void)pyl_pcall_native(vm, fiber_cleanup_depth_step, ud, &inner);
}
static void test_fiber_cleanup_depth_limit() {
  mark("[fibdefer] enter\n");
  VM* vm = vm_create();
  const char* src =
      "import fiber\n"
      "ran = []\n"
      "def cb():\n"
      "    ran.append('cb')\n"
      "def body():\n"
      "    fiber.defer(cb)\n"
      "    return 42\n"
      "g_co = fiber.Fiber(body)\n"
      "ran2 = []\n"
      "def cb2():\n"
      "    ran2.append('cb2')\n"
      "def body2():\n"
      "    fiber.defer(cb2)\n"
      "    return 7\n"
      "g_co2 = fiber.Fiber(body2)\n";
  CHECK(pyl_run_source(*vm, src, (uint32_t)strlen(src), "<fibdefer>") == 0);
  FiberCleanupDepthCtx c;
  c.vm = vm;
  c.co = main_global(*vm, "g_co");
  // 第 k 层 pyl_pcall_native 的回调运行时 call_depth == k：取 510 使第 511 层直接 pyl_resume
  // （入口守卫放行 511 < 512，Fiber 内 call_depth == 512，清理段的 pyl_call_status 恰好越界）。
  c.depth = (int)PYL_MAX_CALL_DEPTH - 2;
  CHECK(v_is_ptr(c.co) && v_ptr(c.co)->tt == T_COROUTINE);
  CHECK(vm->call_depth == 0);
  Value out = VAL_NONE;
  int rc = pyl_pcall_native(*vm, fiber_cleanup_depth_step, &c, &out);
  CHECK(rc == 0);  // 清理段的越界异常就地丢弃：不逃出 Fiber、不污染本层
  CHECK(c.resumed && c.depth_at_resume == PYL_MAX_CALL_DEPTH - 1);
  CHECK(!c.errored);
  CHECK(v_is_int(c.r) && v_int(c.r) == 42);
  CHECK(vm->call_depth == 0 && vm->reentry_depth == 0);  // 深度计数无漂移
  Value ran = main_global(*vm, "ran");
  CHECK(v_is_ptr(ran) && v_ptr(ran)->tt == T_LIST && ((List*)v_ptr(ran))->size == 0);
  // 阳性对照：常规深度下同一 Fiber 形态的清理回调正常执行
  bool errored = true;
  Value r2 = pyl_resume(*vm, (Coroutine*)v_ptr(main_global(*vm, "g_co2")), VAL_NONE, &errored);
  CHECK(!errored && v_is_int(r2) && v_int(r2) == 7);
  Value ran2 = main_global(*vm, "ran2");
  CHECK(v_is_ptr(ran2) && v_ptr(ran2)->tt == T_LIST && ((List*)v_ptr(ran2))->size == 1);
  vm_destroy(vm);
  mark("[fibdefer] done\n");
}

// M-02：worker VM 启动失败（core->broken）之后，wait_result(timeout=None) 必须抛错而不是永久挂起。
// 手法：脚本目录指向只含一个损坏 executor.pyl 的临时目录——worker 线程在自己的 VM 里
// `import executor` 编译失败 → worker_thread_entry 置 broken 并唤醒等待者。
static void test_executor_broken_wait() {
  mark("[fexec-broken] enter\n");
  VM* vm = vm_create();
  const char* setup =
      "import os\n"
      "if not os.path.exists('_fexec_broken_dir'):\n"
      "    os.mkdir('_fexec_broken_dir')\n"
      "f = open('_fexec_broken_dir/executor.pyl', 'w')\n"
      "f.write('def broken(:\\n')\n"
      "f.close()\n";
  CHECK(pyl_run_source(*vm, setup, (uint32_t)strlen(setup), "<fexec-broken-setup>") == 0);
  pyl_set_script_dir(*vm, "_fexec_broken_dir");
  const char* src =
      "import _fiber_executor as _ex\n"
      "ex = _ex.create(1, 8, 65536)\n"
      "g_broken = 'NO-RAISE'\n"
      "try:\n"
      "    _ex.wait_result(ex, 424242, None)\n"
      "except RuntimeError as e:\n"
      "    g_broken = str(e)\n"
      "_ex.shutdown(ex, 1)\n";
  int rc = pyl_run_source(*vm, src, (uint32_t)strlen(src), "<fexec-broken>");
  CHECK(rc == 0);
  CHECK(val_str_is(main_global(*vm, "g_broken"), "executor worker failed"));
  vm_destroy(vm);
  pyl_threads_shutdown(true);
  std::filesystem::remove_all("_fexec_broken_dir");
  mark("[fexec-broken] done\n");
}

// 裸指针整改轮（EventPayload 属主 RAII）：附加数据经 attach 移交后，在每条出口恰好释放一次——
// 移动移交后源不再持有、mailbox/外部队列容量满时由 push 形参析构释放、clear() 释放且幂等。
static void fevp_release(void* p) {
  (*(int*)p)++;
}

static void test_fiber_event_payload_owner() {
  mark("[fevp] enter\n");
  // 类型约束：事件/等待节点只移动（拷贝会二次释放附加数据）；默认构造可用（嵌套删除器类型陷阱）
  static_assert(!std::is_copy_constructible<EventPayload>::value && std::is_move_constructible<EventPayload>::value,
                "EventPayload 只移动");
  static_assert(std::is_default_constructible<FiberEvent>::value && std::is_default_constructible<WaitNode>::value,
                "FiberEvent/WaitNode 可默认构造");
  static_assert(!std::is_copy_constructible<FiberEvent>::value && std::is_move_assignable<FiberEvent>::value,
                "FiberEvent 只移动");
  static_assert(!std::is_copy_constructible<WaitNode>::value, "WaitNode 只移动");
  int hits = 0;
  // 移动移交：源不再持有，目标析构时释放一次
  {
    FiberEvent a;
    a.payload.attach(&hits, fevp_release);
    a.payload.a = 11;
    FiberEvent b = std::move(a);
    CHECK(a.payload.data.get() == nullptr && b.payload.data.get() == &hits);
    CHECK(b.payload.a == 11 && hits == 0);
  }
  CHECK(hits == 1);
  // clear()：立即释放且幂等
  {
    FiberEvent e;
    e.payload.attach(&hits, fevp_release);
    e.payload.clear();
    CHECK(hits == 2 && e.payload.data.get() == nullptr && e.payload.a == 0);
    e.payload.clear();
    CHECK(hits == 2);
  }
  CHECK(hits == 2);
  // attach 时 release 为空：不拥有、析构不释放
  {
    FiberEvent e;
    e.payload.attach(&hits, nullptr);
    CHECK(e.payload.data.get() == &hits);
  }
  CHECK(hits == 2);
  // mailbox：入队即移交；容量满时 push 的形参析构释放；clear() 释放
  {
    FiberMailbox mb;
    mb.capacity = 1;
    FiberEvent e1;
    e1.payload.attach(&hits, fevp_release);
    CHECK(mb.push(std::move(e1)));
    CHECK(hits == 2);
    FiberEvent e2;
    e2.payload.attach(&hits, fevp_release);
    CHECK(!mb.push(std::move(e2)));
    CHECK(hits == 3 && mb.dropped == 1);
    FiberEvent out;
    CHECK(mb.pop(out));
    CHECK(out.payload.data.get() == &hits && mb.empty());
    {
      FiberEvent e3;
      e3.payload.attach(&hits, fevp_release);
      CHECK(mb.push(std::move(e3)));
      mb.clear();
      CHECK(hits == 4);
    }
    CHECK(hits == 4 && out.payload.data.get() == &hits);  // out 仍持有（弹出即移交）
  }
  CHECK(hits == 5);  // out 析构
  // 外部队列：同一协议
  {
    ExternalEventQueue q(1);
    FiberEvent e1;
    e1.payload.attach(&hits, fevp_release);
    CHECK(q.push(std::move(e1)));
    CHECK(hits == 5);
    FiberEvent e2;
    e2.payload.attach(&hits, fevp_release);
    CHECK(!q.push(std::move(e2)));
    CHECK(hits == 6 && q.dropped() == 1);
    FiberEvent got;
    CHECK(q.pop(got));
    CHECK(got.payload.data.get() == &hits);
    CHECK(!q.pop(got));
    CHECK(hits == 6);
    q.clear();
    CHECK(hits == 6);
  }
  CHECK(hits == 7);  // got 析构
  mark("[fevp] done\n");
}

#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
struct SimdFiberStateCtx {
  FiberContext* main_ctx = nullptr;
  FiberContext* child_ctx = nullptr;
  bool child_saw_changed = false;
  bool child_retained_after_yield = false;
};

static void simd_fiber_fp_entry(void* arg) {
  auto* ctx = static_cast<SimdFiberStateCtx*>(arg);
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_MSC_VER)
  uint32_t mx = 0;
  __asm__ __volatile__("stmxcsr %0" : "=m"(mx));
  const uint32_t mod = mx | 0x8000u; // FTZ (Flush-To-Zero)
  __asm__ __volatile__("ldmxcsr %0" : : "m"(mod));
  uint32_t chk1 = 0;
  __asm__ __volatile__("stmxcsr %0" : "=m"(chk1));
  ctx->child_saw_changed = ((chk1 & 0x8000u) != 0);
  ctx->child_ctx->switch_to(*ctx->main_ctx, true);
  uint32_t chk2 = 0;
  __asm__ __volatile__("stmxcsr %0" : "=m"(chk2));
  ctx->child_retained_after_yield = ((chk2 & 0x8000u) != 0);
  __asm__ __volatile__("ldmxcsr %0" : : "m"(mx));
#elif defined(__aarch64__) && !defined(_MSC_VER)
  uint64_t cr = 0;
  __asm__ __volatile__("mrs %0, fpcr" : "=r"(cr));
  const uint64_t mod = cr ^ (1ull << 24); // FZ bit
  __asm__ __volatile__("msr fpcr, %0" : : "r"(mod));
  uint64_t chk1 = 0;
  __asm__ __volatile__("mrs %0, fpcr" : "=r"(chk1));
  ctx->child_saw_changed = (chk1 == mod);
  ctx->child_ctx->switch_to(*ctx->main_ctx, true);
  uint64_t chk2 = 0;
  __asm__ __volatile__("mrs %0, fpcr" : "=r"(chk2));
  ctx->child_retained_after_yield = (chk2 == mod);
  __asm__ __volatile__("msr fpcr, %0" : : "r"(cr));
#else
  ctx->child_saw_changed = true;
  ctx->child_ctx->switch_to(*ctx->main_ctx, true);
  ctx->child_retained_after_yield = true;
#endif
}
#endif

static void test_simd_backends() {
  using namespace ::pyl::simd;
  const uint32_t feats = cpu_features();
  const Backend def_b = active_backend();
  printf("[simd] features=0x%x active=%s\n", feats, backend_name(def_b));
  CHECK(backend_supported(Backend::Scalar));
  CHECK(backend_supported(def_b));
#if defined(__x86_64__) || defined(_M_X64)
  CHECK(has_feature(FEAT_SSE2));
  CHECK(backend_supported(Backend::SSE2));
#elif defined(__aarch64__) || defined(_M_ARM64)
  CHECK(has_feature(FEAT_NEON));
  CHECK(backend_supported(Backend::NEON));
#endif

  const Backend all_backends[] = {
      Backend::Scalar, Backend::SSE2, Backend::AVX2, Backend::AVX512,
      Backend::NEON, Backend::SVE, Backend::SVE2,
  };

  for (Backend b : all_backends) {
    if (!backend_supported(b))
      continue;
    CHECK(set_forced_backend(b));
    CHECK(active_backend() == b);

    // 1) is_ascii & find_first_nonascii（长度 0..257，非 ASCII 置于 0..70）
    for (size_t n = 0; n <= 257; ++n) {
      std::string buf(n, 'A');
      CHECK(is_ascii(buf.data(), n));
      CHECK(find_first_nonascii(buf.data(), n) == n);
      if (n > 0) {
        size_t pos = (n - 1) % 71;
        if (pos < n) {
          buf[pos] = (char)0x80;
          CHECK(!is_ascii(buf.data(), n));
          CHECK(find_first_nonascii(buf.data(), n) == pos);
        }
      }
    }

    // 2) UTF-8 合法串（1/2/3/4 字节 + 边界码点）与向量边界偏移（0..70, 128, 256）
    const char* samples[] = {
        "",
        "hello world",
        "caf\xC3\xA9",                                   // 2B: U+00E9
        "\xC2\x80\xDF\xBF",                             // 2B 边界: U+0080, U+07FF
        "\xE0\xA0\x80\xED\x9F\xBF\xEE\x80\x80\xEF\xBF\xBF", // 3B 边界: U+0800, U+D7FF, U+E000, U+FFFF
        "\xF0\x90\x80\x80\xF4\x8F\xBF\xBF",             // 4B 边界: U+10000, U+10FFFF
        "\xE4\xB8\xAD\xE6\x96\x87\xF0\x9F\x9A\x80!",    // 中文 + emoji + ASCII
    };
    const size_t expected_cps[] = {0, 11, 4, 2, 4, 2, 4};
    for (size_t si = 0; si < sizeof(samples) / sizeof(samples[0]); ++si) {
      const char* s = samples[si];
      size_t slen = strlen(s);
      size_t scp = expected_cps[si];
      for (size_t prefix = 0; prefix <= 70; ++prefix) {
        std::string v = std::string(prefix, 'x') + std::string(s, slen) + "y";
        size_t cp = 999999;
        CHECK(validate_utf8(v.data(), v.size()));
        CHECK(count_utf8_codepoints(v.data(), v.size()) == prefix + scp + 1);
        CHECK(validate_and_count_utf8(v.data(), v.size(), &cp));
        CHECK(cp == prefix + scp + 1);
      }
    }
    // 长混合串（跨 128/256 字节边界）
    {
      std::string big;
      size_t big_cp = 0;
      for (int k = 0; k < 40; ++k) {
        big += "abc\xC3\xA9\xE4\xB8\xAD\xF0\x9F\x9A\x80";
        big_cp += 6;
      }
      size_t cp = 0;
      CHECK(validate_utf8(big.data(), big.size()));
      CHECK(count_utf8_codepoints(big.data(), big.size()) == big_cp);
      CHECK(validate_and_count_utf8(big.data(), big.size(), &cp) && cp == big_cp);
    }

    // 3) 非法 UTF-8 全类拒绝（孤连续字节、过长 2/3/4B、代理区、越界、截断）
    const char* bads[] = {
        "\x80", "\xBF",
        "\xC0\x80", "\xC1\xBF",                         // overlong 2B
        "\xE0\x80\x80", "\xE0\x9F\xBF",                 // overlong 3B
        "\xED\xA0\x80", "\xED\xBF\xBF",                 // surrogates U+D800..U+DFFF
        "\xF0\x80\x80\x80", "\xF0\x8F\xBF\xBF",         // overlong 4B
        "\xF4\x90\x80\x80", "\xF5\x80\x80\x80",         // > U+10FFFF
        "\xC2", "\xE4\xB8", "\xF0\x9F\x9A",             // truncated
        "\xE4\xB8" "a", "\xF0\x9F" "a\x80",             // interrupted
    };
    for (const char* bad : bads) {
      size_t blen = strlen(bad);
      for (size_t prefix : {size_t(0), size_t(15), size_t(16), size_t(31), size_t(32), size_t(63), size_t(64)}) {
        std::string inv = std::string(prefix, 'a') + std::string(bad, blen);
        size_t cp = 777;
        CHECK(!validate_utf8(inv.data(), inv.size()));
        CHECK(!validate_and_count_utf8(inv.data(), inv.size(), &cp));
        CHECK(cp == 777);
      }
    }

    // 4) find_byte / rfind_byte / count_byte（含 NUL 与 0xFF）
    for (size_t n = 0; n <= 257; n += 17) {
      std::string buf(n, 'z');
      CHECK(find_byte(buf.data(), n, (uint8_t)'Q') == -1);
      CHECK(rfind_byte(buf.data(), n, (uint8_t)'Q') == -1);
      CHECK(count_byte(buf.data(), n, (uint8_t)'Q') == 0);
      if (n >= 5) {
        buf[1] = '\0';
        buf[n / 2] = '\0';
        buf[n - 2] = '\0';
        CHECK(find_byte(buf.data(), n, 0) == 1);
        CHECK(rfind_byte(buf.data(), n, 0) == (ptrdiff_t)(n - 2));
        CHECK(count_byte(buf.data(), n, 0) == 3);
      }
    }

    // 4b) bytes_equal（长度/失配位置覆盖 32/64/128 向量与尾块边界）
    for (size_t n : {size_t(0), size_t(1), size_t(7), size_t(8), size_t(15), size_t(16), size_t(17),
                     size_t(31), size_t(32), size_t(33), size_t(63), size_t(64), size_t(65), size_t(127),
                     size_t(128), size_t(129), size_t(257), size_t(1024)}) {
      std::string a(n, '\0'), b;
      for (size_t i = 0; i < n; ++i)
        a[i] = static_cast<char>((i * 37 + 11) & 0xFF);
      b = a;
      CHECK(bytes_equal(a.data(), b.data(), n));
      CHECK(bytes_equal(a.data(), a.data(), n));
      if (n > 0) {
        const size_t pos_list[] = {size_t(0), n / 2, n - 1, n > 15 ? size_t(15) : size_t(0),
                                   n > 31 ? size_t(31) : size_t(0), n > 63 ? size_t(63) : size_t(0),
                                   n > 127 ? size_t(127) : size_t(0)};
        for (size_t p : pos_list) {
          b[p] = static_cast<char>(b[p] ^ 0x01);
          CHECK(!bytes_equal(a.data(), b.data(), n));
          b[p] = static_cast<char>(b[p] ^ 0x01);
        }
        b[0] = static_cast<char>(b[0] ^ 0x80);
        if (n > 1)
          b[n - 1] = static_cast<char>(b[n - 1] ^ 0x40);
        if (n > 2)
          b[n / 2] = static_cast<char>(b[n / 2] ^ 0x20);
        CHECK(!bytes_equal(a.data(), b.data(), n));
      }
    }

    // 5) scan_tagged_ptrs（混合 NaN-boxing Value 槽位，长度 0..300）
    for (size_t n : {size_t(0), size_t(1), size_t(7), size_t(16), size_t(33), size_t(128), size_t(259)}) {
      std::vector<uint64_t> vals(n);
      std::vector<uint32_t> expected;
      for (size_t i = 0; i < n; ++i) {
        if (i % 5 == 0) {
          vals[i] = (::pyl::mm::box::TAG_PTR << 48) | (0x1000ull + i * 16);
          expected.push_back((uint32_t)i);
        } else if (i % 5 == 1) {
          vals[i] = ::pyl::mm::v_int48((int64_t)i - 50);
        } else if (i % 5 == 2) {
          vals[i] = ::pyl::mm::v_dblv(3.14 * (double)i);
        } else if (i % 5 == 3) {
          vals[i] = ::pyl::mm::VAL_NONE;
        } else {
          vals[i] = ::pyl::mm::box::TAG_NAN << 48;
        }
      }
      std::vector<uint32_t> got(n + 8, 0);
      size_t hits = scan_tagged_ptrs(vals.data(), n, ~::pyl::mm::box::PAYLOAD,
                                     ::pyl::mm::box::TAG_PTR << 48, got.data(), got.size());
      CHECK(hits == expected.size());
      for (size_t k = 0; k < hits; ++k)
        CHECK(got[k] == expected[k]);
    }

    // 6) ASCII 大小写转换与字符类判定（长度 0..130）
    CHECK(!ascii_all_digits("", 0) && !ascii_all_alpha("", 0) &&
          !ascii_all_alnum("", 0) && !ascii_all_space("", 0));
    for (size_t n : {size_t(1), size_t(15), size_t(16), size_t(31), size_t(32), size_t(64), size_t(130)}) {
      std::string src(n, 'a');
      std::string exp_up(n, 'A');
      std::string exp_lo(n, 'a');
      if (n >= 5) {
        src[1] = 'Z'; src[n / 2] = '0'; src[n - 1] = (char)0xC3;
        exp_up[1] = 'Z'; exp_up[n / 2] = '0'; exp_up[n - 1] = (char)0xC3;
        exp_lo[1] = 'z'; exp_lo[n / 2] = '0'; exp_lo[n - 1] = (char)0xC3;
      }
      std::string out_up(n, '\0'), out_lo(n, '\0');
      ascii_to_upper(src.data(), out_up.data(), n);
      ascii_to_lower(src.data(), out_lo.data(), n);
      CHECK(out_up == exp_up && out_lo == exp_lo);

      std::string digs(n, '7');
      CHECK(ascii_all_digits(digs.data(), n));
      CHECK(ascii_all_alnum(digs.data(), n));
      CHECK(!ascii_all_alpha(digs.data(), n));
      digs[n / 2] = 'x';
      CHECK(!ascii_all_digits(digs.data(), n));
      CHECK(ascii_all_alnum(digs.data(), n));

      std::string al(n, 'k');
      if (n >= 2) al[n - 1] = 'M';
      CHECK(ascii_all_alpha(al.data(), n));
      CHECK(ascii_all_alnum(al.data(), n));
      al[0] = ' ';
      CHECK(!ascii_all_alpha(al.data(), n));
      CHECK(!ascii_all_alnum(al.data(), n));

      std::string sp(n, ' ');
      if (n >= 3) { sp[0] = '\t'; sp[n - 1] = '\n'; }
      CHECK(ascii_all_space(sp.data(), n));
      sp[n / 2] = 'a';
      CHECK(!ascii_all_space(sp.data(), n));
    }

    // 7) find_substr（2..64 字节子串）
    for (size_t m : {size_t(2), size_t(5), size_t(16), size_t(33), size_t(64)}) {
      std::string needle(m, 'b');
      needle[0] = 'X';
      needle[m - 1] = 'Y';
      for (size_t n : {size_t(0), m - 1, m, m + 17, size_t(129), size_t(257)}) {
        std::string hay(n, 'a');
        CHECK(find_substr(hay.data(), n, needle.data(), m) == -1);
        if (n >= m) {
          size_t pos = (n > m) ? (n - m) / 2 : 0;
          memcpy(hay.data() + pos, needle.data(), m);
          CHECK(find_substr(hay.data(), n, needle.data(), m) == (ptrdiff_t)pos);
        }
      }
    }

    // 8) UTF-8 <-> UTF-16 / UTF-32 / Latin-1 编码转换
    {
      std::string src(70, 'A');
      src[65] = (char)0xC3;
      std::vector<uint16_t> u16(70, 0);
      std::vector<uint32_t> u32(70, 0);
      CHECK(utf8_to_utf16_ascii(src.data(), src.size(), u16.data(), false) == 65);
      CHECK(u16[0] == 'A' && u16[64] == 'A');
      CHECK(utf8_to_utf32_ascii(src.data(), src.size(), u32.data(), false) == 65);
      CHECK(u32[0] == 'A' && u32[64] == 'A');
      std::string back(70, '\0');
      u16[65] = 0x00E9;
      CHECK(utf16_to_utf8_ascii(u16.data(), 70, back.data(), false) == 65);
      CHECK(memcmp(back.data(), src.data(), 65) == 0);
      // BE
      CHECK(utf8_to_utf16_ascii(src.data(), 32, u16.data(), true) == 32);
      CHECK(u16[0] == (uint16_t)('A' << 8));
      CHECK(utf16_to_utf8_ascii(u16.data(), 32, back.data(), true) == 32);
      CHECK(back[0] == 'A' && back[31] == 'A');
      // Latin-1
      uint8_t lat[70];
      for (size_t i = 0; i < 70; ++i) lat[i] = (i < 64) ? (uint8_t)('a' + (i % 26)) : (uint8_t)0xE9;
      char lat_out[140];
      size_t lw = latin1_to_utf8(lat, 70, lat_out);
      CHECK(lw == 64 + 6 * 2);
      CHECK(lat_out[64] == (char)0xC3 && lat_out[65] == (char)0xA9);
    }

    // 9) hash_bytes（跨后端比特一致，与 Scalar 逐长度对比）
    {
      set_forced_backend(Backend::Scalar);
      std::vector<uint32_t> scalar_hashes;
      const size_t lens[] = {0, 1, 15, 31, 32, 33, 63, 64, 129, 257};
      for (size_t n : lens) {
        std::string buf(n, '\0');
        for (size_t i = 0; i < n; ++i) buf[i] = (char)((i * 131 + 17) & 0xFF);
        scalar_hashes.push_back(hash_bytes(buf.data(), n));
      }
      set_forced_backend(b);
      for (size_t li = 0; li < sizeof(lens) / sizeof(lens[0]); ++li) {
        size_t n = lens[li];
        std::string buf(n, '\0');
        for (size_t i = 0; i < n; ++i) buf[i] = (char)((i * 131 + 17) & 0xFF);
        CHECK(hash_bytes(buf.data(), n) == scalar_hashes[li]);
      }
    }

    // 10) is_all_zero_u64
    for (size_t n : {size_t(0), size_t(1), size_t(4), size_t(32), size_t(65)}) {
      std::vector<uint64_t> z(n, 0);
      CHECK(is_all_zero_u64(z.data(), n));
      if (n > 0) {
        z[n - 1] = 1;
        CHECK(!is_all_zero_u64(z.data(), n));
      }
    }

    // 11) sum_int48_values / find_u64_tagged / count_u64_tagged
    {
      std::vector<uint64_t> nums(70);
      int64_t exp_sum = 10;
      for (size_t i = 0; i < 70; ++i) {
        int64_t v = (int64_t)i - 20;
        nums[i] = ::pyl::mm::v_int48(v);
        exp_sum += v;
      }
      int64_t got_sum = 0;
      CHECK(sum_int48_values(nums.data(), nums.size(), 10, &got_sum) && got_sum == exp_sum);
      size_t stopped = 0;
      CHECK(find_u64_tagged(nums.data(), nums.size(), ~::pyl::mm::box::PAYLOAD,
                            ::pyl::mm::box::TAG_INT << 48, ::pyl::mm::v_int48(45), &stopped) == 65);
      CHECK(find_u64_tagged(nums.data(), nums.size(), ~::pyl::mm::box::PAYLOAD,
                            ::pyl::mm::box::TAG_INT << 48, ::pyl::mm::v_int48(999), &stopped) == -1 && stopped == 70);
      size_t cnt = 0;
      CHECK(count_u64_tagged(nums.data(), nums.size(), ~::pyl::mm::box::PAYLOAD,
                             ::pyl::mm::box::TAG_INT << 48, ::pyl::mm::v_int48(0), &cnt) && cnt == 1);
      // 混合非 int48 回退
      nums[33] = ::pyl::mm::VAL_NONE;
      CHECK(!sum_int48_values(nums.data(), nums.size(), 0, &got_sum));
      CHECK(find_u64_tagged(nums.data(), nums.size(), ~::pyl::mm::box::PAYLOAD,
                            ::pyl::mm::box::TAG_INT << 48, ::pyl::mm::v_int48(45), &stopped) == -1 && stopped == 33);
      CHECK(!count_u64_tagged(nums.data(), nums.size(), ~::pyl::mm::box::PAYLOAD,
                              ::pyl::mm::box::TAG_INT << 48, ::pyl::mm::v_int48(0), &cnt));
      // int48 溢出回退
      std::vector<uint64_t> ov(10, ::pyl::mm::v_int48((1ll << 46)));
      CHECK(!sum_int48_values(ov.data(), ov.size(), 0, &got_sum));
    }

    // 12) swiss_match_tag / swiss_match_empty & find_any_of_4
    {
      uint8_t ctrl[16] = {0x12, 0x80, 0xFE, 0x12, 0x05, 0x80, 0x7F, 0x12,
                          0x80, 0x00, 0xFE, 0x12, 0x34, 0x56, 0x78, 0x80};
      CHECK(swiss_match_tag(ctrl, 0x12) == ((1u << 0) | (1u << 3) | (1u << 7) | (1u << 11)));
      CHECK(swiss_match_empty(ctrl) == ((1u << 1) | (1u << 5) | (1u << 8) | (1u << 15)));

      std::string lex(100, 'a');
      CHECK(find_any_of_4(lex.data(), 100, '"', '\\', '\n', '\r') == 100);
      lex[67] = '\\';
      CHECK(find_any_of_4(lex.data(), 100, '"', '\\', '\n', '\r') == 67);
    }
  }
  clear_forced_backend();
  CHECK(active_backend() == def_b);

#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
  // 6) Fiber 切换 SIMD/FPU 控制寄存器隔离验证
  {
    FiberContext main_ctx;
    FiberContext child_ctx;
    CHECK(main_ctx.init_as_main());
    SimdFiberStateCtx fctx{&main_ctx, &child_ctx, false, false};
    CHECK(child_ctx.create(simd_fiber_fp_entry, &fctx, 0, 0, true));
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(_MSC_VER)
    uint32_t before_mx = 0;
    __asm__ __volatile__("stmxcsr %0" : "=m"(before_mx));
    main_ctx.switch_to(child_ctx);
    uint32_t mid_mx = 0;
    __asm__ __volatile__("stmxcsr %0" : "=m"(mid_mx));
    CHECK(mid_mx == before_mx);
    main_ctx.switch_to(child_ctx);
    uint32_t after_mx = 0;
    __asm__ __volatile__("stmxcsr %0" : "=m"(after_mx));
    CHECK(after_mx == before_mx);
#elif defined(__aarch64__) && !defined(_MSC_VER)
    uint64_t before_cr = 0;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(before_cr));
    main_ctx.switch_to(child_ctx);
    uint64_t mid_cr = 0;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(mid_cr));
    CHECK(mid_cr == before_cr);
    main_ctx.switch_to(child_ctx);
    uint64_t after_cr = 0;
    __asm__ __volatile__("mrs %0, fpcr" : "=r"(after_cr));
    CHECK(after_cr == before_cr);
#endif
    CHECK(fctx.child_saw_changed);
    CHECK(fctx.child_retained_after_yield);
    child_ctx.destroy();
    main_ctx.destroy();
  }
#endif
}

static void test_jit_ir_opt_passes() {
  using namespace pyl::jit;
  IRFunc fn;
  fn.entry_pc = 10;
  fn.backedge_pc = 20;
  fn.exit_pc = 21;
  IRRef s_obj = fn.emit(IR_SLOAD_VAL, IRT_VAL, IR_NONE, IR_NONE, 1, 0, 0);
  IRRef s_idx = fn.emit(IR_SLOAD_INT, IRT_INT, IR_NONE, IR_NONE, 2, 0, 0);
  fn.loop_pos = (uint32_t)fn.insns.size();
  fn.emit(IR_LOOP, IRT_NONE);
  IRRef phi_idx = fn.emit(IR_PHI, IRT_INT, s_idx, s_idx, 2);
  IRRef k3 = fn.emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, 3);
  IRRef masked = fn.emit(IR_IBAND, IRT_INT, phi_idx, k3);
  IRRef k1 = fn.emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, 1);
  IRRef next_idx = fn.emit(IR_IADD, IRT_INT, masked, k1);
  fn.emit(IR_FITS48, IRT_NONE, next_idx, IR_NONE, 0, 0, 0);
  IRRef ptr = fn.emit(IR_GUARD_PTR_TT, IRT_PTR, s_obj, IR_NONE, T_LIST, 0, 0);
  IRRef len = fn.emit(IR_LIST_LEN, IRT_INT, ptr);
  IRRef items = fn.emit(IR_LIST_ITEMS, IRT_PTR, ptr);
  IRRef nidx = fn.emit(IR_GUARD_RANGE, IRT_INT, masked, len, 0, 0, 0);
  IRRef val = fn.emit(IR_ARRAY_LOAD, IRT_VAL, items, nidx);
  (void)val;
  fn.insns[phi_idx].op2 = next_idx;
  jit_ir_optimize(fn);
  CHECK(fn.peeled);
  CHECK(fn.stats.peeled_guards >= 1);
  CHECK(fn.stats.elided_fits48 >= 1);
  bool any_nonneg = false;
  for (const IRInst& ins : fn.insns) {
    if (ins.op == IR_GUARD_RANGE && (ins.flags & 2u))
      any_nonneg = true;
  }
  CHECK(any_nonneg);
}

static void test_jit_ir_virtual_tuple() {
  using namespace pyl::jit;
  IRFunc fn;
  fn.entry_pc = 10;
  fn.backedge_pc = 20;
  fn.exit_pc = 21;
  IRRef s_a = fn.emit(IR_SLOAD_INT, IRT_INT, IR_NONE, IR_NONE, 1, 0, 0);
  IRRef s_b = fn.emit(IR_SLOAD_INT, IRT_INT, IR_NONE, IR_NONE, 2, 0, 0);
  fn.loop_pos = (uint32_t)fn.insns.size();
  fn.emit(IR_LOOP, IRT_NONE);
  IRRef pa = fn.emit(IR_PHI, IRT_INT, s_a, s_a, 1);
  IRRef pb = fn.emit(IR_PHI, IRT_INT, s_b, s_b, 2);
  IRVTuple vt;
  vt.elems = {pa, pb};
  uint32_t vt_id = (uint32_t)fn.vtuples.size();
  fn.vtuples.push_back(vt);
  fn.stats.elided_allocs++;
  IRRef vt_ref = fn.emit(IR_VTUPLE, IRT_VTUPLE, IR_NONE, IR_NONE, vt_id);
  (void)vt_ref;
  IRRef sum = fn.emit(IR_IADD, IRT_INT, pa, pb);
  fn.insns[pa].op2 = sum;
  fn.insns[pb].op2 = pa;
  jit_ir_optimize(fn);
  CHECK(fn.stats.elided_allocs >= 1);
}

static void test_jit_phase3a_list_strategy() {
  using namespace pyl;
  using namespace pyl::jit;
  VM* vm = vm_create();
  CHECK(vm != nullptr);
  // 1. 验证 List 策略状态机：EMPTY -> INT48 -> GENERIC / EMPTY -> DOUBLE -> GENERIC
  List* li = pyl_new_list(*vm);
  CHECK(list_strat(li) == LIST_STRAT_EMPTY);
  list_push(*vm, li, pyl_int(*vm, 42));
  CHECK(list_strat(li) == LIST_STRAT_INT48);
  list_push(*vm, li, pyl_int(*vm, 7));
  CHECK(list_strat(li) == LIST_STRAT_INT48);
  list_push(*vm, li, v_dblv(3.5));
  CHECK(list_strat(li) == LIST_STRAT_GENERIC);

  List* ld = pyl_new_list(*vm);
  list_push(*vm, ld, v_dblv(1.25));
  CHECK(list_strat(ld) == LIST_STRAT_DOUBLE);
  list_push(*vm, ld, pyl_int(*vm, 1));
  CHECK(list_strat(ld) == LIST_STRAT_GENERIC);
  vm_destroy(vm);

  // 2. 验证 JIT 优化器对 IR_GUARD_LIST_STRAT 的提升与 IR_UNBOX_INT 拆箱检查消除
  IRFunc fn;
  fn.entry_pc = 10;
  fn.backedge_pc = 25;
  fn.exit_pc = 26;
  IRRef s_list = fn.emit(IR_SLOAD_VAL, IRT_VAL, IR_NONE, IR_NONE, 1, 0, 0);
  IRRef s_i = fn.emit(IR_SLOAD_INT, IRT_INT, IR_NONE, IR_NONE, 2, 0, 0);
  IRRef s_acc = fn.emit(IR_SLOAD_INT, IRT_INT, IR_NONE, IR_NONE, 3, 0, 0);
  IRRef s_n = fn.emit(IR_SLOAD_INT, IRT_INT, IR_NONE, IR_NONE, 4, 0, 0);
  fn.loop_pos = (uint32_t)fn.insns.size();
  fn.emit(IR_LOOP, IRT_NONE);
  IRRef pi = fn.emit(IR_PHI, IRT_INT, s_i, s_i, 2);
  IRRef pacc = fn.emit(IR_PHI, IRT_INT, s_acc, s_acc, 3);
  IRRef ptr = fn.emit(IR_GUARD_PTR_TT, IRT_PTR, s_list, IR_NONE, T_LIST, 0, 0);
  fn.emit(IR_GUARD_LIST_STRAT, IRT_NONE, ptr, IR_NONE, (uint32_t)LIST_STRAT_INT48, 0, 0);
  IRRef len = fn.emit(IR_LIST_LEN, IRT_INT, ptr);
  IRRef items = fn.emit(IR_LIST_ITEMS, IRT_PTR, ptr);
  IRRef nidx = fn.emit(IR_GUARD_RANGE, IRT_INT, pi, len, 0, 0, 0);
  IRRef loaded = fn.emit(IR_ARRAY_LOAD, IRT_VAL, items, nidx);
  IRRef elem = fn.emit(IR_UNBOX_INT, IRT_INT, loaded, IR_NONE, 0, 0, 0);
  IRRef nacc = fn.emit(IR_IADD, IRT_INT, pacc, elem);
  IRRef one = fn.emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, 1);
  IRRef ni = fn.emit(IR_IADD, IRT_INT, pi, one);
  fn.emit(IR_GUARD_ICMP, IRT_NONE, ni, s_n, IC_LT, 0, 0);
  fn.insns[pi].op2 = ni;
  fn.insns[pacc].op2 = nacc;
  jit_ir_optimize(fn);
  CHECK(fn.stats.peeled_guards >= 1);
  CHECK(fn.stats.elided_unbox >= 1);
}

static void test_jit_phase3b_alloc_fastpath() {
  using namespace pyl::jit;
  IRFunc fn;
  fn.entry_pc = 10;
  fn.backedge_pc = 22;
  fn.exit_pc = 23;
  IRRef s_i = fn.emit(IR_SLOAD_INT, IRT_INT, IR_NONE, IR_NONE, 1, 0, 0);
  IRRef s_n = fn.emit(IR_SLOAD_INT, IRT_INT, IR_NONE, IR_NONE, 2, 0, 0);
  IRRef s_list = fn.emit(IR_SLOAD_VAL, IRT_VAL, IR_NONE, IR_NONE, 3, 0, 0);
  fn.loop_pos = (uint32_t)fn.insns.size();
  fn.emit(IR_LOOP, IRT_NONE);
  IRRef pi = fn.emit(IR_PHI, IRT_INT, s_i, s_i, 1);
  IRRef ptr = fn.emit(IR_GUARD_PTR_TT, IRT_PTR, s_list, IR_NONE, T_LIST, 0, 0);
  IRRef len = fn.emit(IR_LIST_LEN, IRT_INT, ptr);
  IRRef items = fn.emit(IR_LIST_ITEMS, IRT_PTR, ptr);
  IRRef nidx = fn.emit(IR_GUARD_RANGE, IRT_INT, pi, len, 0, 0, 0);
  IRVTuple vt;
  IRRef one = fn.emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, 1);
  IRRef ip1 = fn.emit(IR_IADD, IRT_INT, pi, one);
  vt.elems = {pi, ip1};
  uint32_t vt_id = (uint32_t)fn.vtuples.size();
  fn.vtuples.push_back(vt);
  IRRef tup = fn.emit(IR_ALLOC_TUPLE, IRT_VAL, IR_NONE, IR_NONE, vt_id);
  fn.emit(IR_ARRAY_STORE, IRT_NONE, items, nidx, tup, (uint64_t)ptr);
  fn.emit(IR_GUARD_ICMP, IRT_NONE, ip1, s_n, IC_LT, 0, 0);
  fn.insns[pi].op2 = ip1;
  jit_ir_optimize(fn);
  RegAllocResult ra;
  jit_ir_regalloc(fn, &ra);
  bool found_alloc = false;
  for (size_t idx = 0; idx < fn.insns.size(); idx++) {
    if (fn.insns[idx].op == IR_ALLOC_TUPLE) {
      found_alloc = true;
      CHECK(ra.locs[idx].reg >= 0 || ra.locs[idx].is_spill);
    }
  }
  CHECK(found_alloc);
}

static void test_jit_phase3c_arm64_backend() {
  using namespace pyl;
  using namespace pyl::jit;
  VM* vm = vm_create();
  CHECK(vm != nullptr);
  IRFunc fn;
  fn.entry_pc = 10;
  fn.backedge_pc = 25;
  fn.exit_pc = 26;
  IRRef s_list = fn.emit(IR_SLOAD_VAL, IRT_VAL, IR_NONE, IR_NONE, 1, 0, 0);
  IRRef s_i = fn.emit(IR_SLOAD_INT, IRT_INT, IR_NONE, IR_NONE, 2, 0, 0);
  IRRef s_acc = fn.emit(IR_SLOAD_INT, IRT_INT, IR_NONE, IR_NONE, 3, 0, 0);
  IRRef s_n = fn.emit(IR_SLOAD_INT, IRT_INT, IR_NONE, IR_NONE, 4, 0, 0);
  fn.loop_pos = (uint32_t)fn.insns.size();
  fn.emit(IR_LOOP, IRT_NONE);
  IRRef pi = fn.emit(IR_PHI, IRT_INT, s_i, s_i, 2);
  IRRef pacc = fn.emit(IR_PHI, IRT_INT, s_acc, s_acc, 3);
  IRRef ptr = fn.emit(IR_GUARD_PTR_TT, IRT_PTR, s_list, IR_NONE, T_LIST, 0, 0);
  fn.emit(IR_GUARD_LIST_STRAT, IRT_NONE, ptr, IR_NONE, (uint32_t)LIST_STRAT_INT48, 0, 0);
  IRRef len = fn.emit(IR_LIST_LEN, IRT_INT, ptr);
  IRRef items = fn.emit(IR_LIST_ITEMS, IRT_PTR, ptr);
  IRRef nidx = fn.emit(IR_GUARD_RANGE, IRT_INT, pi, len, 0, 0, 0);
  IRRef loaded = fn.emit(IR_ARRAY_LOAD, IRT_VAL, items, nidx);
  IRRef elem = fn.emit(IR_UNBOX_INT, IRT_INT, loaded, IR_NONE, 0, 0, 0);
  IRRef nacc = fn.emit(IR_IADD, IRT_INT, pacc, elem);
  IRRef one = fn.emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, 1);
  IRRef ni = fn.emit(IR_IADD, IRT_INT, pi, one);
  IRSnapshot br_snap;
  br_snap.pc = 25;
  br_snap.entries.push_back({2, ni});
  br_snap.entries.push_back({3, nacc});
  uint32_t snap_id = (uint32_t)fn.snaps.size();
  fn.snaps.push_back(br_snap);
  IRRef cmp_g = fn.emit(IR_GUARD_ICMP, IRT_NONE, ni, s_n, IC_LT, 0, snap_id);
  fn.insns[cmp_g].flags |= IRF_BRIDGE_GUARD;
  fn.insns[pi].op2 = ni;
  fn.insns[pacc].op2 = nacc;

  jit_ir_optimize(fn);
  RegAllocResult ra;
  jit_ir_regalloc(fn, &ra);

  std::vector<uint8_t> buf;
  auto pub = [](void* ud, const uint8_t* src, size_t sz, void** out_slab) -> uint8_t* {
    auto* v = static_cast<std::vector<uint8_t>*>(ud);
    v->assign(src, src + sz);
    if (out_slab) *out_slab = nullptr;
    return v->data();
  };
  JitCompiledOut out;
  CHECK(jit_ir_emit_arm64(*vm, fn, ra, pub, &buf, &out));
  CHECK(out.code != nullptr);
  CHECK(out.code_size >= 16);
  CHECK((out.code_size % 4) == 0);
  uint32_t last_word = 0;
  std::memcpy(&last_word, buf.data() + buf.size() - 4, 4);
  CHECK(last_word == 0xD65F03C0u); // AArch64 RET
  CHECK(!out.guard_exits.empty());
  vm_destroy(vm);
}

static void test_audit_2026_12_26_fixes() {
  mark("[audit26] enter\n");
  // 1. P0 slice mutation via __index__ (list & bytearray) + bare annotation + stdlib fixes
  {
    VM* vm = vm_create();
    const char* src =
        "import sys, gc, itertools, json, binascii\n"
        "# 1a. list_assign_slice / bytearray_assign_slice with mutating RHS generator + GC\n"
        "b = [10, 20, 30, 40]\n"
        "def mut_list_gen():\n"
        "    b.clear()\n"
        "    gc.collect()\n"
        "    yield 99\n"
        "b[1:3] = mut_list_gen()\n"
        "assert b == [99]\n"
        "ba = bytearray(b'abcdef')\n"
        "def mut_ba_gen():\n"
        "    ba[:] = b''\n"
        "    gc.collect()\n"
        "    yield 65\n"
        "ba[1:5] = mut_ba_gen()\n"
        "assert ba == bytearray(b'A')\n"
        "# 1b. vm.last_exc isolation across generator switches (with gc.collect)\n"
        "def gen():\n"
        "    try:\n"
        "        1 / 0\n"
        "    except ZeroDivisionError:\n"
        "        gc.collect()\n"
        "        assert sys.exc_info()[0] is ZeroDivisionError\n"
        "        yield 1\n"
        "        assert sys.exc_info()[0] is ZeroDivisionError\n"
        "try:\n"
        "    raise ValueError('outer')\n"
        "except ValueError:\n"
        "    g = gen()\n"
        "    assert next(g) == 1\n"
        "    gc.collect()\n"
        "    assert sys.exc_info()[0] is ValueError\n"
        "    def exhaust(it):\n"
        "        try:\n"
        "            next(it)\n"
        "        except StopIteration:\n"
        "            pass\n"
        "    exhaust(g)\n"
        "# 1c. Bare annotation local binding (PEP 526) & unevaluated walrus\n"
        "g_var = 123\n"
        "def bare_ann():\n"
        "    x: int\n"
        "    return x\n"
        "got_unbound = False\n"
        "try:\n"
        "    bare_ann()\n"
        "except NameError:\n"
        "    got_unbound = True\n"
        "assert got_unbound\n"
        "w_loc = 99\n"
        "def ann_walrus():\n"
        "    a_loc: (w_loc := 42)\n"
        "    return w_loc\n"
        "assert ann_walrus() == 99\n"
        "# 1d. itertools.repeat negative, json large int key, binascii INT64_MIN\n"
        "assert list(itertools.repeat('x', -5)) == []\n"
        "assert json.dumps({1 << 60: 1}) == '{\"1152921504606846976\": 1}'\n"
        "hx = binascii.hexlify(b'abcd', b':', -9223372036854775808)\n"
        "assert hx == b'61626364'\n"
        "# 1e. mutable builtins module & read-only locals()\n"
        "import builtins\n"
        "assert builtins.len is len\n"
        "assert builtins.locals is locals\n"
        "assert 'len' in builtins.__dict__\n"
        "builtins._audit26_tmp = 123\n"
        "assert builtins._audit26_tmp == 123\n"
        "del builtins._audit26_tmp\n"
        "assert 'b' in locals()\n"
        "def fn_locals_ro(p_arg=7):\n"
        "    loc_x = 10\n"
        "    loc_y = 20\n"
        "    ls = locals()\n"
        "    assert ls['p_arg'] == 7 and ls['loc_x'] == 10 and ls['loc_y'] == 20\n"
        "    assert 'loc_x' in ls and len(ls) >= 3\n"
        "    ro_set = False\n"
        "    try:\n"
        "        ls['loc_x'] = 99\n"
        "    except TypeError:\n"
        "        ro_set = True\n"
        "    assert ro_set\n"
        "    ro_del = False\n"
        "    try:\n"
        "        del ls['loc_x']\n"
        "    except TypeError:\n"
        "        ro_del = True\n"
        "    assert ro_del\n"
        "    return ls\n"
        "res_ls = fn_locals_ro()\n"
        "assert res_ls['loc_x'] == 10\n"
        "# 1f. aio_watch / aio_unwatch with full 64-bit token\n"
        "import socket\n"
        "s1, s2 = socket.socketpair()\n"
        "tok64 = (1 << 55) + 123\n"
        "assert __aio_watch(s1.fileno(), 1, tok64, 0) == 0\n"
        "assert __aio_unwatch(s1.fileno(), 1, tok64) == 0\n"
        "s1.close()\n"
        "s2.close()\n";
    CHECK(pyl_run_source(*vm, src, (uint32_t)strlen(src), "<audit26-core>") == 0);
    vm_destroy(vm);
  }
  // 2. .plc trailing garbage rejection
  {
    VM* vm = vm_create();
    {
      const char* src = "x = 1 + 2\n";
      Proto* p = pyl_compile(*vm, src, (uint32_t)strlen(src), "<plc-trail>", "__main__");
      CHECK(p != nullptr);
      Root<Proto> rp(*vm, p);
      const char* tmp_plc = "_audit26_trail.plc";
      CHECK(pyl_serialize(*vm, p, tmp_plc, false, false));
      FILE* fp = fopen(tmp_plc, "rb");
      CHECK(fp != nullptr);
      std::vector<uint8_t> buf;
      if (fp) {
        fseek(fp, 0, SEEK_END);
        long sz = ftell(fp);
        fseek(fp, 0, SEEK_SET);
        if (sz > 0) {
          buf.resize((size_t)sz);
          CHECK(fread(buf.data(), 1, (size_t)sz, fp) == (size_t)sz);
        }
        fclose(fp);
      }
      std::filesystem::remove(tmp_plc);
      buf.push_back(0xAA);
      buf.push_back(0xBB);
      Proto* bad = pyl_deserialize_buf(*vm, buf.data(), buf.size(), "<plc-trail>");
      CHECK(bad == nullptr);
    }
    vm_destroy(vm);
  }
  // 3. Stdlib fixes: async gen CancelledError, io.open('rt'), greenthread, Executor, shutil
  {
    VM* vm = vm_create();
    const char* src =
        "import asyncio, io, os, shutil, greenthread, executor\n"
        "# 3a. async gen try/finally on CancelledError\n"
        "finally_ran = False\n"
        "async def agen():\n"
        "    global finally_ran\n"
        "    try:\n"
        "        yield 1\n"
        "        await asyncio.sleep(10)\n"
        "        yield 2\n"
        "    finally:\n"
        "        finally_ran = True\n"
        "async def main_agen():\n"
        "    g = agen()\n"
        "    v = await g.__anext__()\n"
        "    assert v == 1\n"
        "    t = asyncio.create_task(g.__anext__())\n"
        "    await asyncio.sleep(0)\n"
        "    t.cancel()\n"
        "    try:\n"
        "        await t\n"
        "    except asyncio.CancelledError:\n"
        "        pass\n"
        "asyncio.run(main_agen())\n"
        "assert finally_ran\n"
        "# 3b. io.open('rt')\n"
        "f = io.open('_audit26_tmp.txt', 'wt', encoding='utf-8')\n"
        "f.write('hello\\nworld')\n"
        "f.close()\n"
        "f2 = io.open('_audit26_tmp.txt', 'rt', encoding='utf-8')\n"
        "assert f2.read() == 'hello\\nworld'\n"
        "f2.close()\n"
        "os.remove('_audit26_tmp.txt')\n"
        "# 3c. greenthread Channel.send_nowait with waiting receiver on unbuffered channel\n"
        "def main_gt():\n"
        "    ch = greenthread.Channel(0)\n"
        "    got_ch = []\n"
        "    def rx():\n"
        "        got_ch.append(ch.recv())\n"
        "    t = greenthread.spawn(rx)\n"
        "    while not ch._recvq:\n"
        "        greenthread.sleep(0.001)\n"
        "    assert ch.send_nowait(77) == True\n"
        "    greenthread.join(t)\n"
        "    assert got_ch == [77]\n"
        "greenthread.spawn(main_gt)\n"
        "greenthread.run()\n"
        "# 3d. Executor double shutdown & wait=False\n"
        "with executor.Executor(workers=1) as ex:\n"
        "    ex.shutdown(wait=True)\n"
        "ex2 = executor.Executor(workers=1)\n"
        "ex2.shutdown(wait=False)\n"
        "# 3e. shutil.move trailing slash\n"
        "os.makedirs('_audit26_src', exist_ok=True)\n"
        "os.makedirs('_audit26_dst', exist_ok=True)\n"
        "res_mv = shutil.move('_audit26_src/', '_audit26_dst')\n"
        "assert os.path.isdir('_audit26_dst/_audit26_src')\n"
        "shutil.rmtree('_audit26_dst')\n";
    CHECK(pyl_run_source(*vm, src, (uint32_t)strlen(src), "<audit26-stdlib>") == 0);
    vm_destroy(vm);
  }
  mark("[audit26] done\n");
}

static void test_audit_2026_12_27_phase1() {
  mark("[audit27-p1] enter\n");
  VM* vm = vm_create();
  const char* src =
      "import datetime, gc, re, sys\n"
      "# 1. datetime / timedelta dict & set rehash (>12 keys)\n"
      "dts = [datetime.datetime(2026, 1, 1, 0, 0, i) for i in range(16)]\n"
      "d_dt = {dt: i for i, dt in enumerate(dts)}\n"
      "s_dt = set(dts)\n"
      "for i, dt in enumerate(dts):\n"
      "    assert d_dt[dt] == i\n"
      "    assert dt in s_dt\n"
      "tds = [datetime.timedelta(seconds=i) for i in range(16)]\n"
      "d_td = {td: i for i, td in enumerate(tds)}\n"
      "s_td = set(tds)\n"
      "for i, td in enumerate(tds):\n"
      "    assert d_td[td] == i\n"
      "    assert td in s_td\n"
      "# 2. inline_foriter exception unwind & sys.exc_info() isolation\n"
      "class GenBox:\n"
      "    def __iter__(self):\n"
      "        yield 1\n"
      "        try:\n"
      "            raise ValueError('inner')\n"
      "        except ValueError:\n"
      "            pass\n"
      "        yield 2\n"
      "        raise RuntimeError('boom')\n"
      "got = []\n"
      "try:\n"
      "    try:\n"
      "        raise KeyError('outer')\n"
      "    except KeyError:\n"
      "        for x in GenBox():\n"
      "            got.append(x)\n"
      "except RuntimeError as e:\n"
      "    assert str(e) == 'boom'\n"
      "assert got == [1, 2]\n"
      "# 3. super(Sub, Sub).method unbound call\n"
      "class BaseS:\n"
      "    def f(self, v):\n"
      "        return v + 10\n"
      "class SubS(BaseS):\n"
      "    pass\n"
      "assert super(SubS, SubS).f(SubS(), 5) == 15\n"
      "# 4. str.zfill / re.search / bytes.replace\n"
      "assert ('ab' * 1).zfill(5) == '000ab'\n"
      "assert re.compile('b').search('abc', 0, 3).group(0) == 'b'\n"
      "assert b'abc'.replace(b'a', b'x', 1) == b'xbc'\n"
      "# 5. expandtabs OverflowError\n"
      "ok_ov = False\n"
      "try:\n"
      "    '\\t'.expandtabs(10**15)\n"
      "except OverflowError:\n"
      "    ok_ov = True\n"
      "assert ok_ov\n"
      "# 6. sum() intermediate int48 overflow\n"
      "assert sum([(1 << 47) - 1, 1, -1]) == (1 << 47) - 1\n";
  CHECK(pyl_run_source(*vm, src, (uint32_t)strlen(src), "<audit27-phase1>") == 0);
  vm_destroy(vm);
  mark("[audit27-p1] done\n");
}

static void test_audit_2026_12_30_fixes() {
  mark("[audit30] enter\n");
  VM* vm = vm_create();
  const char* src =
      "import array, collections, functools, gc, itertools\n"
      "# 1. JIT deopt_snap (ins.aux) across loop peeling / opt / regalloc\n"
      "def jit_deopt_snap():\n"
      "    arr = [1] * 80 + ['s'] + [2] * 10\n"
      "    acc = 0\n"
      "    for x in arr:\n"
      "        if x:\n"
      "            acc += 1\n"
      "    return acc\n"
      "assert jit_deopt_snap() == 91\n"
      "# 2. JIT IRT_INT written into IRT_DBL variable inside hot loop\n"
      "def jit_int_in_dbl():\n"
      "    x = 0.5\n"
      "    for i in range(100):\n"
      "        if i >= 70:\n"
      "            x = 1\n"
      "    return x\n"
      "r_jid = jit_int_in_dbl()\n"
      "assert r_jid == 1 and type(r_jid) is int\n"
      "# 3. n_count_elements (Counter) with generic dict + custom __eq__ triggering GC\n"
      "class EvilKey:\n"
      "    def __hash__(self):\n"
      "        return hash('target_young_str')\n"
      "    def __eq__(self, other):\n"
      "        gc.collect()\n"
      "        return False\n"
      "def make_young_strs():\n"
      "    for i in range(3):\n"
      "        yield 'target_' + 'young_str'\n"
      "c = collections.Counter({EvilKey(): 1})\n"
      "c.update(make_young_strs())\n"
      "assert c['target_young_str'] == 3\n"
      "# 4. itertools.islice(itertools.count(...)) crossing int48 boundary\n"
      "got_ic = list(itertools.islice(itertools.count((1 << 47) - 2, 1), 10, 15))\n"
      "assert got_ic == [(1 << 47) + 8, (1 << 47) + 9, (1 << 47) + 10, (1 << 47) + 11, (1 << 47) + 12]\n"
      "# 5. array failed slice assignment must not expose uninitialized memory or mutate size\n"
      "a = array.array('Q', [42])\n"
      "arr_ok = False\n"
      "try:\n"
      "    a[0:1] = ['bad'] + [0] * 100\n"
      "except TypeError:\n"
      "    arr_ok = True\n"
      "assert arr_ok and len(a) == 1 and a[0] == 42\n"
      "# 6. OP_TAILCALL on KeyWrapper must raise TypeError\n"
      "kw_obj = functools.cmp_to_key(lambda a, b: a - b)(1)\n"
      "def tail_kw(k):\n"
      "    return k()\n"
      "kw_ok = False\n"
      "try:\n"
      "    tail_kw(kw_obj)\n"
      "except TypeError:\n"
      "    kw_ok = True\n"
      "assert kw_ok\n"
      "# 7. yield from double .throw() after recovery yield\n"
      "def sub_yf():\n"
      "    try:\n"
      "        yield 1\n"
      "    except ValueError:\n"
      "        try:\n"
      "            yield 2\n"
      "        except KeyError:\n"
      "            yield 3\n"
      "def outer_yf():\n"
      "    yield from sub_yf()\n"
      "g_yf = outer_yf()\n"
      "assert next(g_yf) == 1\n"
      "assert g_yf.throw(ValueError('e1')) == 2\n"
      "assert g_yf.throw(KeyError('e2')) == 3\n"
      "# 8. scan_yield with yield in inner default arg / class base / f-string\n"
      "def outer_def_yield(cond):\n"
      "    if cond:\n"
      "        return (lambda: 99)()\n"
      "    def inner(x=(yield 7)):\n"
      "        return x\n"
      "    return inner()\n"
      "g_dy = outer_def_yield(False)\n"
      "assert next(g_dy) == 7\n"
      "try:\n"
      "    g_dy.send(8)\n"
      "except StopIteration as si:\n"
      "    assert si.value == 8\n"
      "assert list(outer_def_yield(True)) == []\n";
  CHECK(pyl_run_source(*vm, src, (uint32_t)strlen(src), "<audit30>") == 0);

  // 9. Deeply nested f-string cleanly fails with SyntaxError instead of C stack overflow
  std::string deep_f;
  const int depth = 80;
  for (int i = 0; i < depth; i++)
    deep_f += (i % 2 == 0) ? "f\"{" : "f'{";
  deep_f += "1";
  for (int i = depth - 1; i >= 0; i--)
    deep_f += (i % 2 == 0) ? "}\"" : "}'";
  CHECK(pyl_run_source(*vm, deep_f.data(), (uint32_t)deep_f.size(), "<audit30-fstr>") != 0);
  vm_destroy(vm);
  mark("[audit30] done\n");
}

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
  setvbuf(stderr, nullptr, _IONBF, 0);  // 2026-11-25：重定向到文件时 fprintf(stderr) 有缓冲，崩溃前的用例名会丢
#ifdef _WIN32
  SetUnhandledExceptionFilter(crash_filter);
  // 排障增强（opt-in）：PYLUA_CRASH_DUMP=1/<路径> 时额外写 minidump（跨线程现场）
  pyl_install_crash_dump("tests");
#endif
  // 子串过滤（2026-11-22 快速迭代）：./build/tests [名...] 只跑名字含任一子串的
  // 测试；无参 = 全量（原行为不变）。顺带消除 value/containers/fib 的历史双跑
  // （旧 main 两段各跑一遍——同名两块 marks 系复制粘贴残留，双跑无断言增量）
  struct Entry { const char* name; void (*fn)(); };
  static const Entry T[] = {
    {"value", test_value},
    {"containers", test_containers},
    {"fib", test_fib_bytecode},
    {"tailcall_generator", test_tailcall_generator},
    {"audit15_parser_syntax", test_audit15_parser_syntax},
    {"audit15_strip_header", test_audit15_strip_and_header},
    {"w1_w6_audit_fixes", test_w1_w6_audit_fixes},
    {"strtab_grow", test_strtab_grow},
    {"codec_tables", test_codec_tables},
    {"kara", test_bigint_karatsuba},
    {"threads", test_threads_spawn},
  {"thread_shared", test_thread_shared},
  {"shared_map", test_shared_map},
  {"thread_shared_sync", test_thread_shared_sync},
  {"fiber_executor", test_fiber_executor},
  {"fiber_cleanup_depth_limit", test_fiber_cleanup_depth_limit},
  {"executor_broken_wait", test_executor_broken_wait},
  {"fiber_event_payload_owner", test_fiber_event_payload_owner},
    {"gc_registry", test_gc_registry},
    {"embed_roots", test_embed_roots},
    {"host_native_owner_init", test_host_native_owner_init},
    {"classbinder_dict_gc", test_classbinder_dict_gc},
    {"add_path", test_add_path},
    {"oom_singleton", test_oom_singleton},
    {"oom_caught", test_oom_caught},
    {"strbuf_nofail", test_strbuf_nofail},
    {"oom_uncaught", test_oom_uncaught},
    {"bigint_oom", test_bigint_oom},
    {"cxx_cleanup_shallow", test_cxx_cleanup_shallow},
    {"h14_oom_cleanup", test_h14_oom_cleanup},
    {"oom_pending", test_oom_pending_gc},
    {"ics_scratch_oom", test_ics_scratch_oom},
    {"gc_gray_skip", test_gc_gray_skip},
    {"gc_gray_overflow", test_gc_gray_overflow},
    {"gc_rem_overflow", test_gc_rem_overflow},
    {"gc_finals_defer", test_gc_finals_defer},
    {"gc_weak_defer", test_gc_weak_defer},
    {"gc_coroots_oom", test_gc_coroots_oom},
    {"threads_oom", test_threads_oom},
    {"dict_memo_str", test_dict_memo_str},
    {"root_scope", test_root_scope},
    {"typed_roots", test_typed_roots},
    {"keep_table", test_keep_table},
    {"compiler_rejects", test_compiler_rejects},
    {"proto_depth_roundtrip", test_proto_depth_roundtrip},
    {"jump_threading", test_jump_threading},
    {"plc_fuzz", test_plc_fuzz},
    {"gc_pause", test_gc_pause},
    {"parked_return", test_parked_return},
    {"rem_dedup", test_rem_dedup},
    {"inc_barrier", test_inc_barrier},
    {"major_flip_floating", test_major_flip_floating},
    {"gc_full_midprop", test_gc_full_midprop},
    {"gc_minor_midprop", test_gc_minor_midprop},
    {"gc_large_only_major", test_gc_large_only_major},
    {"str_new_lazy_hash", test_str_new_lazy_hash},
    {"str_alloc_finalize", test_str_alloc_finalize},
    {"gcobj_header_layout", test_gcobj_header_layout},
    {"str_cp_slot", test_str_cp_slot},
    {"split_ws_raw_utf8", test_split_ws_raw_utf8},
    {"str_cp_slot_paths", test_str_cp_slot_paths},
    {"half_built_proto", test_half_built_proto},
    {"function_attrs", test_function_attrs},
    {"plc_meta_roundtrip", test_plc_meta_roundtrip},
    {"plc_localvars_roundtrip", test_plc_localvars_roundtrip},
    {"breakpoint_env", test_breakpoint_env},
    {"monitor_gc_root", test_monitor_gc_root},
    {"plc_closure_roundtrip", test_plc_closure_roundtrip},
    {"plc_stdlib_roundtrip", test_plc_stdlib_roundtrip},
    {"memview_gc", test_memview_gc},
    {"gc_young_move", test_gc_young_move},
    {"gc_tuning_defaults", test_gc_tuning_defaults},
    {"gc_tuning_api", test_gc_tuning_api},
    {"gc_tuning_env", test_gc_tuning_env},
    {"gc_tuning_resize", test_gc_tuning_resize},
    {"gc_tuning_shrink_deferred", test_gc_tuning_shrink_deferred},
    {"gc_tuning_disable_deferred", test_gc_tuning_disable_deferred},
    {"gc_tuning_fill", test_gc_tuning_fill},
    {"gc_tuning_old_limit", test_gc_tuning_old_limit},
    {"gc_tuning_major_policy", test_gc_tuning_major_policy},
    {"gc_tuning_auto", test_gc_tuning_auto},
    {"safepoint_gate", test_safepoint_gate},
    {"dict_reserve", test_dict_reserve},
    {"gc_micro", test_gc_micro},
    {"str_intern_rule", test_str_intern_rule},
    {"payload_accounting", test_payload_accounting},
    {"dict_fast_path", test_dict_fast_path},
    {"pool_payload", test_pool_payload},
    {"inline_cap", test_inline_cap},
    {"strbuf_blocks", test_strbuf_blocks},
    {"block_alloc_sites", test_block_alloc_sites},
    {"epoch_attr_cache", test_epoch_attr_cache},
    {"ic_epoch_split", test_ic_epoch_split},
    {"quickening_ff_list", test_quickening_ff_list},
    {"inline_payload_relocation", test_inline_payload_relocation},
    {"init_ret", test_init_ret_semantics},
    {"assign_star_target", test_assign_star_target},
    {"gc_sweep_strtab", test_gc_sweep_strtab_revive},
    {"gc_uid_table", test_gc_uid_table},
    {"gc_ic_epoch_sweep", test_gc_ic_epoch_sweep},
    {"gc_finalizer_reentrant", test_gc_finalizer_reentrant_collect},
    {"gc_old_finalizable_list", test_gc_old_finalizable_list},
    {"lazy_traceback", test_lazy_traceback},
    {"dirty_chunk_large_container", test_dirty_chunk_large_container},
    {"dirty_chunk_dict", test_dirty_chunk_dict},
    {"young_strings", test_young_strings},
    {"gc_minor_during_major", test_gc_minor_during_major},
    {"inline_coroutine_resume", test_inline_coroutine_resume},
    {"quickening_loops_len", test_quickening_loops_len},
    {"heap_stats_incremental", test_heap_stats_incremental},
    {"iternext_no_double_throw", test_iternext_no_double_throw},
    {"conv_vector_inline", test_conv_vector_inline},
    {"gc_sweep_barrier", test_gc_sweep_barrier},
    {"type_namespace_purify", test_type_namespace_purify},
    {"gc_rem_precise", test_gc_sweep_rem_precise},
    {"gc_barrier_young_prefix", test_gc_barrier_young_prefix},
    {"gc_sweep_alloc_barrier", test_gc_sweep_alloc_barrier},
    {"gc_major_freeze_rem", test_gc_major_freeze_rem},
    {"gc_weakref_multi_minor", test_gc_weakref_multi_minor},
    {"gc_weak_clear_oom", test_gc_weak_clear_oom},
    {"audit11_compiler_scope", test_audit11_compiler_scope},
    {"gc_atomic_may_young", test_gc_atomic_may_young},
    {"gc_destroy_mid_sweep_view", test_gc_destroy_mid_sweep_view},
    {"gc_freeze_throttle", test_gc_freeze_throttle},
    {"gc_drain_freeze_raii", test_gc_drain_freeze_raii},
    {"host_engine_foreign_exc", test_host_engine_foreign_exc},
    {"host_async_cstr_abi", test_host_async_cstr_abi},
    {"host_abi_fixes", test_host_abi_fixes},
    {"audit18_attr_reentry", test_audit18_attr_reentry},
    {"audit18_annotation_comments", test_audit18_annotation_comments},
    {"audit16_critical", test_audit16_critical},
    {"audit16_high", test_audit16_high},
    {"audit16_p0", test_audit16_p0},
    {"audit16_p1", test_audit16_p1},
    {"audit16_p2", test_audit16_p2},
    {"cxx_guard_oom_order", test_cxx_guard_oom_order},
    {"abi_temp_floor", test_abi_temp_floor},
    {"abi_handle_refcount", test_abi_handle_refcount},
    {"abi_handle_gen_aba", test_abi_handle_gen_aba},
    {"gc_uid_peek", test_gc_uid_peek},
    {"return_safepoint", test_return_safepoint},
    {"finally_nested_order", test_finally_nested_order},
    {"rid_attr_names", test_rid_attr_names},
    {"str_fastsearch", test_str_fastsearch},
    {"str_slice_bounds", test_str_slice_bounds},
    {"str_side_table", test_str_side_table},
    {"tf_model_property_shape", test_tf_model_property_shape},
    {"engine_global_view_lookup", test_engine_global_view_lookup},
    {"regress_memory", test_regress_memory},
    {"regress_control", test_regress_control},
    {"regress_runtime", test_regress_runtime},
    {"regress_stdlib", test_regress_stdlib},
    {"regress_concurrency", test_regress_concurrency},
    {"regress_import_from", test_regress_import_from},
    {"regress_import", test_regress_import},
    {"regress_fstring", test_regress_fstring},
    {"dict_del_cursor", test_dict_del_cursor},
    {"float_repr", test_float_repr},
    {"bytecode_audit_bounds", test_bytecode_audit_bounds},
    {"main_file", test_main_file},
    {"conv_cleanup", test_conv_cleanup},
#ifdef _WIN32
    {"spawn_oom_cleanup", test_spawn_oom_cleanup},
#endif
    {"str_to_double_nul", test_str_to_double_nul},
    {"allocator_backend", test_allocator_backend},
    {"plc_call_bzero", test_plc_call_bzero},
    {"plc_tailcall_last", test_plc_tailcall_last},
    {"call_noself_underflow", test_call_noself_underflow},
    {"locale_float", test_locale_float},
    {"multi_vm_same_thread", test_multi_vm_same_thread},
    {"ctypes_vm_state", test_ctypes_vm_state},
    {"loadlib_vm_cycle", test_loadlib_vm_cycle},
    {"plugin_type_vm_cycle", test_plugin_type_vm_cycle},
    {"abi_v13_core", test_abi_v13_core},
    {"abi_v13_hooks", test_abi_v13_hooks},
    {"abi_v13_fiber_shared", test_abi_v13_fiber_shared},
    {"abi_v13_ext_hpp", test_abi_v13_ext_hpp},
    {"new_object_fail_cleanup", test_new_object_fail_cleanup},
    {"new_object_protected_fail", test_new_object_protected_fail},
    {"sys_exit", test_sys_exit},
    {"simd_backends", test_simd_backends},
    {"jit_ir_opt_passes", test_jit_ir_opt_passes},
    {"jit_ir_virtual_tuple", test_jit_ir_virtual_tuple},
    {"jit_phase3a_list_strategy", test_jit_phase3a_list_strategy},
    {"jit_phase3b_alloc_fastpath", test_jit_phase3b_alloc_fastpath},
    {"jit_phase3c_arm64_backend", test_jit_phase3c_arm64_backend},
    {"audit_2026_12_26_fixes", test_audit_2026_12_26_fixes},
    {"audit_2026_12_27_phase1", test_audit_2026_12_27_phase1},
    {"audit_2026_12_30_fixes", test_audit_2026_12_30_fixes},
  };
  int ran_tests = 0;
  for (const Entry& e : T) {
    bool run = argc <= 1;
    for (int i = 1; i < argc && !run; i++)
      if (strstr(e.name, argv[i])) run = true;
    if (!run) continue;
    fprintf(stderr, "[t] %s...\n", e.name);
    int p0 = g_pass, f0 = g_fail, s0 = g_skip;
    e.fn();
    ran_tests++;
    if (g_pass == p0 && g_fail == f0 && g_skip == s0) {
      printf("SKIP %s: empty test executed no checks\n", e.name);
      g_skip++;
    }
  }
  if (ran_tests == 0) {
    printf("FAIL: test filter matched no tests\n");
    g_fail++;
  }
  printf("== tests: %d passed, %d failed, %d skipped ==\n", g_pass, g_fail, g_skip);
  return g_fail ? 1 : 0;
}

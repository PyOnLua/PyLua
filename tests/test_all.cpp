// test_all.cpp — C++ 单元测试（轻量自研 harness）。
// 覆盖：M1 NaN-Boxing 往返、容器语义、手写字节码 fib（VM 内核验收）。

#include "pyl.h"
#include "core/strfind.h"     // str 搜索原语（2026-11-28 fastsearch 移植对拍）
#include "core/gc_internal.h" // GC::arr_flags 位（young 侧表 OOM 回退回归）
#include "host/pylua_api.h"   // 嵌入 API（Engine hold 根表单测，v0.13）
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

static int g_fail = 0, g_pass = 0;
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
  dict_set(*vm, d, v_ptrv(pyl_str_c(*vm, "x")), v_int48(1));
  dict_set(*vm, d, v_ptrv(pyl_str_c(*vm, "y")), v_int48(2));
  dict_set(*vm, d, v_ptrv(pyl_str_c(*vm, "x")), v_int48(3));  // 覆盖
  CHECK(d->elive == 2);
  mark("[c] dict get\n");
  Value out;
  CHECK(dict_get(*vm, d, v_ptrv(pyl_str_c(*vm, "x")), &out) && v_int(out) == 3);
  CHECK(dict_del(*vm, d, v_ptrv(pyl_str_c(*vm, "x"))));
  CHECK(!dict_get(*vm, d, v_ptrv(pyl_str_c(*vm, "x")), &out));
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

// u32str（2026-11-24 u32str 轮）：C 层锁死跨类型不变式——同文本 u32str 与 str 的 hash
// 必须相等（dict 键/set 元素互通的根基；参照串由本测自带的独立 UTF-8 编码器产出，
// 不依赖被测的 pyl_u32str_to_str——它只是把 hash 抄过去，不能自证）；再在 stress+poison
// 下跑方法级脚本（split/partition/join/replace 的构造窗）
static void test_u32str() {
  {
    VM* vm = vm_create();
    vm->gc.freeze++;
    const uint32_t cps[5] = {'a', 0x4E2D, 0x1F600, 'b', 'c'};
    char utf8[16];
    uint32_t n = 0;
    for (uint32_t cp : cps) {  // 独立 UTF-8 编码器（参照串：a中😀bc = 10 字节 5 码点）
      if (cp < 0x80) utf8[n++] = (char)cp;
      else if (cp < 0x800) {
        utf8[n++] = (char)(0xC0 | (cp >> 6)); utf8[n++] = (char)(0x80 | (cp & 0x3F));
      } else if (cp < 0x10000) {
        utf8[n++] = (char)(0xE0 | (cp >> 12)); utf8[n++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        utf8[n++] = (char)(0x80 | (cp & 0x3F));
      } else {
        utf8[n++] = (char)(0xF0 | (cp >> 18)); utf8[n++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        utf8[n++] = (char)(0x80 | ((cp >> 6) & 0x3F)); utf8[n++] = (char)(0x80 | (cp & 0x3F));
      }
    }
    CHECK(n == 10);
    Str* s = pyl_str_new(*vm, utf8, n, false);
    U32Str* u = pyl_new_u32str(*vm, cps, 5);
    CHECK(u->len == 5);                        // len = 码点数
    CHECK(u->hash == s->hash);                 // 同文本 hash 相等
    CHECK(memcmp(u->data, cps, 5 * 4) == 0);
    U32Str* u2 = pyl_u32str_from_str(*vm, s);  // str → u32str
    CHECK(u2->len == 5 && u2->hash == s->hash && u32str_cmp(u, u2) == 0);
    Str* back = pyl_u32str_to_str(*vm, u);     // u32str → str（NUL 终止 + hash 同值）
    CHECK(back->len == n && memcmp(back->data, utf8, n) == 0 && back->data[n] == 0 &&
          back->hash == s->hash);
    CHECK(u32str_eq_str(u, s) && u32str_cmp_str(u, s) == 0);
    U32Str* ux = pyl_u32str_concat(*vm, u, pyl_new_u32str(*vm, cps, 1));
    CHECK(ux->len == 6 && u32str_cmp(ux, u) > 0 && u32str_cmp_str(ux, s) > 0);
    CHECK(pyl_u32str_repeat(*vm, u, 3)->len == 15 && pyl_u32str_repeat(*vm, u, 0)->len == 0);
    U32Str* sl = pyl_u32str_slice(*vm, u, 4, 1, -1);  // u[4:1:-1] = c b 😀
    CHECK(sl->len == 3 && sl->data[0] == 'c' && sl->data[1] == 'b' && sl->data[2] == 0x1F600);
    const uint32_t ca[2] = {'c', 'a'};       // 逆序：不在串内（c 是末字符）
    CHECK(u32str_contains(u, cps + 1, 2) && !u32str_contains(u, ca, 2));  // "中😀" in u
    U32Str* mid = pyl_u32str_slice(*vm, u, 1, 3, 1);   // u[1:3] = 中😀
    CHECK(mid->len == 2 && u32str_in_str(s, mid) && u32str_contains_strneedle(*vm, u, s));
    // 值语义：经 Value 层咽喉点（dict 键互通所走的同一条路）
    Value uv = v_ptrv(u);
    CHECK(v_is_u32str(uv) && pyl_prim_kind(*vm, uv) == PK_U32STR);
    CHECK(pyl_hash(*vm, uv) == pyl_hash(*vm, v_ptrv(s)));
    CHECK(pyl_eq(*vm, uv, v_ptrv(s)) && pyl_eq(*vm, v_ptrv(s), uv));
    CHECK(pyl_len(*vm, uv) == 5 && pyl_truthy(*vm, uv) && !pyl_truthy(*vm, v_ptrv(pyl_new_u32str(*vm, nullptr, 0))));
    vm->gc.freeze--;
    vm_destroy(vm);
  }
  {
    VM* vm = vm_create();
    vm->gc.stress = 1;   // 构造窗显影位：stress + poison（单跑 stress 会骗绿）
    vm->gc.poison = 1;
    const char* src =
        "u = u32str('a\\u4e2d\\U0001F600bc') * 40\n"
        "acc = 0\n"
        "for i in range(60):\n"
        "    acc += len(u.split('a')) + len(u.partition('\\u4e2d')[2]) + len(u.rsplit('c', 3))\n"
        "    acc += len(u.replace('bc', 'x')) + ord(str(u[i])) + len(u[i:i + 7] + 'q')\n"
        "    acc += len(u32str('-').join([u[:5], 'k', u[-3:]]))\n"
        "assert acc > 0\n"
        "assert u == 'a\\u4e2d\\U0001F600bc' * 40\n"
        "print('u32str-ok')\n";
    int rc = pyl_run_source(*vm, src, (uint32_t)strlen(src), "<u32test>");
    CHECK(rc == 0);
    vm_destroy(vm);
  }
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
  CHECK(dict_get(eng.raw(), (Dict*)v_ptr(back), v_ptrv(pyl_str_c(eng.raw(), "k")), &k));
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
  int natives = 0, bad = 0;
  for (GCObject* o = vm.gc.objects; o; o = o->next) {
    if (o->tt != T_NATIVE) continue;
    natives++;
    Value own = ((Native*)o)->owner;
    if (own == VAL_NONE) continue;  // 普通内建函数：无属主
    if (v_is_ptr(own) && v_ptr(own) && v_ptr(own)->tt == T_PLUGIN) continue;  // 插件方法属主
    bad++;
  }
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
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<oom-test>", env);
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
  CHECK(dict_get(*vm, env, v_ptrv(pyl_str_c(*vm, "f")), &f));
  CHECK(dict_get(*vm, env, v_ptrv(pyl_str_c(*vm, "g")), &g));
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
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<oom-test>", env);
  };
  CHECK(run("def h():\n"
            "    return [0] * 100000\n"
            "def t():\n"
            "    return 1 + 'a'\n") == 0);
  Value h = VAL_NONE, t = VAL_NONE, out;
  CHECK(dict_get(*vm, env, v_ptrv(pyl_str_c(*vm, "h")), &h));
  CHECK(dict_get(*vm, env, v_ptrv(pyl_str_c(*vm, "t")), &t));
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
// 分配失败时 longjmp 跳过 freeze--，此后该 VM 的 GC 永久关闭——窗已删，此为回归锁）
static void test_bigint_oom() {
  mark("[bo] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);
  auto run = [&](const char* s) {
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<bigint-oom>", env);
  };
  CHECK(run("def big():\n"
            "    return (1 << 3000) * (1 << 3000)\n"
            "def shift(a, n):\n"
            "    return (a << n) >> (n // 2)\n") == 0);
  Value big = VAL_NONE, shift = VAL_NONE, out;
  CHECK(dict_get(*vm, env, v_ptrv(pyl_str_c(*vm, "big")), &big));
  CHECK(dict_get(*vm, env, v_ptrv(pyl_str_c(*vm, "shift")), &shift));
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
  uint32_t before = vm->gc.minor_count;
  gc_full(*vm);
  CHECK(vm->gc.minor_count >= before + 1);
  vm_destroy(vm);
  mark("[bo] done\n");
}

// H14 清理时序：登记项必须在"抛出点"执行，而不是 longjmp 落点。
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
static void shallow_guard_chain(VM& vm, int depth) {
  ShallowProbe p;
  CxxGuard<ShallowProbe> g(vm, &p);
  if (depth > 0) shallow_guard_chain(vm, depth - 1);
  else pyl_error(vm, EXC_RUNTIME, "shallow-guard boom");
}
static void shallow_throw_fn(VM& vm, void*) { shallow_guard_chain(vm, 63); }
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


// H14 清理登记表端到端：上面各 native 在 longjmp 落点由 CxxGuard 释放 C++ 容器/句柄。
// 这里在"首个分配即失败"的硬 OOM 下逐个调用这些路径，锁三件事：不崩（清理不重复释放/不碰已弃栈）、
// 抛的是 MemoryError 单例、落点恢复后 VM 仍可正常运行。泄漏量本身依赖 C++ 堆计数（不可移植），
// 由人工用 build.sh + 分配失败扫描（tools/nth_sweep.py）复核，不在此断言。
static void test_h14_oom_cleanup() {
  mark("[h14] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);
  auto run = [&](const char* s) {
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<h14-oom>", env);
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
    CHECK(dict_get(*vm, env, v_ptrv(pyl_str_c(*vm, nm)), &f));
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
                           "<ics-scratch>", env) == 0);  // pc#1 = GETGLOBAL len（IC 点）
  Value h = VAL_NONE, out;
  CHECK(dict_get(*vm, env, v_ptrv(pyl_str_c(*vm, "h")), &h));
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
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<oom-pending>", env);
  };
  CHECK(run("def f():\n    return [0] * 100000\n") == 0);
  Value f = VAL_NONE, out;
  CHECK(dict_get(*vm, env, v_ptrv(pyl_str_c(*vm, "f")), &f));
  CHECK(pyl_pcall(*vm, f, nullptr, 0, &out) == 0);  // 预热
  CHECK(vm->gc.oom_pending == 0);
  fa.fail = 1;
  CHECK(pyl_pcall(*vm, f, nullptr, 0, &out) == 1);  // 未捕获：pcall 返回，尚未到安全点
  fa.fail = 0;
  CHECK(out == vm->mem_err);
  CHECK(vm->gc.oom_pending == 1);
  uint32_t before = vm->gc.minor_count;
  CHECK(run("x = len([1, 2, 3])\nassert x == 3\n") == 0);  // 调用尾安全点消费
  CHECK(vm->gc.oom_pending == 0);
  CHECK(vm->gc.minor_count > before);  // 补了一次全量回收
  vm_destroy(vm);
  mark("[op] done\n");
}

// ---- 2026-11-25：GC 内部数组扩容失败降级（替代 gc_realloc_fatal 的 abort）+ worker OOM ----
// gc.arr_flags 位（gc.cpp）：bit0=灰栈溢出 bit1=记忆集溢出
static long count_objs(VM* vm) {
  long n = 0;
  for (GCObject* o = vm->gc.objects; o; o = o->next) n++;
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
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<garr>", env);
  };
  CHECK(run("keep = [[i, i + 1] for i in range(50)]\n"
            "junk = [[i] * 4 for i in range(80)]\n"
            "junk = None\n") == 0);
  // 白盒：灰栈收成"从未分配"（gc_gray_ready 的首配分支）
  vm->alloc_fn(vm->alloc_ud, vm->gc.gray, 0, 0);
  vm->gc.gray = nullptr;
  vm->gc.gray_cap = vm->gc.gray_n = 0;
  long before = count_objs(vm);
  fa.fail = 1;
  gc_full(*vm);   // 首配 256 项失败 → 跳过
  fa.fail = 0;
  CHECK(vm->gc.arr_flags == 0);
  CHECK(count_objs(vm) == before);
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
  set_env_var("PYLUA_GC_POISON", "1");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);
  uint32_t p_env = gc_pin(*vm, v_ptrv(env));
  auto run = [&](const char* s) {
    env = (Dict*)v_ptr(vm->co->roots[p_env]);  // 可搬：上一轮脚本可能已搬迁，从 pin 根槽重取
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<garr>", env);
  };
  CHECK(run("keep = [[[i], [i + 1], [i + 2]] for i in range(300)]\n"
            "junk = [[i] * 4 for i in range(80)]\n"
            "junk = None\n") == 0);
  // 白盒：灰栈缩到 64 项——根集一入栈就溢出，整轮标记全靠残留补标
  vm->alloc_fn(vm->alloc_ud, vm->gc.gray, 0, 0);
  vm->gc.gray = (GCObject**)malloc(64 * sizeof(GCObject*));
  vm->gc.gray_cap = 64;
  vm->gc.gray_n = 0;
  long before = count_objs(vm);
  fa.fail = 1;
  gc_full(*vm);   // major：残留自身是灰色不判死，但它的子对象还是白的——不补标即被收
  fa.fail = 0;
  CHECK(vm->gc.gray_n == 0 && (vm->gc.arr_flags & 1) == 0);  // 残留收敛
  CHECK(count_objs(vm) < before);                             // 确实清扫了（不是跳过）
  // 三层求和：任何一层被误收都会读到尸体（叠 POISON：tt=0xFF）
  CHECK(run("s = 0\nfor x in keep:\n    for y in x:\n        s += y[0]\nassert s == 135450\n") == 0);
  CHECK(run("yk = [[i, [i + 1]] for i in range(300)]\n") == 0);  // 幼年宽结构
  fa.fail = 1;
  gc_minor(*vm);  // minor：非黑即死——残留不补标就是直接被扫
  fa.fail = 0;
  CHECK(vm->gc.gray_n == 0 && (vm->gc.arr_flags & 1) == 0);
  CHECK(run("s = 0\nfor x in yk:\n    s += x[0] + x[1][0]\nassert s == 90000\n") == 0);
  gc_unpin(*vm, p_env);
  vm_destroy(vm);
  set_env_var("PYLUA_GC_POISON", "");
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
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<garr>", env);
  };
  CHECK(run("old = [1, 2, 3, 4]\nimport gc\ngc.collect()\n") == 0);  // 幸存者升 OLD
  Value ov;
  CHECK(dict_get(*vm, env, v_ptrv(pyl_str_c(*vm, "old")), &ov));
  List* L = (List*)v_ptr(ov);
  CHECK(gc_is_old((GCObject*)L));
  // 全量回收后所有容器被补登记进第一轮缓冲（在列位置位）。2026-11-25 起写屏障按"在第一轮
  // 缓冲里"去重：L 还在缓冲里时，再往里放东西不会去登记（下次 minor 自然扫得到），也就到不了
  // "登记时扩容失败"这条路。先把补登记的两轮重扫走完——L 回到 OLD、不在任何缓冲里
  gc_minor(*vm);
  gc_minor(*vm);
  CHECK(gc_is_old((GCObject*)L) && !(L->h.marked & GC_REM_T1));
  Value young = v_ptrv(pyl_new_list(*vm));  // 幼年：仅经 L 可达（不另挂根）
  list_push(*vm, L, VAL_NONE);  // 预留容量：稍后那次 push 只剩屏障里的一次登记分配
  L->size--;
  vm->gc.rem_cap = vm->gc.rem_n;  // 白盒：记忆集"已满"，下一次登记必扩容
  void* (*real_fn)(void*, void*, size_t, size_t) = vm->alloc_fn;
  void* real_ud = vm->alloc_ud;
  vm->alloc_fn = null_alloc;
  list_push(*vm, L, young);       // 写屏障 → 登记 → 记忆集扩容失败 → rem_overflow
  vm->alloc_fn = real_fn;
  vm->alloc_ud = real_ud;
  CHECK(vm->gc.arr_flags & 2);
  CHECK(!(L->h.marked & GC_REM_T1));  // 登记失败：没进缓冲，在列位不置（否则此后它再收幼年值会被当成重复登记而漏扫）
  CHECK(L->items[L->size - 1] == young);
  gc_minor(*vm);                  // 入口分流：改做全量标记
  CHECK((vm->gc.arr_flags & 2) == 0);
  CHECK(v_is_ptr(L->items[L->size - 1]) && v_ptr(L->items[L->size - 1])->tt == T_LIST);
  gc_unpin(*vm, p_env);
  vm_destroy(vm);
  set_env_var("PYLUA_GC_POISON", "");
  mark("[grem] done\n");
}

// 终结器队列扩容失败：不终结、不置 FINALIZED，实例保活；下一轮重试且只终结一次。
// 断言间不跑脚本、stress 档跳过：脚本里每个安全点都可能做回收，把"延迟一轮"提前兑现
static void test_gc_finals_defer() {
  mark("[gfin] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);
  uint32_t p_env = gc_pin(*vm, v_ptrv(env));
  auto run = [&](const char* s) {
    env = (Dict*)v_ptr(vm->co->roots[p_env]);  // 可搬：上一轮脚本可能已搬迁，从 pin 根槽重取
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<garr>", env);
  };
  auto log_len = [&]() -> long {
    Value lv;
    if (!dict_get(*vm, env, v_ptrv(pyl_str_c(*vm, "log")), &lv)) return -1;
    return (long)((List*)v_ptr(lv))->size;
  };
  bool stress = vm->gc.stress != 0;
  if (!stress) {
    CHECK(run("log = []\n"
              "class F:\n"
              "    def __del__(self):\n"
              "        log.append(1)\n"
              "def mk():\n"
              "    return F()\n"
              "f = mk()\n"
              "f = None\n") == 0);
    fa.fail = 1;
    gc_full(*vm);   // 队列首配失败 → 实例复活保活、未终结
    fa.fail = 0;
    CHECK(log_len() == 0);
    gc_full(*vm);
    CHECK(log_len() == 1);  // 下一轮终结，且只一次
    gc_full(*vm);
    CHECK(log_len() == 1);
  }
  gc_unpin(*vm, p_env);
  vm_destroy(vm);
  mark("[gfin] done\n");
}

// 弱引用回调队列扩容失败：不清引用、不摘回调，referent 复活保活；下一轮回调只跑一次
//（断言口径同上：C 层读状态，stress 档跳过）
static void test_gc_weak_defer() {
  mark("[gweak] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);
  uint32_t p_env = gc_pin(*vm, v_ptrv(env));
  auto run = [&](const char* s) {
    env = (Dict*)v_ptr(vm->co->roots[p_env]);  // 可搬：上一轮脚本可能已搬迁，从 pin 根槽重取
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<garr>", env);
  };
  auto lookup = [&](const char* name, Value* out) {
    return dict_get(*vm, env, v_ptrv(pyl_str_c(*vm, name)), out);
  };
  bool stress = vm->gc.stress != 0;
  if (!stress) {
    CHECK(run("import weakref\n"
              "log = []\n"
              "class W:\n"
              "    pass\n"
              "def mk():\n"
              "    return W()\n"
              "w = mk()\n"
              "r = weakref.ref(w, lambda ref: log.append(1))\n"
              "w = None\n") == 0);
    Value r = VAL_NONE, lv = VAL_NONE, out;
    uint32_t p_r = 0, p_log = 0;
    if (!lookup("r", &r) || !lookup("log", &lv)) {
      CHECK(false);
    } else {
    p_r = gc_pin(*vm, r);
    p_log = gc_pin(*vm, lv);
    fa.fail = 1;
    gc_full(*vm);   // 队列首配失败 → 引用与回调原样保留、referent 复活
    fa.fail = 0;
    CHECK(pyl_pcall(*vm, r, nullptr, 0, &out) == 0 && v_is_ptr(out));  // r() 仍拿到对象
    CHECK(((List*)v_ptr(lv))->size == 0);
    gc_full(*vm);
    CHECK(((List*)v_ptr(lv))->size == 1);  // 下一轮回调，且只一次
    CHECK(pyl_pcall(*vm, r, nullptr, 0, &out) == 0 && out == VAL_NONE);  // 引用已清
    gc_full(*vm);
    CHECK(((List*)v_ptr(lv))->size == 1);
    gc_unpin(*vm, p_log);
    gc_unpin(*vm, p_r);
    }
  }
  gc_unpin(*vm, p_env);
  vm_destroy(vm);
  mark("[gweak] done\n");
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
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<garr>", env);
  };
  CHECK(run("def gen():\n"
            "    yield 1\n"
            "def mk():\n"
            "    try:\n"
            "        return gen()\n"
            "    except MemoryError:\n"
            "        return 'oom'\n") == 0);
  Value mk = VAL_NONE, out;
  CHECK(dict_get(*vm, env, v_ptrv(pyl_str_c(*vm, "mk")), &mk));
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
//  ③ _str 查找命中 u32str 条目（文本等价、同哈希），反向亦然
//  ④ 有意的语义收窄：_str 查找不调实例键的 __eq__（native 字符串键表里的实例键不再
//     可能被字符串键命中；脚本层 d["x"] 仍走通用函数）
static void test_dict_memo_str() {
  mark("[dms] enter\n");
  FailAlloc fa; fa.fail = 0;
  VM* vm = vm_create(fa_alloc, &fa);
  Dict* env = pyl_new_dict(*vm);
  uint32_t p_env = gc_pin(*vm, v_ptrv(env));
  auto run = [&](const char* s) {
    env = (Dict*)v_ptr(vm->co->roots[p_env]);  // 可搬：从 pin 根槽重取
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<dict-str>", env);
  };
  auto get = [&](const char* name) -> Value {
    env = (Dict*)v_ptr(vm->co->roots[p_env]);
    Value v = VAL_NONE;
    dict_get_str(*vm, env, pyl_str_c(*vm, name), &v);
    return v;
  };
  Value out;
  // ①
  Dict* plain = pyl_new_dict(*vm);
  uint32_t p_plain = gc_pin(*vm, v_ptrv(plain));
  dict_set(*vm, plain, v_ptrv(pyl_str_c(*vm, "a")), v_int48(1));
  dict_set_str(*vm, plain, pyl_str_c(*vm, "b"), v_int48(2));
  CHECK(plain->generic == 0);
  CHECK(dict_get_str(*vm, plain, pyl_str_c(*vm, "b"), &out) && v_int(out) == 2);
  CHECK(dict_get(*vm, plain, v_ptrv(pyl_str_c(*vm, "a")), &out) && v_int(out) == 1);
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
    dict_set_str(*vm, d, pyl_str_c(*vm, buf), v_int48(i));
  }
  CHECK(d->ecap >= 340);
  long h1 = v_int(calls->items[0]);
  CHECK(h1 == h0);
  bool all = true;
  for (int i = 0; i < 300; i++) {  // 删除触发压缩 rehash
    snprintf(buf, sizeof buf, "s%d", i);
    if (!dict_del_str(*vm, d, pyl_str_c(*vm, buf))) all = false;
  }
  CHECK(all);  // 死槽留到下次压缩 rehash 再清（与通用 dict_del 同）
  CHECK(v_int(calls->items[0]) == h1);
  all = true;
  for (uint32_t i = 0; i < keys->size; i++) {
    if (!dict_get(*vm, d, keys->items[i], &out) || v_int(out) != (int64_t)i) all = false;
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
    dict_set_str(*vm, t, pyl_str_c(*vm, buf), v_int48(i));
  }
  CHECK(t->ecap >= 350);
  CHECK(run("ok = t['k299'] == 299\n"
            "for i in range(50):\n"
            "    ok = ok and t[(i, i + 1)] == i\n"
            "assert ok\n") == 0);
  // ③ u32str 键
  Dict* u = pyl_new_dict(*vm);
  uint32_t p_u = gc_pin(*vm, v_ptrv(u));
  Str* abc = pyl_str_c(*vm, "abc");
  Value uv = v_ptrv(pyl_u32str_from_str(*vm, abc));
  uint32_t p_uv = gc_pin(*vm, uv);
  dict_set(*vm, u, uv, v_int48(5));
  CHECK(dict_get_str(*vm, u, abc, &out) && v_int(out) == 5);  // str 键命中 u32str 条目
  dict_set_str(*vm, u, abc, v_int48(6));                      // 同一逻辑键：覆写
  CHECK(u->elive == 1);
  CHECK(dict_get(*vm, u, uv, &out) && v_int(out) == 6);       // u32str 键命中 str 条目
  CHECK(dict_find_index_str(*vm, u, abc) == 0);
  CHECK(dict_del_str(*vm, u, abc) && u->elive == 0);
  // ④ 有意的语义收窄：_str 查找不调实例键的 __eq__（是否恰好同桶取决于哈希位，这里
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
  CHECK(!dict_get_str(*vm, e, x, &out));
  CHECK(v_int(eqcalls->items[0]) == 0);  // 没调 __eq__
  dict_set_str(*vm, e, x, v_int48(2));  // _str 写入不匹配实例键 → 新增条目
  CHECK(e->elive == 2 && dict_get_str(*vm, e, x, &out) && v_int(out) == 2);
  CHECK(v_int(eqcalls->items[0]) == 0);
  uint32_t pins[] = {p_eq, p_e, p_uv, p_u, p_t, p_calls, p_keys, p_d, p_plain, p_env};
  for (uint32_t p : pins) gc_unpin(*vm, p);
  vm_destroy(vm);
  mark("[dms] done\n");
}

// threads worker 硬 OOM：子 VM 内任一阶段 OOM → 结果文本 "out of memory"、进程不崩
//（原实现：pyl_pcall 之前的分配与 pyl_strvalue 无落点，抛错即崩）。FAIL_HARD 的 N 取
// 引导段之后的三处：引导后早期 / threads 模块装载期 / 用户函数内
static void test_threads_oom() {
  mark("[thoom] enter\n");
  FILE* f = fopen("_thtest_oom.pyl", "w");
  if (!f) { CHECK(false); return; }
  fputs("def boom(n):\n"
        "    a = []\n"
        "    for i in range(200000):\n"
        "        a.append([i] * 8)\n"
        "    return len(a)\n", f);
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
    CHECK(pyl_run_source_env(*vm, src, (uint32_t)strlen(src), "<thoom>", env) == 0);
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
    LocalPin lpenv(*vm, envv);
    auto env = [&]() -> Dict* { return (Dict*)v_ptr(envv); };
    auto run = [&](const char* s) {
      return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<rscope>", env());
    };
    CHECK(run("class Box:\n"
              "    def __init__(self, n):\n"
              "        self.n = n\n"
              "def mkbox(n):\n"
              "    return Box(n)\n"
              "def nextbox(b):\n"
              "    return Box(b.n + 1)\n") == 0);
    Value mkbox, nextbox;
    CHECK(dict_get(*vm, env(), v_ptrv(pyl_str_c(*vm, "mkbox")), &mkbox));
    CHECK(dict_get(*vm, env(), v_ptrv(pyl_str_c(*vm, "nextbox")), &nextbox));
    LocalPin lpmk(*vm, mkbox), lpnext(*vm, nextbox);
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
  for (GCObject* o = vm.gc.objects; o; o = o->next) n++;
  return n;
}
// ① 无根跨重入：out / 迭代器产出 / 调用返回值都只存在于 C 局部；每轮调一次 storm
//（脚本里开 gc.stress——每个安全点全量回收）
static Value kt_win_iter(VM& vm, Value gen, Value storm) {
  // LocalPin 只跟踪地址：必须在**任何重入点之前**构造。pyl_getiter 跑用户 __iter__（可 GC 搬走
  // storm），放到它后面注册就等于把陈旧值挂上链。
  LocalPin lpstorm(vm, storm);
  Rooted<List*> out(vm, pyl_new_list(vm));  // ABI v7：跨 pyl_call 重入必须显式挂根
  Value it = pyl_getiter(vm, gen);
  PinGuard pit(vm, it);                     // 迭代器跨 __next__ 重入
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
  LocalPin lpmk(vm, mk), lpstorm(vm, storm);  // 两个回调都可搬
  Value r = pyl_call(vm, mk, nullptr, 0);
  PinGuard pr(vm, r);  // ABI v7：返回值不自动入根，跨下一次重入须显式钉住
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
  if (vm.gc.immix) {
    // Immix 保守 C 栈扫描把测试帧里仍持有的函数（C 局部 Value）视作根：它会在后续
    // full 里被晋升，老年代对象数暂时 +N。这里要验的是"不再持续积累"——连续 full
    // 计数收敛即通过（semispace 轨仍按精确复原断言）。
    bool stable = false;
    for (int k = 0; k < 3 && !stable; k++) {
      gc_full(vm);
      uint32_t nn = kt_count_objects(vm);
      stable = (nn == now);
      now = nn;
    }
    collected = stable;
  } else {
    collected = (now == n0);
  }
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
  // Root<Dict>：字典跨 GC 保活 + 内容可读（容器类搬移的典型路径）
  {
    Dict* d = pyl_new_dict(*vm);
    Root<Dict> rd(*vm, d);
    dict_set_str(*vm, d, pyl_str_c(*vm, "k"), pyl_int(*vm, 42));
    gc_full(*vm);
    Value got;
    NoGCGuard g(*vm);
    CHECK(dict_get_str(*vm, rd.raw(g), pyl_str_c(*vm, "k"), &got) && v_int(got) == 42);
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
    CHECK(kt_count_objects(*vm) == n0);         // 无根对象被回收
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
    eng.def_native("kt_win_iter", [](VM& vm, uint32_t ab, int nargs, Dict*) -> Value {
      (void)nargs;
      Value gen = vm.co->stack[ab], storm = vm.co->stack[ab + 1];
      return kt_win_iter(vm, gen, storm);
    });
    eng.def_native("kt_win_adopt", [](VM& vm, uint32_t ab, int nargs, Dict*) -> Value {
      (void)nargs;
      Value mk = vm.co->stack[ab], storm = vm.co->stack[ab + 1];
      return kt_win_adopt(vm, mk, storm);
    });
    eng.def_native("kt_win_release", [](VM& vm, uint32_t ab, int nargs, Dict*) -> Value {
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
    CHECK(dict_get_str(evm, evm.builtins, pyl_str_c(evm, "kt_win_iter"), &f_iter));
    CHECK(dict_get_str(evm, evm.builtins, pyl_str_c(evm, "kt_win_adopt"), &f_adopt));
    CHECK(dict_get_str(evm, evm.builtins, pyl_str_c(evm, "kt_win_release"), &f_rel));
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
// 守卫本身不跑用户代码。要验的是：计数按"构造时的值"恢复；错误（longjmp）穿过守卫所在的 native
// 帧之后计数照样恢复——每条落点路径各走一遍（调度循环的 try/except、pcall、排序 / json 这类本地
// setjmp、生成器首帧的默认值求值、宿主的返回值转换）；登记栈数组的扩容与扩容失败。
// 配 PYLUA_APICHECK 构建再跑一遍，出口断言（本层没有登记残留）才会生效。
// 阳性对照：把 pyl_gc_pause_land 临时改成空操作，"错误穿过落点"的用例必须失败。
static int64_t gp_enabled(VM& vm) { return pyl_gc_is_disabled(vm) ? 0 : 1; }

static Value gp_state(VM& vm, uint32_t ab, int nargs, Dict*) {
  (void)ab; (void)nargs;
  return pyl_int(vm, (int64_t)vm.gc.user_pause * 1000 + vm.pause_n);
}
// 两层嵌套：构造加一、析构回到构造时的值；登记栈同步进出
static Value gp_basic(VM& vm, uint32_t ab, int nargs, Dict*) {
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
static Value gp_window(VM& vm, uint32_t ab, int nargs, Dict*) {
  (void)nargs;
  Value fn = vm.co->stack[ab];  // 实参在开窗口之前取（pyl_call 可搬栈，每次经下标读）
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
static Value gp_toggle(VM& vm, uint32_t ab, int nargs, Dict*) {
  (void)nargs;
  Value fn = vm.co->stack[ab];
  int before = vm.gc.user_pause;
  {
    GcPause p(vm);
    pyl_call(vm, fn, nullptr, 0);
  }
  return pyl_int(vm, vm.gc.user_pause == before ? 1 : 0);
}
// 错误穿过守卫：窗口内调一个会抛的脚本函数，longjmp 跳过析构
static Value gp_raise(VM& vm, uint32_t ab, int nargs, Dict*) {
  (void)nargs;
  Value fn = vm.co->stack[ab];
  GcPause p(vm);
  return pyl_call(vm, fn, nullptr, 0);
}
// 带实参的窗口（叠多层用）
static Value gp_win(VM& vm, uint32_t ab, int nargs, Dict*) {
  (void)nargs;
  Value fn = vm.co->stack[ab], k = vm.co->stack[ab + 1];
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
    eng.def_native("gp_state", [](VM& vm, uint32_t ab, int nargs, Dict* kw) -> Value { return gp_state(vm, ab, nargs, kw); });
    eng.def_native("gp_basic", [](VM& vm, uint32_t ab, int nargs, Dict* kw) -> Value { return gp_basic(vm, ab, nargs, kw); });
    eng.def_native("gp_window", [](VM& vm, uint32_t ab, int nargs, Dict* kw) -> Value { return gp_window(vm, ab, nargs, kw); });
    eng.def_native("gp_toggle", [](VM& vm, uint32_t ab, int nargs, Dict* kw) -> Value { return gp_toggle(vm, ab, nargs, kw); });
    eng.def_native("gp_raise", [](VM& vm, uint32_t ab, int nargs, Dict* kw) -> Value { return gp_raise(vm, ab, nargs, kw); });
    eng.def_native("gp_win", [](VM& vm, uint32_t ab, int nargs, Dict* kw) -> Value { return gp_win(vm, ab, nargs, kw); });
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
              "def g(a=gp_raise(boom)):\n"  // 默认值在首次恢复时求值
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
              "    m |= (gc.isenabled() and gp_state() == 0) << 7\n"  // sort 的本地 setjmp 落点
              "    try:\n"
              "        json.dumps(W(), default=dh)\n"
              "    except ValueError:\n"
              "        pass\n"
              "    m |= (gc.isenabled() and gp_state() == 0) << 8\n"  // json 的本地 setjmp 落点
              "    it = g()\n"
              "    try:\n"
              "        next(it)\n"
              "    except ValueError:\n"
              "        pass\n"
              "    m |= (gc.isenabled() and gp_state() == 0) << 9\n"  // 生成器首帧的默认值求值
              "    return m\n") == 0);
    Value m = eng.call<Value>("run");
    int64_t mask = -1;
    CHECK(v_as_int64(evm, m, &mask) && mask == 1023);
    if (mask != 1023) fprintf(stderr, "[gpause] script mask = %lld (expected 1023)\n", (long long)mask);
    CHECK(evm.pause_cap >= 128);  // deep(70) 让登记栈扩了容

    // 宿主：pcall 落点
    Value f_raise = VAL_NONE, out = VAL_NONE, args[1] = {eng.global("boom")};
    CHECK(dict_get_str(evm, evm.builtins, pyl_str_c(evm, "gp_raise"), &f_raise));
    CHECK(pyl_pcall(evm, f_raise, args, 1, &out) == 1);
    CHECK(gp_enabled(evm) == 1 && evm.pause_n == 0);
    // 宿主：返回值转换里迭代脚本对象（guarded_from 的本地 setjmp 落点——落点之后还要跑脚本的 __str__）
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
  // 登记栈数组第一次分配失败：抛预置 MemoryError，不留半截状态；之后可用
  {
    FailAlloc fa; fa.fail = 0;
    VM* vm = vm_create(fa_alloc, &fa);
    CHECK(vm->pauses == nullptr && vm->pause_n == 0 && vm->pause_cap == 0);
    fa.fail = 1;
    Value out = VAL_NONE;
    int rc = pyl_pcall_native(*vm, gp_one, nullptr, &out);
    fa.fail = 0;
    CHECK(rc == 1);
    CHECK(v_is_ptr(out) && v_ptr(out) == v_ptr(vm->mem_err));
    CHECK(vm->pause_n == 0 && vm->pause_cap == 0 && vm->gc.user_pause == 0);
    rc = pyl_pcall_native(*vm, gp_one, nullptr, &out);
    CHECK(rc == 0 && vm->pause_n == 0 && vm->pause_cap == 16 && vm->gc.user_pause == 0);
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
  eng.def_native("pr_call", [](VM& vm, uint32_t ab, int nargs, Dict*) -> Value {
    (void)nargs;
    // 两个实参的 native：自己的区占 [0, 4)，栈顶 = 4；它在 native 层调脚本函数，返回值暂居 [4]
    Value r = pyl_call(vm, vm.co->stack[ab], nullptr, 0);
    return pyl_int(vm, v_is_ptr(r) ? 1 : 0);
  });
  eng.def_native("pr_gc", [](VM& vm, uint32_t ab, int nargs, Dict*) -> Value {
    (void)ab; (void)nargs;
    gc_full(vm);  // 参数同样多：栈顶又是 4——APICHECK 档在这里校验死区恒 NONE
    return pyl_int(vm, 0);
  });
  CHECK(eng.run_source("class Box:\n    pass\ndef mkbox():\n    return Box()\n") == 0);
  Value f1 = VAL_NONE, f2 = VAL_NONE, out = VAL_NONE;
  CHECK(dict_get_str(evm, evm.builtins, pyl_str_c(evm, "pr_call"), &f1));
  CHECK(dict_get_str(evm, evm.builtins, pyl_str_c(evm, "pr_gc"), &f2));
  Value mk = eng.global("mkbox"), nil = VAL_NONE;
  Value a1[2] = {mk, nil}, a2[2] = {nil, nil};
  CHECK(pyl_pcall(evm, f1, a1, 2, &out) == 0);
  int64_t got = 0;
  CHECK(v_as_int64(evm, out, &got) && got == 1);  // 脚本函数确实返回了一个对象
  // 宿主层：栈顶回到 0；清水位以下不许留残值——刚才暂居返回值的是 [4]（第一个 native 自己的区
  // 占 [0, 4)，它在 native 层调的脚本函数把返回值暂居在栈顶之外的那一格）
  CHECK(evm.main_co.stack_top == 0);
  bool clean = true;
  for (uint32_t i = 0; i < 64; i++)
    if (evm.main_co.stack[i] != VAL_NONE) clean = false;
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
  dict_set_str(vm, d, pyl_str_c(vm, key), v);
}
static Value rd_get(VM& vm, Dict* d, const char* key) {
  Value out = VAL_NONE;
  return dict_get_str(vm, d, pyl_str_c(vm, key), &out) ? out : VAL_NONE;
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
  mark("[remdedup] enter\n");
  // 本用例验证老年代晋升 + 记忆集双缓冲时序：Immix 下被保守 C 栈扫描钉住的对象不搬迁/
  // 不晋升（pin-only 原址保活），因此按 PYLUA_NO_MOVE=1（无年轻代、非移动晋升阶梯）覆盖。
  gc_env_set("PYLUA_NO_MOVE", "1");
  VM* vm = vm_create();
  Dict* d = pyl_new_dict(*vm);
  uint32_t pd = gc_pin(*vm, v_ptrv(d));  // 根：栈槽
  auto dcur = [&]() { return d = (Dict*)v_ptr((*vm).co->roots[pd]); };
  // d：NEW → SURVIVAL → OLD（搬迁下晋升轮次可能多于两次；跑到 OLD 为止）
  for (int i = 0; i < 6 && !gc_is_old((GCObject*)dcur()); i++) gc_minor(*vm);
  CHECK(gc_is_old((GCObject*)d));

  // ① 晋升补登记的那一次：老容器已有的幼年子对象要被扫两轮才晋升
  {
    Value cv = rd_new_marked(*vm, 10);
    rd_store(*vm, d, "c0", cv);  // 写屏障：d 已在第一轮缓冲里 → 不重复登记
    CHECK((d->h.marked & GC_REM_T1) != 0);
    gc_minor(*vm);  // 第一轮扫 d → c0 标记（SURVIVAL）；d 转入第二轮
    dcur();
    CHECK((d->h.marked & GC_REM_T1) == 0);
    gc_minor(*vm);  // 第二轮 → c0 OLD
    dcur();
    CHECK(rd_list_ok(*vm, rd_get(*vm, d, "c0"), 10));
  }

  // ② 2026-11-23 那个真因的时序：容器在第二轮缓冲里等待最后一轮重扫时，又收到一个新对象。
  //    按 TOUCHED 去重会拦下这次登记（"已经 TOUCHED 了"）——新对象只被扫一轮就以 SURVIVAL
  //    龄暴露，下一轮 minor 被误收。按"在第一轮缓冲里"去重不拦：它在第二轮里，没有在列位。
  {
    Value c1 = rd_new_marked(*vm, 20);
    rd_store(*vm, d, "c1", c1);  // d 是 OLD、不在任何缓冲里 → 登记进第一轮
    CHECK((d->h.marked & GC_REM_T1) != 0);
    gc_minor(*vm);  // d 转入第二轮（c1：SURVIVAL）
    dcur();
    CHECK((d->h.marked & GC_REM_T1) == 0);
    Value c2 = rd_new_marked(*vm, 21);
    rd_store(*vm, d, "c2", c2);  // d 在第二轮里等待最后一轮，又收到新对象 → 必须重新进第一轮
    CHECK((d->h.marked & GC_REM_T1) != 0);
    gc_minor(*vm);  // 第二轮扫 d（c2 标记）+ 第一轮再扫一次；c2：SURVIVAL
    gc_minor(*vm);  // 没有任何新的写屏障事件：这一轮必须还扫到 d，c2 才能晋升
    dcur();
    CHECK(rd_list_ok(*vm, rd_get(*vm, d, "c1"), 20));
    CHECK(rd_list_ok(*vm, rd_get(*vm, d, "c2"), 21));
  }

  // ③ major 的整程清扫给每个幸存对象清在列位：major 之前登记在第一轮缓冲里的容器，major
  //    之后再收新对象必须还能被扫到（缓冲在 major 收尾时整体丢弃，不能靠回去挨个清）
  {
    Value c3 = rd_new_marked(*vm, 30);
    rd_store(*vm, d, "c3", c3);  // d 登记进第一轮（在列位置位）
    CHECK((d->h.marked & GC_REM_T1) != 0);
    gc_full(*vm);  // major：清扫时清位，收尾丢弃缓冲，随后全堆补登记（重新置位）
    dcur();
    Value c4 = rd_new_marked(*vm, 40);
    rd_store(*vm, d, "c4", c4);  // d 已在第一轮缓冲里（全堆补登记）→ 不重复登记，c4 随 d 被扫到
    gc_minor(*vm);
    gc_minor(*vm);
    gc_minor(*vm);
    dcur();
    CHECK(rd_list_ok(*vm, rd_get(*vm, d, "c3"), 30));
    CHECK(rd_list_ok(*vm, rd_get(*vm, d, "c4"), 40));
  }

  // ④ 重复登记不再累积：老列表在两次 minor 之间收 2000 个新对象，记忆集里不新增一项
  {
    List* big = pyl_new_list(*vm);
    uint32_t pb = gc_pin(*vm, v_ptrv(big));
    auto bigp = [&]() -> List* { return (List*)v_ptr(vm->co->roots[pb]); };  // 可搬：每轮从根槽重取
    gc_minor(*vm);
    gc_minor(*vm);  // → OLD
    CHECK(gc_is_old((GCObject*)bigp()));
    // 搬迁式晋升只在子图含幼年值时才补登记；空列表晋升时不需要登记，第一次写入幼年值才登记
    list_push(*vm, bigp(), v_ptrv(pyl_new_list(*vm)));
    CHECK((bigp()->h.marked & GC_REM_T1) != 0);
    uint32_t r0 = vm->gc.rem_n;
    for (int i = 0; i < 1999; i++) list_push(*vm, bigp(), v_ptrv(pyl_new_list(*vm)));
    CHECK(vm->gc.rem_n == r0);  // 同一个持有者只登记一次
    gc_minor(*vm);
    gc_minor(*vm);
    gc_minor(*vm);
    CHECK(bigp()->size == 2000);
    bool all_ok = true;
    for (uint32_t i = 0; i < bigp()->size; i++) {
      Value v = bigp()->items[i];
      all_ok = all_ok && v_is_ptr(v) && v_ptr(v)->tt == T_LIST && ((List*)v_ptr(v))->size == 0;
    }
    CHECK(all_ok);
    gc_unpin(*vm, pb);
  }

  // ⑤ 老容器在第二轮缓冲里、连续收多个新对象：只登记一次，且都存活
  {
    List* h = pyl_new_list(*vm);
    uint32_t ph = gc_pin(*vm, v_ptrv(h));
    auto hp = [&]() -> List* { return (List*)v_ptr(vm->co->roots[ph]); };
    gc_minor(*vm);
    gc_minor(*vm);
    gc_minor(*vm);  // 晋升补登记的那一轮：转进第二轮
    list_push(*vm, hp(), rd_new_marked(*vm, 1));  // h OLD、不在任何缓冲 → 登记
    gc_minor(*vm);  // h 转入第二轮
    uint32_t r0 = vm->gc.rem_n;
    for (int i = 0; i < 500; i++) list_push(*vm, hp(), rd_new_marked(*vm, i));
    CHECK(vm->gc.rem_n == r0 + 1);  // 只登记一次
    gc_minor(*vm);
    gc_minor(*vm);
    gc_minor(*vm);
    bool all_ok = hp()->size == 501;
    for (uint32_t i = 0; i < hp()->size && all_ok; i++)
      all_ok = rd_list_ok(*vm, hp()->items[i], i == 0 ? 1 : (int)(i - 1));
    CHECK(all_ok);
    gc_unpin(*vm, ph);
  }

  gc_unpin(*vm, pd);
  vm_destroy(vm);
  gc_env_set("PYLUA_NO_MOVE", "");
  mark("[remdedup] done\n");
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
  for (GCObject* o = vm.gc.objects; o; o = o->next)
    if (o == p) return true;
  return false;
}
static void test_major_flip_floating() {
  mark("[mflip] enter\n");
  VM* vm = vm_create();
  if (vm->gc.stress == 0) {
    // 旧白子对象：先 pin 住做一次 full 晋升 OLD，再 unpin 成为"无根旧白"。
    List* child = mf_tmp_list(*vm);
    uint32_t pc = gc_pin(*vm, v_ptrv(child));
    gc_full(*vm);
    child = (List*)v_ptr(vm->co->roots[pc]);  // 可搬：晋升后地址以根槽为准
    gc_unpin(*vm, pc);
    CHECK(mf_live(*vm, (GCObject*)child));  // OLD 对象还躺在堆上（未被根引用）
    // 启动增量 major（gc_check 先 minor 再因阈值启动 PROPAGATE）
    vm->gc.live_bytes_last_major = 0;
    vm->gc.young_bytes = vm->gc.total_bytes + (1u << 20);
    gc_check(*vm);
    CHECK(vm->gc.phase == GCS_PROPAGATE);
    // 增量窗口内新分配 parent 并引用旧白 child；parent 无根（gc_alloc_tmp 不入保活表）。
    List* parent = mf_tmp_list(*vm);
    list_push(*vm, parent, v_ptrv(child));
    // 走完本轮：翻白若发生在 major_start，parent 会以"新白"漂过 sweep 并晋升 OLD，
    // 而 child 被回收——parent.items[0] 即悬垂。修复后两者都应在 atomic 被收。
    int guard = 0;
    while (vm->gc.phase != GCS_PAUSE && guard++ < 100000) gc_check(*vm);
    CHECK(vm->gc.phase == GCS_PAUSE);
    CHECK(!mf_live(*vm, (GCObject*)child));
    CHECK(!mf_live(*vm, (GCObject*)parent));  // 修复前此处为真（浮垃圾晋升）
    // parent 已释放：仅比对指针，不再解引用。
  }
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
  VM* vm = vm_create();
  // stress 档跳过：那种模式下每个 gc_check 都直接做全量回收，进不了"增量标记进行中"这个阶段
  if (vm->gc.stress == 0) {
    // 持有者 H（空列表）与两个"抽屉" P1、P2（各装一个对象）——抽屉在标记开始时是灰的、还没遍历，
    // 里面的对象此刻是旧白（本轮死候选）。顺序：先钉抽屉、后钉 H
    Value x1 = rd_new_marked(*vm, 111);  // 旧白对象 C1
    Value x2 = rd_new_marked(*vm, 222);  // 旧白对象 X
    List* P1 = pyl_new_list(*vm);
    list_push(*vm, P1, x1);
    uint32_t p1 = gc_pin(*vm, v_ptrv(P1));
    List* P2 = pyl_new_list(*vm);
    list_push(*vm, P2, x2);
    uint32_t p2 = gc_pin(*vm, v_ptrv(P2));
    List* H = pyl_new_list(*vm);
    uint32_t ph = gc_pin(*vm, v_ptrv(H));
    auto P1p = [&]() -> List* { return (List*)v_ptr(vm->co->roots[p1]); };
    auto P2p = [&]() -> List* { return (List*)v_ptr(vm->co->roots[p2]); };
    auto Hp = [&]() -> List* { return (List*)v_ptr(vm->co->roots[ph]); };
    gc_full(*vm);  // 全部晋升 OLD；相位回到 PAUSE
    CHECK(vm->gc.phase == GCS_PAUSE);
    // 可搬：晋升后地址以根槽为准，抽屉里的值同样从抽屉重取
    x1 = P1p()->items[0];
    x2 = P2p()->items[0];
    // 强制启动一轮增量 major：下一次 gc_check 先做一次 minor，再因为"存活量翻倍"启动周期
    vm->gc.live_bytes_last_major = 0;
    vm->gc.young_bytes = vm->gc.total_bytes + (1u << 20);
    gc_check(*vm);
    CHECK(vm->gc.phase == GCS_PROPAGATE);  // 标记进行中
    // 翻白已下移到 atomic 尾部：增量标记期间 current_white 仍是本轮旧白（Death 色在 atomic 才翻）。
    // x1/x2 未着色即与 current_white 同色，仍是本轮死候选。
    uint16_t old_white = (uint16_t)(vm->gc.current_white & 1);
    CHECK(ib_color((GCObject*)v_ptr(x1)) == old_white);  // C1 未标：本轮死候选
    CHECK(ib_color((GCObject*)v_ptr(x2)) == old_white);
    CHECK(ib_color((GCObject*)P1p()) == GC_GRAY);  // 抽屉灰着、待遍历
    // 白盒：H 作为根在标记开始时被压进了灰栈——先把它摘出来，再涂黑。不摘的话，走完这轮时
    // 它照样会被遍历一遍，子对象因此得救：那样测到的是那次遍历，不是写屏障
    {
      uint32_t n = vm->gc.gray_n;
      bool found = false;
      for (uint32_t i = 0; i < n; i++) {
        if (vm->gc.gray[i] == (GCObject*)Hp()) {
          vm->gc.gray[i] = vm->gc.gray[--n];
          found = true;
          break;
        }
      }
      CHECK(found);
      vm->gc.gray_n = n;
    }
    ib_paint((GCObject*)Hp(), GC_BLACK);         // 白盒：持有者涂黑（它的内容为空，不漏标）

    // ① 旧白对象放进黑色容器：子对象被标灰，持有者保持黑色；抽屉里删掉它之后它只经 H 可达
    uint32_t g0 = vm->gc.gray_n;
    list_push(*vm, Hp(), x1);
    CHECK(ib_color((GCObject*)v_ptr(x1)) == GC_GRAY);   // 屏障把子对象标灰了
    CHECK(vm->gc.gray_n == g0 + 1);              // 入了一次灰栈
    CHECK(ib_color((GCObject*)Hp()) == GC_BLACK);   // 持有者没有被重灰
    P1p()->items[0] = VAL_NONE;                  // 现在 C1 只经 H 可达
    // ② 新建的容器里放着旧白对象，再放进黑色容器
    List* L2 = pyl_new_list(*vm);
    list_push(*vm, L2, x2);  // 写屏障：L2 自己还是白的（本轮新分配）→ 三色屏障不动
    CHECK(ib_color((GCObject*)v_ptr(x2)) == old_white);     // X 仍未着色
    list_push(*vm, Hp(), v_ptrv(L2));  // 黑容器收下 L2（当前白）→ L2 必须被标灰，否则没人遍历它
    CHECK(ib_color((GCObject*)L2) == GC_GRAY);
    P2p()->items[0] = VAL_NONE;                  // 现在 X 只经 L2 → H 可达
    // ③ 普通的新对象放进黑色容器
    Value c3 = rd_new_marked(*vm, 333);
    list_push(*vm, Hp(), c3);
    CHECK(ib_color((GCObject*)Hp()) == GC_BLACK);
    CHECK(Hp()->size == 3);
    // 把这一轮走完：步进到灰栈空 → 原子收尾 → 整程清扫
    int guard = 0;
    while (vm->gc.phase != GCS_PAUSE && guard++ < 100000) gc_check(*vm);
    CHECK(vm->gc.phase == GCS_PAUSE);
    CHECK(Hp()->size == 3);
    CHECK(rd_list_ok(*vm, Hp()->items[0], 111));    // ① C1 活着
    Value v2 = Hp()->items[1];
    CHECK(v_is_ptr(v2) && v_ptr(v2)->tt == T_LIST);
    List* l2 = (List*)v_ptr(v2);
    CHECK(l2->size == 1 && rd_list_ok(*vm, l2->items[0], 222));  // ② L2 和里面的 X 都活着
    CHECK(rd_list_ok(*vm, Hp()->items[2], 333));    // ③ C3 活着
    // 再收两轮，确认它们已经稳定（晋升为老年代、不再依赖任何缓冲）
    gc_minor(*vm);
    gc_minor(*vm);
    CHECK(rd_list_ok(*vm, Hp()->items[0], 111));
    l2 = (List*)v_ptr(Hp()->items[1]);
    CHECK(l2->size == 1 && rd_list_ok(*vm, l2->items[0], 222));
    CHECK(rd_list_ok(*vm, Hp()->items[2], 333));
    gc_unpin(*vm, ph);
    gc_unpin(*vm, p2);
    gc_unpin(*vm, p1);
  }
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
  for (GCObject* x = vm.gc.objects; x; x = x->next)
    if (x == o) return true;
  return false;
}

// 强制启动一轮增量 major：下一次 gc_check 先做一次 minor，再因为"存活量翻倍"启动周期。
// 返回时根刚入灰栈、一个都还没弹出
static bool gf_enter_propagate(VM& vm) {
  vm.gc.live_bytes_last_major = 0;
  vm.gc.young_bytes = vm.gc.total_bytes + (1u << 20);
  gc_check(vm);
  return vm.gc.phase == GCS_PROPAGATE;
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
  CHECK(pyl_run_source_env(*vm, src, (uint32_t)strlen(src), "<plcmeta>", env1) == 0);
  env1 = (Dict*)v_ptr(vm->co->roots[pe1]);  // 可搬：脚本经 RETURN 安全点的 minor 可能已搬迁
  Value refv;
  CHECK(dict_get_str(*vm, env1, pyl_str_c(*vm, "f"), &refv));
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
      pyl_call(*vm, pyl_make_module_fn(*vm, q, env2), nullptr, 0);
      Value fv;
      CHECK(dict_get_str(*vm, env2, pyl_str_c(*vm, "f"), &fv));
      if (v_is_ptr(fv) && v_ptr(fv)->tt == T_FUNCTION) {
        Proto* rp = ((Function*)v_ptr(refv))->p;
        Proto* qp = ((Function*)v_ptr(fv))->p;
        CHECK(str_is(qp->doc, "doc of f") && str_is(rp->doc, "doc of f"));
        CHECK(str_is(qp->qualname, "f") && str_is(rp->qualname, "f"));
        CHECK(qp->first_line == 1 && rp->first_line == 1);
        {  // 注解（PEP 649）：往返后 __annotations__ 仍求值出同样的类型对象；两份字典条目数一致
          Value qa = pyl_getattr(*vm, fv, pyl_str_c(*vm, "__annotations__"));
          uint32_t pqa = gc_pin(*vm, qa);
          Value ra = pyl_getattr(*vm, refv, pyl_str_c(*vm, "__annotations__"));
          uint32_t pra = gc_pin(*vm, ra);
          Value ai = VAL_NONE, ri = VAL_NONE;
          CHECK(v_is_ptr(qa) && v_ptr(qa)->tt == T_DICT &&
                dict_get_str(*vm, (Dict*)v_ptr(qa), pyl_str_c(*vm, "a"), &ai) &&
                v_ptr(ai) == (GCObject*)vm->prim_types[PK_INT]);
          CHECK(v_is_ptr(ra) && v_ptr(ra)->tt == T_DICT &&
                dict_get_str(*vm, (Dict*)v_ptr(ra), pyl_str_c(*vm, "return"), &ri) &&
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
    CHECK(pyl_run_source_env(*vm, src, len, "<plcclosure>", env1) == 0);
    env1 = (Dict*)v_ptr(vm->co->roots[pe1]);  // 可搬：从 pin 根槽重取
    Value rv;
    CHECK(dict_get_str(*vm, env1, pyl_str_c(*vm, "r"), &rv));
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
          pyl_call(*vm, pyl_make_module_fn(*vm, q, env2), nullptr, 0);
          Value ov;
          CHECK(dict_get_str(*vm, env2, pyl_str_c(*vm, "r"), &ov));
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
    char* src = pyl_read_file(srcpath.c_str(), &len);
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
  VM* vm = vm_create();
  // stress 档跳过：那种模式下每个 gc_check 都直接做全量回收，进不了"增量标记进行中"这个阶段
  if (vm->gc.stress == 0) {
    // G：标记开始时作为根入灰栈，此后一直灰着、未遍历。B：进标记阶段后从灰栈里摘出来再涂黑
    //（不摘的话走完这一轮时它照样会被遍历，测到的就不是"被跳过的黑对象"）
    List* G = pyl_new_list(*vm);
    List* B = pyl_new_list(*vm);
    uint32_t pg = gc_pin(*vm, v_ptrv(G));
    uint32_t pb = gc_pin(*vm, v_ptrv(B));
    auto Gp = [&]() -> List* { return (List*)v_ptr(vm->co->roots[pg]); };
    auto Bp = [&]() -> List* { return (List*)v_ptr(vm->co->roots[pb]); };
    gc_full(*vm);  // 晋升 OLD；相位 PAUSE
    CHECK(vm->gc.phase == GCS_PAUSE);
    CHECK(gf_enter_propagate(*vm));
    CHECK(ib_color((GCObject*)Gp()) == GC_GRAY);
    {
      uint32_t n = vm->gc.gray_n;
      bool found = false;
      for (uint32_t i = 0; i < n; i++) {
        if (vm->gc.gray[i] == (GCObject*)Bp()) {
          vm->gc.gray[i] = vm->gc.gray[--n];
          found = true;
          break;
        }
      }
      CHECK(found);
      vm->gc.gray_n = n;
      ib_paint((GCObject*)Bp(), GC_BLACK);  // B 的内容为空，涂黑不漏标
    }
    uint16_t cur_white = (uint16_t)(vm->gc.current_white & 1);
    // ① 新对象 N1 放进灰着的 G：写屏障不动（只管黑的持有者），N1 只经 G 可达
    Value n1 = rd_new_marked(*vm, 11);
    list_push(*vm, Gp(), n1);
    CHECK(ib_color((GCObject*)Gp()) == GC_GRAY);
    CHECK(ib_color(v_ptr(n1)) == cur_white);  // 本轮新分配 = 当前白
    // ② 新列表 N2 里装着新对象 N3，再把 N2 放进黑色的 B：屏障把 N2 标灰；N3 是 N2 还白着时
    // 放进去的，没人标它——N2 若不被遍历，N3 就丢了
    Value n3 = rd_new_marked(*vm, 33);
    List* n2 = pyl_new_list(*vm);
    list_push(*vm, n2, n3);
    list_push(*vm, Bp(), v_ptrv(n2));
    CHECK(ib_color((GCObject*)n2) == GC_GRAY);
    CHECK(ib_color((GCObject*)Bp()) == GC_BLACK);
    // ③ 本轮新分配的垃圾（谁也不引用）
    Value junk = rd_new_marked(*vm, 44);
    CHECK(gf_on_heap(*vm, v_ptr(junk)));
    // 判死不能按地址反查（旧空间块会被后续晋升复用，地址身份失效）：登记 uid，回收后
    // 侧表项必须被删除（gc_uid_erase）。地址复用对象不会继承旧 uid。
    CHECK(gc_obj_uid(*vm, v_ptr(junk)) != 0);
    uint64_t junk_uid = gc_obj_uid_peek(*vm, v_ptr(junk));
    CHECK(junk_uid != 0);
    // 全量回收撞上进行中的标记
    gc_full(*vm);
    CHECK(vm->gc.phase == GCS_PAUSE);
    // 可搬：晋升后所有地址以根槽/容器内容为准
    n1 = Gp()->items[0];
    n2 = (List*)v_ptr(Bp()->items[0]);
    n3 = n2->items[0];
    // ①② 三个新对象都活着、内容完好
    CHECK(gf_on_heap(*vm, v_ptr(n1)));
    CHECK(Gp()->size == 1 && rd_list_ok(*vm, Gp()->items[0], 11));
    CHECK(gf_on_heap(*vm, (GCObject*)n2) && gf_on_heap(*vm, v_ptr(n3)));
    CHECK(Bp()->size == 1);
    List* l2 = (List*)v_ptr(Bp()->items[0]);
    CHECK(l2->size == 1 && rd_list_ok(*vm, l2->items[0], 33));
    // ③ 垃圾被收掉：gc.collect() 的语义是"现在就把垃圾收干净"。只走完被打断的周期、不再起
    // 一轮的话它收不掉（那一轮里它是当前白）——所以必须是"先走完、再起一轮"
    CHECK(gc_obj_uid_peek(*vm, v_ptr(junk)) == 0);  // 原对象已死 → uid 侧表项删除
    // 再收一轮，确认稳定
    gc_full(*vm);
    n1 = Gp()->items[0];
    n2 = (List*)v_ptr(Bp()->items[0]);
    n3 = n2->items[0];
    CHECK(gf_on_heap(*vm, v_ptr(n1)) && gf_on_heap(*vm, (GCObject*)n2) && gf_on_heap(*vm, v_ptr(n3)));
    gc_unpin(*vm, pb);
    gc_unpin(*vm, pg);
  }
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
  VM* vm = vm_create();
  // stress 档跳过：每个 gc_check 直接全量回收，进不了"增量标记进行中"这个阶段
  if (vm->gc.stress == 0) {
    List* G = pyl_new_list(*vm);
    uint32_t pg = gc_pin(*vm, v_ptrv(G));
    auto Gp = [&]() -> List* { return (List*)v_ptr(vm->co->roots[pg]); };
    gc_full(*vm);  // G 晋升 OLD；相位 PAUSE
    CHECK(vm->gc.phase == GCS_PAUSE);
    CHECK(gf_enter_propagate(*vm));
    CHECK(ib_color((GCObject*)Gp()) == GC_GRAY);  // 根已入灰栈、未遍历
    Value n = rd_new_marked(*vm, 77);
    list_push(*vm, Gp(), n);  // 持有者灰着：写屏障不动作，N 只经 G 可达
    CHECK(ib_color((GCObject*)Gp()) == GC_GRAY);
    CHECK(ib_color(v_ptr(n)) != GC_BLACK);
    // 直调 minor：修复前 gray_n = 0 摘掉灰着的 G，N 非黑 → 本轮幼年清扫放掉
    gc_minor(*vm);
    CHECK(vm->gc.phase == GCS_PAUSE);  // 收口后相位回 PAUSE
    n = Gp()->items[0];  // 可搬：从容器重取
    CHECK(gf_on_heap(*vm, (GCObject*)Gp()));
    CHECK(gf_on_heap(*vm, v_ptr(n)));
    if (gf_on_heap(*vm, v_ptr(n)))  // 已释放则不再解引用（判死由上一行给出）
      CHECK(Gp()->size == 1 && rd_list_ok(*vm, Gp()->items[0], 77));
    // 再收一轮，确认稳定
    gc_full(*vm);
    n = Gp()->items[0];
    CHECK(gf_on_heap(*vm, (GCObject*)Gp()) && gf_on_heap(*vm, v_ptr(n)));
    if (gf_on_heap(*vm, v_ptr(n)))
      CHECK(Gp()->size == 1 && rd_list_ok(*vm, Gp()->items[0], 77));
    gc_unpin(*vm, pg);
  }
  vm_destroy(vm);
  mark("[gmin] done\n");
}

// semispace/Immix 搬迁核验：NEW→to-space→晋升 OLD→不再搬；根槽地址随搬迁更新，值不变。
// Immix 下保守 C 栈扫描会把测试自身残留的裸指针（b/a1/a2 或编译器 spill 槽）当 pin 根：
// 对象地址用异或掩码保存；即便如此，编译器仍可能在帧内留下裸地址副本，所以 Immix 档只对
// “未被 pin 时的搬迁”断言地址变化，pin 住时断言值/年龄语义仍正确。
static void test_gc_young_move() {
  mark("[young] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  const bool immix = vm->gc.immix != nullptr;
  const uintptr_t mask = (uintptr_t)0xA5A5A5A5A5A5A5A5ull;
  BigInt* b = bi_from_i64(m, 1234567890123LL);
  m.main_co.stack[0] = v_ptrv(b);
  m.main_co.stack_top = 1;
  uint16_t age0 = (uint16_t)(b->h.marked & GC_AGE_MASK);
  uintptr_t a0 = (uintptr_t)b ^ mask;
  b = nullptr;
  CHECK(age0 == AGE_NEW);
  gc_minor(m);
  CHECK(v_is_ptr(m.main_co.stack[0]));
  GCObject* a1 = v_ptr(m.main_co.stack[0]);
  if (!immix) CHECK((uintptr_t)a1 != (a0 ^ mask));
  CHECK(a1->tt == T_BIGINT);
  CHECK(bi_cmp_i64((BigInt*)a1, 1234567890123LL) == 0);
  CHECK((a1->marked & GC_AGE_MASK) == AGE_SURVIVAL);
  uintptr_t a1m = (uintptr_t)a1 ^ mask;
  a1 = nullptr;
  gc_minor(m);
  GCObject* a2 = v_ptr(m.main_co.stack[0]);
  CHECK(a2->tt == T_BIGINT);
  CHECK(bi_cmp_i64((BigInt*)a2, 1234567890123LL) == 0);
  if (!immix) {
    CHECK((uintptr_t)a2 != (a1m ^ mask));
    CHECK(gc_is_old(a2));
  } else if ((uintptr_t)a2 != (a1m ^ mask)) {
    CHECK(gc_is_old(a2));  // 未被保守 pin：第二轮晋升
  }
  uintptr_t a2m = (uintptr_t)a2 ^ mask;
  a2 = nullptr;
  gc_minor(m);  // OLD（未被 pin 时）不再搬
  CHECK(v_is_ptr(m.main_co.stack[0]));
  if (!immix) CHECK((uintptr_t)v_ptr(m.main_co.stack[0]) == (a2m ^ mask));
  CHECK(bi_cmp_i64((BigInt*)v_ptr(m.main_co.stack[0]), 1234567890123LL) == 0);
  m.main_co.stack_top = 0;
  vm_destroy(vm);
  mark("[young] done\n");
}

// ---------------- GC 配置（软设置：请求值 / 生效值） ----------------

static void test_gc_tuning_defaults() {
  mark("[gctune-defaults] enter\n");
  VM* vm = vm_create();
  GC& g = vm->gc;
  CHECK(g.young_fill_pct == 90);
  CHECK(g.minor_frac_pct == 25);
  CHECK(g.stepmul_pct == 50);
  CHECK(g.major_growth_pct == 200);
  CHECK(g.major_min_minors == 16);
  CHECK(g.major_min_bytes == 1024 * 1024);
  CHECK(g.old_limit_bytes == 0);
  CHECK(g.large_obj_max == 16 * 1024);
  CHECK(!g.young_auto);
  vm_destroy(vm);
  mark("[gctune-defaults] done\n");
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
  CHECK(g.young_auto == 1);
  pyl_gc_set_young_auto(m, false);
  CHECK(g.young_auto == 0);
  vm_destroy(vm);
  mark("[gctune-api] done\n");
}

static void test_gc_tuning_env() {
  mark("[gctune-env] enter\n");
  gc_env_set("PYLUA_GC_YOUNG_KB", "128");
  gc_env_set("PYLUA_GC_FILL_PCT", "70");
  gc_env_set("PYLUA_GC_MINOR_PCT", "7");
  gc_env_set("PYLUA_GC_STEPMUL_PCT", "17");
  gc_env_set("PYLUA_GC_OLD_LIMIT_KB", "16");
  gc_env_set("PYLUA_GC_MAJOR_GROWTH_PCT", "150");
  gc_env_set("PYLUA_GC_MAJOR_MIN_MINORS", "5");
  gc_env_set("PYLUA_GC_MAJOR_MIN_KB", "2");
  gc_env_set("PYLUA_GC_YOUNG_AUTO", "1");
  VM* vm = vm_create();
  GC& g = vm->gc;
  CHECK(g.young_target == 128 * 1024);
  CHECK(g.young_fill_pct == 70);
  CHECK(g.minor_frac_pct == 7);
  CHECK(g.stepmul_pct == 17);
  CHECK(g.old_limit_bytes == 16 * 1024);
  CHECK(g.major_growth_pct == 150);
  CHECK(g.major_min_minors == 5);
  CHECK(g.major_min_bytes == 2 * 1024);
  CHECK(g.young_auto == 1);
  vm_destroy(vm);
  gc_env_set("PYLUA_GC_YOUNG_KB", "0");
  gc_env_set("PYLUA_GC_FILL_PCT", "");
  gc_env_set("PYLUA_GC_MINOR_PCT", "");
  gc_env_set("PYLUA_GC_STEPMUL_PCT", "");
  gc_env_set("PYLUA_GC_OLD_LIMIT_KB", "");
  gc_env_set("PYLUA_GC_MAJOR_GROWTH_PCT", "");
  gc_env_set("PYLUA_GC_MAJOR_MIN_MINORS", "");
  gc_env_set("PYLUA_GC_MAJOR_MIN_KB", "");
  gc_env_set("PYLUA_GC_YOUNG_AUTO", "");
  VM* vm2 = vm_create();
  CHECK(vm2->gc.young_off != 0);
  vm_destroy(vm2);
  gc_env_set("PYLUA_GC_YOUNG_KB", "");
  mark("[gctune-env] done\n");
}

static void test_gc_tuning_resize() {
  mark("[gctune-resize] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  GC& g = m.gc;
  BigInt* b = bi_from_i64(m, 7);
  m.main_co.stack[0] = v_ptrv(b);
  m.main_co.stack_top = 1;
  size_t oldcap = g.young_cap;
  CHECK(oldcap > 64 * 1024);
  size_t newcap = oldcap / 2;
  size_t rc = g.resize_count;
  CHECK(pyl_gc_set_young(m, newcap));
  // 预算就地生效：只改 Block 上限（不搬迁/不重建），已分配 Block 保留
  CHECK(g.young_cap == newcap);
  CHECK(g.resize_count == rc + 1);
  CHECK(g.young_resize_status == GCRS_APPLIED);
  gc_full(m);
  CHECK((v_ptr(m.main_co.stack[0])->marked & GC_AGE_MASK) == AGE_OLD);
  m.main_co.stack_top = 0;
  vm_destroy(vm);
  mark("[gctune-resize] done\n");
}

static void test_gc_tuning_shrink_deferred() {
  mark("[gctune-shrink] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  GC& g = m.gc;
  size_t oldcap = g.young_cap;
  CHECK(oldcap > 64 * 1024);
  for (int i = 0; i < 4000; i++) {
    BigInt* b = bi_from_i64(m, i + 1);
    m.main_co.stack[0] = v_ptrv(b);
    m.main_co.stack_top = 1;
  }
  CHECK(g.young_used > 64 * 1024);
  CHECK(pyl_gc_set_young(m, 64 * 1024));
  // 缩容就地生效：只降 Block 上限，已分配 Block 与其中对象原样保留
  CHECK(g.young_cap == 64 * 1024);
  CHECK(g.young_resize_status == GCRS_APPLIED);
  gc_minor(m);
  CHECK(g.young_cap == 64 * 1024);
  gc_full(m);
  CHECK(g.young_cap == 64 * 1024);
  m.main_co.stack_top = 0;
  vm_destroy(vm);
  mark("[gctune-shrink] done\n");
}

static void test_gc_tuning_disable_deferred() {
  mark("[gctune-disable] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  GC& g = m.gc;
  BigInt* b = bi_from_i64(m, 9);
  m.main_co.stack[0] = v_ptrv(b);
  m.main_co.stack_top = 1;
  CHECK(pyl_gc_set_young(m, 0));
  // 软关闭立即生效：young_off 阻止新分配；已分配 Block 由后续回收正常清空
  CHECK(g.young_off != 0);
  CHECK(g.young_cap == 0);
  CHECK(g.young_resize_status == GCRS_APPLIED);
  gc_minor(m);
  gc_full(m);
  CHECK(g.young_off != 0);
  CHECK(g.young_cap == 0);
  m.main_co.stack_top = 0;
  vm_destroy(vm);
  mark("[gctune-disable] done\n");
}

static void test_gc_tuning_fill() {
  mark("[gctune-fill] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  GC& g = m.gc;
  pyl_gc_set_young_fill(m, 1);
  size_t before = g.minor_count;
  for (int i = 0; i < 200; i++) {
    BigInt* b = bi_from_i64(m, i + 1);
    m.main_co.stack[0] = v_ptrv(b);
    m.main_co.stack_top = 1;
  }
  CHECK(g.young_used >= g.young_cap / 100);
  gc_check(m);
  CHECK(g.minor_count > before);
  m.main_co.stack_top = 0;
  vm_destroy(vm);
  mark("[gctune-fill] done\n");
}

static void test_gc_tuning_old_limit() {
  mark("[gctune-old] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  GC& g = m.gc;
  BigInt* b = bi_from_i64(m, 11);
  m.main_co.stack[0] = v_ptrv(b);
  m.main_co.stack_top = 1;
  gc_full(m);
  pyl_gc_set_old_limit(m, 1);  // 低于当前 old_bytes：软触发
  size_t hits = g.old_limit_hits;
  gc_check(m);
  CHECK(g.old_limit_hits > hits);
  CHECK(g.phase != GCS_PAUSE);
  m.main_co.stack_top = 0;
  vm_destroy(vm);
  mark("[gctune-old] done\n");
}

static void test_gc_tuning_major_policy() {
  mark("[gctune-major] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  GC& g = m.gc;
  pyl_gc_set_young_fill(m, 1);
  pyl_gc_set_major_policy(m, 100, 1, 0);
  CHECK(g.major_growth_pct == 100);
  CHECK(g.major_min_minors == 1);
  CHECK(g.major_min_bytes == 0);
  for (int i = 0; i < 200; i++) {
    BigInt* b = bi_from_i64(m, i + 1);
    m.main_co.stack[0] = v_ptrv(b);
    m.main_co.stack_top = 1;
  }
  gc_check(m);
  CHECK(g.phase != GCS_PAUSE);
  m.main_co.stack_top = 0;
  vm_destroy(vm);
  mark("[gctune-major] done\n");
}

static void test_gc_tuning_auto() {
  mark("[gctune-auto] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  GC& g = m.gc;
  size_t cap = g.young_cap;
  CHECK(cap > 64 * 1024);
  pyl_gc_set_young_auto(m, true);
  size_t rc = g.resize_count;
  for (int i = 0; i < 14; i++) gc_minor(m);
  CHECK(g.young_cap < cap);
  CHECK(g.resize_count > rc);
  CHECK(g.young_requested < cap);
  vm_destroy(vm);
  mark("[gctune-auto] done\n");
}

// safepoint 门控（P0-1）：阈值缓存、gc_due 快判与配置变更刷新
static void test_safepoint_gate() {
  mark("[sp-gate] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  GC& g = m.gc;
  // 空堆：阈值下限 256KiB。注意 vm_create 的 prelude 在 freeze 窗里也走 young，
  // 所以 young_bytes/young_trigger 可能非零——门控快判的断言先把 young 归零。
  CHECK(g.minor_threshold == 256 * 1024);
  CHECK(g.young_trigger == (g.immix ? g.young_cap * g.young_fill_pct / 100 : 0));
  size_t young0 = g.young_bytes;
  g.young_bytes = 0;
  CHECK(!gc_due(m));
  g.young_bytes = g.minor_threshold + 1;
  CHECK(gc_due(m));
  g.young_bytes = 0;
  CHECK(!gc_due(m));
  g.oom_pending = 1;
  CHECK(gc_due(m));  // OOM 补救必须进 gc_check
  g.oom_pending = 0;
  g.freeze = 1;
  g.young_bytes = g.minor_threshold + 1;
  CHECK(!gc_due(m));  // 冻结期跳过（恢复后下个 safepoint 补）
  g.freeze = 0;
  g.young_bytes = young0;

  // 阈值公式：minor 收尾重算 total*minor_frac/100（下限 256KiB）；young_trigger 跟随 cap/fill
  pyl_gc_set_minor_pct(m, 50);
  List* keep = pyl_new_list(m);
  m.main_co.stack[0] = v_ptrv(keep);
  stack_raise_top(&m.main_co, 1, 1);
  for (int i = 0; i < 20000; i++) {
    BigInt* b = bi_from_i64(m, 0x100000000ll + i);
    list_push(m, keep, v_ptrv(b));
  }
  gc_minor(m);
  size_t want = g.total_bytes * 50 / 100;
  if (want < 256 * 1024) want = 256 * 1024;
  CHECK(g.minor_threshold == want);
  CHECK(g.minor_threshold > 256 * 1024);
  CHECK(g.immix && g.young_trigger == g.young_cap * g.young_fill_pct / 100);
  stack_shrink_top(&m.main_co, 0);
  vm_destroy(vm);
  mark("[sp-gate] done\n");
}

// dict/set 字面量预分配（P0-4）：dict_reserve 一次到位，后续插入不扩容
static void test_dict_reserve() {
  mark("[dict-reserve] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  Dict* d = pyl_new_dict(m);
  m.main_co.stack[0] = v_ptrv(d);
  stack_raise_top(&m.main_co, 1, 1);
  dict_reserve(m, d, 20);
  CHECK(d->ecap >= 20);
  CHECK(d->icap >= d->ecap * 2);
  uint32_t e0 = d->ecap, i0 = d->icap;
  for (int i = 0; i < 20; i++) dict_set(m, d, pyl_int(m, i), pyl_int(m, i * 2));
  CHECK(d->ecap == e0 && d->icap == i0);  // 预留容量内不再 rehash
  CHECK(d->esize == 20 && d->elive == 20);
  Value out;
  CHECK(dict_get(m, d, pyl_int(m, 19), &out) && v_int(out) == 38);
  dict_reserve(m, d, 4);  // 已有容量更大：不缩容
  CHECK(d->ecap == e0);
  // set 内层 dict 同样预留
  Set* s = pyl_new_set(m, false);
  m.main_co.stack[1] = v_ptrv(s);
  stack_raise_top(&m.main_co, 2, 2);
  dict_reserve(m, s->items, 20);
  CHECK(s->items->ecap >= 20);
  uint32_t se0 = s->items->ecap;
  for (int i = 0; i < 20; i++) set_add(m, s, pyl_int(m, i));
  CHECK(s->items->ecap == se0);
  CHECK(set_has(m, s, pyl_int(m, 7)));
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
  m.main_co.stack[0] = v_ptrv(d);
  stack_raise_top(&m.main_co, 1, 1);
  dict_reserve(m, d, 64);
  CHECK(m.gc.payload_bytes >= base + 64 * sizeof(Entry) + 128 * sizeof(uint32_t));
  dict_clear(m, d);  // 释放后扣减
  CHECK(m.gc.payload_bytes <= base);
  List* l = pyl_new_list(m);
  m.main_co.stack[0] = v_ptrv(l);
  for (int i = 0; i < 128; i++) list_push(m, l, pyl_int(m, i));
  CHECK(m.gc.payload_bytes >= base + 128 * sizeof(Value));
  ByteArray* ba = pyl_new_bytearray(m, nullptr, 0);
  m.main_co.stack[1] = v_ptrv(ba);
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
  m.main_co.stack[0] = v_ptrv(d);
  stack_raise_top(&m.main_co, 1, 1);
  Value out;
  for (int i = 0; i < 1000; i++) dict_set(m, d, pyl_int(m, i), pyl_int(m, i * 2));
  CHECK(d->generic == 0);
  CHECK(dict_get(m, d, pyl_int(m, 500), &out) && v_int(out) == 1000);
  CHECK(!dict_get(m, d, pyl_int(m, 5000), &out));
  CHECK(dict_find_index(m, d, pyl_int(m, 500)) >= 0);
  CHECK(dict_del(m, d, pyl_int(m, 500)));
  CHECK(!dict_del(m, d, pyl_int(m, 500)));
  CHECK(!dict_get(m, d, pyl_int(m, 500), &out));
  CHECK(dict_add_if_absent(m, d, pyl_int(m, 2000), pyl_int(m, 7)));
  CHECK(!dict_add_if_absent(m, d, pyl_int(m, 2000), pyl_int(m, 8)));
  CHECK(dict_get(m, d, pyl_int(m, 2000), &out) && v_int(out) == 7);
  // 运行时字符串键（不驻留、指针不同）：内容比较
  Str* s1 = pyl_str_raw(m, "a b", 3);
  Str* s2 = pyl_str_raw(m, "a b", 3);
  CHECK(s1 != s2);
  dict_set(m, d, v_ptrv(s1), pyl_int(m, 11));
  CHECK(dict_get(m, d, v_ptrv(s2), &out) && v_int(out) == 11);
  dict_set(m, d, v_ptrv(s2), pyl_int(m, 12));  // 覆盖同一键
  CHECK(dict_get(m, d, v_ptrv(s1), &out) && v_int(out) == 12);
  CHECK(d->elive == 1001 && d->esize == 1002);
  // 非 plain 键（tuple）→ dict_make_generic；此后 int 键走慢路径仍正确
  Value items[2] = {pyl_int(m, 1), pyl_int(m, 2)};
  Tuple* t = pyl_new_tuple(m, items, 2);
  dict_set(m, d, v_ptrv(t), pyl_int(m, 99));
  CHECK(d->generic == 1);
  CHECK(dict_get(m, d, v_ptrv(t), &out) && v_int(out) == 99);
  CHECK(dict_get(m, d, pyl_int(m, 50), &out) && v_int(out) == 100);
  CHECK(!dict_get(m, d, pyl_int(m, 7777), &out));
  // set：内层 dict 同样走快路径
  Set* st = pyl_new_set(m, false);
  m.main_co.stack[1] = v_ptrv(st);
  stack_raise_top(&m.main_co, 2, 2);
  for (int i = 0; i < 500; i++) set_add(m, st, pyl_int(m, i));
  CHECK(st->items->generic == 0);
  CHECK(set_has(m, st, pyl_int(m, 499)));
  CHECK(!set_has(m, st, pyl_int(m, 500)));
  Str* q1 = pyl_str_raw(m, "x y", 3);
  Str* q2 = pyl_str_raw(m, "x y", 3);
  CHECK(set_add(m, st, v_ptrv(q1)));
  CHECK(set_has(m, st, v_ptrv(q2)));
  CHECK(st->items->elive == 501);
  stack_shrink_top(&m.main_co, 0);
  vm_destroy(vm);
  mark("[dict-fast] done\n");
}

// P1-5：payload 裸块池 + 整类空闲 slab 归还 + pool_off 回退
static void test_pool_payload() {
  mark("[pool] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  // 裸块分配/归还：class(64B)=3
  uint32_t o0 = m.gc.pool[3].outstanding;
  void* p = gc_block_alloc(m, 64);
  CHECK(p != nullptr);
  CHECK(m.gc.pool[3].outstanding == o0 + 1);
  gc_block_free(m, p, 64);
  CHECK(m.gc.pool[3].outstanding == o0);
  // 峰谷：大量分配建立 slab，全释放后 gc_pool_sweep 整类归还
  enum { N = 4096 };
  static void* blk[N];
  for (int i = 0; i < N; i++) {
    blk[i] = gc_block_alloc(m, 64);
    CHECK(blk[i] != nullptr);
  }
  CHECK(m.gc.pool[3].slabs != nullptr);
  for (int i = 0; i < N; i++) gc_block_free(m, blk[i], 64);
  CHECK(m.gc.pool[3].outstanding == o0);
  gc_pool_sweep(m);
  if (o0 == 0) CHECK(m.gc.pool[3].slabs == nullptr);
  // 容器 payload 走池：dict_reserve(8) 的 entries=128B → class7
  Dict* d = pyl_new_dict(m);
  m.main_co.stack[0] = v_ptrv(d);
  stack_raise_top(&m.main_co, 1, 1);
  uint32_t e0 = m.gc.pool[7].outstanding;
  dict_reserve(m, d, 8);
  CHECK(m.gc.pool[7].outstanding > e0);
  dict_clear(m, d);
  CHECK(m.gc.pool[7].outstanding == e0);
  // pool_off：回退 alloc_fn，不改变池计数
  m.gc.pool_off = 1;
  uint32_t a0 = m.gc.pool[3].outstanding;
  void* q = gc_block_alloc(m, 64);
  CHECK(q != nullptr);
  CHECK(m.gc.pool[3].outstanding == a0);
  gc_block_free(m, q, 64);
  CHECK(m.gc.pool[3].outstanding == a0);
  m.gc.pool_off = 0;
  stack_shrink_top(&m.main_co, 0);
  vm_destroy(vm);
  mark("[pool] done\n");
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
    m.main_co.stack[0] = v_ptrv(l);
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
  if (dict_get(vm, d, k, &out)) return out;
  return VAL_NONE;
}

static void test_ic_epoch_split() {
  mark("[ic-split] enter\n");
  VM* vm = vm_create();
  VM& m = *vm;
  Dict* env = pyl_new_dict(m);  // 持久环境：保住 loop 的 Proto/IC
  m.main_co.stack[0] = v_ptrv(env);
  stack_raise_top(&m.main_co, 1, 1);
  const char* src =
      "GV = 0\n"
      "class C:\n"
      "    K = 5\n"
      "    def m(self):\n"
      "        return 7\n"
      "c = C()\n"
      "d = c.__dict__\n"
      "e = C()\n"
      "e.y = 1\n"
      "q = e.y\n"
      "def loop(c, e):\n"
      "    global GV\n"
      "    for i in range(200):\n"
      "        c.x = i\n"
      "        s = c.x\n"
      "        t = c.K\n"
      "        c.m()\n"
      "        e.y = i\n"
      "        q = e.y\n"
      "        GV = GV + 1\n";
  CHECK(pyl_run_source_env(m, src, (uint32_t)strlen(src), "<ic-split>", env) == 0);
  // env 是可搬 Dict：跨 run_source/pyl_pcall 后必须从根槽重取裸指针
  auto ENV = [&]() -> Dict* { return (Dict*)v_ptr(m.main_co.stack[0]); };
  Value f = VAL_NONE, cv = VAL_NONE, ev = VAL_NONE;
  CHECK(dict_get_str(m, ENV(), pyl_str_c(m, "loop"), &f));
  CHECK(dict_get_str(m, ENV(), pyl_str_c(m, "c"), &cv));
  CHECK(dict_get_str(m, ENV(), pyl_str_c(m, "e"), &ev));
  auto call_loop = [&]() {
    Dict* e = ENV();
    Value args[2] = {dict_or_none(m, e, v_ptrv(pyl_str_c(m, "c"))),
                     dict_or_none(m, e, v_ptrv(pyl_str_c(m, "e")))};
    Value out = VAL_NONE;
    CHECK(pyl_pcall(m, dict_or_none(m, e, v_ptrv(pyl_str_c(m, "loop"))), args, 2, &out) == 0);
  };
  call_loop();
  call_loop();  // 填充循环体内各 kind 的 IC

  auto scan = [&](int* n_value, int* n_global, int* n_k4) {
    *n_value = *n_global = *n_k4 = 0;
    for (GCObject* o = m.gc.objects; o; o = o->next) {
      if (o->tt != T_PROTO) continue;
      Proto* p = (Proto*)o;
      if (!p->ics) continue;
      // ics 是紧凑槽数组（长度 ic_n），PC→槽号经 ic_map；按 ncode 遍历会越界读
      for (uint32_t i = 0; i < p->ic_n; i++) {
        ICSlot& ic = p->ics[i];
        if (ic.valid != m.ic_epoch) continue;
        if (ic.kind == 3 || ic.kind == 5 || ic.kind == 8) {
          (*n_global)++;
        } else {
          (*n_value)++;
          if (ic.kind == 4) (*n_k4)++;
        }
      }
    }
  };
  int nv, ng, nk4;
  scan(&nv, &ng, &nk4);
  CHECK(nv > 0);  // kind1/2/4/6/7
  CHECK(ng > 0);  // kind3/5/8（GLOBAL/CALL，uid 键）
  CHECK(nk4 > 0); // 属性 dict 模式确实落 kind4
  uint8_t ie0 = m.ic_epoch, ae0 = m.ic_addr_epoch;

  // 强制一次有搬迁的 minor
  List* keep = pyl_new_list(m);
  m.main_co.stack[1] = v_ptrv(keep);
  stack_raise_top(&m.main_co, 2, 2);
  for (int i = 0; i < 3000; i++) list_push(m, keep, v_ptrv(bi_from_i64(m, 0x100000000ll + i)));
  gc_minor(m);
  CHECK(m.ic_epoch == ie0);          // 填充代际不随搬迁变
  CHECK(m.ic_addr_epoch != ae0);     // 地址键代际递增（当前无消费者，防御位）
  scan(&nv, &ng, &nk4);
  CHECK(nv > 0);                     // uid/值缓存槽仍有效（未被整体清掉）
  CHECK(ng > 0);                     // GLOBAL/CALL 槽也已 uid 键化：搬迁后仍有效
  CHECK(nk4 > 0);

  // 搬迁后重执行：所有 IC 键都跨搬迁稳定；GV 递增计数验证 GLOBAL/CALL 路径正确
  call_loop();
  scan(&nv, &ng, &nk4);
  CHECK(nv > 0);
  CHECK(ng > 0);
  Value gv;
  CHECK(dict_get_str(m, ENV(), pyl_str_c(m, "GV"), &gv) && v_int(gv) == 600);

  stack_shrink_top(&m.main_co, 0);
  vm_destroy(vm);
  mark("[ic-split] done\n");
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

// GC：GCS_SWEEP 期间 strtab 命中垂死驻留串必须复活（原地标黑），否则调用方拿到悬空指针
static void test_gc_sweep_strtab_revive() {
  mark("[sweepstr] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  if (vm.gc.stress == 0) {
    // 1) 建驻留串并晋升 OLD，再断根（它仍在 strtab 中）
    Str* s = pyl_str_new(vm, "sweep_revive_probe", 18, true);
    vm.main_co.stack[0] = v_ptrv(s);
    stack_raise_top(&vm.main_co, 1, 1);
    gc_full(vm);
    s = (Str*)v_ptr(vm.main_co.stack[0]);
    // 2) 制造足量 OLD 垃圾，让增量清扫分多步
    List* junk = pyl_new_list(vm);
    vm.main_co.stack[1] = v_ptrv(junk);
    stack_raise_top(&vm.main_co, 2, 2);
    for (int i = 0; i < 4000; i++) {
      char buf[24];
      snprintf(buf, sizeof buf, "junk!%d", i);
      list_push(vm, junk, v_ptrv(pyl_str_new(vm, buf, (uint32_t)strlen(buf), false)));
    }
    gc_full(vm);  // 全部晋升 OLD
    // 3) 断根：s 与 junk 都成无根 OLD 垃圾
    vm.main_co.stack[0] = VAL_NONE;
    vm.main_co.stack[1] = VAL_NONE;
    stack_shrink_top(&vm.main_co, 0);
    // 4) 启动增量 major 并步进到 SWEEP（该次 gc_check 只做原子收尾，不扫对象）
    vm.gc.live_bytes_last_major = 0;
    vm.gc.young_bytes = vm.gc.total_bytes + (1u << 20);
    gc_check(vm);
    int guard = 0;
    while (vm.gc.phase != GCS_SWEEP && guard++ < 100000) gc_check(vm);
    CHECK(vm.gc.phase == GCS_SWEEP);
    // 5) s 必在待扫链上且未被判过
    bool on_sweep = false;
    for (GCObject* o = vm.gc.sweep_list; o; o = o->next)
      if ((GCObject*)s == o) { on_sweep = true; break; }
    CHECK(on_sweep);
    // 6) 清扫窗口内按同内容再取驻留串：命中同一对象并被复活
    Str* again = pyl_str_new(vm, "sweep_revive_probe", 18, true);
    CHECK(again == s);
    vm.main_co.stack[0] = v_ptrv(again);
    stack_raise_top(&vm.main_co, 1, 1);
    // 7) 走完清扫：未复活的话，s 会被本轮释放
    guard = 0;
    while (vm.gc.phase != GCS_PAUSE && guard++ < 100000) gc_check(vm);
    CHECK(vm.gc.phase == GCS_PAUSE);
    CHECK(mf_live(vm, (GCObject*)s));
    CHECK(s->len == 18 && memcmp(s->data, "sweep_revive_probe", 18) == 0);
  }
  vm_destroy(vmp);
  mark("[sweepstr] done\n");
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
      vm.main_co.stack[0] = v_ptrv(l);
      stack_raise_top(&vm.main_co, 1, 1);
      uint64_t uid = gc_obj_uid(vm, (GCObject*)l);
      CHECK(uid != 0);
      if (i == 0) uid0 = uid;
      gc_minor(vm);  // 搬迁：旧槽墓碑 + 新址插入
      l = (List*)v_ptr(vm.main_co.stack[0]);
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

// GC：IC 地址键代际——幼年非搬对象释放（sweep_young）与零存活 young 翻转都必须推进
static void test_gc_ic_epoch_sweep() {
  mark("[icep] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  // a) 释放幼年非搬对象 → 地址可能被池复用
  uint16_t a0 = vm.ic_addr_epoch;
  Str* junk = pyl_str_new(vm, "icep_junk!", 10, false);
  (void)junk;
  gc_minor(vm);
  CHECK(vm.ic_addr_epoch != a0);
  // b) young 有对象但零存活（无 move/promote 计数变化）→ from-space 翻转后地址复用
  uint16_t a1 = vm.ic_addr_epoch;
  List* dead = pyl_new_list(vm);
  (void)dead;
  gc_minor(vm);
  CHECK(vm.ic_addr_epoch != a1);
  // c) 空 young + 无幼年垃圾：不推进（避免无谓整批 IC 失效）
  gc_full(vm);
  uint16_t a2 = vm.ic_addr_epoch;
  gc_minor(vm);
  CHECK(vm.ic_addr_epoch == a2);
  vm_destroy(vmp);
  mark("[icep] done\n");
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
  mark("[sweepbar] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  if (vm.gc.stress == 0) {
    // 步进到 GCS_SWEEP（原子收尾后、扫第一个对象前）
    vm.gc.live_bytes_last_major = 0;
    vm.gc.young_bytes = vm.gc.total_bytes + (1u << 20);
    gc_check(vm);
    int guard = 0;
    while (vm.gc.phase != GCS_SWEEP && guard++ < 100000) gc_check(vm);
    CHECK(vm.gc.phase == GCS_SWEEP);
    // 清扫窗口内建模块：Module 以 OLD 出生、globals 是可搬幼年 Dict
    Value mvv = native_register_module(vm, "sweep_barrier_mod");
    Module* m = (Module*)v_ptr(mvv);
    CHECK(m != nullptr);
    // 屏障必须立即登记（不能等 major_finish 的全堆兜底）
    bool in_rem = false;
    for (uint32_t i = 0; i < vm.gc.rem_n; i++)
      if ((GCObject*)m == vm.gc.remembered[i]) { in_rem = true; break; }
    CHECK(in_rem);
    CHECK((m->h.marked & GC_REM_T1) != 0);
    vm.main_co.stack[0] = mvv;
    stack_raise_top(&vm.main_co, 1, 1);
    guard = 0;
    while (vm.gc.phase != GCS_PAUSE && guard++ < 100000) gc_check(vm);
    CHECK(vm.gc.phase == GCS_PAUSE);
    gc_full(vm);  // 晋升后按主链复核 globals 仍活
    CHECK(mf_live(vm, (GCObject*)m->globals));
  }
  vm_destroy(vmp);
  mark("[sweepbar] done\n");
}

// ================= 2026-12-09 审计-10 第二批（HIGH / PERF）回归 =================

// HIGH：类字典硬不变式——type(name, bases, ns) 的 generic 命名空间在入口被拷贝净化
// （非 str 键对属性查找不可见），type_find_attr 的 MRO 遍历因此永不可重入。
static void test_type_namespace_purify() {
  mark("[typepur] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  Dict* env = pyl_new_dict(vm);
  vm.main_co.stack[0] = v_ptrv(env);
  stack_raise_top(&vm.main_co, 1, 1);
  const char* src =
      "o = object()\n"
      "X = type('X', (), {o: 1, 'a': 2, 'b': 3})\n"
      "assert X.a == 2 and X.b == 3\n"
      "assert all(isinstance(k, str) for k in X.__dict__)\n";
  CHECK(pyl_run_source_env(vm, src, (uint32_t)strlen(src), "<typepur>", env) == 0);
  Dict* e = (Dict*)v_ptr(vm.main_co.stack[0]);
  Value xv;
  CHECK(dict_get_str(vm, e, pyl_str_c(vm, "X"), &xv));
  CHECK(v_is_ptr(xv) && v_ptr(xv)->tt == T_TYPE);
  Type* t = (Type*)v_ptr(xv);
  CHECK(t->dict != nullptr);
  CHECK(t->dict->generic == 0);  // 硬不变式：全 VM 属性查找按"类字典不重入"设计
  CHECK(t->dict->elive >= 2);    // 'a'/'b'（可能另有 __module__ 等）
  // GC 压力后属性仍在（dict 是类型 payload，随 major 全量标记）
  for (int i = 0; i < 200; i++) gc_minor(vm);
  gc_full(vm);
  e = (Dict*)v_ptr(vm.main_co.stack[0]);
  CHECK(dict_get_str(vm, e, pyl_str_c(vm, "X"), &xv));
  t = (Type*)v_ptr(xv);
  Value av;
  CHECK(dict_get_str(vm, t->dict, pyl_str_c(vm, "a"), &av) && v_int(av) == 2);
  stack_shrink_top(&vm.main_co, 0);
  vm_destroy(vmp);
  mark("[typepur] done\n");
}

// PERF：增量清扫后记忆集只保留精确登记的 OLD→幼年边；major_finish 不再整堆重登记
static void test_gc_sweep_rem_precise() {
  mark("[remprec] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  if (vm.gc.stress == 0) {
    vm.gc.live_bytes_last_major = 0;
    vm.gc.young_bytes = vm.gc.total_bytes + (1u << 20);
    gc_check(vm);
    int guard = 0;
    while (vm.gc.phase != GCS_SWEEP && guard++ < 100000) gc_check(vm);
    CHECK(vm.gc.phase == GCS_SWEEP);
    // 记忆集跨 major 保留（真实精确边），不再在 atomic 清空；清扫期只追加新的边
    uint32_t rem_before = vm.gc.rem_n;
    Value mvv = native_register_module(vm, "precise_rem_mod");
    Module* m = (Module*)v_ptr(mvv);
    CHECK(vm.gc.rem_n >= rem_before + 1);  // 屏障把新 Module（OLD）精确登记
    vm.main_co.stack[0] = mvv;
    stack_raise_top(&vm.main_co, 1, 1);
    guard = 0;
    while (vm.gc.phase != GCS_PAUSE && guard++ < 100000) gc_check(vm);
    CHECK(vm.gc.phase == GCS_PAUSE);
    // 旧实现：清扫期 young 非空 → gc_register_all_old 把全堆塞进 remembered。
    // 现在只多出本轮清扫窗口内屏障实际登记的条目。
    CHECK(vm.gc.rem_n <= rem_before + 8);
    bool found = false;
    for (uint32_t i = 0; i < vm.gc.rem_n; i++)
      if ((GCObject*)m == vm.gc.remembered[i]) { found = true; break; }
    CHECK(found);
    gc_minor(vm);  // 下一轮 minor：精确边生效，globals 存活
    gc_full(vm);
    CHECK(mf_live(vm, (GCObject*)m->globals));
    stack_shrink_top(&vm.main_co, 0);
  }
  vm_destroy(vmp);
  mark("[remprec] done\n");
}

// ================= 2026-12-10 审计-11 第一批（CRITICAL / GC HIGH）回归 =================

// CRITICAL C1：非 young 年轻对象被写屏障触碰后不得改"老"——否则 g.objects 幼年前缀
// 被从中截断，排在其后的年轻对象（本例 dead）漏扫。
static void test_gc_barrier_young_prefix() {
  mark("[younghold] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  if (vm.gc.stress == 0) {
    // 先分配的死对象（比 holder 更老：排在幼年前缀后段）
    Upvalue* dead = (Upvalue*)gc_alloc(vm, T_UPVAL, sizeof(Upvalue));
    dead->closed = VAL_NONE;
    dead->slot = &dead->closed;
    dead->next_open = nullptr;
    uint64_t dead_uid = gc_obj_uid(vm, (GCObject*)dead);
    // 年轻非搬 holder（链头附近，AGE_NEW）+ young 子对象
    Upvalue* hold = (Upvalue*)gc_alloc(vm, T_UPVAL, sizeof(Upvalue));
    hold->closed = VAL_NONE;
    hold->slot = &hold->closed;
    hold->next_open = nullptr;
    ByteArray* ba = pyl_new_bytearray(vm, nullptr, 0);
    hold->closed = v_ptrv(ba);
    uint32_t p_hold = gc_pin(vm, v_ptrv(hold));
    uint64_t hold_uid = gc_obj_uid(vm, (GCObject*)hold);
    CHECK(!gc_is_old((GCObject*)hold));
    gc_barrier(vm, (GCObject*)hold, hold->closed);
    CHECK(!gc_is_old((GCObject*)hold));          // 年龄不得被屏障改写（旧实现置 AGE_TOUCHED）
    CHECK((hold->h.marked & GC_REM_T1) != 0);    // 仍应登记进记忆集
    gc_minor(vm);
    // 前缀后段的死对象必须被清扫（旧实现从 holder 截断，dead 逃过本轮）
    CHECK(gc_obj_uid_peek(vm, (GCObject*)dead) == 0);
    hold = (Upvalue*)v_ptr(vm.main_co.roots[p_hold]);
    CHECK(hold && gc_obj_uid_peek(vm, (GCObject*)hold) == hold_uid);
    CHECK(!gc_is_old((GCObject*)hold));  // 首轮 minor 只升 SURVIVAL
    gc_unpin(vm, p_hold);
    CHECK(dead_uid != 0);
  }
  vm_destroy(vmp);
  mark("[younghold] done\n");
}

// CRITICAL C2：GCS_SWEEP 期以 OLD 出生的大容器批量拷贝幼年元素后必须补写屏障
static void test_gc_sweep_alloc_barrier() {
  mark("[sweepalloc] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  if (vm.gc.stress == 0) {
    vm.gc.live_bytes_last_major = 0;
    vm.gc.young_bytes = vm.gc.total_bytes + (1u << 20);
    gc_check(vm);
    int guard = 0;
    while (vm.gc.phase != GCS_SWEEP && guard++ < 100000) gc_check(vm);
    CHECK(vm.gc.phase == GCS_SWEEP);
    // 清扫窗口内：小列表走 young；>16KiB 元组直接 OLD 出生
    List* child = pyl_new_list(vm);
    list_push(vm, child, v_int48(7));
    Value cv = v_ptrv(child);
    uint64_t cuid = gc_obj_uid(vm, (GCObject*)child);
    static Value arr[2200];
    for (int i = 0; i < 2200; i++) arr[i] = cv;
    Tuple* big = pyl_new_tuple(vm, arr, 2200);
    CHECK(gc_is_old((GCObject*)big));            // >16KiB：OLD 出生
    CHECK((big->h.marked & GC_REM_T1) != 0);     // 补屏障后应入记忆集（旧实现无）
    Value bv = v_ptrv(big);
    vm.main_co.stack[0] = bv;
    stack_raise_top(&vm.main_co, 1, 1);
    guard = 0;
    while (vm.gc.phase != GCS_PAUSE && guard++ < 100000) gc_check(vm);
    CHECK(vm.gc.phase == GCS_PAUSE);
    gc_minor(vm);  // 下一轮 minor：元组经记忆集遍历，child 必须被转发（uid 跟到新址）
    big = (Tuple*)v_ptr(vm.main_co.stack[0]);
    CHECK(big && big->h.tt == T_TUPLE && big->len == 2200);
    Value c2 = big->items[0];
    CHECK(v_is_ptr(c2) && v_ptr(c2)->tt == T_LIST);
    CHECK(gc_obj_uid_peek(vm, v_ptr(c2)) == cuid);
    CHECK(((List*)v_ptr(c2))->items[0] == v_int48(7));
    stack_shrink_top(&vm.main_co, 0);
  }
  vm_destroy(vmp);
  mark("[sweepalloc] done\n");
}

// MEDIUM M1：同目标多弱引用（带回调）在移动式 minor GC 下必须全部清空。
// 旧实现单遍：首个回调的 gc_resurrect_value 把 from-space 原址置 GC_FORWARDED，后续弱引用
// 的 gc_is_dying 误判存活 → 既不清 referent 也不入队。
// 注：minor 收尾会 drain 弱回调队列（非指针 cb 被跳过），队列内容不可在 gc_minor 后检查；
// 回调确实各触发一次由 suite 712（脚本函数回调）覆盖。
static void test_gc_weakref_multi_minor() {
  mark("[wkmulti] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  if (vm.gc.stress == 0) {
    List* target = pyl_new_list(vm);
    list_push(vm, target, v_int48(7));
    WeakRef* ws[3];
    uint32_t pins[3];
    for (int i = 0; i < 3; i++) {
      WeakRef* w = (WeakRef*)gc_alloc(vm, T_WEAKREF, sizeof(WeakRef));
      w->referent = v_ptrv(target);
      w->callback = v_int48(i);
      w->prev = nullptr;
      w->next = vm.weak_head;
      if (vm.weak_head) vm.weak_head->prev = w;
      vm.weak_head = w;
      ws[i] = w;
      pins[i] = gc_pin(vm, v_ptrv(w));
    }
    gc_minor(vm);  // target 仅弱引用：本轮死亡
    for (int i = 0; i < 3; i++) {
      ws[i] = (WeakRef*)v_ptr(vm.main_co.roots[pins[i]]);
      CHECK(ws[i] && ws[i]->h.tt == T_WEAKREF);
      CHECK(ws[i]->referent == VAL_NONE);   // 三条都必须清空（旧实现只有首条）
      CHECK(ws[i]->callback == VAL_NONE);   // 回调单次语义
    }
    for (int i = 0; i < 3; i++) gc_unpin(vm, pins[i]);
  }
  vm_destroy(vmp);
  mark("[wkmulti] done\n");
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
  mark("[majfreeze] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  if (vm.gc.stress == 0) {
    List* keep = pyl_new_list(vm);
    list_push(vm, keep, v_int48(1));
    uint32_t p_keep = gc_pin(vm, v_ptrv(keep));
    vm.gc.move_freeze = 1;
    vm.gc.live_bytes_last_major = 0;
    vm.gc.young_bytes = vm.gc.total_bytes + (1u << 20);
    gc_check(vm);  // minor（禁搬）+ major_start（跳过 full minor）
    CHECK(vm.gc.phase == GCS_PROPAGATE);
    uint32_t rem1 = vm.gc.rem_n;
    vm.gc.move_freeze = 0;  // 冻结在增量窗口内解除：收尾的 move_freeze 判据会失灵
    int guard = 0;
    while (vm.gc.phase != GCS_PAUSE && guard++ < 100000) gc_check(vm);
    CHECK(vm.gc.phase == GCS_PAUSE);
    // H1：进入 SWEEP 时 young 非空 → 必须走 gc_register_all_old 保守重建
    CHECK(vm.gc.rem_n > rem1);
    keep = (List*)v_ptr(vm.main_co.roots[p_keep]);  // 禁搬期间原址保留
    CHECK(keep && keep->h.tt == T_LIST && keep->items[0] == v_int48(1));
    gc_unpin(vm, p_keep);
  }
  vm_destroy(vmp);
  mark("[majfreeze] done\n");
}

// HIGH H2：atomic 全量协程重扫不得把挂起协程的 may_young 清零（in_minor=0 时测不准幼年）
static void test_gc_atomic_may_young() {
  mark("[mayout] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  if (vm.gc.stress == 0) {
    Coroutine* co = pyl_new_coroutine_tmp(vm, VAL_NONE, nullptr);
    List* l = pyl_new_list(vm);
    list_push(vm, l, v_int48(42));
    uint64_t luid = gc_obj_uid(vm, (GCObject*)l);
    co->stack[0] = v_ptrv(l);
    co->stack_top = 1;
    uint32_t p_co = gc_pin(vm, v_ptrv(co));
    CHECK(co->may_young == 1);
    vm.gc.move_freeze = 1;  // 跳过晋升式 full minor：young 原址保留
    vm.gc.live_bytes_last_major = 0;
    vm.gc.young_bytes = vm.gc.total_bytes + (1u << 20);
    gc_check(vm);
    CHECK(vm.gc.phase == GCS_PROPAGATE);
    int guard = 0;
    while (vm.gc.phase != GCS_SWEEP && guard++ < 100000) gc_check(vm);
    CHECK(vm.gc.phase == GCS_SWEEP);
    CHECK(co->may_young == 1);  // 旧实现：atomic 扫描后清 0
    vm.gc.move_freeze = 0;
    guard = 0;
    while (vm.gc.phase != GCS_PAUSE && guard++ < 100000) gc_check(vm);
    CHECK(vm.gc.phase == GCS_PAUSE);
    gc_minor(vm);  // may_young=1 ⇒ 重扫协程栈并转发
    co = (Coroutine*)v_ptr(vm.main_co.roots[p_co]);
    CHECK(co && co->stack_top >= 1);
    Value v = co->stack[0];
    CHECK(v_is_ptr(v) && v_ptr(v)->tt == T_LIST);
    CHECK(gc_obj_uid_peek(vm, v_ptr(v)) == luid);   // 旧实现：跳过扫描，槽位停在已释放的 from-space
    CHECK(((List*)v_ptr(v))->items[0] == v_int48(42));
    gc_unpin(vm, p_co);
  }
  vm_destroy(vmp);
  mark("[mayout] done\n");
}

// HIGH H3：增量 SWEEP 中途 vm_destroy——sweep_list 里的 MemView 必须先断 owner，
// 否则 pass 1 归还导出计数时解引用 pass 0 已释放的 owner（UAF）。
static void test_gc_destroy_mid_sweep_view() {
  mark("[sweepview] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  if (vm.gc.stress == 0) {
    ByteArray* ba = pyl_new_bytearray(vm, nullptr, 0);  // young
    Value bv = v_ptrv(ba);
    uint32_t p_ba = gc_pin(vm, bv);
    vm.gc.move_freeze = 1;  // 保 young 原址（不晋升）
    vm.gc.live_bytes_last_major = 0;
    vm.gc.young_bytes = vm.gc.total_bytes + (1u << 20);
    gc_check(vm);
    CHECK(vm.gc.phase == GCS_PROPAGATE);
    ba = (ByteArray*)v_ptr(vm.main_co.roots[p_ba]);
    // PROPAGATE 期可搬类型以 OLD 出生（gc_alloc_old）→ 视图进 objects → atomic 后进 sweep_list
    MemView* mv = pyl_new_memview(vm, v_ptrv(ba));
    CHECK(mv->owner == v_ptrv(ba));
    int guard = 0;
    while (vm.gc.phase != GCS_SWEEP && guard++ < 100000) gc_check(vm);
    CHECK(vm.gc.phase == GCS_SWEEP);
    bool in_sweep = false;
    for (GCObject* o = vm.gc.sweep_list; o; o = o->next)
      if (o == (GCObject*)mv) { in_sweep = true; break; }
    CHECK(in_sweep);
    gc_unpin(vm, p_ba);
    vm_destroy(vmp);  // 修复前：free 顺序导致 UAF
    vmp = nullptr;
  }
  if (vmp) vm_destroy(vmp);
  mark("[sweepview] done\n");
}

// 审核-14 H1：MoveFreeze 段内（list.sort/集合运算/切片）禁搬轮无法让年轻代回落，字节触发线持续
// 满足 → 段内每个安全点空跑一次全量 minor（sorted(key=) 3 万次 key 调用 1.5 万次 minor）。
// 退避：上一轮为禁搬轮且 Immix 有原址保留对象时，距上次收尾新分配不足一个步长不再触发。
static void test_gc_freeze_throttle() {
  mark("[gfthrottle] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  // stress：安全点恒做全量回收；no_move：无 Immix，禁搬轮照常回收（不属退避范围）
  if (vm.gc.stress == 0 && !vm.gc.no_move) {
    Value one[1] = {v_int48(0)};
    pyl_new_tuple(vm, one, 1);                 // 先建 Immix，预算设置才能就地生效
    (void)pyl_gc_set_young(vm, 256 * 1024);  // 不依赖环境默认值：本例按 256 KiB 推算
    uint32_t m0 = vm.gc.minor_count;
    vm.gc.move_freeze = 1;
    for (uint32_t i = 0; i < 20000; i++) {
      Value two[2] = {v_int48((int64_t)i), v_int48(1)};
      pyl_new_tuple(vm, two, 2);  // 立即成垃圾：段内的典型形态（比较器/键函数的临时对象）
      gc_safepoint(vm);
    }
    uint32_t frozen_minors = vm.gc.minor_count - m0;
    // 修复前：Immix 触发线到达后每个安全点一次（本例 >10000）
    CHECK(frozen_minors < 16);
    CHECK(vm.gc.freeze_retained == 1);   // 禁搬轮：Immix 垃圾只能原址保留
    CHECK(vm.gc.young_used > 128 * 1024);
    vm.gc.move_freeze = 0;               // 段结束：恢复搬迁，退避随之失效
    gc_minor(vm);
    CHECK(vm.gc.freeze_retained == 0);
    CHECK(vm.gc.young_used < 64 * 1024);  // 段内积压的年轻代垃圾一次回收
  }
  vm_destroy(vmp);
  mark("[gfthrottle] done\n");
}

// 审核-14 H2：终结器/弱回调 drain 的回调抛非 PylThrown（系统 OOM 的 bad_alloc 等）时，
// gc.freeze 必须复位、队列块必须释放，否则此后 gc_due 恒假、GC 永久停用。
static Value n_throw_bad_alloc(VM&, uint32_t, int, Dict*) { throw std::bad_alloc(); }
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
    CHECK(vm.gc.phase == GCS_PAUSE);
  }
  vm_destroy(vmp);
  mark("[drainfreeze] done\n");
}

// 审核-14 E2/E3/E4：Engine 受保护入口对非 PylThrown 异常收口成失败（MemoryError/描述），
// PylYield 原样上抛；import asyncio 失败保留真实原因。
static void test_host_engine_foreign_exc() {
  mark("[hostfx] enter\n");
  pylua::Engine eng;
  VM& vm = eng.raw();
  bool yield_passed = false;
  try {
    pylua::host_try_call(vm, []() -> Value { throw PylYield{}; });
  } catch (const PylYield&) {
    yield_passed = true;
  } catch (...) {
  }
  CHECK(yield_passed);  // E4：修复前被包成 RuntimeError
  // E2：native 抛 bad_alloc → try_call 返回 false 且 last_error 是 MemoryError，VM 仍可用
  eng.def_native("boom", +[](VM&, uint32_t, int, Dict*) -> Value { throw std::bad_alloc(); });
  CHECK(eng.run_source("def call_boom():\n    return boom()\n") == 0);
  int out = 0;
  bool ok = eng.try_call<int>(&out, "call_boom");
  CHECK(!ok);
  CHECK(eng.last_error().find("MemoryError") != std::string::npos);
  CHECK(eng.run_source("z = 5\n") == 0);
  // E3：__import__ 失败 → try_call_async 带回 import 的真实原因而不是 "unavailable"
  dict_del_str(vm, vm.modules, pyl_str_c(vm, "asyncio"));
  eng.def_native("__import__", +[](VM& vm2, uint32_t, int, Dict*) -> Value {
    pyl_error(vm2, EXC_IMPORT, "blocked import");
  });
  int aout = 0;
  bool aok = eng.try_call_async<int>(&aout, "whatever");
  CHECK(!aok);
  CHECK(eng.last_error().find("blocked import") != std::string::npos);
  mark("[hostfx] done\n");
}

// CRITICAL C3：CxxGuard 必须在 setjmp/vm.recover 之后注册——OOM longjmp 后清理链不得残留
// 属于本层已退栈对象的守卫（旧实现会把 ~std::string 留给外层在死栈上执行）。
static void test_cxx_guard_oom_order() {
  mark("[cxxorder] enter\n");
  FailNth fn;
  VM* vmp = vm_create(fn_alloc, &fn);
  VM& vm = *vmp;
  CHECK(pyl_repl_is_expr(vm, "zz_audit11_unique_name + 1",
                         (uint32_t)strlen("zz_audit11_unique_name + 1"), "<cexp>"));  // 正常路径
  jmp_buf jb;
  jmp_buf* volatile saved = vm.recover;
  volatile bool caught = false;
#if defined(PYLUA_CPP_THROW)
  // cppthrow 档：pyl_repl_is_expr 内部把 OOM 转成 PylThrown；测试侧按 C++ 异常接住。
  try {
    vm.recover = &jb;
    fn.count = 0;
    fn.fail_at = 1;
    (void)pyl_repl_is_expr(vm, "zz_audit11_oom_only_name + 1",
                           (uint32_t)strlen("zz_audit11_oom_only_name + 1"), "<cexp>");
    vm.recover = saved;
  } catch (const PylThrown&) {
    caught = true;
    vm.recover = saved;
  }
#else
  if (setjmp(jb) == 0) {
    vm.recover = &jb;
    fn.count = 0;
    fn.fail_at = 1;  // 编译窗首个分配（未驻留标识符的 Str）即失败 → OOM longjmp
    (void)pyl_repl_is_expr(vm, "zz_audit11_oom_only_name + 1",
                           (uint32_t)strlen("zz_audit11_oom_only_name + 1"), "<cexp>");
    vm.recover = saved;
  } else {
    caught = true;
    vm.recover = saved;
  }
#endif
  CHECK(caught);
  CHECK(vm.recover == saved);
  CHECK(vm.gc.freeze == 0);
  CHECK(vm.cxx_cleanups == nullptr);  // C3：本层守卫已由本层落点清理（残留即死栈析构隐患）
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
  vm.main_co.stack[0] = v_ptrv(a);
  stack_raise_top(&vm.main_co, 1, 1);
  uint64_t u = gc_obj_uid(vm, (GCObject*)a);
  CHECK(u != 0);
  a = (List*)v_ptr(vm.main_co.stack[0]);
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
  mark("[retsafe] enter\n");
  VM* vmp = vm_create();
  VM& vm = *vmp;
  if (vm.gc.stress == 0) {
    vm.gc.minor_threshold = 1;  // 每个安全点都到期
    uint32_t m0 = vm.gc.minor_count;
    const char* src =
        "def f(n, s):\n"
        "    if n == 0:\n"
        "        return len(s)\n"
        "    return f(n - 1, s + 'x' * 64)\n"
        "r = f(2000, '')\n"
        "assert r == 128000\n";
    CHECK(pyl_run_source(vm, src, (uint32_t)strlen(src), "<retsafe>") == 0);
    // 旧实现：递归期间只有 CALL/NEWLIST 等指令，无安全点 → minor 计数几乎不动
    CHECK(vm.gc.minor_count - m0 > 100);
  }
  vm_destroy(vmp);
  mark("[retsafe] done\n");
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
static void test_half_built_proto() {  mark("[hproto] enter\n");
  VM* vm = vm_create();
  Proto* p = (Proto*)gc_alloc(*vm, T_PROTO, sizeof(Proto));
  memset((char*)p + sizeof(GCObject), 0, sizeof(Proto) - sizeof(GCObject));
  p->nk = 3;             p->k = nullptr;
  p->nprotos = 2;        p->protos = nullptr;
  p->nupvals = 2;        p->upvals = nullptr;
  p->nparam_names = 1;   p->param_names = nullptr;
  p->nkwonly = 1;        p->kwonly_names = nullptr;
  uint32_t h = gc_pin(*vm, v_ptrv(p));
  gc_full(*vm);  // 挂根 → 遍历 → 修复前对空指针取下标
  gc_full(*vm);
  CHECK(gf_on_heap(*vm, (GCObject*)p));
  gc_unpin(*vm, h);
  gc_full(*vm);
  CHECK(!gf_on_heap(*vm, (GCObject*)p));  // 解除挂根后连同空数组一起回收
  vm_destroy(vm);
  mark("[hproto] done\n");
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
  for (int i = 0; i < 3000; i++) { dict_set(*vm, d, v_int48(i * 7), v_int48(i)); audit(d); }
  CHECK(d->elive == 3000);
  // B. 按键删：隔三删一
  for (int i = 0; i < 3000; i += 3) { CHECK(dict_del(*vm, d, v_int48(i * 7))); audit(d); }
  CHECK(d->elive == 2000);
  // C. 再插（扩容重建、墓碑清零）
  for (int i = 0; i < 1500; i++) { dict_set(*vm, d, v_int48(100000 + i), v_int48(i)); audit(d); }
  CHECK(d->elive == 3500);
  // D. 按下标删（dict.pop 路径：定位一次 + dict_del_at）+ 交错插入（墓碑累积、触发半表守护）
  for (int i = 1; i < 3000; i += 3) {
    int32_t ei = dict_find_index(*vm, d, v_int48(i * 7));
    CHECK(ei >= 0);
    dict_del_at(*vm, d, (uint32_t)ei);
    audit(d);
    if (i % 2) { dict_set(*vm, d, v_int48(200000 + i), v_int48(i)); audit(d); }
  }
  // E. popitem 排空：尾部不堆死槽 ⇒ 末位即活条目
  while (d->elive) {
    int64_t i = (int64_t)d->esize - 1;
    CHECK(i >= 0 && d->entries[i].k != VAL_UNDEF);
    dict_del_at(*vm, d, (uint32_t)i);
    audit(d);
  }
  // 排空后：死条目 ≤ 8 时不触发压缩（与改动前同）——不要求 esize 归零，只要求"其下全死"的
  // head 走到 esize（elive==0 ⇒ head<esize 不可能，因为 head<esize 时 entries[head] 须存活）
  CHECK(d->elive == 0 && d->head == d->esize);
  // F. set.pop 排空：自 head 取，保持条目序里最先存活的元素（set(range(n)).pop() 依次 0,1,2…）
  for (int i = 0; i < 500; i++) dict_set(*vm, d, v_int48(i), v_int48(i));
  audit(d);
  for (int expect = 0; expect < 500; expect++) {
    CHECK(d->head < d->esize && d->entries[d->head].k == v_int48(expect));
    dict_del_at(*vm, d, d->head);
    audit(d);
  }
  CHECK(d->elive == 0);
  // D2. 插入侧半表守护（dict_guard_tombs）：尾部排空一半——条目数组已收缩、墓碑全留在索引表
  //     里（elive+dead 恰在半表线之下）——之后只插不删，越线时须先压缩重建。去掉该守护本段
  //     即红（阳性验证过）；没有它表也不会填满（负载至多 75% 即扩容重建），红的是半表不变式
  Dict* d2 = pyl_new_dict(*vm);
  uint32_t p_d2 = gc_pin(*vm, v_ptrv(d2));
  for (int i = 0; i < 2000; i++) dict_set(*vm, d2, v_int48(300000 + i), v_int48(i));
  for (int i = 0; i < 1000; i++) {  // popitem 式自尾删 1000：恰好不触发"dead > elive"压缩
    CHECK(d2->entries[d2->esize - 1].k != VAL_UNDEF);
    dict_del_at(*vm, d2, d2->esize - 1);
  }
  audit(d2);
  CHECK(d2->elive == 1000 && d2->dead == 1000 && d2->esize == 1000);
  for (int i = 0; i < 1500; i++) { dict_set(*vm, d2, v_int48(400000 + i), v_int48(i)); audit(d2); }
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
    for (int i = 0; i < 64; i++) { dict_set_str(*vm, s, names[i], v_int48(i)); audit(s); }
    int lo = (round % 2) * 32;
    for (int i = lo; i < lo + 32; i++) { CHECK(dict_del_str(*vm, s, names[i])); audit(s); }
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
    dict_set(*vm, t, key, v_int48(i));
    audit(t);
  }
  CHECK(t->generic == 1 && t->elive == 300);
  for (int i = 0; i < 300; i++) {
    int32_t ei = dict_find_index(*vm, t, tup(i));
    CHECK(ei >= 0);
    dict_del_at(*vm, t, (uint32_t)ei);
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
    return pyl_run_source_env(*vm, s, (uint32_t)strlen(s), "<slice-test>", env);
  };
  CHECK(run("s = 'abcde'\nassert s[5:2] == ''\nassert s[4:2] == ''\nassert s[0:5] == 'abcde'\n") == 0);
  CHECK(run("s = 'a' + '中' * 3 + 'b'\nassert s[1:4] == '中' * 3\nassert s[4:1] == ''\n") == 0);
  gc_unpin(*vm, pe);
  vm_destroy(vm);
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
  // H-1: pyl_inst_reg_hi 对 OP_EXTEND / OP_TOSTR / OP_TOREPR 寄存器上界
  CHECK(pyl_inst_reg_hi(mk_iABC(OP_EXTEND, 0, 0, 250)) == 0);
  CHECK(pyl_inst_reg_hi(mk_iABC(OP_TOSTR, 0, 120, 0)) == 121);
  CHECK(pyl_inst_reg_hi(mk_iABC(OP_TOREPR, 5, 200, 0)) == 201);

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
    const char* src = "def f(x):\n    return f'{x}'\n";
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
          uint32_t bad_inst = mk_iABC(OP_TOSTR, i_a(orig), 200, 0);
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
          if (op != OP_CALL && op != OP_TAILCALL) continue;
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
          Instruction bad = mk_iABC(op, i_a(orig), 0, i_c(orig));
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
    PinGuard pe(*vm, v_ptrv(env));
    const char* src =
        "a = 1.5\n"
        "b = float('2.25')\n"
        "c = '%.2f' % 1.5\n"
        "d = f'{2.5:.1f}'\n"
        "e = 0.1 + 0.2 == 0.30000000000000004\n"
        "r = [a, b, c, d, e]\n";
    CHECK(pyl_run_source_env(*vm, src, (uint32_t)strlen(src), "<locflt>", env) == 0);
    env = (Dict*)v_ptr(pe.get());  // 可搬：从 PinGuard 根槽重取
    Value r;
    CHECK(dict_get_str(*vm, env, pyl_str_c(*vm, "r"), &r));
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
        PinGuard pe2(*vm, v_ptrv(env2));
        pyl_call(*vm, pyl_make_module_fn(*vm, q, env2), nullptr, 0);
        Value xv;
        CHECK(dict_get_str(*vm, env2, pyl_str_c(*vm, "x"), &xv));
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
  if (dict_get_str(vm, vm.modules, pyl_str_c(vm, "__main__"), &mv) &&
      v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE)
    dict_get_str(vm, ((Module*)v_ptr(mv))->globals, pyl_str_c(vm, name), &out);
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
      PinGuard pe(*vm, v_ptrv(env));
      CHECK(pyl_run_source_env(*vm, body, blen, "<t>", (Dict*)v_ptr(pe.get())) == 0);
      CHECK(!v_is_ptr(main_global(*vm, "__file__")));
      const char* files[2] = {"a.pyl", "b.pyl"};
      for (int i = 0; i < 2; i++) {
        CHECK(pyl_run_source_env(*vm, body, blen, "<t>", (Dict*)v_ptr(pe.get()), files[i]) == 0);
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
      PinGuard pp(*vm, v_ptrv(p));
      CHECK(pyl_run_proto(*vm, p, nullptr, "dir/a.plc") == 0);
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
// （longjmp 跳过析构）"的窗口，须登记 CxxGuard。旧实现每次失败调用泄漏约 80 字节（实测 30 万次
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
// 旧实现把全部实参写在同一条调用表达式里（f(Conv<Args>::from(...)...)），longjmp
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
// readback 内硬 OOM（StrBuf 扩容 → 预置 MemoryError → longjmp）时，旧实现的 CloseHandle /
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
  Value spawn = VAL_UNDEF, out = VAL_NONE;
  CHECK(dict_get_str(*vm, vm->builtins, pyl_str_c(*vm, "__sub_spawn"), &spawn));
  if (v_is_ptr(spawn)) {
    Value args[2] = {v_ptrv(pyl_str_c(*vm, "cmd /c echo hi")), v_int48(1)};  // mode 1 = 捕获 stdout
    CHECK(pyl_pcall(*vm, spawn, args, 2, &out) == 0);  // 预热（栈/CallInfo 池就位，正常路径可用）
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
// 截断，'1.5\x00x' 得 1.5；CPython ValueError）；≥ 256 字符的长输入走 malloc 缓冲
static void test_str_to_double_nul() {
  mark("[sdnul] enter\n");
  double d = 0;
  CHECK(!str_to_double("1.5\x00x", 6, &d));
  CHECK(!str_to_double("1.5\x00", 5, &d));
  CHECK(!str_to_double("\x00" "1.5", 5, &d));
  CHECK(!str_to_double("1\x00" "5", 3, &d));
  CHECK(!str_to_double("\x00", 1, &d));
  CHECK(str_to_double(" 1.5 ", 5, &d) && d == 1.5);
  CHECK(!str_to_double("0x1p4", 5, &d));
  std::string s = "0." + std::string(300, '0') + "1";  // n ≥ 256：malloc 缓冲路径
  CHECK(str_to_double(s.c_str(), (uint32_t)s.size(), &d) && d > 0 && d < 1e-300);
  s.clear();
  s.reserve(402);
  for (int i = 0; i < 200; i++) s += "0_";  // "0_0_…0_"：数字间夹下划线，长输入走 malloc 路径
  s += '0';
  CHECK(str_to_double(s.c_str(), (uint32_t)s.size(), &d) && d == 0.0);
  s = std::string(300, ' ') + std::string("nan\x00", 4);  // 显式带 NUL（+ const char* 会在 NUL 处截断）
  CHECK(!str_to_double(s.c_str(), (uint32_t)s.size(), &d));
  s = "1" + std::string(300, '_') + "5";  // 连续下划线：CPython 同样拒绝（float('1__5') → ValueError）
  CHECK(!str_to_double(s.c_str(), (uint32_t)s.size(), &d));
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
    CHECK(vm->main_co.stack != nullptr &&
          (vm->main_co.stack_os || mi_is_in_heap_region(vm->main_co.stack)));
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
  return pyl_run_source_env(vm, src, (uint32_t)strlen(src), "<multi_vm>", env);
}
static Value env_get(VM& vm, Dict* env, const char* name) {
  Value v = VAL_UNDEF;
  dict_get_str(vm, env, pyl_str_c(vm, name), &v);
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
    PinGuard pa(*a, v_ptrv(ea));
    PinGuard pb(*b, v_ptrv(eb));
    // env 可搬：每次调用从 PinGuard 根槽重取（RETURN 安全点后的 minor 会搬迁）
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
      PinGuard pa(*a, v_ptrv(ea));
      CHECK(run_src_env(*a, ea, src.c_str()) == 0);
    }
    {
      Dict* eb = pyl_new_dict(*b);
      PinGuard pb(*b, v_ptrv(eb));
      CHECK(run_src_env(*b, eb, src.c_str()) == 0);
    }
    vm_destroy(a);
    a = nullptr;  // A 销毁后 B 的 per-VM 状态必须仍然有效
    Dict* eb2 = pyl_new_dict(*b);
    PinGuard pb2(*b, v_ptrv(eb2));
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
  CHECK(pyl_compile(*vm, s1, (uint32_t)strlen(s1), "<crej>", "__main__") == nullptr);
  const char* s2 = "z = yield 1";
  CHECK(pyl_compile(*vm, s2, (uint32_t)strlen(s2), "<crej>", "__main__") == nullptr);
  const char* bad[] = {"x = 1__2", "x = 1_", "x = 0x__1", "x = 1_.0", "x = 1._0", "x = 1e1_"};
  for (const char* s : bad) CHECK(pyl_compile(*vm, s, (uint32_t)strlen(s), "<crej>", "__main__") == nullptr);
  const char* good[] = {"x = 0x_FF", "x = 1_000", "x = 1_0.0_1", "x = 1e1_0", "x = .5"};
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
    CHECK(pyl_run_proto(*vm, p, env) == 0);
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
  char* base = pyl_read_file(path, &len);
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
    {"strtab_grow", test_strtab_grow},
    {"codec_tables", test_codec_tables},
    {"kara", test_bigint_karatsuba},
    {"threads", test_threads_spawn},
    {"gc_registry", test_gc_registry},
    {"u32str", test_u32str},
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
    {"epoch_attr_cache", test_epoch_attr_cache},
    {"ic_epoch_split", test_ic_epoch_split},
    {"init_ret", test_init_ret_semantics},
    {"assign_star_target", test_assign_star_target},
    {"gc_sweep_strtab", test_gc_sweep_strtab_revive},
    {"gc_uid_table", test_gc_uid_table},
    {"gc_ic_epoch_sweep", test_gc_ic_epoch_sweep},
    {"conv_vector_inline", test_conv_vector_inline},
    {"gc_sweep_barrier", test_gc_sweep_barrier},
    {"type_namespace_purify", test_type_namespace_purify},
    {"gc_rem_precise", test_gc_sweep_rem_precise},
    {"gc_barrier_young_prefix", test_gc_barrier_young_prefix},
    {"gc_sweep_alloc_barrier", test_gc_sweep_alloc_barrier},
    {"gc_major_freeze_rem", test_gc_major_freeze_rem},
    {"gc_weakref_multi_minor", test_gc_weakref_multi_minor},
    {"audit11_compiler_scope", test_audit11_compiler_scope},
    {"gc_atomic_may_young", test_gc_atomic_may_young},
    {"gc_destroy_mid_sweep_view", test_gc_destroy_mid_sweep_view},
    {"gc_freeze_throttle", test_gc_freeze_throttle},
    {"gc_drain_freeze_raii", test_gc_drain_freeze_raii},
    {"host_engine_foreign_exc", test_host_engine_foreign_exc},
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
    {"new_object_fail_cleanup", test_new_object_fail_cleanup},
    {"sys_exit", test_sys_exit},
  };
  for (const Entry& e : T) {
    bool run = argc <= 1;
    for (int i = 1; i < argc && !run; i++)
      if (strstr(e.name, argv[i])) run = true;
    if (!run) continue;
    fprintf(stderr, "[t] %s...\n", e.name);
    e.fn();
  }
  printf("== tests: %d passed, %d failed ==\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}

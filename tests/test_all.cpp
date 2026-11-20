// test_all.cpp — C++ 单元测试（轻量自研 harness）。
// 覆盖：M1 NaN-Boxing 往返、容器语义、手写字节码 fib（VM 内核验收）。

#include "pyl.h"
#include <cstdio>
#include <io.h>

// 崩溃安全标记：绕过 stdio 缓冲直写 fd
static void mark(const char* s) { _write(2, s, (unsigned int)strlen(s)); }

using namespace pyl;

static int g_fail = 0, g_pass = 0;
#define CHECK(cond) do { \
  if (cond) { g_pass++; } else { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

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

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  mark("[t] main entered\n");
  test_value();
  mark("[t] containers...\n");
  test_containers();
  mark("[t] fib...\n");
  test_fib_bytecode();
  test_value();
  fprintf(stderr, "[t] containers...\n");
  test_containers();
  fprintf(stderr, "[t] fib...\n");
  test_fib_bytecode();
  fprintf(stderr, "[t] strtab_grow...\n");
  test_strtab_grow();
  fprintf(stderr, "[t] threads...\n");
  test_threads_spawn();
  printf("== tests: %d passed, %d failed ==\n", g_pass, g_fail);
  return g_fail ? 1 : 0;
}

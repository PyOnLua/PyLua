// test_all.cpp — C++ 单元测试（轻量自研 harness）。
// 覆盖：M1 NaN-Boxing 往返、容器语义、手写字节码 fib（VM 内核验收）。

#include "pyl.h"
#include "host/pylua_api.h"   // 嵌入 API（Engine hold 根表单测，v0.13）
#include <cstdio>
#include <cstring>
#ifdef _WIN32
#include <io.h>              // _write（崩溃安全标记直写 fd）
#else
#include <unistd.h>
#define _write(fd, buf, n) write((fd), (buf), (n))
#endif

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
  CHECK(vm->gc.minor_count == before + 1);
  vm_destroy(vm);
  mark("[bo] done\n");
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

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IONBF, 0);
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
    {"add_path", test_add_path},
    {"oom_singleton", test_oom_singleton},
    {"oom_caught", test_oom_caught},
    {"strbuf_nofail", test_strbuf_nofail},
    {"oom_uncaught", test_oom_uncaught},
    {"bigint_oom", test_bigint_oom},
    {"oom_pending", test_oom_pending_gc},
    {"ics_scratch_oom", test_ics_scratch_oom},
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

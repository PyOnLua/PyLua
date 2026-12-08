# R16 / R17 阳性·阴性对照（2026-11-25 去句柄化轮）：两条规则都必须"该报的报得出、
# 不该报的不报"，否则门禁是摆设。在 tools/ 目录下运行：
#   python -X utf8 r16_r17_controls.py
import sys

import reentry_map as rm

fails = 0


def expect(name, got, want):
    global fails
    ok = got == want
    fails += 0 if ok else 1
    print(f"  {'OK  ' if ok else 'FAIL'} {name}: 得到 {got}，期望 {want}")


# ---------------- R17：判定主体 passthrough_hits ----------------
print("R17 判定主体")
PAIR = """uint64_t h(VM& vm, Value v) {
  uint32_t p = gc_pin(vm, v);
  Value r = pyl_call(vm, f, &v, 1);
  gc_unpin(vm, p);
  return mix64((uintptr_t)r);
}""".split("\n")
expect("句柄对·纯透传形参（须报）", [h[:2] for h in rm.passthrough_hits(PAIR, {2})], [(1, "v")])
expect("句柄对·窗内无重入（R14 管，R17 不报）", rm.passthrough_hits(PAIR, set()), [])

GUARD = """bool g(VM& vm, Value v) {
  PinGuard p(vm, v);
  Value r = pyl_call(vm, f, &v, 1);
  return v_truthy_raw(r);
}""".split("\n")
expect("守卫·纯透传形参（须报）", [h[:2] for h in rm.passthrough_hits(GUARD, {2})], [(1, "v")])

DERIVED = """uint64_t h(VM& vm, Value v) {
  GCObject* o = v_ptr(v);
  uint32_t p = gc_pin(vm, v);
  Value r = pyl_call(vm, f, &v, 1);
  gc_unpin(vm, p);
  return mix64((uintptr_t)o);
}""".split("\n")
expect("派生过裸指针 o（不得报——pyl_eq 同型反例）", rm.passthrough_hits(DERIVED, {3}), [])

OTHER = """bool g(VM& vm, Value v) {
  PinGuard p(vm, v);
  Value g2 = pyl_getattr(vm, x, n);
  return v_truthy_raw(pyl_call(vm, g2, &v, 1));
}""".split("\n")
expect("窗内另有重入点（不得报——v 会在压栈前被收）", rm.passthrough_hits(OTHER, {2, 3}), [])

USED = """bool g(VM& vm, Value v) {
  PinGuard p(vm, v);
  Value r = pyl_call(vm, f, &v, 1);
  return pyl_eq(vm, v, r);
}""".split("\n")
expect("调用后仍被解引用（不得报）", rm.passthrough_hits(USED, {2, 3}), [])

LOCAL = """bool g(VM& vm, Value b) {
  Value t = pyl_str_c(vm, "x");
  PinGuard pt(vm, v_ptrv(t));
  return v_truthy_raw(pyl_call(vm, f, &t, 1));
}""".split("\n")
expect("局部·一处定义后只透传（须报）", [h[:2] for h in rm.passthrough_hits(LOCAL, {3})], [(2, "t")])

LOCAL2 = """bool g(VM& vm, Value b) {
  Value t = pyl_str_c(vm, "x");
  PinGuard pt(vm, v_ptrv(t));
  list_push(vm, out, t);
  return v_truthy_raw(pyl_call(vm, f, &t, 1));
}""".split("\n")
expect("局部·定义后另有使用（不得报）", rm.passthrough_hits(LOCAL2, {4}), [])

CTORED = """Value g(VM& vm, Value b) {
  Rooted<List*> out(vm, pyl_new_list(vm));
  list_push(vm, out, b);
  return v_ptrv(out);
}""".split("\n")
expect("Rooted 构造形态（out 被使用，不得报）", rm.passthrough_hits(CTORED, {3}), [])

SCOPE = """Value g(VM& vm, Value b) {
  RootScope scope(vm);
  return v_ptrv(pyl_new_list(vm));
}""".split("\n")
expect("RootScope 不适用（不得报）", rm.passthrough_hits(SCOPE, set()), [])

GATED = """bool g(VM& vm, Value v) {
  uint32_t p = v_is_ptr(v) ? gc_pin(vm, v) : 0;
  bool r = v_truthy_raw(pyl_call(vm, f, &v, 1));
  if (p) gc_unpin(vm, p);
  return r;
}""".split("\n")
# 门控形态：p 另有 `if (p)` 一处使用，但被钉的是 v——仍属纯透传
expect("门控形态·纯透传（须报）", [h[:2] for h in rm.passthrough_hits(GATED, {2})], [(1, "v")])

# ---------------- R17：抹空实参位 ----------------
print("R17 实参位抹空")
got = rm.blank_call_api_args(["  if (pyl_pcall(vm, fnv, args, 1, &out) == 0 &&",
                              "      v_is_ptr(out) && v_ptr(out)->tt == T_MODULE) {",
                              "  Value kv0 = d->entries[k].k;"])
expect("跨行调用：返回等长行表", len(got), 3)
_inner = "vm, fnv, args, 1, &out"
expect("跨行调用：首行实参位抹空、调用名与括号保留", got[0].strip(),
       "if (pyl_pcall(" + " " * len(_inner) + ") == 0 &&")
expect("跨行调用：out 只在实参位出现", sum("out" in g for g in got), 1)
expect("无关行原样", got[2].strip(), "Value kv0 = d->entries[k].k;")

# ---------------- R16：阳性对照（临时目录上的假源码树） ----------------
print("R16 例外清单")
import pathlib
import tempfile

old_root = rm.ROOT
try:
    with tempfile.TemporaryDirectory() as td:
        tree = pathlib.Path(td)
        (tree / "src" / "x").mkdir(parents=True)
        (tree / "src" / "x" / "bad.cpp").write_text(
            "Value f(VM& vm, Value v) {\n  uint32_t p = gc_pin(vm, v);\n  return v;\n}\n",
            encoding="utf-8")
        (tree / "src" / "pyl.h").write_text(
            "struct GCObject {};\n// ---------------- GC pin\n"
            "inline uint32_t gc_pin(VM& vm, Value v) { return 0; }\n", encoding="utf-8")
        rm.ROOT = tree
        out16 = rm.check_raw_pin_allowlist()
finally:
    rm.ROOT = old_root
expect("假树里新出现的裸 pin 被报出", any("不在例外清单内" in o and "bad.cpp:2" in o for o in out16), True)
expect("pyl.h 锚点之后的定义不报", any("pyl.h" in o for o in out16), False)
expect("清单里的函数在假树里都不存在 → 逐条 fail-closed 提醒",
       sum("已不含裸 pin" in o for o in out16), len(rm.RAW_PIN_ALLOW))

# ---------------- R18：调用入口前序（「传不钉」契约的静态面） ----------------
print("R18 调用入口前序")
import trav_check as tc

bad18 = ("Value pyl_call_kw(VM& vm, Value f) {\n  gc_check(vm);\n  stack_grow(vm, co, 1);\n"
         "  stack_raise_top(co, 1, 1);\n}\n")
expect("实参成根前多一个 gc_check（须报）",
       len(tc.check_call_entry_prologue([("x/vm/vm.cpp", bad18)])), 1)
gone18 = "Value pyl_call_kw(VM& vm) {\n  return v;\n}\n"
expect("锚点行缺失（须报——fail-closed）",
       len(tc.check_call_entry_prologue([("x/vm/vm.cpp", gone18)])), 1)
good18 = ("Value pyl_call_kw(VM& vm, Value f) {\n  Coroutine* co = vm.co;\n"
          "  stack_grow(vm, co, 1);\n  stack_raise_top(co, 1, 1);\n}\n")
expect("合规前序（不得报）", tc.check_call_entry_prologue([("x/vm/vm.cpp", good18)]), [])
bad_resume = ("Value pyl_resume(VM& vm, Coroutine* co, Value arg, bool* errored) {\n"
              "  gc_full(vm);\n  co->resume_arg = arg;\n}\n")
expect("pyl_resume 成根前多一个 gc_full（须报）",
       len(tc.check_call_entry_prologue([("x/vm/vm.cpp", bad_resume)])), 1)

# ---------------- 2026-11-25 保活表轮：R5/R9/R11 改口径后的对照（R19 已退役） ----------------
# 「创建即入表」之后，R5 / R9 的判定对象从"一切 fresh 值"收窄为"不入表的 _tmp 产物"，
# R11 把 gc_alloc_tmp 一并受检，R10 的 GC 点口径不能被 R9 的改动带走。
# R19 对照已退役（2026-12-08）：保活表（KeepRelease/gc_keep_release）随精确根轮删除，
# 规则与判定主体 keep_loop_hits/check_keep_loops 一并移除；编号不前移。

print("R5 只查不入表的 _tmp 产物")
TMP_WIN = ("Value f(VM& vm) {\n  List* l = pyl_new_list_tmp(vm);\n"
           "  Value r = pyl_call(vm, f, nullptr, 0);\n  list_push(vm, l, r);\n  return r;\n}\n")
expect("_tmp 构造、重入前无保护（须报）", len(tc.check_construct_window([("x/x.cpp", TMP_WIN)])), 1)
expect("同名构造创建即入表（不得报）",
       tc.check_construct_window([("x/x.cpp", TMP_WIN.replace("pyl_new_list_tmp", "pyl_new_list"))]), [])
CAST_WIN = TMP_WIN.replace("List* l = pyl_new_list_tmp(vm);",
                           "List* l = (List*)gc_alloc_tmp(vm, T_LIST, sizeof(List));")
expect("gc_alloc_tmp 强转形态（须报）", len(tc.check_construct_window([("x/x.cpp", CAST_WIN)])), 1)

print("R9 的危险源改为 _tmp 产物")
TUP_TMP = ("Value f(VM& vm) {\n  Value kv[2] = {pyl_new_list_tmp(vm), x};\n"
           "  return v_ptrv(pyl_new_tuple(vm, kv, 2));\n}\n")
expect("元组实参含 _tmp 产物、无保护（须报）", len(tc.check_tuple_args_window([("x/x.cpp", TUP_TMP)])), 1)
expect("实参来自入表的构造（不得报）",
       tc.check_tuple_args_window([("x/x.cpp", TUP_TMP.replace("pyl_new_list_tmp", "pyl_new_list"))]), [])

print("R11 半建窗同样受检 gc_alloc_tmp")
HALF = ("Value f(VM& vm) {\n  Foo* o = (Foo*)gc_alloc_tmp(vm, T_FOO, sizeof(Foo));\n"
        "  Foo* p = (Foo*)gc_alloc_tmp(vm, T_FOO, sizeof(Foo));\n  o->x = nullptr;\n  return v;\n}\n")
expect("gc_alloc_tmp 后先分配再清字段（须报）", len(tc.check_halfbuilt([("x/x.cpp", HALF)])), 1)
expect("下一个分配前已清字段（不得报）",
       tc.check_halfbuilt([("x/x.cpp", HALF.replace(
           "  Foo* p = (Foo*)gc_alloc_tmp(vm, T_FOO, sizeof(Foo));\n", ""))]), [])

print("R10 的 GC 点口径不随 R9 改动")
UNPIN = ("Value f(VM& vm, List* l) {\n  List* a = l;\n  uint32_t p = gc_pin(vm, v_ptrv(a));\n"
         "  gc_unpin(vm, p);\n  Value r = pyl_call(vm, g, nullptr, 0);\n  return pyl_int(vm, a->size);\n}\n")
expect("摘根后跨 pyl_call 仍解引用（须报）", len(tc.check_unpin_use([("x/x.cpp", UNPIN)])), 1)
expect("摘根后跨 iternext 仍解引用（须报）",
       len(tc.check_unpin_use([("x/x.cpp", UNPIN.replace("pyl_call(vm, g, nullptr, 0)", "pyl_iternext(vm, it, &v)"))])), 1)
expect("摘根后只跨纯分配（不得报）",
       tc.check_unpin_use([("x/x.cpp", UNPIN.replace("pyl_call(vm, g, nullptr, 0)", "list_push(vm, b, r)"))]), [])

# R20 对照已退役（2026-12-08）：keep_trim/gc_check_tail 随保活表删除，check_vm_keep_trim
# 与 R20_ALLOW 一并移除；编号不前移。

# ---------------- R21：每个 setjmp 落点都恢复 GcPause 登记（2026-11-25 禁 GC 守卫轮） ----------------
# 禁 GC 计数漏恢复一次，那个 VM 的自动回收就永久停用；而 native 的错误走 longjmp，恰好跳过守卫的
# 析构。常规测试与静态检查都看不出来，所以规则和对照都要有。
print("R21 setjmp 落点须恢复 GcPause 登记")


def r21(body, fname="x.cpp", pre="", fn="f"):
    text = pre + f"int {fn}(VM& vm) {{\n" + body + "\n}\n"
    return tc.pause_landing_hits(text, fname)


GOOD = ("  jmp_buf jb; jmp_buf* volatile saved = vm.recover;\n"
        "  uint32_t pause_d0 = vm.pause_n;\n"
        "  if (setjmp(jb)) { pyl_gc_pause_land(vm, pause_d0); vm.recover = saved; }\n"
        "  vm.recover = &jb;")
expect("合规（记栈深 + 落点恢复；不得报）", r21(GOOD), ([], 1))
expect("带 setjmp、没有落点恢复（须报）",
       [len(r21("  if (setjmp(jb)) { vm.recover = saved; }")[0])], [1])
expect("有落点恢复、没记栈深（须报）",
       any("没有记栈深" in h for h in r21(GOOD.replace("  uint32_t pause_d0 = vm.pause_n;\n", ""))[0]), True)
expect("栈深记在 setjmp 之后（须报）",
       any("没有记栈深" in h for h in r21(
           "  if (setjmp(jb)) { pyl_gc_pause_land(vm, pause_d0); }\n  uint32_t pause_d0 = vm.pause_n;")[0]), True)
expect("恢复只出现在注释里（须报）",
       len(r21(GOOD.replace("    pyl_gc_pause_land(vm, pause_d0);",
                            "    // pyl_gc_pause_land(vm, pause_d0);").replace(
                                "pyl_gc_pause_land(vm, pause_d0); vm.recover", "// pyl_gc_pause_land(vm, pause_d0); vm.recover"))[0]), 1)
expect("没有 setjmp 的函数不判（不得报）", r21("  uint32_t x = vm.pause_n;"), ([], 0))
TWO = ("  if (setjmp(rf.jb)) { return y; }\n"      # 生成器 yield 的落点：不是异常落点
       "  uint32_t pause_d0 = vm.pause_n;\n"
       "  if (setjmp(jb)) { pyl_gc_pause_land(vm, pause_d0); return e; }")
expect("一个函数两个 setjmp：只看恢复之前最近那个（不得报）", r21(TWO), ([], 1))
DELEGATE = ("__attribute__((noinline)) static int pcall_land(VM& vm, jmp_buf* jb,\n"
            "                                                uint32_t pause_depth0) {\n"
            "  pyl_gc_pause_land(vm, pause_depth0);\n  return 1;\n}\n")
CALLER = "  if (setjmp(jb)) return pcall_land(vm, &jb, 0);\n"
expect("恢复委托给共用落点函数、被委托方确有恢复（不得报）",
       r21(CALLER, fname="vm.cpp", pre=DELEGATE, fn="pyl_pcall"), ([], 1))
expect("恢复委托给共用落点函数、被委托方没有恢复（须报）",
       len(r21(CALLER, fname="vm.cpp", fn="pyl_pcall",
               pre=DELEGATE.replace("  pyl_gc_pause_land(vm, pause_depth0);\n", ""))[0]), 1)
expect("委托名单以外的函数不享受委托（须报）",
       len(r21(CALLER, fname="vm.cpp", pre=DELEGATE, fn="someone_else")[0]), 1)
# 2026-11-26：pcall 的收口动作抽成 pyl_land_recover，委托链可以传递、也可以跨文件
CHAIN = ("__attribute__((noinline)) void pyl_land_recover(VM& vm, jmp_buf* jb,\n"
         "                                               uint32_t pause_depth0) {\n"
         "  pyl_gc_pause_land(vm, pause_depth0);\n}\n"
         "__attribute__((noinline)) static int pcall_land(VM& vm, jmp_buf* jb) {\n"
         "  pyl_land_recover(vm, jb, 0);\n  return 1;\n}\n")
expect("委托可以传递：pyl_pcall → pcall_land → pyl_land_recover（不得报）",
       r21(CALLER, fname="vm.cpp", pre=CHAIN, fn="pyl_pcall"), ([], 1))
expect("传递链末端没有恢复（须报）",
       len(r21(CALLER, fname="vm.cpp", fn="pyl_pcall",
               pre=CHAIN.replace("  pyl_gc_pause_land(vm, pause_depth0);\n", ""))[0]), 1)
expect("链上函数不在当前文件、也不在跨文件名单（须报）",
       len(r21(CALLER, fname="vm.cpp", fn="guarded_from")[0]), 1)
expect("跨文件委托：guarded_from → vm.cpp 的 pyl_land_recover（不得报）",
       r21(CALLER.replace("pcall_land", "pyl_land_recover"), fname="pylua_api.h",
           fn="guarded_from"), ([], 1))
expect("CLI 装载期致命锚（落点后进程退出；不得报）",
       r21("  if (setjmp(fatal_jb)) { return 1; }", fname="pylua_main.cpp"), ([], 1))
expect("真实源码零命中（不得报）", tc.check_pause_landings(), [])

# ---------------- R22：本地 setjmp 统一走 pyl_land_recover（2026-11-26 第二轮审计） ----------------
print("R22 本地 setjmp 统一走 pyl_land_recover")


def r22(body, fname="x.cpp", fn="my_native"):
    text = f"int {fn}(VM& vm) {{\n" + body + "\n}\n"
    return tc.local_setjmp_recover_hits(text, fname)


expect("合规（调 pyl_land_recover；不得报）",
       r22("  if (setjmp(jb)) { pyl_land_recover(vm, &jb, s, co, ci, t, hc, p0); }"), ([], 1))
expect("合规（调 pcall_land；不得报）",
       r22("  if (setjmp(jb)) return pcall_land(vm, &jb, s, co, ci, t, hc, p0);"), ([], 1))
expect("本地 setjmp 手写恢复未走 pyl_land_recover（须报）",
       len(r22("  if (setjmp(jb)) { pyl_gc_pause_land(vm, p0); vm.recover = s; }")[0]), 1)
expect("pyl_land_recover 只在注释里（须报）",
       len(r22("  if (setjmp(jb)) { // pyl_land_recover(vm, ...);\n    vm.recover = s; }")[0]), 1)
expect("允许豁免的执行器/编译器函数（不得报）",
       r22("  if (setjmp(jb)) { vm.recover = s; }", fname="vm.cpp", fn="pylV_execute"), ([], 1))
expect("真实源码零命中（不得报）", tc.check_local_setjmp_recover(), [])

# ---------------- R23：native 函数下标读参须做 nargs 最小实参校验（2026-11-26 第二轮审计） ----------------
print("R23 native 下标读参须做 nargs 校验")


def r23(body, fn="m_foo"):
    text = f"static Value {fn}(VM& vm, uint32_t args_base, int nargs, Dict* kw) {{\n" + body + "\n}\n"
    return tc.native_nargs_hits(text, "x.cpp")


expect("合规（MNEED 校验；不得报）",
       r23("  MNEED(1, \"foo\");\n  return MARG(1);"), ([], 1))
expect("合规（NARGC 校验；不得报）",
       r23("  NARGC(1, \"foo\");\n  return ARG(0);"), ([], 1))
expect("合规（单行 MNARG 守卫；不得报）",
       r23("  Value x = MNARG(1) ? MARG(1) : VAL_NONE;\n  return x;"), ([], 1))
expect("合规（nargs < 1 校验；不得报）",
       r23("  if (nargs < 1) pyl_error(vm, EXC_TYPE, \"need 1\");\n  return ARG(0);"), ([], 1))
expect("无 nargs 校验直接读 MARG(1)（须报）",
       len(r23("  Value x = MARG(1);\n  return x;")[0]), 1)
expect("无 nargs 校验直接读 ARG(0)（须报）",
       len(r23("  Value x = ARG(0);\n  return x;")[0]), 1)
expect("豁免标记 // nonargs:（不得报）",
       r23("  // nonargs: internal\n  return ARG(0);"), ([], 1))
expect("真实源码零命中（不得报）", tc.check_native_nargs(), [])
print()
print("FAIL" if fails else "PASS", f"（{fails} 项不符）")
sys.exit(1 if fails else 0)

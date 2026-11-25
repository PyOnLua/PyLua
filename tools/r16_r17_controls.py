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
expect("清单里的函数在假树里都不存在 → 四条 fail-closed 提醒",
       sum("已不含裸 pin" in o for o in out16), 4)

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

print()
print("FAIL" if fails else "PASS", f"（{fails} 项不符）")
sys.exit(1 if fails else 0)

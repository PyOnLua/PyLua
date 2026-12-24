# R26 屏障跳过门禁 阳性·阴性对照（2026-12-24 容器快路径 crash 轮）：
# 规则必须识别“裸 gc_is_young_object 条件跳过 gc_barrier”的各种形态，
# 同时放行 gc_fill_barrier_needed / major_marking 显式判定。在仓库根运行：
#   python -X utf8 tools/r26_barrier_controls.py
import trav_check as tc

fails = 0


def expect(name, got, want):
    global fails
    ok = got == want
    fails += 0 if ok else 1
    print(f"  {'OK  ' if ok else 'FAIL'} {name}: 得到 {got}，期望 {want}")


def hits(code):
    return tc.check_young_barrier_skip([("fake.cpp", code)])


print("R26 屏障跳过门禁判定")

expect(
    "直接 !gc_is_young_object 守卫 barrier（须报）",
    len(hits("""void f(VM& vm, Dict* d) {
  if (!gc_is_young_object(vm, (GCObject*)d)) {
    gc_barrier_chunk(vm, (GCObject*)d, 0, v);
  }
}""")),
    1,
)
expect(
    "单行 !gc_is_young_object 守卫 barrier（须报）",
    len(hits("""void f(VM& vm, List* l) {
  if (!gc_is_young_object(vm, (GCObject*)l)) gc_barrier(l, v);
}""")),
    1,
)
expect(
    "缓存 young 变量后 if (!young) 守卫 barrier（须报）",
    len(hits("""void f(VM& vm, Dict* d) {
  const bool young = gc_is_young_object(vm, (GCObject*)d);
  if (!young) {
    gc_barrier_chunk(vm, (GCObject*)d, 0, v);
  }
}""")),
    1,
)
expect(
    "if (gc_is_young_object) else 分支 barrier（须报）",
    len(hits("""void f(VM& vm, List* l) {
  if (gc_is_young_object(vm, (GCObject*)l)) {
    keep(vm, l);
  } else {
    gc_barrier(l, v);
  }
}""")),
    1,
)
expect(
    "统一 helper gc_fill_barrier_needed（不得报）",
    len(hits("""void f(VM& vm, List* l) {
  if (gc_fill_barrier_needed(vm, (GCObject*)l)) {
    gc_barrier(l, v);
  }
}""")),
    0,
)
expect(
    "显式带 major_marking 条件（不得报）",
    len(hits("""void f(VM& vm, List* l) {
  if (!gc_is_young_object(vm, (GCObject*)l) || vm.gc.heap->major_marking()) {
    gc_barrier(l, v);
  }
}""")),
    0,
)
expect(
    "young 变量条件带 major_marking（不得报）",
    len(hits("""void f(VM& vm, List* l) {
  const bool young = gc_is_young_object(vm, (GCObject*)l);
  if (!young || vm.gc.heap->major_marking()) {
    gc_barrier(l, v);
  }
}""")),
    0,
)
expect(
    "只读检查不写屏障（不得报）",
    len(hits("""void f(VM& vm, List* l) {
  if (!gc_is_young_object(vm, (GCObject*)l))
    read(l);
}""")),
    0,
)
expect(
    "无关条件 barrier（不得报）",
    len(hits("""void f(VM& vm, List* l) {
  if (len > 0) gc_barrier(l, v);
}""")),
    0,
)

if fails:
    print(f"FAIL: {fails} 项对照不符")
    raise SystemExit(1)
print("PASS: R26 屏障跳过门禁对照 OK")

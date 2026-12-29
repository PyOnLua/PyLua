// src/mm 下一代内存子系统 M0 门禁
// ============================================================================
// 覆盖：
//   1. Result<T>/Status 与 PYL_MM_TRY
//   2. 精确根搬迁：对象换地址、子图完整、槽回写
//   3. 保守 C 栈 Pinning：C 局部裸指针跨 minor 不搬
//   4. 记忆集：老对象→年轻对象的槽在 minor 后更新
//   5. full GC：年轻代晋升后老年代仍可达
//   6. Ctrl+C：原子标志 → safepoint 抛 PylThrown
//   7. C 边界：ext_guard 把 PylThrown 转错误码；Handle 只能从 Root 取得
//   8. 压力：多轮 minor/full + 垃圾分配，Block 回收复用不死循环
//
// 运行：
//   ./build.sh mm            （release）
//   ./build.sh mm-apicheck   （-DPYLUA_APICHECK）
// 或：
//   g++ -std=c++20 -fexceptions -fno-rtti -Isrc tests/mm_smoke.cpp src/mm/*.cpp
// ============================================================================
#include <cassert>
#include <cstdio>
#include <cstdlib>

#include "mm/mm.h"

// H-16：Release（NDEBUG）下 cassert 为空操作，mm_smoke 关键检查不得失效。
#if defined(NDEBUG)
#undef assert
#define assert(cond)                                                              \
  do {                                                                            \
    if (!(cond)) {                                                                \
      std::fprintf(stderr, "mm_smoke assertion failed: %s:%d: %s\n", __FILE__,   \
                   __LINE__, #cond);                                              \
      std::abort();                                                               \
    }                                                                             \
  } while (0)
#endif

using namespace pyl::mm;

struct Box : GCObject {
  Value child;
};

static void box_traverse(Heap&, GCObject* obj, SlotVisitor& visitor) {
  auto* box = static_cast<Box*>(obj);
  visitor.visit(&box->child);
}

// 弱引用 holder：child 作为弱槽登记（referent 不参与强标记）。
static void weak_box_traverse(Heap& heap, GCObject* obj, SlotVisitor&) {
  auto* box = static_cast<Box*>(obj);
  heap.note_weak_slot(&box->child);
}

static bool keep_weak_referent(void*, Value*, Value) { return true; }

static Value make_box(Heap& heap, Value child) {
  auto* box = static_cast<Box*>(heap.allocate(1, sizeof(Box)));
  box->child = child;
  return v_ptrv(box);
}

static Result<int> mm_result(int x) {
  if (x < 0) return Result<int>::err(Status::NotFound);
  return Result<int>::ok(x);
}

static Status mm_try(int x, int* out) {
  PYL_MM_TRY(v, mm_result(x));
  *out = v;
  return Status::Ok;
}

static int g_fin_count = 0;
static void throwing_finalize(void* user, Value) {
  auto* heap = static_cast<Heap*>(user);
  assert(heap->phase() == Heap::Phase::Idle); // drain 必须在 GC 状态机之外执行
  ++g_fin_count;
  throw PylThrown{};
}

static Value throwing_make_exception(void*, ExceptionKind, const char*) {
  throw PylThrown{};
}

// 审核-16 C3：on_collection_end 必须在终结器回调之前推进（回调抛错也不得跳过）。
struct Audit16EndState {
  int log[4] = {};
  int n = 0;
};
static void audit16_on_collection_end(void* user, bool major) {
  auto* st = static_cast<Audit16EndState*>(user);
  if (st->n < 4) st->log[st->n++] = major ? 2 : 1;
}
static void audit16_on_finalize(void* user, Value) {
  auto* st = static_cast<Audit16EndState*>(user);
  if (st->n < 4) st->log[st->n++] = 3;
  throw PylThrown{};
}

// M-01 回归：drain_finalizers 队列项须从 RootScope 槽位每轮重取；前序 __del__ 触发
// 嵌套 GC 搬迁后续项时，不能再拿旧 Value。用可失败分配器迫使 resurrect_finalizer
// 走 young 回退分支（未被晋升、可被嵌套 minor 搬迁）。
struct M01AllocState {
  bool fail = false;
};
struct M01FinState {
  Heap* heap = nullptr;
  M01AllocState* alloc = nullptr;
  int calls = 0;
  bool saw_forwarded = false;
  bool saw_young = false;
};
static void* m01_alloc_fn(void* ud, void* ptr, size_t osize, size_t nsize) {
  M01AllocState* st = static_cast<M01AllocState*>(ud);
  if (nsize > 0 && st->fail) return nullptr;
  static Allocator base = default_allocator();
  return base.fn(base.ud, ptr, osize, nsize);
}
// 2026-12-28 F-01 回归：终结器回调期间分配 young-large 对象并挂到全局根槽。
struct YoungLargeFinCtx {
  Heap* heap = nullptr;
  Value keep = VAL_NONE;
};
static void young_large_fin_finalize(void* user, Value) {
  YoungLargeFinCtx* st = static_cast<YoungLargeFinCtx*>(user);
  auto* b = static_cast<Box*>(st->heap->allocate(1, kLargeObjectThreshold + 256));
  b->child = VAL_TRUE;
  st->keep = v_ptrv(b);
}

static void m01_finalize(void* user, Value v) {
  M01FinState* st = static_cast<M01FinState*>(user);
  st->calls++;
  GCObject* o = v_is_ptr(v) ? v_ptr(v) : nullptr;
  if (o && hb_is_forwarded(o)) st->saw_forwarded = true;
  if (st->calls == 1 && o && st->heap->is_young(o)) st->saw_young = true;
  if (st->calls == 1) {
    st->alloc->fail = false;
    st->heap->collect_minor(false);  // 嵌套 GC：搬迁仍待终结的年轻对象
  }
}

int main() {
  TypeDescriptor td{};
  td.name = "Box";
  td.traverse = &box_traverse;
  td.flags = kTypeMovable;

  // 0) Result<T>/Status 与 Handle/NoGCGuard 的基本编译与语义。
  {
    int out = 0;
    assert(mm_result(3).is_ok());
    assert(mm_result(3).value() == 3);
    assert(mm_result(-1).status() == Status::NotFound);
    assert(mm_try(4, &out) == Status::Ok);
    assert(out == 4);
    assert(mm_try(-1, &out) == Status::NotFound);
  }

  // 1) 精确根搬迁：无保守扫描，根槽对象必须换地址且子图完整。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);

    Root<Box> root(heap, static_cast<Box*>(nullptr));
    root.set(static_cast<Box*>(v_ptr(make_box(heap, make_box(heap, VAL_NONE)))));

    const Value before = root.value();
    heap.collect_minor(false);
    const Value after = root.value();

    assert(v_is_ptr(before));
    assert(v_is_ptr(after));
    assert(before != after);

    auto* top = static_cast<Box*>(v_ptr(after));
    assert(v_is_ptr(top->child));
    auto* leaf = static_cast<Box*>(v_ptr(top->child));
    assert(leaf->tt == 1);
    std::printf("move ok: %p -> %p\n", v_ptr(before), v_ptr(after));
  }

  // 2) 保守 C 栈 Pinning：C 局部裸指针跨 GC，对象不得搬迁。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    cfg.conservative_stack = true;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);

    Root<Box> root(heap, static_cast<Box*>(nullptr));
    root.set(static_cast<Box*>(v_ptr(make_box(heap, VAL_NONE))));

    volatile Box* raw = static_cast<Box*>(v_ptr(root.value()));
    heap.collect_minor(false);
    assert(v_ptr(root.value()) == raw);
    assert(raw->tt == 1);
    std::printf("pin ok: %p\n",
                static_cast<const void*>(const_cast<Box*>(raw)));
  }

  // 3) 记忆集：老对象写入年轻对象，minor 必须更新老对象的槽。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);

    Root<Box> holder(heap, static_cast<Box*>(nullptr));
    auto* old = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    holder.set(old);

    const Value child = make_box(heap, VAL_NONE);
    heap.write_barrier(old, &old->child, child);
    const Value before = old->child;

    heap.collect_minor(false);
    assert(v_is_ptr(old->child));
    assert(old->child != before);
    std::printf("remembered ok: %p -> %p\n",
                v_ptr(before), v_ptr(old->child));
  }

  // 4) Full GC：年轻代晋升后老年代标记-清扫仍可达。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);

    Root<Box> root(heap, static_cast<Box*>(nullptr));
    root.set(static_cast<Box*>(v_ptr(make_box(heap, make_box(heap, VAL_NONE)))));

    heap.collect_full();
    assert(v_is_ptr(root.value()));
    auto* top = static_cast<Box*>(v_ptr(root.value()));
    assert(hb_is_old(top));
    assert(v_is_ptr(top->child));
    std::printf("full ok: %p\n", static_cast<void*>(top));
  }

  // 5) Ctrl+C：信号标志 -> safepoint 抛 PylThrown（不是非局部跳转）。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);

    InterruptSource::request();
    bool thrown = false;
    try {
      heap.safepoint();
    } catch (const PylThrown&) {
      thrown = true;
    }
    assert(thrown);
    assert(heap.errors().has_pending());
    std::printf("interrupt ok\n");
  }

  // 5b) C 边界：C++ 异常在 ext_guard 内转错误码；Handle 只能从 Root 取得。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);

    Root<Box> root(heap, static_cast<Box*>(v_ptr(make_box(heap, VAL_NONE))));
    Handle<Box> handle = root.handle();
    NoGCGuard nogc(heap);
    assert(handle.raw(nogc) != nullptr);

    const int rc = ext_guard(heap, -1, [&]() -> int {
      heap.raise_memory_error(sizeof(Box));
      return 0;
    });
    assert(rc == -1);
    assert(heap.errors().has_pending());
    std::printf("boundary ok\n");
  }

  // 6) 多轮 minor + 垃圾分配：验证 Block 回收/复用没有死循环或重复入链。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 1;
    cfg.max_blocks = 8;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);

    Root<Box> root(heap, static_cast<Box*>(nullptr));
    for (int round = 0; round < 200; ++round) {
      const Value child = make_box(heap, VAL_NONE);
      root.set(static_cast<Box*>(v_ptr(make_box(heap, child))));

      // 每轮制造一批垃圾，迫使 minor 回收并复用 Block。
      for (int i = 0; i < 40; ++i) (void)make_box(heap, VAL_NONE);

      if ((round % 3) == 0) heap.collect_minor(false);
      if ((round % 37) == 0) heap.collect_full();

      assert(v_is_ptr(root.value()));
      auto* top = static_cast<Box*>(v_ptr(root.value()));
      assert(v_is_ptr(top->child));
    }

    const HeapStats st = heap.stats();
    assert(st.blocks_total <= cfg.max_blocks);
    std::printf("stress ok: blocks=%u minor=%u major=%u\n",
                st.blocks_total, st.minor_count, st.major_count);
  }

  // 7) BlockArena 区段大小可配置：归一化（夹紧/向下取整 32 KiB）并在分配中生效。
  {
    Allocator alloc = default_allocator();
    ImmixSpace sp;
    sp.init(&alloc, 1, 8, 128 * 1024);  // 128 KiB = 4 Block
    assert(sp.chunk_bytes() == 128 * 1024);
    assert(sp.chunk_blocks() == 4);
    assert(sp.capacity_bytes() >= kBlockBytes);

    ImmixSpace sp2;
    sp2.init(&alloc, 1, 8, 100 * 1024);  // 非整数倍 → 向下取整到 96 KiB（3 Block）
    assert(sp2.chunk_bytes() == 96 * 1024);
    assert(sp2.chunk_blocks() == 3);

    ImmixSpace sp3;
    sp3.init(&alloc, 1, 8, 1);  // 过小 → 夹紧到下限（64 KiB）
    assert(sp3.chunk_bytes() == kBlockArenaChunkBytesMin);
    assert(sp3.chunk_blocks() == 2);

    HeapConfig cfg;
    cfg.initial_blocks = 1;
    cfg.max_blocks = 64;
    cfg.chunk_bytes = 256 * 1024;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    Root<Box> root(heap, static_cast<Box*>(nullptr));
    for (int i = 0; i < 64; ++i) {
      root.set(static_cast<Box*>(v_ptr(make_box(heap, VAL_NONE))));
    }
    heap.collect_minor(false);
    assert(heap.stats().young_chunk_bytes == 256 * 1024);
    std::printf("chunk ok: %zu / %u blocks\n", heap.stats().young_chunk_bytes,
                static_cast<unsigned>(heap.stats().young_capacity / kBlockBytes));
  }

  // 8) Immix 内部指针回溯：同 word 内的对象头在指针之前、跨 word 回溯、精确指针。
  {
    Allocator alloc = default_allocator();
    ImmixSpace sp;
    sp.init(&alloc, 1, 8);
    auto* a = static_cast<GCObject*>(sp.allocate(1, sizeof(Box)));
    auto* b = static_cast<GCObject*>(sp.allocate(1, sizeof(Box)));
    auto* c = static_cast<GCObject*>(sp.allocate(1, 2000));
    assert(a && b && c);
    assert(sp.object_start_for(a) == a);
    assert(sp.object_start_for(reinterpret_cast<char*>(a) + 7) == a);
    // b 的对象头位与 b+8（负载首字；8 字节头轮起 Box = 16B）在同一 64-bit word 内且位于指针之前
    //（旧实现取 >= bit 会漏）。
    assert(sp.object_start_for(reinterpret_cast<char*>(b) + 8) == b);
    assert(sizeof(Box) == 16 && sp.object_start_for(reinterpret_cast<char*>(b) + 16) == c); // 下一对象起点不回溯
    // c+1056 已跨到下一个 alloc_bits word，须向前回扫上一 word 的最高位。
    assert(sp.object_start_for(reinterpret_cast<char*>(c) + 1056) == c);
    assert(sp.object_start_for(reinterpret_cast<char*>(c) + 1999) == c);
    std::printf("object_start_for ok: a=%p b=%p c=%p\n", (void*)a, (void*)b, (void*)c);
  }

  // 9) max_blocks 截断时区段尾部不属于年轻代（否则保守扫描会读未初始化 Block 头）。
  {
    Allocator alloc = default_allocator();
    ImmixSpace sp;
    sp.init(&alloc, 3, 3);  // 3 Block 上限，区段只应登记 96 KiB
    auto* a = static_cast<GCObject*>(sp.allocate(1, sizeof(Box)));
    assert(a);
    assert(!sp.owns(reinterpret_cast<char*>(a) + 3 * kBlockBytes));
    assert(sp.block_of(reinterpret_cast<char*>(a) + 3 * kBlockBytes) == nullptr);
    std::printf("chunk tail ok\n");
  }

  // 10) v_dblv：高 16 位落入 TAG_HANDLE..0x7FFF 的 NaN 必须规范化，不得被当成指针。
  {
    const Value n1 = v_dblv(std::bit_cast<double>(0x7FFC000000000001ull));
    const Value n2 = v_dblv(std::bit_cast<double>(0x7FF9000000000000ull));
    assert(!v_is_tagged(n1) && v_is_double(n1));
    assert(!v_is_tagged(n2) && v_is_double(n2));
    // 普通数值/规范 NaN 不受影响。
    assert(v_dblv(1.5) == std::bit_cast<Value>(1.5));
    assert(v_dbl(v_dblv(-0.0)) == 0.0);
    std::printf("nan canon ok\n");
  }

  // 11) 保守扫描必须解包 TAG_PTR：栈上的 NaN-boxed Value 也要 Pin 住对象。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    Root<Box> root(heap, static_cast<Box*>(v_ptr(make_box(heap, VAL_NONE))));
    const Value before = root.value();
    assert(heap.try_pin_conservative(before));  // 修复前：带 TAG_PTR 的字返回 false
    heap.collect_minor(false);
    assert(root.value() == before);  // pinned → 不搬迁
    std::printf("tagged conservative pin ok\n");
  }

  // 12) MajorMark 保守扫描识别老年代对象（否则仅被 C 栈引用的老对象被 sweep）。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    cfg.conservative_stack = true;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    auto* old = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    old->child = VAL_NONE;
    volatile Value hold = v_ptrv(old);
    (void)hold;
    heap.collect_full();
    assert(heap.stats().old_bytes >= sizeof(Box));
    assert(old->tt == 1);
    std::printf("old conservative root ok\n");
  }

  // 13) OldSpace 链完整性：晋升插链不得截断已有对象；全部死亡后 old_bytes 归零。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    Root<Box> old_root(heap, static_cast<Box*>(heap.allocate_old(1, sizeof(Box))));
    old_root.set(static_cast<Box*>(nullptr));
    Root<Box> young_root(heap, static_cast<Box*>(v_ptr(make_box(heap, VAL_NONE))));
    heap.collect_minor(true);  // promote_all：年轻对象头插老年代链（旧实现截断前驱链）
    young_root.set(static_cast<Box*>(nullptr));
    heap.collect_full();
    assert(heap.stats().old_bytes == 0);  // 链被截断时孤立对象不会被 sweep，字节数残留
    std::printf("old chain ok\n");
  }

  // 14) 终结回调抛异常不得冻结 GC：in_gc_/phase 必须先复位再执行回调。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    TypeDescriptor fin{};
    fin.name = "Fin";
    fin.traverse = &box_traverse;
    fin.flags = kTypeMovable | kTypeFinalizable;
    heap.register_type(1, fin);
    HeapHooks hooks{};
    hooks.user = &heap;
    hooks.on_finalize = &throwing_finalize;
    heap.set_hooks(hooks);

    const uint32_t before = heap.stats().minor_count;
    (void)make_box(heap, VAL_NONE);  // 无根、可终结
    // 优化后：GC 内核 collect_minor 只入队，不执行 on_finalize 用户回调。
    heap.collect_minor(false);
    assert(g_fin_count == 0);
    assert(heap.has_pending_finalizers());
    bool thrown = false;
    try {
      heap.drain_pending_finalizers(); // 引擎层在 GC 外排空（回调内断言 phase == Idle）
    } catch (const PylThrown&) {
      thrown = true;
    }
    assert(thrown);
    assert(g_fin_count == 1);
    // 回调抛异常不得冻结 GC：in_gc_/phase 已复位，后续 collect_minor 正常递增计数。
    heap.collect_minor(false);
    assert(heap.stats().minor_count == before + 2);
    assert(g_fin_count == 1);  // GC_FINALIZED 防重复入队
    std::printf("finalizer exception ok\n");
  }

  // 14b) 弱引用 keep：年轻 referent 被回调保活时必须标 Line——否则 sweep 后
  // 该 Line 仍是 FREE，后续同尺寸分配会把活对象当洞覆盖。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);  // 可搬 Box
    TypeDescriptor wt{};
    wt.name = "WeakBox";
    wt.traverse = &weak_box_traverse;
    wt.flags = kTypeNonMoving | kTypeWeak;
    heap.register_type(2, wt);
    HeapHooks hooks{};
    hooks.on_weak_clear = &keep_weak_referent;
    heap.set_hooks(hooks);

    Value xv = make_box(heap, v_int48(0x5A5A));
    GCObject* x = v_ptr(xv);
    auto* holder = static_cast<Box*>(heap.allocate_old(2, sizeof(Box)));
    holder->child = xv;
    Root<Box> rholder(heap, holder);  // old 弱 holder 每轮 minor 被定向 trace

    heap.collect_minor(false);  // x 无强根：keep 回调要求保活
    assert(x->tt == 1);
    assert(v_int(static_cast<Box*>(x)->child) == 0x5A5A);

    // 同尺寸大量分配：修复前 x 所在 Block 以 FREE Line 进 recyclable，会被覆盖。
    for (int i = 0; i < 4096; i++) (void)make_box(heap, v_int48(i));
    assert(x->tt == 1);
    assert(v_int(static_cast<Box*>(x)->child) == 0x5A5A);
    std::printf("weak keep line ok\n");
  }

  // 15) OldSpace::allocate 尺寸上限：align_up 不得把 0xFFFFFFF1.. 推到 2^32 后截断为 0。
  {
    Allocator alloc = default_allocator();
    OldSpace os;
    os.init(&alloc);
    assert(os.allocate(1, 0xFFFFFFF1u) == nullptr);
    assert(os.allocate(1, 0xFFFFFFFFu) == nullptr);
    assert(os.allocate(1, 0x100000000ull) == nullptr);
    std::printf("old size bound ok\n");
  }

  // 15b) OldSpace 原始块页：与对象页共用分箱/arena/页表；不进 GC 账、不被遍历与保守扫描命中；
  //      页空后可转作对象页（不开新 arena）。
  {
    Allocator alloc = default_allocator();
    OldSpace os;
    os.init(&alloc);
    enum { N = 600 };
    static void* blk[N];
    for (int i = 0; i < N; i++) {
      blk[i] = os.alloc_block(64);
      assert(blk[i] != nullptr);
    }
    assert(os.raw_count() == N && os.raw_bytes() == N * 64);
    assert(os.object_count() == 0 && os.bytes() == 0);  // 原始块不进 GC 账
    // 可用大小按尺寸类取整；零与超限不接管
    assert(OldSpace::usable_bytes(64) == 64 && OldSpace::usable_bytes(65) == 80);
    assert(OldSpace::usable_bytes(0) == 0 && OldSpace::usable_bytes(513) == 0);
    assert(os.alloc_block(513) == nullptr);
    assert(os.raw_count() == N);
    // 地址查得到页，但不是对象：遍历与保守扫描都不命中
    assert(os.owns_block(blk[0]) && !os.object_start_for(blk[0]) && !os.contains(blk[0]));
    int seen = 0;
    os.for_each([&](GCObject*) { seen++; });
    assert(seen == 0);
    // 对象与原始块共用同一页表
    GCObject* obj = os.allocate(1, 64);
    assert(obj != nullptr && hb_is_old(obj));
    assert(os.object_start_for(obj) == obj);
    assert(os.object_count() == 1);
    // 交错释放（跨页）：计数与归属正确；非原始块（对象头地址）不得被当成块释放
    for (int i = 0; i < N; i += 2) assert(os.free_block(blk[i], 64));
    assert(os.raw_count() == N / 2);
    for (int i = 1; i < N; i += 2) assert(os.free_block(blk[i], 64));
    assert(os.raw_count() == 0 && os.raw_page_count() == 0);
    assert(!os.free_block(blk[0], 64));  // 已整页空出：不再是原始块
    assert(!os.free_block(obj, 64));     // 对象页上的地址：交给调用方，不动
    assert(os.object_count() == 1);
    // 释放出的页可转作对象页（复用空页，不开新 arena）
    const size_t arenas = os.arena_count();
    for (int i = 0; i < 2000; i++) assert(os.allocate(1, 48) != nullptr);
    assert(os.object_count() == 2001);
    assert(os.arena_count() == arenas);
    // 再放一块原始块：与对象页同 arena 共存
    void* keep = os.alloc_block(64);
    assert(keep != nullptr && os.raw_count() == 1 && os.raw_page_count() == 1);
    assert(os.free_block(keep, 64) && os.raw_count() == 0 && os.raw_page_count() == 0);
    HeapConfig cfg;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    // 峰谷：跨 arena 的原始块全释放后页只是空出来；清扫收尾回收整 arena 空闲者（至少留 1 个）
    enum { M = 16384 };
    static void* many[M];
    bool all = true;
    for (int i = 0; i < M; i++) {
      many[i] = os.alloc_block(64);
      all = all && many[i] != nullptr;
    }
    assert(all && os.raw_count() == M && os.arena_count() > 1);
    for (int i = 0; i < M; i++) assert(os.free_block(many[i], 64));
    assert(os.raw_page_count() == 0 && os.arena_count() > 1);
    os.begin_sweep();
    while (os.sweep_step(heap, size_t(-1))) {
    }
    os.finish_sweep();
    assert(os.arena_count() == 1);
    os.destroy(heap);
    std::printf("old raw blocks ok\n");
  }

  // 16) ext_guard 是 noexcept：make_exception 自身 OOM 抛异常时不得 terminate。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 16;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    HeapHooks hooks{};
    hooks.make_exception = &throwing_make_exception;
    heap.set_hooks(hooks);
    const int rc = ext_guard(heap, -7, [&]() -> int {
      throw 42;  // 非 PylThrown：走 catch(...) → make_exception
    });
    assert(rc == -7);
    assert(heap.errors().has_pending());
    ext_guard_void(heap, [&]() { throw 43; });  // 同样不得 terminate
    std::printf("boundary noexcept ok\n");
  }

  // 17) HeapConfig::promote_after_minors 生效：1=首次 minor 晋升；3=第三次 minor 晋升。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 32;
    cfg.conservative_stack = false;
    cfg.promote_after_minors = 1;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    Root<Box> root(heap, static_cast<Box*>(v_ptr(make_box(heap, VAL_NONE))));
    heap.collect_minor(false);
    assert(hb_is_old(v_ptr(root.value())));
    std::printf("promote_after=1 ok\n");
  }
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 32;
    cfg.conservative_stack = false;
    cfg.promote_after_minors = 3;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    Root<Box> root(heap, static_cast<Box*>(v_ptr(make_box(heap, VAL_NONE))));
    heap.collect_minor(false);
    assert(!hb_is_old(v_ptr(root.value())));
    heap.collect_minor(false);
    assert(!hb_is_old(v_ptr(root.value())));
    heap.collect_minor(false);
    assert(hb_is_old(v_ptr(root.value())));
    std::printf("promote_after=3 ok\n");
  }

  // 18) 增量 major：三色 + epoch + 分步推进（PROPAGATE → ATOMIC → SWEEP）。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);

    auto* a = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    a->child = VAL_NONE;
    Root<Box> ra(heap, a);

    heap.start_major();
    assert(heap.phase() == Heap::Phase::MajorPropagate);
    assert(heap.major_step(SIZE_MAX));                 // propagate → atomic
    assert(heap.phase() == Heap::Phase::MajorAtomic);
    assert(heap.major_step(SIZE_MAX));                 // atomic → sweep
    assert(heap.phase() == Heap::Phase::MajorSweep);
    assert(!heap.major_step(SIZE_MAX));                // sweep 完成
    assert(heap.phase() == Heap::Phase::Idle);
    assert(hb_is_old(v_ptr(ra.value())));
    std::printf("incremental major stepping ok\n");
  }

  // 19) 增量 major 的 Steele 写屏障：黑对象在标记期写入白对象 → 白对象被置灰保活。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);

    auto* a = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    auto* b = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    a->child = VAL_NONE;
    b->child = VAL_NONE;
    Root<Box> ra(heap, a);
    Value bv = v_ptrv(b);
    assert(!heap.is_marked_major(b));

    heap.start_major();
    heap.major_step(SIZE_MAX);  // a 标黑
    assert(heap.is_marked_major(a));
    heap.write_barrier(a, &a->child, bv);  // 黑→白：b 置灰
    assert(hb_color(b) == OBJ_GRAY || hb_color(b) == OBJ_BLACK);
    heap.major_step(SIZE_MAX);  // atomic
    heap.major_step(SIZE_MAX);  // sweep
    assert(heap.phase() == Heap::Phase::Idle);
    assert(hb_is_old(b));
    std::printf("incremental write barrier ok\n");
  }

  // 20) ATOMIC 根重扫：标记开始后才挂上的根，原子阶段补标并保活。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);

    auto* a = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    auto* late = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    a->child = VAL_NONE;
    late->child = VAL_NONE;
    Root<Box> ra(heap, a);

    heap.start_major();
    heap.major_step(SIZE_MAX);  // propagate a
    Root<Box> rlate(heap, late);  // 标记开始后新增根
    heap.major_step(SIZE_MAX);  // atomic 重扫根 → late 标活
    heap.major_step(SIZE_MAX);  // sweep
    assert(hb_is_old(late));
    std::printf("atomic root rescan ok\n");
  }

  // 21) 增量清扫期新分配：进 head_，不在待扫链，不被误收。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);

    auto* a = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    a->child = VAL_NONE;
    Root<Box> ra(heap, a);
    heap.start_major();
    heap.major_step(SIZE_MAX);
    heap.major_step(SIZE_MAX);  // 进入 MajorSweep

    // 修复前 begin_sweep 把 bytes_ 清零且漏计待扫链：清扫期 old_bytes() 会掉到 0。
    // a 还挂在待扫链上未处理，old_bytes() 必须仍包含它。
    assert(heap.old_bytes() >= sizeof(Box));

    auto* late = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    late->child = VAL_NONE;
    Root<Box> rlate(heap, late);
    heap.major_step(SIZE_MAX);  // 扫完
    assert(heap.phase() == Heap::Phase::Idle);
    assert(hb_is_old(late));
    std::printf("incremental sweep with allocation ok\n");
  }

  // 22) try_allocate 不抛：超 u32 size 直接返 nullptr。
  {
    Heap heap;
    heap.register_type(1, td);
    assert(heap.try_allocate(1, (size_t)0x1'0000'0000ull) == nullptr);
    assert(heap.try_allocate_old(1, (size_t)0x1'0000'0000ull) == nullptr);
    std::printf("try_allocate null ok\n");
  }

  // 23) no_move minor：对象原址保留、垃圾照常回收、子图保活。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 32;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);

    Root<Box> root(heap, static_cast<Box*>(nullptr));
    root.set(static_cast<Box*>(v_ptr(make_box(heap, make_box(heap, VAL_NONE)))));
    const Value before = root.value();
    auto* dead = static_cast<Box*>(heap.allocate(1, sizeof(Box)));
    dead->child = VAL_NONE;
    (void)dead;

    heap.collect_minor(false, /*no_move=*/true);
    assert(root.value() == before);  // 未搬迁
    auto* top = static_cast<Box*>(v_ptr(root.value()));
    assert(v_is_ptr(top->child));
    std::printf("no-move minor ok\n");
  }

  // 24) per-object FINALIZABLE + on_finalize 只触发一次。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 32;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    static int fin_n = 0;
    fin_n = 0;
    HeapHooks hooks;
    hooks.on_finalize = [](void*, Value) { ++fin_n; };
    heap.set_hooks(hooks);

    auto* o = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    o->child = VAL_NONE;
    o->marked |= OBJ_FINALIZABLE;
    heap.note_old_finalizable(o);  // 运行期置位后登记终结候选表
    heap.collect_full();
    assert(fin_n == 0);  // GC 内核只入队，不执行回调
    heap.drain_pending_finalizers();
    assert(fin_n == 1);
    heap.collect_full();
    heap.drain_pending_finalizers();
    assert(fin_n == 1);  // FINALIZED 防重复
    std::printf("per-object finalizer ok\n");
  }

  // 25) 弱槽回调带死值；槽被清空。
  {
    struct WBox : GCObject { Value ref; };
    auto wbox_trav = [](Heap& h, GCObject* o, SlotVisitor&) {
      h.note_weak_slot(&static_cast<WBox*>(o)->ref);
    };
    TypeDescriptor wtd{};
    wtd.name = "WBox";
    wtd.traverse = +wbox_trav;
    wtd.flags = kTypeNonMoving | kTypeWeak;

    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 32;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    heap.register_type(3, wtd);

    static Value dead_seen = VAL_UNDEF;
    static int weak_n = 0;
    weak_n = 0;
    dead_seen = VAL_UNDEF;
    HeapHooks hooks;
    hooks.on_weak_clear = [](void*, Value* slot, Value dead) {
      ++weak_n;
      dead_seen = dead;
      assert(*slot == VAL_NONE);
      return false;
    };
    heap.set_hooks(hooks);

    auto* target = static_cast<Box*>(heap.allocate(1, sizeof(Box)));
    target->child = VAL_NONE;
    Value tv = v_ptrv(target);
    auto* wb = static_cast<WBox*>(heap.allocate_old(3, sizeof(WBox)));
    wb->ref = tv;
    Root<WBox> rw(heap, wb);

    heap.collect_minor(false);
    assert(weak_n == 1);
    assert(dead_seen == tv);
    assert(wb->ref == VAL_NONE);
    std::printf("weak clear with dead value ok\n");
  }

  // 26) on_object_moved：搬迁回调给 from/to。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 32;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    static int moved_n = 0;
    static GCObject* moved_from = nullptr;
    static GCObject* moved_to = nullptr;
    moved_n = 0;
    moved_from = moved_to = nullptr;
    HeapHooks hooks;
    hooks.on_object_moved = [](void*, GCObject* from, GCObject* to) {
      ++moved_n;
      moved_from = from;
      moved_to = to;
    };
    heap.set_hooks(hooks);

    Root<Box> root(heap, static_cast<Box*>(v_ptr(make_box(heap, VAL_NONE))));
    const GCObject* before = v_ptr(root.value());
    heap.collect_minor(false);
    assert(moved_n > 0);
    assert(moved_from == before);
    assert(moved_to == v_ptr(root.value()));
    std::printf("on_object_moved ok\n");
  }

  // 27) destroy_all：载荷释放、统计归零。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 32;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    (void)make_box(heap, make_box(heap, VAL_NONE));
    heap.destroy_all();
    assert(heap.stats().young_capacity == 0);
    assert(heap.stats().old_bytes == 0);
    std::printf("destroy_all ok\n");
  }

  // 28) set_minor_threshold 是持久运行期配置：collect_minor 不得重置回 cfg 默认。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 8;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    heap.set_minor_threshold(123456);
    heap.collect_minor(false);
    assert(heap.minor_threshold() == 123456);
    assert(heap.stats().minor_count == 1);
    std::printf("minor threshold persistent ok\n");
  }

  // 29a) M-01：终结器队列跨重入搬迁不得使用旧 Value。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 4;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    M01AllocState ast{false};
    Allocator alloc;
    alloc.fn = &m01_alloc_fn;
    alloc.ud = &ast;
    Heap heap(alloc, cfg);
    TypeDescriptor fmt = td;
    fmt.flags = kTypeMovable | kTypeFinalizable;
    heap.register_type(1, fmt);
    M01FinState fst;
    fst.heap = &heap;
    fst.alloc = &ast;
    HeapHooks hooks;
    hooks.on_finalize = &m01_finalize;
    // on_finalize 的 user 指针需要在 heap.set_hooks 前填好 user
    hooks.user = &fst;
    heap.set_hooks(hooks);
    (void)make_box(heap, VAL_NONE);
    (void)make_box(heap, VAL_NONE);
    ast.fail = true;  // 老年代分配失败 -> resurrect_finalizer 保留在 young
    heap.collect_minor(false);
    assert(fst.calls == 0);  // GC 内核只入队
    heap.drain_pending_finalizers();
    assert(fst.calls == 2);
    assert(fst.saw_young);       // 确认走了 resurrect 的 young 回退分支
    assert(!fst.saw_forwarded);  // 续项不得拿到已转发旧地址
    std::printf("finalizer queue relocation ok\n");
  }

  // 29) 精确记忆集：老对象出生即入集；minor 后仍有幼年子对象才保留，否则出集。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 32;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    auto* a = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    a->child = VAL_NONE;
    Root<Box> ra(heap, a);
    assert(heap.remembered_count() == 1);  // 出生即老 -> 入集

    const Value bv = make_box(heap, VAL_NONE);  // 幼年子对象
    heap.write_barrier(a, &a->child, bv);       // 老->幼边（A 已在集内）
    assert(heap.remembered_count() == 1);

    heap.collect_minor(false);  // B 年轻存活；A 仍有幼年子 -> 保留
    assert(v_is_ptr(a->child) && heap.is_young(v_ptr(a->child)));
    assert(heap.remembered_count() == 1);

    heap.collect_minor(false);  // B 年龄到 1 -> 晋升；A 出集，晋升副本入集
    assert(v_is_ptr(a->child) && hb_is_old(v_ptr(a->child)));
    assert(heap.remembered_count() == 1);

    heap.collect_minor(false);  // 晋升副本无幼年子 -> 出集
    assert(heap.remembered_count() == 0);
    assert(v_is_ptr(a->child) && hb_is_old(v_ptr(a->child)));
    std::printf("precise remembered ok\n");
  }

  // 30) 审核-16 C1/C2：清扫期不得置灰/无条件标黑；旧纪元黑不得骗过写屏障/弱处理。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 4;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    TypeDescriptor weak_td = td;
    weak_td.name = "WeakBox";
    weak_td.traverse = &weak_box_traverse;
    heap.register_type(1, td);
    heap.register_type(2, weak_td);

    // -- C1：MajorSweep 期 mark_object 不在标记上下文，必须 no-op（不得留下旧灰）。
    Box* holder1 = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    holder1->child = VAL_NONE;
    Root<Box> r1(heap, holder1);
    heap.start_major(false);
    for (int i = 0; i < 16 && heap.phase() != Heap::Phase::MajorSweep; i++)
      (void)heap.major_step(SIZE_MAX);
    assert(heap.phase() == Heap::Phase::MajorSweep);
    Box* late = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    late->child = VAL_NONE;
    assert(hb_color(late) == heap.current_white());
    heap.mark_object(late);  // 旧实现：置 OBJ_GRAY 入灰栈，跨轮残留
    assert(hb_color(late) == heap.current_white());

    // -- C2a：revive_in_sweep 对 head_ 上白对象/已黑对象跳过（不得盖旧纪元黑）。
    Box* late2 = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    late2->child = VAL_NONE;
    const uint16_t m0 = late2->marked;
    heap.revive_in_sweep(late2);
    assert(late2->marked == m0);
    Box* stale_black = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    stale_black->child = VAL_NONE;
    stale_black->marked = OBJ_BLACK | OBJ_OLD;  // 旧纪元黑（epoch=0）
    heap.revive_in_sweep(stale_black);
    assert(hb_color(stale_black) == OBJ_BLACK);

    while (heap.phase() != Heap::Phase::Idle) (void)heap.major_step(SIZE_MAX);

    // -- C2b：MajorAtomic 写屏障对旧纪元黑子对象必须补标（is_marked_major 判据）。
    Heap heap2(default_allocator(), cfg);
    heap2.register_type(1, td);
    Box* holder2 = static_cast<Box*>(heap2.allocate_old(1, sizeof(Box)));
    holder2->child = VAL_NONE;
    Root<Box> r2(heap2, holder2);
    heap2.start_major(false);
    (void)heap2.major_step(SIZE_MAX);  // propagate → MajorAtomic
    assert(heap2.phase() == Heap::Phase::MajorAtomic);
    assert(heap2.is_marked_major(reinterpret_cast<GCObject*>(holder2)));
    Box* child2 = static_cast<Box*>(heap2.allocate_old(1, sizeof(Box)));
    child2->child = VAL_NONE;
    child2->marked = OBJ_BLACK;  // 旧纪元黑
    heap2.write_barrier_value(reinterpret_cast<GCObject*>(holder2), v_ptrv(child2));
    assert(hb_color(child2) == OBJ_GRAY);

    // -- C2c：MajorAtomic 弱处理按 epoch 判活：旧纪元黑 referent 须被清槽。
    Heap heap3(default_allocator(), cfg);
    heap3.register_type(1, td);
    heap3.register_type(2, weak_td);
    Box* wb = static_cast<Box*>(heap3.allocate_old(2, sizeof(Box)));
    Box* stale = static_cast<Box*>(heap3.allocate_old(1, sizeof(Box)));
    stale->child = VAL_NONE;
    stale->marked = OBJ_BLACK | OBJ_OLD;  // 旧纪元黑
    wb->child = v_ptrv(stale);
    Root<Box> r3(heap3, wb);
    heap3.start_major(false);
    while (heap3.phase() != Heap::Phase::Idle) (void)heap3.major_step(SIZE_MAX);
    assert(wb->child == VAL_NONE);  // 旧实现 is_black 误判存活
    std::printf("audit16 mark/revive/barrier/weak epoch ok\n");
  }

  // 31) 审核-16 C3：on_collection_end 在 drain 之前触发（终结器抛错也不跳过）。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 4;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    TypeDescriptor fmt = td;
    fmt.flags = kTypeMovable | kTypeFinalizable;

    Audit16EndState st_minor;
    {
      Heap heap(default_allocator(), cfg);
      heap.register_type(1, fmt);
      HeapHooks hooks;
      hooks.user = &st_minor;
      hooks.on_collection_end = &audit16_on_collection_end;
      hooks.on_finalize = &audit16_on_finalize;
      heap.set_hooks(hooks);
      (void)make_box(heap, VAL_NONE);  // 年轻代不可达可终结对象
      heap.collect_minor(false);
      assert(heap.has_pending_finalizers());
      bool threw = false;
      try {
        heap.drain_pending_finalizers();
      } catch (const PylThrown&) {
        threw = true;
      }
      assert(threw);
      assert(heap.stats().minor_count == 1);
    }
    assert(st_minor.n == 2 && st_minor.log[0] == 1 && st_minor.log[1] == 3);

    Audit16EndState st_major;
    {
      Heap heap(default_allocator(), cfg);
      heap.register_type(1, fmt);
      HeapHooks hooks;
      hooks.user = &st_major;
      hooks.on_collection_end = &audit16_on_collection_end;
      hooks.on_finalize = &audit16_on_finalize;
      heap.set_hooks(hooks);
      Box* b = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
      b->child = VAL_NONE;  // 老年代不可达可终结对象
      heap.start_major(false);
      while (heap.major_step(SIZE_MAX)) {
      }
      bool threw = false;
      try {
        heap.drain_pending_finalizers();
      } catch (const PylThrown&) {
        threw = true;
      }
      assert(threw);
      assert(heap.phase() == Heap::Phase::Idle);
    }
    assert(st_major.n == 3 && st_major.log[0] == 1 && st_major.log[1] == 2 &&
           st_major.log[2] == 3);  // start_major 内 full-minor 一次 + major 收尾一次
    std::printf("audit16 collection-end hook order ok\n");
  }

  // 32) 审核-16 H2：增量 major 活跃期间 collect_full 不得静默空操作（先收口再整轮回收）。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 4;
    cfg.max_blocks = 64;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    Root<Box> r(heap, static_cast<Box*>(v_ptr(make_box(heap, VAL_NONE))));
    heap.start_major(false);
    (void)heap.major_step(SIZE_MAX);  // Propagate → MajorAtomic
    assert(heap.phase() == Heap::Phase::MajorAtomic);
    assert(heap.stats().major_count == 0);
    heap.collect_full();
    assert(heap.phase() == Heap::Phase::Idle);
    assert(heap.stats().major_count == 2);  // 收口在飞周期 + 新一轮完整回收
    assert(v_is_ptr(r.value()));
    std::printf("audit16 collect_full active major ok\n");
  }

  // 33) 审核-16 H3：no_move minor 不得把死对象所在 Line 标 LIVE（洞可复用/块不误判满）。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 1;
    cfg.max_blocks = 4;
    cfg.conservative_stack = false;
    cfg.large_object_threshold = kMaxSmallObjectBytes;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    // 同块满铺：1024 + 30000 + 1744 = 32768；一死一活，死对象覆盖 [8..242] 行。
    Box* dead = static_cast<Box*>(heap.allocate(1, 30000));
    dead->child = VAL_NONE;
    Box* live = static_cast<Box*>(heap.allocate(1, 1744));
    live->child = VAL_NONE;
    Root<Box> r(heap, live);
    heap.collect_minor(false, true);  // no_move
    assert(heap.stats().blocks_full == 0);
    assert(heap.stats().blocks_recyclable >= 1);
    std::printf("audit16 no_move line marks ok\n");
  }

  // 34) 审核-16 H4：conservative_stack=false 但注册了 conservative_ranges_ 仍须建老年代索引。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 16;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    Box* old = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    old->child = VAL_NONE;
    Value slot = v_ptrv(old);  // 仅经注册区间可见（栈扫描关闭、无精确根）
    heap.add_conservative_range(&slot, &slot + 1);
    const size_t before = heap.stats().old_bytes;
    assert(before >= sizeof(Box));
    heap.collect_full();
    assert(heap.stats().old_bytes >= before);  // 旧实现索引未建 → 老对象被误收
    (void)slot;
    std::printf("audit16 conservative range index ok\n");
  }

  // 35) 审核-16 H5：write_barrier_holder 在增量 major 把已黑 holder 退灰重扫子图。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 4;
    cfg.max_blocks = 32;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    Box* holder = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    holder->child = VAL_NONE;
    Root<Box> r(heap, holder);
    heap.start_major(false);
    (void)heap.major_step(SIZE_MAX);  // holder 已黑，进入 MajorAtomic
    assert(heap.phase() == Heap::Phase::MajorAtomic);
    assert(heap.is_marked_major(reinterpret_cast<GCObject*>(holder)));
    Box* child = static_cast<Box*>(heap.allocate_old(1, sizeof(Box)));
    child->child = VAL_NONE;
    holder->child = v_ptrv(child);  // 绕过写屏障直接改写字段
    heap.write_barrier_holder(reinterpret_cast<GCObject*>(holder));
    while (heap.phase() != Heap::Phase::Idle) (void)heap.major_step(SIZE_MAX);
    assert(heap.stats().old_bytes >= 2 * sizeof(Box));  // child 被重扫保活
    std::printf("audit16 holder barrier ok\n");
  }

  // 36) 2026-12-28 H-01：young-large 对象在 minor 中受保守栈扫描保护（裸指针路径）。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 2;
    cfg.max_blocks = 32;
    cfg.conservative_stack = true;
    cfg.conservative_unpack_values = false; // 引擎侧口径：只认裸地址
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    auto* big = static_cast<Box*>(heap.allocate(1, kLargeObjectThreshold + 256));
    big->child = VAL_TRUE;
    assert(heap.stats().young_objects == 1);
    volatile Box* raw_hold = big; // 仅 C 栈裸指针引用（不挂根槽）
    (void)raw_hold;
    heap.collect_minor(false);
    assert(raw_hold != nullptr);
    assert(heap.stats().young_objects == 1); // young-large 幸存（未被 minor 误收）
    assert(raw_hold->tt == 1);
    std::printf("young-large conservative pin ok\n");
  }

  // 37) 2026-12-28 F-01：终结器回调中分配的 young-large 对象跨入 major 后不得被误回收。
  {
    HeapConfig cfg;
    cfg.initial_blocks = 4;
    cfg.max_blocks = 32;
    cfg.conservative_stack = false;
    Heap heap(default_allocator(), cfg);
    heap.register_type(1, td);
    TypeDescriptor fin{};
    fin.name = "Fin";
    fin.traverse = &box_traverse;
    fin.flags = kTypeMovable | kTypeFinalizable;
    heap.register_type(2, fin);
    YoungLargeFinCtx ctx;
    ctx.heap = &heap;
    ctx.keep = VAL_NONE;
    heap.add_global_root(&ctx.keep);
    HeapHooks hooks;
    hooks.user = &ctx;
    hooks.on_finalize = &young_large_fin_finalize;
    heap.set_hooks(hooks);
    auto* dead = static_cast<Box*>(heap.allocate(2, sizeof(Box)));
    dead->child = VAL_NONE;
    heap.collect_full();
    heap.drain_pending_finalizers();
    assert(v_is_ptr(ctx.keep));
    GCObject* big = v_ptr(ctx.keep);
    assert(big->tt == 1);
    heap.collect_full(); // 第二轮：start_major full-minor 必须晋升/保留该对象，不得误收
    heap.drain_pending_finalizers();
    assert(v_is_ptr(ctx.keep) && v_ptr(ctx.keep) == big);
    for (int i = 0; i < 8; i++) {
      auto* junk = static_cast<Box*>(heap.allocate(1, kLargeObjectThreshold + 256));
      junk->child = VAL_NONE;
      (void)junk;
    }
    heap.collect_full();
    heap.drain_pending_finalizers();
    assert(v_is_ptr(ctx.keep) && v_ptr(ctx.keep) == big);
    assert(static_cast<Box*>(v_ptr(ctx.keep))->child == VAL_TRUE);
    std::printf("young-large finalizer major ok\n");
  }

  std::printf("mm smoke: all ok\n");
  return 0;
}

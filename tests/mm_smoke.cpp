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

#include "mm/mm.h"

using namespace pyl::mm;

struct Box : GCObject {
  Value child;
};

static void box_traverse(Heap&, GCObject* obj, SlotVisitor& visitor) {
  auto* box = static_cast<Box*>(obj);
  visitor.visit(&box->child);
}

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
    assert((top->flags & GC_OLD) != 0);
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

  std::printf("mm smoke: all ok\n");
  return 0;
}

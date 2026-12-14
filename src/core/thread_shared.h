// thread_shared.h — 进程内共享区内部布局与常量（thread_shared 轮）。
// 仅 thread_shared.cpp 包含；对引擎其余部分只经 pyl.h 的 Block/SharedObj 与函数声明交互。
#ifndef PYL_CORE_THREAD_SHARED_H
#define PYL_CORE_THREAD_SHARED_H

#include "../pyl.h"

namespace pyl {

// region 头（概念布局见 docs/线程共享数据结构.md §2.3；64B 对齐分配）
struct ThreadSharedRegion {
  uint64_t magic;       // 'PYTSH' 版本标识
  uint32_t kind;        // SHARED_KIND_BUFFER / ARRAY / QUEUE
  uint32_t flags;       // 保留
  uint32_t elem_size;   // Buffer=1；Array=型码宽度；Queue=1
  uint32_t elem_count;  // Buffer=字节数；Array=元素数；Queue=0
  uint32_t slot_size;   // Queue：单槽载荷字节数
  uint32_t cap;         // Queue：容量（2 的幂）
  uint32_t stride;      // Queue：槽步长（64B 对齐）
  uint64_t data_off;    // 数据/控制区相对 region 基址偏移（64B 对齐）
  uint64_t data_bytes;  // 数据区字节数
  uint64_t id;          // 进程内唯一 id
  uint32_t refs;        // 句柄 + 名字引用计数（g_registry.mu 保护）
  char name[96];        // 可为空（NUL 结尾）
  uint8_t tc;           // Array 型码字符
  uint8_t pad0[3];
  void* raw_alloc;      // 实际 malloc 指针（对齐前；释放用）
};

constexpr uint64_t TS_REGION_MAGIC = 0x3153485453595055ull;  // "UPYSTHS1" (LE)

// Queue 控制块：enq 与 deq 各占独立 cache line（64B）
constexpr uint32_t TS_QUEUE_ENQ_OFF = 0;
constexpr uint32_t TS_QUEUE_DEQ_OFF = 64;
constexpr uint32_t TS_QUEUE_CTRL_BYTES = 128;
// 槽头：seq(8) + len(4) + flags(4) + data(...)
constexpr uint32_t TS_QUEUE_SLOT_HDR = 16;
constexpr uint32_t TS_SLOT_FLAG_ABORTED = 1;

}  // namespace pyl

#endif  // PYL_CORE_THREAD_SHARED_H

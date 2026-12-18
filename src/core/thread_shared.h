// thread_shared.h — 进程内共享区内部布局与常量（thread_shared 轮）。
// 仅 thread_shared.cpp 与 object.cpp（共享视图边界校验）包含；其余只经 pyl.h 交互。
#ifndef PYL_CORE_THREAD_SHARED_H
#define PYL_CORE_THREAD_SHARED_H

#include "../pyl.h"

namespace pyl {

// region 头（概念布局见 docs/线程共享数据结构.md §2.3；64B 对齐分配）
struct ThreadSharedRegion {
    uint64_t magic;      // 'PYTSH' 版本标识
    uint32_t kind;       // SHARED_KIND_BUFFER / ARRAY / QUEUE
    uint32_t flags;      // 保留
    uint32_t elem_size;  // Buffer=1；Array=型码宽度；Queue=1
    uint32_t elem_count; // Buffer=字节数；Array=元素数；Queue=0
    uint32_t slot_size;  // Queue：单槽载荷字节数
    uint32_t cap;        // Queue：容量（2 的幂）
    uint32_t stride;     // Queue：槽步长（64B 对齐）
    uint64_t data_off;   // 数据/控制区相对 region 基址偏移（64B 对齐）
    uint64_t data_bytes; // 数据区字节数
    uint64_t id;         // 进程内唯一 id
    uint32_t refs;       // 句柄 + 名字引用计数（g_registry.mu 保护）
    char name[96];       // 可为空（NUL 结尾）
    uint8_t tc;          // Array 型码字符
    uint8_t pad0[3];
    void *raw_alloc; // 实际 malloc 指针（对齐前；释放用）
};

constexpr uint64_t TS_REGION_MAGIC = 0x3153485453595055ull; // "UPYSTHS1" (LE)

// Queue 控制块：enq 与 deq 各占独立 cache line（64B）
constexpr uint32_t TS_QUEUE_ENQ_OFF = 0;
constexpr uint32_t TS_QUEUE_DEQ_OFF = 64;
constexpr uint32_t TS_QUEUE_CTRL_BYTES = 128;
// 槽头：seq(8) + len(4) + flags(4) + data(...)
constexpr uint32_t TS_QUEUE_SLOT_HDR = 16;
constexpr uint32_t TS_SLOT_FLAG_ABORTED = 1;

// SharedMap：MapCtrl(64B) + 固定 2^n 桶数组（开放寻址线性探测）+ Arena(bump + free-list)
constexpr uint32_t TS_MAP_CTRL_BYTES = 64;
constexpr uint32_t TS_MAP_LOCK_OFF = 0;  // uint32 spinlock
constexpr uint32_t TS_MAP_COUNT_OFF = 4; // uint32 entry_count
constexpr uint32_t TS_MAP_TOMB_OFF = 8;  // uint32 tombstone_count
constexpr uint32_t TS_MAP_BUMP_OFF = 16; // uint64 arena_bump（相对 map base 偏移）
constexpr uint32_t TS_MAP_FREE_OFF = 24; // uint64 free_head（相对 map base 偏移；0=null）
constexpr uint32_t TS_MAP_BUCKETS_OFF = 64;
constexpr uint32_t TS_MAP_BUCKET_SIZE = 32;
constexpr uint8_t TS_MAP_BUCKET_EMPTY = 0;
constexpr uint8_t TS_MAP_BUCKET_OCCUPIED = 1;
constexpr uint8_t TS_MAP_BUCKET_TOMB = 2;

struct TsMapBucket {
    uint64_t key_off; // 相对 map base
    uint64_t val_off; // 相对 map base
    uint32_t key_len;
    uint32_t val_len;
    uint32_t hash;
    uint8_t state; // EMPTY/OCCUPIED/TOMB
    uint8_t pad[3];
};
static_assert(sizeof(TsMapBucket) == TS_MAP_BUCKET_SIZE, "TsMapBucket 须为 32B");

// Arena 块头：size=整块字节数（含 8B 头、8 对齐）；next_free=空闲链下一偏移（0=null）
struct TsMapBlock {
    uint32_t size;
    uint32_t next_free;
};
static_assert(sizeof(TsMapBlock) == 8, "TsMapBlock 须为 8B");

} // namespace pyl

#endif // PYL_CORE_THREAD_SHARED_H

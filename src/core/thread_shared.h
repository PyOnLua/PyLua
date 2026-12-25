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

// Queue 控制块：enq/deq/等待代际字各占独立 cache line（64B）
constexpr uint32_t TS_QUEUE_ENQ_OFF = 0;
constexpr uint32_t TS_QUEUE_DEQ_OFF = 64;
// 等待/唤醒代际字（uint32_t，4B 对齐，单调递增，供 WaitOnAddress/futex 监听）：
// push_seq = 消费侧等待（commit/abort 发布槽）；pop_seq = 生产侧等待（释放/跳过 tombstone 归还槽）。
constexpr uint32_t TS_QUEUE_PUSH_SEQ_OFF = 128;
constexpr uint32_t TS_QUEUE_POP_SEQ_OFF = 192;
// 等待者计数（与对应代际字同 cache line；无等待者时跳过 OS 唤醒系统调用）
constexpr uint32_t TS_QUEUE_WAITERS_C_OFF = 132; // 等待“非空”的消费者数
constexpr uint32_t TS_QUEUE_WAITERS_P_OFF = 196; // 等待“有空位”的生产者数
constexpr uint32_t TS_QUEUE_CTRL_BYTES = 256;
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

// ---- 同步原语控制块（均 64B、独占 cache line、只含原生标量/原子字，不含 VM/GC 指针）----
constexpr uint32_t TS_SYNC_CTRL_BYTES = 64;
constexpr uint32_t TS_RW_STATE_WRITER_HELD = 1u << 0;
constexpr uint32_t TS_RW_STATE_WRITERS_WAIT = 1u << 1;

struct TsMutexCtrl {
    uint32_t state; // 0=free 1=held
    uint8_t pad[60];
};
static_assert(sizeof(TsMutexCtrl) == TS_SYNC_CTRL_BYTES, "TsMutexCtrl 须为 64B");

struct TsRecursiveMutexCtrl {
    uint32_t state; // 0=free 1=held
    uint32_t depth;
    uint64_t owner_token; // 独立 64 位 owner，不与 state 打包
    uint8_t pad[48];
};
static_assert(sizeof(TsRecursiveMutexCtrl) == TS_SYNC_CTRL_BYTES, "TsRecursiveMutexCtrl 须为 64B");

struct TsSpinLockCtrl {
    uint32_t state; // 0=free 1=held
    uint8_t pad[60];
};
static_assert(sizeof(TsSpinLockCtrl) == TS_SYNC_CTRL_BYTES, "TsSpinLockCtrl 须为 64B");

struct TsRwLockCtrl {
    uint32_t state; // bit0 writer_held / bit1 writers_waiting
    uint32_t reader_count;
    uint32_t waiting_writers;
    uint32_t pad0;
    uint64_t writer_owner;
    uint8_t pad[40];
};
static_assert(sizeof(TsRwLockCtrl) == TS_SYNC_CTRL_BYTES, "TsRwLockCtrl 须为 64B");

struct TsSemaphoreCtrl {
    uint64_t count;
    uint64_t max_value; // 0=no upper bound
    uint8_t pad[48];
};
static_assert(sizeof(TsSemaphoreCtrl) == TS_SYNC_CTRL_BYTES, "TsSemaphoreCtrl 须为 64B");

struct TsEventCtrl {
    uint32_t set;
    uint8_t pad[60];
};
static_assert(sizeof(TsEventCtrl) == TS_SYNC_CTRL_BYTES, "TsEventCtrl 须为 64B");

struct TsConditionCtrl {
    uint64_t seq;
    uint64_t mutex_id; // 绑定的 Mutex/RecursiveMutex region id（condition 持该 region 额外引用）
    uint64_t wake_credits;
    uint32_t waiters;
    uint8_t pad[36];
};
static_assert(sizeof(TsConditionCtrl) == TS_SYNC_CTRL_BYTES, "TsConditionCtrl 须为 64B");

struct TsBarrierCtrl {
    uint32_t parties;
    uint32_t arrived;
    uint32_t generation;
    uint32_t waiting;
    uint8_t broken;
    uint8_t pad[47];
};
static_assert(sizeof(TsBarrierCtrl) == TS_SYNC_CTRL_BYTES, "TsBarrierCtrl 须为 64B");

struct TsLatchCtrl {
    uint32_t remaining;
    uint8_t pad[60];
};
static_assert(sizeof(TsLatchCtrl) == TS_SYNC_CTRL_BYTES, "TsLatchCtrl 须为 64B");

struct TsCounterCtrl {
    int64_t value;
    uint8_t pad[56];
};
static_assert(sizeof(TsCounterCtrl) == TS_SYNC_CTRL_BYTES, "TsCounterCtrl 须为 64B");

constexpr const char *ts_kind_name(uint32_t kind) {
    switch (kind) {
    case SHARED_KIND_BUFFER:
        return "Buffer";
    case SHARED_KIND_ARRAY:
        return "Array";
    case SHARED_KIND_QUEUE:
        return "Queue";
    case SHARED_KIND_MAP:
        return "SharedMap";
    case SHARED_KIND_MUTEX:
        return "Mutex";
    case SHARED_KIND_RWLOCK:
        return "RWLock";
    case SHARED_KIND_RECURSIVE_MUTEX:
        return "RecursiveMutex";
    case SHARED_KIND_SPINLOCK:
        return "SpinLock";
    case SHARED_KIND_SEMAPHORE:
        return "Semaphore";
    case SHARED_KIND_EVENT_MANUAL:
        return "EventManual";
    case SHARED_KIND_EVENT_AUTO:
        return "EventAuto";
    case SHARED_KIND_CONDITION:
        return "Condition";
    case SHARED_KIND_BARRIER:
        return "Barrier";
    case SHARED_KIND_LATCH:
        return "Latch";
    case SHARED_KIND_COUNTER:
        return "Counter";
    default:
        return "Block";
    }
}

} // namespace pyl

#endif // PYL_CORE_THREAD_SHARED_H

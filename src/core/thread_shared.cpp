// thread_shared.cpp — 进程内共享区 + 零拷贝 memoryview 视图（_thread_shared 原生核）。
// 设计见 docs/线程共享数据结构.md：region 为进程级 malloc 内存（不在任何 VM 的 GC 堆），
// VM 内仅持 T_SHARED 句柄（非移动、无 traverse）；Queue 为 Vyukov bounded MPMC 无锁环。

#include "thread_shared.h"
#include "thread_shared_internal.h"
#include "../nat_args.h"
#include "../pyl.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#if !defined(_WIN32_WINNT) || (_WIN32_WINNT < 0x0602)
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0602
#endif
#include <windows.h>
#elif defined(__linux__)
#include <linux/futex.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

namespace pyl {

namespace {

// 进程内等待节点（thread_shared 同步原语）：每 region 一个，仅进程内，不放进共享数据区。
// 配套 TsRegistry::parks 的 side map；statics 故意泄漏到进程结束。
struct TsWaitPark {
    std::mutex mu;
    std::condition_variable cv;
};

// ---------------- 进程级注册表与关闭标志 ----------------
struct TsRegistry {
    std::mutex mu;
    std::unordered_map<uint64_t, ThreadSharedRegion *> by_id;
    std::unordered_map<std::string, ThreadSharedRegion *> by_name;
    std::unordered_map<uint64_t, std::shared_ptr<TsWaitPark>> parks;
    uint64_t next_id = 1;
};

static TsRegistry &ts_reg() {
    // 故意泄漏到进程结束（避免静态析构顺序问题）；region 内存由 OS 回收。
    static TsRegistry *r = new TsRegistry();
    return *r;
}

static std::atomic<bool> g_shutdown{false};
static std::atomic<uint64_t> g_next_owner_token{1};

static inline uint64_t align_up64(uint64_t v, uint64_t a) { return (v + (a - 1)) & ~(a - 1); }

// ---------------- Queue 事件等待后端（同进程；代际字变化/显式唤醒） ----------------
// 注意：Windows 的 WaitOnAddress 仅保证同进程内有效；本模块也只做同进程多 VM 线程共享。
static inline void ts_cpu_pause() {
#if defined(_WIN32)
    YieldProcessor();
#elif defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__))
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("yield" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

#ifdef _WIN32
typedef BOOL(WINAPI *TsWaitOnAddressFn)(volatile VOID *, PVOID, SIZE_T, DWORD);
typedef VOID(WINAPI *TsWakeByAddressAllFn)(PVOID);
struct TsWinSyncApi {
    TsWaitOnAddressFn wait_on_address = nullptr;
    TsWakeByAddressAllFn wake_all = nullptr;
};
static const TsWinSyncApi &ts_win_sync_api() {
    static const TsWinSyncApi api = [] {
        TsWinSyncApi a;
        // MinGW 的 WaitOnAddress 在 api-ms-win-core-synch-l1-2-0 / kernelbase，无默认导入库；
        // 运行期解析（Win8+），旧系统缺失时退化为分片 sleep 轮询。
        HMODULE h = GetModuleHandleW(L"kernelbase.dll");
        if (!h)
            h = LoadLibraryW(L"api-ms-win-core-synch-l1-2-0.dll");
        if (h) {
            a.wait_on_address = (TsWaitOnAddressFn)(void *)GetProcAddress(h, "WaitOnAddress");
            a.wake_all = (TsWakeByAddressAllFn)(void *)GetProcAddress(h, "WakeByAddressAll");
        }
        return a;
    }();
    return api;
}
#endif

// 等待 *addr 偏离 expected（或超时/被显式唤醒）；返回后调用方必须重新检查队列状态。
// timeout_ms 总是有限值（等待循环按 <=25ms 分片，用于响应 shutdown/GC poll）。
static int ts_os_wait_u32(uint32_t *addr, uint32_t expected, uint32_t timeout_ms) {
#if defined(_WIN32)
    const TsWinSyncApi &api = ts_win_sync_api();
    if (api.wait_on_address) {
        if (api.wait_on_address((volatile VOID *)addr, &expected, sizeof(expected), timeout_ms))
            return 0;
        return -1;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
    return -1;
#elif defined(__linux__)
    struct timespec ts;
    ts.tv_sec = (time_t)(timeout_ms / 1000u);
    ts.tv_nsec = (long)(timeout_ms % 1000u) * 1000000L;
    long rc = syscall(SYS_futex, (int *)addr, FUTEX_WAIT_PRIVATE, (int)expected, &ts, nullptr, 0);
    return rc == 0 ? 0 : -1;
#else
    std::this_thread::sleep_for(std::chrono::milliseconds(timeout_ms));
    (void)addr;
    (void)expected;
    return -1;
#endif
}

static void ts_os_wake_u32_all(uint32_t *addr) {
#if defined(_WIN32)
    const TsWinSyncApi &api = ts_win_sync_api();
    if (api.wake_all)
        api.wake_all((PVOID)addr);
#elif defined(__linux__)
    syscall(SYS_futex, (int *)addr, FUTEX_WAKE_PRIVATE, 0x7fffffff, nullptr, nullptr, 0);
#else
    (void)addr;
#endif
}

// ---------------- region 分配 / 注册 / 释放 ----------------
static void ts_free_region(ThreadSharedRegion *r) {
    void *raw = r->raw_alloc;
    r->raw_alloc = nullptr;
    r->magic = 0;
    free(raw);
}

static std::shared_ptr<TsWaitPark> ts_get_park(ThreadSharedRegion *r) {
    TsRegistry &reg = ts_reg();
    std::shared_ptr<TsWaitPark> p;
    {
        std::lock_guard<std::mutex> lk(reg.mu);
        auto &slot = reg.parks[r->id];
        if (!slot)
            slot = std::make_shared<TsWaitPark>();
        p = slot;
    }
    return p;
}

// 调用方持 reg.mu：把 refs 已归零的 region 从注册表摘除，并把 condition→绑定 mutex 的引用递减。
// 真正 free 由调用方在锁外统一执行（dead 收集，最多 2 项：condition 及其绑定 mutex）。
static void ts_detach_dead_locked(TsRegistry &reg, ThreadSharedRegion *r,
                                  std::vector<ThreadSharedRegion *> &dead) {
    if (!r || r->magic != TS_REGION_MAGIC)
        return;
    uint64_t bound_mid = 0;
    if (r->kind == SHARED_KIND_CONDITION) {
        TsConditionCtrl *c = (TsConditionCtrl *)((uint8_t *)r + r->data_off);
        bound_mid = c->mutex_id;
    }
    auto it = reg.by_id.find(r->id);
    if (it != reg.by_id.end() && it->second == r)
        reg.by_id.erase(it);
    auto nit = reg.by_name.find(r->name);
    if (nit != reg.by_name.end() && nit->second == r)
        reg.by_name.erase(nit);
    reg.parks.erase(r->id);
    r->magic = 0;
    dead.push_back(r);
    if (bound_mid) {
        auto mit = reg.by_id.find(bound_mid);
        if (mit != reg.by_id.end()) {
            ThreadSharedRegion *m = mit->second;
            if (m && m->magic == TS_REGION_MAGIC && m->refs > 0) {
                m->refs--;
                if (m->refs == 0)
                    ts_detach_dead_locked(reg, m, dead);
            }
        }
    }
}

static ThreadSharedRegion *ts_alloc_region(VM &vm, uint32_t kind, uint32_t elem_size, uint32_t elem_count,
                                           uint32_t slot_size, uint32_t cap, uint32_t stride, uint64_t data_bytes,
                                           const char *name) {
    uint64_t data_off = align_up64((uint64_t)sizeof(ThreadSharedRegion), 64);
    if (data_bytes > 0xFFFFFFFFull || data_off + data_bytes > 0xFFFFFFFFull)
        pyl_error(vm, EXC_VALUE, "shared region too large (max 4 GiB)");
    uint64_t total = data_off + data_bytes;
    size_t raw_size = (size_t)total + 64;
    if (raw_size < (size_t)total)
        pyl_throw_oom(vm, raw_size);
    void *raw = malloc(raw_size);
    if (!raw)
        pyl_throw_oom(vm, raw_size);
    uintptr_t base = ((uintptr_t)raw + 63u) & ~(uintptr_t)63u;
    ThreadSharedRegion *r = (ThreadSharedRegion *)base;
    memset(r, 0, (size_t)total);
    r->raw_alloc = raw;
    r->magic = TS_REGION_MAGIC;
    r->kind = kind;
    r->elem_size = elem_size;
    r->elem_count = elem_count;
    r->slot_size = slot_size;
    r->cap = cap;
    r->stride = stride;
    r->data_off = data_off;
    r->data_bytes = data_bytes;
    r->tc = 'B';
    if (name && name[0]) {
        size_t nl = strlen(name);
        if (nl > 95)
            nl = 95;
        memcpy(r->name, name, nl);
        r->name[nl] = 0;
    }
    if (kind == SHARED_KIND_QUEUE) {
        // Vyukov 环初始 seq：槽 i 为 position i 的 FREE 态（4*i；见 ts_q_* 状态编码）
        uint8_t *ctrl = (uint8_t *)r + data_off;
        for (uint32_t i = 0; i < cap; i++) {
            uint8_t *slot = ctrl + TS_QUEUE_CTRL_BYTES + (uint64_t)i * stride;
            *(uint64_t *)slot = 4ull * (uint64_t)i;
        }
    }
    return r;
}

static void ts_register_region(VM &vm, ThreadSharedRegion *r, bool has_name, uint64_t bind_mutex_id = 0,
                               ThreadSharedRegion *bind_mutex = nullptr) {
    TsRegistry &reg = ts_reg();
    bool dup = false;
    {
        std::lock_guard<std::mutex> lk(reg.mu);
        if (has_name && reg.by_name.find(r->name) != reg.by_name.end()) {
            dup = true;
        } else {
            r->id = reg.next_id++;
            r->refs = has_name ? 2u : 1u; // 句柄 1 + 名字引用 1
            reg.by_id[r->id] = r;
            if (has_name)
                reg.by_name[r->name] = r;
            if (bind_mutex_id != 0 && bind_mutex != nullptr) {
                auto mit = reg.by_id.find(bind_mutex_id);
                if (mit != reg.by_id.end() && mit->second == bind_mutex && bind_mutex->magic == TS_REGION_MAGIC)
                    bind_mutex->refs++;
            }
        }
    }
    if (dup) {
        ts_free_region(r);
        pyl_error(vm, EXC_VALUE, "shared region name already exists");
    }
}

static void ts_handle_clear(SharedObj *s) {
    s->region = nullptr;
    s->data = nullptr;
    s->off = 0;
    s->len = 0;
    s->kind = 0;
    s->tc = 'B';
    s->flags = 0;
    s->pad = 0;
}

static void ts_handle_fill(SharedObj *s, ThreadSharedRegion *r) {
    s->region = r;
    s->data = (uint8_t *)r + r->data_off;
    s->off = r->data_off;
    s->kind = r->kind;
    s->tc = r->tc;
    s->len = r->kind == SHARED_KIND_QUEUE ? r->cap : r->elem_count;
}

// ---------------- 参数辅助 ----------------
#define TSARG(i) (vm.co->vs.slots[args_base + (i)])

static Value ts_get_kw(VM &vm, Handle<Dict> kw, const char *key) {
    if (!kw || kw->elive == 0)
        return VAL_UNDEF;
    Value out = VAL_UNDEF;
    if (dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, key), &out))
        return out;
    return VAL_UNDEF;
}

static void ts_apply_kw(VM &vm, Value *slot, Handle<Dict> kw, const char *key, const char *who) {
    Value kv = ts_get_kw(vm, kw, key);
    if (kv != VAL_UNDEF) {
        if (*slot != VAL_UNDEF)
            pyl_error(vm, EXC_TYPE, "%s() got multiple values for argument '%s'", who, key);
        *slot = kv;
    }
}

// 只接受一个关键字参数的调用点：未知键报 TypeError，不允许静默忽略
static void ts_apply_one_kw(VM &vm, Value *slot, Handle<Dict> kw, const char *key, const char *who) {
    if (kw && kw->elive) {
        size_t klen = strlen(key);
        for (uint32_t i = 0; i < kw->esize; i++) {
            Entry &e = kw->entries[i];
            if (!v_is_ptr(e.k) || v_ptr(e.k)->tt != T_STR)
                continue;
            Str *ks = (Str *)v_ptr(e.k);
            if (!(ks->len == klen && memcmp(ks->data, key, klen) == 0))
                pyl_error(vm, EXC_TYPE, "%s() got an unexpected keyword argument '%.*s'", who, (int)ks->len, ks->data);
        }
    }
    ts_apply_kw(vm, slot, kw, key, who);
}

static void ts_reject_other_kw(VM &vm, Handle<Dict> kw, const char *const *keys, size_t nkeys, const char *who) {
    if (!kw || !kw->elive)
        return;
    for (uint32_t i = 0; i < kw->esize; i++) {
        Entry &e = kw->entries[i];
        if (!v_is_ptr(e.k) || v_ptr(e.k)->tt != T_STR)
            continue;
        Str *ks = (Str *)v_ptr(e.k);
        bool ok = false;
        for (size_t j = 0; j < nkeys; j++) {
            size_t klen = strlen(keys[j]);
            if (ks->len == klen && memcmp(ks->data, keys[j], klen) == 0) {
                ok = true;
                break;
            }
        }
        if (!ok)
            pyl_error(vm, EXC_TYPE, "%s() got an unexpected keyword argument '%.*s'", who, (int)ks->len, ks->data);
    }
}

static bool ts_name_arg(VM &vm, Value v, char out[96], const char *who) {
    out[0] = 0;
    if (v == VAL_UNDEF || v == VAL_NONE)
        return false;
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "%s name must be str or None, not %s", who, pyl_type_name(vm, v));
    Str *s = (Str *)v_ptr(v);
    if (s->len > 95)
        pyl_error(vm, EXC_VALUE, "shared region name too long (max 95 bytes)");
    for (uint32_t i = 0; i < s->len; i++)
        if (s->data[i] == '\0')
            pyl_error(vm, EXC_VALUE, "shared region name must not contain NUL bytes");
    if (s->len)
        memcpy(out, s->data, s->len);
    out[s->len] = 0;
    return s->len > 0;
}

static Str *ts_need_str(VM &vm, Value v, const char *who) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "%s expects str, not %s", who, pyl_type_name(vm, v));
    return (Str *)v_ptr(v);
}

static void ts_bytes_arg(VM &vm, Value v, const uint8_t **p, uint32_t *n, const char *who) {
    if (!(v_is_ptr(v) && (v_ptr(v)->tt == T_BYTES || v_ptr(v)->tt == T_BYTEARRAY || v_ptr(v)->tt == T_MEMVIEW)))
        pyl_error(vm, EXC_TYPE, "%s expects bytes, bytearray or memoryview, not '%s'", who, pyl_type_name(vm, v));
    if (!pyl_buffer_view(vm, v, p, n))
        pyl_error(vm, EXC_TYPE, "%s expects a bytes-like object", who);
}

static bool ts_tc_ok(char c) {
    switch (c) {
    case 'b':
    case 'B':
    case 'h':
    case 'H':
    case 'i':
    case 'I':
    case 'l':
    case 'L':
    case 'q':
    case 'Q':
    case 'f':
    case 'd':
        return true;
    default:
        return false;
    }
}

// ---------------- Queue 无锁算法（Vyukov bounded MPMC） ----------------
// 槽 seq 编码（值 ×4，使 cap=1 时各状态仍严格小于下一轮 FREE）：
//   FREE(position p)       = 4p       生产者可占用
//   RESERVED(position p)   = 4p+1     reserve 已认领（尚未 commit/abort）
//   COMMITTING(position p) = 4p+2     commit/abort 正在写槽头并发布
//   READY(position p)      = 4p+3     已 commit/abort，消费者可认领；acquire 后保持此值直到 release
// release 置下一轮 FREE = 4(p+cap)（cap>=1 时 4p+3 < 4(p+cap) 恒成立）。
static inline uint64_t ts_seq_free(uint64_t pos) { return 4ull * pos; }
static inline uint64_t ts_seq_reserved(uint64_t pos) { return 4ull * pos + 1ull; }
static inline uint64_t ts_seq_committing(uint64_t pos) { return 4ull * pos + 2ull; }
static inline uint64_t ts_seq_ready(uint64_t pos) { return 4ull * pos + 3ull; }
static inline uint8_t *ts_q_enq_ptr(SharedObj *s) { return s->data + TS_QUEUE_ENQ_OFF; }
static inline uint8_t *ts_q_deq_ptr(SharedObj *s) { return s->data + TS_QUEUE_DEQ_OFF; }
static inline uint8_t *ts_q_slot(SharedObj *s, ThreadSharedRegion *r, uint64_t pos) {
    uint64_t idx = pos & (uint64_t)(r->cap - 1);
    return s->data + TS_QUEUE_CTRL_BYTES + idx * r->stride;
}
static inline uint8_t *ts_q_slot_data(uint8_t *slot) { return slot + TS_QUEUE_SLOT_HDR; }
static inline uint32_t *ts_q_push_seq_ptr(SharedObj *s) { return (uint32_t *)(s->data + TS_QUEUE_PUSH_SEQ_OFF); }
static inline uint32_t *ts_q_pop_seq_ptr(SharedObj *s) { return (uint32_t *)(s->data + TS_QUEUE_POP_SEQ_OFF); }
static inline uint32_t *ts_q_waiters_c_ptr(SharedObj *s) { return (uint32_t *)(s->data + TS_QUEUE_WAITERS_C_OFF); }
static inline uint32_t *ts_q_waiters_p_ptr(SharedObj *s) { return (uint32_t *)(s->data + TS_QUEUE_WAITERS_P_OFF); }

// 发布槽（含 abort tombstone）后唤醒等待“非空”的消费者。
// seq_cst 保证与等待者的“登记 waiter → 取代际快照 → 重检队列”形成总序，避免漏唤醒。
static void ts_q_notify_consumers(SharedObj *s) {
    uint32_t *seqp = ts_q_push_seq_ptr(s);
    std::atomic_ref<uint32_t> seq(*seqp);
    seq.fetch_add(1, std::memory_order_seq_cst);
    std::atomic_ref<uint32_t> waiters(*ts_q_waiters_c_ptr(s));
    if (waiters.load(std::memory_order_seq_cst) != 0)
        ts_os_wake_u32_all(seqp);
}

// 槽归还（release 或消费者跳过 tombstone）后唤醒等待空位的生产者。
static void ts_q_notify_producers(SharedObj *s) {
    uint32_t *seqp = ts_q_pop_seq_ptr(s);
    std::atomic_ref<uint32_t> seq(*seqp);
    seq.fetch_add(1, std::memory_order_seq_cst);
    std::atomic_ref<uint32_t> waiters(*ts_q_waiters_p_ptr(s));
    if (waiters.load(std::memory_order_seq_cst) != 0)
        ts_os_wake_u32_all(seqp);
}

// 0=reserved（pos 已推进 enq）；1=full
static int ts_q_reserve_try(SharedObj *s, ThreadSharedRegion *r, uint64_t *out_pos) {
    std::atomic_ref<uint64_t> enq(*reinterpret_cast<uint64_t *>(ts_q_enq_ptr(s)));
    uint64_t pos = enq.load(std::memory_order_relaxed);
    for (;;) {
        uint8_t *slot = ts_q_slot(s, r, pos);
        std::atomic_ref<uint64_t> seq(*reinterpret_cast<uint64_t *>(slot));
        uint64_t sv = seq.load(std::memory_order_acquire);
        if (sv == ts_seq_free(pos)) {
            if (enq.compare_exchange_weak(pos, pos + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                // enq 认领成功后立即置 RESERVED：没有预留态的 FREE 槽不可被 commit/abort 抢占（H19）。
                seq.store(ts_seq_reserved(pos), std::memory_order_release);
                *out_pos = pos;
                return 0;
            }
        } else if (sv < ts_seq_free(pos)) {
            return 1;
        } else {
            pos = enq.load(std::memory_order_relaxed);
        }
    }
}

// 0=claimed（msg 长度写 out_len；tombstone 已自动跳过）；1=empty
static int ts_q_acquire_try(SharedObj *s, ThreadSharedRegion *r, uint64_t *out_pos, uint32_t *out_len) {
    std::atomic_ref<uint64_t> deq(*reinterpret_cast<uint64_t *>(ts_q_deq_ptr(s)));
    uint64_t pos = deq.load(std::memory_order_relaxed);
    for (;;) {
        uint8_t *slot = ts_q_slot(s, r, pos);
        std::atomic_ref<uint64_t> seq(*reinterpret_cast<uint64_t *>(slot));
        uint64_t sv = seq.load(std::memory_order_acquire);
        if (sv == ts_seq_ready(pos)) {
            if (deq.compare_exchange_weak(pos, pos + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
                uint32_t fl = *reinterpret_cast<uint32_t *>(slot + 12);
                if (fl & TS_SLOT_FLAG_ABORTED) {
                    std::atomic_ref<uint64_t> seq_ab(*reinterpret_cast<uint64_t *>(slot));
                    uint64_t exp = ts_seq_ready(pos);
                    if (seq_ab.compare_exchange_strong(exp, ts_seq_free(pos + r->cap), std::memory_order_acq_rel))
                        ts_q_notify_producers(s); // 跳过 tombstone 也归还了一个槽位
                    pos = pos + 1;
                    continue;
                }
                uint32_t len = *reinterpret_cast<uint32_t *>(slot + 8);
                if (len > r->slot_size)
                    len = r->slot_size;
                *out_pos = pos;
                *out_len = len;
                return 0;
            }
        } else if (sv < ts_seq_ready(pos)) {
            return 1;
        } else {
            pos = deq.load(std::memory_order_relaxed);
        }
    }
}

static bool ts_q_commit_pos(SharedObj *s, ThreadSharedRegion *r, uint64_t pos, uint32_t len, bool aborted) {
    if (!aborted && len > r->slot_size)
        return false;
    uint8_t *slot = ts_q_slot(s, r, pos);
    std::atomic_ref<uint64_t> enq(*reinterpret_cast<uint64_t *>(ts_q_enq_ptr(s)));
    // 先校验 token 已被 reserve 推进 enq（对齐 ts_q_release_pos）；未预留的 token 不得触槽。
    if (enq.load(std::memory_order_acquire) <= pos)
        return false;
    std::atomic_ref<uint64_t> seq(*reinterpret_cast<uint64_t *>(slot));
    // 只允许 RESERVED -> COMMITTING：FREE/READY/陈旧代际 token 都失败，杜绝 commit 抢占。
    uint64_t exp = ts_seq_reserved(pos);
    if (!seq.compare_exchange_strong(exp, ts_seq_committing(pos), std::memory_order_acq_rel, std::memory_order_acquire))
        return false;
    *reinterpret_cast<uint32_t *>(slot + 8) = aborted ? 0u : len;
    *reinterpret_cast<uint32_t *>(slot + 12) = aborted ? TS_SLOT_FLAG_ABORTED : 0u;
    seq.store(ts_seq_ready(pos), std::memory_order_release);
    ts_q_notify_consumers(s); // 含 abort tombstone：消费者需醒来跳过并归还槽位
    return true;
}

static bool ts_q_release_pos(SharedObj *s, ThreadSharedRegion *r, uint64_t pos) {
    uint8_t *slot = ts_q_slot(s, r, pos);
    std::atomic_ref<uint64_t> seq(*reinterpret_cast<uint64_t *>(slot));
    uint64_t dq =
        std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(ts_q_deq_ptr(s))).load(std::memory_order_acquire);
    if (dq <= pos)
        return false; // 尚未被 acquire 认领
    // CAS READY -> FREE：重复/并发 release 同 token 只有一个能释放，避免第二次把已复用槽的新 seq 覆盖。
    uint64_t exp = ts_seq_ready(pos);
    bool ok = seq.compare_exchange_strong(exp, ts_seq_free(pos + r->cap), std::memory_order_acq_rel,
                                          std::memory_order_acquire);
    if (ok)
        ts_q_notify_producers(s);
    return ok;
}

struct TsSlotGuard {
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = nullptr;
    uint64_t pos = 0;
    int mode = 0; // 1=reserved(tx), 2=acquired(rx)
    TsSlotGuard() = default;
    TsSlotGuard(SharedObj *ss, ThreadSharedRegion *rr, uint64_t p, int m) : s(ss), r(rr), pos(p), mode(m) {}
    ~TsSlotGuard() {
        if (mode == 1)
            ts_q_commit_pos(s, r, pos, 0, true);
        else if (mode == 2)
            ts_q_release_pos(s, r, pos);
    }
    void disarm() { mode = 0; }
};

// ---------------- 超时 / 等待 ----------------
struct TsTimeout {
    bool infinite = true;
    std::chrono::steady_clock::time_point deadline{};
};

static TsTimeout ts_parse_timeout(VM &vm, Value v) {
    if (v == VAL_UNDEF || v == VAL_NONE)
        return TsTimeout{};
    double d;
    if (!v_as_double_chk(vm, v, &d))
        pyl_error(vm, EXC_TYPE, "timeout must be a number or None, not %s", pyl_type_name(vm, v));
    if (d != d)
        pyl_error(vm, EXC_VALUE, "timeout must not be NaN");
    if (d < 0)
        pyl_error(vm, EXC_VALUE, "timeout must be non-negative");
    if (d > 1e8)
        d = 1e8;
    int64_t us = (int64_t)(d * 1e6);
    return TsTimeout{false, std::chrono::steady_clock::now() + std::chrono::microseconds(us)};
}

// Queue 阻塞等待：首次尝试 + 极短 pause 自旋 + 事件代际字 OS 等待。
// try_once 返回 true 表示队列操作成功；失败时为纯探测，不产生副作用。
// 等待者登记/取代际快照/重检与发布侧 notify 均为 seq_cst 原子操作，保证不漏唤醒；
// OS 等待按 <=25ms 分片返回，用于检查 shutdown/deadline 并周期性 pyl_gc_poll。
template <class TryFn>
static void ts_q_wait(VM &vm, const TsTimeout &to, uint32_t *seqp, uint32_t *waitersp, TryFn try_once) {
    constexpr unsigned kSpinLimit = 64;
    constexpr uint32_t kSliceMs = 25;
    unsigned spins = 0;
    auto last_poll = std::chrono::steady_clock::now();
    for (;;) {
        if (try_once())
            return;
        if (g_shutdown.load(std::memory_order_acquire))
            pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
        auto now = std::chrono::steady_clock::now();
        if (!to.infinite && now >= to.deadline)
            pyl_error(vm, EXC_TIMEOUT, "thread_shared queue timeout");
        if (spins < kSpinLimit) {
            ts_cpu_pause();
            spins++;
            continue;
        }
        // 先登记 waiter 再取代际快照；发布侧更新槽后递增代际并读取 waiter 数，二者不会同时不可见。
        std::atomic_ref<uint32_t> seq(*seqp);
        std::atomic_ref<uint32_t> waiters(*waitersp);
        waiters.fetch_add(1, std::memory_order_seq_cst);
        uint32_t expected = seq.load(std::memory_order_seq_cst);
        if (try_once()) {
            waiters.fetch_sub(1, std::memory_order_release);
            return;
        }
        if (g_shutdown.load(std::memory_order_acquire)) {
            waiters.fetch_sub(1, std::memory_order_release);
            pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
        }
        now = std::chrono::steady_clock::now();
        if (!to.infinite && now >= to.deadline) {
            waiters.fetch_sub(1, std::memory_order_release);
            pyl_error(vm, EXC_TIMEOUT, "thread_shared queue timeout");
        }
        uint32_t slice_ms = kSliceMs;
        if (!to.infinite) {
            auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(to.deadline - now).count();
            if (rem_ms <= 0)
                slice_ms = 1;
            else if (rem_ms < (long long)slice_ms)
                slice_ms = (uint32_t)rem_ms;
        }
        ts_os_wait_u32(seqp, expected, slice_ms);
        waiters.fetch_sub(1, std::memory_order_release);
        auto after = std::chrono::steady_clock::now();
        if (after - last_poll >= std::chrono::milliseconds(kSliceMs)) {
            last_poll = after;
            // 无锁、无派生指针状态：可安全响应 GC/Ctrl+C（waiters 已归还）。
            pyl_gc_poll(vm);
        }
    }
}

// ---------------- 句柄解析 ----------------
static SharedObj *ts_self_obj_impl(VM &vm, uint32_t args_base, const char *who, uint32_t want_kind) {
    Value sv = vm.co->vs.slots[args_base];
    if (!(v_is_ptr(sv) && v_ptr(sv)->tt == T_SHARED))
        pyl_error(vm, EXC_TYPE, "%s requires a thread_shared Block", who);
    SharedObj *s = (SharedObj *)v_ptr(sv);
    if (want_kind != 0xFFFFFFFFu && s->kind != want_kind) {
        pyl_error(vm, EXC_TYPE, "%s requires a %s block, not %s", who, ts_kind_name(want_kind),
                  ts_kind_name(s->kind));
    }
    return s;
}
#define ts_self_obj(vm_, who_, kind_) ts_self_obj_impl((vm_), args_base, (who_), (kind_))

static bool ts_self_is_map(VM &vm, uint32_t args_base, int nargs) {
    if (nargs < 1)
        return false;
    Value sv = vm.co->vs.slots[args_base];
    return v_is_ptr(sv) && v_ptr(sv)->tt == T_SHARED && ((SharedObj *)v_ptr(sv))->kind == SHARED_KIND_MAP;
}

// SharedMap 数值辅助（定义见后；Buffer 同名方法按 self.kind 分派到此处）
static Value ts_map_num_load_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint32_t width, uint8_t kind,
                                  const char *who);
static Value ts_map_num_store_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint32_t width, uint8_t kind,
                                   const char *who);
static Value ts_map_num_add_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint32_t width, uint8_t kind,
                                 const char *who);
static Value m_ts_map_put(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);

static inline ThreadSharedRegion *ts_region_of(SharedObj *s) { return (ThreadSharedRegion *)s->region; }

template <class T> static inline T *ts_ctrl_of(ThreadSharedRegion *r) {
    return (T *)((uint8_t *)r + r->data_off);
}

// ---------------- 同步原语等待辅助（仅进程内线程级；见 docs/线程共享数据结构.md） ----------------
static inline bool ts_shared_sync_kind_ok(uint32_t kind) { return pyl_shared_kind_is_sync(kind); }

// 统一等待循环：调用方已持 park.mu 并持有 unique_lock；pred 在 park.mu 下执行（纯读取状态）。
// 返回 1=谓词成立（仍持锁），0=超时，-1=shutdown（仍持锁，调用方解锁后抛 RuntimeError）。
// 等待期间按 ~25ms 分片释放 park.mu 调用 pyl_gc_poll；不跨 poll 保留派生数据指针（状态在 region 稳定内存）。
template <class Pred>
static int ts_park_wait(VM &vm, TsWaitPark &park, std::unique_lock<std::mutex> &lk, const TsTimeout &to,
                        Pred pred, bool allow_poll = true) {
    for (;;) {
        if (pred())
            return 1;
        if (g_shutdown.load(std::memory_order_acquire))
            return -1;
        auto now = std::chrono::steady_clock::now();
        if (!to.infinite && now >= to.deadline)
            return 0;
        auto target = now + std::chrono::milliseconds(25);
        if (!to.infinite && to.deadline < target)
            target = to.deadline;
        park.cv.wait_until(lk, target, [&] {
            return pred() || g_shutdown.load(std::memory_order_acquire);
        });
        if (pred())
            return 1;
        if (g_shutdown.load(std::memory_order_acquire))
            return -1;
        now = std::chrono::steady_clock::now();
        if (!to.infinite && now >= to.deadline)
            return 0;
        // 分片到期且状态仍未满足：释放等待锁后响应 GC/Ctrl+C，再重新检查。
        lk.unlock();
        if (allow_poll)
            pyl_gc_poll(vm);
        lk.lock();
    }
}

static void ts_sync_acquire_args(VM &vm, uint32_t args_base, int nargs, const char *who, bool &blocking,
                                 TsTimeout &to) {
    blocking = true;
    to = TsTimeout{};
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "%s() takes at most 2 arguments (%d given)", who, nargs - 1);
    if (nargs >= 2) {
        Value bv = vm.co->vs.slots[args_base + 1];
        if (!v_is_bool(bv))
            pyl_error(vm, EXC_TYPE, "%s blocking must be bool", who);
        blocking = (bv == VAL_TRUE);
    }
    if (nargs >= 3) {
        Value tv = vm.co->vs.slots[args_base + 2];
        if (blocking)
            to = ts_parse_timeout(vm, tv);
    }
}

static TsTimeout ts_sync_timeout_arg(VM &vm, uint32_t args_base, int nargs, const char *who) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "%s() takes at most 1 argument (%d given)", who, nargs - 1);
    if (nargs >= 2) {
        Value tv = vm.co->vs.slots[args_base + 1];
        return ts_parse_timeout(vm, tv);
    }
    return TsTimeout{};
}

static void ts_sync_check_call(VM &vm, int nargs, const char *who, int max_args) {
    if (nargs > max_args + 1)
        pyl_error(vm, EXC_TYPE, "%s() takes at most %d argument%s (%d given)", who, max_args, max_args == 1 ? "" : "s",
                  nargs - 1);
}

// ---------------- 原生工厂 ----------------
static Value n_ts_create_buffer(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "create_buffer() missing required argument 'size'");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "create_buffer() takes at most 2 arguments (%d given)", nargs);
    Value szv = TSARG(0);
    Value nv = nargs >= 2 ? TSARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_buffer");
    int64_t sz = 0;
    if (!v_as_int64(vm, szv, &sz))
        pyl_error(vm, EXC_TYPE, "buffer size must be an integer");
    if (sz < 0 || (uint64_t)sz > 0xFFFFFFFFull)
        pyl_error(vm, EXC_VALUE, "invalid buffer size");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_buffer");
    SharedObj *s = (SharedObj *)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
    ts_handle_clear(s);
    ThreadSharedRegion *r =
        ts_alloc_region(vm, SHARED_KIND_BUFFER, 1, (uint32_t)sz, 0, 0, 0, (uint64_t)sz, has_name ? nm : nullptr);
    r->tc = 'B';
    ts_register_region(vm, r, has_name);
    ts_handle_fill(s, r);
    return v_ptrv(s);
}

static Value n_ts_create_array(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "create_array() missing required arguments");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "create_array() takes at most 3 arguments (%d given)", nargs);
    Str *tcs = ts_need_str(vm, TSARG(0), "create_array");
    if (tcs->len != 1 || !ts_tc_ok(tcs->data[0]))
        pyl_error(vm, EXC_VALUE, "bad typecode (must be b, B, h, H, i, I, l, L, q, Q, f or d)");
    char tc = tcs->data[0];
    int64_t count = 0;
    if (!v_as_int64(vm, TSARG(1), &count))
        pyl_error(vm, EXC_TYPE, "array count must be an integer");
    if (count < 0 || (uint64_t)count > 0xFFFFFFFFull)
        pyl_error(vm, EXC_VALUE, "invalid array count");
    Value nv = nargs >= 3 ? TSARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_array");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_array");
    uint32_t isz = mv_itemsize_of((uint8_t)tc);
    uint64_t data_bytes = (uint64_t)count * (uint64_t)isz;
    SharedObj *s = (SharedObj *)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
    ts_handle_clear(s);
    ThreadSharedRegion *r =
        ts_alloc_region(vm, SHARED_KIND_ARRAY, isz, (uint32_t)count, 0, 0, 0, data_bytes, has_name ? nm : nullptr);
    r->tc = (uint8_t)tc;
    ts_register_region(vm, r, has_name);
    ts_handle_fill(s, r);
    return v_ptrv(s);
}

static Value n_ts_create_queue(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "create_queue() missing required arguments");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "create_queue() takes at most 3 arguments (%d given)", nargs);
    int64_t req_cap = 0, slot_size = 0;
    if (!v_as_int64(vm, TSARG(0), &req_cap))
        pyl_error(vm, EXC_TYPE, "queue capacity must be an integer");
    if (!v_as_int64(vm, TSARG(1), &slot_size))
        pyl_error(vm, EXC_TYPE, "queue slot_size must be an integer");
    if (req_cap < 1 || req_cap > (1 << 20))
        pyl_error(vm, EXC_VALUE, "queue capacity must be in [1, 2^20]");
    uint32_t cap = 1;
    while ((int64_t)cap < req_cap)
        cap <<= 1;
    if (slot_size < 8 || slot_size > 0x3FFFFFFFll)
        pyl_error(vm, EXC_VALUE, "queue slot_size must be >= 8");
    uint32_t slot_sz = (uint32_t)slot_size;
    uint64_t stride64 = align_up64((uint64_t)TS_QUEUE_SLOT_HDR + slot_sz, 64);
    if (stride64 > 0xFFFFFFFFull)
        pyl_error(vm, EXC_VALUE, "queue slot_size too large");
    uint32_t stride = (uint32_t)stride64;
    uint64_t data_bytes = (uint64_t)TS_QUEUE_CTRL_BYTES + (uint64_t)cap * stride64;
    Value nv = nargs >= 3 ? TSARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_queue");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_queue");
    SharedObj *s = (SharedObj *)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
    ts_handle_clear(s);
    ThreadSharedRegion *r =
        ts_alloc_region(vm, SHARED_KIND_QUEUE, 1, 0, slot_sz, cap, stride, data_bytes, has_name ? nm : nullptr);
    r->tc = 'B';
    ts_register_region(vm, r, has_name);
    ts_handle_fill(s, r);
    return v_ptrv(s);
}

static Value n_ts_create_map(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "create_map() missing required arguments");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "create_map() takes at most 3 arguments (%d given)", nargs);
    int64_t req_buckets = 0, arena_size = 0;
    if (!v_as_int64(vm, TSARG(0), &req_buckets))
        pyl_error(vm, EXC_TYPE, "map capacity must be an integer");
    if (!v_as_int64(vm, TSARG(1), &arena_size))
        pyl_error(vm, EXC_TYPE, "map arena_size must be an integer");
    if (req_buckets < 1 || req_buckets > (1 << 20))
        pyl_error(vm, EXC_VALUE, "map capacity must be in [1, 2^20]");
    uint32_t bucket_cap = 1;
    while ((int64_t)bucket_cap < req_buckets)
        bucket_cap <<= 1;
    if (arena_size < 64 || arena_size > 0x7FFFFFFFll)
        pyl_error(vm, EXC_VALUE, "map arena_size must be in [64, 2^31-1]");
    uint64_t arena_off = align_up64((uint64_t)TS_MAP_BUCKETS_OFF + (uint64_t)bucket_cap * TS_MAP_BUCKET_SIZE, 64);
    uint64_t data_bytes = arena_off + (uint64_t)arena_size;
    Value nv = nargs >= 3 ? TSARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_map");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_map");
    SharedObj *s = (SharedObj *)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
    ts_handle_clear(s);
    ThreadSharedRegion *r =
        ts_alloc_region(vm, SHARED_KIND_MAP, 1, bucket_cap, 0, 0, 0, data_bytes, has_name ? nm : nullptr);
    r->tc = 'B';
    uint8_t *base = (uint8_t *)r + r->data_off;
    *(uint64_t *)(base + TS_MAP_BUMP_OFF) = arena_off; // 初始 bump=arena 起点
    ts_register_region(vm, r, has_name);
    ts_handle_fill(s, r);
    return v_ptrv(s);
}

static ThreadSharedRegion *ts_sync_alloc_begin(VM &vm, uint32_t kind, bool has_name, const char *nm, SharedObj **out_s) {
    SharedObj *s = (SharedObj *)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
    ts_handle_clear(s);
    ThreadSharedRegion *r =
        ts_alloc_region(vm, kind, 1, 0, 0, 0, 0, (uint64_t)TS_SYNC_CTRL_BYTES, has_name ? nm : nullptr);
    r->tc = 'B';
    *out_s = s;
    return r;
}

static Value ts_sync_alloc_finish(VM &vm, SharedObj *s, ThreadSharedRegion *r, bool has_name,
                                    uint64_t bind_mutex_id = 0, ThreadSharedRegion *bind_mutex = nullptr) {
    ts_register_region(vm, r, has_name, bind_mutex_id, bind_mutex);
    ts_handle_fill(s, r);
    return v_ptrv(s);
}

static Value n_ts_create_mutex(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "create_mutex() takes at most 1 argument (%d given)", nargs);
    Value nv = nargs >= 1 ? TSARG(0) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_mutex");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_mutex");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_MUTEX, has_name, nm, &s);
    TsMutexCtrl *c = ts_ctrl_of<TsMutexCtrl>(r);
    c->state = 0;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

static Value n_ts_create_recursive_mutex(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "create_recursive_mutex() takes at most 1 argument (%d given)", nargs);
    Value nv = nargs >= 1 ? TSARG(0) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_recursive_mutex");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_recursive_mutex");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_RECURSIVE_MUTEX, has_name, nm, &s);
    TsRecursiveMutexCtrl *c = ts_ctrl_of<TsRecursiveMutexCtrl>(r);
    c->state = 0;
    c->depth = 0;
    c->owner_token = 0;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

static Value n_ts_create_rwlock(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "create_rwlock() takes at most 1 argument (%d given)", nargs);
    Value nv = nargs >= 1 ? TSARG(0) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_rwlock");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_rwlock");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_RWLOCK, has_name, nm, &s);
    TsRwLockCtrl *c = ts_ctrl_of<TsRwLockCtrl>(r);
    c->state = 0;
    c->reader_count = 0;
    c->waiting_writers = 0;
    c->writer_owner = 0;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

static Value n_ts_create_spinlock(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "create_spinlock() takes at most 1 argument (%d given)", nargs);
    Value nv = nargs >= 1 ? TSARG(0) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_spinlock");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_spinlock");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_SPINLOCK, has_name, nm, &s);
    TsSpinLockCtrl *c = ts_ctrl_of<TsSpinLockCtrl>(r);
    c->state = 0;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

static Value n_ts_create_semaphore(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "create_semaphore() takes at most 3 arguments (%d given)", nargs);
    int64_t value = 1;
    if (nargs >= 1) {
        if (!v_as_int64(vm, TSARG(0), &value))
            pyl_error(vm, EXC_TYPE, "semaphore value must be an integer");
        if (value < 0)
            pyl_error(vm, EXC_VALUE, "semaphore value must be >= 0");
    }
    int64_t maxv = 0;
    if (nargs >= 2) {
        Value mv = TSARG(1);
        if (mv != VAL_NONE && mv != VAL_UNDEF) {
            if (!v_as_int64(vm, mv, &maxv))
                pyl_error(vm, EXC_TYPE, "semaphore max_value must be an integer or None");
            if (maxv <= 0 || maxv < value)
                pyl_error(vm, EXC_VALUE, "semaphore max_value must be >= value and > 0");
        }
    }
    Value nv = nargs >= 3 ? TSARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_semaphore");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_semaphore");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_SEMAPHORE, has_name, nm, &s);
    TsSemaphoreCtrl *c = ts_ctrl_of<TsSemaphoreCtrl>(r);
    c->count = (uint64_t)value;
    c->max_value = (uint64_t)maxv;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

static Value n_ts_create_event(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "create_event() takes at most 2 arguments (%d given)", nargs);
    bool manual = true;
    if (nargs >= 1) {
        Value mv = TSARG(0);
        if (!v_is_bool(mv))
            pyl_error(vm, EXC_TYPE, "event manual must be bool");
        manual = (mv == VAL_TRUE);
    }
    Value nv = nargs >= 2 ? TSARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_event");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_event");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r =
        ts_sync_alloc_begin(vm, manual ? SHARED_KIND_EVENT_MANUAL : SHARED_KIND_EVENT_AUTO, has_name, nm, &s);
    TsEventCtrl *c = ts_ctrl_of<TsEventCtrl>(r);
    c->set = 0;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

static Value n_ts_create_condition(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "create_condition() missing required argument 'lock'");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "create_condition() takes at most 2 arguments (%d given)", nargs);
    Value lv = TSARG(0);
    if (!(v_is_ptr(lv) && v_ptr(lv)->tt == T_SHARED))
        pyl_error(vm, EXC_TYPE, "condition lock must be a thread_shared Mutex or RecursiveMutex");
    SharedObj *ls = (SharedObj *)v_ptr(lv);
    if (ls->kind != SHARED_KIND_MUTEX && ls->kind != SHARED_KIND_RECURSIVE_MUTEX)
        pyl_error(vm, EXC_TYPE, "condition lock must be a Mutex or RecursiveMutex, not %s", ts_kind_name(ls->kind));
    ThreadSharedRegion *mr = ts_region_of(ls);
    uint64_t mid = mr->id;
    Value nv = nargs >= 2 ? TSARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_condition");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_condition");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_CONDITION, has_name, nm, &s);
    TsConditionCtrl *c = ts_ctrl_of<TsConditionCtrl>(r);
    c->seq = 0;
    c->mutex_id = mid;
    // condition 额外持有绑定 mutex 的 region 引用：与注册同锁原子递增，避免并发销毁竞态
    return ts_sync_alloc_finish(vm, s, r, has_name, mid, mr);
}

static Value n_ts_create_barrier(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "create_barrier() missing required argument 'parties'");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "create_barrier() takes at most 2 arguments (%d given)", nargs);
    int64_t parties = 0;
    if (!v_as_int64(vm, TSARG(0), &parties))
        pyl_error(vm, EXC_TYPE, "barrier parties must be an integer");
    if (parties < 1 || parties > 0x3FFFFFFFll)
        pyl_error(vm, EXC_VALUE, "barrier parties must be in [1, 2^30)");
    Value nv = nargs >= 2 ? TSARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_barrier");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_barrier");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_BARRIER, has_name, nm, &s);
    TsBarrierCtrl *c = ts_ctrl_of<TsBarrierCtrl>(r);
    c->parties = (uint32_t)parties;
    c->arrived = 0;
    c->generation = 0;
    c->waiting = 0;
    c->broken = 0;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

static Value n_ts_create_latch(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs < 1)
        pyl_error(vm, EXC_TYPE, "create_latch() missing required argument 'count'");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "create_latch() takes at most 2 arguments (%d given)", nargs);
    int64_t count = 0;
    if (!v_as_int64(vm, TSARG(0), &count))
        pyl_error(vm, EXC_TYPE, "latch count must be an integer");
    if (count < 0 || count > 0xFFFFFFFFll)
        pyl_error(vm, EXC_VALUE, "latch count must be in [0, 2^32-1]");
    Value nv = nargs >= 2 ? TSARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_latch");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_latch");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_LATCH, has_name, nm, &s);
    TsLatchCtrl *c = ts_ctrl_of<TsLatchCtrl>(r);
    c->remaining = (uint32_t)count;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

static Value n_ts_create_counter(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "create_counter() takes at most 2 arguments (%d given)", nargs);
    int64_t value = 0;
    if (nargs >= 1) {
        Value vv = TSARG(0);
        if (vv != VAL_NONE && vv != VAL_UNDEF) {
            if (!v_as_int64(vm, vv, &value))
                pyl_error(vm, EXC_TYPE, "counter value must be an integer");
        }
    }
    Value nv = nargs >= 2 ? TSARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &nv, kw, "name", "create_counter");
    char nm[96];
    bool has_name = ts_name_arg(vm, nv, nm, "create_counter");
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = ts_sync_alloc_begin(vm, SHARED_KIND_COUNTER, has_name, nm, &s);
    TsCounterCtrl *c = ts_ctrl_of<TsCounterCtrl>(r);
    c->value = value;
    return ts_sync_alloc_finish(vm, s, r, has_name);
}

static Value n_ts_open(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "open() takes exactly 1 argument");
    Str *ns = ts_need_str(vm, TSARG(0), "open");
    if (ns->len > 95)
        pyl_error(vm, EXC_VALUE, "shared region name too long (max 95 bytes)");
    SharedObj *s = (SharedObj *)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
    ts_handle_clear(s);
    ThreadSharedRegion *r = nullptr;
    {
        TsRegistry &reg = ts_reg();
        std::lock_guard<std::mutex> lk(reg.mu);
        auto it = reg.by_name.find(std::string(ns->data, ns->len));
        if (it != reg.by_name.end()) {
            r = it->second;
            if (r && r->magic == TS_REGION_MAGIC)
                r->refs++;
            else
                r = nullptr;
        }
    }
    if (!r)
        pyl_error(vm, EXC_VALUE, "unknown shared region name");
    ts_handle_fill(s, r);
    return v_ptrv(s);
}

static Value n_ts_attach(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "attach() takes exactly 1 argument");
    int64_t id = 0;
    if (!v_as_int64(vm, TSARG(0), &id))
        pyl_error(vm, EXC_TYPE, "attach() id must be an integer");
    if (id <= 0)
        pyl_error(vm, EXC_VALUE, "unknown shared region id");
    SharedObj *s = (SharedObj *)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
    ts_handle_clear(s);
    ThreadSharedRegion *r = nullptr;
    {
        TsRegistry &reg = ts_reg();
        std::lock_guard<std::mutex> lk(reg.mu);
        auto it = reg.by_id.find((uint64_t)id);
        if (it != reg.by_id.end()) {
            r = it->second;
            if (r && r->magic == TS_REGION_MAGIC)
                r->refs++;
            else
                r = nullptr;
        }
    }
    if (!r)
        pyl_error(vm, EXC_VALUE, "unknown shared region id");
    ts_handle_fill(s, r);
    return v_ptrv(s);
}

static Value n_ts_region_id(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "region_id() takes exactly 1 argument");
    Value bv = TSARG(0);
    if (!(v_is_ptr(bv) && v_ptr(bv)->tt == T_SHARED))
        pyl_error(vm, EXC_TYPE, "region_id() expects a Block");
    SharedObj *s = (SharedObj *)v_ptr(bv);
    ThreadSharedRegion *r = ts_region_of(s);
    if (!r)
        pyl_error(vm, EXC_VALUE, "invalid shared region handle");
    return pyl_int(vm, (int64_t)r->id);
}

static Value n_ts_unlink(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs != 1)
        pyl_error(vm, EXC_TYPE, "unlink() takes exactly 1 argument");
    Str *ns = ts_need_str(vm, TSARG(0), "unlink");
    if (ns->len > 95)
        pyl_error(vm, EXC_VALUE, "shared region name too long (max 95 bytes)");
    std::vector<ThreadSharedRegion *> dead;
    bool not_found = false;
    {
        TsRegistry &reg = ts_reg();
        std::lock_guard<std::mutex> lk(reg.mu);
        auto it = reg.by_name.find(std::string(ns->data, ns->len));
        if (it == reg.by_name.end()) {
            // 不得在持锁期间 pyl_error：异常构造/终结器可能重入共享区 API 造成自死锁（M5）
            not_found = true;
        } else {
            ThreadSharedRegion *r = it->second;
            reg.by_name.erase(it);
            if (r) {
                if (r->magic == TS_REGION_MAGIC && r->refs > 0) {
                    r->refs--;
                    if (r->refs == 0)
                        ts_detach_dead_locked(reg, r, dead);
                }
            }
        }
    }
    if (not_found)
        pyl_error(vm, EXC_VALUE, "unknown shared region name");
    for (ThreadSharedRegion *d : dead)
        ts_free_region(d);
    return VAL_NONE;
}

static Value n_ts_stats(VM &vm, uint32_t, int nargs, Handle<Dict>) {
    if (nargs != 0)
        pyl_error(vm, EXC_TYPE, "stats() takes no arguments");
    struct KindAgg {
        uint32_t count = 0;
        uint64_t allocated = 0;
        uint64_t data = 0;
    };
    KindAgg kinds[SHARED_KIND_COUNTER + 1];
    uint32_t regions = 0, named = 0;
    uint64_t total_alloc = 0, total_data = 0;
    {
        TsRegistry &reg = ts_reg();
        std::lock_guard<std::mutex> lk(reg.mu);
        named = (uint32_t)reg.by_name.size();
        for (const auto &kv : reg.by_id) {
            ThreadSharedRegion *r = kv.second;
            if (!r || r->magic != TS_REGION_MAGIC)
                continue;
            ++regions;
            // 与 ts_alloc_region 的请求量一致：region 头（data_off）+ 数据区 + 对齐余量 64B。
            const uint64_t alloc_bytes = r->data_off + r->data_bytes + 64u;
            total_alloc += alloc_bytes;
            total_data += r->data_bytes;
            if (r->kind <= SHARED_KIND_COUNTER) {
                KindAgg &ka = kinds[r->kind];
                ++ka.count;
                ka.allocated += alloc_bytes;
                ka.data += r->data_bytes;
            }
        }
    }
    Dict *d = pyl_new_dict(vm);
    Root<Dict> rd(vm, d);
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "regions"), pyl_int(vm, (int64_t)regions));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "named"), pyl_int(vm, (int64_t)named));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "allocated_bytes"),
                 pyl_int(vm, (int64_t)total_alloc));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "data_bytes"), pyl_int(vm, (int64_t)total_data));
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "overhead_bytes"),
                 pyl_int(vm, (int64_t)(total_alloc - total_data)));
    Dict *by_kind = pyl_new_dict(vm);
    Root<Dict> rk(vm, by_kind);
    for (uint32_t k = 0; k <= SHARED_KIND_COUNTER; ++k) {
        const KindAgg &ka = kinds[k];
        if (!ka.count)
            continue;
        Dict *e = pyl_new_dict(vm);
        Root<Dict> re(vm, e);
        dict_set_str(vm, ::pyl::root_arg(vm, e), pyl_str_c(vm, "count"), pyl_int(vm, (int64_t)ka.count));
        dict_set_str(vm, ::pyl::root_arg(vm, e), pyl_str_c(vm, "allocated_bytes"),
                     pyl_int(vm, (int64_t)ka.allocated));
        dict_set_str(vm, ::pyl::root_arg(vm, e), pyl_str_c(vm, "data_bytes"),
                     pyl_int(vm, (int64_t)ka.data));
        dict_set_str(vm, ::pyl::root_arg(vm, by_kind), pyl_str_c(vm, ts_kind_name(k)), v_ptrv(e));
    }
    dict_set_str(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "by_kind"), v_ptrv(by_kind));
    return v_ptrv(d);
}

// ---------------- Buffer/Array/Queue 方法 ----------------
static Value m_ts_view(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    const char *who = "view";
    if (nargs > 4)
        pyl_error(vm, EXC_TYPE, "view() takes at most 3 arguments (%d given)", nargs - 1);
    Value ov = VAL_UNDEF, lv = VAL_UNDEF, rv = VAL_UNDEF;
    if (nargs >= 2)
        ov = ARG(1);
    if (nargs >= 3)
        lv = ARG(2);
    if (nargs >= 4)
        rv = ARG(3);
    static const char *const view_keys[] = {"offset", "length", "readonly"};
    ts_reject_other_kw(vm, kw, view_keys, 3, who);
    ts_apply_kw(vm, &ov, kw, "offset", who);
    ts_apply_kw(vm, &lv, kw, "length", who);
    ts_apply_kw(vm, &rv, kw, "readonly", who);
    SharedObj *s = ts_self_obj(vm, who, 0xFFFFFFFFu);
    if (s->kind != SHARED_KIND_BUFFER && s->kind != SHARED_KIND_ARRAY)
        pyl_error(vm, EXC_TYPE, "view() is only supported on Buffer/Array blocks");
    int64_t off = 0;
    if (ov != VAL_UNDEF && ov != VAL_NONE) {
        if (!v_as_int64(vm, ov, &off))
            pyl_error(vm, EXC_TYPE, "view offset must be an integer");
    }
    if (off < 0 || (uint64_t)off > s->len)
        pyl_error(vm, EXC_VALUE, "view offset out of range");
    int64_t len = (int64_t)s->len - off;
    if (lv != VAL_UNDEF && lv != VAL_NONE) {
        if (!v_as_int64(vm, lv, &len))
            pyl_error(vm, EXC_TYPE, "view length must be an integer");
        if (len < 0 || (uint64_t)len > (uint64_t)s->len - (uint64_t)off)
            pyl_error(vm, EXC_VALUE, "view length out of range");
    }
    bool ro = false;
    if (rv != VAL_UNDEF)
        ro = pyl_truthy(vm, rv);
    return pyl_new_shared_view(vm, MSELF, (uint32_t)off, (uint32_t)len, 1, ro ? 1 : 0);
}

static Value m_ts_read(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "read");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "read() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "read", SHARED_KIND_BUFFER);
    int64_t off = 0, len = 0;
    if (!v_as_int64(vm, ARG(1), &off) || !v_as_int64(vm, ARG(2), &len))
        pyl_error(vm, EXC_TYPE, "read offset/length must be integers");
    if (off < 0 || len < 0 || (uint64_t)off > s->len || (uint64_t)len > (uint64_t)s->len - (uint64_t)off)
        pyl_error(vm, EXC_VALUE, "read range out of bounds");
    return v_ptrv(pyl_new_bytes(vm, s->data + off, (uint32_t)len));
}

static Value m_ts_write(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "write");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "write() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "write", SHARED_KIND_BUFFER);
    int64_t off = 0;
    if (!v_as_int64(vm, ARG(1), &off))
        pyl_error(vm, EXC_TYPE, "write offset must be an integer");
    const uint8_t *p = nullptr;
    uint32_t n = 0;
    ts_bytes_arg(vm, ARG(2), &p, &n, "write");
    if (off < 0 || (uint64_t)off > s->len || (uint64_t)n > (uint64_t)s->len - (uint64_t)off)
        pyl_error(vm, EXC_VALUE, "write range out of bounds");
    if (n)
        memmove(s->data + off, p, n);
    return VAL_NONE;
}

static Value m_ts_fill(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "fill");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "fill() takes 1 argument (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "fill", SHARED_KIND_BUFFER);
    int64_t val = 0;
    if (!v_as_int64(vm, ARG(1), &val))
        pyl_error(vm, EXC_TYPE, "fill value must be an integer");
    if (val < 0 || val > 255)
        pyl_error(vm, EXC_VALUE, "byte must be in range(0, 256)");
    if (s->len)
        memset(s->data, (int)val, s->len);
    return VAL_NONE;
}

static uint8_t *ts_buf_ptr(VM &vm, SharedObj *s, Value offv, uint32_t width, uint32_t align, const char *who) {
    int64_t off = 0;
    if (!v_as_int64(vm, offv, &off))
        pyl_error(vm, EXC_TYPE, "%s offset must be an integer, not %s", who, pyl_type_name(vm, offv));
    if (off < 0 || (uint64_t)off + width > s->len)
        pyl_error(vm, EXC_VALUE, "%s offset out of range", who);
    if (align > 1 && ((uint64_t)off & (uint64_t)(align - 1)) != 0)
        pyl_error(vm, EXC_VALUE, "%s offset must be %u-byte aligned", who, align);
    return s->data + off;
}

static Value m_ts_load_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return ts_map_num_load_impl(vm, args_base, nargs, kw, 8, 0, "load_i64");
    MNEED(1, "load_i64");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "load_i64() takes 1 argument (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "load_i64", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "load_i64");
    int64_t v = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p)).load(std::memory_order_seq_cst);
    return pyl_int(vm, v);
}

static Value m_ts_load_i32(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return ts_map_num_load_impl(vm, args_base, nargs, kw, 4, 0, "load_i32");
    MNEED(1, "load_i32");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "load_i32() takes 1 argument (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "load_i32", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 4, 4, "load_i32");
    int32_t v = std::atomic_ref<int32_t>(*reinterpret_cast<int32_t *>(p)).load(std::memory_order_seq_cst);
    return pyl_int(vm, (int64_t)v);
}

static Value m_ts_load_f64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return ts_map_num_load_impl(vm, args_base, nargs, kw, 8, 2, "load_f64");
    MNEED(1, "load_f64");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "load_f64() takes 1 argument (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "load_f64", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "load_f64");
    uint64_t bits = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p)).load(std::memory_order_seq_cst);
    double d;
    memcpy(&d, &bits, 8);
    return pyl_float(vm, d);
}

static Value m_ts_store_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return ts_map_num_store_impl(vm, args_base, nargs, kw, 8, 0, "store_i64");
    MNEED(2, "store_i64");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "store_i64() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "store_i64", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "store_i64");
    int64_t v = 0;
    if (!v_as_int64(vm, ARG(2), &v))
        pyl_error(vm, EXC_TYPE, "store_i64 value must be an integer");
    std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p)).store(v, std::memory_order_seq_cst);
    return VAL_NONE;
}

static Value m_ts_store_i32(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return ts_map_num_store_impl(vm, args_base, nargs, kw, 4, 0, "store_i32");
    MNEED(2, "store_i32");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "store_i32() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "store_i32", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 4, 4, "store_i32");
    int64_t v = 0;
    if (!v_as_int64(vm, ARG(2), &v))
        pyl_error(vm, EXC_TYPE, "store_i32 value must be an integer");
    if (v < INT32_MIN || v > INT32_MAX)
        pyl_error(vm, EXC_VALUE, "store_i32 value out of range");
    std::atomic_ref<int32_t>(*reinterpret_cast<int32_t *>(p)).store((int32_t)v, std::memory_order_seq_cst);
    return VAL_NONE;
}

static Value m_ts_store_f64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return ts_map_num_store_impl(vm, args_base, nargs, kw, 8, 2, "store_f64");
    MNEED(2, "store_f64");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "store_f64() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "store_f64", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "store_f64");
    double d = 0;
    if (!v_as_double_chk(vm, ARG(2), &d))
        pyl_error(vm, EXC_TYPE, "store_f64 value must be a real number");
    uint64_t bits;
    memcpy(&bits, &d, 8);
    std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p)).store(bits, std::memory_order_seq_cst);
    return VAL_NONE;
}

static Value m_ts_add_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return ts_map_num_add_impl(vm, args_base, nargs, kw, 8, 0, "add_i64");
    MNEED(2, "add_i64");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "add_i64() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "add_i64", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "add_i64");
    int64_t delta = 0;
    if (!v_as_int64(vm, ARG(2), &delta))
        pyl_error(vm, EXC_TYPE, "add_i64 delta must be an integer");
    int64_t old = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p)).fetch_add(delta, std::memory_order_seq_cst);
    return pyl_int(vm, old);
}

static Value m_ts_cas_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(3, "cas_i64");
    if (nargs > 4)
        pyl_error(vm, EXC_TYPE, "cas_i64() takes 3 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "cas_i64", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "cas_i64");
    int64_t oldv = 0, newv = 0;
    if (!v_as_int64(vm, ARG(2), &oldv) || !v_as_int64(vm, ARG(3), &newv))
        pyl_error(vm, EXC_TYPE, "cas_i64 values must be integers");
    int64_t expected = oldv;
    bool ok = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p))
                  .compare_exchange_strong(expected, newv, std::memory_order_seq_cst);
    return ok ? VAL_TRUE : VAL_FALSE;
}

static Value m_ts_exchange_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "exchange_i64");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "exchange_i64() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "exchange_i64", SHARED_KIND_BUFFER);
    uint8_t *p = ts_buf_ptr(vm, s, ARG(1), 8, 8, "exchange_i64");
    int64_t val = 0;
    if (!v_as_int64(vm, ARG(2), &val))
        pyl_error(vm, EXC_TYPE, "exchange_i64 value must be an integer");
    int64_t old = std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p)).exchange(val, std::memory_order_seq_cst);
    return pyl_int(vm, old);
}

// ---------------- Array 方法 ----------------
static int64_t ts_arr_index(VM &vm, SharedObj *s, Value v, const char *who) {
    int64_t idx = 0;
    if (!v_as_int64(vm, v, &idx))
        pyl_error(vm, EXC_TYPE, "%s index must be an integer, not %s", who, pyl_type_name(vm, v));
    if (idx < 0)
        idx += s->len;
    if (idx < 0 || idx >= (int64_t)s->len)
        pyl_error(vm, EXC_INDEX, "%s index out of range", who);
    return idx;
}

static Value m_ts_arr_load(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "load");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "load() takes 1 argument (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "load", SHARED_KIND_ARRAY);
    int64_t idx = ts_arr_index(vm, s, ARG(1), "load");
    uint8_t *p = s->data + (size_t)idx * mv_itemsize_of(s->tc);
    switch (s->tc) {
    case 'b':
        return pyl_int(
            vm, (int64_t)std::atomic_ref<int8_t>(*reinterpret_cast<int8_t *>(p)).load(std::memory_order_seq_cst));
    case 'B':
        return pyl_int(
            vm, (int64_t)std::atomic_ref<uint8_t>(*reinterpret_cast<uint8_t *>(p)).load(std::memory_order_seq_cst));
    case 'h':
        return pyl_int(
            vm, (int64_t)std::atomic_ref<int16_t>(*reinterpret_cast<int16_t *>(p)).load(std::memory_order_seq_cst));
    case 'H':
        return pyl_int(
            vm, (int64_t)std::atomic_ref<uint16_t>(*reinterpret_cast<uint16_t *>(p)).load(std::memory_order_seq_cst));
    case 'i':
    case 'l':
        return pyl_int(
            vm, (int64_t)std::atomic_ref<int32_t>(*reinterpret_cast<int32_t *>(p)).load(std::memory_order_seq_cst));
    case 'I':
    case 'L':
        return pyl_int(
            vm, (int64_t)std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t *>(p)).load(std::memory_order_seq_cst));
    case 'q':
        return pyl_int(vm, std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p)).load(std::memory_order_seq_cst));
    case 'Q': {
        uint64_t u = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p)).load(std::memory_order_seq_cst);
        return u <= (uint64_t)INT64_MAX ? pyl_int(vm, (int64_t)u) : v_ptrv(bi_from_u64(vm, u));
    }
    case 'f': {
        uint32_t bits = std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t *>(p)).load(std::memory_order_seq_cst);
        float f;
        memcpy(&f, &bits, 4);
        return pyl_float(vm, (double)f);
    }
    case 'd': {
        uint64_t bits = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p)).load(std::memory_order_seq_cst);
        double d;
        memcpy(&d, &bits, 8);
        return pyl_float(vm, d);
    }
    default:
        pyl_error(vm, EXC_NOT_IMPL, "unsupported array typecode");
    }
}

static Value m_ts_arr_store(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "store");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "store() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "store", SHARED_KIND_ARRAY);
    int64_t idx = ts_arr_index(vm, s, ARG(1), "store");
    uint8_t isz = mv_itemsize_of(s->tc);
    uint8_t *p = s->data + (size_t)idx * isz;
    alignas(8) uint8_t tmp[8] = {0};
    mv_pack_one(vm, tmp, s->tc, isz, ARG(2));
    switch (s->tc) {
    case 'b': {
        int8_t x;
        memcpy(&x, tmp, 1);
        std::atomic_ref<int8_t>(*reinterpret_cast<int8_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'B': {
        uint8_t x;
        memcpy(&x, tmp, 1);
        std::atomic_ref<uint8_t>(*reinterpret_cast<uint8_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'h': {
        int16_t x;
        memcpy(&x, tmp, 2);
        std::atomic_ref<int16_t>(*reinterpret_cast<int16_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'H': {
        uint16_t x;
        memcpy(&x, tmp, 2);
        std::atomic_ref<uint16_t>(*reinterpret_cast<uint16_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'i':
    case 'l': {
        int32_t x;
        memcpy(&x, tmp, 4);
        std::atomic_ref<int32_t>(*reinterpret_cast<int32_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'I':
    case 'L': {
        uint32_t x;
        memcpy(&x, tmp, 4);
        std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'q': {
        int64_t x;
        memcpy(&x, tmp, 8);
        std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'Q': {
        uint64_t x;
        memcpy(&x, tmp, 8);
        std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'f': {
        uint32_t x;
        memcpy(&x, tmp, 4);
        std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    case 'd': {
        uint64_t x;
        memcpy(&x, tmp, 8);
        std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p)).store(x, std::memory_order_seq_cst);
        break;
    }
    default:
        pyl_error(vm, EXC_NOT_IMPL, "unsupported array typecode");
    }
    return VAL_NONE;
}

#define TS_ADD_CASE(TC, CTYPE, LO, HI, OUTEXPR)                                                                        \
    case TC: {                                                                                                         \
        if (delta < (int64_t)(LO) || delta > (int64_t)(HI))                                                            \
            pyl_error(vm, EXC_VALUE, "value out of range for typecode '%c'", TC);                                      \
        CTYPE old =                                                                                                    \
            std::atomic_ref<CTYPE>(*reinterpret_cast<CTYPE *>(p)).fetch_add((CTYPE)delta, std::memory_order_seq_cst);  \
        OUTEXPR;                                                                                                       \
    }
#define TS_ADD_UCASE(TC, CTYPE, MAXV, OUTEXPR)                                                                         \
    case TC: {                                                                                                         \
        if (delta < 0 || (uint64_t)delta > (uint64_t)(MAXV))                                                           \
            pyl_error(vm, EXC_VALUE, "value out of range for typecode '%c'", TC);                                      \
        CTYPE old = std::atomic_ref<CTYPE>(*reinterpret_cast<CTYPE *>(p))                                              \
                        .fetch_add((CTYPE)(uint64_t)delta, std::memory_order_seq_cst);                                 \
        OUTEXPR;                                                                                                       \
    }

static Value m_ts_arr_add(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "add");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "add() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "add", SHARED_KIND_ARRAY);
    int64_t idx = ts_arr_index(vm, s, ARG(1), "add");
    if (s->tc == 'f' || s->tc == 'd')
        pyl_error(vm, EXC_TYPE, "add() is only supported for integer typecodes");
    uint64_t udelta = 0;
    int64_t delta = 0;
    if (s->tc == 'Q') { // u64 域：允许 BigInt/>=2^63 值（M22）
        Value dv = ARG(2);
        if (v_is_bigint(dv)) {
            if (!bi_as_u64((BigInt *)v_ptr(dv), &udelta))
                pyl_error(vm, EXC_VALUE, "add() delta out of range for typecode 'Q'");
        } else {
            if (!v_as_int64(vm, dv, &delta))
                pyl_error(vm, EXC_TYPE, "add() delta must be an integer");
            if (delta < 0)
                pyl_error(vm, EXC_VALUE, "add() delta out of range for typecode 'Q'");
            udelta = (uint64_t)delta;
        }
    } else if (!v_as_int64(vm, ARG(2), &delta)) {
        pyl_error(vm, EXC_TYPE, "add() delta must be an integer");
    }
    uint8_t *p = s->data + (size_t)idx * mv_itemsize_of(s->tc);
    if (s->tc == 'Q') {
        uint64_t old =
            std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p)).fetch_add(udelta, std::memory_order_seq_cst);
        return old <= (uint64_t)INT64_MAX ? pyl_int(vm, (int64_t)old) : v_ptrv(bi_from_u64(vm, old));
    }
    switch (s->tc) {
        TS_ADD_CASE('b', int8_t, -128, 127, return pyl_int(vm, (int64_t)old))
        TS_ADD_CASE('B', uint8_t, 0, 255, return pyl_int(vm, (int64_t)old))
        TS_ADD_CASE('h', int16_t, -32768, 32767, return pyl_int(vm, (int64_t)old))
        TS_ADD_UCASE('H', uint16_t, 65535, return pyl_int(vm, (int64_t)old))
        TS_ADD_CASE('i', int32_t, INT32_MIN, INT32_MAX, return pyl_int(vm, (int64_t)old))
        TS_ADD_UCASE('I', uint32_t, UINT32_MAX, return pyl_int(vm, (int64_t)old))
    case 'l':
    case 'L': {
        if (s->tc == 'l') {
            if (delta < INT32_MIN || delta > INT32_MAX)
                pyl_error(vm, EXC_VALUE, "value out of range for typecode 'l'");
            int32_t old = std::atomic_ref<int32_t>(*reinterpret_cast<int32_t *>(p))
                              .fetch_add((int32_t)delta, std::memory_order_seq_cst);
            return pyl_int(vm, (int64_t)old);
        }
        if (delta < 0 || (uint64_t)delta > UINT32_MAX)
            pyl_error(vm, EXC_VALUE, "value out of range for typecode 'L'");
        uint32_t old = std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t *>(p))
                           .fetch_add((uint32_t)delta, std::memory_order_seq_cst);
        return pyl_int(vm, (int64_t)old);
    }
    case 'q': {
        int64_t old =
            std::atomic_ref<int64_t>(*reinterpret_cast<int64_t *>(p)).fetch_add(delta, std::memory_order_seq_cst);
        return pyl_int(vm, old);
    }
    case 'Q': // 已在上方 uint64 分支处理（M22）
        pyl_error(vm, EXC_NOT_IMPL, "unsupported array typecode");
    default:
        pyl_error(vm, EXC_NOT_IMPL, "unsupported array typecode");
    }
}

#define TS_CAS_SIGNED_CASE(TC, CTYPE, LO, HI)                                                                          \
    case TC: {                                                                                                         \
        if (oldv < (int64_t)(LO) || oldv > (int64_t)(HI) || newv < (int64_t)(LO) || newv > (int64_t)(HI))              \
            pyl_error(vm, EXC_VALUE, "value out of range for typecode '%c'", TC);                                      \
        CTYPE exp = (CTYPE)oldv;                                                                                       \
        bool ok = std::atomic_ref<CTYPE>(*reinterpret_cast<CTYPE *>(p))                                                \
                      .compare_exchange_strong(exp, (CTYPE)newv, std::memory_order_seq_cst);                           \
        return ok ? VAL_TRUE : VAL_FALSE;                                                                              \
    }
#define TS_CAS_UCASE(TC, CTYPE, MAXV)                                                                                  \
    case TC: {                                                                                                         \
        if (oldv < 0 || newv < 0 || (uint64_t)oldv > (uint64_t)(MAXV) || (uint64_t)newv > (uint64_t)(MAXV))            \
            pyl_error(vm, EXC_VALUE, "value out of range for typecode '%c'", TC);                                      \
        CTYPE exp = (CTYPE)(uint64_t)oldv;                                                                             \
        bool ok = std::atomic_ref<CTYPE>(*reinterpret_cast<CTYPE *>(p))                                                \
                      .compare_exchange_strong(exp, (CTYPE)(uint64_t)newv, std::memory_order_seq_cst);                 \
        return ok ? VAL_TRUE : VAL_FALSE;                                                                              \
    }

static Value m_ts_arr_cas(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(3, "cas");
    if (nargs > 4)
        pyl_error(vm, EXC_TYPE, "cas() takes 3 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "cas", SHARED_KIND_ARRAY);
    int64_t idx = ts_arr_index(vm, s, ARG(1), "cas");
    if (s->tc == 'f' || s->tc == 'd')
        pyl_error(vm, EXC_TYPE, "cas() is only supported for integer typecodes");
    uint8_t *p = s->data + (size_t)idx * mv_itemsize_of(s->tc);
    if (s->tc == 'Q') { // u64 域：允许 BigInt/>=2^63 值（M22）
        uint64_t uold = 0, unew = 0;
        Value a2 = ARG(2), a3 = ARG(3);
        auto parse_u64 = [&](Value v, uint64_t *out) {
            if (v_is_bigint(v)) {
                if (!bi_as_u64((BigInt *)v_ptr(v), out))
                    pyl_error(vm, EXC_VALUE, "cas() values out of range for typecode 'Q'");
                return;
            }
            int64_t x = 0;
            if (!v_as_int64(vm, v, &x))
                pyl_error(vm, EXC_TYPE, "cas() values must be integers");
            if (x < 0)
                pyl_error(vm, EXC_VALUE, "cas() values out of range for typecode 'Q'");
            *out = (uint64_t)x;
        };
        parse_u64(a2, &uold);
        parse_u64(a3, &unew);
        uint64_t exp = uold;
        bool ok = std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(p))
                      .compare_exchange_strong(exp, unew, std::memory_order_seq_cst);
        return ok ? VAL_TRUE : VAL_FALSE;
    }
    int64_t oldv = 0, newv = 0;
    if (!v_as_int64(vm, ARG(2), &oldv) || !v_as_int64(vm, ARG(3), &newv))
        pyl_error(vm, EXC_TYPE, "cas() values must be integers");
    switch (s->tc) {
        TS_CAS_SIGNED_CASE('b', int8_t, -128, 127)
        TS_CAS_UCASE('B', uint8_t, 255)
        TS_CAS_SIGNED_CASE('h', int16_t, -32768, 32767)
        TS_CAS_UCASE('H', uint16_t, 65535)
        TS_CAS_SIGNED_CASE('i', int32_t, INT32_MIN, INT32_MAX)
        TS_CAS_UCASE('I', uint32_t, UINT32_MAX)
        TS_CAS_SIGNED_CASE('l', int32_t, INT32_MIN, INT32_MAX)
        TS_CAS_UCASE('L', uint32_t, UINT32_MAX)
        TS_CAS_SIGNED_CASE('q', int64_t, INT64_MIN, INT64_MAX)
    case 'Q': // 已在上方 uint64 分支处理（M22）
    default:
        pyl_error(vm, EXC_NOT_IMPL, "unsupported array typecode");
    }
}

#undef TS_ADD_CASE
#undef TS_ADD_UCASE
#undef TS_CAS_SIGNED_CASE
#undef TS_CAS_UCASE

// ---------------- Queue 方法 ----------------
static Value ts_make_slot_tuple(VM &vm, Value mv, uint64_t pos) {
    Root<Value> pmv(vm, mv);
    Value items[2] = {mv, pyl_int(vm, (int64_t)pos)};
    return v_ptrv(pyl_new_tuple(vm, items, 2));
}

static uint64_t ts_parse_token(VM &vm, Value v, const char *who) {
    int64_t t = 0;
    if (!v_as_int64(vm, v, &t))
        pyl_error(vm, EXC_TYPE, "%s token must be an integer", who);
    if (t < 0)
        pyl_error(vm, EXC_VALUE, "%s invalid queue token", who);
    return (uint64_t)t;
}

static Value m_ts_reserve(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    const char *who = "reserve";
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "reserve() takes at most 1 argument (%d given)", nargs - 1);
    Value tv = nargs >= 2 ? ARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &tv, kw, "timeout", who);
    SharedObj *s = ts_self_obj(vm, who, SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    TsTimeout to = ts_parse_timeout(vm, tv);
    uint64_t pos = 0;
    ts_q_wait(vm, to, ts_q_pop_seq_ptr(s), ts_q_waiters_p_ptr(s),
              [&] { return ts_q_reserve_try(s, r, &pos) == 0; });
    TsSlotGuard g(s, r, pos, 1);
    uint64_t idx = pos & (uint64_t)(r->cap - 1);
    uint64_t byte_off = (uint64_t)TS_QUEUE_CTRL_BYTES + idx * (uint64_t)r->stride + (uint64_t)TS_QUEUE_SLOT_HDR;
    Value mv = pyl_new_shared_byte_view(vm, MSELF, byte_off, r->slot_size, 0);
    Value out = ts_make_slot_tuple(vm, mv, pos);
    g.disarm();
    return out;
}

static Value m_ts_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    const char *who = "acquire";
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "acquire() takes at most 1 argument (%d given)", nargs - 1);
    Value tv = nargs >= 2 ? ARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &tv, kw, "timeout", who);
    SharedObj *s = ts_self_obj(vm, who, SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    TsTimeout to = ts_parse_timeout(vm, tv);
    uint64_t pos = 0;
    uint32_t len = 0;
    ts_q_wait(vm, to, ts_q_push_seq_ptr(s), ts_q_waiters_c_ptr(s),
              [&] { return ts_q_acquire_try(s, r, &pos, &len) == 0; });
    TsSlotGuard g(s, r, pos, 2);
    uint64_t idx = pos & (uint64_t)(r->cap - 1);
    uint64_t byte_off = (uint64_t)TS_QUEUE_CTRL_BYTES + idx * (uint64_t)r->stride + (uint64_t)TS_QUEUE_SLOT_HDR;
    Value mv = pyl_new_shared_byte_view(vm, MSELF, byte_off, len, 1);
    Value out = ts_make_slot_tuple(vm, mv, pos);
    g.disarm();
    return out;
}

static Value m_ts_commit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "commit");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "commit() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "commit", SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    uint64_t pos = ts_parse_token(vm, ARG(1), "commit");
    int64_t n = 0;
    if (!v_as_int64(vm, ARG(2), &n))
        pyl_error(vm, EXC_TYPE, "commit length must be an integer");
    if (n < 0 || (uint64_t)n > r->slot_size)
        pyl_error(vm, EXC_VALUE, "commit length out of range");
    if (!ts_q_commit_pos(s, r, pos, (uint32_t)n, false))
        pyl_error(vm, EXC_VALUE, "invalid or already-finished queue token");
    return VAL_NONE;
}

static Value m_ts_abort(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "abort");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "abort() takes 1 argument (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "abort", SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    uint64_t pos = ts_parse_token(vm, ARG(1), "abort");
    if (!ts_q_commit_pos(s, r, pos, 0, true))
        pyl_error(vm, EXC_VALUE, "invalid or already-finished queue token");
    return VAL_NONE;
}

static Value m_ts_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "release");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "release() takes 1 argument (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "release", SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    uint64_t pos = ts_parse_token(vm, ARG(1), "release");
    if (!ts_q_release_pos(s, r, pos))
        pyl_error(vm, EXC_VALUE, "invalid or already-finished queue token");
    return VAL_NONE;
}

static Value m_ts_put(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (ts_self_is_map(vm, args_base, nargs))
        return m_ts_map_put(vm, args_base, nargs, kw);
    const char *who = "put";
    MNEED(1, who);
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "put() takes at most 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, who, SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    const uint8_t *p = nullptr;
    uint32_t n = 0;
    ts_bytes_arg(vm, ARG(1), &p, &n, who);
    (void)p;
    if (n > r->slot_size)
        pyl_error(vm, EXC_VALUE, "payload exceeds queue slot_size");
    Value tv = nargs >= 3 ? ARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &tv, kw, "timeout", who);
    TsTimeout to = ts_parse_timeout(vm, tv);
    uint64_t pos = 0;
    ts_q_wait(vm, to, ts_q_pop_seq_ptr(s), ts_q_waiters_p_ptr(s),
              [&] { return ts_q_reserve_try(s, r, &pos) == 0; });
    TsSlotGuard g(s, r, pos, 1);
    // 等待期间可能有 pyl_gc_poll：源对象重取（MARG(1) 在栈上已随搬迁更新）
    const uint8_t *src = nullptr;
    uint32_t src_len = 0;
    ts_bytes_arg(vm, ARG(1), &src, &src_len, who);
    if (src_len != n)
        pyl_error(vm, EXC_VALUE, "queue payload changed size");
    uint8_t *slot = ts_q_slot(s, r, pos);
    if (src_len)
        memmove(ts_q_slot_data(slot), src, src_len);
    if (!ts_q_commit_pos(s, r, pos, src_len, false))
        pyl_error(vm, EXC_RUNTIME, "thread_shared queue commit failed");
    g.disarm();
    return VAL_NONE;
}

static Value m_ts_recv(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    const char *who = "recv";
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "recv() takes at most 1 argument (%d given)", nargs - 1);
    Value tv = nargs >= 2 ? ARG(1) : VAL_UNDEF;
    ts_apply_one_kw(vm, &tv, kw, "timeout", who);
    SharedObj *s = ts_self_obj(vm, who, SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    TsTimeout to = ts_parse_timeout(vm, tv);
    uint64_t pos = 0;
    uint32_t len = 0;
    ts_q_wait(vm, to, ts_q_push_seq_ptr(s), ts_q_waiters_c_ptr(s),
              [&] { return ts_q_acquire_try(s, r, &pos, &len) == 0; });
    TsSlotGuard g(s, r, pos, 2);
    uint8_t *slot = ts_q_slot(s, r, pos);
    Value out = v_ptrv(pyl_new_bytes(vm, ts_q_slot_data(slot), len));
    if (!ts_q_release_pos(s, r, pos))
        pyl_error(vm, EXC_RUNTIME, "thread_shared queue release failed");
    g.disarm();
    return out;
}

static void ts_q_counts(SharedObj *s, ThreadSharedRegion *r, uint64_t *out_n) {
    uint64_t e =
        std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(ts_q_enq_ptr(s))).load(std::memory_order_relaxed);
    uint64_t d =
        std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(ts_q_deq_ptr(s))).load(std::memory_order_relaxed);
    uint64_t n = e > d ? e - d : 0;
    if (n > r->cap)
        n = r->cap;
    *out_n = n;
}

static Value m_ts_qsize(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "qsize() takes no arguments");
    SharedObj *s = ts_self_obj(vm, "qsize", SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    uint64_t n = 0;
    ts_q_counts(s, r, &n);
    return pyl_int(vm, (int64_t)n);
}

static Value m_ts_empty(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "empty() takes no arguments");
    SharedObj *s = ts_self_obj(vm, "empty", SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    uint64_t n = 0;
    ts_q_counts(s, r, &n);
    return n == 0 ? VAL_TRUE : VAL_FALSE;
}

static Value m_ts_full(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "full() takes no arguments");
    SharedObj *s = ts_self_obj(vm, "full", SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    uint64_t n = 0;
    ts_q_counts(s, r, &n);
    return n >= r->cap ? VAL_TRUE : VAL_FALSE;
}

static Value m_ts_token_state(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "_token_state");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "_token_state() takes 1 argument");
    SharedObj *s = ts_self_obj(vm, "_token_state", SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    uint64_t pos = ts_parse_token(vm, ARG(1), "_token_state");
    uint64_t enq =
        std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(ts_q_enq_ptr(s))).load(std::memory_order_acquire);
    if (pos >= enq)
        return pyl_int(vm, 0); // 未预留/未来 token 不得探测槽状态（M23）
    uint8_t *slot = ts_q_slot(s, r, pos);
    std::atomic_ref<uint64_t> seq(*reinterpret_cast<uint64_t *>(slot));
    uint64_t sv = seq.load(std::memory_order_acquire);
    if (sv == ts_seq_reserved(pos) || sv == ts_seq_committing(pos))
        return pyl_int(vm, 1); // reserved (tx)
    if (sv == ts_seq_ready(pos))
        return pyl_int(vm, 2); // ready/acquired (rx)
    return pyl_int(vm, 0);
}

static Value m_ts_slot_view(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "_slot_view");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "_slot_view() takes 1 argument");
    SharedObj *s = ts_self_obj(vm, "_slot_view", SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    uint64_t pos = ts_parse_token(vm, ARG(1), "_slot_view");
    uint8_t *slot = ts_q_slot(s, r, pos);
    std::atomic_ref<uint64_t> seq(*reinterpret_cast<uint64_t *>(slot));
    uint64_t sv = seq.load(std::memory_order_acquire);
    uint64_t idx = pos & (uint64_t)(r->cap - 1);
    uint64_t byte_off = (uint64_t)TS_QUEUE_CTRL_BYTES + idx * (uint64_t)r->stride + (uint64_t)TS_QUEUE_SLOT_HDR;
    if (sv == ts_seq_reserved(pos)) {
        uint64_t enq =
            std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(ts_q_enq_ptr(s))).load(std::memory_order_acquire);
        if (enq <= pos)
            pyl_error(vm, EXC_VALUE, "invalid or already-finished queue token");
        return pyl_new_shared_byte_view(vm, MSELF, byte_off, r->slot_size, 0);
    }
    if (sv == ts_seq_ready(pos)) {
        uint64_t deq =
            std::atomic_ref<uint64_t>(*reinterpret_cast<uint64_t *>(ts_q_deq_ptr(s))).load(std::memory_order_acquire);
        if (deq <= pos)
            pyl_error(vm, EXC_VALUE, "invalid or already-finished queue token");
        uint32_t len = *reinterpret_cast<uint32_t *>(slot + 8);
        if (len > r->slot_size)
            len = r->slot_size;
        return pyl_new_shared_byte_view(vm, MSELF, byte_off, len, 1);
    }
    pyl_error(vm, EXC_VALUE, "invalid or already-finished queue token");
}

// ---------------- SharedMap（固定容量桶表 + 共享 Arena + 单自旋锁） ----------------
static void ts_map_bytes_arg(VM &vm, Value v, const uint8_t **p, uint32_t *n, const char *who, const char *what) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
        Str *s = (Str *)v_ptr(v);
        *p = (const uint8_t *)s->data;
        *n = s->len;
        return;
    }
    if (v_is_ptr(v) && (v_ptr(v)->tt == T_BYTES || v_ptr(v)->tt == T_BYTEARRAY || v_ptr(v)->tt == T_MEMVIEW)) {
        if (!pyl_buffer_view(vm, v, p, n))
            pyl_error(vm, EXC_TYPE, "%s %s must be bytes-like", who, what);
        return;
    }
    pyl_error(vm, EXC_TYPE, "%s %s must be str or bytes-like, not %s", who, what, pyl_type_name(vm, v));
}

static SharedObj *ts_map_from_value(VM &vm, Value bv, const char *who) {
    if (!(v_is_ptr(bv) && v_ptr(bv)->tt == T_SHARED))
        pyl_error(vm, EXC_TYPE, "%s requires a thread_shared Block", who);
    SharedObj *s = (SharedObj *)v_ptr(bv);
    if (s->kind != SHARED_KIND_MAP)
        pyl_error(vm, EXC_TYPE, "%s requires a SharedMap block", who);
    return s;
}

static inline uint64_t ts_map_arena_off(const ThreadSharedRegion *r) {
    return align_up64((uint64_t)TS_MAP_BUCKETS_OFF + (uint64_t)r->elem_count * TS_MAP_BUCKET_SIZE, 64);
}

struct TsMapLock {
    uint8_t *base;
    explicit TsMapLock(uint8_t *b) : base(b) {
        std::atomic_ref<uint32_t> lk(*reinterpret_cast<uint32_t *>(base + TS_MAP_LOCK_OFF));
        int spins = 0;
        while (lk.exchange(1u, std::memory_order_acquire) != 0) {
            while (lk.load(std::memory_order_relaxed) != 0) {
                if (++spins > 64) {
                    std::this_thread::yield();
                    spins = 0;
                }
            }
        }
    }
    ~TsMapLock() {
        std::atomic_ref<uint32_t>(*reinterpret_cast<uint32_t *>(base + TS_MAP_LOCK_OFF))
            .store(0u, std::memory_order_release);
    }
    TsMapLock(const TsMapLock &) = delete;
    TsMapLock &operator=(const TsMapLock &) = delete;
};

static uint32_t ts_map_hash(const uint8_t *p, uint32_t n) {
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return (uint32_t)(h ^ (h >> 32));
}

static inline TsMapBucket *ts_map_bucket(SharedObj *s, uint32_t idx) {
    return (TsMapBucket *)(s->data + TS_MAP_BUCKETS_OFF + (size_t)idx * TS_MAP_BUCKET_SIZE);
}

static TsMapBucket *ts_map_find_locked(SharedObj *s, const uint8_t *k, uint32_t kl, uint32_t hash) {
    ThreadSharedRegion *r = ts_region_of(s);
    uint32_t cap = r->elem_count;
    uint32_t mask = cap - 1;
    uint32_t idx = hash & mask;
    for (uint32_t n = 0; n < cap; n++) {
        TsMapBucket *b = ts_map_bucket(s, idx);
        if (b->state == TS_MAP_BUCKET_EMPTY)
            return nullptr;
        if (b->state == TS_MAP_BUCKET_OCCUPIED && b->hash == hash && b->key_len == kl &&
            (kl == 0 || memcmp(s->data + b->key_off, k, kl) == 0))
            return b;
        idx = (idx + 1) & mask;
    }
    return nullptr;
}

static uint64_t ts_map_alloc_locked(SharedObj *s, uint32_t payload) {
    ThreadSharedRegion *r = ts_region_of(s);
    uint64_t need = align_up64(sizeof(TsMapBlock) + (uint64_t)payload, 8);
    if (need > 0xFFFFFFFFull)
        return 0;
    uint8_t *ctrl = s->data;
    uint64_t prev = 0;
    uint64_t cur = *(uint64_t *)(ctrl + TS_MAP_FREE_OFF);
    while (cur) {
        TsMapBlock *b = (TsMapBlock *)(s->data + cur);
        if ((uint64_t)b->size >= need) {
            uint64_t next = b->next_free;
            if (prev == 0)
                *(uint64_t *)(ctrl + TS_MAP_FREE_OFF) = next;
            else
                ((TsMapBlock *)(s->data + prev))->next_free = (uint32_t)next;
            if ((uint64_t)b->size - need >= (uint64_t)(sizeof(TsMapBlock) + 8)) {
                uint64_t rem_off = cur + need;
                TsMapBlock *rem = (TsMapBlock *)(s->data + rem_off);
                rem->size = (uint32_t)((uint64_t)b->size - need);
                rem->next_free = (uint32_t)*(uint64_t *)(ctrl + TS_MAP_FREE_OFF);
                *(uint64_t *)(ctrl + TS_MAP_FREE_OFF) = rem_off;
                b->size = (uint32_t)need;
            }
            return cur;
        }
        prev = cur;
        cur = b->next_free;
    }
    uint64_t bump = *(uint64_t *)(ctrl + TS_MAP_BUMP_OFF);
    if (bump + need > r->data_bytes)
        return 0;
    *(uint64_t *)(ctrl + TS_MAP_BUMP_OFF) = bump + need;
    TsMapBlock *b = (TsMapBlock *)(s->data + bump);
    b->size = (uint32_t)need;
    b->next_free = 0;
    return bump;
}

static void ts_map_free_locked(SharedObj *s, uint64_t block_off) {
    if (!block_off)
        return;
    uint8_t *ctrl = s->data;
    TsMapBlock *b = (TsMapBlock *)(s->data + block_off);
    b->next_free = (uint32_t)*(uint64_t *)(ctrl + TS_MAP_FREE_OFF);
    *(uint64_t *)(ctrl + TS_MAP_FREE_OFF) = block_off;
}

// 0=ok, 1=arena full, 2=bucket table full
static int ts_map_set_locked(SharedObj *s, const uint8_t *k, uint32_t kl, const uint8_t *v, uint32_t vl) {
    ThreadSharedRegion *r = ts_region_of(s);
    uint32_t hash = ts_map_hash(k, kl);
    TsMapBucket *found = ts_map_find_locked(s, k, kl, hash);
    uint64_t payload = (uint64_t)kl + (uint64_t)vl;
    if (payload > 0xFFFFFFFFull)
        return 1;
    if (found) {
        // 同键更新：旧块容量足够时原地复用，避免"arena 刚好满时覆盖失败"（分配新块会临
        // 时翻倍占用）。写前先按外部源指针做 memmove 以兼容源值重叠。
        uint64_t old_block = found->key_off - sizeof(TsMapBlock);
        TsMapBlock *ob = (TsMapBlock *)(s->data + old_block);
        if ((uint64_t)payload + sizeof(TsMapBlock) <= (uint64_t)ob->size) {
            uint64_t key_off = old_block + sizeof(TsMapBlock);
            uint64_t val_off = key_off + kl;
            if (kl)
                memmove(s->data + key_off, k, kl);
            if (vl)
                memmove(s->data + val_off, v, vl);
            found->key_off = key_off;
            found->val_off = val_off;
            found->key_len = kl;
            found->val_len = vl;
            found->hash = hash;
            return 0;
        }
    }
    uint64_t blk = ts_map_alloc_locked(s, (uint32_t)payload);
    if (!blk)
        return 1;
    uint64_t key_off = blk + sizeof(TsMapBlock);
    uint64_t val_off = key_off + kl;
    if (kl)
        memcpy(s->data + key_off, k, kl);
    if (vl)
        memcpy(s->data + val_off, v, vl);
    if (found) {
        uint64_t old_block = found->key_off - sizeof(TsMapBlock);
        found->key_off = key_off;
        found->val_off = val_off;
        found->key_len = kl;
        found->val_len = vl;
        found->hash = hash;
        ts_map_free_locked(s, old_block);
        return 0;
    }
    uint32_t cap = r->elem_count;
    uint32_t mask = cap - 1;
    uint32_t idx = hash & mask;
    TsMapBucket *tomb = nullptr;
    TsMapBucket *target = nullptr;
    bool used_tomb = false;
    for (uint32_t n = 0; n < cap; n++) {
        TsMapBucket *b = ts_map_bucket(s, idx);
        if (b->state == TS_MAP_BUCKET_EMPTY) {
            if (tomb) {
                target = tomb;
                used_tomb = true;
            } else {
                target = b;
            }
            break;
        }
        if (b->state == TS_MAP_BUCKET_TOMB && !tomb)
            tomb = b;
        idx = (idx + 1) & mask;
    }
    if (!target && tomb) {
        target = tomb;
        used_tomb = true;
    }
    if (!target) {
        ts_map_free_locked(s, blk);
        return 2;
    }
    target->key_off = key_off;
    target->val_off = val_off;
    target->key_len = kl;
    target->val_len = vl;
    target->hash = hash;
    target->state = TS_MAP_BUCKET_OCCUPIED;
    uint8_t *ctrl = s->data;
    *(uint32_t *)(ctrl + TS_MAP_COUNT_OFF) += 1;
    if (used_tomb)
        *(uint32_t *)(ctrl + TS_MAP_TOMB_OFF) -= 1;
    return 0;
}

static bool ts_map_del_locked(SharedObj *s, const uint8_t *k, uint32_t kl, uint32_t hash) {
    TsMapBucket *b = ts_map_find_locked(s, k, kl, hash);
    if (!b)
        return false;
    uint64_t old_block = b->key_off - sizeof(TsMapBlock);
    b->state = TS_MAP_BUCKET_TOMB;
    b->key_off = 0;
    b->val_off = 0;
    b->key_len = 0;
    b->val_len = 0;
    b->hash = 0;
    *(uint32_t *)(s->data + TS_MAP_COUNT_OFF) -= 1;
    *(uint32_t *)(s->data + TS_MAP_TOMB_OFF) += 1;
    ts_map_free_locked(s, old_block);
    return true;
}

static void ts_map_clear_locked(SharedObj *s) {
    ThreadSharedRegion *r = ts_region_of(s);
    memset(s->data + TS_MAP_BUCKETS_OFF, 0, (size_t)r->elem_count * TS_MAP_BUCKET_SIZE);
    uint8_t *ctrl = s->data;
    *(uint32_t *)(ctrl + TS_MAP_COUNT_OFF) = 0;
    *(uint32_t *)(ctrl + TS_MAP_TOMB_OFF) = 0;
    *(uint64_t *)(ctrl + TS_MAP_BUMP_OFF) = ts_map_arena_off(r);
    *(uint64_t *)(ctrl + TS_MAP_FREE_OFF) = 0;
}

static void ts_le_put(uint8_t *out, uint64_t v, uint32_t n) {
    for (uint32_t i = 0; i < n; i++)
        out[i] = (uint8_t)(v >> (8 * i));
}
static uint64_t ts_le_get(const uint8_t *in, uint32_t n) {
    uint64_t v = 0;
    for (uint32_t i = 0; i < n; i++)
        v |= (uint64_t)in[i] << (8 * i);
    return v;
}
static int64_t ts_sext(uint64_t u, uint32_t n) {
    if (n >= 8)
        return (int64_t)u;
    uint64_t sign = 1ull << (n * 8 - 1);
    if (u & sign)
        u |= ~((1ull << (n * 8)) - 1ull);
    return (int64_t)u;
}
static uint64_t ts_mask_width(uint32_t n) { return n >= 8 ? ~0ull : ((1ull << (n * 8)) - 1ull); }
static double ts_f32_get(const uint8_t *p) {
    uint32_t b = (uint32_t)ts_le_get(p, 4);
    float f;
    memcpy(&f, &b, 4);
    return (double)f;
}
static void ts_f32_put(uint8_t *p, double d) {
    float f = (float)d;
    uint32_t b;
    memcpy(&b, &f, 4);
    ts_le_put(p, b, 4);
}
static double ts_f64_get(const uint8_t *p) {
    uint64_t b = ts_le_get(p, 8);
    double d;
    memcpy(&d, &b, 8);
    return d;
}
static void ts_f64_put(uint8_t *p, double d) {
    uint64_t b;
    memcpy(&b, &d, 8);
    ts_le_put(p, b, 8);
}

static uint64_t ts_u64_arg(VM &vm, Value v, const char *who, const char *what) {
    if (v_is_bigint(v)) {
        uint64_t u = 0;
        if (!bi_as_u64((BigInt *)v_ptr(v), &u))
            pyl_error(vm, EXC_VALUE, "%s %s out of range for 8-byte unsigned int", who, what);
        return u;
    }
    int64_t x = 0;
    if (!v_as_int64(vm, v, &x))
        pyl_error(vm, EXC_TYPE, "%s %s must be an integer", who, what);
    if (x < 0)
        pyl_error(vm, EXC_VALUE, "%s %s out of range for 8-byte unsigned int", who, what);
    return (uint64_t)x;
}

static Value ts_map_num_load_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint32_t width, uint8_t kind,
                                  const char *who) {
    MNEED(1, who);
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "%s() takes at most 2 arguments (%d given)", who, nargs - 1);
    Value defv = nargs >= 3 ? ARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &defv, kw, "default", who);
    int64_t idef = 0;
    double ddef = 0.0;
    uint64_t udef = 0;
    bool udef_big = false;
    if (defv != VAL_UNDEF && defv != VAL_NONE) {
        if (kind == 2) {
            if (!v_as_double_chk(vm, defv, &ddef))
                pyl_error(vm, EXC_TYPE, "%s default must be a number", who);
        } else if (kind == 1 && width == 8) {
            udef = ts_u64_arg(vm, defv, who, "default");
            udef_big = udef > (uint64_t)INT64_MAX;
        } else {
            if (!v_as_int64(vm, defv, &idef))
                pyl_error(vm, EXC_TYPE, "%s default must be an integer", who);
        }
    }
    SharedObj *s = ts_self_obj(vm, who, SHARED_KIND_MAP);
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    ts_map_bytes_arg(vm, ARG(1), &kp, &kl, who, "key");
    bool found = false, badlen = false;
    uint32_t bad_actual = 0;
    uint8_t tmp[8] = {0};
    {
        TsMapLock lk(s->data);
        TsMapBucket *b = ts_map_find_locked(s, kp, kl, ts_map_hash(kp, kl));
        if (b) {
            if (b->val_len != width) {
                badlen = true;
                bad_actual = b->val_len;
            } else {
                found = true;
                if (width)
                    memcpy(tmp, s->data + b->val_off, width);
            }
        }
    }
    if (badlen)
        pyl_error(vm, EXC_VALUE, "%s: stored value size %u != %u", who, bad_actual, width);
    if (!found) {
        if (kind == 2)
            return pyl_float(vm, ddef);
        if (kind == 1 && width == 8) {
            if (udef_big)
                return v_ptrv(bi_from_u64(vm, udef));
            return pyl_int(vm, (int64_t)udef);
        }
        return pyl_int(vm, idef);
    }
    if (kind == 2)
        return pyl_float(vm, width == 4 ? ts_f32_get(tmp) : ts_f64_get(tmp));
    uint64_t u = ts_le_get(tmp, width);
    if (kind == 0)
        return pyl_int(vm, ts_sext(u, width));
    if (width == 8 && u > (uint64_t)INT64_MAX)
        return v_ptrv(bi_from_u64(vm, u));
    return pyl_int(vm, (int64_t)u);
}

static Value ts_map_num_store_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint32_t width, uint8_t kind,
                                   const char *who) {
    MNEED(1, who);
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "%s() takes 2 arguments (%d given)", who, nargs - 1);
    Value valv = nargs >= 3 ? ARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &valv, kw, "value", who);
    if (valv == VAL_UNDEF)
        pyl_error(vm, EXC_TYPE, "%s() missing required argument 'value'", who);
    uint8_t tmp[8] = {0};
    if (kind == 2) {
        double d = 0.0;
        if (!v_as_double_chk(vm, valv, &d))
            pyl_error(vm, EXC_TYPE, "%s value must be a real number", who);
        if (width == 4)
            ts_f32_put(tmp, d);
        else
            ts_f64_put(tmp, d);
    } else if (kind == 1 && width == 8) {
        uint64_t u = ts_u64_arg(vm, valv, who, "value");
        ts_le_put(tmp, u, 8);
    } else {
        int64_t v = 0;
        if (!v_as_int64(vm, valv, &v))
            pyl_error(vm, EXC_TYPE, "%s value must be an integer", who);
        if (kind == 0) {
            int64_t lo, hi;
            if (width == 1) {
                lo = -128;
                hi = 127;
            } else if (width == 2) {
                lo = -32768;
                hi = 32767;
            } else if (width == 4) {
                lo = INT32_MIN;
                hi = INT32_MAX;
            } else {
                lo = INT64_MIN;
                hi = INT64_MAX;
            }
            if (v < lo || v > hi)
                pyl_error(vm, EXC_VALUE, "%s value out of range for %u-byte signed int", who, width);
        } else {
            if (v < 0 || (uint64_t)v > ts_mask_width(width))
                pyl_error(vm, EXC_VALUE, "%s value out of range for %u-byte unsigned int", who, width);
        }
        ts_le_put(tmp, (uint64_t)v & ts_mask_width(width), width);
    }
    SharedObj *s = ts_self_obj(vm, who, SHARED_KIND_MAP);
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    ts_map_bytes_arg(vm, ARG(1), &kp, &kl, who, "key");
    int rc = 0;
    {
        TsMapLock lk(s->data);
        rc = ts_map_set_locked(s, kp, kl, tmp, width);
    }
    if (rc == 1)
        pyl_error(vm, EXC_MEMORY, "shared map arena full");
    if (rc == 2)
        pyl_error(vm, EXC_MEMORY, "shared map bucket capacity full");
    return VAL_NONE;
}

static Value ts_map_num_add_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint32_t width, uint8_t kind,
                                 const char *who) {
    MNEED(1, who);
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "%s() takes at most 2 arguments (%d given)", who, nargs - 1);
    Value deltav = nargs >= 3 ? ARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &deltav, kw, "delta", who);
    int64_t idelta = 1;
    double fdelta = 1.0;
    uint64_t udelta = 1;
    if (deltav != VAL_UNDEF && deltav != VAL_NONE) {
        if (kind == 2) {
            if (!v_as_double_chk(vm, deltav, &fdelta))
                pyl_error(vm, EXC_TYPE, "%s delta must be a real number", who);
        } else if (kind == 1 && width == 8) {
            if (v_is_bigint(deltav)) {
                udelta = ts_u64_arg(vm, deltav, who, "delta");
            } else {
                if (!v_as_int64(vm, deltav, &idelta))
                    pyl_error(vm, EXC_TYPE, "%s delta must be an integer", who);
                udelta = (uint64_t)idelta;
            }
        } else {
            if (!v_as_int64(vm, deltav, &idelta))
                pyl_error(vm, EXC_TYPE, "%s delta must be an integer", who);
            udelta = (uint64_t)idelta;
        }
    }
    SharedObj *s = ts_self_obj(vm, who, SHARED_KIND_MAP);
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    ts_map_bytes_arg(vm, ARG(1), &kp, &kl, who, "key");
    bool found = false, badlen = false;
    uint32_t bad_actual = 0;
    uint64_t old_u = 0;
    double old_d = 0.0;
    uint8_t newb[8] = {0};
    int rc = 0;
    {
        TsMapLock lk(s->data);
        TsMapBucket *b = ts_map_find_locked(s, kp, kl, ts_map_hash(kp, kl));
        if (b) {
            if (b->val_len != width) {
                badlen = true;
                bad_actual = b->val_len;
            } else {
                found = true;
                uint8_t oldb[8] = {0};
                memcpy(oldb, s->data + b->val_off, width);
                if (kind == 2) {
                    old_d = width == 4 ? ts_f32_get(oldb) : ts_f64_get(oldb);
                    double nd = old_d + fdelta;
                    if (width == 4)
                        ts_f32_put(newb, nd);
                    else
                        ts_f64_put(newb, nd);
                } else {
                    old_u = ts_le_get(oldb, width);
                    uint64_t m = ts_mask_width(width);
                    uint64_t nb = (old_u + (udelta & m)) & m;
                    ts_le_put(newb, nb, width);
                }
                memcpy(s->data + b->val_off, newb, width);
            }
        } else {
            if (kind == 2) {
                if (width == 4)
                    ts_f32_put(newb, fdelta);
                else
                    ts_f64_put(newb, fdelta);
            } else {
                uint64_t m = ts_mask_width(width);
                ts_le_put(newb, udelta & m, width);
            }
            rc = ts_map_set_locked(s, kp, kl, newb, width);
        }
    }
    if (badlen)
        pyl_error(vm, EXC_VALUE, "%s: stored value size %u != %u", who, bad_actual, width);
    if (rc == 1)
        pyl_error(vm, EXC_MEMORY, "shared map arena full");
    if (rc == 2)
        pyl_error(vm, EXC_MEMORY, "shared map bucket capacity full");
    if (kind == 2)
        return pyl_float(vm, found ? old_d : 0.0);
    if (!found)
        return pyl_int(vm, 0);
    if (kind == 0)
        return pyl_int(vm, ts_sext(old_u, width));
    if (width == 8 && old_u > (uint64_t)INT64_MAX)
        return v_ptrv(bi_from_u64(vm, old_u));
    return pyl_int(vm, (int64_t)old_u);
}

// ---------------- SharedMap natives ----------------
static Value m_ts_map_put(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "put");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "put() takes 2 arguments (%d given)", nargs - 1);
    SharedObj *s = ts_self_obj(vm, "put", SHARED_KIND_MAP);
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    const uint8_t *vp = nullptr;
    uint32_t vl = 0;
    ts_map_bytes_arg(vm, ARG(1), &kp, &kl, "put", "key");
    ts_map_bytes_arg(vm, ARG(2), &vp, &vl, "put", "value");
    int rc = 0;
    {
        TsMapLock lk(s->data);
        rc = ts_map_set_locked(s, kp, kl, vp, vl);
    }
    if (rc == 1)
        pyl_error(vm, EXC_MEMORY, "shared map arena full");
    if (rc == 2)
        pyl_error(vm, EXC_MEMORY, "shared map bucket capacity full");
    return VAL_NONE;
}

static Value m_ts_map_get(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(1, "get");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "get() takes at most 2 arguments (%d given)", nargs - 1);
    Value def = nargs >= 3 ? ARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &def, kw, "default", "get");
    if (def == VAL_UNDEF)
        def = VAL_NONE;
    return pyl_thread_shared_map_get(vm, MSELF, ARG(1), def, true);
}

static Value m_ts_map_get_str(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    MNEED(1, "get_str");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "get_str() takes at most 2 arguments (%d given)", nargs - 1);
    Value def = nargs >= 3 ? ARG(2) : VAL_UNDEF;
    ts_apply_one_kw(vm, &def, kw, "default", "get_str");
    if (def == VAL_UNDEF)
        def = VAL_NONE;
    Value r = pyl_thread_shared_map_get(vm, MSELF, ARG(1), VAL_UNDEF, true);
    if (r == VAL_UNDEF)
        return def;
    if (v_is_ptr(r) && v_ptr(r)->tt == T_BYTES) {
        Bytes *b = (Bytes *)v_ptr(r);
        Str *s =
            pyl_codec_decode(vm, (const uint8_t *)b->data, b->len, pyl_str_c(vm, "utf-8"), pyl_str_c(vm, "strict"));
        return v_ptrv(s);
    }
    return r;
}

static Value m_ts_map_delete(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "delete");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "delete() takes 1 argument (%d given)", nargs - 1);
    return pyl_thread_shared_map_del(vm, MSELF, ARG(1)) ? VAL_TRUE : VAL_FALSE;
}

static Value m_ts_map_contains(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "contains");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "contains() takes 1 argument (%d given)", nargs - 1);
    return pyl_thread_shared_map_contains(vm, MSELF, ARG(1)) ? VAL_TRUE : VAL_FALSE;
}

static Value m_ts_map_size(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "size() takes no arguments");
    SharedObj *s = ts_self_obj(vm, "size", SHARED_KIND_MAP);
    uint64_t n = pyl_thread_shared_map_count(s);
    return pyl_int(vm, (int64_t)n);
}

static Value m_ts_map_clear(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "clear() takes no arguments");
    SharedObj *s = ts_self_obj(vm, "clear", SHARED_KIND_MAP);
    TsMapLock lk(s->data);
    ts_map_clear_locked(s);
    return VAL_NONE;
}

static Value ts_map_list_impl(VM &vm, uint32_t args_base, int nargs, uint8_t which, const char *who) {
    (void)nargs;
    SharedObj *s = ts_self_obj(vm, who, SHARED_KIND_MAP);
    ThreadSharedRegion *r = ts_region_of(s);
    uint32_t cap = r->elem_count;
    // 锁内只拷贝原生字节快照；GC 对象分配全部移到锁外，避免持锁触发 GC/终结器重入
    std::vector<std::pair<std::string, std::string>> snap;
    {
        TsMapLock lk(s->data);
        for (uint32_t i = 0; i < cap; i++) {
            TsMapBucket *b = ts_map_bucket(s, i);
            if (b->state != TS_MAP_BUCKET_OCCUPIED)
                continue;
            std::string k((const char *)s->data + b->key_off, b->key_len);
            std::string v;
            if (which != 0)
                v.assign((const char *)s->data + b->val_off, b->val_len);
            snap.emplace_back(std::move(k), std::move(v));
        }
    }
    List *out = pyl_new_list(vm);
    for (auto &kv : snap) {
        if (which == 0) {
            Bytes *kb = pyl_new_bytes(vm, kv.first.data(), (uint32_t)kv.first.size());
            list_push(vm, out, v_ptrv(kb));
        } else if (which == 1) {
            Bytes *vb = pyl_new_bytes(vm, kv.second.data(), (uint32_t)kv.second.size());
            list_push(vm, out, v_ptrv(vb));
        } else {
            Bytes *kb = pyl_new_bytes(vm, kv.first.data(), (uint32_t)kv.first.size());
            Bytes *vb = pyl_new_bytes(vm, kv.second.data(), (uint32_t)kv.second.size());
            Value kv2[2] = {v_ptrv(kb), v_ptrv(vb)};
            Tuple *t = pyl_new_tuple(vm, kv2, 2);
            list_push(vm, out, v_ptrv(t));
        }
    }
    return v_ptrv(out);
}

static Value m_ts_map_keys(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "keys() takes no arguments");
    return ts_map_list_impl(vm, args_base, nargs, 0, "keys");
}
static Value m_ts_map_values(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "values() takes no arguments");
    return ts_map_list_impl(vm, args_base, nargs, 1, "values");
}
static Value m_ts_map_items(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "items() takes no arguments");
    return ts_map_list_impl(vm, args_base, nargs, 2, "items");
}

#define TS_MAP_NUM_FUNCS(TAG, WIDTH, KIND)                                                                             \
    static Value m_ts_map_load_##TAG(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {                                \
        return ts_map_num_load_impl(vm, ab, nargs, kw, (WIDTH), (KIND), "load_" #TAG);                                 \
    }                                                                                                                  \
    static Value m_ts_map_store_##TAG(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {                               \
        return ts_map_num_store_impl(vm, ab, nargs, kw, (WIDTH), (KIND), "store_" #TAG);                               \
    }                                                                                                                  \
    static Value m_ts_map_add_##TAG(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw) {                                 \
        return ts_map_num_add_impl(vm, ab, nargs, kw, (WIDTH), (KIND), "add_" #TAG);                                   \
    }

TS_MAP_NUM_FUNCS(i8, 1, 0)
TS_MAP_NUM_FUNCS(i16, 2, 0)
TS_MAP_NUM_FUNCS(i32, 4, 0)
TS_MAP_NUM_FUNCS(i64, 8, 0)
TS_MAP_NUM_FUNCS(u8, 1, 1)
TS_MAP_NUM_FUNCS(u16, 2, 1)
TS_MAP_NUM_FUNCS(u32, 4, 1)
TS_MAP_NUM_FUNCS(u64, 8, 1)
TS_MAP_NUM_FUNCS(f32, 4, 2)
TS_MAP_NUM_FUNCS(f64, 8, 2)

#undef TS_MAP_NUM_FUNCS

// ---------------- 同步原语方法（线程级；64 位 owner token + 独立 state） ----------------
static SharedObj *ts_sync_event_self(VM &vm, uint32_t args_base, const char *who) {
    SharedObj *s = ts_self_obj_impl(vm, args_base, who, 0xFFFFFFFFu);
    if (s->kind != SHARED_KIND_EVENT_MANUAL && s->kind != SHARED_KIND_EVENT_AUTO)
        pyl_error(vm, EXC_TYPE, "%s requires an Event block, not %s", who, ts_kind_name(s->kind));
    return s;
}

static Value m_ts_sync_mutex_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    bool blocking = true;
    TsTimeout to;
    ts_sync_acquire_args(vm, args_base, nargs, "mutex.acquire", blocking, to);
    SharedObj *s = ts_self_obj(vm, "mutex.acquire", SHARED_KIND_MUTEX);
    ThreadSharedRegion *r = ts_region_of(s);
    TsMutexCtrl *c = ts_ctrl_of<TsMutexCtrl>(r);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    if (c->state == 0) {
        c->state = 1;
        return VAL_TRUE;
    }
    if (!blocking)
        return VAL_FALSE;
    int wr = ts_park_wait(vm, *park, lk, to, [&] { return c->state == 0; });
    if (wr == 1) {
        c->state = 1;
        return VAL_TRUE;
    }
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

static Value m_ts_sync_mutex_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "mutex.release", 0);
    SharedObj *s = ts_self_obj(vm, "mutex.release", SHARED_KIND_MUTEX);
    ThreadSharedRegion *r = ts_region_of(s);
    TsMutexCtrl *c = ts_ctrl_of<TsMutexCtrl>(r);
    auto park = ts_get_park(r);
    bool bad = false;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        if (c->state != 1)
            bad = true;
        else {
            c->state = 0;
            park->cv.notify_one();
        }
    }
    if (bad)
        pyl_error(vm, EXC_RUNTIME, "release unlocked Mutex");
    return VAL_NONE;
}

static Value m_ts_sync_mutex_locked(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "mutex.locked", 0);
    SharedObj *s = ts_self_obj(vm, "mutex.locked", SHARED_KIND_MUTEX);
    ThreadSharedRegion *r = ts_region_of(s);
    TsMutexCtrl *c = ts_ctrl_of<TsMutexCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    return c->state != 0 ? VAL_TRUE : VAL_FALSE;
}

static Value m_ts_sync_recursive_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    bool blocking = true;
    TsTimeout to;
    ts_sync_acquire_args(vm, args_base, nargs, "rlock.acquire", blocking, to);
    SharedObj *s = ts_self_obj(vm, "rlock.acquire", SHARED_KIND_RECURSIVE_MUTEX);
    ThreadSharedRegion *r = ts_region_of(s);
    TsRecursiveMutexCtrl *c = ts_ctrl_of<TsRecursiveMutexCtrl>(r);
    uint64_t me = pyl_thread_shared_owner_token(vm);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    if (c->state == 0) {
        c->state = 1;
        c->owner_token = me;
        c->depth = 1;
        return VAL_TRUE;
    }
    if (c->state == 1 && c->owner_token == me) {
        c->depth++;
        return VAL_TRUE;
    }
    if (!blocking)
        return VAL_FALSE;
    int wr = ts_park_wait(vm, *park, lk, to, [&] { return c->state == 0; });
    if (wr == 1) {
        c->state = 1;
        c->owner_token = me;
        c->depth = 1;
        return VAL_TRUE;
    }
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

static Value m_ts_sync_recursive_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "rlock.release", 0);
    SharedObj *s = ts_self_obj(vm, "rlock.release", SHARED_KIND_RECURSIVE_MUTEX);
    ThreadSharedRegion *r = ts_region_of(s);
    TsRecursiveMutexCtrl *c = ts_ctrl_of<TsRecursiveMutexCtrl>(r);
    uint64_t me = pyl_thread_shared_owner_token(vm);
    auto park = ts_get_park(r);
    bool bad = false;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        if (c->state != 1 || c->owner_token != me || c->depth == 0)
            bad = true;
        else {
            c->depth--;
            if (c->depth == 0) {
                c->owner_token = 0;
                c->state = 0;
                park->cv.notify_one();
            }
        }
    }
    if (bad)
        pyl_error(vm, EXC_RUNTIME, "release unlocked or unowned RecursiveMutex");
    return VAL_NONE;
}

static Value m_ts_sync_recursive_locked(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "rlock.locked", 0);
    SharedObj *s = ts_self_obj(vm, "rlock.locked", SHARED_KIND_RECURSIVE_MUTEX);
    ThreadSharedRegion *r = ts_region_of(s);
    TsRecursiveMutexCtrl *c = ts_ctrl_of<TsRecursiveMutexCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    return c->state != 0 ? VAL_TRUE : VAL_FALSE;
}

static Value m_ts_sync_spin_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    bool blocking = true;
    TsTimeout to;
    ts_sync_acquire_args(vm, args_base, nargs, "spinlock.acquire", blocking, to);
    SharedObj *s = ts_self_obj(vm, "spinlock.acquire", SHARED_KIND_SPINLOCK);
    ThreadSharedRegion *r = ts_region_of(s);
    TsSpinLockCtrl *c = ts_ctrl_of<TsSpinLockCtrl>(r);
    std::atomic_ref<uint32_t> st(c->state);
    uint64_t spins = 0;
    for (;;) {
        uint32_t s = st.load(std::memory_order_acquire);
        if (s == 0) {
            uint32_t exp = 0;
            if (st.compare_exchange_weak(exp, 1, std::memory_order_acq_rel, std::memory_order_acquire))
                return VAL_TRUE;
            continue;
        }
        if (!blocking)
            return VAL_FALSE;
        if (g_shutdown.load(std::memory_order_acquire))
            pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
        if (!to.infinite && std::chrono::steady_clock::now() >= to.deadline)
            return VAL_FALSE;
        // 竞争标记：1=仅持有，2=有等待者（release 见 2 才唤醒，避免无竞争 release 系统调用）
        if (s == 1) {
            uint32_t exp = 1;
            (void)st.compare_exchange_weak(exp, 2, std::memory_order_acq_rel, std::memory_order_acquire);
        }
        spins++;
        if (spins < 64) {
            ts_cpu_pause();
            continue;
        }
        if ((spins & 255) == 0)
            pyl_gc_poll(vm);
        uint32_t cur = st.load(std::memory_order_acquire);
        if (cur == 2) {
            uint32_t ms = 5;
            if (!to.infinite) {
                auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(to.deadline - std::chrono::steady_clock::now());
                if (rem.count() <= 0)
                    return VAL_FALSE;
                if (rem.count() < (int64_t)ms)
                    ms = (uint32_t)rem.count() ? (uint32_t)rem.count() : 1u;
            }
            ts_os_wait_u32(&c->state, 2, ms);
        } else if (cur == 1) {
            std::this_thread::yield();
        }
    }
}

static Value m_ts_sync_spin_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "spinlock.release", 0);
    SharedObj *s = ts_self_obj(vm, "spinlock.release", SHARED_KIND_SPINLOCK);
    ThreadSharedRegion *r = ts_region_of(s);
    TsSpinLockCtrl *c = ts_ctrl_of<TsSpinLockCtrl>(r);
    std::atomic_ref<uint32_t> st(c->state);
    uint32_t old = st.exchange(0, std::memory_order_acq_rel);
    if (old == 0)
        pyl_error(vm, EXC_RUNTIME, "release unlocked SpinLock");
    if (old == 2)
        ts_os_wake_u32_all(&c->state);
    return VAL_NONE;
}

static Value m_ts_sync_spin_locked(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "spinlock.locked", 0);
    SharedObj *s = ts_self_obj(vm, "spinlock.locked", SHARED_KIND_SPINLOCK);
    ThreadSharedRegion *r = ts_region_of(s);
    TsSpinLockCtrl *c = ts_ctrl_of<TsSpinLockCtrl>(r);
    return std::atomic_ref<uint32_t>(c->state).load(std::memory_order_acquire) != 0 ? VAL_TRUE : VAL_FALSE;
}

static Value m_ts_sync_sem_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    bool blocking = true;
    TsTimeout to;
    ts_sync_acquire_args(vm, args_base, nargs, "semaphore.acquire", blocking, to);
    SharedObj *s = ts_self_obj(vm, "semaphore.acquire", SHARED_KIND_SEMAPHORE);
    ThreadSharedRegion *r = ts_region_of(s);
    TsSemaphoreCtrl *c = ts_ctrl_of<TsSemaphoreCtrl>(r);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    if (c->count > 0) {
        c->count--;
        return VAL_TRUE;
    }
    if (!blocking)
        return VAL_FALSE;
    int wr = ts_park_wait(vm, *park, lk, to, [&] { return c->count > 0; });
    if (wr == 1) {
        c->count--;
        return VAL_TRUE;
    }
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

static Value m_ts_sync_sem_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    int64_t n = 1;
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "semaphore.release() takes at most 1 argument (%d given)", nargs - 1);
    if (nargs >= 2) {
        if (!v_as_int64(vm, ARG(1), &n))
            pyl_error(vm, EXC_TYPE, "semaphore release count must be an integer");
        if (n <= 0)
            pyl_error(vm, EXC_VALUE, "semaphore release count must be > 0");
    }
    SharedObj *s = ts_self_obj(vm, "semaphore.release", SHARED_KIND_SEMAPHORE);
    ThreadSharedRegion *r = ts_region_of(s);
    TsSemaphoreCtrl *c = ts_ctrl_of<TsSemaphoreCtrl>(r);
    auto park = ts_get_park(r);
    bool overflow = false;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        uint64_t add = (uint64_t)n;
        if (c->max_value && (uint64_t)n > c->max_value - c->count)
            overflow = true;
        else {
            c->count += add;
            if (add == 1)
                park->cv.notify_one();
            else
                park->cv.notify_all();
        }
    }
    if (overflow)
        pyl_error(vm, EXC_VALUE, "semaphore released too many times");
    return VAL_NONE;
}

static Value m_ts_sync_sem_value(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "semaphore.value", 0);
    SharedObj *s = ts_self_obj(vm, "semaphore.value", SHARED_KIND_SEMAPHORE);
    ThreadSharedRegion *r = ts_region_of(s);
    TsSemaphoreCtrl *c = ts_ctrl_of<TsSemaphoreCtrl>(r);
    auto park = ts_get_park(r);
    uint64_t v;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        v = c->count;
    }
    if (v > (uint64_t)INT64_MAX)
        return v_ptrv(bi_from_u64(vm, v));
    return pyl_int(vm, (int64_t)v);
}

static Value m_ts_sync_event_set(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "event.set", 0);
    SharedObj *s = ts_sync_event_self(vm, args_base, "event.set");
    ThreadSharedRegion *r = ts_region_of(s);
    TsEventCtrl *c = ts_ctrl_of<TsEventCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    if (s->kind == SHARED_KIND_EVENT_MANUAL) {
        c->set = 1;
        park->cv.notify_all();
    } else if (c->set == 0) {
        c->set = 1;
        park->cv.notify_one();
    }
    return VAL_NONE;
}

static Value m_ts_sync_event_clear(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "event.clear", 0);
    SharedObj *s = ts_sync_event_self(vm, args_base, "event.clear");
    ThreadSharedRegion *r = ts_region_of(s);
    TsEventCtrl *c = ts_ctrl_of<TsEventCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    c->set = 0;
    return VAL_NONE;
}

static Value m_ts_sync_event_is_set(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "event.is_set", 0);
    SharedObj *s = ts_sync_event_self(vm, args_base, "event.is_set");
    ThreadSharedRegion *r = ts_region_of(s);
    TsEventCtrl *c = ts_ctrl_of<TsEventCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    return c->set != 0 ? VAL_TRUE : VAL_FALSE;
}

static Value m_ts_sync_event_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    TsTimeout to = ts_sync_timeout_arg(vm, args_base, nargs, "event.wait");
    SharedObj *s = ts_sync_event_self(vm, args_base, "event.wait");
    ThreadSharedRegion *r = ts_region_of(s);
    TsEventCtrl *c = ts_ctrl_of<TsEventCtrl>(r);
    bool manual = (s->kind == SHARED_KIND_EVENT_MANUAL);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    if (c->set != 0) {
        if (!manual)
            c->set = 0;
        return VAL_TRUE;
    }
    int wr = ts_park_wait(vm, *park, lk, to, [&] { return c->set != 0; });
    if (wr == 1) {
        if (!manual)
            c->set = 0;
        return VAL_TRUE;
    }
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

static Value m_ts_sync_rw_read_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    bool blocking = true;
    TsTimeout to;
    ts_sync_acquire_args(vm, args_base, nargs, "rwlock.read_acquire", blocking, to);
    SharedObj *s = ts_self_obj(vm, "rwlock.read_acquire", SHARED_KIND_RWLOCK);
    ThreadSharedRegion *r = ts_region_of(s);
    TsRwLockCtrl *c = ts_ctrl_of<TsRwLockCtrl>(r);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    auto can_read = [&] { return !(c->state & TS_RW_STATE_WRITER_HELD) && c->waiting_writers == 0; };
    if (can_read()) {
        c->reader_count++;
        return VAL_TRUE;
    }
    if (!blocking)
        return VAL_FALSE;
    int wr = ts_park_wait(vm, *park, lk, to, can_read);
    if (wr == 1) {
        c->reader_count++;
        return VAL_TRUE;
    }
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

static Value m_ts_sync_rw_read_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "rwlock.read_release", 0);
    SharedObj *s = ts_self_obj(vm, "rwlock.read_release", SHARED_KIND_RWLOCK);
    ThreadSharedRegion *r = ts_region_of(s);
    TsRwLockCtrl *c = ts_ctrl_of<TsRwLockCtrl>(r);
    auto park = ts_get_park(r);
    bool bad = false;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        if (c->reader_count == 0)
            bad = true;
        else {
            c->reader_count--;
            if (c->reader_count == 0 && c->waiting_writers > 0)
                park->cv.notify_all();
        }
    }
    if (bad)
        pyl_error(vm, EXC_RUNTIME, "release unlocked read lock");
    return VAL_NONE;
}

template <typename ParkT> struct TsRwWriteGuard {
    std::unique_lock<std::mutex> &lk;
    TsRwLockCtrl *c = nullptr;
    ParkT *park = nullptr;
    bool active = true;
    ~TsRwWriteGuard() {
        if (!active)
            return;
        if (!lk.owns_lock())
            lk.lock();
        c->waiting_writers--;
        if (c->waiting_writers == 0)
            c->state &= ~TS_RW_STATE_WRITERS_WAIT;
        park->cv.notify_all();
    }
};

static Value m_ts_sync_rw_write_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    bool blocking = true;
    TsTimeout to;
    ts_sync_acquire_args(vm, args_base, nargs, "rwlock.write_acquire", blocking, to);
    SharedObj *s = ts_self_obj(vm, "rwlock.write_acquire", SHARED_KIND_RWLOCK);
    ThreadSharedRegion *r = ts_region_of(s);
    TsRwLockCtrl *c = ts_ctrl_of<TsRwLockCtrl>(r);
    uint64_t me = pyl_thread_shared_owner_token(vm);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    if (!(c->state & TS_RW_STATE_WRITER_HELD) && c->reader_count == 0 && c->waiting_writers == 0) {
        c->state |= TS_RW_STATE_WRITER_HELD;
        c->writer_owner = me;
        return VAL_TRUE;
    }
    if (!blocking)
        return VAL_FALSE;
    c->waiting_writers++;
    c->state |= TS_RW_STATE_WRITERS_WAIT;
    TsRwWriteGuard<std::remove_reference_t<decltype(*park)>> rwg{lk, c, park.get()};
    int wr = ts_park_wait(vm, *park, lk, to, [&] {
        return !(c->state & TS_RW_STATE_WRITER_HELD) && c->reader_count == 0;
    });
    rwg.active = false;
    if (wr == 1) {
        c->waiting_writers--;
        if (c->waiting_writers == 0)
            c->state &= ~TS_RW_STATE_WRITERS_WAIT;
        c->state |= TS_RW_STATE_WRITER_HELD;
        c->writer_owner = me;
        return VAL_TRUE;
    }
    c->waiting_writers--;
    if (c->waiting_writers == 0)
        c->state &= ~TS_RW_STATE_WRITERS_WAIT;
    park->cv.notify_all();
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

static Value m_ts_sync_rw_write_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "rwlock.write_release", 0);
    SharedObj *s = ts_self_obj(vm, "rwlock.write_release", SHARED_KIND_RWLOCK);
    ThreadSharedRegion *r = ts_region_of(s);
    TsRwLockCtrl *c = ts_ctrl_of<TsRwLockCtrl>(r);
    uint64_t me = pyl_thread_shared_owner_token(vm);
    auto park = ts_get_park(r);
    bool bad = false;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        if (!(c->state & TS_RW_STATE_WRITER_HELD) || c->writer_owner != me)
            bad = true;
        else {
            c->state &= ~TS_RW_STATE_WRITER_HELD;
            c->writer_owner = 0;
            park->cv.notify_all();
        }
    }
    if (bad)
        pyl_error(vm, EXC_RUNTIME, "release unlocked or unowned write lock");
    return VAL_NONE;
}

static Value m_ts_sync_cond_lock(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "condition.lock", 0);
    SharedObj *s = ts_self_obj(vm, "condition.lock", SHARED_KIND_CONDITION);
    ThreadSharedRegion *r = ts_region_of(s);
    TsConditionCtrl *cc = ts_ctrl_of<TsConditionCtrl>(r);
    uint64_t mid = cc->mutex_id;
    SharedObj *out = (SharedObj *)gc_alloc(vm, T_SHARED, sizeof(SharedObj));
    ts_handle_clear(out);
    ThreadSharedRegion *mr = nullptr;
    {
        TsRegistry &reg = ts_reg();
        std::lock_guard<std::mutex> lk(reg.mu);
        auto it = reg.by_id.find(mid);
        if (it != reg.by_id.end() && it->second && it->second->magic == TS_REGION_MAGIC) {
            mr = it->second;
            mr->refs++;
        }
    }
    if (!mr)
        pyl_error(vm, EXC_VALUE, "condition bound lock is gone");
    ts_handle_fill(out, mr);
    return v_ptrv(out);
}

// condition 绑定的 Mutex/RecursiveMutex：释放当前持有（recursive 保存并清深度）
static bool ts_cond_bound_release(VM &vm, ThreadSharedRegion *mr, uint64_t me, bool &rec, uint32_t &saved_depth) {
    (void)vm;
    rec = (mr->kind == SHARED_KIND_RECURSIVE_MUTEX);
    if (mr->kind != SHARED_KIND_MUTEX && !rec)
        return false;
    auto park = ts_get_park(mr);
    bool bad = false;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        if (mr->kind == SHARED_KIND_MUTEX) {
            TsMutexCtrl *c = ts_ctrl_of<TsMutexCtrl>(mr);
            if (c->state != 1)
                bad = true;
            else {
                c->state = 0;
                park->cv.notify_one();
            }
        } else {
            TsRecursiveMutexCtrl *c = ts_ctrl_of<TsRecursiveMutexCtrl>(mr);
            if (c->state != 1 || c->owner_token != me || c->depth == 0)
                bad = true;
            else {
                saved_depth = c->depth;
                c->state = 0;
                c->owner_token = 0;
                c->depth = 0;
                park->cv.notify_one();
            }
        }
    }
    return !bad;
}

// condition wait 重新获取绑定锁：1=成功，-1=shutdown，0=其他失败
static int ts_cond_bound_reacquire(VM &vm, ThreadSharedRegion *mr, uint64_t me, bool allow_poll = true) {
    auto park = ts_get_park(mr);
    std::unique_lock<std::mutex> lk(park->mu);
    TsTimeout inf;
    if (mr->kind == SHARED_KIND_RECURSIVE_MUTEX) {
        TsRecursiveMutexCtrl *c = ts_ctrl_of<TsRecursiveMutexCtrl>(mr);
        if (c->state == 1 && c->owner_token == me) {
            c->depth++;
            return 1;
        }
        int wr = ts_park_wait(vm, *park, lk, inf, [&] { return c->state == 0; }, allow_poll);
        if (wr == 1) {
            c->state = 1;
            c->owner_token = me;
            c->depth = 1;
            return 1;
        }
        return wr == -1 ? -1 : 0;
    }
    TsMutexCtrl *c = ts_ctrl_of<TsMutexCtrl>(mr);
    if (c->state == 0) {
        c->state = 1;
        return 1;
    }
    int wr = ts_park_wait(vm, *park, lk, inf, [&] { return c->state == 0; }, allow_poll);
    if (wr == 1) {
        c->state = 1;
        return 1;
    }
    return wr == -1 ? -1 : 0;
}

template <typename ParkT> struct TsCondWaiterGuard {
    TsConditionCtrl *cc = nullptr;
    ParkT *park = nullptr;
    bool active = true;
    ~TsCondWaiterGuard() {
        if (!active)
            return;
        std::lock_guard<std::mutex> lk(park->mu);
        if (cc->waiters > 0)
            cc->waiters--;
        if (cc->wake_credits > cc->waiters)
            cc->wake_credits = cc->waiters;
    }
};

struct TsCondRelockGuard {
    VM &vm;
    ThreadSharedRegion *mr = nullptr;
    uint64_t me = 0;
    bool rec = false;
    uint32_t saved_depth = 0;
    bool active = true;
    ~TsCondRelockGuard() {
        if (!active)
            return;
        try {
            int ra = ts_cond_bound_reacquire(vm, mr, me, false);
            if (ra == 1 && rec) {
                auto mpark = ts_get_park(mr);
                std::lock_guard<std::mutex> lk(mpark->mu);
                TsRecursiveMutexCtrl *mc = ts_ctrl_of<TsRecursiveMutexCtrl>(mr);
                if (mc->state == 1 && mc->owner_token == me)
                    mc->depth = saved_depth;
            }
        } catch (...) {
        }
    }
};

static Value m_ts_sync_cond_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    TsTimeout to = ts_sync_timeout_arg(vm, args_base, nargs, "condition.wait");
    SharedObj *s = ts_self_obj(vm, "condition.wait", SHARED_KIND_CONDITION);
    ThreadSharedRegion *r = ts_region_of(s);
    TsConditionCtrl *cc = ts_ctrl_of<TsConditionCtrl>(r);
    ThreadSharedRegion *mr = nullptr;
    {
        TsRegistry &reg = ts_reg();
        std::lock_guard<std::mutex> lk(reg.mu);
        auto it = reg.by_id.find(cc->mutex_id);
        if (it != reg.by_id.end() && it->second && it->second->magic == TS_REGION_MAGIC)
            mr = it->second;
    }
    if (!mr)
        pyl_error(vm, EXC_VALUE, "condition bound lock is gone");
    uint64_t me = pyl_thread_shared_owner_token(vm);
    auto park = ts_get_park(r);
    uint64_t captured = 0;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        captured = cc->seq;
        cc->waiters++;
    }
    TsCondWaiterGuard<std::remove_reference_t<decltype(*park)>> cwg{cc, park.get()};
    bool rec = false;
    uint32_t saved_depth = 0;
    if (!ts_cond_bound_release(vm, mr, me, rec, saved_depth))
        pyl_error(vm, EXC_RUNTIME, "cannot wait on un-acquired Condition lock");
    TsCondRelockGuard crg{vm, mr, me, rec, saved_depth};
    int wr = 0;
    {
        std::unique_lock<std::mutex> lk(park->mu);
        wr = ts_park_wait(vm, *park, lk, to, [&] { return cc->seq != captured || cc->wake_credits > 0; });
        if (wr == 1 && cc->seq == captured && cc->wake_credits > 0)
            cc->wake_credits--;
        else if (wr == 1 && cc->seq != captured && cc->wake_credits > 0)
            park->cv.notify_one();
        if (cc->waiters > 0)
            cc->waiters--;
        if (cc->wake_credits > cc->waiters)
            cc->wake_credits = cc->waiters;
        cwg.active = false;
    }
    crg.active = false;
    int ra = ts_cond_bound_reacquire(vm, mr, me);
    if (ra == 1 && rec) {
        auto mpark = ts_get_park(mr);
        std::lock_guard<std::mutex> lk(mpark->mu);
        TsRecursiveMutexCtrl *mc = ts_ctrl_of<TsRecursiveMutexCtrl>(mr);
        if (mc->state == 1 && mc->owner_token == me)
            mc->depth = saved_depth;
    }
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    if (ra == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    if (ra != 1)
        pyl_error(vm, EXC_RUNTIME, "condition lock reacquire failed");
    if (wr == 1)
        return VAL_TRUE;
    return VAL_FALSE;
}

static Value m_ts_sync_cond_notify(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    int64_t n = 1;
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "condition.notify() takes at most 1 argument (%d given)", nargs - 1);
    if (nargs >= 2) {
        if (!v_as_int64(vm, ARG(1), &n))
            pyl_error(vm, EXC_TYPE, "condition notify count must be an integer");
        if (n < 0)
            pyl_error(vm, EXC_VALUE, "condition notify count must be >= 0");
    }
    SharedObj *s = ts_self_obj(vm, "condition.notify", SHARED_KIND_CONDITION);
    ThreadSharedRegion *r = ts_region_of(s);
    TsConditionCtrl *cc = ts_ctrl_of<TsConditionCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    if (n > 0 && cc->waiters > cc->wake_credits) {
        uint64_t avail = (uint64_t)(cc->waiters - cc->wake_credits);
        uint64_t grant = (uint64_t)n < avail ? (uint64_t)n : avail;
        cc->wake_credits += grant;
        if (grant == 1) {
            park->cv.notify_one();
        } else if (grant >= 64) {
            park->cv.notify_all();
        } else {
            for (uint64_t i = 0; i < grant; i++)
                park->cv.notify_one();
        }
    }
    return VAL_NONE;
}

static Value m_ts_sync_cond_notify_all(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "condition.notify_all", 0);
    SharedObj *s = ts_self_obj(vm, "condition.notify_all", SHARED_KIND_CONDITION);
    ThreadSharedRegion *r = ts_region_of(s);
    TsConditionCtrl *cc = ts_ctrl_of<TsConditionCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    cc->seq++;
    cc->wake_credits = 0;
    park->cv.notify_all();
    return VAL_NONE;
}

template <typename ParkT> struct TsBarrierWaitGuard {
    std::unique_lock<std::mutex> &lk;
    TsBarrierCtrl *c = nullptr;
    ParkT *park = nullptr;
    bool active = true;
    ~TsBarrierWaitGuard() {
        if (!active)
            return;
        if (!lk.owns_lock())
            lk.lock();
        if (c->waiting > 0)
            c->waiting--;
        c->arrived = 0;
        c->broken = 1;
        c->generation++;
        park->cv.notify_all();
    }
};

static Value m_ts_sync_barrier_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    TsTimeout to = ts_sync_timeout_arg(vm, args_base, nargs, "barrier.wait");
    SharedObj *s = ts_self_obj(vm, "barrier.wait", SHARED_KIND_BARRIER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsBarrierCtrl *c = ts_ctrl_of<TsBarrierCtrl>(r);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    if (c->broken)
        return VAL_FALSE;
    uint32_t idx = c->arrived++;
    if (c->arrived == c->parties) {
        c->arrived = 0;
        c->generation++;
        park->cv.notify_all();
        return pyl_int(vm, (int64_t)idx);
    }
    uint32_t mygen = c->generation;
    c->waiting++;
    TsBarrierWaitGuard<std::remove_reference_t<decltype(*park)>> bwg{lk, c, park.get()};
    int wr = ts_park_wait(vm, *park, lk, to, [&] { return c->broken != 0 || c->generation != mygen; });
    bwg.active = false;
    if (wr == 1) {
        bool broken = c->broken != 0;
        c->waiting--;
        if (broken)
            return VAL_FALSE;
        return pyl_int(vm, (int64_t)idx);
    }
    // 超时或 shutdown：标记 broken 唤醒其他等待者
    c->waiting--;
    c->arrived = 0;
    c->broken = 1;
    c->generation++;
    park->cv.notify_all();
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

static Value m_ts_sync_barrier_reset(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "barrier.reset", 0);
    SharedObj *s = ts_self_obj(vm, "barrier.reset", SHARED_KIND_BARRIER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsBarrierCtrl *c = ts_ctrl_of<TsBarrierCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    if (c->waiting == 0) {
        c->arrived = 0;
        c->broken = 0;
        c->generation++;
    } else {
        c->arrived = 0;
        c->broken = 1;
        c->generation++;
        park->cv.notify_all();
    }
    return VAL_NONE;
}

static Value m_ts_sync_barrier_parties(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "barrier.parties", 0);
    SharedObj *s = ts_self_obj(vm, "barrier.parties", SHARED_KIND_BARRIER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsBarrierCtrl *c = ts_ctrl_of<TsBarrierCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    return pyl_int(vm, (int64_t)c->parties);
}

static Value m_ts_sync_barrier_broken(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "barrier.broken", 0);
    SharedObj *s = ts_self_obj(vm, "barrier.broken", SHARED_KIND_BARRIER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsBarrierCtrl *c = ts_ctrl_of<TsBarrierCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    return c->broken != 0 ? VAL_TRUE : VAL_FALSE;
}

static Value m_ts_sync_latch_count_down(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    int64_t n = 1;
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "latch.count_down() takes at most 1 argument (%d given)", nargs - 1);
    if (nargs >= 2) {
        if (!v_as_int64(vm, ARG(1), &n))
            pyl_error(vm, EXC_TYPE, "latch count_down value must be an integer");
        if (n <= 0)
            pyl_error(vm, EXC_VALUE, "latch count_down value must be > 0");
    }
    SharedObj *s = ts_self_obj(vm, "latch.count_down", SHARED_KIND_LATCH);
    ThreadSharedRegion *r = ts_region_of(s);
    TsLatchCtrl *c = ts_ctrl_of<TsLatchCtrl>(r);
    auto park = ts_get_park(r);
    bool bad = false;
    {
        std::lock_guard<std::mutex> lk(park->mu);
        if ((uint64_t)n > (uint64_t)c->remaining)
            bad = true;
        else {
            c->remaining -= (uint32_t)n;
            if (c->remaining == 0)
                park->cv.notify_all();
        }
    }
    if (bad)
        pyl_error(vm, EXC_VALUE, "latch count_down exceeds remaining count");
    return VAL_NONE;
}

static Value m_ts_sync_latch_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    TsTimeout to = ts_sync_timeout_arg(vm, args_base, nargs, "latch.wait");
    SharedObj *s = ts_self_obj(vm, "latch.wait", SHARED_KIND_LATCH);
    ThreadSharedRegion *r = ts_region_of(s);
    TsLatchCtrl *c = ts_ctrl_of<TsLatchCtrl>(r);
    auto park = ts_get_park(r);
    std::unique_lock<std::mutex> lk(park->mu);
    if (c->remaining == 0)
        return VAL_TRUE;
    int wr = ts_park_wait(vm, *park, lk, to, [&] { return c->remaining == 0; });
    if (wr == 1)
        return VAL_TRUE;
    lk.unlock();
    if (wr == -1)
        pyl_error(vm, EXC_RUNTIME, "thread_shared is shutting down");
    return VAL_FALSE;
}

static Value m_ts_sync_latch_count(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "latch.count", 0);
    SharedObj *s = ts_self_obj(vm, "latch.count", SHARED_KIND_LATCH);
    ThreadSharedRegion *r = ts_region_of(s);
    TsLatchCtrl *c = ts_ctrl_of<TsLatchCtrl>(r);
    auto park = ts_get_park(r);
    std::lock_guard<std::mutex> lk(park->mu);
    return pyl_int(vm, (int64_t)c->remaining);
}

static Value m_ts_sync_counter_load(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ts_sync_check_call(vm, nargs, "counter.load", 0);
    SharedObj *s = ts_self_obj(vm, "counter.load", SHARED_KIND_COUNTER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsCounterCtrl *c = ts_ctrl_of<TsCounterCtrl>(r);
    int64_t v = std::atomic_ref<int64_t>(c->value).load(std::memory_order_seq_cst);
    return pyl_int(vm, v);
}

static Value m_ts_sync_counter_store(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "counter.store() missing required argument 'value'");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "counter.store() takes 1 argument (%d given)", nargs - 1);
    int64_t v = 0;
    if (!v_as_int64(vm, ARG(1), &v))
        pyl_error(vm, EXC_TYPE, "counter value must be an integer");
    SharedObj *s = ts_self_obj(vm, "counter.store", SHARED_KIND_COUNTER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsCounterCtrl *c = ts_ctrl_of<TsCounterCtrl>(r);
    std::atomic_ref<int64_t>(c->value).store(v, std::memory_order_seq_cst);
    return VAL_NONE;
}

static Value m_ts_sync_counter_add(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "counter.add() takes at most 1 argument (%d given)", nargs - 1);
    int64_t delta = 1;
    if (nargs >= 2) {
        if (!v_as_int64(vm, ARG(1), &delta))
            pyl_error(vm, EXC_TYPE, "counter delta must be an integer");
    }
    SharedObj *s = ts_self_obj(vm, "counter.add", SHARED_KIND_COUNTER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsCounterCtrl *c = ts_ctrl_of<TsCounterCtrl>(r);
    int64_t oldv = std::atomic_ref<int64_t>(c->value).fetch_add(delta, std::memory_order_seq_cst);
    return pyl_int(vm, oldv);
}

static Value m_ts_sync_counter_exchange(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 2)
        pyl_error(vm, EXC_TYPE, "counter.exchange() missing required argument 'value'");
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "counter.exchange() takes 1 argument (%d given)", nargs - 1);
    int64_t v = 0;
    if (!v_as_int64(vm, ARG(1), &v))
        pyl_error(vm, EXC_TYPE, "counter value must be an integer");
    SharedObj *s = ts_self_obj(vm, "counter.exchange", SHARED_KIND_COUNTER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsCounterCtrl *c = ts_ctrl_of<TsCounterCtrl>(r);
    int64_t oldv = std::atomic_ref<int64_t>(c->value).exchange(v, std::memory_order_seq_cst);
    return pyl_int(vm, oldv);
}

static Value m_ts_sync_counter_cas(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 3)
        pyl_error(vm, EXC_TYPE, "counter.cas() missing required arguments 'old' and 'new'");
    if (nargs > 3)
        pyl_error(vm, EXC_TYPE, "counter.cas() takes 2 arguments (%d given)", nargs - 1);
    int64_t oldv = 0, newv = 0;
    if (!v_as_int64(vm, ARG(1), &oldv) || !v_as_int64(vm, ARG(2), &newv))
        pyl_error(vm, EXC_TYPE, "counter cas values must be integers");
    SharedObj *s = ts_self_obj(vm, "counter.cas", SHARED_KIND_COUNTER);
    ThreadSharedRegion *r = ts_region_of(s);
    TsCounterCtrl *c = ts_ctrl_of<TsCounterCtrl>(r);
    bool ok = std::atomic_ref<int64_t>(c->value).compare_exchange_strong(oldv, newv,
                                                                          std::memory_order_seq_cst);
    return ok ? VAL_TRUE : VAL_FALSE;
}

#undef TSARG

} // namespace

// ---------------- 对外入口（pyl.h 声明） ----------------
void pyl_thread_shared_region_release(void *region) {
    if (!region)
        return;
    ThreadSharedRegion *r = (ThreadSharedRegion *)region;
    std::vector<ThreadSharedRegion *> dead;
    {
        TsRegistry &reg = ts_reg();
        std::lock_guard<std::mutex> lk(reg.mu);
        if (r->magic != TS_REGION_MAGIC)
            return;
        if (r->refs == 0)
            return;
        r->refs--;
        if (r->refs == 0)
            ts_detach_dead_locked(reg, r, dead);
    }
    for (ThreadSharedRegion *d : dead)
        ts_free_region(d);
}

uint64_t pyl_thread_shared_new_owner_token(void) {
    // 单调递增，0 保留；64 位进程内不可能回绕复用。
    uint64_t t = g_next_owner_token.fetch_add(1, std::memory_order_relaxed);
    if (t == 0)
        t = g_next_owner_token.fetch_add(1, std::memory_order_relaxed);
    return t;
}

uint64_t pyl_thread_shared_owner_token(VM &vm) {
    FiberCore *co = vm.co ? vm.co : &vm.main_co;
    if (co->owner_token == 0)
        co->owner_token = pyl_thread_shared_new_owner_token();
    return co->owner_token;
}

void pyl_thread_shared_shutdown(void) {
    g_shutdown.store(true, std::memory_order_release);
    // 广播所有 live 等待节点：阻塞在同步原语上的线程尽快醒来返回 RuntimeError。
    std::vector<std::shared_ptr<TsWaitPark>> parks;
    {
        TsRegistry &reg = ts_reg();
        std::lock_guard<std::mutex> lk(reg.mu);
        parks.reserve(reg.parks.size());
        for (auto &kv : reg.parks)
            parks.push_back(kv.second);
    }
    for (auto &p : parks) {
        if (!p)
            continue;
        std::lock_guard<std::mutex> lk(p->mu);
        p->cv.notify_all();
    }
}
void pyl_thread_shared_clear_shutdown(void) { g_shutdown.store(false, std::memory_order_release); }

uint64_t pyl_thread_shared_map_count(SharedObj *s) {
    if (!s || s->kind != SHARED_KIND_MAP || !s->data)
        return 0;
    TsMapLock lk(s->data);
    return *(uint32_t *)(s->data + TS_MAP_COUNT_OFF);
}

Value pyl_thread_shared_map_get(VM &vm, Value block, Value key, Value def, bool has_def) {
    SharedObj *s = ts_map_from_value(vm, block, "get");
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    ts_map_bytes_arg(vm, key, &kp, &kl, "get", "key");
    bool found = false;
    std::string val;
    {
        TsMapLock lk(s->data);
        TsMapBucket *b = ts_map_find_locked(s, kp, kl, ts_map_hash(kp, kl));
        if (b) {
            found = true;
            val.assign((const char *)s->data + b->val_off, b->val_len);
        }
    }
    if (found) {
        // GC 分配放在锁外：避免持锁期间触发 GC/终结器重入共享表
        Bytes *by = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + (uint32_t)val.size());
        by->len = (uint32_t)val.size();
        by->hash = 0;
        if (!val.empty())
            memcpy(by->data, val.data(), val.size());
        return v_ptrv(by);
    }
    if (!has_def) {
        Str *r = pyl_repr(vm, key);
        pyl_error(vm, EXC_KEY, "%s", r->data);
    }
    return def;
}

void pyl_thread_shared_map_set(VM &vm, Value block, Value key, Value value) {
    SharedObj *s = ts_map_from_value(vm, block, "put");
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    const uint8_t *vp = nullptr;
    uint32_t vl = 0;
    ts_map_bytes_arg(vm, key, &kp, &kl, "put", "key");
    ts_map_bytes_arg(vm, value, &vp, &vl, "put", "value");
    int rc = 0;
    {
        TsMapLock lk(s->data);
        rc = ts_map_set_locked(s, kp, kl, vp, vl);
    }
    if (rc == 1)
        pyl_error(vm, EXC_MEMORY, "shared map arena full");
    if (rc == 2)
        pyl_error(vm, EXC_MEMORY, "shared map bucket capacity full");
}

bool pyl_thread_shared_map_del(VM &vm, Value block, Value key) {
    SharedObj *s = ts_map_from_value(vm, block, "delete");
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    ts_map_bytes_arg(vm, key, &kp, &kl, "delete", "key");
    bool ok = false;
    {
        TsMapLock lk(s->data);
        ok = ts_map_del_locked(s, kp, kl, ts_map_hash(kp, kl));
    }
    return ok;
}

bool pyl_thread_shared_map_contains(VM &vm, Value block, Value key) {
    SharedObj *s = ts_map_from_value(vm, block, "contains");
    const uint8_t *kp = nullptr;
    uint32_t kl = 0;
    ts_map_bytes_arg(vm, key, &kp, &kl, "contains", "key");
    bool found = false;
    {
        TsMapLock lk(s->data);
        found = ts_map_find_locked(s, kp, kl, ts_map_hash(kp, kl)) != nullptr;
    }
    return found;
}

static const char *ts_kind_attr_name(uint32_t kind) {
    switch (kind) {
    case SHARED_KIND_BUFFER:
        return "buffer";
    case SHARED_KIND_ARRAY:
        return "array";
    case SHARED_KIND_QUEUE:
        return "queue";
    case SHARED_KIND_MAP:
        return "map";
    case SHARED_KIND_MUTEX:
        return "mutex";
    case SHARED_KIND_RWLOCK:
        return "rwlock";
    case SHARED_KIND_RECURSIVE_MUTEX:
        return "recursive_mutex";
    case SHARED_KIND_SPINLOCK:
        return "spinlock";
    case SHARED_KIND_SEMAPHORE:
        return "semaphore";
    case SHARED_KIND_EVENT_MANUAL:
        return "event_manual";
    case SHARED_KIND_EVENT_AUTO:
        return "event_auto";
    case SHARED_KIND_CONDITION:
        return "condition";
    case SHARED_KIND_BARRIER:
        return "barrier";
    case SHARED_KIND_LATCH:
        return "latch";
    case SHARED_KIND_COUNTER:
        return "counter";
    default:
        return "other";
    }
}

bool pyl_thread_shared_getattr(VM &vm, SharedObj *s, Str *name, Value *out) {
    if (!s || !name)
        return false;
    if (str_eq(name, pyl_str_c(vm, "kind"))) {
        const char *kn = ts_kind_attr_name(s->kind);
        *out = v_ptrv(pyl_str_new(vm, kn, (uint32_t)strlen(kn), false));
        return true;
    }
    if (s->kind == SHARED_KIND_MAP) {
        ThreadSharedRegion *r = ts_region_of(s);
        if (str_eq(name, pyl_str_c(vm, "capacity"))) {
            *out = pyl_int(vm, (int64_t)r->elem_count);
            return true;
        }
        if (str_eq(name, pyl_str_c(vm, "arena_size"))) {
            uint64_t off = ts_map_arena_off(r);
            *out = pyl_int(vm, (int64_t)(r->data_bytes - off));
            return true;
        }
    }
    if (s->kind == SHARED_KIND_QUEUE) {
        if (str_eq(name, pyl_str_c(vm, "capacity"))) {
            *out = pyl_int(vm, (int64_t)s->len);
            return true;
        }
        if (str_eq(name, pyl_str_c(vm, "slot_size"))) {
            ThreadSharedRegion *r = ts_region_of(s);
            *out = pyl_int(vm, (int64_t)r->slot_size);
            return true;
        }
    }
    if (s->kind == SHARED_KIND_ARRAY) {
        if (str_eq(name, pyl_str_c(vm, "typecode"))) {
            char c = (char)s->tc;
            *out = v_ptrv(pyl_str_new(vm, &c, 1, false));
            return true;
        }
        if (str_eq(name, pyl_str_c(vm, "itemsize"))) {
            *out = pyl_int(vm, (int64_t)mv_itemsize_of(s->tc));
            return true;
        }
    }
    if (str_eq(name, pyl_str_c(vm, "name"))) {
        ThreadSharedRegion *r = ts_region_of(s);
        if (r && r->name[0])
            *out = v_ptrv(pyl_str_new(vm, r->name, (uint32_t)strlen(r->name), false));
        else
            *out = VAL_NONE;
        return true;
    }
    return false;
}

void rt_register_thread_shared(VM &vm) {
    // 关闭标志的复位在 pyl_threads_shutdown 完成 join 后执行（见 channel.cpp），
    // 不在每个新 VM 注册期无条件复位，避免与并发 shutdown/运行中的线程竞态。
    Module *m = (Module *)v_ptr(native_register_module(vm, "_thread_shared"));
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "create_buffer", n_ts_create_buffer);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "create_array", n_ts_create_array);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "create_queue", n_ts_create_queue);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "create_map", n_ts_create_map);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "create_mutex", n_ts_create_mutex);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "create_recursive_mutex", n_ts_create_recursive_mutex);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "create_rwlock", n_ts_create_rwlock);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "create_spinlock", n_ts_create_spinlock);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "create_semaphore", n_ts_create_semaphore);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "create_event", n_ts_create_event);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "create_condition", n_ts_create_condition);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "create_barrier", n_ts_create_barrier);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "create_latch", n_ts_create_latch);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "create_counter", n_ts_create_counter);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "open", n_ts_open);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "attach", n_ts_attach);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "region_id", n_ts_region_id);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "unlink", n_ts_unlink);
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), "stats", n_ts_stats);
}

void rt_register_thread_shared_methods(VM &vm) {
    reg_method(vm, PK_SHARED, "view", m_ts_view);
    reg_method(vm, PK_SHARED, "read", m_ts_read);
    reg_method(vm, PK_SHARED, "write", m_ts_write);
    reg_method(vm, PK_SHARED, "fill", m_ts_fill);
    reg_method(vm, PK_SHARED, "load_i64", m_ts_load_i64);
    reg_method(vm, PK_SHARED, "load_i32", m_ts_load_i32);
    reg_method(vm, PK_SHARED, "load_f64", m_ts_load_f64);
    reg_method(vm, PK_SHARED, "store_i64", m_ts_store_i64);
    reg_method(vm, PK_SHARED, "store_i32", m_ts_store_i32);
    reg_method(vm, PK_SHARED, "store_f64", m_ts_store_f64);
    reg_method(vm, PK_SHARED, "add_i64", m_ts_add_i64);
    reg_method(vm, PK_SHARED, "cas_i64", m_ts_cas_i64);
    reg_method(vm, PK_SHARED, "exchange_i64", m_ts_exchange_i64);
    reg_method(vm, PK_SHARED, "load", m_ts_arr_load);
    reg_method(vm, PK_SHARED, "store", m_ts_arr_store);
    reg_method(vm, PK_SHARED, "add", m_ts_arr_add);
    reg_method(vm, PK_SHARED, "cas", m_ts_arr_cas);
    reg_method(vm, PK_SHARED, "reserve", m_ts_reserve);
    reg_method(vm, PK_SHARED, "acquire", m_ts_acquire);
    reg_method(vm, PK_SHARED, "commit", m_ts_commit);
    reg_method(vm, PK_SHARED, "abort", m_ts_abort);
    reg_method(vm, PK_SHARED, "release", m_ts_release);
    reg_method(vm, PK_SHARED, "put", m_ts_put);
    reg_method(vm, PK_SHARED, "recv", m_ts_recv);
    reg_method(vm, PK_SHARED, "qsize", m_ts_qsize);
    reg_method(vm, PK_SHARED, "empty", m_ts_empty);
    reg_method(vm, PK_SHARED, "full", m_ts_full);
    reg_method(vm, PK_SHARED, "_token_state", m_ts_token_state);
    reg_method(vm, PK_SHARED, "_slot_view", m_ts_slot_view);
    // SharedMap 方法（键/值接受 bytes-like 或 str；str 按 UTF-8 自动转换）
    // 注意：put 与 Queue 共用方法名，由 m_ts_put 按 self.kind 分派，不在此重复登记
    reg_method(vm, PK_SHARED, "get", m_ts_map_get);
    reg_method(vm, PK_SHARED, "get_str", m_ts_map_get_str);
    reg_method(vm, PK_SHARED, "delete", m_ts_map_delete);
    reg_method(vm, PK_SHARED, "contains", m_ts_map_contains);
    reg_method(vm, PK_SHARED, "size", m_ts_map_size);
    reg_method(vm, PK_SHARED, "clear", m_ts_map_clear);
    reg_method(vm, PK_SHARED, "keys", m_ts_map_keys);
    reg_method(vm, PK_SHARED, "values", m_ts_map_values);
    reg_method(vm, PK_SHARED, "items", m_ts_map_items);
    // 数值辅助（重叠名 load_i64/load_i32/load_f64/store_i64/store_i32/store_f64/add_i64
    // 已在 Buffer 方法里按 self.kind 分派到 map；其余名直接登记 map 实现）
    reg_method(vm, PK_SHARED, "load_i8", m_ts_map_load_i8);
    reg_method(vm, PK_SHARED, "store_i8", m_ts_map_store_i8);
    reg_method(vm, PK_SHARED, "add_i8", m_ts_map_add_i8);
    reg_method(vm, PK_SHARED, "load_i16", m_ts_map_load_i16);
    reg_method(vm, PK_SHARED, "store_i16", m_ts_map_store_i16);
    reg_method(vm, PK_SHARED, "add_i16", m_ts_map_add_i16);
    reg_method(vm, PK_SHARED, "add_i32", m_ts_map_add_i32);
    reg_method(vm, PK_SHARED, "load_u8", m_ts_map_load_u8);
    reg_method(vm, PK_SHARED, "store_u8", m_ts_map_store_u8);
    reg_method(vm, PK_SHARED, "add_u8", m_ts_map_add_u8);
    reg_method(vm, PK_SHARED, "load_u16", m_ts_map_load_u16);
    reg_method(vm, PK_SHARED, "store_u16", m_ts_map_store_u16);
    reg_method(vm, PK_SHARED, "add_u16", m_ts_map_add_u16);
    reg_method(vm, PK_SHARED, "load_u32", m_ts_map_load_u32);
    reg_method(vm, PK_SHARED, "store_u32", m_ts_map_store_u32);
    reg_method(vm, PK_SHARED, "add_u32", m_ts_map_add_u32);
    reg_method(vm, PK_SHARED, "load_u64", m_ts_map_load_u64);
    reg_method(vm, PK_SHARED, "store_u64", m_ts_map_store_u64);
    reg_method(vm, PK_SHARED, "add_u64", m_ts_map_add_u64);
    reg_method(vm, PK_SHARED, "load_f32", m_ts_map_load_f32);
    reg_method(vm, PK_SHARED, "store_f32", m_ts_map_store_f32);
    reg_method(vm, PK_SHARED, "add_f32", m_ts_map_add_f32);
    reg_method(vm, PK_SHARED, "add_f64", m_ts_map_add_f64);
    // 同步原语内部方法（下划线前缀避免覆盖 Buffer/Array/Queue/Map 同名方法）
    reg_method(vm, PK_SHARED, "_sync_mutex_acquire", m_ts_sync_mutex_acquire);
    reg_method(vm, PK_SHARED, "_sync_mutex_release", m_ts_sync_mutex_release);
    reg_method(vm, PK_SHARED, "_sync_mutex_locked", m_ts_sync_mutex_locked);
    reg_method(vm, PK_SHARED, "_sync_recursive_acquire", m_ts_sync_recursive_acquire);
    reg_method(vm, PK_SHARED, "_sync_recursive_release", m_ts_sync_recursive_release);
    reg_method(vm, PK_SHARED, "_sync_recursive_locked", m_ts_sync_recursive_locked);
    reg_method(vm, PK_SHARED, "_sync_spin_acquire", m_ts_sync_spin_acquire);
    reg_method(vm, PK_SHARED, "_sync_spin_release", m_ts_sync_spin_release);
    reg_method(vm, PK_SHARED, "_sync_spin_locked", m_ts_sync_spin_locked);
    reg_method(vm, PK_SHARED, "_sync_sem_acquire", m_ts_sync_sem_acquire);
    reg_method(vm, PK_SHARED, "_sync_sem_release", m_ts_sync_sem_release);
    reg_method(vm, PK_SHARED, "_sync_sem_value", m_ts_sync_sem_value);
    reg_method(vm, PK_SHARED, "_sync_event_set", m_ts_sync_event_set);
    reg_method(vm, PK_SHARED, "_sync_event_clear", m_ts_sync_event_clear);
    reg_method(vm, PK_SHARED, "_sync_event_is_set", m_ts_sync_event_is_set);
    reg_method(vm, PK_SHARED, "_sync_event_wait", m_ts_sync_event_wait);
    reg_method(vm, PK_SHARED, "_sync_rw_read_acquire", m_ts_sync_rw_read_acquire);
    reg_method(vm, PK_SHARED, "_sync_rw_read_release", m_ts_sync_rw_read_release);
    reg_method(vm, PK_SHARED, "_sync_rw_write_acquire", m_ts_sync_rw_write_acquire);
    reg_method(vm, PK_SHARED, "_sync_rw_write_release", m_ts_sync_rw_write_release);
    reg_method(vm, PK_SHARED, "_sync_cond_wait", m_ts_sync_cond_wait);
    reg_method(vm, PK_SHARED, "_sync_cond_notify", m_ts_sync_cond_notify);
    reg_method(vm, PK_SHARED, "_sync_cond_notify_all", m_ts_sync_cond_notify_all);
    reg_method(vm, PK_SHARED, "_sync_cond_lock", m_ts_sync_cond_lock);
    reg_method(vm, PK_SHARED, "_sync_barrier_wait", m_ts_sync_barrier_wait);
    reg_method(vm, PK_SHARED, "_sync_barrier_reset", m_ts_sync_barrier_reset);
    reg_method(vm, PK_SHARED, "_sync_barrier_parties", m_ts_sync_barrier_parties);
    reg_method(vm, PK_SHARED, "_sync_barrier_broken", m_ts_sync_barrier_broken);
    reg_method(vm, PK_SHARED, "_sync_latch_count_down", m_ts_sync_latch_count_down);
    reg_method(vm, PK_SHARED, "_sync_latch_wait", m_ts_sync_latch_wait);
    reg_method(vm, PK_SHARED, "_sync_latch_count", m_ts_sync_latch_count);
    reg_method(vm, PK_SHARED, "_sync_counter_load", m_ts_sync_counter_load);
    reg_method(vm, PK_SHARED, "_sync_counter_store", m_ts_sync_counter_store);
    reg_method(vm, PK_SHARED, "_sync_counter_add", m_ts_sync_counter_add);
    reg_method(vm, PK_SHARED, "_sync_counter_exchange", m_ts_sync_counter_exchange);
    reg_method(vm, PK_SHARED, "_sync_counter_cas", m_ts_sync_counter_cas);
}

// ---- 内部 C++ Queue 槽环复用接口（fiber executor 任务队列；不暴露脚本 API）----
static void ts_internal_fake_obj(SharedObj &s, ThreadSharedRegion *r) {
    memset(&s, 0, sizeof(s));
    s.region = r;
    s.data = (uint8_t *)r + r->data_off;
    s.kind = SHARED_KIND_QUEUE;
    s.tc = 'B';
    s.len = r->cap;
}

void *pyl_ts_internal_queue_create(VM &vm, uint32_t req_capacity, uint32_t slot_size) {
    if (req_capacity < 1 || req_capacity > (1u << 20))
        pyl_error(vm, EXC_VALUE, "executor queue capacity must be in [1, 2^20]");
    if (slot_size < 8 || slot_size > 0x3FFFFFFFu)
        pyl_error(vm, EXC_VALUE, "executor queue slot_size must be >= 8 and < 1 GiB");
    uint32_t cap = 1;
    while (cap < req_capacity)
        cap <<= 1;
    uint64_t stride64 = align_up64((uint64_t)TS_QUEUE_SLOT_HDR + (uint64_t)slot_size, 64);
    if (stride64 > 0xFFFFFFFFull)
        pyl_error(vm, EXC_VALUE, "executor queue slot_size too large");
    uint64_t data_bytes = (uint64_t)TS_QUEUE_CTRL_BYTES + (uint64_t)cap * stride64;
    ThreadSharedRegion *r = ts_alloc_region(vm, SHARED_KIND_QUEUE, 1, 0, slot_size, cap, (uint32_t)stride64,
                                            data_bytes, nullptr);
    r->tc = 'B';
    ts_register_region(vm, r, false);
    return r;
}

void pyl_ts_internal_queue_destroy(void *queue) {
    if (!queue)
        return;
    ThreadSharedRegion *r = (ThreadSharedRegion *)queue;
    if (r->magic != TS_REGION_MAGIC)
        return;
    pyl_thread_shared_region_release(r);
}

int pyl_ts_internal_queue_push(void *queue, const uint8_t *data, uint32_t len) {
    if (!queue)
        return 1;
    ThreadSharedRegion *r = (ThreadSharedRegion *)queue;
    if (r->magic != TS_REGION_MAGIC)
        return 1;
    if (len > r->slot_size)
        return 2;
    SharedObj s;
    ts_internal_fake_obj(s, r);
    uint64_t pos = 0;
    if (ts_q_reserve_try(&s, r, &pos) != 0)
        return 1;
    uint8_t *slot = ts_q_slot(&s, r, pos);
    if (len && data)
        memcpy(ts_q_slot_data(slot), data, len);
    if (!ts_q_commit_pos(&s, r, pos, len, false)) {
        ts_q_commit_pos(&s, r, pos, 0, true);
        return 1;
    }
    return 0;
}

int pyl_ts_internal_queue_pop(void *queue, std::string &out) {
    if (!queue)
        return 1;
    ThreadSharedRegion *r = (ThreadSharedRegion *)queue;
    if (r->magic != TS_REGION_MAGIC)
        return 1;
    SharedObj s;
    ts_internal_fake_obj(s, r);
    uint64_t pos = 0;
    uint32_t len = 0;
    if (ts_q_acquire_try(&s, r, &pos, &len) != 0)
        return 1;
    uint8_t *slot = ts_q_slot(&s, r, pos);
    out.assign((const char *)ts_q_slot_data(slot), (size_t)len);
    ts_q_release_pos(&s, r, pos);
    return 0;
}

} // namespace pyl

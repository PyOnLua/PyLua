#pragma once

#include "thread_shared.h"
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

namespace pyl {

struct TsWaitPark {
    std::mutex mu;
    std::condition_variable cv;
};

struct TsRegistry {
    std::mutex mu;
    std::unordered_map<uint64_t, ThreadSharedRegion *> by_id;
    std::unordered_map<std::string, ThreadSharedRegion *> by_name;
    std::unordered_map<uint64_t, std::shared_ptr<TsWaitPark>> parks;
    uint64_t next_id = 1;
};

struct TsTimeout {
    bool infinite = true;
    std::chrono::steady_clock::time_point deadline{};
};

#define TSARG(i) (vm.co->vs.slots[args_base + (i)])
#define ts_self_obj(vm_, who_, kind_) ts_self_obj_impl((vm_), args_base, (who_), (kind_))

static inline uint64_t align_up64(uint64_t v, uint64_t a) { return (v + (a - 1)) & ~(a - 1); }
static inline ThreadSharedRegion *ts_region_of(SharedObj *s) { return (ThreadSharedRegion *)s->region; }
template <class T> static inline T *ts_ctrl_of(ThreadSharedRegion *r) { return (T *)((uint8_t *)r + r->data_off); }
static inline bool ts_shared_sync_kind_ok(uint32_t kind) { return pyl_shared_kind_is_sync(kind); }

static inline void ts_cpu_pause() {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
    __asm__ __volatile__("pause" ::: "memory");
#elif defined(__aarch64__) || defined(__arm__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
}

TsRegistry &ts_reg();
extern std::atomic<bool> g_shutdown;
extern std::atomic<uint64_t> g_next_owner_token;

int ts_os_wait_u32(uint32_t *addr, uint32_t expected, uint32_t timeout_ms);
void ts_os_wake_u32_all(uint32_t *addr);
void ts_free_region(ThreadSharedRegion *r);
std::shared_ptr<TsWaitPark> ts_get_park(ThreadSharedRegion *r);
void ts_detach_dead_locked(TsRegistry &reg, ThreadSharedRegion *r, std::vector<ThreadSharedRegion *> &dead);
ThreadSharedRegion *ts_alloc_region(VM &vm, uint32_t kind, uint32_t elem_size, uint32_t elem_count,
                                    uint32_t slot_size, uint32_t cap, uint32_t stride, uint64_t data_bytes,
                                    const char *name);
void ts_register_region(VM &vm, ThreadSharedRegion *r, bool has_name, uint64_t bind_mutex_id = 0,
                        ThreadSharedRegion *bind_mutex = nullptr);
void ts_handle_clear(SharedObj *s);
void ts_handle_fill(SharedObj *s, ThreadSharedRegion *r);

Value ts_get_kw(VM &vm, Handle<Dict> kw, const char *key);
void ts_apply_kw(VM &vm, Value *slot, Handle<Dict> kw, const char *key, const char *who);
void ts_apply_one_kw(VM &vm, Value *slot, Handle<Dict> kw, const char *key, const char *who);
void ts_reject_other_kw(VM &vm, Handle<Dict> kw, const char *const *keys, size_t nkeys, const char *who);
bool ts_name_arg(VM &vm, Value v, char out[96], const char *who);
Str *ts_need_str(VM &vm, Value v, const char *who);
void ts_bytes_arg(VM &vm, Value v, const uint8_t **p, uint32_t *n, const char *who);
bool ts_tc_ok(char c);

TsTimeout ts_parse_timeout(VM &vm, Value v);
SharedObj *ts_self_obj_impl(VM &vm, uint32_t args_base, const char *who, uint32_t want_kind);
bool ts_self_is_map(VM &vm, uint32_t args_base, int nargs);

// Queue 无锁辅助
static inline uint64_t ts_seq_free(uint64_t pos) { return 4ull * pos; }
static inline uint64_t ts_seq_reserved(uint64_t pos) { return 4ull * pos + 1ull; }
static inline uint64_t ts_seq_committing(uint64_t pos) { return 4ull * pos + 2ull; }
static inline uint64_t ts_seq_ready(uint64_t pos) { return 4ull * pos + 3ull; }
static inline uint8_t *ts_q_enq_ptr(SharedObj *s) { return s->data + TS_QUEUE_ENQ_OFF; }
static inline uint8_t *ts_q_deq_ptr(SharedObj *s) { return s->data + TS_QUEUE_DEQ_OFF; }
static inline uint8_t *ts_q_slot(SharedObj *s, ThreadSharedRegion *r, uint64_t pos) {
    return s->data + TS_QUEUE_CTRL_BYTES + (pos & (uint64_t)(r->cap - 1)) * (uint64_t)r->stride;
}
static inline uint8_t *ts_q_slot_data(uint8_t *slot) { return slot + TS_QUEUE_SLOT_HDR; }
static inline uint32_t *ts_q_push_seq_ptr(SharedObj *s) { return (uint32_t *)(s->data + TS_QUEUE_PUSH_SEQ_OFF); }
static inline uint32_t *ts_q_pop_seq_ptr(SharedObj *s) { return (uint32_t *)(s->data + TS_QUEUE_POP_SEQ_OFF); }
static inline uint32_t *ts_q_waiters_c_ptr(SharedObj *s) { return (uint32_t *)(s->data + TS_QUEUE_WAITERS_C_OFF); }
static inline uint32_t *ts_q_waiters_p_ptr(SharedObj *s) { return (uint32_t *)(s->data + TS_QUEUE_WAITERS_P_OFF); }

void ts_q_notify_consumers(SharedObj *s);
void ts_q_notify_producers(SharedObj *s);
int ts_q_reserve_try(SharedObj *s, ThreadSharedRegion *r, uint64_t *out_pos);
int ts_q_acquire_try(SharedObj *s, ThreadSharedRegion *r, uint64_t *out_pos, uint32_t *out_len);
bool ts_q_commit_pos(SharedObj *s, ThreadSharedRegion *r, uint64_t pos, uint32_t len, bool aborted);
bool ts_q_release_pos(SharedObj *s, ThreadSharedRegion *r, uint64_t pos);

struct TsSlotGuard {
    SharedObj *s = nullptr;
    ThreadSharedRegion *r = nullptr;
    uint64_t pos = 0;
    int mode = 0;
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
            pyl_gc_poll(vm);
        }
    }
}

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
        lk.unlock();
        if (allow_poll)
            pyl_gc_poll(vm);
        lk.lock();
    }
}

void ts_sync_acquire_args(VM &vm, uint32_t args_base, int nargs, const char *who, bool &blocking, TsTimeout &to);
TsTimeout ts_sync_timeout_arg(VM &vm, uint32_t args_base, int nargs, const char *who);
void ts_sync_check_call(VM &vm, int nargs, const char *who, int max_args);

// 跨 TU 原生工厂与方法
Value n_ts_create_buffer(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_ts_create_array(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_ts_create_queue(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_ts_create_map(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_ts_create_mutex(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_ts_create_recursive_mutex(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_ts_create_rwlock(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_ts_create_spinlock(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_ts_create_semaphore(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_ts_create_event(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_ts_create_condition(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_ts_create_barrier(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_ts_create_latch(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value n_ts_create_counter(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);

Value m_ts_view(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_ts_read(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_write(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_fill(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_load_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_ts_load_i32(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_ts_load_f64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_ts_store_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_ts_store_i32(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_ts_store_f64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_ts_add_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_ts_cas_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_exchange_i64(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_arr_load(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_arr_store(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_arr_add(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_arr_cas(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);

Value m_ts_reserve(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_ts_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_ts_commit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_abort(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_put(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_ts_recv(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_ts_qsize(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_empty(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_full(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_token_state(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_slot_view(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);

Value ts_map_num_load_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint32_t width, uint8_t kind,
                           const char *who);
Value ts_map_num_store_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint32_t width, uint8_t kind,
                            const char *who);
Value ts_map_num_add_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint32_t width, uint8_t kind,
                          const char *who);
Value m_ts_map_put(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_map_get(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_ts_map_get_str(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value m_ts_map_delete(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_map_contains(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_map_size(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_map_clear(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_map_keys(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_map_values(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_map_items(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_map_load_i8(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_store_i8(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_add_i8(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_load_i16(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_store_i16(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_add_i16(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_add_i32(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_load_u8(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_store_u8(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_add_u8(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_load_u16(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_store_u16(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_add_u16(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_load_u32(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_store_u32(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_add_u32(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_load_u64(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_store_u64(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_add_u64(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_load_f32(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_store_f32(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_add_f32(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
Value m_ts_map_add_f64(VM &vm, uint32_t ab, int nargs, Handle<Dict> kw);
uint64_t ts_map_arena_off(const ThreadSharedRegion *r);

Value m_ts_sync_mutex_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_mutex_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_mutex_locked(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_recursive_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_recursive_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_recursive_locked(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_spin_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_spin_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_spin_locked(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_sem_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_sem_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_sem_value(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_event_set(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_event_clear(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_event_is_set(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_event_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_rw_read_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_rw_read_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_rw_write_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_rw_write_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_cond_lock(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_cond_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_cond_notify(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_cond_notify_all(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_barrier_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_barrier_reset(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_barrier_parties(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_barrier_broken(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_latch_count_down(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_latch_wait(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_latch_count(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_counter_load(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_counter_store(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_counter_add(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_counter_exchange(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);
Value m_ts_sync_counter_cas(VM &vm, uint32_t args_base, int nargs, Handle<Dict>);

void *pyl_ts_internal_queue_create(VM &vm, uint32_t req_capacity, uint32_t slot_size);
void pyl_ts_internal_queue_destroy(void *queue);
int pyl_ts_internal_queue_push(void *queue, const uint8_t *data, uint32_t len);
int pyl_ts_internal_queue_pop(void *queue, std::string &out);

} // namespace pyl

// ts_queue.cpp — thread_shared Vyukov MPMC Queue 实现与内部执行器队列
#include "thread_shared_internal.h"

namespace pyl {
void ts_q_notify_consumers(SharedObj *s) {
    uint32_t *seqp = ts_q_push_seq_ptr(s);
    std::atomic_ref<uint32_t> seq(*seqp);
    seq.fetch_add(1, std::memory_order_seq_cst);
    std::atomic_ref<uint32_t> waiters(*ts_q_waiters_c_ptr(s));
    if (waiters.load(std::memory_order_seq_cst) != 0)
        ts_os_wake_u32_all(seqp);
}

// 槽归还（release 或消费者跳过 tombstone）后唤醒等待空位的生产者。
void ts_q_notify_producers(SharedObj *s) {
    uint32_t *seqp = ts_q_pop_seq_ptr(s);
    std::atomic_ref<uint32_t> seq(*seqp);
    seq.fetch_add(1, std::memory_order_seq_cst);
    std::atomic_ref<uint32_t> waiters(*ts_q_waiters_p_ptr(s));
    if (waiters.load(std::memory_order_seq_cst) != 0)
        ts_os_wake_u32_all(seqp);
}

// 0=reserved（pos 已推进 enq）；1=full
int ts_q_reserve_try(SharedObj *s, ThreadSharedRegion *r, uint64_t *out_pos) {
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
int ts_q_acquire_try(SharedObj *s, ThreadSharedRegion *r, uint64_t *out_pos, uint32_t *out_len) {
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

bool ts_q_commit_pos(SharedObj *s, ThreadSharedRegion *r, uint64_t pos, uint32_t len, bool aborted) {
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

bool ts_q_release_pos(SharedObj *s, ThreadSharedRegion *r, uint64_t pos) {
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

Value n_ts_create_queue(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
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


// ---------------- Queue 方法 ----------------
// non-reentrant: 仅分配整数与元组，无用户代码/GC 点。
static Value ts_make_slot_tuple(VM &vm, Value mv, uint64_t pos) {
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

Value m_ts_reserve(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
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

Value m_ts_acquire(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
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

Value m_ts_commit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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

Value m_ts_abort(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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

Value m_ts_release(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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

Value m_ts_put(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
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

Value m_ts_recv(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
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

Value m_ts_qsize(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "qsize() takes no arguments");
    SharedObj *s = ts_self_obj(vm, "qsize", SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    uint64_t n = 0;
    ts_q_counts(s, r, &n);
    return pyl_int(vm, (int64_t)n);
}

Value m_ts_empty(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "empty() takes no arguments");
    SharedObj *s = ts_self_obj(vm, "empty", SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    uint64_t n = 0;
    ts_q_counts(s, r, &n);
    return n == 0 ? VAL_TRUE : VAL_FALSE;
}

Value m_ts_full(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    if (nargs > 1)
        pyl_error(vm, EXC_TYPE, "full() takes no arguments");
    SharedObj *s = ts_self_obj(vm, "full", SHARED_KIND_QUEUE);
    ThreadSharedRegion *r = ts_region_of(s);
    uint64_t n = 0;
    ts_q_counts(s, r, &n);
    return n >= r->cap ? VAL_TRUE : VAL_FALSE;
}

Value m_ts_token_state(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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

Value m_ts_slot_view(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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

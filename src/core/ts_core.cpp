// ts_core.cpp — thread_shared 注册表、区域分配、基础入口与方法注册
#include "thread_shared_internal.h"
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
TsRegistry &ts_reg() {
    // 故意泄漏到进程结束（避免静态析构顺序问题）；region 内存由 OS 回收。
    static TsRegistry *r = new TsRegistry();
    return *r;
}

std::atomic<bool> g_shutdown{false};
std::atomic<uint64_t> g_next_owner_token{1};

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
int ts_os_wait_u32(uint32_t *addr, uint32_t expected, uint32_t timeout_ms) {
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

void ts_os_wake_u32_all(uint32_t *addr) {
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
void ts_free_region(ThreadSharedRegion *r) {
    void *raw = r->raw_alloc;
    r->raw_alloc = nullptr;
    r->magic = 0;
    free(raw);
}

std::shared_ptr<TsWaitPark> ts_get_park(ThreadSharedRegion *r) {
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
void ts_detach_dead_locked(TsRegistry &reg, ThreadSharedRegion *r,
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

ThreadSharedRegion *ts_alloc_region(VM &vm, uint32_t kind, uint32_t elem_size, uint32_t elem_count,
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

void ts_register_region(VM &vm, ThreadSharedRegion *r, bool has_name, uint64_t bind_mutex_id,
                        ThreadSharedRegion *bind_mutex) {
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

void ts_handle_clear(SharedObj *s) {
    s->region = nullptr;
    s->data = nullptr;
    s->off = 0;
    s->len = 0;
    s->kind = 0;
    s->tc = 'B';
    s->flags = 0;
    s->pad = 0;
}

void ts_handle_fill(SharedObj *s, ThreadSharedRegion *r) {
    s->region = r;
    s->data = (uint8_t *)r + r->data_off;
    s->off = r->data_off;
    s->kind = r->kind;
    s->tc = r->tc;
    s->len = r->kind == SHARED_KIND_QUEUE ? r->cap : r->elem_count;
}

// ---------------- 参数辅助 ----------------
#define TSARG(i) (vm.co->vs.slots[args_base + (i)])

Value ts_get_kw(VM &vm, Handle<Dict> kw, const char *key) {
    if (!kw || kw->elive == 0)
        return VAL_UNDEF;
    Value out = VAL_UNDEF;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, key), &out))
        return out;
    return VAL_UNDEF;
}

void ts_apply_kw(VM &vm, Value *slot, Handle<Dict> kw, const char *key, const char *who) {
    Value kv = ts_get_kw(vm, kw, key);
    if (kv != VAL_UNDEF) {
        if (*slot != VAL_UNDEF)
            pyl_error(vm, EXC_TYPE, "%s() got multiple values for argument '%s'", who, key);
        *slot = kv;
    }
}

// 只接受一个关键字参数的调用点：未知键报 TypeError，不允许静默忽略
void ts_apply_one_kw(VM &vm, Value *slot, Handle<Dict> kw, const char *key, const char *who) {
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

void ts_reject_other_kw(VM &vm, Handle<Dict> kw, const char *const *keys, size_t nkeys, const char *who) {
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

bool ts_name_arg(VM &vm, Value v, char out[96], const char *who) {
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

Str *ts_need_str(VM &vm, Value v, const char *who) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_STR))
        pyl_error(vm, EXC_TYPE, "%s expects str, not %s", who, pyl_type_name(vm, v));
    return (Str *)v_ptr(v);
}

void ts_bytes_arg(VM &vm, Value v, const uint8_t **p, uint32_t *n, const char *who) {
    if (!(v_is_ptr(v) && (v_ptr(v)->tt == T_BYTES || v_ptr(v)->tt == T_BYTEARRAY || v_ptr(v)->tt == T_MEMVIEW)))
        pyl_error(vm, EXC_TYPE, "%s expects bytes, bytearray or memoryview, not '%s'", who, pyl_type_name(vm, v));
    if (!pyl_buffer_view(vm, v, p, n))
        pyl_error(vm, EXC_TYPE, "%s expects a bytes-like object", who);
}

bool ts_tc_ok(char c) {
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


TsTimeout ts_parse_timeout(VM &vm, Value v) {
    if (v == VAL_UNDEF || v == VAL_NONE)
        return TsTimeout{};
    double d;
    if (!v_as_double(vm, v, &d)) {
        if (v_is_bigint(v))
            pyl_error(vm, EXC_OVERFLOW, "int too large to convert to float");
        pyl_error(vm, EXC_TYPE, "timeout must be a number or None, not %s", pyl_type_name(vm, v));
    }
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

SharedObj *ts_self_obj_impl(VM &vm, uint32_t args_base, const char *who, uint32_t want_kind) {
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

bool ts_self_is_map(VM &vm, uint32_t args_base, int nargs) {
    if (nargs < 1)
        return false;
    Value sv = vm.co->vs.slots[args_base];
    return v_is_ptr(sv) && v_ptr(sv)->tt == T_SHARED && ((SharedObj *)v_ptr(sv))->kind == SHARED_KIND_MAP;
}


void ts_sync_acquire_args(VM &vm, uint32_t args_base, int nargs, const char *who, bool &blocking,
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

TsTimeout ts_sync_timeout_arg(VM &vm, uint32_t args_base, int nargs, const char *who) {
    if (nargs > 2)
        pyl_error(vm, EXC_TYPE, "%s() takes at most 1 argument (%d given)", who, nargs - 1);
    if (nargs >= 2) {
        Value tv = vm.co->vs.slots[args_base + 1];
        return ts_parse_timeout(vm, tv);
    }
    return TsTimeout{};
}

void ts_sync_check_call(VM &vm, int nargs, const char *who, int max_args) {
    if (nargs > max_args + 1)
        pyl_error(vm, EXC_TYPE, "%s() takes at most %d argument%s (%d given)", who, max_args, max_args == 1 ? "" : "s",
                  nargs - 1);
}


Value n_ts_open(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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

Value n_ts_attach(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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

Value n_ts_region_id(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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

Value n_ts_unlink(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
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

Value n_ts_stats(VM &vm, uint32_t, int nargs, Handle<Dict>) {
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
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "regions"), pyl_int(vm, (int64_t)regions));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "named"), pyl_int(vm, (int64_t)named));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "allocated_bytes"),
                 pyl_int(vm, (int64_t)total_alloc));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "data_bytes"), pyl_int(vm, (int64_t)total_data));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "overhead_bytes"),
                 pyl_int(vm, (int64_t)(total_alloc - total_data)));
    Dict *by_kind = pyl_new_dict(vm);
    for (uint32_t k = 0; k <= SHARED_KIND_COUNTER; ++k) {
        const KindAgg &ka = kinds[k];
        if (!ka.count)
            continue;
        Dict *e = pyl_new_dict(vm);
        dict_set_str_internal(vm, ::pyl::root_arg(vm, e), pyl_str_c(vm, "count"), pyl_int(vm, (int64_t)ka.count));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, e), pyl_str_c(vm, "allocated_bytes"),
                     pyl_int(vm, (int64_t)ka.allocated));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, e), pyl_str_c(vm, "data_bytes"),
                     pyl_int(vm, (int64_t)ka.data));
        dict_set_str_internal(vm, ::pyl::root_arg(vm, by_kind), pyl_str_c(vm, ts_kind_name(k)), v_ptrv(e));
    }
    dict_set_str_internal(vm, ::pyl::root_arg(vm, d), pyl_str_c(vm, "by_kind"), v_ptrv(by_kind));
    return v_ptrv(d);
}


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


} // namespace pyl

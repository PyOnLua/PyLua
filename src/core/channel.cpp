// channel.cpp — threads 模块底座：Lua 式单线程多 universe 并发。

#include "../pyl.h"
#include "../runtime/stdlib_internal.h"
#include "fiber_event.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>
#ifdef _WIN32
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace pyl {

namespace {

#define TARG(i) (vm.co->vs.slots[ab + (i)])
#define TNARG(n)                                                                                                       \
    do {                                                                                                               \
        if (nargs < (n))                                                                                               \
            pyl_error(vm, EXC_TYPE, "missing argument");                                                               \
    } while (0)

// ---------------- 实体 ----
// owned 字节消息：跨线程队列不再套 std::string（encode 结果直接入队、recv 直接解析）。
struct MsgBuf {
    char *p = nullptr;
    uint32_t n = 0;
    MsgBuf() = default;
    MsgBuf(char *pp, uint32_t nn) : p(pp), n(nn) {}
    MsgBuf(const MsgBuf &) = delete;
    MsgBuf &operator=(const MsgBuf &) = delete;
    MsgBuf(MsgBuf &&o) noexcept : p(o.p), n(o.n) {
        o.p = nullptr;
        o.n = 0;
    }
    MsgBuf &operator=(MsgBuf &&o) noexcept {
        if (this != &o) {
            free(p);
            p = nullptr;
            n = 0;
            p = o.p;
            n = o.n;
            o.p = nullptr;
            o.n = 0;
        }
        return *this;
    }
    ~MsgBuf() {
        free(p);
        p = nullptr;
        n = 0;
    }
};
struct FiberWakeTarget {
    std::shared_ptr<ExternalEventQueue> q;
    uint64_t fiber_id = 0;
    uint32_t fiber_gen = 0;
    void *aio_wake = nullptr;
};

struct WakeBatch {
    std::vector<void *> aio;
    std::vector<FiberWakeTarget> fiber;
    void fire() {
        for (const FiberWakeTarget &fw : fiber) {
            if (fw.q && fw.fiber_id)
                pyl_event_queue_post(*fw.q, fw.fiber_id, fw.fiber_gen, (uint8_t)FiberEventType::WAKE, 0, 0, 0);
            if (fw.aio_wake) {
                pyl_aio_wake(fw.aio_wake);
                pyl_aio_wake_unref(fw.aio_wake);
            }
        }
        fiber.clear();
        for (void *w : aio) {
            pyl_aio_wake(w);
            pyl_aio_wake_unref(w);
        }
        aio.clear();
    }
};

struct ChanImpl {
    // 通道自身锁/条件变量：发送/接收只在本通道上等待，不再共用全局 g_m + g_chan_cv.notify_all
    // （多通道互不阻塞；单通道唤醒只触发本通道等待者）。状态字段受 mu 保护。
    std::mutex mu;
    std::condition_variable cv_not_empty; // 接收方等待数据/关闭/写端结束
    std::condition_variable cv_not_full;  // 有界发送方等待腾位
    std::atomic<uint32_t> seq{0};         // 状态变化序号：等待前短自旋，命中活跃对端免 OS 睡眠
    std::deque<MsgBuf> q; // serialize 编码消息（owned malloc 缓冲）
    size_t cap = 0;       // 0 = 无界
    bool closed = false;
    int refs = 0;                   // 存活 T_CHANNEL 句柄数（g_m 保护；0 → 摘链待删）
    int ops = 0;                    // 在途收发/等待操作数（g_m 保护；dead 后等 ops 归零才 delete）
    bool dead = false;              // 已从 g_chans 摘链（g_m 保护）
    std::vector<void *> wait_wakes; // 多个等待 VM 的唤醒句柄（旧版单槽互相覆盖 → 挂死；mu 保护）
    std::vector<FiberWakeTarget> fiber_wakes;
    // 写端生命周期绑定（Rust-mpsc 型，防写端死亡挂死读者）：spawn 绑定 +1 / 线程结束 -1
    int writers = 0;
    bool ever_bound = false;
    ~ChanImpl() {
        for (void *h : wait_wakes)
            pyl_aio_wake_unref(h);
        for (const FiberWakeTarget &fw : fiber_wakes)
            if (fw.aio_wake)
                pyl_aio_wake_unref(fw.aio_wake);
    }
};

struct ThreadImpl;
static void thread_detach_impl(ThreadImpl *t); // 定义在 thread_body 后（析构兜底）

struct ThreadImpl {
#ifdef _WIN32
    HANDLE th = nullptr; // 原生线程句柄（std::thread 构造失败会终止进程；原生 API 返回错误码）
#else
    pthread_t th;
    bool th_valid = false;
#endif
    bool done = false;
    bool ok = false; // true: 文本=结果编码；false: 文本=异常文本
    bool daemon = false;
    bool seized = false; // shutdown 已接管（完成路径不再触碰；实体不释放）
    bool started = false;
    // 结果编码 / 异常文本。
    char *buf = nullptr;
    const char *text = "";
    size_t len = 0;
    ~ThreadImpl() {
        for (void *h : wait_wakes)
            pyl_aio_wake_unref(h);
        for (const FiberWakeTarget &fw : fiber_wakes)
            if (fw.aio_wake)
                pyl_aio_wake_unref(fw.aio_wake);
        free(buf);
        buf = nullptr;
        thread_detach_impl(this);
    }
    int refs = 0;
    std::vector<void *> wait_wakes; // 多个 ajoin 等待 VM 的唤醒句柄
    std::vector<FiberWakeTarget> fiber_wakes;
};
static bool thread_joinable_impl(ThreadImpl *t);
static void thread_join_impl(ThreadImpl *t);

// 进程级注册表（g_m 仅保护注册表/refs/ops/dead 与 ThreadImpl 状态；通道数据用各自 mu/cv）
std::mutex g_m;
std::condition_variable g_thread_cv; // join 等待（线程完成通知）
std::map<int, ChanImpl *> g_chans;
std::map<int, ThreadImpl *> g_threads;
uint64_t g_next_id = 1;

// 调用方须持 g_m：正 int 域回绕分配并跳过在用 cid/tid，防 INT_MAX 自增溢出 UB/撞号（M27）
static int alloc_next_id_locked() {
    for (uint64_t tries = 0; tries < 0x7FFFFFFFull; tries++) {
        uint64_t cand = g_next_id++;
        if (cand > 0x7FFFFFFFull) {
            g_next_id = 1;
            cand = 1;
        }
        int id = (int)cand;
        if (!g_chans.count(id) && !g_threads.count(id))
            return id;
    }
    return -1;
}

ChanImpl *chan_find(int cid) {
    auto it = g_chans.find(cid);
    return it == g_chans.end() ? nullptr : it->second;
}
ThreadImpl *thread_find(int tid) {
    auto it = g_threads.find(tid);
    return it == g_threads.end() ? nullptr : it->second;
}
// 通道在途操作引用：g_m 下查表并 ++ops，操作结束后 --ops；dead 且 ops==0 时由释放方 delete。
// 等待方在 cv.wait 期间不持 g_m，ops 保证实体不会在等待中被 shutdown/unref 释放。
ChanImpl *chan_acquire(int cid) {
    std::lock_guard<std::mutex> g(g_m);
    ChanImpl *c = chan_find(cid);
    if (c)
        c->ops++;
    return c;
}
void chan_release(ChanImpl *c) {
    bool del = false;
    {
        std::lock_guard<std::mutex> g(g_m);
        if (c->ops > 0)
            c->ops--;
        if (c->ops == 0 && c->dead)
            del = true;
    }
    if (del)
        delete c;
}
static inline void cpu_relax() {
#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#else
    std::this_thread::yield();
#endif
}
// 唤醒句柄集合：登记去重；通知时整批取走（锁内调用，锁外逐个 pyl_aio_wake）
static void wake_add(std::vector<void *> &v, void *h) {
    if (!h)
        return;
    if (std::find(v.begin(), v.end(), h) != v.end())
        return;
    pyl_aio_wake_ref(h);
    v.push_back(h);
}
static void wake_take(std::vector<void *> &v, std::vector<void *> &out) {
    for (void *h : v) // nogc: 所有权从 wait_wakes 移交至 out
        out.push_back(h);
    v.clear();
}
static void fiber_wake_add(std::vector<FiberWakeTarget> &v, const std::shared_ptr<ExternalEventQueue> &q, uint64_t fid,
                           uint32_t fgen, void *aio_wake) {
    if (!q || !fid)
        return;
    for (const FiberWakeTarget &fw : v) {
        if (fw.q.get() == q.get() && fw.fiber_id == fid && fw.fiber_gen == fgen)
            return;
    }
    if (aio_wake)
        pyl_aio_wake_ref(aio_wake);
    v.push_back(FiberWakeTarget{q, fid, fgen, aio_wake});
}
static void fiber_wake_take(std::vector<FiberWakeTarget> &v, std::vector<FiberWakeTarget> &out) {
    for (const FiberWakeTarget &fw : v)
        out.push_back(fw);
    v.clear();
}

// ---------------- 句柄构造（先分配对象、后取引用） ----
Value mk_chan_handle(VM &vm, int cid) {
    Channel *ch = (Channel *)gc_alloc(vm, T_CHANNEL, sizeof(Channel));
    ch->cid = 0;
    {
        std::lock_guard<std::mutex> g(g_m);
        ChanImpl *c = chan_find(cid);
        if (!c)
            return VAL_NONE;
        c->refs++;
        ch->cid = (int32_t)cid;
    }
    return v_ptrv(ch);
}
// reserved：调用方已在锁内为这个句柄预留了引用（n_spawn——子线程的完成路径与句柄构造竞争）
Value mk_thread_handle(VM &vm, int tid, bool reserved) {
    ThreadH *th = (ThreadH *)gc_alloc(vm, T_THREAD, sizeof(ThreadH));
    th->tid = 0;
    {
        std::lock_guard<std::mutex> g(g_m);
        ThreadImpl *t = thread_find(tid);
        if (!t)
            return VAL_NONE;
        if (!reserved)
            t->refs++;
        th->tid = (int32_t)tid;
    }
    return v_ptrv(th);
}

// ---------------- 线程体（独立 universe） ----
// 子 VM 内执行 threads.__th_main(mod, qual, args_ser, cids)
struct WorkerCtx {
    const std::string *mod;
    const std::string *qual;
    const std::string *args_ser;
    const std::vector<int> *cids;
    const std::string *script_dir;
    Value exc;         // worker_str：待转文本的异常值
    Str *text;         // 失败文案（子 VM 内；vm_destroy 前有效）
    Bytes *result;     // 成功结果编码（v4 bytes；子 VM 内；vm_destroy 前有效）
    const char *fixed; // 非 null＝以固定文案失败（不进子 VM 转文本）
    bool ok;           // true＝result 是结果编码；false＝text 是异常文本
};

// 引导子 VM + 调 __th_main。任何抛错（分配失败/脚本异常）上抛到 pyl_pcall_native 落点
static void worker_run(VM &vm, void *ud) {
    WorkerCtx &c = *(WorkerCtx *)ud;
    if (!c.script_dir->empty())
        pyl_set_script_dir(vm, c.script_dir->c_str());
    pyl_run_threads_module(vm);
    Value th_main = VAL_NONE;
    Value mv;
    if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "threads"), &mv) && v_is_ptr(mv) &&
        v_ptr(mv)->tt == T_MODULE)
        dict_get_str_internal(vm, ::pyl::root_arg(vm, ((Module *)v_ptr(mv))->globals), pyl_str_c(vm, "__th_main"), &th_main);
    if (!(v_is_ptr(th_main) && v_ptr(th_main)->tt == T_FUNCTION)) {
        c.fixed = "threads module unavailable in child VM";
        return;
    }
    List *cl = pyl_new_list(vm);
    Value argv[4] = {v_ptrv(pyl_str_raw(vm, c.mod->data(), (uint32_t)c.mod->size())),
                     v_ptrv(pyl_str_raw(vm, c.qual->data(), (uint32_t)c.qual->size())),
                     v_ptrv(pyl_new_bytes(vm, c.args_ser->data(), (uint32_t)c.args_ser->size())), v_ptrv(cl)};
    for (int cid : *c.cids)
        list_push(vm, cl, pyl_int(vm, cid));
    // 传不钉：argv 只作为实参传出（pyl_call 入口先压栈成根）——无需 pin
    Value out = pyl_call(vm, th_main, argv, 4); // 异常直接上抛（落点在外层 thread_body）
    // 结果必须是 v4 编码 bytes（__th_main 返回 serialize.dumps(...)）。
    if (!v_is_ptr(out) || v_ptr(out)->tt != T_BYTES) {
        c.fixed = "thread result is not bytes";
        c.ok = false;
        return;
    }
    c.result = (Bytes *)v_ptr(out);
    c.text = nullptr;
    c.ok = true;
}

// 异常转文本：str(异常实例)。__str__ 可再抛，由外层落点接住
static void worker_str(VM &vm, void *ud) {
    WorkerCtx &c = *(WorkerCtx *)ud;
    Root<Value> p(vm, c.exc);
    c.text = pyl_strvalue(vm, c.exc);
}

struct ThreadStart {
    std::string mod, qual, args_ser, script_dir;
    std::vector<int> cids;
    ThreadImpl *ti;
};

static void run_task_on_vm(VM *vm, ThreadStart *a) {
    WorkerCtx c{&a->mod, &a->qual, &a->args_ser, &a->cids, &a->script_dir, VAL_NONE, nullptr, nullptr, nullptr, false};
    ThreadImpl *ti = a->ti;
    // 结果/异常文本落缓冲。🔴 须在 vm_destroy 之前调：c.text/c.result 指向子 VM 内对象
    char *local_buf = nullptr;
    const char *local_text = "";
    size_t local_len = 0;
    bool local_ok = false;
    auto store_text = [&]() {
        if (c.fixed) {
            local_text = c.fixed;
            local_len = strlen(c.fixed);
            local_ok = false;
            return;
        }
        const char *src = "";
        size_t n = 0;
        if (c.ok) {
            if (c.result) {
                src = c.result->data;
                n = c.result->len;
            }
        } else if (c.text) {
            src = c.text->data;
            n = c.text->len;
        }
        local_buf = (char *)malloc(n + 1);
        if (local_buf) {
            if (n)
                memcpy(local_buf, src, n);
            local_buf[n] = 0;
            local_text = local_buf;
            local_len = n;
            local_ok = c.ok;
        } else {
            local_text = "out of memory";
            local_len = 13;
            local_ok = false;
        }
    };
    if (!vm) {
        c.fixed = "vm_create failed";
        store_text();
    } else {
        Value exc = VAL_NONE;
        if (pyl_pcall_native(*vm, worker_run, &c, &exc) != 0) {
            // 子 VM 内抛错。
            if (v_is_ptr(vm->mem_err) && exc == vm->mem_err) {
                c.fixed = "out of memory";
            } else {
                c.exc = exc;
                if (pyl_pcall_native(*vm, worker_str, &c, &exc) != 0)
                    c.fixed =
                        (v_is_ptr(vm->mem_err) && exc == vm->mem_err) ? "out of memory" : "<exception: str() failed>";
            }
        }
        store_text();
    }
    // 完成：登记结果 → 解绑写端（排空后 EOF 语义）→ 唤醒等待方 → 句柄已弃则自清
    WakeBatch wakes;
    wakes.aio.reserve(a->cids.size() + 1);
    wakes.fiber.reserve(a->cids.size() + 1);
    {
        std::lock_guard<std::mutex> g(g_m);
        if (!ti->seized) {
            ti->buf = local_buf;
            ti->text = local_text;
            ti->len = local_len;
            ti->ok = local_ok;
            local_buf = nullptr;
            ti->done = true;
            wake_take(ti->wait_wakes, wakes.aio);
            fiber_wake_take(ti->fiber_wakes, wakes.fiber);
            // 写端生命周期解绑：曾绑定且归零 → 排空存量后读者得 EOF
            for (int cid : a->cids) { // nogc: 锁内纯 C++ 向量操作与原子引用计数，无 VM/GC
                if (ChanImpl *ch = chan_find(cid)) {
                    bool notify_eof = false;
                    {
                        std::lock_guard<std::mutex> cl(ch->mu);
                        if (ch->writers > 0)
                            ch->writers--;
                        if (ch->writers == 0 && ch->ever_bound) {
                            notify_eof = true;
                            if (ch->q.empty()) {
                                wake_take(ch->wait_wakes, wakes.aio);
                                fiber_wake_take(ch->fiber_wakes, wakes.fiber);
                            }
                        }
                        ch->seq.fetch_add(1, std::memory_order_release);
                    }
                    if (notify_eof)
                        ch->cv_not_empty.notify_all();
                    if (--ch->refs <= 0) {
                        g_chans.erase(cid);
                        ch->dead = true;
                        if (ch->ops == 0)
                            delete ch;
                    }
                }
            }
            if (ti->started && --ti->refs <= 0) {
                // --refs 释放自持引用。
                int tid = 0;
                for (auto &kv : g_threads)
                    if (kv.second == ti) {
                        tid = kv.first;
                        break;
                    }
                if (tid)
                    g_threads.erase(tid);
#ifdef _WIN32
                if (ti->th) {
                    CloseHandle(ti->th);
                    ti->th = nullptr;
                }
#else
                if (ti->th_valid) {
                    pthread_detach(ti->th);
                    ti->th_valid = false;
                }
#endif
                delete ti;
                ti = nullptr;
            }
        }
    }
    if (local_buf) {
        free(local_buf);
        local_buf = nullptr;
    }
    g_thread_cv.notify_all();
    wakes.fire(); // nogc: 纯 OS/ExternalEventQueue 唤醒与原子释放，无 VM/GC
}

static void thread_body(ThreadStart *a) {
    VM *vm = vm_create();
    run_task_on_vm(vm, a);
    if (vm)
        vm_destroy(vm);
}

// ---------------- Worker VM 池 ----------------
struct PoolWorker {
    std::mutex mu;
    std::condition_variable cv;
    ThreadStart *task = nullptr;
    bool stop = false;
#ifdef _WIN32
    HANDLE th = nullptr;
#else
    pthread_t th{};
    bool th_valid = false;
#endif
};

static std::mutex g_pool_mu;
static std::vector<PoolWorker *> g_pool_all;
static std::vector<PoolWorker *> g_pool_idle;
static bool g_pool_disabled = false;

static bool pool_enabled() {
    return !getenv("PYLUA_NO_VM_POOL") && !getenv("PYLUA_ALLOC_FAIL_NTH") && !getenv("PYLUA_ALLOC_FAIL_HARD");
}

static size_t pool_max_workers() {
    unsigned hw = std::thread::hardware_concurrency();
    if (hw < 4u)
        hw = 4u;
    if (hw > 16u)
        hw = 16u;
    return (size_t)hw;
}

static void snapshot_vm_baseline(VM &vm, std::unordered_set<std::string> &base_mods,
                                 std::vector<std::string> &base_path) {
    base_mods.clear();
    base_path.clear();
    Value exc = VAL_NONE;
    (void)pyl_pcall_native(
        vm,
        [](VM &v, void *) {
            pyl_run_threads_module(v);
        },
        nullptr, &exc);
    if (vm.modules && vm.modules->entries) {
        for (uint32_t i = vm.modules->head; i < vm.modules->esize; i++) {
            Entry &e = vm.modules->entries[i];
            if (e.k != VAL_UNDEF && v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR) {
                Str *ks = (Str *)v_ptr(e.k);
                base_mods.emplace(ks->data, ks->len);
            }
        }
    }
    Value sv;
    if (vm.modules && dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "sys"), &sv) &&
        v_is_ptr(sv) && v_ptr(sv)->tt == T_MODULE) {
        Value pv;
        Module *sm = (Module *)v_ptr(sv);
        if (sm->globals && dict_get_str_internal(vm, ::pyl::root_arg(vm, sm->globals), pyl_str_c(vm, "path"), &pv) &&
            v_is_ptr(pv) && v_ptr(pv)->tt == T_LIST) {
            List *pl = (List *)v_ptr(pv);
            for (uint32_t i = 0; i < pl->size; i++) {
                Value item = pl->items[i];
                if (v_is_ptr(item) && v_ptr(item)->tt == T_STR) {
                    Str *ps = (Str *)v_ptr(item);
                    base_path.emplace_back(ps->data, ps->len);
                }
            }
        }
    }
}

static void reset_vm_for_pool(VM *&vm, const std::unordered_set<std::string> &base_mods,
                              const std::vector<std::string> &base_path) {
    if (!vm)
        return;
    if (vm->gc.oom_pending || vm->exit_requested || vm->shutdown_state != VMS_RUNNING) {
        vm_destroy(vm);
        vm = nullptr;
        return;
    }
    vm->err = VAL_NONE;
    vm->err_pending = 0;
    vm->last_exc = VAL_NONE;
    vm->co = &vm->main_co;
    stack_shrink_top(&vm->main_co, 0);
    vm->gc.user_pause = 0;
    pyl_aio_destroy(*vm);
    mon_destroy(*vm);
    vm->dec_ctx = VAL_NONE;
    free(vm->script_dir);
    vm->script_dir = nullptr;

    Value exc = VAL_NONE;
    struct ResetCtx {
        const std::unordered_set<std::string> *base_mods;
        const std::vector<std::string> *base_path;
    } rctx{&base_mods, &base_path};
    if (pyl_pcall_native(
            *vm,
            [](VM &v, void *ud) {
                ResetCtx *rc = (ResetCtx *)ud;
                if (v.modules && v.modules->entries) {
                    std::vector<std::string> drop;
                    for (uint32_t i = v.modules->head; i < v.modules->esize; i++) {
                        Entry &e = v.modules->entries[i];
                        if (e.k != VAL_UNDEF && v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR) {
                            Str *ks = (Str *)v_ptr(e.k);
                            std::string name(ks->data, ks->len);
                            if (rc->base_mods->find(name) == rc->base_mods->end())
                                drop.push_back(std::move(name));
                        }
                    }
                    for (const std::string &name : drop) {
                        Str *ks = pyl_str_new(v, name.data(), (uint32_t)name.size(), true);
                        Root<Value> pk(v, v_ptrv(ks));
                        (void)dict_del(v, ::pyl::root_arg(v, v.modules), pk.get());
                    }
                }
                if (v.builtins) {
                    Str *srk = pyl_str_c(v, "__ser_reg");
                    Root<Value> psrk(v, v_ptrv(srk));
                    (void)dict_del(v, ::pyl::root_arg(v, v.builtins), psrk.get());
                }
                Value sv;
                if (v.modules && dict_get_str_internal(v, ::pyl::root_arg(v, v.modules), pyl_str_c(v, "sys"), &sv) &&
                    v_is_ptr(sv) && v_ptr(sv)->tt == T_MODULE) {
                    Value pv;
                    Module *sm = (Module *)v_ptr(sv);
                    if (sm->globals && dict_get_str_internal(v, ::pyl::root_arg(v, sm->globals), pyl_str_c(v, "path"), &pv) &&
                        v_is_ptr(pv) && v_ptr(pv)->tt == T_LIST) {
                        Root<List> pl(v, (List *)v_ptr(pv));
                        {
                            NoGCGuard ng(v);
                            pl.raw(ng)->size = 0;
                        }
                        for (const std::string &p : *rc->base_path) {
                            Str *ps = pyl_str_new(v, p.data(), (uint32_t)p.size(), false);
                            list_push(v, pl, v_ptrv(ps));
                        }
                    }
                }
                if (v.gc.heap) {
                    if (v.gc.heap->old_bytes() > 8u * 1024u * 1024u)
                        gc_full(v);
                    else if (v.gc.heap->young_used() > 256u * 1024u)
                        gc_minor(v);
                }
            },
            &rctx, &exc) != 0) {
        vm_destroy(vm);
        vm = nullptr;
    }
}

static void pool_worker_loop(PoolWorker *w) {
    VM *vm = vm_create();
    std::unordered_set<std::string> base_mods;
    std::vector<std::string> base_path;
    if (vm)
        snapshot_vm_baseline(*vm, base_mods, base_path);
    for (;;) {
        ThreadStart *a = nullptr;
        {
            std::lock_guard<std::mutex> wl(w->mu);
            a = w->task;
            w->task = nullptr;
        }
        if (a) {
            if (!vm) {
                vm = vm_create();
                if (vm)
                    snapshot_vm_baseline(*vm, base_mods, base_path);
            }
            run_task_on_vm(vm, a);
            delete a;
            a = nullptr;
            reset_vm_for_pool(vm, base_mods, base_path);
        }
        {
            std::lock_guard<std::mutex> pg(g_pool_mu);
            if (g_pool_disabled)
                break;
            g_pool_idle.push_back(w);
        }
        std::unique_lock<std::mutex> wl(w->mu);
        w->cv.wait(wl, [&]() { return w->task != nullptr || w->stop; });
        if (w->stop && !w->task)
            break;
    }
    if (vm)
        vm_destroy(vm);
}

#ifdef _WIN32
static unsigned __stdcall pool_worker_entry(void *p) {
    pool_worker_loop((PoolWorker *)p);
    return 0;
}
static unsigned __stdcall thread_entry(void *p) {
    ThreadStart *a = (ThreadStart *)p;
    thread_body(a);
    delete a;
    return 0;
}
static bool thread_create(ThreadImpl *ti, ThreadStart *a) {
    if (!ti->daemon && pool_enabled()) {
        std::lock_guard<std::mutex> pg(g_pool_mu);
        if (!g_pool_disabled) {
            if (!g_pool_idle.empty()) {
                PoolWorker *w = g_pool_idle.back();
                g_pool_idle.pop_back();
                {
                    std::lock_guard<std::mutex> wl(w->mu);
                    w->task = a;
                }
                w->cv.notify_one();
                return true;
            }
            if (g_pool_all.size() < pool_max_workers()) {
                PoolWorker *w = new PoolWorker();
                w->task = a;
                uintptr_t h = _beginthreadex(nullptr, 0, pool_worker_entry, w, 0, nullptr);
                if (h) {
                    w->th = (HANDLE)h;
                    g_pool_all.push_back(w);
                    return true;
                }
                delete w;
            }
        }
    }
    uintptr_t h = _beginthreadex(nullptr, 0, thread_entry, a, 0, nullptr);
    if (!h) {
        delete a;
        return false;
    }
    ti->th = (HANDLE)h;
    return true;
}
static bool thread_joinable_impl(ThreadImpl *t) { return t->th != nullptr; }
static void thread_detach_impl(ThreadImpl *t) {
    if (t->th) {
        CloseHandle(t->th);
        t->th = nullptr;
    }
}
static void thread_join_impl(ThreadImpl *t) {
    if (t->th) {
        WaitForSingleObject(t->th, INFINITE);
        CloseHandle(t->th);
        t->th = nullptr;
    }
}
#else
static void *pool_worker_entry(void *p) {
    pool_worker_loop((PoolWorker *)p);
    return nullptr;
}
static void *thread_entry(void *p) {
    ThreadStart *a = (ThreadStart *)p;
    thread_body(a);
    delete a;
    return nullptr;
}
static bool thread_create(ThreadImpl *ti, ThreadStart *a) {
    if (!ti->daemon && pool_enabled()) {
        std::lock_guard<std::mutex> pg(g_pool_mu);
        if (!g_pool_disabled) {
            if (!g_pool_idle.empty()) {
                PoolWorker *w = g_pool_idle.back();
                g_pool_idle.pop_back();
                {
                    std::lock_guard<std::mutex> wl(w->mu);
                    w->task = a;
                }
                w->cv.notify_one();
                return true;
            }
            if (g_pool_all.size() < pool_max_workers()) {
                PoolWorker *w = new PoolWorker();
                w->task = a;
                if (pthread_create(&w->th, nullptr, pool_worker_entry, w) == 0) {
                    w->th_valid = true;
                    g_pool_all.push_back(w);
                    return true;
                }
                delete w;
            }
        }
    }
    if (pthread_create(&ti->th, nullptr, thread_entry, a) != 0) {
        delete a;
        return false;
    }
    ti->th_valid = true;
    return true;
}
static bool thread_joinable_impl(ThreadImpl *t) { return t->th_valid; }
static void thread_detach_impl(ThreadImpl *t) {
    if (t->th_valid) {
        pthread_detach(t->th);
        t->th_valid = false;
    }
}
static void thread_join_impl(ThreadImpl *t) {
    if (t->th_valid) {
        pthread_join(t->th, nullptr);
        t->th_valid = false;
    }
}
#endif

// ---------------- natives（__th_ 前缀；threads 模块注入） ----
static Value n_channel(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    int64_t cap = 0;
    if (nargs >= 1 && !v_as_int64(vm, TARG(0), &cap))
        pyl_error(vm, EXC_TYPE, "channel cap must be int");
    Channel *ch = (Channel *)gc_alloc(vm, T_CHANNEL, sizeof(Channel));
    ch->cid = 0; // 先分配再加锁，防 gc_alloc OOM 泄漏 ChanImpl 及与 n_wrap 的竞态
    int cid = -1;
    {
        std::lock_guard<std::mutex> g(g_m);
        cid = alloc_next_id_locked();
        if (cid >= 0) {
            ChanImpl *c = new ChanImpl();
            c->cap = (size_t)(cap > 0 ? cap : 0);
            c->refs = 1;
            g_chans[cid] = c;
            ch->cid = cid;
        }
    }
    // 不得在持锁期间 pyl_error（M5）：异常构造/终结器可能重入通道 API 自死锁
    if (cid < 0)
        pyl_error(vm, EXC_RUNTIME, "channel id table full");
    return v_ptrv(ch);
}

static Value n_wrap(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(1);
    int64_t cid;
    if (!v_as_int64(vm, TARG(0), &cid))
        pyl_error(vm, EXC_TYPE, "wrap expects int cid");
    if (cid < 0 || cid > INT_MAX)
        pyl_error(vm, EXC_VALUE, "unknown channel id"); // 截断会命中别的通道（审计-11 L4）
    Value h = mk_chan_handle(vm, (int)cid);
    if (h == VAL_NONE)
        pyl_error(vm, EXC_VALUE, "unknown channel id");
    return h;
}

static inline std::chrono::steady_clock::time_point safe_deadline_ms(int64_t tms) {
    if (tms < 0)
        return std::chrono::steady_clock::time_point::max();
    constexpr int64_t MAX_MS = 100LL * 365 * 86400 * 1000;
    if (tms > MAX_MS)
        tms = MAX_MS;
    return std::chrono::steady_clock::now() + std::chrono::milliseconds(tms);
}

// 自适应等待：先短自旋（对端活跃时免 OS 睡眠），再落到本通道条件变量；
// 进入/返回时持 lk（c->mu）。c 由调用方的 chan_acquire 钉住，等待期间不会释放。
template <class Pred>
static bool chan_wait_ready(ChanImpl *c, std::unique_lock<std::mutex> &lk, std::condition_variable &cv,
                            int64_t tms, Pred ready) {
    if (ready())
        return true;
    auto deadline = safe_deadline_ms(tms);
    int changed_rounds = 0;
    while (!ready()) {
        if (tms >= 0 && std::chrono::steady_clock::now() >= deadline)
            return false;
        uint32_t s = c->seq.load(std::memory_order_relaxed);
        lk.unlock();
        bool changed = false;
        for (int i = 0; i < 4096; i++) {
            if (c->seq.load(std::memory_order_acquire) != s) {
                changed = true;
                break;
            }
            cpu_relax();
        }
        lk.lock();
        if (ready())
            return true;
        if (!changed || ++changed_rounds >= 4) {
            changed_rounds = 0;
            if (tms < 0)
                cv.wait(lk);
            else
                cv.wait_until(lk, deadline);
        }
    }
    return true;
}

// 通道发送核心（n_send / n_send_ser 共用）：0=入队 1=已关闭 2=超时
static int chan_send_buf(int cid, MsgBuf &&payload, int64_t tms, WakeBatch &wakes) {
    ChanImpl *c = chan_acquire(cid);
    if (!c)
        return 1;
    int rc;
    bool pushed = false;
    {
        std::unique_lock<std::mutex> lk(c->mu);
        auto ready = [&]() { return c->closed || !(c->cap && c->q.size() >= c->cap); };
        if (chan_wait_ready(c, lk, c->cv_not_full, tms, ready)) {
            if (c->closed)
                rc = 1;
            else if (c->cap && c->q.size() >= c->cap)
                rc = 2;
            else {
                c->q.push_back(std::move(payload));
                wake_take(c->wait_wakes, wakes.aio);
                fiber_wake_take(c->fiber_wakes, wakes.fiber);
                c->seq.fetch_add(1, std::memory_order_release);
                pushed = true;
                rc = 0;
            }
        } else {
            rc = 2;
        }
    }
    if (pushed)
        c->cv_not_empty.notify_one();
    chan_release(c);
    return rc;
}

// 通道接收核心（n_recv / n_recv_ser 共用）：0=取到 1=EOF 2=超时
static int chan_recv_buf(int cid, int64_t tms, MsgBuf &payload) {
    ChanImpl *c = chan_acquire(cid);
    if (!c)
        return 1;
    int rc;
    bool popped = false;
    {
        std::unique_lock<std::mutex> lk(c->mu);
        auto ready = [&]() { return !c->q.empty() || c->closed || (c->ever_bound && c->writers == 0); };
        if (chan_wait_ready(c, lk, c->cv_not_empty, tms, ready)) {
            if (!c->q.empty()) {
                payload = std::move(c->q.front());
                c->q.pop_front();
                c->seq.fetch_add(1, std::memory_order_release);
                popped = true;
                rc = 0;
            } else if (c->closed || (c->ever_bound && c->writers == 0)) {
                rc = 1;
            } else {
                rc = 2;
            }
        } else {
            rc = 2;
        }
    }
    if (popped)
        c->cv_not_full.notify_one();
    chan_release(c);
    return rc;
}

// send(ch, payload_str, timeout_ms)：True=入队；False=已关闭；超时 → RuntimeError
static Value n_send(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(2);
    if (!(v_is_ptr(TARG(0)) && v_ptr(TARG(0))->tt == T_CHANNEL))
        pyl_error(vm, EXC_TYPE, "send expects a channel");
    int64_t tms = -1;
    if (nargs >= 3 && !v_as_int64(vm, TARG(2), &tms))
        pyl_error(vm, EXC_TYPE, "timeout must be int");
    Str *s = pyl_strvalue(vm, TARG(1));
    if (!s)
        pyl_error(vm, EXC_TYPE, "send payload must be str");
    Value chv = TARG(0);
    if (!(v_is_ptr(chv) && v_ptr(chv)->tt == T_CHANNEL))
        pyl_error(vm, EXC_TYPE, "send expects a channel");
    uint32_t pn = s->len;
    char *pp = (char *)malloc(pn ? pn : 1);
    if (!pp)
        pyl_throw_oom(vm, pn);
    if (pn)
        memcpy(pp, s->data, pn);
    MsgBuf payload(pp, pn);
    int cid = ((Channel *)v_ptr(chv))->cid;
    WakeBatch wakes;
    int rc = chan_send_buf(cid, std::move(payload), tms, wakes); // 0 ok / 1 closed / 2 timeout
    if (rc == 0) {
        wakes.fire(); // nogc: 纯 OS/ExternalEventQueue 唤醒与原子释放，无 VM/GC
        return VAL_TRUE;
    }
    if (rc == 2) {
        pyl_error(vm, EXC_RUNTIME, "send timeout");
    }
    return VAL_FALSE;
}

// recv(ch, timeout_ms)：str=消息；None=关闭且空（EOF）；False=超时
static Value n_recv(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(1);
    if (!(v_is_ptr(TARG(0)) && v_ptr(TARG(0))->tt == T_CHANNEL))
        pyl_error(vm, EXC_TYPE, "recv expects a channel");
    int64_t tms = -1;
    if (nargs >= 2 && !v_as_int64(vm, TARG(1), &tms))
        pyl_error(vm, EXC_TYPE, "timeout must be int");
    Value chv = TARG(0);
    if (!(v_is_ptr(chv) && v_ptr(chv)->tt == T_CHANNEL))
        pyl_error(vm, EXC_TYPE, "recv expects a channel");
    int cid = ((Channel *)v_ptr(chv))->cid;
    MsgBuf payload;
    int rc = chan_recv_buf(cid, tms, payload); // 0 got / 1 eof / 2 timeout
    if (rc == 0) {
        return v_ptrv(pyl_str_new(vm, payload.p ? payload.p : "", payload.n, false));
    }
    if (rc == 1)
        return VAL_NONE;
    return VAL_FALSE;
}

// 关闭：send 拒绝；recv 排空存量后 EOF；唤醒全部等待者
static Value n_close(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(1);
    Value chv = TARG(0);
    if (!(v_is_ptr(chv) && v_ptr(chv)->tt == T_CHANNEL))
        pyl_error(vm, EXC_TYPE, "close expects a channel");
    int cid = ((Channel *)v_ptr(chv))->cid;
    WakeBatch wakes;
    ChanImpl *c = chan_acquire(cid);
    if (c) {
        {
            std::lock_guard<std::mutex> lk(c->mu);
            c->closed = true;
            c->seq.fetch_add(1, std::memory_order_release);
            wake_take(c->wait_wakes, wakes.aio);
            fiber_wake_take(c->fiber_wakes, wakes.fiber);
        }
        c->cv_not_empty.notify_all();
        c->cv_not_full.notify_all();
        chan_release(c);
    }
    wakes.fire(); // nogc: 纯 OS/ExternalEventQueue 唤醒与原子释放，无 VM/GC
    return VAL_NONE;
}

// spawn(mod, qual, args_ser, channels_list, daemon) → T_THREAD
static Value n_spawn(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(5);
    Str *mod = nullptr, *qual = nullptr;
    const char *args_data = nullptr;
    uint32_t args_len = 0;
    if (v_is_ptr(TARG(0)) && v_ptr(TARG(0))->tt == T_STR)
        mod = (Str *)v_ptr(TARG(0));
    if (v_is_ptr(TARG(1)) && v_ptr(TARG(1))->tt == T_STR)
        qual = (Str *)v_ptr(TARG(1));
    if (v_is_ptr(TARG(2))) {
        uint8_t tt = v_ptr(TARG(2))->tt;
        if (tt == T_BYTES || tt == T_BYTEARRAY) {
            args_data = (const char *)v_bl_data(TARG(2));
            args_len = v_bl_len(TARG(2));
        } else if (tt == T_STR) { // 兼容旧调用方直传 str 字节载荷
            args_data = ((Str *)v_ptr(TARG(2)))->data;
            args_len = ((Str *)v_ptr(TARG(2)))->len;
        }
    }
    if (!mod || !qual || !args_data)
        pyl_error(vm, EXC_TYPE, "spawn expects (str, str, bytes, list, bool)");
    Value chl = TARG(3);
    if (!(v_is_ptr(chl) && v_ptr(chl)->tt == T_LIST))
        pyl_error(vm, EXC_TYPE, "spawn channels must be a list");
    List *chs = (List *)v_ptr(chl);
    std::vector<int> cids;
    for (uint32_t i = 0; i < chs->size; i++) {
        Value v = chs->items[i];
        if (!(v_is_ptr(v) && v_ptr(v)->tt == T_CHANNEL))
            pyl_error(vm, EXC_TYPE, "spawn channels must contain channels");
        cids.push_back(((Channel *)v_ptr(v))->cid);
    }
    bool daemon = TARG(4) == VAL_TRUE;
    const char *sd = vm.script_dir ? vm.script_dir : "";
    // 先拷贝实参字节（bytearray 可搬且数据可能被重分配；后续 gc_alloc 前没有 VM 回调，此处安全）
    std::string args_ser_copy(args_data, args_len);
    // 前置分配 ThreadH：避免启线程后再分配 OOM 导致 ThreadImpl 永久泄漏
    ThreadH *th = (ThreadH *)gc_alloc(vm, T_THREAD, sizeof(ThreadH));
    th->tid = 0;
    ThreadImpl *ti = nullptr; // R12：规范 §8 创建即 nullptr
    int tid;
    bool spawn_fail = false;
    // 实参盒先备好（分配失败发生在任何计数变更之前；线程入口负责 delete）
    ThreadStart *st = new ThreadStart{std::string(mod->data, mod->len),
                                      std::string(qual->data, qual->len),
                                      args_ser_copy,
                                      std::string(sd),
                                      cids,
                                      nullptr};
    bool id_full = false;
    {
        std::lock_guard<std::mutex> g(g_m);
        tid = alloc_next_id_locked();
        if (tid < 0) {
            // 不得在持锁期间 pyl_error（M5）；出锁后统一报错与清理
            id_full = true;
            delete st;
            st = nullptr;
        } else {
            ti = new ThreadImpl();
            ti->daemon = daemon;
            st->ti = ti;
            g_threads[tid] = ti;
            // 写端生命周期绑定 + 在途 cid 引用预留
            std::vector<std::pair<int, bool>> prev_ever; // 失败回滚：恢复 ever_bound（防误判 EOF）
            prev_ever.reserve(cids.size());
            for (int cid : cids)
                if (ChanImpl *c = chan_find(cid)) {
                    bool pe;
                    {
                        std::lock_guard<std::mutex> cl(c->mu);
                        pe = c->ever_bound;
                        c->writers++;
                        c->ever_bound = true;
                        c->seq.fetch_add(1, std::memory_order_release);
                    }
                    prev_ever.push_back({cid, pe});
                    c->refs++;
                }
            if (!thread_create(ti, st)) {
                spawn_fail = true;
                st = nullptr; // thread_create 已释放
                // 回滚：写端计数/引用/绑定标记与注册表项（旧版创建失败后 writers 永久锁死）
                for (auto it = prev_ever.rbegin(); it != prev_ever.rend(); ++it)
                    if (ChanImpl *c = chan_find(it->first)) {
                        {
                            std::lock_guard<std::mutex> cl(c->mu);
                            if (c->writers > 0)
                                c->writers--;
                            c->ever_bound = it->second;
                            c->seq.fetch_add(1, std::memory_order_release);
                        }
                        if (c->refs > 0)
                            c->refs--;
                    }
                g_threads.erase(tid);
                delete ti;
                ti = nullptr;
            } else {
                ti->started = true;
                // 引用计数 = 2：线程自持 1 + 交付给 th 的句柄 1
                ti->refs = 2;
            }
        }
    }
    if (id_full)
        pyl_error(vm, EXC_RUNTIME, "thread id table full");
    if (spawn_fail)
        pyl_error(vm, EXC_RUNTIME, "cannot start thread");
    th->tid = tid;
    return v_ptrv(th);
}

// join(t, timeout_ms) → 是否已结束（阻塞等待）
static Value n_join(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(1);
    if (!(v_is_ptr(TARG(0)) && v_ptr(TARG(0))->tt == T_THREAD))
        pyl_error(vm, EXC_TYPE, "join expects a thread");
    int64_t tms = -1;
    if (nargs >= 2 && !v_as_int64(vm, TARG(1), &tms))
        pyl_error(vm, EXC_TYPE, "timeout must be int");
    Value tv = TARG(0);
    if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_THREAD))
        pyl_error(vm, EXC_TYPE, "join expects a thread");
    int tid = ((ThreadH *)v_ptr(tv))->tid;
    bool done;
    {
        std::unique_lock<std::mutex> lk(g_m);
        ThreadImpl *t = thread_find(tid);
        if (!t)
            return VAL_TRUE; // 实体已清（结束且句柄弃）——语义上已结束
        if (tms < 0) {
            while (!t->done)
                g_thread_cv.wait(lk);
        } else {
            auto deadline = safe_deadline_ms(tms);
            while (!t->done) {
                if (std::chrono::steady_clock::now() >= deadline)
                    break;
                g_thread_cv.wait_until(lk, deadline);
            }
        }
        done = t->done;
    }
    return done ? VAL_TRUE : VAL_FALSE;
}

static Value n_alive(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(1);
    Value tv = TARG(0);
    if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_THREAD))
        pyl_error(vm, EXC_TYPE, "alive expects a thread");
    int tid = ((ThreadH *)v_ptr(tv))->tid;
    std::lock_guard<std::mutex> g(g_m);
    ThreadImpl *t = thread_find(tid);
    return (t && !t->done) ? VAL_TRUE : VAL_FALSE;
}

// result(t) → None(未结束) | (True, 结果编码 str) | (False, 异常文本 str)
static Value n_result(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(1);
    Value tv = TARG(0);
    if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_THREAD))
        pyl_error(vm, EXC_TYPE, "result expects a thread");
    int tid = ((ThreadH *)v_ptr(tv))->tid;
    bool ok;
    std::string payload;
    {
        std::lock_guard<std::mutex> g(g_m);
        ThreadImpl *t = thread_find(tid);
        if (!t || !t->done)
            return VAL_NONE;
        ok = t->ok;
        payload.assign(t->text, t->len);
    } // 锁内拷出（出锁后才可做 VM 分配）
    Value items[2] = {ok ? VAL_TRUE : VAL_FALSE,
                      v_ptrv(pyl_str_new(vm, payload.data(), (uint32_t)payload.size(), false))};
    Tuple *tp = pyl_new_tuple(vm, items, 2);
    return v_ptrv(tp);
}

// watch(obj)（arecv/ajoin 登记入口；单参数兼容 Channel/Thread）
static Value n_watch(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(1);
    Value obj = TARG(0);
    if (!(v_is_ptr(obj) && (v_ptr(obj)->tt == T_CHANNEL || v_ptr(obj)->tt == T_THREAD)))
        pyl_error(vm, EXC_TYPE, "watch expects a channel or thread");
    void *wake = pyl_aio_warm(vm); // 先备唤醒通道，再登记（防唤醒丢失，见文件头）
    if (v_ptr(obj)->tt == T_CHANNEL) {
        int cid = ((Channel *)v_ptr(obj))->cid;
        int rc; // 0 payload / 1 eof / 3 registered
        bool popped = false;
        MsgBuf payload;
        ChanImpl *c = chan_acquire(cid);
        if (!c) {
            rc = 1;
        } else {
            {
                std::lock_guard<std::mutex> lk(c->mu);
                if (!c->q.empty()) {
                    payload = std::move(c->q.front());
                    c->q.pop_front();
                    c->seq.fetch_add(1, std::memory_order_release);
                    popped = true;
                    rc = 0; // 其余等待者继续等下一消息（各自唤醒句柄保留在集合里）
                } else if (c->closed || (c->ever_bound && c->writers == 0))
                    rc = 1;
                else {
                    wake_add(c->wait_wakes, wake);
                    rc = 3;
                }
            }
            if (popped)
                c->cv_not_full.notify_one();
            chan_release(c);
        }
        if (rc == 0) {
            return v_ptrv(pyl_str_new(vm, payload.p ? payload.p : "", payload.n, false));
        }
        if (rc == 1)
            return VAL_FALSE;
        return VAL_NONE;
    }
    int tid = ((ThreadH *)v_ptr(obj))->tid;
    bool ok = false, have = false;
    std::string payload;
    {
        std::lock_guard<std::mutex> g(g_m);
        ThreadImpl *t = thread_find(tid);
        if (t && t->done) {
            ok = t->ok;
            payload.assign(t->text, t->len);
            have = true;
        } else if (t)
            wake_add(t->wait_wakes, wake);
    }
    if (!have)
        return VAL_NONE;
    Value items[2] = {ok ? VAL_TRUE : VAL_FALSE,
                      v_ptrv(pyl_str_new(vm, payload.data(), (uint32_t)payload.size(), false))};
    Tuple *tp = pyl_new_tuple(vm, items, 2);
    return v_ptrv(tp);
}

// __th_send_ser(ch, value, timeout_ms)：v4 编码后直接入队（owned 字节缓冲）
static Value n_send_ser(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(2);
    if (!(v_is_ptr(TARG(0)) && v_ptr(TARG(0))->tt == T_CHANNEL))
        pyl_error(vm, EXC_TYPE, "send expects a channel");
    int64_t tms = -1;
    if (nargs >= 3 && !v_as_int64(vm, TARG(2), &tms))
        pyl_error(vm, EXC_TYPE, "timeout must be int");
    char *bp = nullptr;
    uint32_t bn = 0;
    pyl_ser_dumps_buf(vm, TARG(1), &bp, &bn);
    MsgBuf payload(bp, bn);
    Value chv = TARG(0);
    if (!(v_is_ptr(chv) && v_ptr(chv)->tt == T_CHANNEL))
        pyl_error(vm, EXC_TYPE, "send expects a channel");
    int cid = ((Channel *)v_ptr(chv))->cid;
    WakeBatch wakes;
    int rc = chan_send_buf(cid, std::move(payload), tms, wakes); // 0 ok / 1 closed / 2 timeout
    if (rc == 0) {
        wakes.fire(); // nogc: 纯 OS/ExternalEventQueue 唤醒与原子释放
        return VAL_TRUE;
    }
    if (rc == 2)
        pyl_error(vm, EXC_RUNTIME, "send timeout");
    return VAL_FALSE;
}

// __th_recv_ser(ch, timeout_ms)：取消息并直接 v4 解码；None=EOF，False=超时
static Value n_recv_ser(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(1);
    if (!(v_is_ptr(TARG(0)) && v_ptr(TARG(0))->tt == T_CHANNEL))
        pyl_error(vm, EXC_TYPE, "recv expects a channel");
    int64_t tms = -1;
    if (nargs >= 2 && !v_as_int64(vm, TARG(1), &tms))
        pyl_error(vm, EXC_TYPE, "timeout must be int");
    Value chv = TARG(0);
    if (!(v_is_ptr(chv) && v_ptr(chv)->tt == T_CHANNEL))
        pyl_error(vm, EXC_TYPE, "recv expects a channel");
    int cid = ((Channel *)v_ptr(chv))->cid;
    MsgBuf payload;
    int rc = chan_recv_buf(cid, tms, payload); // 0 got / 1 eof / 2 timeout
    // 审计-15 H-44：统一返回 (status, payload) 包装，业务值 None/False 不再与
    // EOF/超时哨兵重合。status: 0=消息 1=关闭 2=超时。
    if (rc == 0) {
        Value got = pyl_ser_loads_buf(vm, payload.p ? payload.p : "", payload.n, ::pyl::root_arg<Dict>(vm, nullptr));
        Root<Value> pg(vm, got);
        Value items[2] = {pyl_int(vm, 0), pg.get()};
        return v_ptrv(pyl_new_tuple(vm, items, 2));
    }
    Value items[2] = {pyl_int(vm, rc == 1 ? 1 : 2), VAL_NONE};
    return v_ptrv(pyl_new_tuple(vm, items, 2));
}

// __th_result_ser(t) → None(未结束) | (True, 解码结果) | (False, 异常文本)
static Value n_result_ser(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(1);
    Value tv = TARG(0);
    if (!(v_is_ptr(tv) && v_ptr(tv)->tt == T_THREAD))
        pyl_error(vm, EXC_TYPE, "result expects a thread");
    int tid = ((ThreadH *)v_ptr(tv))->tid;
    bool done = false, ok = false;
    std::string payload;
    {
        std::lock_guard<std::mutex> g(g_m);
        ThreadImpl *t = thread_find(tid);
        if (t && t->done) {
            done = true;
            ok = t->ok;
            payload.assign(t->text, t->len);
        }
    }
    if (!done)
        return VAL_NONE;
    Value v;
    if (ok)
        v = pyl_ser_loads_buf(vm, payload.data(), (uint32_t)payload.size(), ::pyl::root_arg<Dict>(vm, nullptr));
    else
        v = v_ptrv(pyl_str_new(vm, payload.data(), (uint32_t)payload.size(), false));
    Root<Value> pv(vm, v);
    Value items[2] = {ok ? VAL_TRUE : VAL_FALSE, v};
    Tuple *tp = pyl_new_tuple(vm, items, 2);
    return v_ptrv(tp);
}

// __th_watch_ser(obj)：统一返回 (status, payload)：
//   status 0=channel 消息（payload=解码值）
//   status 1=channel 已关闭
//   status 2=仍在等待
//   status 3=thread 已结束（payload=(ok, 结果或异常文本)）
// 审计-15 H-44：业务值 None/False 不再与 EOF/等待/关闭哨兵重合。
static Value n_watch_ser(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(1);
    Value obj = TARG(0);
    if (!(v_is_ptr(obj) && (v_ptr(obj)->tt == T_CHANNEL || v_ptr(obj)->tt == T_THREAD)))
        pyl_error(vm, EXC_TYPE, "watch expects a channel or thread");
    void *wake = pyl_aio_warm(vm);
    std::shared_ptr<ExternalEventQueue> eq;
    uint64_t fid = 0;
    uint32_t fgen = 0;
    if (vm.co && vm.co != &vm.main_co && vm.co->green_mode && !vm.co->stackless && vm.co->prev && vm.co->fiber_ctx) {
        if (vm.co->fiber_id == 0)
            pyl_event_register(vm, vm.co);
        eq = pyl_event_queue_shared(vm);
        fid = vm.co->fiber_id;
        fgen = vm.co->fiber_generation;
    }
    if (v_ptr(obj)->tt == T_CHANNEL) {
        int cid = ((Channel *)v_ptr(obj))->cid;
        int rc;
        bool popped = false;
        MsgBuf payload;
        ChanImpl *c = chan_acquire(cid);
        if (!c) {
            rc = 1;
        } else {
            {
                std::lock_guard<std::mutex> lk(c->mu);
                if (!c->q.empty()) {
                    payload = std::move(c->q.front());
                    c->q.pop_front();
                    c->seq.fetch_add(1, std::memory_order_release);
                    popped = true;
                    rc = 0;
                } else if (c->closed || (c->ever_bound && c->writers == 0))
                    rc = 1;
                else {
                    wake_add(c->wait_wakes, wake);
                    fiber_wake_add(c->fiber_wakes, eq, fid, fgen, wake);
                    rc = 3;
                }
            }
            if (popped)
                c->cv_not_full.notify_one();
            chan_release(c);
        }
        if (rc == 0) {
            Value got =
                pyl_ser_loads_buf(vm, payload.p ? payload.p : "", payload.n, ::pyl::root_arg<Dict>(vm, nullptr));
            Root<Value> pg(vm, got);
            Value items[2] = {pyl_int(vm, 0), pg.get()};
            return v_ptrv(pyl_new_tuple(vm, items, 2));
        }
        Value items[2] = {pyl_int(vm, rc == 1 ? 1 : 2), VAL_NONE};
        return v_ptrv(pyl_new_tuple(vm, items, 2));
    }
    int tid = ((ThreadH *)v_ptr(obj))->tid;
    bool ok = false, have = false;
    std::string payload;
    {
        std::lock_guard<std::mutex> g(g_m);
        ThreadImpl *t = thread_find(tid);
        if (t && t->done) {
            ok = t->ok;
            payload.assign(t->text, t->len);
            have = true;
        } else if (t) {
            wake_add(t->wait_wakes, wake);
            fiber_wake_add(t->fiber_wakes, eq, fid, fgen, wake);
        }
    }
    if (!have) {
        Value items[2] = {pyl_int(vm, 2), VAL_NONE};
        return v_ptrv(pyl_new_tuple(vm, items, 2));
    }
    Value v;
    if (ok)
        v = pyl_ser_loads_buf(vm, payload.data(), (uint32_t)payload.size(), ::pyl::root_arg<Dict>(vm, nullptr));
    else
        v = v_ptrv(pyl_str_new(vm, payload.data(), (uint32_t)payload.size(), false));
    Root<Value> pv(vm, v);
    Value inner[2] = {ok ? VAL_TRUE : VAL_FALSE, pv.get()};
    Tuple *itp = pyl_new_tuple(vm, inner, 2);
    Root<Value> pit(vm, v_ptrv(itp));
    Value items[2] = {pyl_int(vm, 3), pit.get()};
    return v_ptrv(pyl_new_tuple(vm, items, 2));
}

// __th_call(f, list)：以列表元素为实参调用 f（子线程目标函数调用展开——避开编译期星号调用，见 prelude THREADS_SRC 注释）
static Value n_call(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(2);
    Value f = TARG(0), lv = TARG(1);
    if (!(v_is_ptr(lv) && v_ptr(lv)->tt == T_LIST))
        pyl_error(vm, EXC_TYPE, "__th_call expects (fn, list)");
    List *l = (List *)v_ptr(lv);
    return pyl_call(vm, f, l->items, l->size);
}

// __th_mod_classes(m) → {类名: 类}
static Value n_mod_classes(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(1);
    Value mv = TARG(0);
    if (!(v_is_ptr(mv) && v_ptr(mv)->tt == T_MODULE))
        pyl_error(vm, EXC_TYPE, "__th_mod_classes expects module");
    Module *m = (Module *)v_ptr(mv);
    Root<Module> pm(vm, m);               // 非 str 全局键的 __hash__/__eq__ 可重入并搬迁模块
    Root<Dict> out(vm, pyl_new_dict(vm)); // 构造窗：dict_set 实例键重入
    for (uint32_t i = 0;; i++) {
        Dict *g = pm->globals; // 每轮从根槽重取当前 Module 的 globals
        if (!g || i >= g->esize)
            break;
        // 条目引用跨 dict_set 的用户回调不可持有：先按值拷贝，回调可能 rehash/搬迁 globals。
        const Value ek = g->entries[i].k;
        const Value ev = g->entries[i].v;
        if (ek == VAL_UNDEF || ev == VAL_UNDEF)
            continue;
        if (v_is_ptr(ev) && v_ptr(ev)->tt == T_TYPE)
            dict_set(vm, ::pyl::root_arg(vm, out), ek, ev);
    }
    return v_ptrv(out);
}

// __th_wrap_list(cids) → [Channel 句柄...]（__th_main 的接线展开 native 化——同上，压缩 bootstrap 末模块编译足迹）
static Value n_wrap_list(VM &vm, uint32_t ab, int nargs, Handle<Dict>) {
    TNARG(1);
    Value lv = TARG(0);
    if (!(v_is_ptr(lv) && v_ptr(lv)->tt == T_LIST))
        pyl_error(vm, EXC_TYPE, "__th_wrap_list expects a list");
    Root<List> src_r(vm, lv);
    Root<List> out(vm, pyl_new_list(vm));
    for (uint32_t i = 0;; i++) {
        List *src = (List *)v_ptr(src_r.value());
        if (i >= src->size)
            break;
        int64_t cid;
        if (!v_as_int64(vm, src->items[i], &cid))
            pyl_error(vm, EXC_TYPE, "__th_wrap_list expects ints");
        if (cid < 0 || cid > INT_MAX)
            pyl_error(vm, EXC_VALUE, "unknown channel id"); // 截断会命中别的通道（审计-11 L4）
        list_push(vm, out, mk_chan_handle(vm, (int)cid));
    }
    return v_ptrv(out);
}

} // namespace

// ---------------- pyl.h 导出（生命周期） ----
void pyl_channel_unref(int cid) {
    std::lock_guard<std::mutex> g(g_m);
    ChanImpl *c = chan_find(cid);
    if (!c)
        return;
    if (--c->refs <= 0) {
        g_chans.erase(cid);
        c->dead = true;
        if (c->ops == 0)
            delete c; // 有在途等待操作时由最后一次 chan_release 释放
    }
}

void pyl_thread_unref(int tid) {
    std::lock_guard<std::mutex> g(g_m);
    ThreadImpl *t = thread_find(tid);
    if (!t)
        return;
    if (--t->refs <= 0) {
        if (t->done) { // 完成路径不会再触碰（done 置位于同一锁内）——安全清理
            g_threads.erase(tid);
            if (thread_joinable_impl(t))
                thread_detach_impl(t);
            delete t;
        }
        // 未 done：由完成路径自清（refs==0 分支）
    }
}

void pyl_threads_note_vm_destroy(VM &vm) {
    void *h = pyl_aio_wake_handle(vm); // 未 warm 过的 VM 不可能有登记
    ExternalEventQueue *eq = pyl_event_queue_handle(vm);
    if (!h && !eq)
        return;
    std::lock_guard<std::mutex> g(g_m);
    for (auto &kv : g_chans) {
        std::lock_guard<std::mutex> cl(kv.second->mu);
        auto &v = kv.second->wait_wakes;
        for (size_t i = 0; i < v.size();) {
            if (h && v[i] == h) {
                pyl_aio_wake_unref(v[i]);
                v.erase(v.begin() + (ptrdiff_t)i);
            } else {
                i++;
            }
        }
        auto &fv = kv.second->fiber_wakes;
        for (size_t i = 0; i < fv.size();) {
            if ((eq && fv[i].q.get() == eq) || (h && fv[i].aio_wake == h)) {
                if (fv[i].aio_wake)
                    pyl_aio_wake_unref(fv[i].aio_wake);
                fv.erase(fv.begin() + (ptrdiff_t)i);
            } else {
                i++;
            }
        }
    }
    for (auto &kv : g_threads) {
        auto &v = kv.second->wait_wakes;
        for (size_t i = 0; i < v.size();) {
            if (h && v[i] == h) {
                pyl_aio_wake_unref(v[i]);
                v.erase(v.begin() + (ptrdiff_t)i);
            } else {
                i++;
            }
        }
        auto &fv = kv.second->fiber_wakes;
        for (size_t i = 0; i < fv.size();) {
            if ((eq && fv[i].q.get() == eq) || (h && fv[i].aio_wake == h)) {
                if (fv[i].aio_wake)
                    pyl_aio_wake_unref(fv[i].aio_wake);
                fv.erase(fv.begin() + (ptrdiff_t)i);
            } else {
                i++;
            }
        }
    }
}

void pyl_threads_shutdown(bool join_all) {
    pyl_thread_shared_shutdown(); // 置关闭标志：唤醒阻塞在 queue reserve/acquire 的线程
    std::vector<ThreadImpl *> ts;
    std::vector<ChanImpl *> cs;
    {
        std::lock_guard<std::mutex> g(g_m);
        for (auto &kv : g_threads) {
            kv.second->seized = true;
            kv.second->done = true;
            ts.push_back(kv.second);
        }
        g_threads.clear();
        for (auto &kv : g_chans) {
            ChanImpl *c = kv.second;
            c->dead = true;
            c->ops++; // shutdown 自身钉住：等待方退出后由最后一次 chan_release 释放
            cs.push_back(c);
        }
        g_chans.clear();
    }
    for (ChanImpl *c : cs) {
        {
            std::lock_guard<std::mutex> cl(c->mu);
            c->closed = true;
            c->seq.fetch_add(1, std::memory_order_release);
        }
        c->cv_not_empty.notify_all();
        c->cv_not_full.notify_all();
    }
    g_thread_cv.notify_all();
    bool any_detached = false;
    for (ThreadImpl *t : ts) {
        if (thread_joinable_impl(t)) {
            if (join_all && !t->daemon)
                thread_join_impl(t); // nogc: 原生线程 join，不执行脚本/GC
            else {
                thread_detach_impl(t);
                any_detached = true;
            } // nogc: 原生线程 detach
        }
        // ThreadImpl 不释放：daemon 完成路径可能仍在读（seized 已挡住状态写，但指针本身需存活至线程退出）——shutdown
        // 后一次性泄漏（进程退出场景，量级=线程数）
    }
    for (ChanImpl *c : cs)
        chan_release(c); // 释放 shutdown 钉住；仍被等待方引用时由最后一次释放回收
    if (join_all) {
        std::vector<PoolWorker *> pw;
        {
            std::lock_guard<std::mutex> pg(g_pool_mu);
            g_pool_disabled = true;
            pw.swap(g_pool_all);
            g_pool_idle.clear();
        }
        for (PoolWorker *w : pw) {
            {
                std::lock_guard<std::mutex> wl(w->mu);
                w->stop = true;
            }
            w->cv.notify_one();
        }
        for (PoolWorker *w : pw) {
#ifdef _WIN32
            if (w->th) {
                WaitForSingleObject(w->th, INFINITE);
                CloseHandle(w->th);
                w->th = nullptr;
            }
#else
            if (w->th_valid) {
                pthread_join(w->th, nullptr);
                w->th_valid = false;
            }
#endif
            delete w;
        }
    }
    if (join_all && !any_detached) {
        {
            std::lock_guard<std::mutex> pg(g_pool_mu);
            g_pool_disabled = false;
        }
        pyl_thread_shared_clear_shutdown();
    }
}

// natives 注入 threads 模块（模块由 prelude THREADS_SRC 建立；PYLUA_NO_PRELUDE 时跳过）
void rt_register_threads(VM &vm) {
    Value mv;
    if (!dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.modules), pyl_str_c(vm, "threads"), &mv) || !v_is_ptr(mv) ||
        v_ptr(mv)->tt != T_MODULE)
        return;
    Module *m = (Module *)v_ptr(mv);
    static const struct {
        const char *name = nullptr;
        NativeFn fn;
    } FNS[] = {
        {"__th_channel", n_channel},
        {"__th_wrap", n_wrap},
        {"__th_send", n_send},
        {"__th_recv", n_recv},
        {"__th_close", n_close},
        {"__th_spawn", n_spawn},
        {"__th_join", n_join},
        {"__th_alive", n_alive},
        {"__th_result", n_result},
        {"__th_watch", n_watch},
        {"__th_call", n_call},
        {"__th_wrap_list", n_wrap_list},
        {"__th_mod_classes", n_mod_classes},
        {"__th_send_ser", n_send_ser},
        {"__th_recv_ser", n_recv_ser},
        {"__th_watch_ser", n_watch_ser},
        {"__th_result_ser", n_result_ser},
    };
    for (auto &e : FNS)
        pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), e.name, e.fn);
}

} // namespace pyl

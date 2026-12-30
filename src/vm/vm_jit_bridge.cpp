// vm_jit_bridge.cpp — JIT 运行时桥接、W^X Slab 内存池与 ProtoJitTable 入口
#include "vm_jit_internal.h"

namespace pyl {
extern "C" int pyl_jit_backedge_due(VM *vm);
extern "C" void pyl_jit_write_barrier_chunk(VM *vm, GCObject *holder, uint32_t chunk, Value v) {
    gc_barrier_chunk(*vm, holder, chunk, v);
}
static Value jit_try_alloc_tuple(VM &vm, const Value *elems, uint32_t len) {
    if (len == 0 && vm.empty_tuple)
        return v_ptrv(vm.empty_tuple);
    if (!vm.gc.heap)
        return VAL_UNDEF;
    const size_t sz = sizeof(Tuple) + (size_t)len * sizeof(Value);
    GCObject *o = vm.gc.heap->try_allocate_nozero((mm::TypeTag)T_TUPLE, sz);
    if (!o) {
        // 年轻代 bump line 满属于正常状态而非 OOM：回落非移动老年代并提示 safepoint 触发 GC。
        o = vm.gc.heap->try_allocate_old((mm::TypeTag)T_TUPLE, sz);
        if (!o)
            return VAL_UNDEF;
        vm.gc.eval_breaker = 1;
    }
    Tuple *t = (Tuple *)o;
    t->len = len;
    t->hash_ok = 0;
    t->hash = 0;
    if (len) {
        memcpy(t->items, elems, len * sizeof(Value));
        if (gc_fill_barrier_needed(vm, (GCObject *)t))
            for (uint32_t i = 0; i < len; i++)
                gc_barrier(vm, (GCObject *)t, t->items[i]);
    }
    return v_ptrv(t);
}
extern "C" Value pyl_jit_materialize_tuple(VM *vm, const Value *elems, uint32_t len) {
    return jit_try_alloc_tuple(*vm, elems, len);
}
extern "C" Value pyl_jit_alloc_tuple_fast(VM *vm, const Value *elems, uint32_t len) {
    return jit_try_alloc_tuple(*vm, elems, len);
}


#if defined(__x86_64__) || defined(_M_X64)
namespace vm_jit_detail {
bool jit_enabled() {
    static const bool v = []() {
        const char *e = getenv("PYLUA_JIT");
#if defined(PYLUA_APICHECK) || defined(PYLUA_DEBUG)
        return (e && e[0] == '1');
#else
        return !(e && e[0] == '0');
#endif
    }();
    return v;
}
bool jit_debug() {
    static const bool v = []() {
        const char *e = getenv("PYLUA_JIT_DEBUG");
        return (e && e[0] == '1');
    }();
    return v;
}

static constexpr size_t kMaxJitExecBytes = 64u * 1024u * 1024u;
static std::atomic<size_t> g_jit_exec_bytes{0};

uint8_t *alloc_exec_rw(size_t sz) {
    size_t cur = g_jit_exec_bytes.load(std::memory_order_relaxed);
    while (true) {
        if (sz > kMaxJitExecBytes || cur > kMaxJitExecBytes - sz)
            return nullptr;
        if (g_jit_exec_bytes.compare_exchange_weak(cur, cur + sz, std::memory_order_relaxed))
            break;
    }
#ifdef _WIN32
    void *p = VirtualAlloc(nullptr, sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    void *p = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED)
        p = nullptr;
#endif
    if (!p) {
        g_jit_exec_bytes.fetch_sub(sz, std::memory_order_relaxed);
        return nullptr;
    }
    return (uint8_t *)p;
}
bool finalize_exec_rx(uint8_t *p, size_t sz) {
    if (!p)
        return false;
#ifdef _WIN32
    DWORD old = 0;
    if (!VirtualProtect(p, sz, PAGE_EXECUTE_READ, &old))
        return false;
    FlushInstructionCache(GetCurrentProcess(), p, sz);
    return true;
#else
    if (mprotect(p, sz, PROT_READ | PROT_EXEC) != 0)
        return false;
#if defined(__aarch64__) || defined(_M_ARM64)
    __builtin___clear_cache(reinterpret_cast<char *>(p), reinterpret_cast<char *>(p) + sz);
#endif
    return true;
#endif
}
void free_exec(uint8_t *p, size_t sz) {
    if (!p)
        return;
    g_jit_exec_bytes.fetch_sub(sz, std::memory_order_relaxed);
#ifdef _WIN32
    (void)sz;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, sz);
#endif
}

bool set_exec_rw(uint8_t *p, size_t sz) {
    if (!p)
        return false;
#ifdef _WIN32
    DWORD old = 0;
    return VirtualProtect(p, sz, PAGE_READWRITE, &old) != 0;
#else
    return mprotect(p, sz, PROT_READ | PROT_WRITE) == 0;
#endif
}

void free_slab(JitSlab *s) {
    if (!s)
        return;
    if (s->base) {
        free_exec(s->base, s->cap);
        s->base = nullptr;
    }
    delete s;
}

void arena_release(JitSlab *s) {
    if (!s)
        return;
    if (s->live.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        free_slab(s);
    }
}

struct TlJitSlab {
    JitSlab *cur = nullptr;
    ~TlJitSlab() {
        if (cur) {
            arena_release(cur);
            cur = nullptr;
        }
    }
};

thread_local TlJitSlab tl_jit_slab;

static size_t os_page_size() {
    static size_t cached = []() -> size_t {
#ifdef _WIN32
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        return si.dwPageSize ? (size_t)si.dwPageSize : size_t(4096);
#else
        long sz = sysconf(_SC_PAGESIZE);
        return sz > 0 ? (size_t)sz : size_t(4096);
#endif
    }();
    return cached;
}

uint8_t *arena_publish(const uint8_t *src, size_t sz, JitSlab **out_slab) {
    if (sz == 0 || sz > kMaxJitExecBytes)
        return nullptr;
    const size_t pg = os_page_size();
    const size_t pg_mask = pg - 1;
    const size_t kSlabSize = (size_t(64 * 1024) + pg_mask) & ~pg_mask;
    size_t aligned = (sz + 15) & ~size_t(15);
    if (aligned > kSlabSize / 2) {
        size_t cap = (aligned + pg_mask) & ~pg_mask;
        uint8_t *mem = alloc_exec_rw(cap);
        if (!mem)
            return nullptr;
        memcpy(mem, src, sz);
        if (!finalize_exec_rx(mem, cap)) {
            free_exec(mem, cap);
            mem = nullptr;
            return nullptr;
        }
        JitSlab *s = new (std::nothrow) JitSlab();
        if (!s) {
            free_exec(mem, cap);
            mem = nullptr;
            return nullptr;
        }
        s->base = mem;
        s->cap = cap;
        s->used = aligned;
        s->live.store(1, std::memory_order_relaxed);
        *out_slab = s;
        return mem;
    }
    // 单线程 VM 亲和性约束：tl_jit_slab 仅由本线程编译与执行；若未来支持跨线程迁移执行 Proto，
    // 需在 s->live > 1 时分配新 slab 或仅对未用页切换 W^X，避免剥夺其他线程的 EXEC 权限。
    JitSlab *s = tl_jit_slab.cur;
    if (s && s->live.load(std::memory_order_acquire) == 1 && s->used > 0) {
        s->used = 0;
    }
    bool is_new_slab = false;
    if (s && s->live.load(std::memory_order_acquire) > 1) {
        size_t next_pg = (s->used + pg_mask) & ~pg_mask;
        if (next_pg + aligned <= s->cap) {
            s->used = next_pg;
        } else {
            arena_release(s);
            tl_jit_slab.cur = nullptr;
            s = nullptr;
        }
    }
    if (!s || s->used + aligned > s->cap) {
        if (s) {
            arena_release(s);
            tl_jit_slab.cur = nullptr;
            s = nullptr;
        }
        uint8_t *mem = alloc_exec_rw(kSlabSize);
        if (!mem)
            return nullptr;
        s = new (std::nothrow) JitSlab();
        if (!s) {
            free_exec(mem, kSlabSize);
            mem = nullptr;
            return nullptr;
        }
        s->base = mem;
        s->cap = kSlabSize;
        s->used = 0;
        s->live.store(1, std::memory_order_relaxed);
        tl_jit_slab.cur = s;
        is_new_slab = true;
    }
    size_t rx_off = 0, rx_len = s->cap;
    if (!is_new_slab) {
        rx_off = s->used & ~pg_mask;
        rx_len = ((s->used + aligned + pg_mask) & ~pg_mask) - rx_off;
        if (!set_exec_rw(s->base + rx_off, rx_len))
            return nullptr;
    }
    uint8_t *dst = s->base + s->used;
    memcpy(dst, src, sz);
    if (!finalize_exec_rx(s->base + rx_off, rx_len)) {
        (void)finalize_exec_rx(s->base + rx_off, rx_len);
        arena_release(s);
        tl_jit_slab.cur = nullptr;
        return nullptr;
    }
    s->used += aligned;
    s->live.fetch_add(1, std::memory_order_relaxed);
    *out_slab = s;
    return dst;
}

uint8_t *jit_arena_publish_cb(void *, const uint8_t *src, size_t sz, void **out_slab) {
    JitSlab *s = nullptr;
    uint8_t *mem = arena_publish(src, sz, &s);
    *out_slab = s;
    return mem;
}

} // namespace vm_jit_detail

namespace {
using namespace pyl::vm_jit_detail;
struct ProtoJitTable {
    LoopSlot slots[kMaxLoopsPerProto];
    uint8_t count = 0;
};

LoopSlot *find_or_add_slot(ProtoJitTable *tbl, uint32_t entry_pc, uint32_t backedge_pc) {
    for (uint8_t i = 0; i < tbl->count; i++) {
        if (tbl->slots[i].entry_pc == entry_pc && tbl->slots[i].backedge_pc == backedge_pc)
            return &tbl->slots[i];
    }
    if (tbl->count >= kMaxLoopsPerProto)
        return nullptr;
    LoopSlot *s = &tbl->slots[tbl->count++];
    *s = LoopSlot{};
    s->entry_pc = entry_pc;
    s->backedge_pc = backedge_pc;
    return s;
}

ProtoJitTable *ensure_jit_table(VM &vm, Proto *p) {
    if (p->jit_data)
        return (ProtoJitTable *)p->jit_data;
    ProtoJitTable *tbl = (ProtoJitTable *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, sizeof(ProtoJitTable));
    if (!tbl)
        return nullptr;
    *tbl = ProtoJitTable{};
    p->jit_data = tbl;
    return tbl;
}

uint32_t pyl_jit_exec(VM &vm, Frame *ci, Proto *p, ProtoJit *pj) {
    JitCtx ctx;
    ctx.vm = &vm;
    ctx.ci = ci;
    ctx.base = ci->base;
    ctx.k = p->k;
    ctx.proto = p;
    ctx.breaker = &vm.gc.eval_breaker;
    if (ci && ci->func && v_is_ptr(*ci->func) && v_ptr(*ci->func)->tt == T_FUNCTION) {
        Function *fn = (Function *)v_ptr(*ci->func);
        if (fn->nupvals > 0 && fn->upvals && fn->upvals[0] && fn->upvals[0]->slot) {
            Value ev = *fn->upvals[0]->slot;
            if (v_is_ptr(ev) && v_ptr(ev)->tt == T_DICT)
                ctx.env = (Dict *)v_ptr(ev);
        }
    }
    typedef uint32_t (*Fn)(JitCtx *);
    Fn fn = (Fn)(void *)pj->code;
    for (int hop = 0; hop < 64; hop++) {
        ctx.exit_id = -1;
        uint32_t next_pc = fn(&ctx);
        if (next_pc == 0xFFFFFFFEu) {
            if (ci && p && p->code)
                ci->saved_pc = p->code + pj->entry_pc + 1;
            vm.gc.oom_pending = 1;
            pyl_throw_oom(vm, sizeof(Tuple));
        }
        if (ctx.exit_id < 0 || (uint32_t)ctx.exit_id >= pj->num_exits || !pj->exits)
            return next_pc;
        GuardExit &gx = pj->exits[ctx.exit_id];
        if (!gx.code && !gx.dead && ++gx.fail_count >= 16) {
            jit::JitCompiledOut b_out;
            if (jit::jit_ir_compile_bridge(vm, p, ci ? ci->base : nullptr, gx.bail_pc, pj->entry_pc,
                                           pj->backedge_pc, jit_arena_publish_cb, nullptr, &b_out)) {
                gx.code = b_out.code;
                gx.code_size = b_out.code_size;
                gx.slab = (JitSlab *)b_out.slab;
                if (b_out.uses_type_epoch && !pj->uses_type_epoch) {
                    pj->uses_type_epoch = true;
                    pj->dep_type_epoch = vm.type_dict_epoch;
                }
                if (b_out.uses_builtins_epoch && !pj->uses_builtins_epoch) {
                    pj->uses_builtins_epoch = true;
                    pj->dep_builtins_epoch = vm.builtins ? vm.builtins->version : vm.builtins_epoch;
                }
                if (b_out.uses_young_ic && !pj->uses_young_ic) {
                    pj->uses_young_ic = true;
                    pj->dep_young_epoch = vm.ic_young_epoch;
                }
                if (b_out.uses_old_ic && !pj->uses_old_ic) {
                    pj->uses_old_ic = true;
                    pj->dep_addr_epoch = vm.ic_addr_epoch;
                }
            } else {
                gx.dead = true;
            }
        }
        if (!gx.code)
            return next_pc;
        Fn bfn = (Fn)(void *)gx.code;
        uint32_t bnext = bfn(&ctx);
        if (bnext == 0xFFFFFFFEu) {
            if (ci && p && p->code)
                ci->saved_pc = p->code + pj->entry_pc + 1;
            vm.gc.oom_pending = 1;
            pyl_throw_oom(vm, sizeof(Tuple));
        }
        if (bnext != pj->entry_pc || vm.gc.eval_breaker || pyl_jit_backedge_due(&vm))
            return bnext;
    }
    return pj->entry_pc;
}

bool pyl_jit_try_compile_with_base(VM &vm, Proto *p, uint32_t entry_pc, uint32_t backedge_pc, Value *sample_base) {
    if (!jit_enabled())
        return false;
    if (entry_pc >= p->ncode || backedge_pc >= p->ncode || entry_pc > backedge_pc)
        return false;
    Instruction bi = p->code[backedge_pc];
    if (i_op(bi) != OP_JMP || (int64_t)backedge_pc + 1 + i_sj(bi) != (int64_t)entry_pc)
        return false;
    ProtoJitTable *tbl = ensure_jit_table(vm, p);
    if (!tbl)
        return false;
    LoopSlot *slot = find_or_add_slot(tbl, entry_pc, backedge_pc);
    if (!slot)
        return false;
    if (slot->jit)
        return true;
    try {
        ProtoJit *pj = compile_template_loop(vm, p, sample_base, entry_pc, backedge_pc);
        if (!pj)
            return false;
        slot->jit = pj;
        return true;
    } catch (...) {
        return false;
    }
}
} // namespace

bool pyl_jit_try_compile(VM &vm, Proto *p, uint32_t entry_pc, uint32_t backedge_pc) {
    return pyl_jit_try_compile_with_base(vm, p, entry_pc, backedge_pc, nullptr);
}

uint32_t pyl_jit_run(VM &vm, Frame *ci, Proto *p) {
    ProtoJitTable *tbl = (ProtoJitTable *)p->jit_data;
    if (!tbl || tbl->count == 0 || !tbl->slots[0].jit)
        return 0;
    return pyl_jit_exec(vm, ci, p, tbl->slots[0].jit);
}

bool pyl_jit_try_run(VM &vm, Frame *ci, Proto *p, uint32_t entry_pc, uint32_t backedge_pc, uint32_t *next_pc) {
    if (!jit_enabled())
        return false;
    ProtoJitTable *tbl = ensure_jit_table(vm, p);
    if (!tbl)
        return false;
    LoopSlot *slot = find_or_add_slot(tbl, entry_pc, backedge_pc);
    if (!slot)
        return false;
    ProtoJit *pj = slot->jit;
    if (pj && ((pj->uses_type_epoch && pj->dep_type_epoch != vm.type_dict_epoch) ||
               (pj->uses_builtins_epoch &&
                pj->dep_builtins_epoch != (vm.builtins ? vm.builtins->version : vm.builtins_epoch)) ||
               (pj->uses_young_ic && pj->dep_young_epoch != vm.ic_young_epoch) ||
               (pj->uses_old_ic && pj->dep_addr_epoch != vm.ic_addr_epoch))) {
        if (pj->exits) {
            for (uint32_t ei = 0; ei < pj->num_exits; ei++) {
                if (pj->exits[ei].slab)
                    arena_release(pj->exits[ei].slab);
                else if (pj->exits[ei].code)
                    free_exec(pj->exits[ei].code, pj->exits[ei].code_size);
            }
            vm.alloc_fn(vm.alloc_ud, pj->exits, sizeof(GuardExit) * pj->num_exits, 0);
            pj->exits = nullptr;
            pj->num_exits = 0;
        }
        if (pj->slab) {
            arena_release(pj->slab);
            pj->slab = nullptr;
        } else if (pj->code) {
            free_exec(pj->code, pj->code_size);
        }
        pj->code = nullptr;
        vm.alloc_fn(vm.alloc_ud, pj, sizeof(ProtoJit), 0);
        pj = nullptr;
        slot->jit = nullptr;
        slot->bail_streak = 0;
        if (++slot->recompile_n >= 4)
            slot->hot |= 0x80000000u;
        else
            slot->hot = 0;
    }
    if (!pj) {
        if (slot->hot & 0x80000000u)
            return false;
        if (++slot->hot < 32u)
            return false;
        if (!pyl_jit_try_compile_with_base(vm, p, entry_pc, backedge_pc, ci ? ci->base : nullptr)) {
            if (jit_debug())
                fprintf(stderr, "[jit] compile FAIL entry=%u back=%u proto=%s\n", entry_pc, backedge_pc,
                        p->name ? p->name->data : "?");
            slot->hot |= 0x80000000u;
            uint32_t nback = 0;
            for (uint32_t i = 0; i < p->ncode; i++) {
                Instruction ins = p->code[i];
                if (i_op(ins) == OP_JMP && i_sj(ins) < 0)
                    nback++;
            }
            if (tbl->count >= nback) {
                bool all_dead = true;
                for (uint8_t i = 0; i < tbl->count; i++) {
                    if (tbl->slots[i].jit || !(tbl->slots[i].hot & 0x80000000u)) {
                        all_dead = false;
                        break;
                    }
                }
                if (all_dead)
                    p->jit_hot |= 0x80000000u;
            }
            return false;
        }
        pj = slot->jit;
        if (!pj)
            return false;
        if (jit_debug())
            fprintf(stderr, "[jit] compile OK entry=%u end=%u full=%d bytes=%zu proto=%s\n", pj->entry_pc, pj->end_pc,
                    (int)pj->full_loop, pj->code_size, p->name ? p->name->data : "?");
    }
    *next_pc = pyl_jit_exec(vm, ci, p, pj);
    if (*next_pc == entry_pc && !vm.gc.eval_breaker && !pyl_jit_backedge_due(&vm)) {
        if (++slot->bail_streak >= 16) {
            if (pj->exits) {
                for (uint32_t ei = 0; ei < pj->num_exits; ei++) {
                    if (pj->exits[ei].slab)
                        arena_release(pj->exits[ei].slab);
                    else if (pj->exits[ei].code)
                        free_exec(pj->exits[ei].code, pj->exits[ei].code_size);
                }
                vm.alloc_fn(vm.alloc_ud, pj->exits, sizeof(GuardExit) * pj->num_exits, 0);
                pj->exits = nullptr;
                pj->num_exits = 0;
            }
            if (pj->slab) {
                arena_release(pj->slab);
                pj->slab = nullptr;
            } else if (pj->code) {
                free_exec(pj->code, pj->code_size);
            }
            pj->code = nullptr;
            vm.alloc_fn(vm.alloc_ud, pj, sizeof(ProtoJit), 0);
            pj = nullptr;
            slot->jit = nullptr;
            slot->hot |= 0x80000000u;
        }
    } else {
        slot->bail_streak = 0;
    }
    if (jit_debug()) {
        static int dbg_n = 0;
        if (dbg_n < 20) {
            dbg_n++;
            fprintf(stderr, "[jit] run entry=%u back=%u -> next=%u\n", entry_pc, backedge_pc, *next_pc);
        }
    }
    return true;
}

void pyl_jit_free_proto(VM &vm, Proto *p) {
    if (!p || !p->jit_data)
        return;
    ProtoJitTable *tbl = (ProtoJitTable *)p->jit_data;
    for (uint8_t i = 0; i < tbl->count; i++) {
        ProtoJit *pj = tbl->slots[i].jit;
        if (!pj)
            continue;
        if (pj->exits) {
            for (uint32_t ei = 0; ei < pj->num_exits; ei++) {
                if (pj->exits[ei].slab)
                    arena_release(pj->exits[ei].slab);
                else if (pj->exits[ei].code)
                    free_exec(pj->exits[ei].code, pj->exits[ei].code_size);
            }
            vm.alloc_fn(vm.alloc_ud, pj->exits, sizeof(GuardExit) * pj->num_exits, 0);
            pj->exits = nullptr;
            pj->num_exits = 0;
        }
        if (pj->slab) {
            arena_release(pj->slab);
            pj->slab = nullptr;
        } else if (pj->code) {
            free_exec(pj->code, pj->code_size);
        }
        pj->code = nullptr;
        vm.alloc_fn(vm.alloc_ud, pj, sizeof(ProtoJit), 0);
        pj = nullptr;
        tbl->slots[i].jit = nullptr;
    }
    vm.alloc_fn(vm.alloc_ud, tbl, sizeof(ProtoJitTable), 0);
    tbl = nullptr;
    p->jit_data = nullptr;
}

#else // !(__x86_64__ || _M_X64)

bool pyl_jit_try_compile(VM &, Proto *, uint32_t, uint32_t) { return false; }
uint32_t pyl_jit_run(VM &, Frame *, Proto *) { return 0; }
bool pyl_jit_try_run(VM &, Frame *, Proto *, uint32_t, uint32_t, uint32_t *) { return false; }
void pyl_jit_free_proto(VM &, Proto *p) {
    if (p)
        p->jit_data = nullptr;
}

#endif // x86-64

} // namespace pyl

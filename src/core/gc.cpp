// gc.cpp — mm::Heap 的引擎 façade（三色 + 增量 major）
// ============================================================================
// 唯一收集器是 mm::Heap（src/mm）。本文件只保留引擎侧：
//   · 类型注册表（35 个 gc_trav_*/gc_free_* 原样复用）；
//   · 根枚举（gc_mark_roots 的既有知识全部保留）；
//   · uid 侧表 / payload size-class 池 / 弱回调队列；
//   · 分配、屏障、minor/full/增量步进、统计与配置的转发。
// ============================================================================
#include "../pyl.h"
#include "fiber_event.h"
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#define _write write
#endif
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace pyl {

void rt_fiber_green_mark_roots(VM &vm); // fiber_mod.cpp：GreenThread 调度器表（裸协程指针）挂根
void re_free_prog(void *prog); // regex.cpp：释放编译产物（gc_free_regex 回收钩子）

// 注册表分派失败：法证版退役，保留最小 abort（Phase 5 再补最小校验）。
[[noreturn]] static void gc_registry_abort() {
    std::fprintf(stderr, "pylua: GC type registry dispatch failure\n");
    std::abort();
}
#define gc_registry_abort_forensic(...) gc_registry_abort()

// GC 内部数组扩容（冷路径；弱回调队列等使用）：容量倍增，走 vm.alloc_fn。
#if defined(_MSC_VER)
#define PYL_GC_NOINLINE __declspec(noinline)
#else
#define PYL_GC_NOINLINE __attribute__((noinline))
#endif
PYL_GC_NOINLINE static void *gc_arr_grow(VM &vm, void *arr, uint32_t cap, uint32_t *ncap_out, size_t elemsz,
                                         uint32_t seed) {
    if (cap >= 0x40000000u)
        return nullptr;
    uint32_t ncap = cap ? cap * 2 : seed;
    void *q = vm.alloc_fn(vm.alloc_ud, arr, (size_t)cap * elemsz, (size_t)ncap * elemsz);
    *ncap_out = ncap;
    return q;
}

// 引擎 traverse 已改为 (Heap&, GCObject*, SlotVisitor&)（Phase 2）：所有可写槽都经
// visitor 暴露，搬迁时就地写回。非 traverse 的引擎代码（根枚举/协程重扫等）仍用 VM& 入口。
static inline void gc_mark_value(VM &vm, Value *slot) {
    if (vm.gc.heap)
        vm.gc.heap->mark_value(slot);
}
template <class T> static inline void gc_mark_obj(VM &vm, T **slot) {
    if (!slot || !*slot)
        return;
    GCObject *o = reinterpret_cast<GCObject *>(*slot);
    if (vm.gc.heap)
        vm.gc.heap->mark_object_slot(&o);
    *slot = reinterpret_cast<T *>(o);
}
static inline void gc_mark_value(mm::SlotVisitor &v, Value *slot) { v.visit(slot); }
template <class T> static inline void gc_mark_obj(mm::SlotVisitor &v, T **slot) {
    if (!slot || !*slot)
        return;
    GCObject *o = reinterpret_cast<GCObject *>(*slot);
    v.visit(&o); // visit_object：搬迁时就地写回新地址
    *slot = reinterpret_cast<T *>(o);
}
static inline void mark_obj_gray(VM &vm, GCObject *o) {
    if (vm.gc.heap)
        vm.gc.heap->mark_object(o);
}

static void gc_ensure_registry();
static bool weak_pending_push(VM &vm, Value cb, Value ref);
static void gc_shrink_suspended_stacks(VM &vm);

// ===== 稳定身份 uid 侧表 =====
// ---------------- 惰性 uid 侧表 ----------------
// GCObject 头不再内联 uid（16B）。id()/默认 hash/LRU/插件身份键首次请求时插入
// (对象地址 -> uid)；对象搬迁时 gc_copy_young 调 gc_uid_move 改键，对象释放时
// sweep_release / young 收口 / free_all 删除——漏删会让新对象继承旧 uid（IC 假命中/身份串味）。
// 开放寻址 + 墓碑：负载（活+墓碑）> 50% 扩容，保证 GC 期 move 的删+插永不失败在容量上。
static constexpr uintptr_t GC_UID_TOMB = 1; // 墓碑哨兵（真实对象地址不可能为 1）
static inline uint64_t gc_uid_hash(uintptr_t p) { return (uint64_t)(p >> 4) * 0x9E3779B97F4A7C15ull; }
// 查找槽：命中返回项；未命中返回可写槽（首个墓碑优先，否则首个空槽）。cap==0 返回 nullptr。
// 探测步数上界=cap：表若被墓碑/活项填满（不变式破或异常构造），也必须返回而非死循环；
// 返回 nullptr 时调用方按"无空槽"走扩容/重哈希。
static GC::UidEnt *gc_uid_slot(VM &vm, GCObject *o, bool *found) {
    GC &g = vm.gc;
    if (!g.uids || !g.uids_cap) {
        *found = false;
        return nullptr;
    }
    // 侧表容量必须是 2 的幂；异常值视为表已损坏，交由调用方重建/跳过。
    if ((g.uids_cap & (g.uids_cap - 1u)) != 0 || g.uids_cap > (1u << 30)) {
        *found = false;
        return nullptr;
    }
    uint32_t mask = g.uids_cap - 1;
    uint32_t i = (uint32_t)(gc_uid_hash((uintptr_t)o) & mask);
    GC::UidEnt *tomb = nullptr;
    for (uint32_t steps = 0; steps < g.uids_cap; steps++) {
        GC::UidEnt *e = &g.uids[i];
        if (!e->o) {
            *found = false;
            return tomb ? tomb : e;
        }
        if ((uintptr_t)e->o == GC_UID_TOMB) {
            if (!tomb)
                tomb = e;
        } else if (e->o == o) {
            *found = true;
            return e;
        }
        i = (i + 1) & mask;
    }
    *found = false;
    return tomb; // 无空槽：有墓碑返回它（可复用），全活返回 nullptr（调用方扩容）
}
// 重建到 ncap（ncap 为 2 的幂，且 >= 当前活项数的 2 倍）：只搬活键值。
// 成功时墓碑计数归零（旧表的墓碑不进入新表）。
PYL_GC_NOINLINE static bool gc_uid_rehash_to(VM &vm, uint32_t ncap) {
    GC &g = vm.gc;
    GC::UidEnt *ne = (GC::UidEnt *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, (size_t)ncap * sizeof(GC::UidEnt));
    if (!ne)
        return false;
    memset(ne, 0, (size_t)ncap * sizeof(GC::UidEnt));
    uint32_t mask = ncap - 1;
    for (uint32_t i = 0; i < g.uids_cap; i++) {
        GCObject *k = g.uids[i].o;
        if (!k || (uintptr_t)k == GC_UID_TOMB)
            continue;
        uint32_t j = (uint32_t)(gc_uid_hash((uintptr_t)k) & mask);
        while (ne[j].o)
            j = (j + 1) & mask;
        ne[j] = g.uids[i];
    }
    if (g.uids)
        vm.alloc_fn(vm.alloc_ud, g.uids, (size_t)g.uids_cap * sizeof(GC::UidEnt), 0);
    g.uids = ne;
    g.uids_cap = ncap;
    g.uids_tomb = 0;
    return true;
}
// 扩容并重建（GC 期也可能被 move 触发：只搬键值，不依赖任何 GC 状态）
PYL_GC_NOINLINE static bool gc_uid_grow(VM &vm) {
    GC &g = vm.gc;
    // 溢出守卫：cap 已是 2^30 时再倍增会回绕成 0（随后按 -1 掩码越界写）。
    if (g.uids_cap >= 0x40000000u)
        return false;
    uint32_t ncap = g.uids_cap ? g.uids_cap * 2 : 64;
    return gc_uid_rehash_to(vm, ncap);
}
// 容量不足时整理：活项不足 1/4 ⇒ 同容量重哈希（只清墓碑，不涨内存）；否则倍增。
static bool gc_uid_make_room(VM &vm) {
    GC &g = vm.gc;
    uint32_t cap = g.uids_cap ? g.uids_cap : 64;
    if (g.uids_cap && (uint64_t)(g.uids_n + 1) * 4 <= (uint64_t)cap)
        return gc_uid_rehash_to(vm, cap);
    return gc_uid_grow(vm);
}
// 内部：已知 uid 的插入（move 用）。容量由 50% 负载保证——move 是"删+插"，
// 若不在这里检查负载，多轮 minor 搬同一个对象会不断累积墓碑，直到探测环里
// 既无空槽也无墓碑，后续任何未命中查找都死循环。
static void gc_uid_insert_raw(VM &vm, GCObject *o, uint64_t uid) {
    GC &g = vm.gc;
    bool found = false;
    GC::UidEnt *e = gc_uid_slot(vm, o, &found);
    if (found) {
        e->uid = uid;
        return;
    }
    // 活+墓碑超过 50% 或探测无空槽：先整理/扩容
    if (!e || (uint64_t)(g.uids_n + g.uids_tomb + 1) * 2 >= (uint64_t)g.uids_cap) {
        if (!gc_uid_make_room(vm)) {
            fprintf(stderr, "pylua: fatal: out of memory growing uid side table (GC)\n");
            abort();
        }
        bool f2 = false;
        e = gc_uid_slot(vm, o, &f2);
        if (f2) {
            e->uid = uid;
            return;
        }
        if (!e) {
            fprintf(stderr, "pylua: fatal: uid side table full after growth (GC)\n");
            abort();
        }
    }
    if ((uintptr_t)e->o == GC_UID_TOMB)
        g.uids_tomb--;
    e->o = o;
    e->uid = uid;
    o->flags |= mm::OBJ_FLAG_HAS_UID;
    g.uids_n++;
}
// 搬迁改键：把 from 的 uid 转给新地址 to（无登记则无操作，快路径只看 OBJ_FLAG_HAS_UID）
static void gc_uid_move(VM &vm, GCObject *from, GCObject *to) {
    GC &g = vm.gc;
    if (!g.uids_n || !from || !(from->flags & mm::OBJ_FLAG_HAS_UID))
        return;
    bool found = false;
    GC::UidEnt *e = gc_uid_slot(vm, from, &found);
    if (!found)
        return;
    uint64_t uid = e->uid;
    e->o = (GCObject *)GC_UID_TOMB;
    g.uids_n--;
    g.uids_tomb++;
    gc_uid_insert_raw(vm, to, uid);
}
// 释放删除（幂等；未登记对象短路）
static void gc_uid_erase(VM &vm, GCObject *o) {
    GC &g = vm.gc;
    if (!g.uids_n || !o || !(o->flags & mm::OBJ_FLAG_HAS_UID))
        return;
    bool found = false;
    GC::UidEnt *e = gc_uid_slot(vm, o, &found);
    if (!found)
        return;
    e->o = (GCObject *)GC_UID_TOMB;
    g.uids_n--;
    g.uids_tomb++;
}
static void gc_uid_clear(VM &vm) {
    GC &g = vm.gc;
    if (g.uids)
        vm.alloc_fn(vm.alloc_ud, g.uids, (size_t)g.uids_cap * sizeof(GC::UidEnt), 0);
    g.uids = nullptr;
    g.uids_cap = 0;
    g.uids_n = 0;
    g.uids_tomb = 0;
}
// 只读身份查询：不分配、不重入、不登记（C++ 回滚/清理析构等异常展开路径专用）。
// 未登记返回 0。调用方须自行区分"0 = 无身份"与真实 uid。
uint64_t gc_obj_uid_peek(VM &vm, GCObject *o) {
    GC &g = vm.gc;
    if (!o || !g.uids_n)
        return 0;
    bool found = false;
    GC::UidEnt *e = gc_uid_slot(vm, o, &found);
    return (found && e) ? e->uid : 0;
}
uint64_t gc_obj_uid(VM &vm, GCObject *o) {
    GC &g = vm.gc;
    if (!o)
        return 0;
    bool found = false;
    GC::UidEnt *e = gc_uid_slot(vm, o, &found);
    if (found)
        return e->uid;
    // 负载控制：活+墓碑超过 50% 即整理（墓碑主导时同容量重哈希，否则倍增）
    if (!e || (uint64_t)(g.uids_n + g.uids_tomb + 1) * 2 >= (uint64_t)g.uids_cap) {
        if (!gc_uid_make_room(vm))
            pyl_error(vm, EXC_MEMORY, "out of memory growing uid side table");
        e = gc_uid_slot(vm, o, &found);
        if (found)
            return e->uid;
    }
    if (!e)
        pyl_error(vm, EXC_MEMORY, "uid side table has no free slot");
    if ((uintptr_t)e->o == GC_UID_TOMB)
        g.uids_tomb--;
    e->o = o;
    e->uid = ++g.next_uid;
    o->flags |= mm::OBJ_FLAG_HAS_UID;
    g.uids_n++;
    return e->uid;
}

// ===== 类型注册表 + traverse/根枚举 =====

// ---------------- TypeTag 注册表 ----
// traverse/free_payload 按类型注册表分派
static void gc_free_none(VM &, GCObject *); // 前置声明：注册表据此判"无外置载荷"
static GcTraverseFn g_gc_trav[T_COUNT];
static GcFreeFn g_gc_free[T_COUNT];
static bool g_gc_has_payload[T_COUNT]; // false = 无外置载荷（扫尾整跳过 free 钩子调用）
const char *g_gc_names[T_COUNT];       // 外部链接（gc_internal.h；法证输出用）

void gc_register_type(TypeTag tt, const char *name, GcTraverseFn trav, GcFreeFn fre) {
    if ((unsigned)tt >= (unsigned)T_COUNT) {
        fprintf(stderr, "pylua: gc_register_type tag %d out of range — aborting\n", (int)tt);
        abort();
    }
    g_gc_trav[tt] = trav;
    g_gc_free[tt] = fre;
    g_gc_has_payload[tt] = (fre != gc_free_none);
    g_gc_names[tt] = name;
}

// 白盒诊断（声明见 tests/test_all.cpp）：未注册 tag 数（0=完整；buf 可 null）。
int gc_registry_missing(char *buf, int cap) {
    gc_ensure_registry();
    int n = 0, off = 0;
    for (int t = 0; t < (int)T_COUNT; t++)
        if (!g_gc_trav[t] || !g_gc_free[t]) {
            n++;
            if (buf && off < cap - 1)
                off += snprintf(buf + off, (size_t)(cap - off), "%s%d", n > 1 ? " " : "", t);
        }
    return n;
}

// ---- traverse 小函数 ----
static void gc_trav_none(mm::Heap &, GCObject *, mm::SlotVisitor &) {}
static void gc_trav_list(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    List *l = (List *)o;
    ListStrat st = list_strat(l);
    if (st == LIST_STRAT_INT48 || st == LIST_STRAT_DOUBLE) {
#ifdef PYLUA_APICHECK
        for (uint32_t i = 0; i < l->size; i++) {
            if ((st == LIST_STRAT_INT48 && !v_is_int(l->items[i])) ||
                (st == LIST_STRAT_DOUBLE && !v_is_double(l->items[i]))) {
                fprintf(stderr, "pylua: fatal: list strategy invariant violated\n");
                abort();
            }
        }
#endif
        return;
    }
    v.visit_values(l->items, l->size);
}
static void gc_trav_dict(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Dict *d = (Dict *)o;
    // [0, head) 是删除留下的死前缀（插入恒追加在 esize、不会回填），无需判空遍历
    for (uint32_t i = d->head; i < d->esize; i++) {
        if (d->entries[i].k == VAL_UNDEF)
            continue;
        gc_mark_value(v, &d->entries[i].k);
        gc_mark_value(v, &d->entries[i].v);
    }
}
static void gc_trav_tuple(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Tuple *t = (Tuple *)o;
    v.visit_values(t->items, t->len);
}
static void gc_trav_proto(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    VM &vm = *static_cast<VM *>(heap.hooks().user);
    Proto *p = (Proto *)o;
    gc_mark_obj(v, &p->annot);
    gc_mark_obj(v, &p->name);
    gc_mark_obj(v, &p->source);
    gc_mark_obj(v, &p->module_name);
    gc_mark_obj(v, &p->doc);
    gc_mark_obj(v, &p->qualname);
    // 五个数组判空：分配失败留下的"计数非零、指针为空"的半建 Proto 不得在遍历时取下标——与 gc_trav_function 同型
    if (p->k)
        for (uint32_t i = 0; i < p->nk; i++)
            gc_mark_value(v, &p->k[i]);
    if (p->protos)
        for (uint32_t i = 0; i < p->nprotos; i++)
            gc_mark_obj(v, &p->protos[i]);
    if (p->upvals)
        for (uint32_t i = 0; i < p->nupvals; i++)
            gc_mark_obj(v, &p->upvals[i].name);
    // param_names：bind_args 的 kw 匹配读此裸 Str** 数组（vm.cpp "unexpected keyword argument" 路径）
    if (p->param_names)
        for (uint32_t i = 0; i < p->nparam_names; i++)
            gc_mark_obj(v, &p->param_names[i]);
    if (p->kwonly_names)
        for (uint32_t i = 0; i < p->nkwonly; i++)
            gc_mark_obj(v, &p->kwonly_names[i]);
    // v18 调试信息：唯一名表（localvars 只存下标，不持有引用）
    if (p->varnames)
        for (uint32_t i = 0; i < p->nvarnames; i++)
            gc_mark_obj(v, &p->varnames[i]);
    if (p->ics) { // 内联缓存槽：只有 1/2/3/7/13/14/15/16 持 GC 引用；aux 与 val 共用 union，须按 kind 区分。
        // 有效性与执行侧同口径（合并代际戳校验）。
        for (uint32_t i = 0; i < p->ic_n; i++) {
            ICSlot &ic = p->ics[i];
            if (!ic_slot_live(vm, ic))
                continue;
            const uint8_t k = ic.kind;
            if (k == 1 || k == 2 || k == 3 || k == 7 || k == 13 || k == 14 || k == 15 || k == 16)
                gc_mark_value(v, &ic.val);
        }
    }
}
// 帧对象：func/code/globals/trace 是脚本引用；ci/co/proto 为裸指针（生命周期由 cache 失效规则保证）
static void gc_trav_frame(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    FrameObj *f = (FrameObj *)o;
    gc_mark_value(v, &f->func);
    gc_mark_value(v, &f->code);
    gc_mark_value(v, &f->globals);
    gc_mark_value(v, &f->trace);
    gc_mark_obj(v, &f->proto); // 代码对象/局部变量调试信息的宿主
}
// 监控状态：回调、tool 名、单例、帧/代码缓存、settrace/setprofile 回调
static void gc_trav_monitor(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    MonitorState *m = (MonitorState *)o;
    for (int t = 0; t < MON_TOOL_COUNT; t++) {
        gc_mark_value(v, &m->names[t]);
        for (int e = 0; e < MON_EV_COUNT; e++)
            gc_mark_value(v, &m->cbs[t][e]);
    }
    gc_mark_value(v, &m->missing);
    gc_mark_value(v, &m->disable);
    gc_mark_value(v, &m->trace_cb);
    gc_mark_value(v, &m->profile_cb);
    gc_mark_obj(v, &m->frame_cache);
    gc_mark_obj(v, &m->code_cache);
}
static void gc_trav_function(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Function *f = (Function *)o;
    gc_mark_obj(v, &f->p);
    for (uint32_t i = 0; i < f->nupvals; i++)
        gc_mark_obj(v, &f->upvals[i]);
    gc_mark_obj(v, &f->defaults);
    gc_mark_obj(v, &f->kw_defaults);
    gc_mark_obj(v, &f->attrs);
    gc_mark_obj(v, &f->slots);
}
static void gc_trav_native(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Native *n = (Native *)o;
    gc_mark_obj(v, &n->name);
    gc_mark_value(v, &n->owner);
}
static void gc_trav_file(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    File *f2 = (File *)o;
    gc_mark_obj(v, &f2->enc);
    gc_mark_obj(v, &f2->errs);
    gc_mark_obj(v, &f2->name);
    gc_mark_obj(v, &f2->mode_s);
}
static void gc_trav_bound(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Bound *b = (Bound *)o;
    gc_mark_value(v, &b->self);
    gc_mark_value(v, &b->func);
}
static void gc_trav_wrapper(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Wrapper *w = (Wrapper *)o; // property: a-d 四脚本引用；class/static: a（b-d 构造点置 None）
    gc_mark_value(v, &w->a);
    gc_mark_value(v, &w->b);
    gc_mark_value(v, &w->c);
    gc_mark_value(v, &w->d);
}
static void gc_trav_slice(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Slice *s = (Slice *)o; // 三槽位原样存任意脚本值（3.12+ 不收窄）
    gc_mark_value(v, &s->start);
    gc_mark_value(v, &s->stop);
    gc_mark_value(v, &s->step);
}
static void gc_trav_upval(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Upvalue *u = (Upvalue *)o;
    gc_mark_value(v, &u->closed);
    if (u->slot)
        gc_mark_value(v, u->slot); // open 值在栈上（栈同为根）
}
static void gc_trav_type(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    VM &vm = *static_cast<VM *>(heap.hooks().user);
    Type *t = (Type *)o;
    gc_mark_obj(v, &t->name);
    gc_mark_obj(v, &t->dict);
    for (uint32_t i = 0; i < t->nmro; i++)
        gc_mark_obj(v, &t->mro[i]);
    gc_mark_obj(v, &t->meta);
    gc_mark_obj(v, &t->qualname);
    for (uint32_t i = 0; i < t->nbases && t->bases; i++)
        gc_mark_obj(v, &t->bases[i]);
    // M-4：子类弱引用表——强标 List 与 WeakRef 对象本身（WeakRef.trav 不追 referent，弱语义保持：死子类可回收）
    gc_mark_obj(v, &t->subclasses_wrefs);
    gc_mark_obj(v, &t->shape_root); // 布局根（item 2）
    // per-Type 属性缓存：仅当前代际有效；陈旧项直接清空，避免 pin 住已死 Str*/Type*。
    for (int i = 0; i < TYPE_ATTR_CACHE_SLOTS; i++) {
        TypeAttrCacheEntry &ce = t->attr_cache[i];
        if (ce.epoch != 0 && ce.epoch == vm.type_dict_epoch) {
            gc_mark_obj(v, &ce.name);
            gc_mark_value(v, &ce.value);
            gc_mark_obj(v, &ce.owner);
        } else if (ce.epoch != 0 || ce.name || ce.owner || ce.value != VAL_UNDEF) {
            ce.name = nullptr;
            ce.value = VAL_UNDEF;
            ce.owner = nullptr;
            ce.epoch = 0;
        }
    }
    // 描述符目标缓存：同口径——失效槽位直接清空。
    for (int i = 0; i < TYPE_DESCR_CACHE_SLOTS; i++) {
        DescrCacheEntry &de = t->descr_cache[i];
        if (de.epoch != 0 && de.epoch == vm.type_dict_epoch) {
            gc_mark_obj(v, &de.name);
            gc_mark_value(v, &de.descr);
            gc_mark_value(v, &de.get_fn);
            gc_mark_value(v, &de.set_fn);
            gc_mark_value(v, &de.del_fn);
        } else if (de.epoch != 0 || de.name) {
            de.name = nullptr;
            de.descr = VAL_UNDEF;
            de.get_fn = VAL_UNDEF;
            de.set_fn = VAL_UNDEF;
            de.del_fn = VAL_UNDEF;
            de.epoch = 0;
        }
    }
    if (t->dunder_epoch != 0 && t->dunder_epoch == vm.type_dict_epoch) {
        gc_mark_value(v, &t->d_init);
        gc_mark_value(v, &t->d_next);
        gc_mark_value(v, &t->d_iter);
        gc_mark_value(v, &t->d_len);
        gc_mark_value(v, &t->d_add);
        gc_mark_value(v, &t->d_eq);
        gc_mark_value(v, &t->d_lt);
        gc_mark_value(v, &t->d_str);
        gc_mark_value(v, &t->d_repr);
        gc_mark_value(v, &t->d_contains);
    } else if (t->dunder_epoch != 0) {
        t->dunder_epoch = 0;
        t->dunder_mask = 0;
        t->d_init = VAL_UNDEF;
        t->d_next = VAL_UNDEF;
        t->d_iter = VAL_UNDEF;
        t->d_len = VAL_UNDEF;
        t->d_add = VAL_UNDEF;
        t->d_eq = VAL_UNDEF;
        t->d_lt = VAL_UNDEF;
        t->d_str = VAL_UNDEF;
        t->d_repr = VAL_UNDEF;
        t->d_contains = VAL_UNDEF;
    }
}
static void gc_trav_instance(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Instance *in = (Instance *)o;
    gc_mark_obj(v, &in->type);
    gc_mark_obj(v, &in->attrs);
    gc_mark_obj(v, &in->shape);          // 两种布局互斥：非当前模式恒 nullptr
    if (InstanceExt *e = inst_ext(in)) { // 重实例字段（payload/host_type/lazy tb 是 GC 引用）
        gc_mark_value(v, &e->payload);
        gc_mark_obj(v, &e->host_type);
        gc_mark_value(v, &e->tb_prefix);
        for (uint32_t i = 0; i < e->tb_n && e->tb_frames; i++)
            if (e->tb_frames[i].proto)
                gc_mark_obj(v, &e->tb_frames[i].proto);
    }
    // shape 布局：slots 是实例自有 Value 数组（内联或外置）
    if (in->slots) {
        uint32_t n = in->shape ? in->shape->nslots : 0;
        uint32_t cap = inst_cap(in);
        if (n > cap)
            n = cap;
        v.visit_values(in->slots, n);
    }
}
static void gc_trav_shape(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Shape *s = (Shape *)o;
    gc_mark_obj(v, &s->parent);
    gc_mark_obj(v, &s->key);
    for (ShapeEdge *e = s->edges; e; e = e->next) {
        gc_mark_obj(v, &e->key);
        gc_mark_obj(v, &e->child);
    }
}
static void gc_trav_module(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Module *m = (Module *)o;
    gc_mark_obj(v, &m->name);
    gc_mark_obj(v, &m->globals);
}
static void gc_trav_coroutine(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    FiberCore *co = (FiberCore *)o;
    if (co->status != CO_DEAD) {
        uint32_t sn = co->vs.top < co->vs.size ? co->vs.top : co->vs.size;
        v.visit_values(co->vs.slots, sn);
    }
    // CI_INIT_RET 帧的 self 独立根：脚本可改写/覆盖 base[0]（self=…、*args、del self），
    // 只靠参数槽会漏根——GC 回收后 RETURN 返回悬垂实例。
    for (Frame *c = frame_stack_base(co->fs)->next; c; c = c->next) {
        if (ci_init_ret(c))
            gc_mark_value(v, &c->init_self);
        // 活动帧的 Proto 是执行中的代码：必须显式保活（模块级 Proto 未必有 Function 值在栈上）。
        gc_mark_obj(v, &c->proto);
    }
    // 精确根：该协程当前所有活动 RootScope 的根槽（索引稳定，GC 只扫 [0, roots_n)）。
    uint32_t rn = co->roots_n < co->roots_cap ? co->roots_n : co->roots_cap;
    v.visit_values(co->roots, rn);
    for (AddrRootNode *lp = co->addr_roots; lp; lp = lp->next)
        if (lp->p)
            gc_mark_value(v, lp->p);
    gc_mark_value(v, &co->gen_func);
    gc_mark_obj(v, &co->gen_args);
    gc_mark_value(v, &co->resume_arg);
    gc_mark_value(v, &co->yield_value);
    gc_mark_value(v, &co->pending_exc);
    gc_mark_value(v, &co->saved_last_exc);
    if (co->status != CO_DEAD) {
        if (co->fiber_locals)
            gc_mark_obj(v, &co->fiber_locals);
        if (co->fiber_cleanup)
            gc_mark_obj(v, &co->fiber_cleanup);
        gc_mark_value(v, &co->entry);
        gc_mark_value(v, &co->args);
        gc_mark_value(v, &co->kw);
        gc_mark_value(v, &co->result);
    }
    if (co->caller)
        gc_mark_obj(v, &co->caller);
    if (co->sched_next)
        gc_mark_obj(v, &co->sched_next);
    if (co->green_mode) {
        gc_mark_value(v, &co->green_result);
        gc_mark_value(v, &co->green_error);
        gc_mark_value(v, &co->green_wake);
        gc_mark_value(v, &co->green_context);
    }
    if (co->event_mailbox) {
        for (auto &ev : co->event_mailbox->events)
            if (ev.vm_value != VAL_NONE)
                gc_mark_value(v, &ev.vm_value);
    }
    for (Upvalue *u = co->open_upvals; u; u = u->next_open) {
        Upvalue *up = u;
        gc_mark_obj(v, &up);
    }
}

// minor 的挂起协程重扫（旧 gc_rescan_coroutines 同型）：
//  - 协程对象是非移动类型（出生即老年代），minor 不遍历 OLD 对象，因此其栈里的幼年引用
//    只能靠这里显式重扫，否则会被本轮 young sweep 回收成悬垂。
//  - 挂起且上次扫描后无幼年引用（may_young==0）时跳扫并计入 co_skipped；
//    运行中/可达性变化不回写，避免把仍持幼年对象的状态清成 0。
static void gc_rescan_coroutines_minor(VM &vm) {
    GC &g = vm.gc;
    if (!g.heap || g.heap->phase() != mm::Heap::Phase::MinorMark)
        return;
    auto scan_slot = [&](Value *slot, bool *young) {
        if (!slot)
            return;
        gc_mark_value(vm, slot);
        Value v = *slot;
        if (v_is_ptr(v)) {
            GCObject *o = v_ptr(v);
            if (o && !mm::hb_is_old(o))
                *young = true;
        }
    };
    for (uint32_t i = 0; i < g.co_roots_n; i++) {
        Coroutine *co = (Coroutine *)g.co_roots[i];
        if (!co || co == &vm.main_co)
            continue;
        if (co->status == CO_DEAD) {
            // 调度器会在 Fiber 死亡后把结果/异常写入 green_result/green_error；dead 协程
            // 仍可能被脚本 GreenThread 引用（并为 _sched_state 读取），minor 必须同步标记。
            if (v_is_ptr(co->yield_value))
                gc_mark_value(vm, &co->yield_value);
            if (v_is_ptr(co->gen_func))
                gc_mark_value(vm, &co->gen_func);
            if (v_is_ptr(co->resume_arg))
                gc_mark_value(vm, &co->resume_arg);
            if (v_is_ptr(co->pending_exc))
                gc_mark_value(vm, &co->pending_exc);
            if (v_is_ptr(co->saved_last_exc))
                gc_mark_value(vm, &co->saved_last_exc);
            if (co->gen_args)
                gc_mark_obj(vm, &co->gen_args);
            if (co->green_mode) {
                if (v_is_ptr(co->green_result))
                    gc_mark_value(vm, &co->green_result);
                if (v_is_ptr(co->green_error))
                    gc_mark_value(vm, &co->green_error);
                if (v_is_ptr(co->green_wake))
                    gc_mark_value(vm, &co->green_wake);
                if (v_is_ptr(co->green_context))
                    gc_mark_value(vm, &co->green_context);
            }
            if (co->event_mailbox) {
                for (auto &ev : co->event_mailbox->events)
                    if (ev.vm_value != VAL_NONE)
                        gc_mark_value(vm, &ev.vm_value);
            }
            continue;
        }
        const bool parked = co->status == CO_SUSPENDED || co->status == CO_NEW;
        bool young = false;
        // 跳扫只针对"大块且稳定"的栈：挂起且上次扫描确认栈内无幼年引用时不再重扫。
        // gen_*/roots 等小字段每轮照扫（它们可能长期指向幼年对象，不能作为跳扫判据）。
        if (parked && co != vm.co && !co->may_young) {
            ++g.co_skipped;
        } else {
            for (uint32_t k = 0; k < co->vs.top && k < co->vs.size; k++)
                scan_slot(&co->vs.slots[k], &young);
            ++g.co_scanned;
            if (parked && co != vm.co)
                co->may_young = young ? 1 : 0;
        }
        for (Frame *c = frame_stack_base(co->fs)->next; c; c = c->next)
            if (ci_init_ret(c))
                scan_slot(&c->init_self, &young);
        for (uint32_t k = 0; k < co->roots_n && k < co->roots_cap; k++)
            scan_slot(&co->roots[k], &young);
        for (AddrRootNode *lp = co->addr_roots; lp; lp = lp->next)
            if (lp->p)
                scan_slot(lp->p, &young);
        scan_slot(&co->gen_func, &young);
        scan_slot(&co->resume_arg, &young);
        scan_slot(&co->yield_value, &young);
        scan_slot(&co->pending_exc, &young);
        scan_slot(&co->saved_last_exc, &young);
        if (co->gen_args)
            gc_mark_obj(vm, &co->gen_args);
        if (co->fiber_locals)
            gc_mark_obj(vm, &co->fiber_locals);
        if (co->fiber_cleanup)
            gc_mark_obj(vm, &co->fiber_cleanup);
        scan_slot(&co->entry, &young);
        scan_slot(&co->args, &young);
        scan_slot(&co->kw, &young);
        scan_slot(&co->result, &young);
        if (co->caller)
            gc_mark_obj(vm, &co->caller);
        if (co->sched_next)
            gc_mark_obj(vm, &co->sched_next);
        if (co->green_mode) {
            scan_slot(&co->green_result, &young);
            scan_slot(&co->green_error, &young);
            scan_slot(&co->green_wake, &young);
            scan_slot(&co->green_context, &young);
        }
        if (co->event_mailbox) {
            for (auto &ev : co->event_mailbox->events)
                if (ev.vm_value != VAL_NONE)
                    scan_slot(&ev.vm_value, &young);
        }
    }
}

// 挂起协程栈收缩（Lua luaD_shrinkstack 同型；只动非运行协程）。
static void gc_shrink_suspended_stacks(VM &vm) {
    GC &g = vm.gc;
    for (uint32_t i = 0; i < g.co_roots_n; i++) {
        Coroutine *co = (Coroutine *)g.co_roots[i];
        if (!co || co == vm.co || co == &vm.main_co)
            continue;
        if (co->status != CO_SUSPENDED && co->status != CO_NEW)
            continue;
        stack_shrink_memory(vm, co);
    }
}
static void gc_trav_iter(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) { gc_mark_value(v, &((Iter *)o)->src); }
// 惰性原生迭代器：fn/sentinel/extra/its[] 全是 Value——逐个挂根
static void gc_trav_natiter(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    NatIter *it = (NatIter *)o;
    gc_mark_value(v, &it->fn);
    gc_mark_value(v, &it->sentinel);
    gc_mark_value(v, &it->extra);
    Value *its = ni_its(it);
    for (int32_t i = 0; i < it->n; i++)
        gc_mark_value(v, &its[i]);
}
static void gc_free_natiter(VM &, GCObject *o) {
    NatIter *it = (NatIter *)o;
    if (it->state) {
        free(it->state);
        it->state = nullptr;
    }
}
static void gc_trav_partial(mm::Heap &, GCObject *o, mm::SlotVisitor &v) {
    Partial *p = (Partial *)o;
    gc_mark_value(v, &p->fn);
    gc_mark_value(v, &p->args);
    gc_mark_value(v, &p->kw);
}
static void gc_trav_deque(mm::Heap &, GCObject *o, mm::SlotVisitor &v) {
    Deque *d = (Deque *)o;
    if (!d->items || !d->cap)
        return;
    uint32_t mask = d->cap - 1;
    for (uint32_t i = 0; i < d->size; i++)
        gc_mark_value(v, &d->items[(d->head + i) & mask]);
}
static void gc_free_deque(VM &vm, GCObject *o) {
    Deque *d = (Deque *)o;
    if (d->items) {
        gc_payload_sub(vm, (size_t)d->cap * sizeof(Value));
        gc_block_free(vm, d->items, (size_t)d->cap * sizeof(Value));
        d->items = nullptr;
    }
    d->cap = 0;
    d->size = 0;
    d->head = 0;
}
static void gc_trav_defaultdict(mm::Heap &, GCObject *o, mm::SlotVisitor &v) {
    DefaultDict *d = (DefaultDict *)o;
    gc_mark_obj(v, &d->d);
    gc_mark_value(v, &d->default_factory);
}
static void gc_trav_datetime(mm::Heap &, GCObject *o, mm::SlotVisitor &v) {
    DateTime *d = (DateTime *)o;
    gc_mark_value(v, &d->tzinfo);
}
static void gc_free_stringio(VM &, GCObject *o) {
    StringIo *s = (StringIo *)o;
    if (s->cp)
        std::free(s->cp);
    s->cp = nullptr;
    s->len = s->cap = s->pos = 0;
}
static void gc_free_bytesio(VM &, GCObject *o) {
    BytesIo *b = (BytesIo *)o;
    if (b->data)
        std::free(b->data);
    b->data = nullptr;
    b->len = b->cap = b->pos = 0;
}
static void gc_trav_set(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    // 判空化：pyl_new_set 先清 items 再建内层 dict——半建 Set（items==nullptr、内层 dict
    // 未建）被回收扫到时这里会遇到空指针
    gc_mark_obj(v, &((Set *)o)->items);
}
static void gc_trav_regex(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    gc_mark_value(v, &((Regex *)o)->pattern); // Value（str|bytes）
}
// decimal Context：flags/traps 两个 Set + with 暂存槽。
static void gc_trav_decctx(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    DecCtx *c = (DecCtx *)o;
    gc_mark_obj(v, &c->flags);
    gc_mark_obj(v, &c->traps);
    gc_mark_value(v, &c->saved); // Value（VAL_NONE/零值常态，mark 自判）
}
static void gc_trav_dictview(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) { gc_mark_obj(v, &((DictView *)o)->d); }
static void gc_trav_mappingproxy(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    gc_mark_obj(v, &((MappingProxy *)o)->d);
}
// memoryview（本次轮）：owner 挂根——视图活着 ⇒ 基对象必活（释放钩子据此才可归还导出计数）
static void gc_trav_memview(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    gc_mark_value(v, &((MemView *)o)->owner);
}
static void gc_trav_rematch(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    ReMatch *m = (ReMatch *)o;
    gc_mark_value(v, &m->subject);
    gc_mark_obj(v, &m->re);
}
static void gc_trav_super(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    Super *sp = (Super *)o;
    gc_mark_obj(v, &sp->cls);
    gc_mark_value(v, &sp->obj);
    gc_mark_value(v, &sp->bind); // 元类方法里 = 被实例化的类
}
// 遍历由 mm::Heap 统一经 TypeDescriptor::traverse → gc_traverse_adapter 分派
// （旧 engine-side traverse_obj 已随 Phase 2 协议转换删除）。

// ---------------- 根枚举 ----
// aio_post 队列的 mark 回调（只置灰；禁分配、禁 VM api——GC 标记期持队列锁）
static void gc_mark_posts_cb(void *ud, Value *slot) { gc_mark_value(*(VM *)ud, slot); }
void gc_mark_abi_handles(VM &vm) {
    for (uint32_t i = 0; i < vm.abi_temp_n; i++)
        if (vm.abi_temp[i].v != VAL_NONE)
            gc_mark_value(vm, &vm.abi_temp[i].v);
    for (uint32_t i = 0; i < vm.abi_perm_n; i++)
        if (vm.abi_perm[i].v != VAL_NONE)
            gc_mark_value(vm, &vm.abi_perm[i].v);
}

static void gc_mark_roots(VM &vm, bool minor) {

#ifdef PYL_VM_TRACE
    {
        char tb[160];
        int tn = snprintf(tb, sizeof(tb), "[gc] roots: co=%p(main=%d) top=%u s0=%llx s1=%llx s2=%llx\n", (void *)vm.co,
                          (int)(vm.co == &vm.main_co), vm.main_co.vs.top,
                          vm.main_co.vs.top > 0 ? (unsigned long long)vm.main_co.vs.slots[0] : 0ull,
                          vm.main_co.vs.top > 1 ? (unsigned long long)vm.main_co.vs.slots[1] : 0ull,
                          vm.main_co.vs.top > 2 ? (unsigned long long)vm.main_co.vs.slots[2] : 0ull);
        if (tn > 0)
            _write(2, tb, (unsigned)tn);
    }
#endif
    for (uint32_t i = 0; i < vm.main_co.vs.top && i < vm.main_co.vs.size; i++) {
        gc_mark_value(vm, &vm.main_co.vs.slots[i]);
    }
    if (vm.main_co.fiber_locals)
        gc_mark_obj(vm, &vm.main_co.fiber_locals);
    if (vm.main_co.fiber_cleanup)
        gc_mark_obj(vm, &vm.main_co.fiber_cleanup);
    if (v_is_ptr(vm.main_co.green_context))
        gc_mark_value(vm, &vm.main_co.green_context);
    if (v_is_ptr(vm.main_co.saved_last_exc))
        gc_mark_value(vm, &vm.main_co.saved_last_exc);
    if (vm.main_co.event_mailbox) {
        for (auto &ev : vm.main_co.event_mailbox->events)
            if (ev.vm_value != VAL_NONE)
                gc_mark_value(vm, &ev.vm_value);
    }
    // main 协程的 CI_INIT_RET 帧 init_self（同 gc_trav_coroutine：脚本覆盖 base[0] 时仍须有根）
    for (Frame *c = frame_stack_base(vm.main_co.fs)->next; c; c = c->next) {
        if (ci_init_ret(c))
            gc_mark_value(vm, &c->init_self);
        gc_mark_obj(vm, &c->proto); // 主协程活动帧的执行中 Proto
    }
    // minor：挂起协程栈重扫/跳扫（协程对象为非移动 OLD，minor 不遍历它）。
    gc_rescan_coroutines_minor(vm);
    // ============ 运行链显式根============
    // vm.co 与 co->prev 恢复链此前不是任何 GC 边（rf.caller 是 C 栈局部、prev 不入trav）
    if (vm.co && vm.co != &vm.main_co) {
        mark_obj_gray(vm, (GCObject *)vm.co);
        for (Coroutine *p = vm.co->prev; p && p != &vm.main_co; p = p->prev)
            mark_obj_gray(vm, (GCObject *)p);
    }
    // GreenThread 调度器表（ready/waits/wait_queues）里的协程同样不是任何 GC 边：显式挂根。
    rt_fiber_green_mark_roots(vm);
    gc_mark_obj(vm, &vm.builtins);
    for (uint32_t i = 0; i < vm.compile_roots_n; i++) // 编译期常量挂根（NK_Bytes 窗口）
        gc_mark_value(vm, &vm.compile_roots[i]);
    gc_mark_obj(vm, &vm.modules);
    for (int i = 0; i < PK_MAX; i++) {
        gc_mark_obj(vm, &vm.prim_types[i]);
        gc_mark_obj(vm, &vm.method_tables[i]);
    }
    gc_mark_obj(vm, &vm.object_type);
    gc_mark_obj(vm, &vm.frozenset_type);
    gc_mark_obj(vm, &vm.dt_tzinfo_type);
    gc_mark_obj(vm, &vm.dt_date_type);
    gc_mark_obj(vm, &vm.dt_timezone_type);
    gc_mark_obj(vm, &vm.empty_tuple); // 空元组单例（old 出生；major 需根）
    gc_mark_obj(vm, &vm.ext_self);
    gc_mark_obj(vm, &vm.ext_kw);
    for (int i = 0; i < EXC_KIND_COUNT; i++)
        gc_mark_obj(vm, &vm.exc_types[i]);
    if (vm.exc_default_init != VAL_UNDEF)
        gc_mark_value(vm, &vm.exc_default_init);
    // decimal：当前 Context + 脚本注册的信号类（calloc 零值非 VAL_NONE——守卫式判 T_DECCTX/T_TYPE，未初始化即跳过）
    if (v_is_decctx(vm.dec_ctx))
        gc_mark_value(vm, &vm.dec_ctx);
    for (int i = 0; i < 9; i++)
        if (v_is_ptr(vm.dec_exc[i]) && v_ptr(vm.dec_exc[i])->tt == T_TYPE)
            gc_mark_value(vm, &vm.dec_exc[i]);
    for (Upvalue *u = vm.main_co.open_upvals; u; u = u->next_open)
        mark_obj_gray(vm, (GCObject *)u);
    // 驻留串可回收：strtab 不再全量挂根
    gc_mark_obj(vm, &vm.gc.del_str);                    // "__del__" 预解析缓存（B1 预扫零分配契约——悬垂即 UAF）
    gc_mark_obj(vm, &vm.diag_cache_path);               // 诊断回显路径缓存（借自 Proto.source；str_eq 读悬垂即 UAF）
    for (uint32_t i = 0; i < vm.small_int_strs_hi; i++) // 整数缓存已用上界（避免每轮固定扫 8208 槽）
        gc_mark_obj(vm, &vm.small_int_strs[i]);
    for (uint32_t i = 0; i < vm.small_char_strs_hi; i++) // ASCII 单字符常驻单例（0..127，不回收）
        gc_mark_obj(vm, &vm.small_char_strs[i]);
    for (int i = 0; i < RID_COUNT; i++)
        gc_mark_obj(vm, &vm.reserved[i]);
    gc_mark_value(vm, &vm.err);
    // 延迟 traceback 待定帧里的 Proto 保活（unwind/catch 窗口内可能触发 GC）
    for (uint32_t i = 0; i < vm.tb_frames_n; i++)
        if (vm.tb_frames[i].proto)
            gc_mark_obj(vm, &vm.tb_frames[i].proto);
    // 预置 MemoryError 单例：分配失败零分配直抛的异常对象——常驻根
    gc_mark_value(vm, &vm.mem_err);
    // NotImplemented 单例：prelude 脚本实例，协议判定每每解引用——常驻根
    gc_mark_value(vm, &vm.not_impl);
    gc_mark_value(vm, &vm.last_exc); // 最近捕获异常（sys.exc_info 现状）
    // 监控状态：vm.mon 是裸指针根（sys.monitoring 的全部回调/缓存都在其内）
    gc_mark_obj(vm, &vm.mon);
    // 元类 __call__ 默认实现的一次性跳过标记（typing 轮 3c）：存活期持有被实例化的类——常驻根
    gc_mark_value(vm, &vm.meta_call_skip);
    // v5：插件类型缓存（per-VM 链；Type 本体随 GC 回收，节点是根登记处）
    for (PluginTypeNode *ptn = vm.plugin_types; ptn; ptn = ptn->next)
        gc_mark_obj(vm, &ptn->type);
    // weak_pending/finals 队根挂（审核轮存量洞修复）
    for (uint32_t i = 0; i < vm.weak_pending_n * 2; i++)
        gc_mark_value(vm, &vm.weak_pending[i]);
    // 精确根：main 协程的 RootScope 根槽。keep 表已删除——分配默认不入根。
    for (uint32_t i = 0; i < vm.main_co.roots_n && i < vm.main_co.roots_cap; i++) {
        gc_mark_value(vm, &vm.main_co.roots[i]);
    }
    // ABI v8 句柄表：插件/宿主可见值的根。搬迁时 gc_mark_value 就地写回 AbiHandle::v。
    gc_mark_abi_handles(vm);
    // 地址锚根（Root<Value>(RootLocalTag{}, vm, local)）：native/host 栈局部 Value 的自动搬迁根。
    // 按协程隔离；main_co 的节点在此扫描，子协程节点在 gc_trav_coroutine / gc_rescan_coroutines_minor 扫描。
    for (AddrRootNode *lp = vm.main_co.addr_roots; lp; lp = lp->next)
        if (lp->p) {
            gc_mark_value(vm, lp->p);
        }
    // aio_post 跨线程队列：payload 由宿主队列自持有根（锁内纯枚举，回调只置灰）
    pyl_aio_mark_posts(vm, gc_mark_posts_cb, &vm);
#ifdef PYL_VM_TRACE
    {
        char tb[200];
        int off = snprintf(tb, sizeof(tb), "[gc] frames(main top=%u):", vm.main_co.vs.top);
        for (Frame *c = vm.main_co.ci; c && c != frame_stack_base(vm.main_co.fs) && off < 180; c = c->prev)
            off += snprintf(tb + off, sizeof(tb) - (size_t)off, " p=%p", (void *)c->proto);
        snprintf(tb + off, sizeof(tb) - (size_t)off, "\n");
        _write(2, tb, (unsigned)strlen(tb));
    }
#endif
}

// ===== payload 原始块 =====
// size<=GC_POOL_MAX 的裸块走 OldSpace 的原始块页（与老年代对象共用尺寸分箱页、arena 与页表，
// 见 src/mm/old_space.h）；更大的块、pool_off、以及 Heap 不接管的模式（禁年轻代/自定义分配器/
// 故障注入：逐次经 alloc_fn）直接走 alloc_fn。池内增长用"新块+拷贝+归还旧块"，非池块保持
// realloc 语义（自定义分配器/大块的观察面与计数不变）。块是否在池内一律按地址查页表判定，
// 不靠尺寸推断——pool_off 在分配与释放之间切换也不会把池块交给 alloc_fn。
static inline bool gc_pool_fits(VM &vm, size_t size) {
    return size && size <= GC_POOL_MAX && !vm.gc.pool_off && vm.gc.heap;
}
void *gc_block_alloc(VM &vm, size_t size) {
    if (gc_pool_fits(vm, size)) {
        void *p = vm.gc.heap->try_alloc_block(size);
        if (p)
            return p; // 页或页表元数据分配失败：回落 alloc_fn
    }
    return vm.alloc_fn(vm.alloc_ud, nullptr, 0, size);
}
void gc_block_free(VM &vm, void *p, size_t size) {
    if (!p)
        return;
    if (vm.gc.heap && (size ? vm.gc.heap->free_block(p, size) : vm.gc.heap->free_block_any(p)))
        return;
    vm.alloc_fn(vm.alloc_ud, p, size, 0);
}
void *gc_block_grow(VM &vm, void *p, size_t oldsz, size_t newsz) {
    if (!p)
        return gc_block_alloc(vm, newsz);
    if (newsz <= oldsz)
        return p;
    if (!(vm.gc.heap && vm.gc.heap->owns_block(p)))
        return vm.alloc_fn(vm.alloc_ud, p, oldsz, newsz);
    void *q = gc_block_alloc(vm, newsz);
    if (!q)
        return nullptr;
    memcpy(q, p, oldsz);
    gc_block_free(vm, p, oldsz);
    return q;
}
void *gc_block_alloc_checked(VM &vm, size_t size) {
    void *p = gc_block_alloc(vm, size);
    if (!p) {
        vm.gc.oom_pending = 1;
        vm.gc.eval_breaker = 1;
        pyl_throw_oom(vm, size);
    }
    return p;
}
void *gc_block_grow_checked(VM &vm, void *p, size_t oldsz, size_t newsz) {
    void *q = gc_block_grow(vm, p, oldsz, newsz);
    if (!q) {
        vm.gc.oom_pending = 1;
        vm.gc.eval_breaker = 1;
        pyl_throw_oom(vm, newsz);
    }
    return q;
}

// ===== free_payload 小函数 + 弱回调队列 =====
static inline void gc_pf_free(VM &vm, void *p, GCObject *owner) {
    if (!p)
        return;
    (void)owner;
    vm.alloc_fn(vm.alloc_ud, p, 0, 0);
}

// ---- free_payload 小函数（自 switch case 体逐字抽取；free1 lambda → gc_pf_free 直调） ----
static void gc_free_none(VM &, GCObject *) {}
static void gc_free_list(VM &vm, GCObject *o) {
    List *l = (List *)o;
    if (l->items && l->items != l->inline_items) {
        gc_payload_sub(vm, (size_t)l->cap * sizeof(Value));
        gc_block_free(vm, l->items, (size_t)l->cap * sizeof(Value));
    }
}
static void gc_free_dict(VM &vm, GCObject *o) {
    Dict *d = (Dict *)o;
    const bool e_inline = d->entries && d->entries == d->inline_entries;
    const bool i_inline = d->index && d->index == d->inline_index;
    size_t eb = (d->entries && !e_inline) ? (size_t)d->ecap * (sizeof(Entry) + (d->generic ? sizeof(uint64_t) : 0)) : 0;
    size_t ib = (d->index && !i_inline) ? dict_index_bytes(d->icap) : 0;
    gc_payload_sub(vm, eb + ib);
    if (!e_inline)
        gc_block_free(vm, d->entries, eb);
    if (!i_inline)
        gc_block_free(vm, d->index, ib);
}
static void gc_free_proto(VM &vm, GCObject *o) {
    Proto *p = (Proto *)o;
    if (p->arrays) { // deser 合并块：一次 free，内部指针不单独释放
        vm.alloc_fn(vm.alloc_ud, p->arrays, 0, 0);
        p->arrays = nullptr;
    } else {
        gc_pf_free(vm, p->code, o);
        gc_pf_free(vm, p->lines, o);
        gc_pf_free(vm, p->k, o);
        gc_pf_free(vm, p->protos, o);
        gc_pf_free(vm, p->upvals, o);
        gc_pf_free(vm, p->param_names, o);
        gc_pf_free(vm, p->kwonly_names, o);
        gc_pf_free(vm, p->tryb, o);
        gc_pf_free(vm, p->varnames, o);
        gc_pf_free(vm, p->localvars, o);
    }
    gc_pf_free(vm, p->cols, o);
    if (p->ics)
        gc_block_free(vm, p->ics, (size_t)p->ic_n * sizeof(ICSlot));
    if (p->ic_map)
        gc_block_free(vm, p->ic_map, (size_t)p->ncode * sizeof(uint16_t));
    if (p->quick_state)
        gc_block_free(vm, p->quick_state, (size_t)p->quick_cap);
    pyl_jit_free_proto(vm, p);
    mon_proto_free(vm, p);
}
// 监控状态回收：清 vm.mon（vm_destroy 路径；子缓存 Dict 由通用回收负责）
static void gc_free_monitor(VM &vm, GCObject *o) {
    if (vm.mon == (MonitorState *)o)
        vm.mon = nullptr;
}
// T_FUNCTION/T_TYPE：upvals/mro 数组内联于对象尾部，不单独释放（gc_free_none）
static void gc_free_coroutine(VM &vm, GCObject *o) {
    Coroutine *co = (Coroutine *)o;
    pyl_fiber_count_release(vm, co);
    // O(1) 从协程根表摘除（swap-and-pop）。
    uint32_t idx = co->co_roots_idx;
    if (idx < vm.gc.co_roots_n && vm.gc.co_roots[idx] == o) {
        uint32_t last = --vm.gc.co_roots_n;
        if (idx != last) {
            GCObject *moved = vm.gc.co_roots[last];
            vm.gc.co_roots[idx] = moved;
            ((Coroutine *)moved)->co_roots_idx = idx;
        }
        co->co_roots_idx = UINT32_MAX;
    }
    // 调试帧缓存：协程回收前把挂在它 Frame 上的帧移出缓存并失效（FrameObj 不保活 co，
    // 故此处可被回收；避免缓存持有已释放 ci 的帧对象）。清扫窗口用不 rehash 的变体：
    // 此处可能正处在 sweep_young 中，任何 OOM 异常 都会留下损坏的 GC 状态。
    if (vm.mon) {
        for (Frame *c = frame_stack_base(co->fs)->next; c; c = c->next)
            mon_frame_pop_dead(vm, c);
    }
    // 先断开本协程栈上的 open upvalue 指针（存活 Upvalue 已在 gc_before_sweep 闭合；
    // 不可在此遍历已释放/已清扫的死亡 Upvalue，否则会写坏空闲槽或把死对象塞进 remembered_）。
    co->open_upvals = nullptr;
    pyl_event_unregister(vm, co);
    if (co->fiber_ctx) {
        // 接管所有权并先置空字段：~FiberContext（经 destroy()）完成平台句柄回收与 pimpl 释放。
        std::unique_ptr<FiberContext> ctx(co->fiber_ctx);
        co->fiber_ctx = nullptr;
    }
    if (co->vs.os_reserved)
        stack_release(vm, co->vs.slots, co->vs.size, 1);
    else
        gc_block_free(vm, co->vs.slots, (size_t)co->vs.size * sizeof(Value));
    if (co->roots)
        gc_block_free(vm, co->roots, (size_t)co->roots_cap * sizeof(Value));
    frame_stack_free_pages(vm, co->fs);
}
static void gc_free_instance(VM &vm, GCObject *o) {
    Instance *in = (Instance *)o;
    if (in->slots && !inst_slots_inline(in)) { // 内联 slots 随对象本体释放
        gc_payload_sub(vm, (size_t)inst_cap(in) * sizeof(Value));
        gc_block_free(vm, in->slots, (size_t)inst_cap(in) * sizeof(Value));
    }
    in->slots = nullptr;
    inst_set_cap(in, 0);
    in->shape = nullptr;
    inst_free_ext(vm, in);
}
static void gc_free_shape(VM &vm, GCObject *o) {
    Shape *s = (Shape *)o;
    ShapeEdge *e = s->edges;
    size_t n = 0;
    while (e) {
        ShapeEdge *nxt = e->next;
        gc_block_free(vm, e, sizeof(ShapeEdge));
        n++;
        e = nxt;
    }
    gc_payload_sub(vm, n * sizeof(ShapeEdge));
    s->edges = nullptr;
}
// 文件对象回收兜底：未显式 close 则关闭（防句柄泄漏）v0.12：sys.stdout/stderr（std=1/2）fp 恒
// nullptr，实流归进程所有——不在此关
static void gc_free_file(VM &, GCObject *o) {
    File *f = (File *)o;
    if (f->fp && !f->closed) {
        fclose(f->fp);
        f->fp = nullptr;
    }
}
static void gc_free_regex(VM &, GCObject *o) {
    re_free_prog(((Regex *)o)->prog); // C++ 编译产物（regex.cpp 导出，类型不外泄）
}
static void gc_free_decimal(VM &, GCObject *o) {
    dec_free_mpd(((Decimal *)o)->d); // mpd_t（core/decimal.cpp 导出；mpd_del；禁碰 VM）
}
static void gc_free_bytearray(VM &vm, GCObject *o) {
    ByteArray *b = (ByteArray *)o;
    if (b->data && b->data != b->inline_data) {
        gc_payload_sub(vm, b->cap);
        gc_block_free(vm, b->data, b->cap);
    }
}
static void gc_free_array(VM &vm, GCObject *o) {
    Array *a = (Array *)o;
    size_t bytes = (size_t)a->cap * arr_itemsize(a);
    gc_payload_sub(vm, bytes);
    gc_block_free(vm, a->data, bytes);
}
// lru_cache 内核：fn/map 挂根 + 槽位数组逐槽 key/val（Dict 条目区同型；free 链槽的 key/val 恒
// VAL_UNDEF——归还即清，无死值可扫）
static void gc_trav_lru(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    LruCache *c = (LruCache *)o;
    gc_mark_value(v, &c->fn);
    gc_mark_obj(v, &c->map);
    if (c->slots) {
        for (uint32_t i = 0; i < c->cap; i++) {
            if (c->slots[i].key == VAL_UNDEF)
                continue;
            gc_mark_value(v, &c->slots[i].key);
            gc_mark_value(v, &c->slots[i].val);
        }
    }
}
static void gc_free_lru(VM &vm, GCObject *o) {
    LruCache *c = (LruCache *)o;
    if (c->slots) {
        gc_payload_sub(vm, (size_t)c->cap * sizeof(LruSlot));
        gc_block_free(vm, c->slots, (size_t)c->cap * sizeof(LruSlot));
    }
}
// memoryview（本次轮）：归还基对象的导出计数，并从活跃 memviews 列表摘除。
static void gc_free_memview(VM &vm, GCObject *o) {
    for (uint32_t i = 0; i < vm.gc.memviews_n; i++) {
        if (vm.gc.memviews[i] == o) {
            vm.gc.memviews[i] = vm.gc.memviews[--vm.gc.memviews_n];
            break;
        }
    }
    MemView *m = (MemView *)o;
    // 已显式 release 的视图在 m_mv_release 里递减过 exports 并清了 owner/data
    if (m->released || !v_is_ptr(m->owner))
        return;
    GCObject *own = v_ptr(m->owner);
    // 死亡视图不再被遍历，其 owner 槽没经搬迁写回：按转发条目（指针类型 tag）取幸存副本，
    // 否则 counted 的 exports 会落到 from-space（回收后计数永不归零）。
    if (own && mm::hb_is_forwarded(own))
        own = mm::hb_get_forward(own);
    if (!own)
        return;
    if (own->tt == T_BYTEARRAY)
        ((ByteArray *)own)->exports--;
    else if (own->tt == T_ARRAY)
        ((Array *)own)->exports--;
}

// 清扫前：死亡 MemView 归还 owner 的导出计数（内核不认识这种跨对象副作用）。
// T_MEMVIEW 为非移动老年代对象，minor 不会回收它；仅 major 清扫前按 O(memviews_n) 扫描。
static void gc_before_sweep(void *user, bool major) {
    VM *vmp = static_cast<VM *>(user);
    if (!vmp || !vmp->gc.heap || !major)
        return;
    // MajorSweep 开始前：为本轮判死的协程闭合其仍存活的 open upvalue（仅触碰已标记存活的 Upvalue，
    // 绝不在 sweep_step 中解引用可能已清扫释放的死 Upvalue），并同步压缩 vm.gc.co_roots，
    // 防止增量清扫期间嵌套 minor GC 的 gc_rescan_coroutines_minor 扫描已死亡/已复用页的协程槽。
    uint32_t co_keep = 0;
    for (uint32_t i = 0; i < vmp->gc.co_roots_n; i++) {
        Coroutine *co = (Coroutine *)vmp->gc.co_roots[i];
        if (!co)
            continue;
        if (vmp->gc.heap->is_marked_major((GCObject *)co)) {
            co->co_roots_idx = co_keep;
            vmp->gc.co_roots[co_keep++] = (GCObject *)co;
            continue;
        }
        co->co_roots_idx = UINT32_MAX;
        Upvalue *u = co->open_upvals;
        co->open_upvals = nullptr;
        while (u) {
            Upvalue *nxt = u->next_open;
            if (!vmp->gc.heap->is_marked_major((GCObject *)u)) {
                u = nxt;
                continue;
            }
            if (u->slot) {
                u->closed = *u->slot;
                gc_barrier(*vmp, (GCObject *)u, u->closed);
            }
            u->slot = &u->closed;
            u->next_open = nullptr;
            u = nxt;
        }
    }
    vmp->gc.co_roots_n = co_keep;
    uint32_t keep = 0;
    for (uint32_t i = 0; i < vmp->gc.memviews_n; i++) {
        GCObject *o = vmp->gc.memviews[i];
        if (!o)
            continue;
        if (vmp->gc.heap->is_marked_major(o)) {
            vmp->gc.memviews[keep++] = o;
            continue;
        }
        MemView *m = (MemView *)o;
        if (!m->released && v_is_ptr(m->owner)) {
            GCObject *own = v_ptr(m->owner);
            if (own && mm::hb_is_forwarded(own))
                own = mm::hb_get_forward(own);
            if (own) {
                if (own->tt == T_BYTEARRAY)
                    ((ByteArray *)own)->exports--;
                else if (own->tt == T_ARRAY)
                    ((Array *)own)->exports--;
            }
            m->owner = VAL_NONE;
            m->released = 1; // 防 free 钩子二次递减
        }
    }
    vmp->gc.memviews_n = keep;
}
static void gc_free_shared(VM &, GCObject *o) {
    SharedObj *s = (SharedObj *)o;
    if (s->region) {
        pyl_thread_shared_region_release(s->region);
        s->region = nullptr;
    }
}
static void gc_free_channel(VM &, GCObject *o) { pyl_channel_unref(((Channel *)o)->cid); }
static void gc_free_thread(VM &, GCObject *o) { pyl_thread_unref(((ThreadH *)o)->tid); }

// T_PLUGIN（v8）：只标记宿主托管的 type/attrs。插件 C 侧脚本值全部是句柄，
// 句柄表本身是根；不再需要在插件对象上枚举 mark/mark_slots。
static void gc_trav_plugin(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    PluginObj *po = (PluginObj *)o;
    gc_mark_obj(v, &po->type);
    gc_mark_obj(v, &po->attrs);
}
static void gc_free_plugin(VM &vm, GCObject *o) {
    PluginObj *po = (PluginObj *)o;
    // v6：先摘除该对象的 asyncio 登记/排队回调，再跑插件 free（free 内禁用 VM/api）
    pyl_aio_release_owner(vm, po->self);
    if (po->hooks && po->hooks->free)
        (po->hooks->free)(po->self);
}

// T_NATIVE：user 默认是借用载荷（宿主盒/静态表/小整数），仅当 user_free 非空时才拥有并释放
static void gc_free_native(VM &, GCObject *o) {
    Native *n = (Native *)o;
    void (*f)(void *) = n->user_free;
    if (f) {
        n->user_free = nullptr; // 防重复释放
        f(n->user);
    }
}

// ---- weakref ----
// 弱语义本体：referent 不追（trav 缺席即不保活——本类型 traverse 只标 callback）
static void gc_trav_weakref(mm::Heap &heap, GCObject *o, mm::SlotVisitor &v) {
    WeakRef *w = (WeakRef *)o;
    heap.note_weak_slot(&w->referent);
    if (w->callback != VAL_NONE)
        gc_mark_value(v, &w->callback);
}
// 待 drain 的 (cb, referent) 对入队（alloc_fn 手工管理——VM 禁 vector 纪律）返回
// false=扩容拿不到内存、未入队（旧队完好）。
static bool weak_pending_push(VM &vm, Value cb, Value ref) {
    if (vm.weak_pending_n == vm.weak_pending_cap) {
        // 每条目成对 Value（callback, ref）→ elemsz=2*sizeof(Value)；realloc 全量搬旧块
        uint32_t nc;
        Value *np = (Value *)gc_arr_grow(vm, vm.weak_pending, vm.weak_pending_cap, &nc, 2 * sizeof(Value), 8);
        if (!np)
            return false;
        vm.weak_pending = np;
        vm.weak_pending_cap = nc;
    }
    vm.weak_pending[vm.weak_pending_n * 2] = cb;
    vm.weak_pending[vm.weak_pending_n * 2 + 1] = ref;
    vm.weak_pending_n++;
    vm.gc.eval_breaker = 1;
    return true;
}

// ===== 弱回调 drain / 协程登记 =====
// drain（gc_check / gc_full 入口）：cb(referent)。
// 使用 mm::RootScope 批量钉住队列项（同 Heap::drain_finalizers），不冻结 GC，避免回调内大量分配 OOM。
void gc_drain_weak_callbacks(VM &vm) {
    if (!vm.weak_pending_n || vm.gc.freeze || !vm.gc.heap)
        return;
    if (vm.gc.weak_drain_depth >= 32)
        return;
#ifdef PYLUA_APICHECK
    vm.gc.heap->assert_gc_allowed("gc_drain_weak_callbacks");
    if (vm.gc.heap->phase() == mm::Heap::Phase::MinorMark ||
        vm.gc.heap->phase() == mm::Heap::Phase::MajorAtomic ||
        (vm.gc.heap->phase() == mm::Heap::Phase::Idle && vm.gc.heap->in_gc())) {
        fprintf(stderr, "[apicheck] gc_drain_weak_callbacks: invalid GC state phase=%d in_gc=%d\n",
                (int)vm.gc.heap->phase(), (int)vm.gc.heap->in_gc());
        abort();
    }
#endif
    struct DepthGuard {
        uint32_t *d = nullptr;
        explicit DepthGuard(uint32_t &x) : d(&x) { ++*d; }
        ~DepthGuard() {
            if (d && *d)
                --*d;
        }
        DepthGuard(const DepthGuard &) = delete;
        DepthGuard &operator=(const DepthGuard &) = delete;
    } dg(vm.gc.weak_drain_depth);

    stack_ensure(vm, vm.co, vm.co->vs.top + 2);
    uint32_t n = vm.weak_pending_n;
    uint32_t cap = vm.weak_pending_cap;
    size_t qbytes = (size_t)cap * 2 * sizeof(Value);
    Value *q = vm.weak_pending;
    struct QGuard {
        VM *vmp = nullptr;
        Value *p = nullptr;
        size_t bytes = 0;
        QGuard(VM &v, Value *qp, size_t b) : vmp(&v), p(qp), bytes(b) {}
        ~QGuard() {
            if (p)
                vmp->alloc_fn(vmp->alloc_ud, p, bytes, 0);
        }
        QGuard(const QGuard &) = delete;
        QGuard &operator=(const QGuard &) = delete;
    } qg(vm, q, qbytes);
    vm.weak_pending_n = 0;
    vm.weak_pending = nullptr;
    vm.weak_pending_cap = 0;

    mm::RootScope scope(*vm.gc.heap);
    const uint32_t root_base = scope.watermark();
    try {
        for (uint32_t i = 0; i < n; i++) {
            (void)scope.pin(q[i * 2]);
            (void)scope.pin(q[i * 2 + 1]);
        }
    } catch (...) {
        vm.weak_pending = q;
        vm.weak_pending_n = n;
        vm.weak_pending_cap = cap;
        qg.p = nullptr;
        throw;
    }
    vm.alloc_fn(vm.alloc_ud, q, qbytes, 0);
    q = nullptr;
    qg.p = nullptr;

    uint32_t cur_idx = 0;
    bool done = false;
    struct WeakResumeGuard {
        VM *v = nullptr;
        mm::RootScope *sc = nullptr;
        uint32_t base = 0;
        uint32_t total = 0;
        uint32_t *idx = nullptr;
        bool *finished = nullptr;
        WeakResumeGuard(VM *vp, mm::RootScope *sp, uint32_t b, uint32_t t, uint32_t *ip, bool *fp)
            : v(vp), sc(sp), base(b), total(t), idx(ip), finished(fp) {}
        ~WeakResumeGuard() {
            if (!finished || *finished || !v || !sc || !idx)
                return;
            for (uint32_t j = *idx + 1; j < total; j++) {
                (void)weak_pending_push(*v, sc->get(base + j * 2), sc->get(base + j * 2 + 1));
            }
        }
        WeakResumeGuard(const WeakResumeGuard &) = delete;
        WeakResumeGuard &operator=(const WeakResumeGuard &) = delete;
    } wrg(&vm, &scope, root_base, n, &cur_idx, &done);

    for (; cur_idx < n; cur_idx++) {
        Value cb = scope.get(root_base + cur_idx * 2);
        Value ref = scope.get(root_base + cur_idx * 2 + 1);
        if (!v_is_ptr(cb) || v_ptr(cb)->tt >= T_COUNT)
            continue; // [隔离D2] 僵尸cb跳过
        Value out;
        pyl_pcall(vm, cb, &ref, 1, &out);
    }
    done = true;
}

// ===== 终结器 drain（GC 状态机之外）=====
// GC 内核（Heap::collect_minor / major_step / collect_full）只把死亡可终结对象入 final_queue_
// （精确根），不执行 on_finalize 用户回调。引擎在收集返回后、phase == Idle 的安全点统一排空，
// 回调可分配/重入 GC；增量 major 活跃期不跑（待收尾后的安全点再排空）。
static void gc_drain_finalizers_outside_gc(VM &vm) {
    GC &g = vm.gc;
    if (!g.heap || !g.heap->has_pending_finalizers())
        return;
    if (g.heap->phase() != mm::Heap::Phase::Idle)
        return;
#ifdef PYLUA_APICHECK
    if (g.heap->in_gc()) {
        fprintf(stderr, "[apicheck] gc_drain_finalizers_outside_gc: in_gc is true while phase == Idle\n");
        abort();
    }
    g.heap->assert_gc_allowed("gc_drain_finalizers_outside_gc");
#endif
    g.heap->drain_pending_finalizers();
}

// ---- v0.12 P1/P2/P4 新入口 ----
// P1-4 协程根链登记（pyl_new_coroutine_tmp 调用；释放侧 sweep_release 摘除）
void gc_track_coroutine(VM &vm, GCObject *co) {
    GC &g = vm.gc;
    if (g.co_roots_n == g.co_roots_cap) {
        if (g.co_roots_cap >= 0x40000000u)
            pyl_throw_oom(vm, (size_t)g.co_roots_cap * sizeof(GCObject *));
        uint32_t ncap = g.co_roots_cap ? g.co_roots_cap * 2 : 16;
        g.co_roots = (GCObject **)pyl_realloc_checked(vm, g.co_roots, (size_t)g.co_roots_cap * sizeof(GCObject *),
                                                      (size_t)ncap * sizeof(GCObject *));
        g.co_roots_cap = ncap;
    }
    ((Coroutine *)co)->co_roots_idx = g.co_roots_n;
    g.co_roots[g.co_roots_n++] = co;
}

// ===========================================================================
// 类型注册 / 描述表
// ===========================================================================
static bool gc_type_movable(TypeTag tt) {
    switch (tt) {
    case T_BIGINT:
    case T_INT64:
    case T_DICT:
    case T_TUPLE:
    case T_LIST:
    case T_SET:
    case T_INSTANCE:
    case T_RANGE:
    case T_SLICE:
    case T_ITER:
    case T_NATITER:
    case T_SUPER:
    case T_DICTVIEW:
    case T_MAPPINGPROXY:
    case T_BYTEARRAY:
    case T_ARRAY:
    case T_FUNCTION:
    case T_BOUND:
    case T_WRAPPER:
    case T_STR:
    case T_BYTES:
        return true;
    default:
        return false;
    }
}

static uint32_t gc_desc_flags(TypeTag tt) {
    uint32_t f = gc_type_movable(tt) ? mm::kTypeMovable : mm::kTypeNonMoving;
    if (g_gc_has_payload[tt])
        f |= mm::kTypeHasPayload;
    if (tt == T_STR)
        f |= mm::kTypeHasInteriorPointers;
    if (tt == T_WEAKREF)
        f |= mm::kTypeWeak;
    // 协程栈/gen_* 由解释器与协程状态机直接改写（非屏障），原子收尾须强制重扫其活对象。
    if (tt == T_COROUTINE)
        f |= mm::kTypeRetraceAtomic;
    return f;
}

static void gc_note_dead(VM &vm, GCObject *o) {
    gc_uid_erase(vm, o);
    if (o->tt == T_STR) {
        Str *s = reinterpret_cast<Str *>(o);
        if (o->marked & GC_INTERNED)
            strtab_remove(vm, s);
        pyl_str_pos_erase(vm, s); // 侧表条目随 Str 死亡删除（不分配、不抛错）
    }
}

static void gc_relocate_fixup(GCObject *dst, GCObject *src) {
    switch (dst->tt) {
    case T_LIST: {
        List *l = reinterpret_cast<List *>(dst);
        if (l->items == reinterpret_cast<Value *>(reinterpret_cast<char *>(src) + offsetof(List, inline_items)))
            l->items = reinterpret_cast<Value *>(reinterpret_cast<char *>(dst) + offsetof(List, inline_items));
        break;
    }
    case T_INSTANCE: {
        Instance *in = reinterpret_cast<Instance *>(dst);
        if (in->slots == reinterpret_cast<Value *>(reinterpret_cast<char *>(src) + offsetof(Instance, inline_slots)))
            in->slots = reinterpret_cast<Value *>(reinterpret_cast<char *>(dst) + offsetof(Instance, inline_slots));
        break;
    }
    case T_FUNCTION: {
        Function *fn = reinterpret_cast<Function *>(dst);
        if (fn->upvals == reinterpret_cast<Upvalue **>(reinterpret_cast<char *>(src) + sizeof(Function)))
            fn->upvals = reinterpret_cast<Upvalue **>(reinterpret_cast<char *>(dst) + sizeof(Function));
        break;
    }
    case T_DICT: {
        Dict *d = reinterpret_cast<Dict *>(dst);
        if (d->entries == reinterpret_cast<Entry *>(reinterpret_cast<char *>(src) + offsetof(Dict, inline_entries)))
            d->entries = reinterpret_cast<Entry *>(reinterpret_cast<char *>(dst) + offsetof(Dict, inline_entries));
        if (d->index == reinterpret_cast<uint32_t *>(reinterpret_cast<char *>(src) + offsetof(Dict, inline_index)))
            d->index = reinterpret_cast<uint32_t *>(reinterpret_cast<char *>(dst) + offsetof(Dict, inline_index));
        break;
    }
    case T_BYTEARRAY: {
        ByteArray *b = reinterpret_cast<ByteArray *>(dst);
        if (b->data == reinterpret_cast<uint8_t *>(reinterpret_cast<char *>(src) + offsetof(ByteArray, inline_data)))
            b->data = reinterpret_cast<uint8_t *>(reinterpret_cast<char *>(dst) + offsetof(ByteArray, inline_data));
        break;
    }
    default:
        break;
    }
}

static void gc_traverse_adapter(mm::Heap &heap, GCObject *o, mm::SlotVisitor &visitor) {
    if (!o || o->tt >= T_COUNT)
        return;
    GcTraverseFn f = g_gc_trav[o->tt];
    if (f)
        f(heap, o, visitor);
}

static void gc_free_adapter(mm::Heap &heap, GCObject *o) {
    VM *vm = static_cast<VM *>(heap.hooks().user);
    if (!vm || !o)
        return;
    gc_note_dead(*vm, o);
    if (o->tt < T_COUNT && g_gc_free[o->tt])
        g_gc_free[o->tt](*vm, o);
}

static void gc_register_builtins_static() {
    gc_register_type(T_STR, "str", gc_trav_none, gc_free_none);
    gc_register_type(T_LIST, "list", gc_trav_list, gc_free_list);
    gc_register_type(T_DICT, "dict", gc_trav_dict, gc_free_dict);
    gc_register_type(T_TUPLE, "tuple", gc_trav_tuple, gc_free_none);
    gc_register_type(T_INT64, "int64", gc_trav_none, gc_free_none);
    gc_register_type(T_RANGE, "range", gc_trav_none, gc_free_none);
    gc_register_type(T_SLICE, "slice", gc_trav_slice, gc_free_none);
    gc_register_type(T_PROTO, "proto", gc_trav_proto, gc_free_proto);
    gc_register_type(T_FUNCTION, "function", gc_trav_function, gc_free_none);
    gc_register_type(T_NATIVE, "native", gc_trav_native, gc_free_native);
    gc_register_type(T_BOUND, "bound", gc_trav_bound, gc_free_none);
    gc_register_type(T_WRAPPER, "wrapper", gc_trav_wrapper, gc_free_none);
    gc_register_type(T_UPVAL, "upvalue", gc_trav_upval, gc_free_none);
    gc_register_type(T_TYPE, "type", gc_trav_type, gc_free_none);
    gc_register_type(T_INSTANCE, "instance", gc_trav_instance, gc_free_instance);
    gc_register_type(T_MODULE, "module", gc_trav_module, gc_free_none);
    gc_register_type(T_COROUTINE, "coroutine", gc_trav_coroutine, gc_free_coroutine);
    gc_register_type(T_ITER, "iter", gc_trav_iter, gc_free_none);
    gc_register_type(T_NATITER, "natiter", gc_trav_natiter, gc_free_natiter);
    gc_register_type(T_SUPER, "super", gc_trav_super, gc_free_none);
    gc_register_type(T_SET, "set", gc_trav_set, gc_free_none);
    gc_register_type(T_FILE, "file", gc_trav_file, gc_free_file);
    gc_register_type(T_REGEX, "regex", gc_trav_regex, gc_free_regex);
    gc_register_type(T_REMATCH, "rematch", gc_trav_rematch, gc_free_none);
    gc_register_type(T_DICTVIEW, "dictview", gc_trav_dictview, gc_free_none);
    gc_register_type(T_BIGINT, "bigint", gc_trav_none, gc_free_none);
    gc_register_type(T_BYTES, "bytes", gc_trav_none, gc_free_none);
    gc_register_type(T_BYTEARRAY, "bytearray", gc_trav_none, gc_free_bytearray);
    gc_register_type(T_ARRAY, "array", gc_trav_none, gc_free_array);
    gc_register_type(T_LRU, "_lru_cache_wrapper", gc_trav_lru, gc_free_lru);
    gc_register_type(T_CHANNEL, "channel", gc_trav_none, gc_free_channel);
    gc_register_type(T_THREAD, "thread", gc_trav_none, gc_free_thread);
    gc_register_type(T_WEAKREF, "weakref", gc_trav_weakref, gc_free_none);
    gc_register_type(T_PLUGIN, "plugin", gc_trav_plugin, gc_free_plugin);
    gc_register_type(T_DECIMAL, "decimal", gc_trav_none, gc_free_decimal);
    gc_register_type(T_DECCTX, "decctx", gc_trav_decctx, gc_free_none);
    gc_register_type(T_MAPPINGPROXY, "mappingproxy", gc_trav_mappingproxy, gc_free_none);
    gc_register_type(T_MEMVIEW, "memview", gc_trav_memview, gc_free_memview);
    gc_register_type(T_FRAME, "frame", gc_trav_frame, gc_free_none);
    gc_register_type(T_MONITOR, "monitoring", gc_trav_monitor, gc_free_monitor);
    gc_register_type(T_SHAPE, "shape", gc_trav_shape, gc_free_shape);
    gc_register_type(T_SHARED, "shared", gc_trav_none, gc_free_shared);
    gc_register_type(T_PARTIAL, "partial", gc_trav_partial, gc_free_none);
    gc_register_type(T_DEQUE, "deque", gc_trav_deque, gc_free_deque);
    gc_register_type(T_DEFAULTDICT, "defaultdict", gc_trav_defaultdict, gc_free_none);
    gc_register_type(T_TIMEDELTA, "timedelta", gc_trav_none, gc_free_none);
    gc_register_type(T_DATETIME, "datetime", gc_trav_datetime, gc_free_none);
    gc_register_type(T_STRINGIO, "stringio", gc_trav_none, gc_free_stringio);
    gc_register_type(T_BYTESIO, "bytesio", gc_trav_none, gc_free_bytesio);
}

static void gc_ensure_registry() {
    static const bool done = (gc_register_builtins_static(), true);
    (void)done;
}

void gc_registry_init() { gc_ensure_registry(); }

static uint32_t gc_dirty_chunks_list(const GCObject *o) {
    const List *l = (const List *)o;
    if (!l->items || l->items == l->inline_items)
        return 0;
    if (l->size < 512u)
        return 0;
    return (l->size + 63u) / 64u;
}
static void gc_dirty_visit_list(mm::Heap &, GCObject *o, mm::SlotVisitor &v, uint32_t chunk) {
    List *l = (List *)o;
    ListStrat st = list_strat(l);
    if (st == LIST_STRAT_INT48 || st == LIST_STRAT_DOUBLE)
        return;
    uint32_t start = chunk * 64u;
    if (start >= l->size)
        return;
    uint32_t end = start + 64u;
    if (end > l->size)
        end = l->size;
    v.visit_values(l->items + start, end - start);
}
static uint32_t gc_dirty_chunks_dict(const GCObject *o) {
    const Dict *d = (const Dict *)o;
    if (!d->entries || d->entries == d->inline_entries)
        return 0;
    if (d->esize < 512u)
        return 0;
    return (d->esize + 63u) / 64u;
}
static void gc_dirty_visit_dict(mm::Heap &, GCObject *o, mm::SlotVisitor &v, uint32_t chunk) {
    Dict *d = (Dict *)o;
    uint32_t start = chunk * 64u;
    if (start >= d->esize)
        return;
    uint32_t end = start + 64u;
    if (end > d->esize)
        end = d->esize;
    for (uint32_t i = start; i < end; i++) {
        if (d->entries[i].k == VAL_UNDEF)
            continue;
        v.visit(&d->entries[i].k);
        v.visit(&d->entries[i].v);
    }
}
static uint32_t gc_dirty_chunks_instance(const GCObject *o) {
    const Instance *in = (const Instance *)o;
    if (inst_has_ext(in))
        return 0; // 含 InstanceExt 时走完整 gc_trav_instance（覆盖 payload/tb_prefix/tb_frames）
    if (!in->slots || !in->shape || in->slots == in->inline_slots)
        return 0;
    if (in->shape->nslots < 512u)
        return 0;
    return (in->shape->nslots + 63u) / 64u;
}
static void gc_dirty_visit_instance(mm::Heap &, GCObject *o, mm::SlotVisitor &v, uint32_t chunk) {
    Instance *in = (Instance *)o;
    if (!in->slots || !in->shape)
        return;
    uint32_t n = in->shape->nslots;
    const uint32_t cap = inst_cap(in);
    if (n > cap)
        n = cap;
    uint32_t start = chunk * 64u;
    if (start >= n)
        return;
    uint32_t end = start + 64u;
    if (end > n)
        end = n;
    if (in->attrs)
        v.visit_object(v.ctx, (GCObject **)&in->attrs);
    for (uint32_t i = start; i < end; i++)
        v.visit(&in->slots[i]);
}

static void gc_register_heap_types(VM &vm) {
    gc_ensure_registry();
    if (!vm.gc.heap)
        return;
    for (int t = 0; t < (int)T_COUNT; t++) {
        mm::TypeDescriptor d;
        d.name = g_gc_names[t];
        // 没有 GC 子引用的类型不挂 traverse：minor 的精确记忆集按 traverse 判定
        // “是否可能有子图”，给 str/bytes 等挂空 adapter 会把每个旧字符串都塞进记忆集。
        d.traverse = (g_gc_trav[t] == &gc_trav_none) ? nullptr : &gc_traverse_adapter;
        d.free_payload = &gc_free_adapter;
        d.relocate_fixup = (t == T_LIST || t == T_DICT || t == T_INSTANCE || t == T_FUNCTION || t == T_BYTEARRAY)
                               ? &gc_relocate_fixup
                               : nullptr;
        if (t == T_LIST) {
            d.dirty_chunk_count = &gc_dirty_chunks_list;
            d.dirty_visit_chunk = &gc_dirty_visit_list;
        } else if (t == T_DICT) {
            d.dirty_chunk_count = &gc_dirty_chunks_dict;
            d.dirty_visit_chunk = &gc_dirty_visit_dict;
        } else if (t == T_INSTANCE) {
            d.dirty_chunk_count = &gc_dirty_chunks_instance;
            d.dirty_visit_chunk = &gc_dirty_visit_instance;
        }
        d.flags = gc_desc_flags((TypeTag)t);
        vm.gc.heap->register_type((mm::TypeTag)t, d);
    }
}

// ===========================================================================
// 错误 / 终结器 / 弱引用钩子
// ===========================================================================
static Value gc_make_exception(void *user, mm::ExceptionKind kind, const char *msg) {
    VM &vm = *static_cast<VM *>(user);
    Value exc = VAL_NONE;
    if (kind == mm::ExceptionKind::MemoryError && v_is_ptr(vm.mem_err)) {
        exc = vm.mem_err;
    } else {
        ExcKind ek = EXC_RUNTIME;
        switch (kind) {
        case mm::ExceptionKind::TypeError:
            ek = EXC_TYPE;
            break;
        case mm::ExceptionKind::ValueError:
            ek = EXC_VALUE;
            break;
        case mm::ExceptionKind::MemoryError:
            ek = EXC_MEMORY;
            break;
        case mm::ExceptionKind::KeyboardInterrupt:
            ek = EXC_KEYBOARDINT;
            break;
        case mm::ExceptionKind::SystemExit:
            ek = EXC_SYSTEMEXIT;
            break;
        case mm::ExceptionKind::AttributeError:
            ek = EXC_ATTRIBUTE;
            break;
        case mm::ExceptionKind::KeyError:
            ek = EXC_KEY;
            break;
        case mm::ExceptionKind::StopIteration:
            ek = EXC_STOPITER;
            break;
        case mm::ExceptionKind::OSError:
            ek = EXC_IO;
            break;
        default:
            break;
        }
        exc = pyl_make_exc(vm, ek, msg ? msg : "");
    }
    vm.err = exc;
    vm.err_pending = 1;
    return exc;
}

static void gc_on_object_moved(void *user, GCObject *from, GCObject *to) {
    gc_uid_move(*static_cast<VM *>(user), from, to);
}

static void gc_on_finalize(void *user, Value obj) {
    VM &vm = *static_cast<VM *>(user);
    if (!v_is_ptr(obj))
        return;
    GCObject *o = v_ptr(obj);
    if (o->tt == T_COROUTINE) {
        pyl_gen_close_for_gc(vm, reinterpret_cast<Coroutine *>(o));
        return;
    }
    if (o->tt != T_INSTANCE)
        return;
    Instance *in = reinterpret_cast<Instance *>(o);
    if (!in->type)
        return;
    if (!vm.gc.del_str)
        vm.gc.del_str = pyl_str_c(vm, "__del__");
    Value del = type_find_attr(vm, in->type, vm.gc.del_str);
    if (del == VAL_UNDEF || !v_is_ptr(del))
        return;
    Value out;
    pyl_pcall(vm, del, &obj, 1, &out);
}

static bool gc_on_weak_clear(void *user, Value *slot, Value dead) {
    VM &vm = *static_cast<VM *>(user);
    auto *w = reinterpret_cast<WeakRef *>(reinterpret_cast<char *>(slot) - offsetof(WeakRef, referent));
    if (w->callback == VAL_NONE)
        return false;
    if (!weak_pending_push(vm, w->callback, dead)) {
        // 入队扩容失败（OOM）：丢弃回调并清槽，避免陈旧 callback 留在弱引用上、
        // 又因返回 true 白保活 referent 一轮（回调已不可能执行）。
        w->callback = VAL_NONE;
        return false;
    }
    w->callback = VAL_NONE;
    // 回调要读 referent（如 obj.v）：必须保活到 drain。
    return true;
}

// 逐对象终结资格（Heap 终结扫描期调用；禁止分配）。del_str 已在回收入口预解析。
static bool gc_is_finalizable(void *user, GCObject *o) {
    VM &vm = *static_cast<VM *>(user);
    if (!o)
        return false;
    if (o->tt == T_COROUTINE)
        return reinterpret_cast<Coroutine *>(o)->status == CO_SUSPENDED;
    if (o->tt != T_INSTANCE)
        return false;
    Instance *in = reinterpret_cast<Instance *>(o);
    if (!in->type || !vm.gc.del_str)
        return false;
    return pyl_type_has_finalizer(vm, in->type);
}

static void gc_trace_extra_roots(void *user, mm::SlotVisitor &) { gc_mark_roots(*static_cast<VM *>(user), false); }

static void gc_bump_addr_epoch(VM &vm);
static void gc_bump_young_epoch(VM &vm);
static void gc_note_major_end(VM &vm);
static void gc_on_collection_end(void *user, bool major) {
    VM &vm = *static_cast<VM *>(user);
    if (major) {
        gc_bump_addr_epoch(vm);  // 老年代清扫释放/复用地址 → 老年代键槽失效
        gc_bump_young_epoch(vm); // 含老年代 key2 的 young-keyed IC 同样须随 major 清扫失效
        vm.gc.oom_pending = 0;
        gc_note_major_end(vm); // 先于 drain_finalizers 收口本周期：避免 __del__ 抛错或重入污染新周期
#ifdef PYLUA_APICHECK
        if (vm.gc.heap)
            vm.gc.heap->check_raw_blocks(); // payload 原始块页不变量（计数/位图/页链）
#endif
        gc_shrink_suspended_stacks(vm);
    } else {
        gc_bump_young_epoch(vm); // 年轻代回收/搬迁 → 仅年轻代键槽失效（老年代键留存）
    }
}

static void gc_retrace_atomic(void *user) {
    VM &vm = *static_cast<VM *>(user);
    if (!vm.gc.heap)
        return;
    if (vm.gc.heap->is_marked_major((GCObject *)&vm.main_co)) {
        vm.gc.heap->retrace_object((GCObject *)&vm.main_co);
    }
    for (uint32_t i = 0; i < vm.gc.co_roots_n; i++) {
        GCObject *co = vm.gc.co_roots[i];
        if (co && vm.gc.heap->is_marked_major(co)) {
            vm.gc.heap->retrace_object(co);
        }
    }
}

static void gc_install_hooks(VM &vm) {
    if (!vm.gc.heap)
        return;
    mm::HeapHooks h;
    h.user = &vm;
    h.trace_extra_roots = &gc_trace_extra_roots;
    h.make_exception = &gc_make_exception;
    h.on_object_moved = &gc_on_object_moved;
    h.on_finalize = &gc_on_finalize;
    h.on_weak_clear = &gc_on_weak_clear;
    h.is_finalizable = &gc_is_finalizable;
    h.before_sweep = &gc_before_sweep;
    h.on_collection_end = &gc_on_collection_end;
    h.retrace_atomic = &gc_retrace_atomic;
    vm.gc.heap->set_hooks(h);
    vm.gc.heap->set_eval_breaker_hint(&vm.gc.eval_breaker);
}

// ===========================================================================
// 分配 facade
// ===========================================================================
[[noreturn]] void gc_alloc_oom_slow(VM &vm, size_t size) {
    vm.gc.oom_pending = 1;
    vm.gc.eval_breaker = 1;
    vm.gc.oom_size = size;
    pyl_throw_oom(vm, size);
}

void *gc_alloc_slow(VM &vm, TypeTag tt, size_t size) {
    if (!vm.gc.heap)
        return nullptr;
    if (tt == T_MEMVIEW && vm.gc.memviews_n == vm.gc.memviews_cap) {
        uint32_t nc = 0;
        GCObject **np = (GCObject **)gc_arr_grow(vm, vm.gc.memviews, vm.gc.memviews_cap, &nc, sizeof(GCObject *), 16);
        if (!np) {
            vm.gc.oom_pending = 1;
            vm.gc.eval_breaker = 1;
            vm.gc.oom_size = size;
            pyl_throw_oom(vm, size);
        }
        vm.gc.memviews = np;
        vm.gc.memviews_cap = nc;
    }
    GCObject *o = vm.gc.heap->try_allocate((mm::TypeTag)tt, size);
    if (!o) {
        vm.gc.oom_pending = 1;
        vm.gc.eval_breaker = 1;
        vm.gc.oom_size = size;
        pyl_throw_oom(vm, size); // 旧契约：失败直抛预置 MemoryError（调用点不查 null）
    }
    vm.gc.eval_breaker = 1; // 大对象/慢路径分配可能改变 old/总字节条件
    if (tt == T_MEMVIEW)
        vm.gc.memviews[vm.gc.memviews_n++] = o;
    return o;
}

void *gc_alloc_tmp(VM &vm, TypeTag tt, size_t size) { return gc_alloc(vm, tt, size); }

void *gc_alloc_old(VM &vm, TypeTag tt, size_t size) {
    if (!vm.gc.heap)
        return nullptr;
    GCObject *o = vm.gc.heap->try_allocate_old((mm::TypeTag)tt, size);
    if (!o) {
        vm.gc.oom_pending = 1;
        vm.gc.eval_breaker = 1;
        vm.gc.oom_size = size;
        pyl_throw_oom(vm, size);
    }
    vm.gc.eval_breaker = 1; // 老年代字节变化可能触发 old_limit/major 条件
    return o;
}

// ===========================================================================
// 统计 / 阈值 / 收集调度
// ===========================================================================
static void gc_clear_all_ics(VM &vm) {
    if (!vm.gc.heap)
        return;
    vm.ic_epoch_resets++;
    vm.gc.heap->for_each_object(
        [](void *, GCObject *o) {
            if (!o || o->tt != T_PROTO)
                return;
            Proto *p = (Proto *)o;
            if (!p->ics)
                return;
            for (uint32_t i = 0; i < p->ic_n; i++)
                p->ics[i].valid = 0;
        },
        nullptr);
}
static void gc_bump_addr_epoch(VM &vm) {
    ++vm.ic_addr_epoch;
    if (vm.ic_addr_epoch >= 0x8000u) {
        // 15 位地址代际回绕（bit15 留给年轻代标志）：把填充代际（valid）也前推一次，
        // 使全部旧槽在执行侧和 GC 遍历侧同时失效——否则旧地址键可能与新对象"同代同址"假命中。
        vm.ic_addr_epoch = 1;
        ++vm.ic_epoch;
        if (!vm.ic_epoch) {
            vm.ic_epoch = 1;
            gc_clear_all_ics(vm);
        }
    }
    ic_sync_check_stamps(vm);
}
static void gc_bump_young_epoch(VM &vm) {
    ++vm.ic_young_epoch;
    if (vm.ic_young_epoch >= 0x8000u) {
        vm.ic_young_epoch = 1;
        ++vm.ic_epoch;
        if (!vm.ic_epoch) {
            vm.ic_epoch = 1;
            gc_clear_all_ics(vm);
        }
    }
    ic_sync_check_stamps(vm);
}

// ---- 单字回边检查（eval_breaker + backedge_young_limit）----
// 快路径只做：green_mode / 中断 / freeze/user_pause / yu >= limit / eval_breaker。
// 慢路径与事件置位点共同维护两个字段；状态变更（payload/old/GC/配置）置 eval_breaker，
// 年轻代增长由水位比较覆盖（yu 单调增长，GC 后重算）。
static inline size_t gc_sat_add(size_t a, size_t b) { return a > SIZE_MAX - b ? SIZE_MAX : a + b; }
static bool gc_backedge_state(VM &vm, size_t *limit_out) {
    GC &g = vm.gc;
    if (!g.heap) {
        *limit_out = SIZE_MAX;
        return false;
    }
    mm::Heap &h = *g.heap;
    const size_t yu = h.minor_used();
    const size_t old_real = h.old_bytes();
    const size_t pay = g.payload_bytes;
    size_t lim = SIZE_MAX;
    auto take = [&](size_t x) {
        if (x < lim)
            lim = x;
    };
    if (g.young_trigger && g.young_trigger <= g.minor_threshold)
        take(g.young_trigger);
    else if (g.minor_threshold < SIZE_MAX)
        take(g.minor_threshold + 1u);
    auto lim_for = [](size_t thr, size_t off) -> size_t { return thr > off ? thr - off : 0u; };
    if (g.major_trigger_bytes) {
        take(lim_for(g.major_trigger_bytes, gc_sat_add(old_real, pay)));
    } else {
        // 首次 major 基线建档前：与旧快路径口径一致，总活跃量到 4 MiB 才进慢检查
        const size_t base_thr = g.major_min_bytes > (4u << 20) ? g.major_min_bytes : (4u << 20);
        take(lim_for(base_thr, old_real));
    }
    if (g.major_min_minors && g.minor_since_major >= g.major_min_minors)
        take(lim_for(g.major_min_bytes, old_real));
    *limit_out = lim;
    if (h.major_active() || g.oom_pending || g.stress)
        return true;
    if (g.payload_trigger && pay > g.payload_trigger)
        return true;
    if (h.can_drain_finalizers() || (vm.weak_pending_n && g.weak_drain_depth < 32))
        return true;
    if (g.old_limit_bytes && g.old_limit_armed && old_real >= g.old_limit_bytes)
        return true;
    return yu >= lim;
}
void gc_refresh_breaker(VM &vm) {
    size_t lim = SIZE_MAX;
    const bool due = gc_backedge_state(vm, &lim);
    vm.gc.backedge_young_limit = lim;
    vm.gc.eval_breaker = due ? 1u : 0u;
}
void gc_backedge_clear(VM &vm) {
    size_t lim = SIZE_MAX;
    (void)gc_backedge_state(vm, &lim);
    vm.gc.backedge_young_limit = lim;
    vm.gc.eval_breaker = 0;
}
// safepoint 慢路径：完整到期判定（原 gc_due 内联体；快路径只做单字/水位门控）。
bool gc_due_slow(VM &vm) {
    GC &g = vm.gc;
    if (g.heap ? g.heap->peek_interrupt() : mm::InterruptSource::peek())
        return true;
    if (g.freeze || g.user_pause || !g.heap)
        return false;
    mm::Heap &h = *g.heap;
    if (g.stress || g.oom_pending) {
        g.eval_breaker = 1;
        return true;
    }
    if (h.major_active()) {
        // major 活跃期需持续回慢路径推进 tick/预算：保持 eval_breaker 置位。
        g.eval_breaker = 1;
        if (h.step_debt() >= 65536u || (++g.major_poll_tick & 63u) == 0)
            return true;
        const size_t yu_m = h.minor_used();
        if (yu_m > g.minor_threshold || (g.young_trigger && yu_m >= g.young_trigger))
            return true;
        return false;
    }
    const size_t yu = h.minor_used();
    bool due = yu > g.minor_threshold || (g.young_trigger && yu >= g.young_trigger);
    if (!due && g.payload_trigger && g.payload_bytes > g.payload_trigger)
        due = true;
    const size_t old_real = h.old_bytes();
    if (!due && g.old_limit_bytes && g.old_limit_armed && old_real >= g.old_limit_bytes)
        due = true;
    if (!due && (h.can_drain_finalizers() || (vm.weak_pending_n && g.weak_drain_depth < 32)))
        due = true;
    if (!due && gc_baseline_due(g, yu + old_real))
        due = true;
    if (!due && g.major_min_minors && g.minor_since_major >= g.major_min_minors &&
        (yu + old_real) >= g.major_min_bytes)
        due = true;
    if (!due && g.major_trigger_bytes) {
        const size_t cur = yu + old_real + g.payload_bytes;
        if (cur >= g.major_trigger_bytes)
            due = true;
    }
    if (due) {
        g.eval_breaker = 1;
        return true;
    }
    // 确认无到期条件：重算单字水位并清事件位，回到快路径。
    gc_backedge_clear(vm);
    return false;
}

static inline size_t gc_real_young(const GC &g) { return g.heap ? g.heap->minor_used() : 0; }
static inline size_t gc_real_old(const GC &g) { return g.heap ? g.heap->old_bytes() : 0; }
static inline size_t gc_real_total(const GC &g) { return gc_real_young(g) + gc_real_old(g); }

static void gc_update_major_trigger(GC &g) {
    const size_t base_live = g.live_bytes_last_major + g.live_payload_last_major;
    if (base_live == 0) {
        g.major_trigger_bytes = 0;
        return;
    }
    const uint32_t gp = g.major_growth_pct ? g.major_growth_pct : 200;
    long double th = (long double)base_live * (long double)gp / 100.0L;
    g.major_trigger_bytes = th >= (long double)SIZE_MAX ? SIZE_MAX : (size_t)th + 1u;
}
void gc_update_thresholds(VM &vm) {
    GC &g = vm.gc;
    if (!g.heap)
        return;
    const mm::HeapStats hs = g.heap->stats();
    // minor 触发线（旧口径）：total_bytes × minor_frac_pct%（下限 256 KiB）。
    // 禁搬基线不晋升：存活 young 会留在年轻代，阈值必须高于 2×存活量，否则“刚收完仍超线”
    // 会让每个安全点都重跑 minor（boom 类长活集用例退化为死循环）。
    {
        uint32_t pct = g.minor_frac_pct ? g.minor_frac_pct : 25;
        size_t live_floor = (g.heap ? g.heap->minor_used() : 0) * 2;
        size_t th = gc_real_total(g) / 100u * pct;
        if (th < live_floor)
            th = live_floor;
        if (th < 256u * 1024u)
            th = 256u * 1024u;
        g.minor_threshold = th;
    }
    g.heap->set_minor_threshold(g.minor_threshold);
    g.young_trigger = hs.young_capacity ? (hs.young_capacity * (g.young_fill_pct ? g.young_fill_pct : 90u)) / 100u : 0;
    if (g.young_trigger < g.minor_threshold)
        g.young_trigger = g.minor_threshold;
    g.young_fast_limit = g.minor_threshold;
    if (g.young_trigger && g.young_trigger < g.young_fast_limit)
        g.young_fast_limit = g.young_trigger;
    // payload 触发线（旧口径）：以外置载荷当前量为基（+pct%），随每次阈值重算滚动；
    // 固定 1 MiB 会让大载荷程序每个安全点都判定到期。
    {
        uint32_t pct = g.minor_frac_pct ? g.minor_frac_pct : 25;
        uint64_t pt = (uint64_t)g.payload_bytes + (uint64_t)g.payload_bytes * pct / 100u;
        if (pt < 1024u * 1024u)
            pt = 1024u * 1024u;
        g.payload_trigger = (size_t)pt;
    }
    // old_limit 只由用户/env 设置（0=不启用该触发线）；armed 由 gc_check 的命中/回落逻辑维护。
    gc_update_major_trigger(g);
    gc_refresh_breaker(vm);
}

static void gc_note_major_end(VM &vm) {
    GC &g = vm.gc;
    g.minor_since_major = 0;
    g.heap->reset_step_debt();
    g.major_catch_up = 0;
    // 基线必须含年轻代存活量（与 minor 收尾同口径）：只记老年代会让"major 刚结束"就被
    // 增长判据误判成 2× 超限，进而在每个安全点反复触发全量回收。
    // 老年代部分取存活量而非总量：清扫窗内新分配的老对象豁免本轮清扫，是下一轮才回收的浮动
    // 垃圾。计入基线则触发线 = 2 ×（存活 + 浮动）逐轮抬高——大对象分配为主的程序里每扫掉 G
    // 字节期间又新分配约 2G 豁免对象，浮动逐轮翻倍（实测丢弃 60 MB 后仍占 17 MB、960 MB 后
    // 139 MB）。其中仍存活的会被低估，只会让下一轮更早触发，方向安全。
    mm::Heap &h = *g.heap;
    const size_t floating = h.old_bytes() < h.sweep_window_alloc() ? h.old_bytes() : h.sweep_window_alloc();
    g.live_bytes_last_major = h.minor_used() + (h.old_bytes() - floating);
    g.live_payload_last_major = g.payload_bytes;
    gc_update_major_trigger(g);
    gc_update_thresholds(vm);
}

struct GcBreakerGuard {
    VM &vm;
    explicit GcBreakerGuard(VM &v) : vm(v) {}
    ~GcBreakerGuard() { gc_refresh_breaker(vm); }
    GcBreakerGuard(const GcBreakerGuard &) = delete;
    GcBreakerGuard &operator=(const GcBreakerGuard &) = delete;
};

void gc_minor(VM &vm) {
    gc_assert_allowed(vm, "gc_minor");
    GcBreakerGuard breaker_guard(vm);
    GC &g = vm.gc;
    if (!g.heap || g.freeze || g.user_pause)
        return;
    if (!g.del_str && !g.oom_pending) {
        g.del_str = pyl_str_c(vm, "__del__");
        // del_str 就绪前构造的旧实例可能未置 OBJ_FINALIZABLE/未入候选表；补登记一次。
        g.heap->scan_old_finalizable_candidates();
    }
    // Phase 2：Immix 复制式年轻代恢复搬迁；仅显式 MoveFreeze 禁搬（exec_depth 嵌套禁搬迁已移除；
    // 重入窗精确根审计见 W4/W5b；PYLUA_GC_FORCE_MOVE 调试开关保留同口径）。
    const bool no_move = (g.move_freeze != 0);
    // 地址键代际推进入 Heap::on_collection_end 钩子（清扫/搬迁完成后、终结器 drain 之前），
    // 失败/抛错路径也不会跳过（审计-16 C3）。
    (void)g.heap->collect_minor(false, no_move);
    // 终结器 drain 在 GC 状态机之外（collect_minor 已复位 phase/in_gc_）执行；
    // 增量 major 活跃期跳过，待收尾后的安全点再排空。
    gc_drain_finalizers_outside_gc(vm);
    // 增长基线仅由 gc_note_major_end() 更新（并在初始为 0 时建档）：每次 minor 覆写会把
    // 持续晋升到老年代的垃圾/循环引用不断抬进基线，使 major_growth_pct 永不触发。
    if (g.live_bytes_last_major == 0 && g.live_payload_last_major == 0) {
        g.live_bytes_last_major = gc_real_total(g);
        g.live_payload_last_major = g.payload_bytes;
    }
    gc_update_thresholds(vm);
    gc_drain_weak_callbacks(vm);
#ifdef PYLUA_APICHECK
    pyl_str_pos_check(vm);
#endif
}

void gc_full(VM &vm) {
    gc_assert_allowed(vm, "gc_full");
    GcBreakerGuard breaker_guard(vm);
    GC &g = vm.gc;
    // 显式 gc.collect() 不受 gc.disable 影响（CPython 口径）；只认编译期/临界段冻结。
    if (!g.heap || g.freeze)
        return;
    if (!g.del_str && !g.oom_pending) {
        g.del_str = pyl_str_c(vm, "__del__");
        g.heap->scan_old_finalizable_candidates();
    }
    const bool no_move = (g.move_freeze != 0);
    // 有在飞的增量周期：先收口（它的 atomic 可能早于本次删除/写入），再重新起一轮
    // 完整标记清扫——显式回收必须看到调用点的可达性（旧引擎同口径）。
    if (g.heap->phase() != mm::Heap::Phase::Idle) {
        while (g.heap->major_step(SIZE_MAX)) {
        }
    }
    if (g.heap->phase() == mm::Heap::Phase::Idle)
        g.heap->start_major(no_move);
    while (g.heap->major_step(SIZE_MAX)) {
    }
    // 地址键代际、gc_note_major_end、pool_sweep 与栈收缩已由 on_collection_end(true) 钩子
    // 在 drain 之前完成（__del__ 抛错或开启新周期均不会漏掉或错算）。
    // 终结器回调在 GC 状态机复位后由引擎层排空，随后再排弱回调。
    gc_drain_finalizers_outside_gc(vm);
    gc_drain_weak_callbacks(vm);
#ifdef PYLUA_APICHECK
    pyl_str_pos_check(vm);
#endif
}

// 增量 major 单步预算：分配债 × stepmul%（下限 256 KiB，避免脚本长时间不分配时
// 每安全点只啃一丁点导致周期拖长；上限即债本身，分配越快周期越短）。
static size_t gc_major_budget(const GC &g) {
    const size_t real_debt = g.heap ? g.heap->step_debt() : 0;
    if (real_debt == 0)
        return 64u * 1024u; // 无分配轮询保底步长
    uint32_t sm = g.stepmul_pct ? g.stepmul_pct : 150;
    // 垃圾主导（增长/软上限触发）的一轮至少按 300% 推进。只有 1.5 倍分配债时净清扫速度是
    // 分配速度的一半：扫掉 G 字节期间又新分配约 2G 的清扫窗豁免对象，浮动垃圾每轮翻倍。
    // 倍率 p 下浮动约 G/(p-1)，p > 2 才收敛。非垃圾主导的轮次维持配置的 stepmul。
    if (g.major_catch_up && sm < 300)
        sm = 300;
    size_t b = real_debt / 100u * sm + 1024u;
    if (b < 16u * 1024u)
        b = 16u * 1024u;
    return b;
}

void gc_check(VM &vm) {
    gc_assert_allowed(vm, "gc_check");
    GcBreakerGuard breaker_guard(vm);
    GC &g = vm.gc;
    if (g.heap && g.heap->take_interrupt()) {
        g.heap->raise_keyboard_interrupt(); // 置 pending + 抛 PylThrown（即使 freeze/user_pause 也响应）
    }
    if (!g.heap || g.freeze || g.user_pause)
        return;
    if (!g.del_str && !g.oom_pending) {
        g.del_str = pyl_str_c(vm, "__del__");
        g.heap->scan_old_finalizable_candidates();
    }
    mm::Heap &h = *g.heap;

    if (g.oom_pending || g.stress == 1) {
        gc_full(vm);
        return;
    }
    if (g.stress == 2 && !h.major_active()) {
        // PYLUA_GC_STRESS_MINOR：仅 minor 压力档——每个安全点做一次年轻代回收（搬迁），不触发
        // major。PYLUA_GC_STRESS=1 走的是 gc_full（major），测不到"挂起 Fiber × 年轻代搬迁"的组合。
        gc_minor(vm);
        return;
    }

    if (h.major_active()) {
        const mm::Heap::Phase pa = h.phase();
        if ((pa == mm::Heap::Phase::MajorPropagate || pa == mm::Heap::Phase::MajorSweep) &&
            (h.minor_used() > g.minor_threshold || (g.young_trigger && h.minor_used() >= g.young_trigger))) {
            gc_minor(vm); // 增量 major 期间回收年轻代（含 minor 侧收尾/阈值更新）
        }
        if (h.major_active()) {
            const mm::Heap::Phase p0 = h.phase();
            const bool more = h.major_step(gc_major_budget(g));
            if (p0 == mm::Heap::Phase::MajorSweep && more && h.take_old_sweep_relinked()) {
                gc_bump_addr_epoch(vm);
                gc_bump_young_epoch(vm);
            }
            if (more)
                g.heap->reset_step_debt();
            // major 刚收尾（phase == Idle）时排空本轮入队的终结器；活跃期内部直接跳过。
            gc_drain_finalizers_outside_gc(vm);
            gc_drain_weak_callbacks(vm);
        }
        return;
    }

    const size_t old_real = h.old_bytes();
    const size_t total_real = h.minor_used() + old_real;
    // 老年代软上限：命中后 disarm，回落到 7/8 以下再 arm——避免"刚收完仍超限"
    // 在每个安全点反复触发全量回收。
    if (g.old_limit_bytes) {
        const size_t rearm = g.old_limit_bytes - g.old_limit_bytes / 8u;
        if (!g.old_limit_armed && old_real <= rearm)
            g.old_limit_armed = 1;
    }
    // major 判据（旧口径）：软上限命中，或 (总字节+载荷) 相对上次 major 存活量增长超过 growth%。
    const bool over_limit = g.old_limit_bytes && g.old_limit_armed && old_real >= g.old_limit_bytes;
    // 增长基线建档（与 gc_minor 首次收尾建档同口径）：此前只有首次 minor 才建档，只分配大对象
    // （直接进老年代）、几乎不分配小对象的程序永远等不到 minor——grows 恒假、minor_since_major
    // 恒 0，老年代垃圾无界增长（实测丢弃 313 MB 的 32 KB 串：0 次回收，进程驻留 365 MB）。
    if (gc_baseline_due(g, total_real)) {
        g.live_bytes_last_major = total_real;
        g.live_payload_last_major = g.payload_bytes;
        gc_update_major_trigger(g);
    }
    const uint32_t gp = g.major_growth_pct ? g.major_growth_pct : 200;
    const size_t base_live = g.live_bytes_last_major + g.live_payload_last_major;
    // 基线未建立（首次回收前）不做增长判定：否则任何分配都会命中 2×0。
    // 用 long double 做溢出安全比较（MSVC 无 __int128；M3）
    const bool grows = base_live != 0 &&
                       (long double)(total_real + g.payload_bytes) * 100.0L > (long double)base_live * (long double)gp;
    const bool major_due =
        over_limit || grows ||
        (g.major_min_minors && g.minor_since_major >= g.major_min_minors && total_real >= g.major_min_bytes);
    if (major_due) {
        if (over_limit) {
            ++g.old_limit_hits;
            g.old_limit_armed = 0; // 等回落到 7/8 以下再启用（同上，防抖）
        }
        // Phase 2：启动增量 major（入口先做一轮 STW full-minor 收口 young），随后按
        // 分配债预算在安全点分步推进；major 期间新分配仍走 allocate_impl 默认路径。
        const bool no_move = (g.move_freeze != 0);
        g.major_catch_up = (grows || over_limit) ? 1 : 0;
        h.start_major(no_move); // 内部 full-minor 的地址代际推进由 on_collection_end 钩子负责
        if (h.major_active()) {
            const bool more = h.major_step(gc_major_budget(g));
            if (more)
                h.reset_step_debt();
        }
        g.minor_since_major = 0;
        gc_update_thresholds(vm);
        // start_major 内 full-minor 入队的终结器若本轮 major 尚未活跃则在此排空；
        // 活跃期跳过，待 major 收尾后的安全点再排空。
        gc_drain_finalizers_outside_gc(vm);
        return;
    }
    // 只有确实到期才做 minor（gc_check 也会被 finalizer/弱回调/payload 等条件唤醒；
    // 无条件 minor 会让长活集程序在每个安全点全量标一遍，退化为二次方）。
    const bool minor_due = h.minor_used() > g.minor_threshold ||
                           (g.young_trigger && h.minor_used() >= g.young_trigger) ||
                           g.payload_bytes > g.payload_trigger;
    if (minor_due) {
        gc_minor(vm);
        ++g.minor_since_major;
    } else {
        gc_drain_weak_callbacks(vm);
        // 终结器入队只发生在回收；若上一次 drain 因异常留下队列（或 major 活跃期延后），
        // 这里补排，避免 has_pending_finalizers() 让每个安全点都进 gc_check 却永不执行。
        gc_drain_finalizers_outside_gc(vm);
    }
    gc_update_thresholds(vm);
}

// ===========================================================================
// 其余 facade
// ===========================================================================
void gc_free_payload(VM &vm, GCObject *o) {
    if (!o || o->tt >= T_COUNT)
        gc_registry_abort();
    GcFreeFn f = g_gc_free[o->tt];
    if (!f)
        gc_registry_abort();
    f(vm, o);
}

void gc_free_all(VM &vm) {
    // 老化对象 LIFO 释放：Upvalue/Coroutine 的跨对象链可能指向已先释放的对象，
    // destroy_all 前先断开 per-Coroutine open_upvals——否则销毁期读写已释放节点 UAF。
    vm.main_co.open_upvals = nullptr;
    for (uint32_t i = 0; i < vm.gc.co_roots_n; i++) {
        ((Coroutine *)vm.gc.co_roots[i])->open_upvals = nullptr;
    }
    // 监控状态若先于 old 协程释放（destroy_all 先 young 后 old），gc_free_coroutine 的
    // mon_frame_pop_dead 会解引用已释放 frame_cache；先摘掉 vm.mon（帧/缓存随堆销毁）。
    vm.mon = nullptr;
    // 字符串码点侧表的 offs 表项由 destroy_all 的 gc_note_dead 逐串归还（原始块页此时还在）；
    // 先于 destroy_all 清表：表本体（≥2 KiB）走 alloc_fn，destroy_all 之后再清会落入已销毁的堆。
    pyl_str_pos_clear(vm);
    // 先断开所有 MemView 的 owner：销毁顺序不保证 owner 晚于视图，free_payload 解引用
    // 已释放 owner 会 UAF（旧 gc_free_all 的 pass0 同型）。
    if (vm.gc.heap) {
        auto detach = [](void *, GCObject *o) {
            if (o->tt == T_MEMVIEW)
                reinterpret_cast<MemView *>(o)->owner = VAL_NONE;
        };
        vm.gc.heap->for_each_object(detach, nullptr);
        vm.gc.heap->destroy_all();
    }
    gc_uid_clear(vm);
    // payload 原始块页随 Heap 销毁（mm::OldSpace::destroy），无独立池可清。
}

bool gc_immix_owns(VM &vm, const void *p) { return vm.gc.heap && vm.gc.heap->is_young(p); }

void gc_revive_interned_str(VM &vm, Str *s) {
    // 增量清扫窗口：驻留串可能已在待扫链上（本轮死候选）。标黑保住它，否则稍后的
    // sweep_step 会释放——返回给调用方的指针立即悬垂。非清扫阶段为 no-op。
    if (vm.gc.heap)
        vm.gc.heap->revive_in_sweep(reinterpret_cast<GCObject *>(s));
}

void gc_barrier_slow(VM &vm, GCObject *holder, GCObject *child) {
    if (!vm.gc.heap)
        return;
    if (child)
        vm.gc.heap->write_barrier_value(holder, v_ptrv(child));
    else
        vm.gc.heap->write_barrier_holder(holder);
}

// v5 插件 barrier 槽：插件把脚本值写入 self 后调用。增量 major 标记期把新值置灰；
// 清扫期已过标记阶段，置灰既不会被传播又会跨轮残留旧灰（审计-16 C1），故仅标记期生效。
void gc_barrier_value(VM &vm, Value v) {
    if (!v_is_ptr(v) || !vm.gc.heap)
        return;
    const mm::Heap::Phase p = vm.gc.heap->phase();
    if (p == mm::Heap::Phase::MajorPropagate || p == mm::Heap::Phase::MajorAtomic)
        vm.gc.heap->mark_object(v_ptr(v));
}

void gc_note_instance_finalizable(VM &vm, GCObject *o) {
    if (!o || o->tt != T_INSTANCE)
        return;
    // del_str 未就绪时不得调用 pyl_type_has_finalizer：它会把 TF_HAS_DEL=0 按当前
    // type_dict_epoch 缓存住，之后即使 __del__ 可见也返回旧结论。终结资格在 GC 期
    // 由 HeapHooks::is_finalizable 逐对象重算。
    if (!vm.gc.del_str)
        return;
    Instance *in = reinterpret_cast<Instance *>(o);
    if (in->type && pyl_type_has_finalizer(vm, in->type)) {
        o->marked |= GC_FINALIZABLE;
        if (vm.gc.heap)
            vm.gc.heap->note_old_finalizable(o);
    }
}

void gc_apicheck_value(VM &vm, Value v, const char *where, const void *slot) {
    (void)slot;
    if (!v_is_ptr(v))
        return;
    GCObject *o = v_ptr(v);
    if (!o) {
        std::fprintf(stderr, "[apicheck] %s: null pointer Value\n", where);
        std::abort();
    }
    // 对象整体按 kObjectAlign(16) 对齐（alignof(GCObject) 自 v11 起只有 4，不能再用它判）。
    if ((reinterpret_cast<uintptr_t>(o) & (mm::kObjectAlign - 1)) != 0) {
        std::fprintf(stderr, "[apicheck] %s: misaligned pointer Value %p\n", where, (void *)o);
        std::abort();
    }
    if (vm.gc.heap && !vm.gc.heap->is_valid_object_pointer(o)) {
        std::fprintf(stderr, "[apicheck] %s: stale/interior young pointer %p\n", where, (void *)o);
        std::abort();
    }
}

void gc_apicheck_note_caller(const void *) {}

// ===========================================================================
// 配置面（软设置；不能映射的降级为阈值/无操作）
// ===========================================================================
bool pyl_gc_set_young(VM &vm, size_t bytes) {
    GC &g = vm.gc;
    g.young_target = bytes;
    if (bytes == 0) {
        // 0 = 交回内核默认（Immix 初始 8 Block）。
        if (g.heap)
            g.heap->set_max_blocks(16384);
    } else {
        // Immix 容量不能在线回收已分配 Block：这里只能限制后续增长上限；
        // 统计以 requested（young_target）作为生效预算暴露。
        if (g.heap) {
            size_t nb = bytes / 32768u;
            if (nb == 0)
                nb = 1;
            if (nb > 16384u)
                nb = 16384u;
            g.heap->set_max_blocks((uint32_t)nb);
        }
    }
    g.resize_status = GCRS_APPLIED;
    g.resize_reason = bytes ? GCRR_MANUAL : GCRR_OFF;
    ++g.resize_count;
    gc_update_thresholds(vm);
    return true;
}

size_t pyl_gc_get_young(const VM &vm) {
    // requested 优先（软配置口径：请求值原样回读；实际 Immix 容量见 stats young_cap_effective）。
    if (vm.gc.young_target)
        return vm.gc.young_target;
    return vm.gc.heap ? vm.gc.heap->stats().young_capacity : 0;
}

void pyl_gc_set_young_fill(VM &vm, uint32_t pct) {
    vm.gc.young_fill_pct = pct ? pct : 90;
    gc_update_thresholds(vm);
}

void pyl_gc_set_minor_pct(VM &vm, uint32_t pct) {
    vm.gc.minor_frac_pct = pct ? pct : 100;
    gc_update_thresholds(vm);
}

void pyl_gc_set_stepmul_pct(VM &vm, uint32_t pct) { vm.gc.stepmul_pct = pct ? pct : 100; }

void pyl_gc_set_old_limit(VM &vm, size_t bytes) {
    vm.gc.old_limit_bytes = bytes;
    vm.gc.old_limit_armed = 1;
    vm.gc.eval_breaker = 1;
}

void pyl_gc_set_major_policy(VM &vm, uint32_t growth_pct, uint32_t min_minors, size_t min_bytes) {
    vm.gc.major_growth_pct = growth_pct ? growth_pct : 200;
    vm.gc.major_min_minors = min_minors;
    vm.gc.major_min_bytes = min_bytes;
    gc_update_major_trigger(vm.gc);
    gc_refresh_breaker(vm);
}

void pyl_gc_get_major_policy(const VM &vm, uint32_t *growth_pct, uint32_t *min_minors, size_t *min_bytes) {
    if (growth_pct)
        *growth_pct = vm.gc.major_growth_pct;
    if (min_minors)
        *min_minors = vm.gc.major_min_minors;
    if (min_bytes)
        *min_bytes = vm.gc.major_min_bytes;
}

// 自动调参已退役（mm::Heap 固定 Immix 语义）；保留占位：写入原样读回，不改变回收行为。
void pyl_gc_set_young_auto(VM &vm, bool on) { vm.gc.young_auto = on ? 1 : 0; }

// 显式 safepoint / pyl_gc_poll 的入口在 pyl.h 内联（gc_due 门控）；此处只保留 native 轮询语义。
void pyl_gc_poll(VM &vm) {
    if (__builtin_expect(pyl_event_has_pending(vm), 0))
        pyl_event_dispatch(vm);
    // P1：原生长循环安全点也计入 GreenThread tick/预算/deadline（只置 due，不直接切 C 栈）。
    pyl_green_safepoint_tick(vm);
    gc_assert_allowed(vm, "pyl_gc_poll");
    gc_safepoint(vm);
}

void *pyl_realloc_checked(VM &vm, void *p, size_t oldsz, size_t newsz) {
    void *q = vm.alloc_fn(vm.alloc_ud, p, oldsz, newsz);
    if (!q) {
        vm.gc.oom_pending = 1; // 下一个安全点补一次全量回收
        vm.gc.eval_breaker = 1;
        pyl_throw_oom(vm, newsz);
    }
    return q;
}

// ---- 关键区禁 GC ----
// user_pause 为嵌套计数：内层 enable 不结束外层的禁用区。
void pyl_gc_disable(VM &vm) {
    if (vm.gc.user_pause != 0xFF)
        vm.gc.user_pause++;
}
void pyl_gc_enable(VM &vm) {
    if (vm.gc.user_pause)
        vm.gc.user_pause--;
}
bool pyl_gc_is_disabled(const VM &vm) { return vm.gc.user_pause != 0; }

// vm_create 调用：构造 Heap、注册类型、装 hooks。
void gc_heap_create(VM &vm, size_t immix_chunk_bytes) {
    mm::HeapConfig cfg;
    cfg.chunk_bytes = immix_chunk_bytes;
    // 引擎契约：精确根 + 地址锚根/Root<Value>/RootScope；不做 C 栈保守扫描
    // （旧内核的保守扫描只作兜底，且会把陈旧裸指针钉成活口，weakref/__del__ 被延迟）。
    cfg.conservative_stack = false;
    // 自定义分配器/池关闭/故障注入（pool_off）：契约要求每次对象分配都经 alloc_fn，
    // 此时关闭年轻代（Immix 预分配块会绕过分配器 → 故障注入/OOM 用例失真）。
    cfg.disable_young = vm.gc.pool_off != 0;
    // 引擎契约：Value 局部必须显式挂根；解包陈旧 Value 会钉住死对象（674 回归）。
    cfg.conservative_unpack_values = false;
    const char *vb = getenv("PYLUA_GC_VERIFY_BARRIERS");
    cfg.verify_barriers = vb && vb[0] == '1';
    mm::Allocator alloc;
    alloc.fn = vm.alloc_fn;
    alloc.ud = vm.alloc_ud;
    vm.gc.heap = new mm::Heap(alloc, cfg);
    gc_register_heap_types(vm);
    gc_install_hooks(vm);
    // __del__ 预解析必须在用户代码之前完成：OOM 失败窗内的回收入口不得再分配。
    vm.gc.del_str = pyl_str_c(vm, "__del__");
    gc_update_thresholds(vm);
}

void gc_heap_destroy(VM &vm) {
    if (!vm.gc.heap)
        return;
    vm.gc.heap->destroy_all();
    delete vm.gc.heap;
    vm.gc.heap = nullptr;
}

} // namespace pyl

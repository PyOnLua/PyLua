// gc.cpp — mm::Heap 的引擎 façade（三色 + 增量 major）
#include "gc_internal.h"

namespace pyl {

PYL_GC_NOINLINE void *gc_arr_grow(VM &vm, void *arr, uint32_t cap, uint32_t *ncap_out, size_t elemsz,
                                  uint32_t seed) {
    if (cap >= 0x40000000u)
        return nullptr;
    uint32_t ncap = cap ? cap * 2 : seed;
    void *q = vm.alloc_fn(vm.alloc_ud, arr, (size_t)cap * elemsz, (size_t)ncap * elemsz);
    *ncap_out = ncap;
    return q;
}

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
void gc_uid_move(VM &vm, GCObject *from, GCObject *to) {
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
void gc_uid_erase(VM &vm, GCObject *o) {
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
void gc_uid_clear(VM &vm) {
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
GcTraverseFn g_gc_trav[T_COUNT];
GcFreeFn g_gc_free[T_COUNT];
bool g_gc_has_payload[T_COUNT]; // false = 无外置载荷（扫尾整跳过 free 钩子调用）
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
// 帧对象：func/code/globals/trace 是脚本引用；ci/co/proto 为裸指针（生命周期由 cache 失效规则保证）
// 监控状态：回调、tool 名、单例、帧/代码缓存、settrace/setprofile 回调

// minor 的挂起协程重扫（旧 gc_rescan_coroutines 同型）：
//  - 协程对象是非移动类型（出生即老年代），minor 不遍历 OLD 对象，因此其栈里的幼年引用
//    只能靠这里显式重扫，否则会被本轮 young sweep 回收成悬垂。
//  - 挂起且上次扫描后无幼年引用（may_young==0）时跳扫并计入 co_skipped；
//    运行中/可达性变化不回写，避免把仍持幼年对象的状态清成 0。

// 挂起协程栈收缩（Lua luaD_shrinkstack 同型；只动非运行协程）。
// 惰性原生迭代器：fn/sentinel/extra/its[] 全是 Value——逐个挂根
// decimal Context：flags/traps 两个 Set + with 暂存槽。
// memoryview（本次轮）：owner 挂根——视图活着 ⇒ 基对象必活（释放钩子据此才可归还导出计数）
// 遍历由 mm::Heap 统一经 TypeDescriptor::traverse → gc_traverse_adapter 分派
// （旧 engine-side traverse_obj 已随 Phase 2 协议转换删除）。

// ---------------- 根枚举 ----
// aio_post 队列的 mark 回调（只置灰；禁分配、禁 VM api——GC 标记期持队列锁）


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

// ---- free_payload 小函数（自 switch case 体逐字抽取；free1 lambda → gc_pf_free 直调） ----
// 监控状态回收：清 vm.mon（vm_destroy 路径；子缓存 Dict 由通用回收负责）
// T_FUNCTION/T_TYPE：upvals/mro 数组内联于对象尾部，不单独释放（gc_free_none）
// 文件对象回收兜底：未显式 close 则关闭（防句柄泄漏）v0.12：sys.stdout/stderr（std=1/2）fp 恒
// nullptr，实流归进程所有——不在此关
// lru_cache 内核：fn/map 挂根 + 槽位数组逐槽 key/val（Dict 条目区同型；free 链槽的 key/val 恒
// VAL_UNDEF——归还即清，无死值可扫）
// memoryview（本次轮）：归还基对象的导出计数，并从活跃 memviews 列表摘除。

// 清扫前：死亡 MemView 归还 owner 的导出计数（内核不认识这种跨对象副作用）。
// T_MEMVIEW 为非移动老年代对象，minor 不会回收它；仅 major 清扫前按 O(memviews_n) 扫描。

// T_PLUGIN（v8）：只标记宿主托管的 type/attrs。插件 C 侧脚本值全部是句柄，
// 句柄表本身是根；不再需要在插件对象上枚举 mark/mark_slots。

// T_NATIVE：user 默认是借用载荷（宿主盒/静态表/小整数），仅当 user_free 非空时才拥有并释放

// ---- weakref ----
// 弱语义本体：referent 不追（trav 缺席即不保活——本类型 traverse 只标 callback）
// 待 drain 的 (cb, referent) 对入队（alloc_fn 手工管理——VM 禁 vector 纪律）返回
// false=扩容拿不到内存、未入队（旧队完好）。

// ===== 弱回调 drain / 协程登记 =====
// drain（gc_check / gc_full 入口）：cb(referent)。
// 使用 mm::RootScope 批量钉住队列项（同 Heap::drain_finalizers），不冻结 GC，避免回调内大量分配 OOM。

// ===== 终结器 drain（GC 状态机之外）=====
// GC 内核（Heap::collect_minor / major_step / collect_full）只把死亡可终结对象入 final_queue_
// （精确根），不执行 on_finalize 用户回调。引擎在收集返回后、phase == Idle 的安全点统一排空，
// 回调可分配/重入 GC；增量 major 活跃期不跑（待收尾后的安全点再排空）。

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

void gc_ensure_registry() {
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
static uint32_t gc_dirty_chunks_dict(const GCObject *o) {
    const Dict *d = (const Dict *)o;
    if (!d->entries || d->entries == d->inline_entries)
        return 0;
    if (d->esize < 512u)
        return 0;
    return (d->esize + 63u) / 64u;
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
        // 终结器入队只发生在回收；若上一次 drain 因异常留下队列（或 major 活跃期延后），
        // 这里补排，避免 has_pending_finalizers() 让每个安全点都进 gc_check 却永不执行。
        // 保持先终结器、后弱回调的既定顺序。
        gc_drain_finalizers_outside_gc(vm);
        gc_drain_weak_callbacks(vm);
    }
    gc_update_thresholds(vm);
}

// ===========================================================================
// 其余 facade
// ===========================================================================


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

// obj_dict.cpp — Dict 紧凑条目、开放寻址索引与字符串键快路径

#include "object_internal.h"
#include <string>

namespace pyl {

// ---------------- Dict：紧凑条目 + 开放寻址索引（保插入序） ----
// DICT_TOMB defined in object_internal.h

// 【哈希备注，2026-11-25】键分两类。
static inline bool key_needs_memo(Value k) {
    if (!v_is_ptr(k))
        return false;
    return (kTypeHashTable.f[v_ptr(k)->tt] & THF_NEEDS_MEMO) != 0;
}
static inline uint64_t *dict_memo(Dict *d) { // nullptr=无备注区
    return d->generic ? (uint64_t *)(d->entries + d->ecap) : nullptr;
}
static inline size_t dict_entries_bytes(uint32_t ecap, bool generic) {
    return (size_t)ecap * (sizeof(Entry) + (generic ? sizeof(uint64_t) : 0));
}

// 整值 double 且 |d| ≥ 2^63：按与 T_BIGINT 完全相同的 2^30 肢字节 FNV 计算（不构造 BigInt）。
// 用于 float/int 同值等价的哈希契约：hash(2.0**100) == hash(2**100)。
static uint32_t hash_int_double_big(double d) {
    uint64_t bits = __builtin_bit_cast(uint64_t, d);
    bool neg = (bits >> 63) != 0;
    uint32_t expo = (uint32_t)((bits >> 52) & 0x7FF);
    uint64_t sig = (bits & ((1ull << 52) - 1)) | (1ull << 52); // 53 位有效数
    uint32_t shift = expo - 1075;                              // 整值且 |d| ≥ 2^63 ⇒ shift ≥ 11；≤ 971
    uint32_t limbs[40] = {0};
    uint64_t rem = sig;
    uint32_t bitpos = shift;
    while (rem) {
        uint32_t off = bitpos % 30;
        uint32_t take = 30 - off;
        uint64_t mask = (1ull << take) - 1;
        limbs[bitpos / 30] |= (uint32_t)((rem & mask) << off);
        rem >>= take;
        bitpos += take;
    }
    uint32_t n = (uint32_t)((shift + 53 + 29) / 30);
    while (n > 0 && limbs[n - 1] == 0)
        n--;
    uint64_t h = 1469598103934665603ull ^ (uint64_t)neg;
    for (uint32_t i = 0; i < n; i++)
        for (int q = 0; q < 4; q++) {
            h ^= (limbs[i] >> (q * 8)) & 0xFF;
            h *= 1099511628211ull;
        }
    return (uint32_t)(h ^ (h >> 32));
}

// 不跑用户代码的那部分哈希（备注键之外的全部类型）。
uint64_t hash_plain(VM &vm, Value v) {
    if (v_is_int(v))
        return mix64((uint64_t)v_int(v));
    if (v == VAL_TRUE)
        return mix64(1);
    if (v == VAL_FALSE)
        return mix64(0);
    if (v == VAL_NONE)
        return mix64(0x9E3779B97F4A7C15ull);
    if (v_is_double(v)) {
        double d = v_dbl(v);
        if (d != d)
            return mix64(0x7FF8ull);
        if (d == 0.0)
            d = 0.0; // -0.0 归一
        // 整值 double 一律按同值 int 哈希：|d|<2^63 → mix64(int64)；|d|≥2^63 → 按 IEEE754 位模式
        // 展开出整数的肢做与 BigInt 键相同的 FNV（不构造 BigInt；审计-11 M7 哈希/相等契约）。
        const double I63 = 9223372036854775808.0; // 2^63
        if (__builtin_isinf(d))
            return mix64(__builtin_bit_cast(uint64_t, d)); // 无对应 BigInt
        if (d == trunc(d)) {
            if (fabs(d) < I63)
                return mix64((uint64_t)(int64_t)d);
            if (d == -I63)
                return mix64((uint64_t)INT64_MIN); // int64 域里唯一的 ±2^63 负值
            return hash_int_double_big(d);
        }
        // 非整值：位模式哈希
        return mix64(__builtin_bit_cast(uint64_t, d) & ~0x8000000000000000ull);
    }
    if (!v_is_ptr(v))
        return mix64(v);
    GCObject *o = v_ptr(v);
    switch (o->tt) {
    case T_STR:
        return str_hash_lazy((Str *)o);
    case T_INT64:
        return mix64((uint64_t)((Int64 *)o)->v);
    case T_BIGINT: { // 肢字节 FNV-1a + 符号（表示域互斥 → 无跨表示一致哈希要求）
        BigInt *b = (BigInt *)o;
        uint64_t h = 1469598103934665603ull ^ (uint64_t)b->neg;
        for (uint32_t i = 0; i < b->len; i++)
            for (int q = 0; q < 4; q++) {
                h ^= (b->limbs[i] >> (q * 8)) & 0xFF;
                h *= 1099511628211ull;
            }
        return (uint32_t)(h ^ (h >> 32));
    }
    case T_RANGE: { // 值 hash（与 tuple 同型 FNV）
        Range *r = (Range *)o;
        uint64_t h = 1469598103934665603ull;
        int64_t xs[3] = {r->start, r->stop, r->step};
        for (int i = 0; i < 3; i++) {
            h ^= mix64((uint64_t)xs[i]);
            h *= 1099511628211ull;
        }
        return (uint32_t)(h ^ (h >> 32));
    }
    case T_BYTES:
        return bytes_hash_lazy((Bytes *)o);
    case T_MEMVIEW:
        return ((MemView *)o)->hash;
    default:
        return mix64(gc_obj_uid(vm, o)); // 函数/原生/模块等：惰性稳定身份号（跨搬迁不变）
    }
}

static inline uint64_t dict_hash_plain_fast(VM &vm, Value k) {
    if (v_is_int(k))
        return mix64((uint64_t)v_int(k));
    if (v_is_ptr(k) && v_ptr(k)->tt == T_STR)
        return (uint64_t)str_hash_lazy((Str *)v_ptr(k));
    return pyl_hash(vm, k); // 非 int/str（含 memoryview 懒哈希/Tuple 等）必须走完整哈希语义
}
// 32 位容量上限：翻倍/`new_ecap*2` 在 >2^30 时回绕成 0 → 死循环（审计-11 M6）。
// 5.4 亿条目（条目块 ≥4GB）实际必先 OOM；此上限只保证回绕不可达。
static constexpr uint32_t DICT_MAX_ECAP = 0x20000000u;

// 扩容/压缩：重建条目块与索引表。不跑用户代码（见哈希备注注）；新块建好才释放旧块——分配失败抛错时字典原样
static inline bool dict_entries_inline(const Dict *d) { return d->entries == d->inline_entries; }
static inline bool dict_index_inline(const Dict *d) { return d->index == d->inline_index; }
static inline uint32_t dict_grow_cap(const Dict *d) {
    return (d->elive * 2 >= d->ecap) ? (d->ecap * 2) : d->ecap;
}
// 空 dict 首次写入：直接挂对象内联缓冲（无堆分配、无 GC 记账），与 dict_rehash(INLINE_ECAP) 等价
static inline void dict_init_inline(Dict *d) {
    d->entries = d->inline_entries;
    d->ecap = DICT_INLINE_ECAP;
    d->esize = 0;
    d->elive = 0;
    d->dead = 0;
    d->head = 0;
    d->index = d->inline_index;
    d->icap = DICT_INLINE_ICAP;
    memset(d->inline_index, 0, sizeof(d->inline_index));
    d->gen++;
}
static void dict_rehash(VM &vm, Dict *d, uint32_t new_ecap) {
    if (new_ecap > DICT_MAX_ECAP)
        pyl_error(vm, EXC_MEMORY, "dict too large");
    if (d->elive >= DICT_MAX_ECAP)
        pyl_error(vm, EXC_MEMORY, "dict too large");
    // 容量只需覆盖存活条目（压实后 esize=elive）；按 esize 判会因尾部存活墓碑而多余翻倍
    while (new_ecap <= d->elive) {
        if (new_ecap >= DICT_MAX_ECAP / 2) {
            new_ecap = DICT_MAX_ECAP;
            break;
        }
        new_ecap *= 2;
    }
    Entry *oe = d->entries;
    const uint32_t old_ecap = d->ecap;
    const uint32_t old_icap = d->icap;
    uint32_t *oi = d->index;
    const bool old_e_inline = oe && oe == d->inline_entries;
    const bool old_i_inline = oi && oi == d->inline_index;
    uint64_t *om = dict_memo(d);
    uint32_t nicap = 8;
    // uint64 比较：避免 new_ecap*2 在 uint32 域回绕（H15）
    const uint64_t nicap_need = (uint64_t)new_ecap * 2;
    while ((uint64_t)nicap < nicap_need)
        nicap <<= 1;
    const size_t ne_bytes = dict_entries_bytes(new_ecap, d->generic != 0);
    const bool new_inline = !d->generic && new_ecap <= DICT_INLINE_ECAP && nicap <= DICT_INLINE_ICAP;
    const size_t ni_bytes = new_inline ? ((size_t)nicap * sizeof(uint32_t)) : dict_index_bytes(nicap);
    Entry *ne = nullptr;
    uint32_t *ni = nullptr;
    if (new_inline) {
        ne = d->inline_entries;
        ni = d->inline_index;
    } else {
        ne = (Entry *)gc_block_alloc(vm, ne_bytes);
        ni = (uint32_t *)gc_block_alloc(vm, ni_bytes);
        if (!ne || !ni) {
            gc_block_free(vm, ne, ne_bytes);
            gc_block_free(vm, ni, ni_bytes);
            ne = nullptr;          // R12：规范 §8 释放后置空
            ni = nullptr;          // R12
            vm.gc.oom_pending = 1; // 下一个安全点补一次全量回收（同 pyl_realloc_checked）
            pyl_throw_oom(vm, ne_bytes);
        }
    }
    uint64_t *nm = d->generic ? (uint64_t *)(ne + new_ecap) : nullptr;
    memset(ni, 0, (size_t)nicap * sizeof(uint32_t));
    uint8_t *nctrl = (!new_inline && nicap >= 16) ? reinterpret_cast<uint8_t *>(ni + nicap) : nullptr;
    if (nctrl)
        memset(nctrl, DICT_CTRL_EMPTY, (size_t)nicap + 16);
    uint32_t n = 0;
    uint64_t kb = 0;
    for (uint32_t i = 0; i < d->esize; i++) {
        Entry ent = oe ? oe[i] : Entry{VAL_UNDEF, VAL_UNDEF};
        if (ent.k == VAL_UNDEF)
            continue;
        ne[n] = ent;
        uint64_t h = key_needs_memo(ent.k) ? (om ? om[i] : 0) : hash_plain(vm, ent.k);
        kb |= dict_key_bloom_bit((uint32_t)h);
        if (nm)
            nm[n] = h;
        uint32_t j = (uint32_t)h & (nicap - 1);
        while (ni[j])
            j = (j + 1) & (nicap - 1);
        ni[j] = n + 1;
        dict_ctrl_set(nctrl, nicap, j, dict_h2((uint32_t)h));
        n++;
    }
    const size_t old_e_b = (oe && !old_e_inline) ? dict_entries_bytes(old_ecap, d->generic != 0) : 0;
    const size_t old_i_b = (oi && !old_i_inline) ? dict_index_bytes(old_icap) : 0;
    const size_t old_b = old_e_b + old_i_b;
    if (oe && !old_e_inline && oe != ne)
        gc_block_free(vm, oe, old_e_b);
    if (oi && !old_i_inline && oi != ni)
        gc_block_free(vm, oi, old_i_b);
    oe = nullptr; // R12：释放后置空（om 是同一块里的备注区，一并作废）
    om = nullptr;
    d->entries = ne;
    d->ecap = new_ecap;
    d->esize = n;
    d->elive = n;
    d->index = ni;
    d->icap = nicap;
    d->dead = 0;
    d->head = 0; // 条目已压实：[0, esize) 全存活
    d->key_bloom = kb;
    d->gen++;
    // Rehash 重排条目索引：既有幼年子对象可能换块，脏块位图整体失效 → 整容器标脏。
    if (vm.gc.heap && (d->h.marked & GC_OLD))
        vm.gc.heap->write_barrier_holder((GCObject *)d);
    gc_payload_sub(vm, old_b);
    gc_payload_add(vm, new_inline ? 0 : (ne_bytes + ni_bytes));
}

// 预置容量（P0-4：dict/set 字面量已知元素数）：一次分配 entries+index，后续插入不再触发 rehash。
// n 只做上界提示；实际容量按倍增对齐。不跑用户代码（空表/既有条目哈希要么走备注区要么纯哈希）。
// non-reentrant: 仅表扩容/rehash 分配，无用户代码/GC 点。
void dict_reserve(VM &vm, Handle<Dict> hd, uint32_t n) {
    Dict *d = (Dict *)v_ptr(hd.value());
    if (n <= d->ecap)
        return;
    if (n > DICT_MAX_ECAP)
        pyl_error(vm, EXC_MEMORY, "dict too large");
    uint32_t cap = d->ecap ? d->ecap : DICT_INLINE_ECAP;
    while (cap < n && cap < DICT_MAX_ECAP)
        cap *= 2;
    if (cap < n)
        cap = n;
    dict_rehash(vm, d, cap);
}

// non-reentrant: 仅释放/清空表存储，无用户代码/GC 点。
void dict_clear(VM &vm, Handle<Dict> hd) {
    Dict *d = (Dict *)v_ptr(hd.value());
    const bool e_inline = d->entries && dict_entries_inline(d);
    const bool i_inline = d->index && dict_index_inline(d);
    const size_t eb = (d->entries && !e_inline) ? dict_entries_bytes(d->ecap, d->generic != 0) : 0;
    const size_t ib = (d->index && !i_inline) ? dict_index_bytes(d->icap) : 0;
    gc_payload_sub(vm, eb + ib);
    if (d->entries && !e_inline)
        gc_block_free(vm, d->entries, eb);
    d->entries = nullptr; // R12：释放后置空
    if (d->index && !i_inline)
        gc_block_free(vm, d->index, ib);
    d->index = nullptr;
    d->ecap = d->esize = d->elive = d->icap = d->dead = 0;
    d->head = 0;
    d->generic = 0;
    d->key_bloom = 0;
    d->gen++;     // 结构变化：进行中的迭代器失效
    d->version++; // 内容变化：内联缓存失效
}

// 下标删时定位索引槽。
constexpr uint32_t DICT_TOMB_SCAN_ICAP = 128;
static bool dict_tomb_slot(VM &vm, Dict *d, uint32_t ei) {
    if (d->icap <= DICT_TOMB_SCAN_ICAP) {
        for (uint32_t j = 0; j < d->icap; j++)
            if (d->index[j] == ei + 1) {
                d->index[j] = DICT_TOMB;
                dict_ctrl_set(dict_ctrl(d), d->icap, j, DICT_CTRL_DELETED);
                return true;
            }
        return false;
    }
    Value k = d->entries[ei].k;
    uint64_t h = (d->generic && key_needs_memo(k)) ? dict_memo(d)[ei] : hash_plain(vm, k);
    const uint32_t mask = d->icap - 1;
    uint32_t j = (uint32_t)h & mask;
    for (uint32_t n = 0; n < d->icap; n++) {
        uint32_t s = d->index[j];
        if (s == ei + 1) {
            d->index[j] = DICT_TOMB;
            dict_ctrl_set(dict_ctrl(d), d->icap, j, DICT_CTRL_DELETED);
            return true;
        }
        if (!s)
            break;
        j = (j + 1) & mask;
    }
    for (j = 0; j < d->icap; j++) // 兜底：全表找指向本条目的索引槽
        if (d->index[j] == ei + 1) {
            d->index[j] = DICT_TOMB;
            dict_ctrl_set(dict_ctrl(d), d->icap, j, DICT_CTRL_DELETED);
            return true;
        }
    return false;
}

static inline void dict_trim_tail(Dict *d) {
    while (d->esize > d->head && d->entries[d->esize - 1].k == VAL_UNDEF)
        d->esize--;
}

// 删除后的整理（dict_del / dict_del_at / dict_del_str 三处删除点共用；ei=刚删的条目下标）。
static inline void dict_after_delete(VM &vm, Dict *d, uint32_t ei) {
    if (ei == d->head)
        while (d->head < d->esize && d->entries[d->head].k == VAL_UNDEF)
            d->head++;
    dict_trim_tail(d);
    // 删除只产生墓碑；elive+dead 不变，不会破坏探测表负载不变式。全删空时直接原地复位，
    // 免去整表 rehash 分配与后续重插墓碑。
    if (d->elive == 0 && d->dead > 0) {
        d->esize = 0;
        d->head = 0;
        d->dead = 0;
        d->key_bloom = 0;
        if (d->index && d->icap) {
            memset(d->index, 0, (size_t)d->icap * sizeof(uint32_t));
            if (uint8_t *ctrl = dict_ctrl(d))
                memset(ctrl, DICT_CTRL_EMPTY, (size_t)d->icap + 16);
        }
        return;
    }
}

// 插入前的墓碑守护（dict_set / dict_set_str）：同一不变式 elive+dead ≤ icap/2 的另一半。
static inline void dict_guard_tombs(VM &vm, Dict *d) {
    if (d->dead && d->elive + d->dead >= d->icap / 2)
        dict_rehash(vm, d, d->ecap);
}

// 按条目下标删除。dict.pop / set.pop 原先"先 dict_get 定位、再 dict_del 重新查找"
// non-reentrant: 直接读写字典槽位，无用户代码/GC 点。
void dict_del_at(VM &vm, Handle<Dict> hd, uint32_t ei) {
    Dict *dp = (Dict *)v_ptr(hd.value());
    if (ei >= dp->esize || dp->entries[ei].k == VAL_UNDEF)
        return;
    dict_tomb_slot(vm, dp, ei);
    dp->entries[ei].k = VAL_UNDEF; // 死槽（迭代时跳过；rehash 时压缩）
    dp->elive--;
    dp->dead++;
    dp->gen++;
    dp->version++;
    dict_after_delete(vm, dp, ei);
}

// 条目块转成带备注区的布局（既有序量都不是备注键——它们的备注位留 0 不读）。只在分配成功后才改动 d：失败抛错时字典原样
static void dict_make_generic(VM &vm, Dict *d) {
    size_t ne_bytes = dict_entries_bytes(d->ecap, true);
    bool e_inline = d->entries && dict_entries_inline(d);
    size_t oe_bytes = (d->entries && !e_inline) ? dict_entries_bytes(d->ecap, false) : 0;
    Entry *ne = (Entry *)gc_block_alloc_checked(vm, ne_bytes);
    if (d->entries && d->esize)
        memcpy(ne, d->entries, (size_t)d->esize * sizeof(Entry));
    if (d->entries && !e_inline)
        gc_block_free(vm, d->entries, oe_bytes);
    d->entries = ne;
    d->generic = 1;
    gc_payload_sub(vm, oe_bytes);
    gc_payload_add(vm, ne_bytes); // 内联→外置时计全块；外置→外置时净增备注区
}

// 【审计 P1 2026-11-22·重入防御】pyl_eq 可跑用户 __eq__
bool dict_get_slow(VM &vm, Handle<Dict> hd, Value k, Value *out) {
    Dict *d = nullptr;
    RootScope rs(vm);
    auto sd = rs.slot(hd.value());
    auto sk = rs.slot(k);
    auto D = [&]() -> Dict * { return (Dict *)v_ptr(rs.get(sd)); };
    auto K = [&]() { return rs.get(sk); };
    d = D();
    if (d->elive == 0)
        return false;
    uint64_t h = pyl_hash(vm, K());
    uint32_t tries = 0;
    Value ek = VAL_NONE;
    Root<Value> lpek(RootLocalTag{}, vm, ek); // 循环复用探针键根（跨 pyl_eq 重入更新）

restart:
    if (++tries > 64)
        pyl_error(vm, EXC_RUNTIME, "dictionary mutated during lookup");
    d = D();
    k = K();
    if (d->elive == 0)
        return false;             // 键的 __hash__ / 探测中的 __eq__ 把表清空了（dict_clear 释放索引表）
    const uint64_t gen0 = d->gen; // 探测期间结构是否被 __eq__ 改动（64 位不截断）
    uint32_t j = (uint32_t)h & (d->icap - 1);
    while (d->index[j]) { // pyl_eq 可重入并搬迁：每轮后重取 d/k
        if (d->index[j] != DICT_TOMB) {
            uint32_t ei = d->index[j] - 1;
            ek = d->entries[ei].k;
            if (ek != VAL_UNDEF) {
                // 先判同一 Value（identity）：NaN 等自不相等键靠同一对象命中（CPython dict 同型；
                // 审计-11 M7）。pyl_eq 仍可在 identity 为假时重入。
                if (ek == K() || pyl_eq(vm, ek, K())) {
                    d = D();
                    // 先校验 d->gen == gen0（与 d->index 非空）：__eq__ 调 d.clear 返回 True 时 index 已置空
                    if (d->gen == gen0 && d->index && j < d->icap && d->index[j] == ei + 1 && d->entries[ei].k == ek) {
                        *out = d->entries[ei].v;
                        return true;
                    }
                    goto restart; // __eq__ 再入改了结构——按现态重探
                }
            }
        }
        // pyl_eq 返回 false 也可能改了结构（rehash 换了 index 数组 / 容量变了）
        d = D();
        k = K();
        if (d->gen != gen0)
            goto restart;
        j = (j + 1) & (d->icap - 1);
    }
    return false;
}
// 查找即插入。set.add 原形是 dict_get + dict_set：对同一个键算两遍pyl_hash、探两遍索引表（对象键的 __hash__
// 还得现查类型槽）。
bool dict_add_if_absent_slow(VM &vm, Handle<Dict> hd, Value k, Value v) {
    Dict *d = nullptr;
    RootScope rs(vm);
    auto sd = rs.slot(hd.value());
    auto sk = rs.slot(k);
    auto sv = rs.slot(v);
    auto D = [&]() -> Dict * { return (Dict *)v_ptr(rs.get(sd)); };
    auto K = [&]() { return rs.get(sk); };
    auto V = [&]() { return rs.get(sv); };
    d = D();
    if (d->ecap == 0)
        dict_rehash(vm, d, DICT_INLINE_ECAP);
    uint64_t h = pyl_hash(vm, K());
    uint32_t tries = 0;
    Value ek = VAL_NONE;
    Root<Value> lpek(RootLocalTag{}, vm, ek); // 循环复用探针键根（跨 pyl_eq 重入更新）

restart:
    // 重探计数（同 dict_set）：__eq__ 每次调用都改表时重探无法收敛——上限处报错
    if (++tries > 64)
        pyl_error(vm, EXC_RUNTIME, "dictionary mutated during lookup");
    d = D();
    k = K();
    v = V();
    if (d->icap == 0)
        dict_rehash(vm, d, DICT_INLINE_ECAP); // 键的 __hash__ / 探测中的 __eq__ 把表清空了：重建
    dict_guard_tombs(vm, d);                  // 非空槽将达半表先压缩（墓碑不变式的插入半边）
    const uint64_t gen0 = d->gen;             // 探测期间结构是否被 __eq__ 改动（64 位不截断）
    uint32_t j = (uint32_t)h & (d->icap - 1);
    while (d->index[j]) { // pyl_eq 可重入并搬迁
        if (d->index[j] != DICT_TOMB) {
            uint32_t ei = d->index[j] - 1;
            ek = d->entries[ei].k;
            if (ek != VAL_UNDEF) {
                if (ek == K() || pyl_eq(vm, ek, K())) {
                    d = D();
                    if (d->gen == gen0 && d->index && j < d->icap && d->index[j] == ei + 1 && d->entries[ei].k == ek)
                        return false; // 已存在（值不动）
                    goto restart;     // __eq__ 再入改了结构——按现态重探
                }
            }
        }
        d = D();
        k = K();
        v = V();
        if (d->gen != gen0)
            goto restart;
        j = (j + 1) & (d->icap - 1);
    }
    d = D();
    k = K();
    v = V();
    if (d->esize == d->ecap) {
        dict_rehash(vm, d, dict_grow_cap(d));
        j = (uint32_t)h & (d->icap - 1);
        while (d->index[j])
            j = (j + 1) & (d->icap - 1);
    }
    // 备注键首次入表：条目块转成带备注区的布局（失败抛错时 d 未动）
    if (key_needs_memo(k) && !d->generic)
        dict_make_generic(vm, d);
    d->entries[d->esize] = {k, v};
    if (d->generic)
        dict_memo(d)[d->esize] = h; // 备注键：记下入表时的哈希（非备注键的位不读）
    d->index[j] = d->esize + 1;
    dict_ctrl_set(dict_ctrl(d), d->icap, j, dict_h2((uint32_t)h));
    d->esize++;
    d->elive++;
    d->key_bloom |= dict_key_bloom_bit((uint32_t)h);
    d->gen++; // 新键 = 尺寸变化：进行中的迭代器失效（Python RuntimeError 语义）
    d->version++;
    { // 新条目下标 → 脏块号（dict 按条目下标分块，同 gc_dirty_chunks_dict；esize 已 ++）
        const uint32_t chunk = (d->esize - 1u) >> 6;
        gc_barrier_chunk(vm, (GCObject *)d, chunk, k);
        gc_barrier_chunk(vm, (GCObject *)d, chunk, v);
    }
    return true;
}
void dict_set_slow(VM &vm, Handle<Dict> hd, Value k, Value v) {
    // v8 搬迁：d/k/v 都能在 pyl_hash/pyl_eq 里被搬走。RootScope 槽是唯一真相，
    // 每次回调后从槽重新取址；本函数返回后调用方也必须重取（见 dict_set 调用点纪律）。
    Dict *d = nullptr;
    RootScope rs(vm);
    auto sd = rs.slot(hd.value());
    auto sk = rs.slot(k);
    auto sv = rs.slot(v);
    auto D = [&]() -> Dict * { return (Dict *)v_ptr(rs.get(sd)); };
    auto K = [&]() { return rs.get(sk); };
    auto V = [&]() { return rs.get(sv); };
    d = D();
    if (d->ecap == 0)
        dict_rehash(vm, d, DICT_INLINE_ECAP);
    uint64_t h = pyl_hash(vm, K());
    uint32_t tries = 0;
    Value ek = VAL_NONE;
    Root<Value> lpek(RootLocalTag{}, vm, ek); // 循环复用探针键根（跨 pyl_eq 重入更新）

restart:
    if (++tries > 64)
        pyl_error(vm, EXC_RUNTIME, "dictionary mutated during lookup");
    d = D();
    k = K();
    v = V();
    if (d->icap == 0)
        dict_rehash(vm, d, DICT_INLINE_ECAP); // 键的 __hash__ / 探测中的 __eq__ 把表清空了：重建（空的）索引表
    dict_guard_tombs(vm, d);                  // 非空槽将达半表先压缩（墓碑不变式的插入半边，见其头注）
    const uint64_t gen0 = d->gen;             // 探测期间结构是否被 __eq__ 改动（64 位不截断）
    uint32_t j = (uint32_t)h & (d->icap - 1);
    while (d->index[j]) { // pyl_eq 可重入并搬迁：每轮后重取 d/k/v
        if (d->index[j] != DICT_TOMB) {
            uint32_t ei = d->index[j] - 1;
            ek = d->entries[ei].k;
            if (ek != VAL_UNDEF) {
                if (ek == K() || pyl_eq(vm, ek, K())) {
                    d = D();
                    k = K();
                    v = V();
                    if (d->gen == gen0 && d->index && j < d->icap && d->index[j] == ei + 1 && d->entries[ei].k == ek) {
                        d->entries[ei].v = v;
                        d->version++;                                    // 内容变更：IC 失效
                        gc_barrier_chunk(vm, (GCObject *)d, ei >> 6, v); // 仅标该条目所在脏块
                        return;
                    }
                    goto restart; // __eq__ 再入改了结构——重探（未命中则走下方插入，语义正确）
                }
            }
        }
        // pyl_eq 返回 false 也可能改了结构（rehash 换了 index 数组 / 容量变了）
        d = D();
        k = K();
        v = V();
        if (d->gen != gen0)
            goto restart;
        j = (j + 1) & (d->icap - 1);
    }
    d = D();
    k = K();
    v = V();
    if (d->esize == d->ecap) {
        dict_rehash(vm, d, dict_grow_cap(d));
        j = (uint32_t)h & (d->icap - 1);
        while (d->index[j])
            j = (j + 1) & (d->icap - 1);
    }
    // 备注键首次入表：条目块转成带备注区的布局（失败抛错时 d 未动）
    if (key_needs_memo(k) && !d->generic)
        dict_make_generic(vm, d);
    d->entries[d->esize] = {k, v};
    if (d->generic)
        dict_memo(d)[d->esize] = h; // 备注键：记下入表时的哈希（非备注键的位不读）
    d->index[j] = d->esize + 1;
    dict_ctrl_set(dict_ctrl(d), d->icap, j, dict_h2((uint32_t)h));
    d->esize++;
    d->elive++;
    d->key_bloom |= dict_key_bloom_bit((uint32_t)h);
    d->gen++; // 新键 = 尺寸变化：进行中的迭代器失效（Python RuntimeError 语义）
    d->version++;
    { // 新条目下标 → 脏块号（dict 按条目下标分块，同 gc_dirty_chunks_dict；esize 已 ++）
        const uint32_t chunk = (d->esize - 1u) >> 6;
        gc_barrier_chunk(vm, (GCObject *)d, chunk, k);
        gc_barrier_chunk(vm, (GCObject *)d, chunk, v);
    }
}
// entries 下标定位。
int32_t dict_find_index_slow(VM &vm, Handle<Dict> hd, Value k) {
    Dict *d = nullptr;
    RootScope rs(vm);
    auto sd = rs.slot(hd.value());
    auto sk = rs.slot(k);
    auto D = [&]() -> Dict * { return (Dict *)v_ptr(rs.get(sd)); };
    auto K = [&]() { return rs.get(sk); };
    d = D();
    if (d->elive == 0)
        return -1;
    uint64_t h = pyl_hash(vm, K());
    uint32_t tries = 0;
    Value ek = VAL_NONE;
    Root<Value> lpek(RootLocalTag{}, vm, ek); // 循环复用探针键根（跨 pyl_eq 重入更新）

restart:
    if (++tries > 64)
        pyl_error(vm, EXC_RUNTIME, "dictionary mutated during lookup");
    d = D();
    k = K();
    if (d->elive == 0)
        return -1;                // 键的 __hash__ / 探测中的 __eq__ 把表清空了
    const uint64_t gen0 = d->gen; // 探测期间结构是否被 __eq__ 改动（64 位不截断）
    uint32_t j = (uint32_t)h & (d->icap - 1);
    while (d->index[j]) { // pyl_eq 可重入并搬迁
        if (d->index[j] != DICT_TOMB) {
            uint32_t ei = d->index[j] - 1;
            ek = d->entries[ei].k;
            if (ek != VAL_UNDEF) {
                if (ek == K() || pyl_eq(vm, ek, K())) {
                    d = D();
                    if (d->gen == gen0 && d->index && j < d->icap && d->index[j] == ei + 1 && d->entries[ei].k == ek)
                        return (int32_t)ei;
                    goto restart;
                }
            }
        }
        d = D();
        k = K();
        if (d->gen != gen0)
            goto restart;
        j = (j + 1) & (d->icap - 1);
    }
    return -1;
}

bool dict_del_slow(VM &vm, Handle<Dict> hd, Value k) {
    Dict *d = nullptr;
    RootScope rs(vm);
    auto sd = rs.slot(hd.value());
    auto sk = rs.slot(k);
    auto D = [&]() -> Dict * { return (Dict *)v_ptr(rs.get(sd)); };
    auto K = [&]() { return rs.get(sk); };
    d = D();
    if (d->elive == 0)
        return false;
    uint64_t h = pyl_hash(vm, K());
    uint32_t tries = 0;
    Value ek = VAL_NONE;
    Root<Value> lpek(RootLocalTag{}, vm, ek); // 循环复用探针键根（跨 pyl_eq 重入更新）

restart:
    if (++tries > 64)
        pyl_error(vm, EXC_RUNTIME, "dictionary mutated during lookup");
    d = D();
    k = K();
    if (d->elive == 0)
        return false;             // 键的 __hash__ / 探测中的 __eq__ 把表清空了
    const uint64_t gen0 = d->gen; // 探测期间结构是否被 __eq__ 改动（64 位不截断）
    uint32_t j = (uint32_t)h & (d->icap - 1);
    while (d->index[j]) { // pyl_eq 可重入并搬迁
        if (d->index[j] != DICT_TOMB) {
            uint32_t ei = d->index[j] - 1;
            ek = d->entries[ei].k;
            if (ek != VAL_UNDEF) {
                if (ek == K() || pyl_eq(vm, ek, K())) {
                    d = D();
                    if (!(d->gen == gen0 && d->index && j < d->icap && d->index[j] == ei + 1 && d->entries[ei].k == ek))
                        goto restart;
                    d->entries[ei].k = VAL_UNDEF; // 死槽（迭代时跳过；rehash 时压缩）
                    d->index[j] = DICT_TOMB;
                    dict_ctrl_set(dict_ctrl(d), d->icap, j, DICT_CTRL_DELETED);
                    d->elive--;
                    d->dead++;
                    d->gen++;
                    d->version++;
                    dict_after_delete(vm, d, ei);
                    return true;
                }
            }
        }
        d = D();
        k = K();
        if (d->gen != gen0)
            goto restart;
        j = (j + 1) & (d->icap - 1);
    }
    return false;
}

// ---- 非重入键快路径（P1-1） ----
// 适用条件：dict 从未收过备注键（!generic：条目键全是 hash_plain / pyl_eq 不跑用户代码的类型），
// 且查询键本身也非重入（排除 instance/tuple/set/decimal/slice/plugin）。
// 无重入门控后探测期间 d 与条目块不可能被搬移/改动：去掉 RootScope/pin/gen/restart 开销。
static inline bool dict_key_plain(Value k) {
    if (!v_is_ptr(k))
        return true;
    return (kTypeHashTable.f[v_ptr(k)->tt] & THF_NON_PLAIN) == 0;
}

// non-reentrant: 仅调用方保证 plain 键/非 generic 表的纯哈希探测，无用户代码/GC 点。
static bool dict_get_plain(VM &vm, Handle<Dict> hd, Value k, Value *out, bool *applied) {
    Dict *d = (Dict *)v_ptr(hd.value());
    if (d->elive == 0 || d->icap == 0) {
        *applied = true;
        return false;
    }
    uint64_t h = pyl_hash(vm, k); // 可抛 TypeError（不可哈希），与慢路径同口径
    uint32_t mask = d->icap - 1, j = (uint32_t)h & mask;
    for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
        uint32_t s = d->index[j];
        if (!s) {
            *applied = true;
            return false;
        }
        if (s == DICT_TOMB)
            continue;
        uint32_t ei = s - 1;
        Value ek = d->entries[ei].k;
        if (ek == VAL_UNDEF)
            continue;
        if (!dict_key_plain(ek)) {
            *applied = false;
            return false;
        }
        if (ek == k || pyl_eq(vm, ek, k)) {
            *out = d->entries[ei].v;
            *applied = true;
            return true;
        }
    }
    *applied = true;
    return false;
}

// 插入或覆盖；overwrite=false 时命中不动值（dict_add_if_absent 语义）。返回 true=新插入。
// out_val：命中/插入后的实际值（供 setdefault 单次探测用）。
// non-reentrant: 仅 plain 键/非 generic 表的纯哈希写入，无用户代码/GC 点。
static bool dict_upsert_plain(VM &vm, Handle<Dict> hd, Value k, Value v, bool overwrite, bool *applied,
                              Value *out_val = nullptr) {
    Dict *d = (Dict *)v_ptr(hd.value());
    if (d->ecap == 0) {
        if (!d->generic)
            dict_init_inline(d);
        else
            dict_rehash(vm, d, DICT_INLINE_ECAP);
    }
    dict_guard_tombs(vm, d);
    uint64_t h = dict_hash_plain_fast(vm, k);
    uint32_t mask = d->icap - 1, j = (uint32_t)h & mask;
    uint32_t first_tomb = 0xFFFFFFFFu;
    for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
        uint32_t s = d->index[j];
        if (!s)
            break;
        if (s == DICT_TOMB) {
            if (first_tomb == 0xFFFFFFFFu)
                first_tomb = j;
            continue;
        }
        uint32_t ei = s - 1;
        Value ek = d->entries[ei].k;
        if (ek == VAL_UNDEF)
            continue;
        if (!dict_key_plain(ek)) {
            *applied = false;
            return false;
        }
        if (ek == k || pyl_eq(vm, ek, k)) {
            Value cur = d->entries[ei].v;
            if (overwrite) {
                d->entries[ei].v = v;
                d->version++;
                gc_barrier_chunk(vm, (GCObject *)d, ei >> 6, v); // 仅标该条目所在脏块
                cur = v;
            }
            if (out_val)
                *out_val = cur;
            *applied = true;
            return false;
        }
    }
    if (d->esize == d->ecap) {
        dict_rehash(vm, d, dict_grow_cap(d));
        mask = d->icap - 1;
        j = (uint32_t)h & mask;
        first_tomb = 0xFFFFFFFFu;
        while (d->index[j])
            j = (j + 1) & mask;
    }
    uint32_t ins_j = first_tomb != 0xFFFFFFFFu ? first_tomb : j;
    if (first_tomb != 0xFFFFFFFFu && d->dead)
        d->dead--;
    d->entries[d->esize] = {k, v};
    d->index[ins_j] = d->esize + 1;
    dict_ctrl_set(dict_ctrl(d), d->icap, ins_j, dict_h2((uint32_t)h));
    d->esize++;
    d->elive++;
    d->key_bloom |= dict_key_bloom_bit((uint32_t)h);
    d->gen++;
    d->version++;
    { // 新条目下标 → 脏块号（dict 按条目下标分块，同 gc_dirty_chunks_dict；esize 已 ++）
        const uint32_t chunk = (d->esize - 1u) >> 6;
        gc_barrier_chunk(vm, (GCObject *)d, chunk, k);
        gc_barrier_chunk(vm, (GCObject *)d, chunk, v);
    }
    if (out_val)
        *out_val = v;
    *applied = true;
    return true;
}

// non-reentrant: 仅 plain 键/非 generic 表的纯哈希探测，无用户代码/GC 点。
static int32_t dict_find_index_plain(VM &vm, Handle<Dict> hd, Value k, bool *applied) {
    Dict *d = (Dict *)v_ptr(hd.value());
    if (d->elive == 0 || d->icap == 0) {
        *applied = true;
        return -1;
    }
    uint64_t h = pyl_hash(vm, k);
    uint32_t mask = d->icap - 1, j = (uint32_t)h & mask;
    for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
        uint32_t s = d->index[j];
        if (!s) {
            *applied = true;
            return -1;
        }
        if (s == DICT_TOMB)
            continue;
        uint32_t ei = s - 1;
        Value ek = d->entries[ei].k;
        if (ek == VAL_UNDEF)
            continue;
        if (!dict_key_plain(ek)) {
            *applied = false;
            return -1;
        }
        if (ek == k || pyl_eq(vm, ek, k)) {
            *applied = true;
            return (int32_t)ei;
        }
    }
    *applied = true;
    return -1;
}

// non-reentrant: 仅 plain 键/非 generic 表的纯哈希删除，无用户代码/GC 点。
static bool dict_del_plain(VM &vm, Handle<Dict> hd, Value k, bool *applied) {
    Dict *d = (Dict *)v_ptr(hd.value());
    if (d->elive == 0 || d->icap == 0) {
        *applied = true;
        return false;
    }
    uint64_t h = pyl_hash(vm, k);
    uint32_t mask = d->icap - 1, j = (uint32_t)h & mask;
    for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
        uint32_t s = d->index[j];
        if (!s) {
            *applied = true;
            return false;
        }
        if (s == DICT_TOMB)
            continue;
        uint32_t ei = s - 1;
        Value ek = d->entries[ei].k;
        if (ek == VAL_UNDEF)
            continue;
        if (!dict_key_plain(ek)) {
            *applied = false;
            return false;
        }
        if (ek == k || pyl_eq(vm, ek, k)) {
            d->entries[ei].k = VAL_UNDEF;
            d->index[j] = DICT_TOMB;
            dict_ctrl_set(dict_ctrl(d), d->icap, j, DICT_CTRL_DELETED);
            d->elive--;
            d->dead++;
            d->gen++;
            d->version++;
            dict_after_delete(vm, d, ei);
            *applied = true;
            return true;
        }
    }
    *applied = true;
    return false;
}

static inline int dict_fast_key_kind(Value k) {
    if (v_is_int(k))
        return 1;
    if (v_is_ptr(k) && v_ptr(k)->tt == T_STR)
        return 2;
    return 0;
}
static inline uint64_t dict_fast_hash(int kind, Value k) {
    return kind == 1 ? mix64((uint64_t)v_int(k)) : (uint64_t)str_hash_lazy((Str *)v_ptr(k));
}
static inline bool dict_fast_eq(int kind, Value a, Value b) {
    if (a == b)
        return true;
    if (kind == 1)
        return v_is_int(a) && v_is_int(b) && v_int(a) == v_int(b);
    return v_is_ptr(a) && v_ptr(a)->tt == T_STR && v_is_ptr(b) && v_ptr(b)->tt == T_STR &&
           str_eq((Str *)v_ptr(a), (Str *)v_ptr(b));
}
// 只读快速探测：非 generic 表 + int48/str 键，所有命中键同型；命中返回 true。
// 未命中返回 false（调用方走原路径保留 KeyError/监控/__eq__ 语义）；探测环遇异型键也返回 false 走慢路径。
bool dict_try_get_fast(Dict *d, Value k, Value *out, uint32_t *ei_out) {
    if (!d || d->generic || d->elive == 0 || d->icap == 0 || !d->index || !d->entries)
        return false;
    int kind = dict_fast_key_kind(k);
    if (!kind)
        return false;
    uint64_t h = dict_fast_hash(kind, k);
    uint32_t mask = d->icap - 1;
    if (uint8_t *ctrl = dict_ctrl(d)) {
        uint8_t tag = dict_h2((uint32_t)h);
        uint32_t pos = (uint32_t)h & mask;
        for (uint32_t g = 0; g < d->icap; g += 16, pos = (pos + 16) & mask) {
            uint16_t matches = ::pyl::simd::swiss_match_tag_inline(ctrl + pos, tag);
            while (matches) {
                uint32_t bit = (uint32_t)__builtin_ctz(matches);
                uint32_t j = (pos + bit) & mask;
                uint32_t s = d->index[j];
                if (s && s != DICT_TOMB) {
                    if (s - 1u >= d->esize)
                        return false;
                    uint32_t ei = s - 1u;
                    Value ek = d->entries[ei].k;
                    if (ek != VAL_UNDEF) {
                        if (kind == 1 ? !v_is_int(ek) : !(v_is_ptr(ek) && v_ptr(ek)->tt == T_STR))
                            return false;
                        if (dict_fast_eq(kind, ek, k)) {
                            *out = d->entries[ei].v;
                            if (ei_out)
                                *ei_out = ei;
                            return true;
                        }
                    }
                }
                matches &= matches - 1u;
            }
            if (::pyl::simd::swiss_match_empty_inline(ctrl + pos))
                return false;
        }
        return false;
    }
    uint32_t j = (uint32_t)h & mask;
    for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
        uint32_t s = d->index[j];
        if (!s)
            return false;
        if (s == DICT_TOMB)
            continue;
        if (s - 1u >= d->esize)
            return false;
        uint32_t ei = s - 1u;
        Value ek = d->entries[ei].k;
        if (ek == VAL_UNDEF)
            continue;
        if (kind == 1 ? !v_is_int(ek) : !(v_is_ptr(ek) && v_ptr(ek)->tt == T_STR))
            return false; // 异型键（bool/float/int64 等数值等价）交回通用路径
        if (dict_fast_eq(kind, ek, k)) {
            *out = d->entries[ei].v;
            if (ei_out)
                *ei_out = ei;
            return true;
        }
    }
    return false;
}
// 集合/成员存在性快路径（int48/str 键、非 generic、同型键）：1=已判定（*found），0=回落通用路径。
bool dict_try_has_fast(Dict *d, Value k, bool *found) {
    *found = false;
    if (!d || d->generic)
        return false;
    int kind = dict_fast_key_kind(k);
    if (!kind)
        return false;
    if (d->elive == 0 || d->icap == 0 || !d->index || !d->entries)
        return true;
    uint64_t h = dict_fast_hash(kind, k);
    uint32_t mask = d->icap - 1;
    if (uint8_t *ctrl = dict_ctrl(d)) {
        uint8_t tag = dict_h2((uint32_t)h);
        uint32_t pos = (uint32_t)h & mask;
        for (uint32_t g = 0; g < d->icap; g += 16, pos = (pos + 16) & mask) {
            uint16_t matches = ::pyl::simd::swiss_match_tag_inline(ctrl + pos, tag);
            while (matches) {
                uint32_t bit = (uint32_t)__builtin_ctz(matches);
                uint32_t j = (pos + bit) & mask;
                uint32_t s = d->index[j];
                if (s && s != DICT_TOMB) {
                    if (s - 1u >= d->esize)
                        return false;
                    uint32_t ei = s - 1u;
                    Value ek = d->entries[ei].k;
                    if (ek != VAL_UNDEF) {
                        if (kind == 1 ? !v_is_int(ek) : !(v_is_ptr(ek) && v_ptr(ek)->tt == T_STR))
                            return false; // 异型键交回通用路径
                        if (dict_fast_eq(kind, ek, k)) {
                            *found = true;
                            return true;
                        }
                    }
                }
                matches &= matches - 1u;
            }
            if (::pyl::simd::swiss_match_empty_inline(ctrl + pos))
                return true;
        }
        return true;
    }
    uint32_t j = (uint32_t)h & mask;
    for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
        uint32_t s = d->index[j];
        if (!s)
            return true;
        if (s == DICT_TOMB)
            continue;
        if (s - 1u >= d->esize)
            return false;
        uint32_t ei = s - 1u;
        Value ek = d->entries[ei].k;
        if (ek == VAL_UNDEF)
            continue;
        if (kind == 1 ? !v_is_int(ek) : !(v_is_ptr(ek) && v_ptr(ek)->tt == T_STR))
            return false;
        if (dict_fast_eq(kind, ek, k)) {
            *found = true;
            return true;
        }
    }
    return true;
}

// 判断字典/集合的全部活键是否同一快速键型（1=int48, 2=str；0=空表）；非 generic 且无异型/重入键时返回 true。
bool dict_keys_homogeneous_fast(const Dict *d, int *kind) {
    *kind = 0;
    if (!d || d->generic)
        return false;
    int kk = 0;
    for (uint32_t i = 0; i < d->esize; i++) {
        Value k = d->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        int t = dict_fast_key_kind(k);
        if (!t)
            return false;
        if (kk == 0)
            kk = t;
        else if (kk != t)
            return false;
    }
    *kind = kk;
    return true;
}

// 集合/字典元素删除快路径（int48/str 键）：true=已处理（*found=是否命中；未命中不改表），false=回落通用路径。
// 仅当删除后不会触发 dict_rehash（elive==0 && dead>8）时才走快路径（无分配/无 GC 点）。
bool dict_try_del_fast(VM &vm, Dict *d, Value k, bool *found) {
    *found = false;
    if (!d || d->generic)
        return false;
    int kind = dict_fast_key_kind(k);
    if (!kind)
        return false;
    if (d->elive == 0 || d->icap == 0 || !d->index || !d->entries)
        return true;
    uint64_t h = dict_fast_hash(kind, k);
    uint32_t mask = d->icap - 1;
    uint32_t j = (uint32_t)h & mask;
    for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
        uint32_t s = d->index[j];
        if (!s)
            return true; // 未命中
        if (s == DICT_TOMB)
            continue;
        if (s - 1u >= d->esize)
            return false;
        uint32_t ei = s - 1u;
        Value ek = d->entries[ei].k;
        if (ek == VAL_UNDEF)
            continue;
        if (kind == 1 ? !v_is_int(ek) : !(v_is_ptr(ek) && v_ptr(ek)->tt == T_STR))
            return false;
        if (dict_fast_eq(kind, ek, k)) {
            d->entries[ei].k = VAL_UNDEF;
            d->index[j] = DICT_TOMB;
            dict_ctrl_set(dict_ctrl(d), d->icap, j, DICT_CTRL_DELETED);
            d->elive--;
            d->dead++;
            d->gen++;
            d->version++;
            dict_after_delete(vm, d, ei);
            *found = true;
            return true;
        }
    }
    return true;
}

// 无分配快速写入：非 generic + int48/str 键；命中覆盖或复用墓碑/空槽插入。
// 返回 0=未处理（需扩容/清墓碑/异型键，交回慢路径）、1=覆盖已有、2=新插入。
// overwrite=false 且 out_val 非空：命中保留旧值并输出旧值；插入输出新值（setdefault）。
// 不做任何 GC/重入/异常；供 VM 指令与批量复制在确认无 GC 点后调用。
static int dict_try_put_fast(VM &vm, Dict *d, Value k, Value v, bool overwrite, Value *out_val,
                             uint32_t *ei_out = nullptr) {
    if (!d || d->generic)
        return 0;
    if (!d->index || !d->entries || d->icap == 0 || d->ecap == 0) {
        if (d->esize != 0 || d->elive != 0 || d->dead != 0)
            return 0;
        dict_init_inline(d);
    }
    int kind = dict_fast_key_kind(k);
    if (!kind)
        return 0;
    if (d->esize >= d->ecap)
        return 0;
    if (d->dead && d->elive + d->dead >= d->icap / 2)
        return 0; // 墓碑将过半：让慢路径先压缩
    uint64_t h = dict_fast_hash(kind, k);
    uint32_t mask = d->icap - 1;
    uint32_t j = (uint32_t)h & mask;
    uint32_t first_tomb = 0xFFFFFFFFu;
    for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
        uint32_t s = d->index[j];
        if (!s)
            break;
        if (s == DICT_TOMB) {
            if (first_tomb == 0xFFFFFFFFu)
                first_tomb = j;
            continue;
        }
        if (s - 1u >= d->esize)
            return 0;
        uint32_t ei = s - 1u;
        Value ek = d->entries[ei].k;
        if (ek == VAL_UNDEF)
            continue;
        if (kind == 1 ? !v_is_int(ek) : !(v_is_ptr(ek) && v_ptr(ek)->tt == T_STR))
            return 0;
        if (dict_fast_eq(kind, ek, k)) {
            if (overwrite) {
                d->entries[ei].v = v;
                d->version++;
                gc_barrier_chunk(vm, (GCObject *)d, ei >> 6, v);
            }
            if (out_val)
                *out_val = d->entries[ei].v;
            if (ei_out)
                *ei_out = ei;
            return 1;
        }
    }
    uint32_t ins_j = first_tomb != 0xFFFFFFFFu ? first_tomb : j;
    if (first_tomb != 0xFFFFFFFFu && d->dead)
        d->dead--;
    d->entries[d->esize] = {k, v};
    d->index[ins_j] = d->esize + 1;
    dict_ctrl_set(dict_ctrl(d), d->icap, ins_j, dict_h2((uint32_t)h));
    d->esize++;
    d->elive++;
    d->key_bloom |= dict_key_bloom_bit((uint32_t)h);
    d->gen++;
    d->version++;
    { // 新条目下标 → 脏块号（dict 按条目下标分块，同 gc_dirty_chunks_dict；esize 已 ++）
        const uint32_t chunk = (d->esize - 1u) >> 6;
        gc_barrier_chunk(vm, (GCObject *)d, chunk, k);
        gc_barrier_chunk(vm, (GCObject *)d, chunk, v);
    }
    if (out_val)
        *out_val = v;
    if (ei_out)
        *ei_out = d->esize - 1u;
    return 2;
}
int dict_try_set_fast(VM &vm, Dict *d, Value k, Value v, uint32_t *ei_out) {
    return dict_try_put_fast(vm, d, k, v, true, nullptr, ei_out);
}
bool dict_try_setdefault_fast(VM &vm, Dict *d, Value k, Value v, Value *out) {
    return dict_try_put_fast(vm, d, k, v, false, out) != 0;
}
// setdefault 快路径：单次探测，命中返回旧值 / 未命中插入默认并返回。返回 false 交回慢路径。
bool dict_setdefault_plain_fast(VM &vm, Handle<Dict> hd, Value k, Value v, Value *out) {
    if (hd->generic || !dict_key_plain(k))
        return false;
    bool applied = false;
    dict_upsert_plain(vm, hd, k, v, false, &applied, out);
    return applied;
}
// 键弹出快路径：int48/str 键单次探测定位 index 槽并直接删除（不再二次查找/tomb 扫描）。
// *applied=false 表示异型/重入键，交回原路径；true 时返回是否命中（未命中不改表）。
// non-reentrant: 仅 int48/str 键的单次探测/删除，无用户代码/GC 点。
bool dict_pop_fast(VM &vm, Handle<Dict> hd, Value k, Value *out, bool *applied) {
    *applied = false;
    int kind = dict_fast_key_kind(k);
    if (!kind)
        return false;
    Dict *d = (Dict *)v_ptr(hd.value());
    if (d->generic)
        return false;
    *applied = true;
    if (d->elive == 0 || d->icap == 0 || !d->index || !d->entries)
        return false;
    uint64_t h = dict_fast_hash(kind, k);
    uint32_t mask = d->icap - 1;
    uint32_t j = (uint32_t)h & mask;
    uint32_t hit_slot = 0, hit_ei = 0;
    bool found = false;
    for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
        uint32_t s = d->index[j];
        if (!s)
            break;
        if (s == DICT_TOMB)
            continue;
        if (s - 1u >= d->esize) {
            *applied = false;
            return false;
        }
        uint32_t ei = s - 1u;
        Value ek = d->entries[ei].k;
        if (ek == VAL_UNDEF)
            continue;
        if (kind == 1 ? !v_is_int(ek) : !(v_is_ptr(ek) && v_ptr(ek)->tt == T_STR)) {
            *applied = false;
            return false;
        }
        if (dict_fast_eq(kind, ek, k)) {
            hit_slot = j;
            hit_ei = ei;
            found = true;
            break;
        }
    }
    if (!found)
        return false;
    *out = d->entries[hit_ei].v;
    d->entries[hit_ei].k = VAL_UNDEF;
    d->index[hit_slot] = DICT_TOMB;
    dict_ctrl_set(dict_ctrl(d), d->icap, hit_slot, DICT_CTRL_DELETED);
    d->elive--;
    d->dead++;
    d->gen++;
    d->version++;
    dict_after_delete(vm, d, hit_ei);
    return true;
}
// dict.fromkeys 空 dict + list/tuple 源批量填充：int48/str 键一次预留+单循环；返回 false 不改表。
bool dict_fill_keys_plain(VM &vm, Value dst, Value src, Value fill) {
    if (!v_is_ptr(dst) || v_ptr(dst)->tt != T_DICT || !v_is_ptr(src))
        return false;
    if (v_ptr(src)->tt != T_LIST && v_ptr(src)->tt != T_TUPLE)
        return false;
    Dict *d0 = (Dict *)v_ptr(dst);
    if (d0->generic || d0->esize != 0 || d0->elive != 0 || d0->dead != 0)
        return false;
    Dict *d = d0;
    GCObject *so = v_ptr(src);
    uint32_t n = so->tt == T_LIST ? ((List *)so)->size : ((Tuple *)so)->len;
    const Value *items = so->tt == T_LIST ? ((List *)so)->items : ((Tuple *)so)->items;
    for (uint32_t i = 0; i < n; i++)
        if (!dict_fast_key_kind(items[i]))
            return false; // 仅支持 int48/str 键，异型交回通用循环（未改表）
    if (n == 0)
        return true;
    dict_reserve(vm, ::pyl::root_arg<Dict>(vm, d), n);
    if (d->ecap == 0 || d->icap == 0)
        return false;
    const uint32_t mask = d->icap - 1;
    const Value fillv = fill;
    uint64_t kb = 0;
    for (uint32_t i = 0; i < n; i++) {
        Value k = items[i];
        int kind = dict_fast_key_kind(k);
        uint64_t h = dict_fast_hash(kind, k);
        uint32_t j = (uint32_t)h & mask;
        bool found = false;
        for (uint32_t probe = 0; probe < d->icap; probe++, j = (j + 1) & mask) {
            uint32_t s = d->index[j];
            if (!s)
                break;
            if (s == DICT_TOMB)
                continue;
            uint32_t ei = s - 1u;
            if (ei >= d->esize)
                break;
            Value ek = d->entries[ei].k;
            if (ek == VAL_UNDEF)
                continue;
            if (dict_fast_eq(kind, ek, k)) {
                d->entries[ei].v = fillv;
                gc_barrier_chunk(vm, (GCObject *)d, ei >> 6, fillv);
                found = true;
                break;
            }
        }
        if (found)
            continue;
        uint32_t ei = d->esize;
        d->entries[ei] = {k, fillv};
        d->index[j] = ei + 1;
        dict_ctrl_set(dict_ctrl(d), d->icap, j, dict_h2((uint32_t)h));
        d->esize++;
        d->elive++;
        kb |= dict_key_bloom_bit((uint32_t)h);
        gc_barrier_chunk(vm, (GCObject *)d, ei >> 6, k);
        gc_barrier_chunk(vm, (GCObject *)d, ei >> 6, fillv);
    }
    d->key_bloom |= kb;
    d->gen++;
    d->version++;
    return true;
}

// 公共入口：非 generic 表 + 非重入键走快路径；字符串键走 str 键专用探测（_internal 变体）。
bool dict_get(VM &vm, Handle<Dict> hd, Value k, Value *out) {
    if (!hd->generic) {
        if (v_is_ptr(k) && v_ptr(k)->tt == T_STR)
            return dict_get_str_internal(vm, hd, (Str *)v_ptr(k), out);
        if (dict_key_plain(k)) {
            bool applied = false;
            bool r = dict_get_plain(vm, hd, k, out, &applied);
            if (applied)
                return r;
        }
    }
    return dict_get_slow(vm, hd, k, out);
}
bool dict_add_if_absent(VM &vm, Handle<Dict> hd, Value k, Value v) {
    if (!hd->generic && dict_key_plain(k)) {
        bool applied = false;
        bool inserted = dict_upsert_plain(vm, hd, k, v, false, &applied);
        if (applied)
            return inserted;
    }
    return dict_add_if_absent_slow(vm, hd, k, v);
}
void dict_set(VM &vm, Handle<Dict> hd, Value k, Value v) {
    if (!hd->generic) {
        if (v_is_ptr(k) && v_ptr(k)->tt == T_STR) {
            dict_set_str_internal(vm, hd, (Str *)v_ptr(k), v);
            return;
        }
        if (dict_key_plain(k)) {
            bool applied = false;
            dict_upsert_plain(vm, hd, k, v, true, &applied);
            if (applied)
                return;
        }
    }
    dict_set_slow(vm, hd, k, v);
}
int32_t dict_find_index(VM &vm, Handle<Dict> hd, Value k) {
    if (!hd->generic) {
        if (v_is_ptr(k) && v_ptr(k)->tt == T_STR)
            return dict_find_index_str_internal(vm, hd, (Str *)v_ptr(k));
        if (dict_key_plain(k)) {
            bool applied = false;
            int32_t ei = dict_find_index_plain(vm, hd, k, &applied);
            if (applied)
                return ei;
        }
    }
    return dict_find_index_slow(vm, hd, k);
}
bool dict_del(VM &vm, Handle<Dict> hd, Value k) {
    if (!hd->generic) {
        if (v_is_ptr(k) && v_ptr(k)->tt == T_STR)
            return dict_del_str_internal(vm, hd, (Str *)v_ptr(k));
        if (dict_key_plain(k)) {
            bool applied = false;
            bool r = dict_del_plain(vm, hd, k, &applied);
            if (applied)
                return r;
        }
    }
    return dict_del_slow(vm, hd, k);
}

// ---- 字符串键专用变体 ----
// 探测核：哈希取 k->hash（= pyl_hash(T_STR)）
static int32_t dict_probe_str(VM &vm, Dict *d, Str *k, uint32_t *slot) {
    if (d->elive == 0)
        return -1;
    const uint32_t hv = str_hash_lazy(k);
    const uint32_t mask = d->icap - 1;
    if (uint8_t *ctrl = dict_ctrl(d)) {
        const uint8_t tag = dict_h2(hv);
        uint32_t pos = hv & mask;
        for (uint32_t g = 0; g < d->icap; g += 16, pos = (pos + 16) & mask) {
            uint16_t matches = ::pyl::simd::swiss_match_tag_inline(ctrl + pos, tag);
            while (matches) {
                uint32_t bit = (uint32_t)__builtin_ctz(matches);
                uint32_t j = (pos + bit) & mask;
                uint32_t s = d->index[j];
                if (s && s != DICT_TOMB) {
                    uint32_t ei = s - 1;
                    Value ek = d->entries[ei].k;
                    if (v_is_ptr(ek)) {
                        GCObject *o = v_ptr(ek);
                        if (o->tt == T_STR && str_eq((Str *)o, k)) {
                            *slot = j;
                            return (int32_t)ei;
                        }
                    }
                }
                matches &= matches - 1u;
            }
            if (::pyl::simd::swiss_match_empty_inline(ctrl + pos))
                return -1;
        }
        return -1;
    }
    uint32_t j = hv & mask;
    while (d->index[j]) {
        if (d->index[j] != DICT_TOMB) {
            uint32_t ei = d->index[j] - 1;
            Value ek = d->entries[ei].k;
            if (v_is_ptr(ek)) {
                GCObject *o = v_ptr(ek);
                if (o->tt == T_STR && str_eq((Str *)o, k)) {
                    *slot = j;
                    return (int32_t)ei;
                }
            }
        }
        j = (j + 1) & mask;
    }
    return -1;
}
// 仅保留兼容（无内部调用方）：generic 表回退通用路径（可重入 __hash__/__eq__）。
// 内部一律使用 dict_get_str_internal（只按 str 键探测，不重入）。
bool dict_get_str(VM &vm, Handle<Dict> hd, Str *k, Value *out) {
    if (hd->generic)
        return dict_get(vm, hd, v_ptrv(k), out);
    NoGCGuard ng(vm);
    Dict *d = hd.raw(ng);
    uint32_t slot;
    int32_t ei = dict_probe_str(vm, d, k, &slot);
    if (ei < 0)
        return false;
    *out = d->entries[ei].v;
    return true;
}
// 不重入：VM 内部按名读（属性字典 / 模块全局 / 类字典 / 方法表 / kwargs / 注册表）。即使表因用户塞入
// 非 str 键而置 generic，也只按 str 键探测，不走 dict_get_slow 的 __hash__/__eq__（开放寻址不变式
// 保证 str 键必在其哈希链上，只比对 T_STR 键即可命中）。异常 __context__/__traceback__ 等路径必须用它。
bool dict_get_str_internal(VM &vm, Handle<Dict> hd, Str *k, Value *out) {
    Dict *d = (Dict *)v_ptr(hd.value());
    uint32_t slot;
    int32_t ei = dict_probe_str(vm, d, k, &slot);
    if (ei < 0)
        return false;
    *out = d->entries[ei].v;
    return true;
}
// 无临时 Str 的字符串键查找：按 <a><sep><b> 字节流直接 FNV 探测（sep 插入由 has_sep 控制）。
// 只匹配 T_STR 键（类注册表/显式 classes 表键均为 Str）。
static bool dict_probe_str_parts(Dict *d, const char *a, uint32_t an, bool has_sep, char sep, const char *b,
                                 uint32_t bn, Value *out) {
    if (!d || d->elive == 0 || !d->index)
        return false;
    uint64_t total = (uint64_t)an + (has_sep ? 1 : 0) + bn;
    uint32_t hv = 0;
    if (total < 32) {
        uint64_t h = 1469598103934665603ull;
        auto put = [&](const char *p, uint32_t n) {
            for (uint32_t i = 0; i < n; i++) {
                h ^= (uint8_t)p[i];
                h *= 1099511628211ull;
            }
        };
        put(a, an);
        if (has_sep) {
            h ^= (uint8_t)sep;
            h *= 1099511628211ull;
        }
        put(b, bn);
        hv = (uint32_t)(h ^ (h >> 32));
    } else if (total <= 256) {
        char tmp[256];
        if (an)
            memcpy(tmp, a, an);
        uint32_t off = an;
        if (has_sep)
            tmp[off++] = sep;
        if (bn)
            memcpy(tmp + off, b, bn);
        hv = str_hash(tmp, (uint32_t)total);
    } else {
        std::string tmp;
        tmp.reserve((size_t)total);
        if (an)
            tmp.append(a, an);
        if (has_sep)
            tmp.push_back(sep);
        if (bn)
            tmp.append(b, bn);
        hv = str_hash(tmp.data(), (uint32_t)total);
    }
    uint32_t mask = d->icap - 1;
    uint32_t j = hv & mask;
    while (d->index[j]) {
        if (d->index[j] != DICT_TOMB) {
            Entry &e = d->entries[d->index[j] - 1];
            if (v_is_ptr(e.k) && v_ptr(e.k)->tt == T_STR) {
                Str *key = (Str *)v_ptr(e.k);
                if ((uint64_t)key->len == total) {
                    uint32_t off = 0;
                    bool ok = an == 0 || memcmp(key->data, a, an) == 0;
                    off = an;
                    if (ok && has_sep) {
                        if (key->data[off] != sep)
                            ok = false;
                        off++;
                    }
                    if (ok && bn && memcmp(key->data + off, b, bn) != 0)
                        ok = false;
                    if (ok) {
                        *out = e.v;
                        return true;
                    }
                }
            }
        }
        j = (j + 1) & mask;
    }
    return false;
}
// non-reentrant: 仅字符串键字节流探测，无用户代码/GC 点。
bool dict_get_str_join_view(VM &vm, Handle<Dict> hd, const char *a, uint32_t an, char sep, const char *b, uint32_t bn,
                            Value *out) {
    return dict_probe_str_parts((Dict *)v_ptr(hd.value()), a, an, true, sep, b, bn, out);
}
// non-reentrant: 仅字符串键字节流探测，无用户代码/GC 点。
bool dict_get_str_view(VM &vm, Handle<Dict> hd, const char *p, uint32_t n, Value *out) {
    return dict_probe_str_parts((Dict *)v_ptr(hd.value()), p, n, false, 0, nullptr, 0, out);
}
// non-reentrant: 仅字符串键探测，无用户代码/GC 点。
static int32_t dict_find_index_str_impl(VM &vm, Handle<Dict> hd, Str *k) {
    Dict *d = (Dict *)v_ptr(hd.value());
    uint32_t slot;
    return dict_probe_str(vm, d, k, &slot);
}
// 仅保留兼容（无内部调用方）：generic 表回退通用路径（可重入 __hash__/__eq__）。
// 内部一律使用 dict_find_index_str_internal。
int32_t dict_find_index_str(VM &vm, Handle<Dict> hd, Str *k) {
    if (hd->generic)
        return dict_find_index(vm, hd, v_ptrv(k));
    return dict_find_index_str_impl(vm, hd, k);
}
// 不重入：内部 str 键定位（VM 内部按名访问，口径同 dict_get_str_internal）：generic 表也只走字符串探测，
// 不调用用户 __hash__/__eq__。不带 _internal 的 dict_find_index_str 在 generic 表上回退通用路径。
int32_t dict_find_index_str_internal(VM &vm, Handle<Dict> hd, Str *k) { return dict_find_index_str_impl(vm, hd, k); }
// non-reentrant: 仅字符串键探测/落位与扩容分配，无用户代码/GC 点。
static void dict_set_str_impl(VM &vm, Handle<Dict> hd, Str *k, Value v) {
    Dict *d = (Dict *)v_ptr(hd.value());
    if (d->ecap == 0)
        dict_rehash(vm, d, DICT_INLINE_ECAP);
    dict_guard_tombs(vm, d); // 本路径落位可复用墓碑、不靠条目数组满来重建——守护尤须在探测之前
    uint32_t slot;
    int32_t ei = dict_probe_str(vm, d, k, &slot);
    Value kv = v_ptrv(k);
    if (ei >= 0) {
        d->entries[ei].v = v;
        d->version++; // 内容变更：IC 失效
        gc_barrier_chunk(vm, (GCObject *)d, (uint32_t)ei >> 6, v); // 仅标该条目所在脏块
        return;
    }
    if (d->esize == d->ecap)
        dict_rehash(vm, d, dict_grow_cap(d));
    // 落位：探测环上第一个空槽或墓碑（探测核未命中 ⇒ 环上必有）
    uint32_t j = str_hash_lazy(k) & (d->icap - 1);
    while (d->index[j] && d->index[j] != DICT_TOMB)
        j = (j + 1) & (d->icap - 1);
    // 复用墓碑槽：dead 自批次5A-A2 起计"索引表墓碑数"（见 dict_after_delete）
    if (d->index[j])
        d->dead--;
    d->entries[d->esize] = {kv, v}; // 键是 str：非备注键，不写备注区
    d->index[j] = d->esize + 1;
    dict_ctrl_set(dict_ctrl(d), d->icap, j, dict_h2(str_hash_lazy(k)));
    d->esize++;
    d->elive++;
    d->key_bloom |= dict_key_bloom_bit(str_hash_lazy(k));
    d->gen++; // 新键 = 尺寸变化：进行中的迭代器失效（Python RuntimeError 语义）
    d->version++;
    { // 新条目下标 → 脏块号（dict 按条目下标分块，同 gc_dirty_chunks_dict；esize 已 ++）
        const uint32_t chunk = (d->esize - 1u) >> 6;
        gc_barrier_chunk(vm, (GCObject *)d, chunk, kv);
        gc_barrier_chunk(vm, (GCObject *)d, chunk, v);
    }
}
// 仅保留兼容（无内部调用方）：generic 表回退通用路径（可重入 __hash__/__eq__）。
// 内部一律使用 dict_set_str_internal。
void dict_set_str(VM &vm, Handle<Dict> hd, Str *k, Value v) {
    if (hd->generic) {
        dict_set(vm, hd, v_ptrv(k), v);
        return;
    }
    dict_set_str_impl(vm, hd, k, v);
}
// 不重入：内部 str 键写（VM 内部按名访问，口径同 dict_get_str_internal）：generic 表也只走字符串探测/落位，
// 不调用用户 __hash__/__eq__；触发的 rehash 只用备注哈希与 hash_plain。不带 _internal 的 dict_set_str 在
// generic 表上回退通用路径。
void dict_set_str_internal(VM &vm, Handle<Dict> hd, Str *k, Value v) { dict_set_str_impl(vm, hd, k, v); }
// non-reentrant: 仅字符串键探测/删除与删除后整理，无用户代码/GC 点。
static bool dict_del_str_impl(VM &vm, Handle<Dict> hd, Str *k) {
    Dict *d = (Dict *)v_ptr(hd.value());
    uint32_t slot = 0;
    int32_t ei = dict_probe_str(vm, d, k, &slot);
    if (ei < 0)
        return false;
    d->entries[ei].k = VAL_UNDEF; // 死槽（迭代时跳过；rehash 时压缩）
    d->index[slot] = DICT_TOMB;
    dict_ctrl_set(dict_ctrl(d), d->icap, slot, DICT_CTRL_DELETED);
    d->elive--;
    d->dead++;
    d->gen++;
    d->version++;
    dict_after_delete(vm, d, (uint32_t)ei);
    return true;
}
// 仅保留兼容（无内部调用方）：generic 表回退通用路径（可重入 __hash__/__eq__）。
// 内部一律使用 dict_del_str_internal。
bool dict_del_str(VM &vm, Handle<Dict> hd, Str *k) {
    if (hd->generic)
        return dict_del(vm, hd, v_ptrv(k));
    return dict_del_str_impl(vm, hd, k);
}
// 不重入：内部 str 键删（VM 内部按名访问，口径同 dict_get_str_internal）：generic 表也只走字符串探测，
// 不调用用户 __hash__/__eq__。不带 _internal 的 dict_del_str 在 generic 表上回退通用路径。
bool dict_del_str_internal(VM &vm, Handle<Dict> hd, Str *k) { return dict_del_str_impl(vm, hd, k); }
// 清扫窗口/析构路径专用：删 int 键但【不做删除后整理】——dict_after_delete 的 rehash 会
// 分配，OOM 异常会打断 sweep。墓碑按正常语义保留，后续插入/删除的守护会整理。
// 键恒为 int（Python 侧 int48 立即数）时哈希是纯计算，无用户代码、无分配。
bool dict_del_int_no_rehash(VM &vm, Handle<Dict> hd, int64_t k) {
    if (hd->icap == 0 || hd->elive == 0)
        return false;
    Value kv = pyl_int(vm, k);
    if (hd->generic)
        return dict_del(vm, hd, kv);
    {
        NoGCGuard ng(vm);
        Dict *d = hd.raw(ng);
        uint64_t h = hash_plain(vm, kv);
        uint32_t mask = d->icap - 1, j = (uint32_t)h & mask;
        for (uint32_t n = 0; n < d->icap; n++, j = (j + 1) & mask) {
            uint32_t s = d->index[j];
            if (!s)
                return false;
            if (s == DICT_TOMB)
                continue;
            uint32_t ei = s - 1;
            Value ek = d->entries[ei].k;
            if (ek == VAL_UNDEF)
                continue;
            if (!dict_key_plain(ek))
                goto fallback_del;
            if (pyl_eq(vm, ek, kv)) {
                d->entries[ei].k = VAL_UNDEF;
                d->index[j] = DICT_TOMB;
                dict_ctrl_set(dict_ctrl(d), d->icap, j, DICT_CTRL_DELETED);
                d->elive--;
                d->dead++;
                d->gen++;
                d->version++;
                return true;
            }
        }
        return false;
    }
fallback_del:
    return dict_del(vm, hd, kv); // 罕见：离开 NoGCGuard 后再走原路径
}
// ---- 批量 plain 字典复制/合并（dict(d) / update / | / {**} 快路径） ----
// 限制到 hash_plain 不分配、不跑用户代码的键类型；其余（函数/模块/自定义等）回退逐项路径。
static inline bool dict_key_copyable(Value k) {
    if (!v_is_ptr(k))
        return true;
    switch (v_ptr(k)->tt) {
    case T_STR:
    case T_BYTES:
    case T_INT64:
    case T_BIGINT:
    case T_RANGE:
    case T_MEMVIEW:
        return true;
    default:
        return false;
    }
}
// non-reentrant: 仅 plain 键拷贝/分配，无用户代码/GC 点。
bool dict_clone_plain(VM &vm, Value dst, Value src) {
    if (!v_is_ptr(dst) || !v_is_ptr(src) || v_ptr(dst)->tt != T_DICT || v_ptr(src)->tt != T_DICT)
        return false;
    Dict *dp = (Dict *)v_ptr(dst);
    Dict *sp = (Dict *)v_ptr(src);
    if (dp == sp || dp->generic || sp->generic || dp->elive != 0 || dp->esize != 0 || dp->dead != 0)
        return false;
    if (sp->elive == 0)
        return true;
    // 压实表原始克隆：无删除/无空洞时 entries 与 index（含 ctrl 区）整体 memcpy 即可，
    // 不需要重算哈希/探测/逐项写索引；键类型也不受限（不跑用户 __hash__/__eq__）。
    if (!sp->generic && sp->dead == 0 && sp->esize == sp->elive && sp->head == 0 && sp->ecap > 0 && sp->icap > 0 &&
        dp->entries == nullptr && dp->index == nullptr) {
        // 目标 entries 只按实际条目数分配/拷贝（源表可能 2x 预留且尾部空槽）；索引表按原 icap
        // 保留（槽位由 hash & (icap-1) 决定，不能直接缩小）。后续插入照常 rehash 扩容。
        const uint32_t tecap = sp->esize, sicap = sp->icap;
        const bool inline_ok = tecap <= DICT_INLINE_ECAP && sicap <= DICT_INLINE_ICAP;
        const size_t eb = dict_entries_bytes(tecap, false);
        // 内联 index 无 SwissTable 控制区（dict_ctrl 对内联返回 nullptr），只拷贝 icap 个 uint32
        const size_t ib = inline_ok ? ((size_t)sicap * sizeof(uint32_t)) : dict_index_bytes(sicap);
        Entry *ne = nullptr;
        uint32_t *ni = nullptr;
        if (inline_ok) {
            ne = dp->inline_entries;
            ni = dp->inline_index;
        } else {
            ne = (Entry *)gc_block_alloc(vm, eb);
            ni = (uint32_t *)gc_block_alloc(vm, ib);
            if (!ne || !ni) {
                gc_block_free(vm, ne, eb);
                gc_block_free(vm, ni, ib);
                return false; // 交回逐项路径（其 dict_reserve 负责 OOM/扩容）
            }
        }
        memcpy(ne, sp->entries, eb);
        memcpy(ni, sp->index, ib);
        dp->entries = ne;
        dp->ecap = tecap;
        dp->esize = sp->esize;
        dp->elive = sp->elive;
        dp->head = 0;
        dp->index = ni;
        dp->icap = sicap;
        dp->dead = 0;
        dp->generic = 0;
        dp->key_bloom = sp->key_bloom;
        dp->gen = sp->gen;
        dp->version = sp->version;
        if (!inline_ok)
            gc_payload_add(vm, eb + ib);
        if (gc_fill_barrier_needed(vm, (GCObject *)dp)) {
            for (uint32_t i = 0; i < dp->esize; i++) {
                gc_barrier_chunk(vm, (GCObject *)dp, i >> 6, dp->entries[i].k);
                gc_barrier_chunk(vm, (GCObject *)dp, i >> 6, dp->entries[i].v);
            }
        }
        return true;
    }
    for (uint32_t i = 0; i < sp->esize; i++) {
        Value k = sp->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        if (!dict_key_copyable(k))
            return false;
    }
    uint32_t live = sp->elive;
    dict_reserve(vm, ::pyl::root_arg<Dict>(vm, dp), live);
    if (dp->ecap == 0 || dp->icap == 0 || dp->icap < live * 2u)
        return false;
    const uint32_t mask = dp->icap - 1;
    uint32_t n = 0;
    uint64_t kb = 0;
    for (uint32_t i = 0; i < sp->esize; i++) {
        Value k = sp->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        Value v = sp->entries[i].v;
        uint64_t h = dict_hash_plain_fast(vm, k);
        uint32_t j = (uint32_t)h & mask;
        while (dp->index[j])
            j = (j + 1) & mask;
        dp->entries[n] = Entry{k, v};
        dp->index[j] = n + 1;
        dict_ctrl_set(dict_ctrl(dp), dp->icap, j, dict_h2((uint32_t)h));
        kb |= dict_key_bloom_bit((uint32_t)h);
        gc_barrier_chunk(vm, (GCObject *)dp, n >> 6, k);
        gc_barrier_chunk(vm, (GCObject *)dp, n >> 6, v);
        n++;
    }
    dp->esize = n;
    dp->elive = n;
    dp->dead = 0;
    dp->head = 0;
    dp->key_bloom = kb;
    dp->gen++;
    dp->version++;
    return true;
}
bool dict_merge_plain(VM &vm, Value dst, Value src) {
    if (!v_is_ptr(dst) || !v_is_ptr(src) || v_ptr(dst)->tt != T_DICT || v_ptr(src)->tt != T_DICT)
        return false;
    Root<Value> pd(vm, dst), ps(vm, src);
    Dict *dp = (Dict *)v_ptr(pd.get());
    Dict *sp = (Dict *)v_ptr(ps.get());
    if (dp == sp)
        return true;
    if (dp->generic || sp->generic)
        return false;
    if (dp->elive == 0 && dp->esize == 0 && dp->dead == 0)
        return dict_clone_plain(vm, pd.get(), ps.get()); // 空目标 = 克隆（一次预检/单循环）
    if (sp->elive == 0)
        return true;
    for (uint32_t i = 0; i < sp->esize; i++) {
        Value k = sp->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        if (!dict_key_copyable(k))
            return false;
    }
    for (uint32_t i = 0; i < dp->esize; i++) {
        Value k = dp->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        if (!dict_key_copyable(k))
            return false;
    }
    uint32_t live_s = sp->elive;
    uint32_t needed = dp->elive + live_s;
    dict_reserve(vm, ::pyl::root_arg<Dict>(vm, dp), needed);
    NoGCGuard ng(vm);
    dp = (Dict *)v_ptr(pd.get());
    sp = (Dict *)v_ptr(ps.get());
    if (dp->dead || dp->esize + live_s > dp->ecap) {
        uint32_t cap = dp->ecap ? dp->ecap : DICT_INLINE_ECAP;
        while (cap < needed && cap < DICT_MAX_ECAP)
            cap *= 2;
        if (cap < needed)
            cap = needed;
        dict_rehash(vm, dp, cap);
    }
    uint32_t mask = dp->icap - 1;
    for (uint32_t i = 0; i < sp->esize; i++) {
        Value k = sp->entries[i].k;
        if (k == VAL_UNDEF)
            continue;
        Value v = sp->entries[i].v;
        uint64_t h = dict_hash_plain_fast(vm, k);
        uint32_t j = (uint32_t)h & mask;
        bool found = false;
        while (dp->index[j]) {
            uint32_t slot = dp->index[j];
            if (slot != DICT_TOMB) {
                uint32_t ei = slot - 1;
                Value ek = dp->entries[ei].k;
                if (ek != VAL_UNDEF && (ek == k || pyl_eq(vm, ek, k))) {
                    dp->entries[ei].v = v;
                    dp->version++;
                    gc_barrier_chunk(vm, (GCObject *)dp, ei >> 6, v);
                    found = true;
                    break;
                }
            }
            j = (j + 1) & mask;
        }
        if (found)
            continue;
        if (dp->esize >= dp->ecap) { // 正常不会触发（已预留）；OOM/异常后保守重建
            uint32_t cap = dp->ecap ? dp->ecap * 2 : DICT_INLINE_ECAP;
            dict_rehash(vm, dp, cap);
            mask = dp->icap - 1;
            j = (uint32_t)h & mask;
            while (dp->index[j])
                j = (j + 1) & mask;
        }
        uint32_t ei = dp->esize;
        dp->entries[ei] = Entry{k, v};
        dp->index[j] = ei + 1;
        dict_ctrl_set(dict_ctrl(dp), dp->icap, j, dict_h2((uint32_t)h));
        dp->esize++;
        dp->elive++;
        dp->key_bloom |= dict_key_bloom_bit((uint32_t)h);
        dp->gen++;
        dp->version++;
        gc_barrier_chunk(vm, (GCObject *)dp, ei >> 6, k);
        gc_barrier_chunk(vm, (GCObject *)dp, ei >> 6, v);
    }
    return true;
}
bool set_add_str(VM &vm, Handle<Set> hs, Str *k) {
    Root<Set> s(vm, hs.value());
    if (s->frozen)
        pyl_error(vm, EXC_ATTRIBUTE, "'frozenset' object has no attribute 'add'");
    // 一条 dict_add_if_absent：查找与插入共用一次哈希/探测。泛型表的 __eq__ 可搬迁 Set，
    // Rooted 根槽跨调用保持最新地址。
    return dict_add_if_absent(vm, ::pyl::root_arg(vm, s->items), v_ptrv(k), VAL_NONE);
}

} // namespace pyl

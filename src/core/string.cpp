// string.cpp — 字符串驻留池（技术方案 §4.3.3）与 StrBuf。
// T_STR 的分配只允许出现在本文件（pyl_str_new / pyl_str_raw / pyl_str_alloc）与 vm_exec.cpp 的
// CONCAT 链快路径：大小一律经 pyl_str_alloc_size 计算，非 ASCII 串的尾部码点长度槽由这里保证。

#include "../pyl.h"

namespace pyl {

// 开放寻址，key = (hash, len, memcmp)；槽空 = nullptr
static uint32_t strtab_probe(VM &vm, uint32_t hash) { return hash & (vm.strtab_cap - 1); }

static void strtab_grow(VM &vm) {
    uint32_t ncap = vm.strtab_cap ? vm.strtab_cap * 2 : 1024;
    Str **nt = (Str **)pyl_realloc_checked(vm, nullptr, 0, (size_t)ncap * sizeof(Str *));
    memset(nt, 0, (size_t)ncap * sizeof(Str *));
    uint32_t nused = 0;
    for (uint32_t i = 0; i < vm.strtab_cap; i++) {
        Str *s = vm.strtab[i];
        if (!s)
            continue;
        // home 槽按【新】cap 掩码计算
        uint32_t j = s->hash & (ncap - 1);
        while (nt[j])
            j = (j + 1) & (ncap - 1);
        nt[j] = s;
        nused++;
    }
    vm.alloc_fn(vm.alloc_ud, vm.strtab, 0, 0);
    vm.strtab = nt;
    vm.strtab_cap = ncap;
    vm.strtab_used = nused;
}

static Str *strtab_find(VM &vm, uint32_t hash, const char *p, uint32_t n) {
    if (!vm.strtab_cap)
        return nullptr;
    uint32_t j = strtab_probe(vm, hash);
    while (vm.strtab[j]) {
        Str *s = vm.strtab[j];
        if (s->hash == hash && s->len == n && memcmp(s->data, p, n) == 0)
            return s;
        j = (j + 1) & (vm.strtab_cap - 1);
    }
    return nullptr;
}

void strtab_remove(VM &vm, Str *s) {
    if (!vm.strtab_cap)
        return;
    uint32_t mask = vm.strtab_cap - 1;
    uint32_t j = strtab_probe(vm, s->hash);
    while (vm.strtab[j]) {
        if (vm.strtab[j] == s) {
            vm.strtab[j] = nullptr;
            vm.strtab_used--;
            // 反向迁移（Knuth Alg R）：把探测路径穿过空洞的后续项前移，否则清洞会截断探测链 → 同名串重复驻留 →
            // 指针比较优化全部失效
            uint32_t k = (j + 1) & mask;
            while (vm.strtab[k]) {
                Str *m = vm.strtab[k];
                uint32_t home = strtab_probe(vm, m->hash);
                if (((j - home) & mask) < ((k - home) & mask)) { // j 在 home→k 的探测路径上
                    vm.strtab[j] = m;
                    j = k;
                    vm.strtab[k] = nullptr;
                }
                k = (k + 1) & mask;
            }
            return;
        }
        j = (j + 1) & mask;
    }
}

// Rid 名表
const char *pyl_rid_name(Rid rid) {
    static const char *const N[RID_COUNT] = {
        "__eq__",        "__ne__",        "__lt__",       "__le__",       "__gt__",
        "__ge__",        "__hash__",      "__str__",      "__repr__",     "__iter__",
        "__next__",      "__len__",       "__bool__",     "__call__",     "__getitem__",
        "__setitem__",   "__delitem__",   "__contains__", "__init__",     "__new__",
        "__getattr__",   "__class__",     "__dict__",     "__add__",      "__sub__",
        "__mul__",       "__truediv__",   "__floordiv__", "__mod__",      "__pow__",
        "__and__",       "__or__",        "__xor__",      "__lshift__",   "__rshift__",
        "__radd__",      "__rsub__",      "__rmul__",     "__rtruediv__", "__rfloordiv__",
        "__rmod__",      "__rpow__",      "__rand__",     "__ror__",      "__rxor__",
        "__rlshift__",   "__rrshift__",   "__iadd__",     "__isub__",     "__imul__",
        "__itruediv__",  "__ifloordiv__", "__imod__",     "__ipow__",     "__iand__",
        "__ior__",       "__ixor__",      "__ilshift__",  "__irshift__",  "__format__",
        "__traceback__", "__name__",      "__module__",   "__index__",    "__pylua_cachestore_MISS_sentinel_v1__",
        "__context__",   "__cause__",     "__suppress_context__", "args",
    };
    // 名表与 enum 必须一一对应：漏改/错位只会静默取错名字（不报错），故编译期卡长度
    static_assert(sizeof(N) / sizeof(N[0]) == RID_COUNT, "Rid 名表长度必须等于 RID_COUNT");
    return N[rid];
}

// 自动驻留判据（P0-3）：只有"标识符形"短串值得进驻留池（编译期名字/常量），
// 运行时产物（str(i)、repr 片段、split 结果）不再按长度一律驻留——它们几乎都是唯一串，
// 驻留只带来一次探测+插入和 sweep 时的一次删除。str_eq/dict_probe_str 都按内容比较，不依赖驻留。
static bool str_ident_like(const char *p, uint32_t n) {
    if (!n)
        return true; // 空串恒驻留（多处依赖其廉价去重）
    if (n > 64)
        return false;
    for (uint32_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        bool c_ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        if (!c_ok)
            return false;
        if (i == 0 && c >= '0' && c <= '9')
            return false;
    }
    return true;
}

// 单字节 ASCII 常驻单例（0..127）：迭代/下标/字面量共用同一对象，身份永久稳定（GC 根，不回收）。
// 只收 0..127（0x80+ 不是合法 UTF-8 单字节起始）；与 VM 的 small_char_strs 同型。
static inline Str *str_char_cached(VM &vm, const char *p, uint32_t n) {
    if (n != 1)
        return nullptr;
    unsigned char c = (unsigned char)p[0];
    return c < 128 ? vm.small_char_strs[c] : nullptr;
}
static inline void str_char_store(VM &vm, Str *s) {
    if (s->len != 1)
        return;
    unsigned char c = (unsigned char)s->data[0];
    if (c >= 128)
        return;
    vm.small_char_strs[c] = s;
    if (vm.small_char_strs_hi < (uint32_t)c + 1)
        vm.small_char_strs_hi = (uint32_t)c + 1;
}

Str *pyl_str_new(VM &vm, const char *p, uint32_t n, bool intern) {
    if (Str *c = str_char_cached(vm, p, n))
        return c;
    bool do_intern = intern || (vm.str_intern_all ? n <= 40 : str_ident_like(p, n));
    // 哈希按需：只有驻留路径（建串即查池）需要现成的哈希；其余串留给 str_hash_lazy 在首次
    // 取用时现算并缓存（CPython 同口径）。FNV-1a 逐字节约 0.88 ns/B，此前切片/split 结果
    // 为此付出 84% 的建串成本。所有读哈希处都走 str_hash_lazy，直接读 ->hash 的只有驻留池。
    uint32_t hash = do_intern ? str_hash(p, n) : 0;
    if (do_intern) {
        if (Str *s = strtab_find(vm, hash, p, n)) {
            // 增量清扫窗口：驻留串可能已在待扫链上（本轮死候选）。不复活就会被稍后的
            // sweep_step 释放——返回给调用方的指针立即悬垂。
            gc_revive_interned_str(vm, s);
            str_char_store(vm, s);
            return s;
        }
        if (vm.strtab_cap == 0 || (uint64_t)vm.strtab_used * 4 >= (uint64_t)vm.strtab_cap * 3)
            strtab_grow(vm);
        // ASCII 判定必须在分配之前：非 ASCII 串的尾部要多分配码点长度槽（pyl_str_alloc_size）。
        const bool ascii = str_bytes_are_ascii(p, n);
        // 驻留串地址键 strtab/侧表/C 借用：固定老年代（稳定地址；不参与 young 搬迁）。
        Str *s = (Str *)gc_alloc_old(vm, T_STR, pyl_str_alloc_size(n, !ascii));
        s->hash = hash;
        s->h.marked |= GC_HASH_OK; // 建时已算哈希：免首次 pyl_hash 重算
        if (ascii)
            s->h.marked |= GC_ASCII;
        s->len = n;
        if (n)
            memcpy(s->data, p, n);
        s->data[n] = 0;
        s->h.marked |= GC_INTERNED;
        uint32_t j = strtab_probe(vm, hash);
        while (vm.strtab[j])
            j = (j + 1) & (vm.strtab_cap - 1);
        vm.strtab[j] = s;
        vm.strtab_used++;
        str_char_store(vm, s);
        return s;
    }
    const bool ascii = str_bytes_are_ascii(p, n);
    Str *s = (Str *)gc_alloc_nozero(vm, T_STR, pyl_str_alloc_size(n, !ascii));
    s->hash = hash; // 0 = 尚未计算；不置 GC_HASH_OK，首次 str_hash_lazy 时补算
    if (ascii)
        s->h.marked |= GC_ASCII;
    s->len = n;
    if (n)
        memcpy(s->data, p, n);
    s->data[n] = 0;
    if (!ascii)
        pyl_str_cp_slot_set(s, 0); // 免清零分配：尾部码点长度槽显式置 0（懒计算）
    str_char_store(vm, s);
    return s;
}

// 定长直建（两段式）：先按最终字节数分配未填内容的 Str，调用方紧接着写入 data[0..n) 再调
// pyl_str_finalize 收尾。两步之间不得有分配/重入点——分配即无根对象，半建窗内 len=0 视为空串。
// 用于总长已知的拼接/repeat/join/大小写映射：免 StrBuf 临时块与二次拷贝，也不做建串哈希。
Str *pyl_str_alloc(VM &vm, uint32_t n, bool may_non_ascii) {
    Str *s = (Str *)gc_alloc_nozero(vm, T_STR, pyl_str_alloc_size(n, may_non_ascii));
    s->hash = 0;
    s->len = 0;
    s->data[0] = 0;
    if (may_non_ascii) { // 免清零分配：尾部码点长度槽显式置 0（finalize 可覆盖为调用方提示值）
        uint32_t zero = 0;
        memcpy(s->data + (size_t)n + 1, &zero, sizeof(zero));
    }
#ifdef PYLUA_APICHECK
    if (!may_non_ascii)
        s->h.flags |= STR_DBG_NO_CP_SLOT;
#endif
    return s;
}

Str *pyl_str_finalize(VM &vm, Str *s, uint32_t n, bool ascii, uint32_t cplen_hint) {
    // 单字节 ASCII 结果回落常驻单例（与 pyl_str_new/pyl_str_raw 同口径，身份稳定）：已有则丢弃
    // 刚建的对象并返回单例，故调用方必须使用本函数的返回值。
    if (n == 1) {
        unsigned char c = (unsigned char)s->data[0];
        if (c < 128 && vm.small_char_strs[c])
            return vm.small_char_strs[c];
    }
#ifdef PYLUA_APICHECK
    if (!ascii && (s->h.flags & STR_DBG_NO_CP_SLOT)) {
        fprintf(stderr,
                "[apicheck] pyl_str_finalize: non-ASCII result (%u bytes) built from a no-slot allocation\n", n);
        abort();
    }
    s->h.flags = static_cast<uint8_t>(s->h.flags & ~STR_DBG_NO_CP_SLOT);
#endif
    s->len = n;
    s->data[n] = 0;
    if (ascii) {
        s->h.marked |= GC_ASCII;
    } else {
        // 调用方已知码点数：直接写槽（非 ASCII 结果的分配必带槽；槽在对象内随 GC 搬迁）
        pyl_str_cp_hint(s, cplen_hint);
    }
    str_char_store(vm, s);
    return s;
}

// ---------------- 码点定位（码点计数统一走 object.cpp 的 pyl_str_cplen_vm） ----
uint32_t pyl_str_cp_to_byte(Str *s, uint32_t cps) {
    uint32_t n = s->len;
    if (s->h.marked & GC_ASCII)
        return cps < n ? cps : n; // 全 ASCII：码点下标==字节偏移
    const uint8_t *p = (const uint8_t *)s->data;
    uint32_t bo = 0;
    while (cps > 0 && bo < n) {
        if (p[bo] < 0x80)
            bo += 1; // ASCII 快路径
        else {
            uint32_t adv;
            pyl_utf8_get(p + bo, n - bo, &adv);
            bo += adv;
        }
        cps--;
    }
    return bo;
}

// 已知纯 ASCII 的运行期临时串：跳过 str_bytes_are_ascii 扫描，但保持与 pyl_str_new 相同的
// 标识符形自动驻留判据（split/str 结果里的短词命中驻留池，避免重复分配；非 ASCII 源不得调用）。
Str *pyl_str_new_ascii(VM &vm, const char *p, uint32_t n) {
    if (Str *c = str_char_cached(vm, p, n))
        return c;
    if (vm.str_intern_all ? n <= 40 : str_ident_like(p, n)) {
        uint32_t hash = str_hash(p, n);
        if (Str *s = strtab_find(vm, hash, p, n)) {
            gc_revive_interned_str(vm, s);
            str_char_store(vm, s);
            return s;
        }
        if (vm.strtab_cap == 0 || (uint64_t)vm.strtab_used * 4 >= (uint64_t)vm.strtab_cap * 3)
            strtab_grow(vm);
        Str *s = (Str *)gc_alloc_old(vm, T_STR, pyl_str_alloc_size(n, false));
        s->hash = hash;
        s->h.marked |= GC_HASH_OK | GC_ASCII | GC_INTERNED;
        s->len = n;
        if (n)
            memcpy(s->data, p, n);
        s->data[n] = 0;
        uint32_t j = strtab_probe(vm, hash);
        while (vm.strtab[j])
            j = (j + 1) & (vm.strtab_cap - 1);
        vm.strtab[j] = s;
        vm.strtab_used++;
        str_char_store(vm, s);
        return s;
    }
    Str *s = (Str *)gc_alloc_nozero(vm, T_STR, pyl_str_alloc_size(n, false));
    s->hash = 0;
    s->h.marked |= GC_ASCII;
    s->len = n;
    if (n)
        memcpy(s->data, p, n);
    s->data[n] = 0;
    str_char_store(vm, s);
    return s;
}

// 已知纯 ASCII 且无需自动驻留（serialize/json 等解码产物）：跳过 ASCII 扫描与标识符驻留探测，直接建年轻串。
Str *pyl_str_new_ascii_raw(VM &vm, const char *p, uint32_t n) {
    if (Str *c = str_char_cached(vm, p, n))
        return c;
    Str *s = (Str *)gc_alloc_nozero(vm, T_STR, pyl_str_alloc_size(n, false));
    s->hash = 0;
    s->h.marked |= GC_ASCII;
    s->len = n;
    if (n)
        memcpy(s->data, p, n);
    s->data[n] = 0;
    str_char_store(vm, s);
    return s;
}

// 已知含非 ASCII 字节的分段建串：p[0] 高字节即证非标识符形、非 ASCII，跳过 pyl_str_new 的两次扫描与驻留探测。
Str *pyl_str_new_nonascii_seg(VM &vm, const char *p, uint32_t n) {
    if (n == 0 || (vm.str_intern_all && n <= 40))
        return pyl_str_new(vm, p, n, false);
    Str *s = (Str *)gc_alloc_nozero(vm, T_STR, pyl_str_alloc_size(n, true));
    s->hash = 0;
    s->len = n;
    memcpy(s->data, p, n);
    s->data[n] = 0;
    pyl_str_cp_slot_set(s, 0);
    return s;
}

Str *pyl_str_new_single(VM &vm, const char *p, uint32_t n) {
    if (n == 1) {
        unsigned char c = (unsigned char)p[0];
        if (c < 128) {
            if (Str *cs = vm.small_char_strs[c])
                return cs;
            Str *s = (Str *)gc_alloc_nozero(vm, T_STR, pyl_str_alloc_size(1, false));
            s->hash = 0;
            s->h.marked |= GC_ASCII;
            s->len = 1;
            s->data[0] = (char)c;
            s->data[1] = 0;
            str_char_store(vm, s);
            return s;
        }
        return pyl_str_new(vm, p, n, false); // 非法/截断单字节：走容错通用建串
    }
    const bool ascii = false;
    Str *s = (Str *)gc_alloc_nozero(vm, T_STR, pyl_str_alloc_size(n, !ascii));
    s->hash = 0;
    s->len = n;
    if (ascii)
        s->h.marked |= GC_ASCII;
    if (n)
        memcpy(s->data, p, n);
    s->data[n] = 0;
    if (!ascii)
        pyl_str_cp_slot_set(s, 1); // 单个码点
    str_char_store(vm, s);
    return s;
}

// 运行期临时串（拼接/format 产物）：不驻留、不查池——直建（≤40B 强制驻留会撑爆驻留池）。
// 单字节 ASCII 例外：仍走常驻单例，否则迭代/拼小段会产生非规范副本。
Str *pyl_str_raw(VM &vm, const char *p, uint32_t n) {
    if (Str *c = str_char_cached(vm, p, n))
        return c;
    const bool ascii = str_bytes_are_ascii(p, n); // 先判 ASCII 再分配（非 ASCII 带尾部码点长度槽）
    Str *s = (Str *)gc_alloc_nozero(vm, T_STR, pyl_str_alloc_size(n, !ascii));
    s->hash = 0;
    s->len = n;
    if (ascii)
        s->h.marked |= GC_ASCII;
    if (n)
        memcpy(s->data, p, n);
    s->data[n] = 0;
    if (!ascii)
        pyl_str_cp_slot_set(s, 0); // 免清零分配：尾部码点长度槽显式置 0（懒计算）
    str_char_store(vm, s);
    return s;
}

Str *pyl_str_fmt(VM &vm, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[1024];
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0)
        n = 0;
    if (n >= (int)sizeof(buf))
        n = (int)sizeof(buf) - 1;
    return pyl_str_new(vm, buf, (uint32_t)n, false);
}

// ---------------- StrBuf ----
// 缓冲走 payload 块分配器（gc_block_*）：≤512 B 的块落在 OldSpace 的原始块页里，按尺寸类取整
// （16…256 步长 16，其后 320/384/448/512）——申请的就是整块，cap 记整块大小，类内的零头归缓冲
// 自己用；更大的块、pool_off、自定义分配器回落 alloc_fn（realloc 语义不变）。增长策略：首块取
// 容得下当前需求且不小于 64 B 的尺寸类（下限 64 让 1–64 B 的短串一次分配完；下限取 16 实测
// 17–64 B 的串多一次 16→32→64 的增长，repr/格式化慢 8–30%），之后按 max(2 倍旧容量, 需求)
// 再取整到尺寸类。
__attribute__((noinline)) static void sb_grow(VM &vm, StrBuf *sb, uint32_t n) {
    uint64_t want = (uint64_t)sb->len + n;
    if (want > 0x7FFFFFFFull) {
        if (sb->nofail) {
            sb->failed = 1;
            return;
        } // 不抛错扩容（vm.tb）：置失败位，旧块完好
        pyl_error(vm, EXC_OVERFLOW, "string too large");
    }
    uint32_t nc = sb->cap ? sb->cap * 2 : (uint32_t)want; // cap < want ≤ 2^31-1：翻倍不回绕
    if (nc < 64)
        nc = 64; // 首块下限（尺寸类 64）
    if (nc < want)
        nc = (uint32_t)want;
    const uint32_t usable = gc_block_usable_size(vm, nc);
    if (usable)
        nc = usable;
    if (sb->nofail) {
        char *q = (char *)gc_block_grow(vm, sb->p, sb->cap, nc);
        if (!q) {
            sb->failed = 1;
            return;
        }
        sb->p = q;
    } else {
        sb->p = (char *)gc_block_grow_checked(vm, sb->p, sb->cap, nc);
    }
    sb->cap = nc;
}
// 截断标记按"段"复位：failed 且缓冲非空=本段已截断，后续写入丢弃
void StrBuf::need(VM &vm, uint32_t n) {
    if (failed) {
        if (len)
            return;
        failed = 0;
    }
    if ((uint64_t)len + n <= cap)
        return; // 64 位比较：len + n 回绕成小值会误判为无需扩容
    sb_grow(vm, this, n);
}
void StrBuf::put(VM &vm, const char *s, uint32_t n) {
    if (!n)
        return;
    need(vm, n);
    if (failed)
        return;
    memcpy(p + len, s, n);
    len += n;
}
void StrBuf::putc1(VM &vm, char c) {
    need(vm, 1);
    if (failed)
        return;
    p[len++] = c;
}
void StrBuf::printfmt(VM &vm, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[1024];
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0)
        put(vm, buf, (uint32_t)(n < (int)sizeof(buf) ? n : (int)sizeof(buf) - 1));
}
Str *StrBuf::finish(VM &vm, bool intern) {
    Str *s = intern ? pyl_str_new(vm, p ? p : "", len, true) : pyl_str_raw(vm, p ? p : "", len);
    free_buf(vm);
    return s;
}
void StrBuf::free_buf(VM &vm) {
    gc_block_free(vm, p, cap); // 池内块按地址归还给原始块页，其余交 alloc_fn
    p = nullptr;
    len = cap = 0;
}

} // namespace pyl

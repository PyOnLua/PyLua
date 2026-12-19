// u32str_methods.cpp — u32str 方法表：str 的全部 37 个公开方法（含 encode）的码点版——方法名集合与 str 逐一相等。

#include "../nat_args.h"
#include "../pyl.h"
#include <algorithm>
#include <vector>

namespace pyl {

static U32Str *as_u32(VM &vm, Value v, const char *who) {
    if (!v_is_u32str(v))
        pyl_error(vm, EXC_TYPE, "%s: expected u32str, got '%s'", who, pyl_type_name(vm, v));
    return (U32Str *)v_ptr(v);
}

// 文本实参归一：u32str 直指其 data
struct TArg : RootScope { // 临时 u32str 的根由本对象的作用域持有（析构统一回收，不留句柄）
    VM &vm;
    const uint32_t *p = nullptr;
    uint32_t n = 0;
    bool present = true;
    U32Str *tmp = nullptr;
    uint32_t sbuf[U32_STACK_CPS];
    TArg(VM &vm_, Value v, const char *who, bool optional = false) : RootScope(vm_), vm(vm_) {
        if (optional && v_is_none(v)) {
            present = false;
            return;
        }
        if (v_is_u32str(v)) {
            U32Str *u = (U32Str *)v_ptr(v);
            p = u->data;
            n = u->len;
        } else if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
            Str *s = (Str *)v_ptr(v);
            n = pyl_str_cplen_vm(vm, s);
            if (n <= U32_STACK_CPS) {
                u32_decode_str(s, sbuf, n);
                p = sbuf;
            } else {
                tmp = pyl_u32str_from_str(vm, s);
                pin(v_ptrv(tmp));
                p = tmp->data;
            }
        } else {
            pyl_error(vm, EXC_TYPE, "%s: expected str or u32str, got '%s'", who, pyl_type_name(vm, v));
        }
    }
    TArg(const TArg &) = delete;
    TArg &operator=(const TArg &) = delete;
};

// ASCII 空白集（str 同——split/strip 缺省集、isspace 判定域）
static inline bool u32_isws(uint32_t cp) {
    return cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\v' || cp == '\f';
}

// ---- 大小写映射（str 的 case_put 族同语义：full 映射的 UTF-8 结果解回码点） ----
// full 映射最多 3 码点（如 ﬄ→ffl）；写 out（容量 ≥3），返回写个数
static uint32_t put_full(const char *fs, uint32_t fl, uint32_t *out) {
    uint32_t k = 0;
    for (uint32_t j = 0; j < fl && k < 3;) {
        uint32_t adv;
        out[k++] = pyl_utf8_get((const uint8_t *)fs + j, fl - j, &adv);
        j += adv;
    }
    return k;
}
static uint32_t map_upper(uint32_t cp, uint32_t *out) {
    uint32_t fl;
    const char *fs = pyl_uni_upper_full(cp, &fl);
    if (fs)
        return put_full(fs, fl, out);
    out[0] = pyl_uni_upper1(cp);
    return 1;
}
// lower（含 final sigma 语境）：Σ → ς 当且仅当"前有 cased 且后无 cased"
static uint32_t map_lower(uint32_t cp, bool prev_cased, bool has_after, uint32_t *out) {
    if (cp == 0x3A3) {
        out[0] = (prev_cased && !has_after) ? 0x3C2 : 0x3C3;
        return 1;
    }
    uint32_t fl;
    const char *fs = pyl_uni_lower_full(cp, &fl);
    if (fs)
        return put_full(fs, fl, out);
    out[0] = pyl_uni_lower1(cp);
    return 1;
}
// title 专属映射优先，无则 upper（str case_put mode 2 同序）
static uint32_t map_title(uint32_t cp, uint32_t *out) {
    uint32_t fl;
    const char *fs = pyl_uni_title_full(cp, &fl);
    if (fs)
        return put_full(fs, fl, out);
    uint32_t t = pyl_uni_title1(cp);
    if (t != 0xFFFFFFFF) {
        out[0] = t;
        return 1;
    }
    return map_upper(cp, out);
}
static inline bool u32_ignorable(uint32_t cp) { return cp >= 0x300 && cp <= 0x36F; }
// 向后是否还有 cased 字符（final sigma 判定；跳过 0x300-0x36F 组合记号——str 同近似）
static bool has_cased_after(const uint32_t *q, const uint32_t *e) {
    while (q < e) {
        if (pyl_uni_case_cased(*q))
            return true;
        if (!u32_ignorable(*q))
            return false; // 非 ignorable：停
        q++;
    }
    return false;
}

// 单位置映射：mode 0=upper 1=lower 2=title 3=capitalize 4=swapcase。
static uint32_t case_emit(const uint32_t *p, uint32_t n, uint32_t i, int mode, bool prev_cased, uint32_t *out) {
    uint32_t cp = p[i];
    // final sigma 语境只在 Σ 上需要"后文是否还有 cased"；旧版对每个字符都扫后缀 → O(n²)
    bool has_after = (cp == 0x3A3) ? has_cased_after(p + i + 1, p + n) : false;
    uint32_t tmp[3];
    uint32_t *o = out ? out : tmp;
    switch (mode) {
    case 0:
        return map_upper(cp, o);
    case 1:
        return map_lower(cp, prev_cased, has_after, o);
    case 2: // 词首 title（title 专属优先），词内 lower；cased 判定 Unicode 级
        if (!pyl_uni_case_cased(cp)) {
            o[0] = cp;
            return 1;
        }
        return prev_cased ? map_lower(cp, true, has_after, o) : map_title(cp, o);
    case 3: // 首码点 titlecase + 其余 lower（final sigma 语境延续）
        if (i == 0)
            return map_title(cp, o);
        return map_lower(cp, prev_cased, has_after, o);
    default: // swapcase：cased 取反形态（upper→lower；Lt 保持；其余 cased→upper）
        if (pyl_uni_case_isupper(cp))
            return map_lower(cp, prev_cased, has_after, o);
        if (pyl_uni_case_istitle(cp)) {
            o[0] = cp;
            return 1;
        }
        if (pyl_uni_case_cased(cp))
            return map_upper(cp, o);
        o[0] = cp;
        return 1;
    }
}
static U32Str *u32_map_case(VM &vm, const uint32_t *p, uint32_t n, int mode) {
    uint64_t total = 0;
    bool prev_cased = false;
    for (uint32_t i = 0; i < n; i++) {
        total += case_emit(p, n, i, mode, prev_cased, nullptr);
        if (!u32_ignorable(p[i]))
            prev_cased = pyl_uni_case_cased(p[i]);
    }
    U32Str *out = pyl_u32str_alloc(vm, total);
    uint32_t w = 0;
    prev_cased = false;
    for (uint32_t i = 0; i < n; i++) {
        w += case_emit(p, n, i, mode, prev_cased, out->data + w);
        if (!u32_ignorable(p[i]))
            prev_cased = pyl_uni_case_cased(p[i]);
    }
    pyl_u32str_finalize(out, w);
    return out;
}

// ---- strip 家族：mode 1=左 2=右 3=两侧；chars 缺省为 ASCII 空白集 ----
static Value u32_strip_impl(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, int mode) {
    const char *who = mode == 3 ? "strip" : mode == 1 ? "lstrip" : "rstrip";
    if (nargs - 1 > 1)
        pyl_error(vm, EXC_TYPE, "%s expected at most 1 argument, got %d", who, nargs - 1);
    if (kw && kw->elive)
        pyl_error(vm, EXC_TYPE, "%s() takes no keyword arguments", who);
    as_u32(vm, MSELF, "strip");
    Root<Value> pu(vm, MSELF); // TArg 转换可能分配搬迁：按根槽重取 self
    U32Str *u = (U32Str *)v_ptr(pu.get());
    uint32_t b = 0, e = u->len;
    if (MNARG(1) && MARG(1) != VAL_NONE) {
        TArg set(vm, MARG(1), "strip");
        u = (U32Str *)v_ptr(pu.get());
        e = u->len;
        uint32_t small[64];
        std::vector<uint32_t> large;
        const uint32_t *sorted = nullptr;
        uint32_t nset = 0;
        if (set.n <= 64) {
            for (uint32_t i = 0; i < set.n; i++)
                small[i] = set.p[i];
            std::sort(small, small + set.n);
            sorted = small;
            nset = set.n;
        } else {
            large.assign(set.p, set.p + set.n);
            std::sort(large.begin(), large.end());
            sorted = large.data();
            nset = (uint32_t)large.size();
        }
        auto inset = [&](uint32_t cp) { return std::binary_search(sorted, sorted + nset, cp); };
        if (mode & 1)
            while (b < e && inset(u->data[b]))
                b++;
        if (mode & 2)
            while (e > b && inset(u->data[e - 1]))
                e--;
    } else {
        if (mode & 1)
            while (b < e && u32_isws(u->data[b]))
                b++;
        if (mode & 2)
            while (e > b && u32_isws(u->data[e - 1]))
                e--;
    }
    return v_ptrv(pyl_new_u32str(vm, u->data + b, e - b));
}
static Value m_u32_strip(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return u32_strip_impl(vm, args_base, nargs, kw, 3);
}
static Value m_u32_lstrip(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return u32_strip_impl(vm, args_base, nargs, kw, 1);
}
static Value m_u32_rstrip(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return u32_strip_impl(vm, args_base, nargs, kw, 2);
}

static int64_t u32_find_core(const uint32_t *s, int64_t st, int64_t en, const uint32_t *sub, uint32_t sn, bool rev);

// ---- split 家族（str 同语义：sep 版带 maxsplit；空白版 ASCII 空白集） ----
static void u32_split_sep(VM &vm, List *out, const uint32_t *s, uint32_t n, const uint32_t *sep, uint32_t sn,
                          int64_t maxsplit) {
    uint32_t start = 0;
    int64_t cuts = 0;
    while (true) {
        if (maxsplit >= 0 && cuts >= maxsplit) {
            list_push(vm, out, v_ptrv(pyl_new_u32str(vm, s + start, n - start))); // 余段整体入列
            return;
        }
        int64_t found = (uint32_t)start + sn <= n ? u32_find_core(s, start, (int64_t)n, sep, sn, false) : -1;
        if (found < 0) {
            list_push(vm, out, v_ptrv(pyl_new_u32str(vm, s + start, n - start)));
            return;
        }
        list_push(vm, out, v_ptrv(pyl_new_u32str(vm, s + start, (uint32_t)found - start)));
        start = (uint32_t)found + sn;
        cuts++;
    }
}
static void u32_split_ws(VM &vm, List *out, const uint32_t *s, uint32_t n, int64_t maxsplit) {
    uint32_t i = 0;
    int64_t cuts = 0;
    while (i < n) {
        while (i < n && u32_isws(s[i]))
            i++;
        if (i >= n)
            break;
        uint32_t st = i;
        if (maxsplit >= 0 && cuts >= maxsplit) {
            // 已达切分上限：余段整体入列（保留内部与尾部空白）——CPython str.split(None, max)
            if (n > st)
                list_push(vm, out, v_ptrv(pyl_new_u32str(vm, s + st, n - st)));
            return;
        }
        while (i < n && !u32_isws(s[i]))
            i++;
        list_push(vm, out, v_ptrv(pyl_new_u32str(vm, s + st, i - st)));
        cuts++;
    }
}
static void u32_rsplit_sep(VM &vm, List *out, const uint32_t *s, uint32_t n, const uint32_t *sep, uint32_t sn,
                           int64_t maxsplit) {
    // 从右切：逆序收集，达上限后头部余段入列，最后整体反转
    List *rev = pyl_new_list(vm);
    int64_t end = (int64_t)n;
    int64_t cuts = 0;
    while (true) {
        if (maxsplit >= 0 && cuts >= maxsplit) {
            if (end >= 0)
                list_push(vm, rev, v_ptrv(pyl_new_u32str(vm, s, (uint32_t)end)));
            break;
        }
        int64_t found = (end >= (int64_t)sn) ? u32_find_core(s, 0, end, sep, sn, true) : -1;
        if (found < 0) {
            list_push(vm, rev, v_ptrv(pyl_new_u32str(vm, s, (uint32_t)end)));
            break;
        }
        list_push(vm, rev, v_ptrv(pyl_new_u32str(vm, s + found + sn, (uint32_t)(end - found - sn))));
        end = found;
        cuts++;
    }
    for (int64_t i = (int64_t)rev->size - 1; i >= 0; i--)
        list_push(vm, out, rev->items[i]);
}
static void u32_rsplit_ws(VM &vm, List *out, const uint32_t *s, uint32_t n, int64_t maxsplit) {
    List *toks = pyl_new_list(vm);
    int64_t i = (int64_t)n;
    int64_t cuts = 0;
    while (i > 0) {
        while (i > 0 && u32_isws(s[i - 1]))
            i--;
        if (i <= 0)
            break;
        int64_t en = i;
        while (i > 0 && !u32_isws(s[i - 1]))
            i--;
        if (maxsplit >= 0 && cuts == maxsplit) {
            list_push(vm, toks, v_ptrv(pyl_new_u32str(vm, s, (uint32_t)en))); // 头部余段
            break;
        }
        list_push(vm, toks, v_ptrv(pyl_new_u32str(vm, s + i, (uint32_t)(en - i))));
        cuts++;
    }
    for (int64_t k = (int64_t)toks->size - 1; k >= 0; k--)
        list_push(vm, out, toks->items[k]);
}
static Value m_u32_split(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Root<U32Str> pu(vm, as_u32(vm, MSELF, "split")); // TArg 转换可分配搬迁：按根槽重取 self
    Root<List> out(vm, pyl_new_list(vm)); // 构造窗：out 无根跨切片分配（trav_check R5）
    int64_t maxsplit = arg_maxsplit(vm, args_base, nargs, 2);
    TArg sep(vm, MNARG(1) ? MARG(1) : VAL_NONE, "split", true);
    if (!sep.present) {
        NoGCGuard ng(vm);
        U32Str *u = pu.raw(ng);
        u32_split_ws(vm, out.raw(ng), u->data, u->len, maxsplit);
    } else if (sep.n == 0)
        pyl_error(vm, EXC_VALUE, "empty separator");
    else {
        NoGCGuard ng(vm);
        U32Str *u = pu.raw(ng);
        u32_split_sep(vm, out.raw(ng), u->data, u->len, sep.p, sep.n, maxsplit);
    }
    return v_ptrv(out);
}
static Value m_u32_rsplit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Root<U32Str> pu(vm, as_u32(vm, MSELF, "rsplit"));
    Root<List> out(vm, pyl_new_list(vm));
    int64_t maxsplit = arg_maxsplit(vm, args_base, nargs, 2);
    TArg sep(vm, MNARG(1) ? MARG(1) : VAL_NONE, "rsplit", true);
    if (!sep.present) {
        NoGCGuard ng(vm);
        U32Str *u = pu.raw(ng);
        u32_rsplit_ws(vm, out.raw(ng), u->data, u->len, maxsplit);
    } else if (sep.n == 0)
        pyl_error(vm, EXC_VALUE, "empty separator");
    else {
        NoGCGuard ng(vm);
        U32Str *u = pu.raw(ng);
        u32_rsplit_sep(vm, out.raw(ng), u->data, u->len, sep.p, sep.n, maxsplit);
    }
    return v_ptrv(out);
}
static inline bool u32_islinebreak(uint32_t cp) {
    return cp == '\n' || cp == '\r' || cp == '\v' || cp == '\f' || cp == 0x1c || cp == 0x1d || cp == 0x1e ||
           cp == 0x85 || cp == 0x2028 || cp == 0x2029;
}

static Value m_u32_splitlines(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Root<U32Str> pu(vm, as_u32(vm, MSELF, "splitlines"));
    bool keep = MNARG(1) && pyl_truthy(vm, MARG(1));
    Root<List> out(vm, pyl_new_list(vm));
    uint32_t n = pu->len, start = 0;
    bool any = false; // 当前行缓冲非空（str 版判 sb.len——末尾无内容不产空行）
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = pu->data[i];
        if (u32_islinebreak(c)) {
            uint32_t next = i + 1;
            if (c == '\r' && next < n && pu->data[next] == '\n')
                next++;
            uint32_t line_end = keep ? next : i;
            {
                Value lv = v_ptrv(pyl_new_u32str(vm, pu->data + start, line_end - start));
                NoGCGuard ng(vm);
                list_push(vm, out.raw(ng), lv);
            }
            start = next;
            any = false;
            i = next - 1; // for 的 i++ 后落到 next
            continue;
        }
        any = true;
    }
    if (any) {
        Value lv = v_ptrv(pyl_new_u32str(vm, pu->data + start, n - start));
        NoGCGuard ng(vm);
        list_push(vm, out.raw(ng), lv);
    }
    return out.value();
}
static Value m_u32_join(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "join");
    (void)nargs;
    Root<U32Str> pu(vm, as_u32(vm, MSELF, "join"));
    IterGuard ig(vm, MARG(1));              // L3：迭代器+元素双根（__str__ 重入/元素转换分配窗）
    Root<List> parts(vm, pyl_new_list(vm)); // 元素归一产物入根（跨后续迭代分配存活）
    uint64_t total = 0;
    bool first = true;
    Value item;
    while (true) {
        if (!ig.next(&item))
            break;
        Value piece;
        if (v_is_u32str(item)) {
            piece = item;
        } else {
            // str.join 同形：非文本元素经 str 转文本（两型一致的现状行为）
            Str *s = pyl_strvalue(vm, item); // 可重入（实例 __str__）
            U32Str *t = pyl_u32str_from_str(vm, s);
            piece = v_ptrv(t);
        }
        uint32_t pn = ((U32Str *)v_ptr(piece))->len;
        if (!first && pu->len)
            total += pu->len; // 分隔符
        first = false;
        total += pn;
        list_push(vm, parts, piece); // piece 立即入根（list_push 扩容窗内自钉值操作数）
    }
    U32Str *out = pyl_u32str_alloc(vm, total);
    uint32_t w = 0;
    for (uint32_t i = 0; i < parts->size; i++) {
        U32Str *piece = (U32Str *)v_ptr(parts->items[i]);
        if (i && pu->len) {
            memcpy(out->data + w, pu->data, (size_t)pu->len * 4);
            w += pu->len;
        }
        memcpy(out->data + w, piece->data, (size_t)piece->len * 4);
        w += piece->len;
    }
    pyl_u32str_finalize(out, w);
    return v_ptrv(out);
}
// insert_boundaries：每个码点边界（含两端，共 len+1 槽）插 to，count 限插点数（负=全插、0=原串返回）。
static Value m_u32_insert_boundaries(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "insert_boundaries");
    U32Str *u = as_u32(vm, MSELF, "insert_boundaries");
    TArg to(vm, MARG(1), "insert_boundaries"); // str|u32str → (p, n)（栈缓冲或临时入根）
    int64_t count = -1;
    if (MNARG(2) && !v_as_int64(vm, MARG(2), &count))
        pyl_error(vm, EXC_TYPE, "insert_boundaries: count must be int");
    int64_t maxc = count < 0 ? INT64_MAX : count;
    if (maxc <= 0 || to.n == 0)
        return v_ptrv(u);
    int64_t cps = u->len;
    if (maxc > cps + 1)
        maxc = cps + 1;
    U32Str *out = pyl_u32str_alloc(vm, (uint64_t)cps + (uint64_t)to.n * (uint64_t)maxc);
    uint32_t w = 0;
    if (maxc >= 1) {
        memcpy(out->data, to.p, (size_t)to.n * 4); // 头边界（槽 0）
        w += to.n;
    }
    for (int64_t i = 0; i < cps; i++) { // 码点 i 之后的槽 = i+1
        out->data[w++] = u->data[i];
        if (i + 2 <= maxc) {
            memcpy(out->data + w, to.p, (size_t)to.n * 4);
            w += to.n;
        }
    }
    pyl_u32str_finalize(out, w);
    return v_ptrv(out);
}

// ---- find 族（全码点单位；窗 [st,en) 由 find_window_args 钳位） ----
// 空针 = CPython 钳位边界语义：find('')==start / rfind('')==end
static std::vector<uint32_t> u32_kmp_lps(const uint32_t *p, uint32_t m) {
    std::vector<uint32_t> lps(m, 0);
    for (uint32_t i = 1, j = 0; i < m;) {
        while (j > 0 && p[i] != p[j])
            j = lps[j - 1];
        if (p[i] == p[j]) {
            j++;
            lps[i] = j;
        }
        i++;
    }
    return lps;
}
static int64_t u32_find_core(const uint32_t *s, int64_t st, int64_t en, const uint32_t *sub, uint32_t sn, bool rev) {
    if (sn == 0) {
        if (en < st)
            return -1;
        return rev ? en : st;
    }
    if (en - st < (int64_t)sn)
        return -1;
    if (!rev) {
        std::vector<uint32_t> lps = u32_kmp_lps(sub, sn);
        uint32_t j = 0;
        for (int64_t i = st; i < en; i++) {
            while (j > 0 && s[i] != sub[j])
                j = lps[j - 1];
            if (s[i] == sub[j])
                j++;
            if (j == sn)
                return i - (int64_t)(sn - 1);
        }
        return -1;
    }
    std::vector<uint32_t> rp(sn);
    for (uint32_t k = 0; k < sn; k++)
        rp[k] = sub[sn - 1 - k];
    std::vector<uint32_t> lps = u32_kmp_lps(rp.data(), sn);
    uint32_t j = 0;
    for (int64_t i = en - 1; i >= st; i--) {
        while (j > 0 && s[i] != rp[j])
            j = lps[j - 1];
        if (s[i] == rp[j])
            j++;
        if (j == sn)
            return i;
    }
    return -1;
}
static Value m_u32_find(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "find");
    U32Str *u = as_u32(vm, MSELF, "find");
    TArg sub(vm, MARG(1), "find");
    int64_t st, en;
    find_window_args(vm, args_base, nargs, (int64_t)u->len, "find", &st, &en);
    return pyl_int(vm, u32_find_core(u->data, st, en, sub.p, sub.n, false));
}
static Value m_u32_rfind(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "rfind");
    U32Str *u = as_u32(vm, MSELF, "rfind");
    TArg sub(vm, MARG(1), "rfind");
    int64_t st, en;
    find_window_args(vm, args_base, nargs, (int64_t)u->len, "rfind", &st, &en);
    return pyl_int(vm, u32_find_core(u->data, st, en, sub.p, sub.n, true));
}
static Value m_u32_index(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Value r = m_u32_find(vm, args_base, nargs, Handle<Dict>());
    if (v_int(r) < 0)
        pyl_error(vm, EXC_VALUE, "substring not found");
    return r;
}
static Value m_u32_rindex(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Value r = m_u32_rfind(vm, args_base, nargs, Handle<Dict>());
    if (v_int(r) < 0)
        pyl_error(vm, EXC_VALUE, "substring not found");
    return r;
}
static Value m_u32_count(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "count");
    U32Str *u = as_u32(vm, MSELF, "count");
    TArg sub(vm, MARG(1), "count");
    int64_t st, en;
    find_window_args(vm, args_base, nargs, (int64_t)u->len, "count", &st, &en);
    if (en < st)
        return pyl_int(vm, 0);
    if (sub.n == 0)
        return pyl_int(vm, en - st + 1); // CPython：空针=窗内码点数+1
    int64_t cnt = 0;
    int64_t pos = st;
    while (pos + (int64_t)sub.n <= en) {
        int64_t hit = u32_find_core(u->data, pos, en, sub.p, sub.n, false);
        if (hit < 0)
            break;
        cnt++;
        pos = hit + sub.n;
    }
    return pyl_int(vm, cnt);
}

static Value m_u32_replace(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(2, "replace");
    U32Str *u = as_u32(vm, MSELF, "replace");
    TArg from(vm, MARG(1), "replace");
    TArg to(vm, MARG(2), "replace");
    int64_t count = -1;
    if (MNARG(3)) {
        if (!v_as_int64(vm, MARG(3), &count))
            pyl_error(vm, EXC_TYPE, "replace count must be int");
    }
    if (from.n == 0)
        return v_ptrv(u); // 空模式返回原对象（str 现状行为——两型一致）
    const uint32_t *s = u->data;
    uint32_t n = u->len;
    // 两遍定长：先数命中与输出长度，后填充（左起非重叠、至多 count 次——str 同）
    uint64_t outn = n;
    int64_t hits = 0;
    uint32_t pos = 0;
    while ((uint64_t)pos + from.n <= (uint64_t)n && (count < 0 || hits < count)) {
        int64_t found = u32_find_core(s, pos, n, from.p, from.n, false);
        if (found < 0)
            break;
        hits++;
        outn = outn - from.n + to.n;
        pos = (uint32_t)found + from.n;
    }
    U32Str *out = pyl_u32str_alloc(vm, outn);
    uint32_t w = 0, last = 0;
    pos = 0;
    int64_t done = 0;
    while ((uint64_t)pos + from.n <= (uint64_t)n && (count < 0 || done < count)) {
        int64_t found = u32_find_core(s, pos, n, from.p, from.n, false);
        if (found < 0)
            break;
        uint32_t h = (uint32_t)found;
        if (h > last) {
            memcpy(out->data + w, s + last, (size_t)(h - last) * 4);
            w += h - last;
        }
        if (to.n) {
            memcpy(out->data + w, to.p, (size_t)to.n * 4);
            w += to.n;
        }
        last = h + from.n;
        pos = last;
        done++;
    }
    if (last < n) {
        memcpy(out->data + w, s + last, (size_t)(n - last) * 4);
        w += n - last;
    }
    pyl_u32str_finalize(out, w);
    return v_ptrv(out);
}

// startswith/endswith：接受 str | u32str 或其元组（任一命中即真）；窗 [st,en) 码点单位
static bool u32_prefix_match(VM &vm, U32Str *u, Value arg, bool front, int64_t st, int64_t en) {
    bool is_text = v_is_u32str(arg) || (v_is_ptr(arg) && v_ptr(arg)->tt == T_STR);
    if (!is_text)
        return false;
    TArg a(vm, arg, "startswith");
    if ((int64_t)a.n > en - st)
        return false;
    int64_t at = front ? st : en - (int64_t)a.n;
    return memcmp(u->data + at, a.p, (size_t)a.n * 4) == 0;
}
static Value m_u32_startswith(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "startswith");
    U32Str *u = as_u32(vm, MSELF, "startswith");
    Value a = MARG(1);
    int64_t st, en;
    find_window_args(vm, args_base, nargs, (int64_t)u->len, "startswith", &st, &en);
    if (v_is_ptr(a) && v_ptr(a)->tt == T_TUPLE) {
        Tuple *tp = (Tuple *)v_ptr(a);
        for (uint32_t i = 0; i < tp->len; i++) { // nogc: u32_prefix_match 不跑用户代码；元组元素个数有限
            Value e = tp->items[i];
            if (!(v_is_u32str(e) || (v_is_ptr(e) && v_ptr(e)->tt == T_STR)))
                pyl_error(vm, EXC_TYPE, "tuple for startswith must only contain str, not %s", pyl_type_name(vm, e));
            if (u32_prefix_match(vm, u, e, true, st, en))
                return VAL_TRUE;
        }
        return VAL_FALSE;
    }
    {
        TArg t(vm, a, "startswith");
    } // 非 str/u32str 且非 tuple → TypeError
    return u32_prefix_match(vm, u, a, true, st, en) ? VAL_TRUE : VAL_FALSE;
}
static Value m_u32_endswith(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "endswith");
    U32Str *u = as_u32(vm, MSELF, "endswith");
    Value a = MARG(1);
    int64_t st, en;
    find_window_args(vm, args_base, nargs, (int64_t)u->len, "endswith", &st, &en);
    if (v_is_ptr(a) && v_ptr(a)->tt == T_TUPLE) {
        Tuple *tp = (Tuple *)v_ptr(a);
        for (uint32_t i = 0; i < tp->len; i++) { // nogc: 同 startswith
            Value e = tp->items[i];
            if (!(v_is_u32str(e) || (v_is_ptr(e) && v_ptr(e)->tt == T_STR)))
                pyl_error(vm, EXC_TYPE, "tuple for endswith must only contain str, not %s", pyl_type_name(vm, e));
            if (u32_prefix_match(vm, u, e, false, st, en))
                return VAL_TRUE;
        }
        return VAL_FALSE;
    }
    {
        TArg t(vm, a, "endswith");
    }
    return u32_prefix_match(vm, u, a, false, st, en) ? VAL_TRUE : VAL_FALSE;
}
static Value m_u32_removeprefix(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "removeprefix");
    (void)nargs;
    U32Str *u = as_u32(vm, MSELF, "removeprefix");
    TArg p(vm, MARG(1), "removeprefix");
    if (p.n <= u->len && memcmp(u->data, p.p, (size_t)p.n * 4) == 0)
        return v_ptrv(pyl_new_u32str(vm, u->data + p.n, u->len - p.n));
    return v_ptrv(u);
}
static Value m_u32_removesuffix(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "removesuffix");
    (void)nargs;
    U32Str *u = as_u32(vm, MSELF, "removesuffix");
    TArg p(vm, MARG(1), "removesuffix");
    if (p.n <= u->len && memcmp(u->data + u->len - p.n, p.p, (size_t)p.n * 4) == 0)
        return v_ptrv(pyl_new_u32str(vm, u->data, u->len - p.n));
    return v_ptrv(u);
}
static Value u32_partition_impl(VM &vm, uint32_t args_base, int nargs, bool rev) {
    MNEED(1, "partition");
    (void)nargs;
    const char *who = rev ? "rpartition" : "partition";
    U32Str *u = as_u32(vm, MSELF, who);
    TArg sep(vm, MARG(1), who);
    if (sep.n == 0)
        pyl_error(vm, EXC_VALUE, "empty separator");
    int64_t found = u32_find_core(u->data, 0, (int64_t)u->len, sep.p, sep.n, rev);
    const uint32_t *a = nullptr, *b = nullptr, *c = nullptr;
    uint32_t an = 0, bn = 0, cn = 0;
    if (found < 0) { // 未命中：(u, '', '') / ('', '', u)——CPython 同
        if (rev) {
            c = u->data;
            cn = u->len;
        } else {
            a = u->data;
            an = u->len;
        }
    } else {
        a = u->data;
        an = (uint32_t)found;
        b = sep.p;
        bn = sep.n;
        c = u->data + found + sep.n;
        cn = u->len - (uint32_t)found - sep.n;
    }
    // 构造窗（str.partition 同型）：三 fresh 切片互为无根窗——建即钉
    U32Str *p0 = pyl_new_u32str(vm, a, an);
    U32Str *p1 = pyl_new_u32str(vm, b, bn);
    U32Str *p2 = pyl_new_u32str(vm, c, cn);
    Value parts[3] = {v_ptrv(p0), v_ptrv(p1), v_ptrv(p2)};
    return v_ptrv(pyl_new_tuple(vm, parts, 3));
}
static Value m_u32_partition(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return u32_partition_impl(vm, args_base, nargs, false);
}
static Value m_u32_rpartition(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return u32_partition_impl(vm, args_base, nargs, true);
}

// ---- 填充对齐家族（宽度按码点；填充符恰 1 码点；center 左补位 = pad/2 + (pad & width & 1)——与同轮修正后的 str
// 同规则）
static Value m_u32_zfill(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    MNEED(1, "zfill");
    (void)nargs;
    U32Str *u = as_u32(vm, MSELF, "zfill");
    int64_t w;
    if (!v_as_int64(vm, MARG(1), &w))
        pyl_error(vm, EXC_TYPE, "zfill width must be int");
    // P1：w > 4096 静默返原串 → 16 Mi 域内正确填充、超限报错（str 侧 methods.cpp 同改；上限对齐 % 路径 PCT_FIELD_MAX）
    if (w <= (int64_t)u->len)
        return v_ptrv(u);
    if (w > (1 << 24))
        pyl_error(vm, EXC_VALUE, "width too large (max %d)", 1 << 24);
    bool neg = u->len > 0 && (u->data[0] == '-' || u->data[0] == '+');
    uint32_t body = u->len - (neg ? 1 : 0), pad = (uint32_t)(w - (int64_t)u->len);
    U32Str *out = pyl_u32str_alloc(vm, (uint64_t)u->len + pad);
    uint32_t k = 0;
    if (neg)
        out->data[k++] = u->data[0];
    for (uint32_t i = 0; i < pad; i++)
        out->data[k++] = '0';
    memcpy(out->data + k, u->data + (neg ? 1 : 0), (size_t)body * 4);
    pyl_u32str_finalize(out, k + body);
    return v_ptrv(out);
}
static Value u32_just_impl(VM &vm, uint32_t args_base, int nargs, int mode) {
    MNEED(1, mode == 0 ? "ljust" : mode == 1 ? "rjust" : "center");
    // mode: 0 ljust（右补）1 rjust（左补）2 center
    U32Str *u = as_u32(vm, MSELF, "ljust");
    int64_t w;
    if (!v_as_int64(vm, MARG(1), &w))
        pyl_error(vm, EXC_TYPE, "width must be int");
    uint32_t fill = ' ';
    if (MNARG(2)) {
        TArg f(vm, MARG(2), "ljust");
        if (f.n != 1) // 实参校验先于宽度判断（CPython convert_uc4 同序）
            pyl_error(vm, EXC_TYPE, "The fill character must be exactly one character long");
        fill = f.p[0];
    }
    (void)nargs;
    // P1：同上——4096 静默截断改 16 Mi 域 + 超限报错
    if (w <= (int64_t)u->len)
        return v_ptrv(u);
    if (w > (1 << 24))
        pyl_error(vm, EXC_VALUE, "width too large (max %d)", 1 << 24);
    int64_t pad = w - (int64_t)u->len;
    int64_t left = mode == 0 ? 0 : mode == 1 ? pad : pad / 2 + (pad & w & 1);
    U32Str *out = pyl_u32str_alloc(vm, (uint64_t)w);
    uint32_t k = 0;
    for (int64_t i = 0; i < left; i++)
        out->data[k++] = fill;
    memcpy(out->data + k, u->data, (size_t)u->len * 4);
    k += u->len;
    for (int64_t i = 0; i < pad - left; i++)
        out->data[k++] = fill;
    pyl_u32str_finalize(out, k);
    return v_ptrv(out);
}
static Value m_u32_ljust(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return u32_just_impl(vm, args_base, nargs, 0);
}
static Value m_u32_rjust(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return u32_just_impl(vm, args_base, nargs, 1);
}
static Value m_u32_center(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return u32_just_impl(vm, args_base, nargs, 2);
}

// ---- 大小写变换与判定 ----
static Value m_u32_upper(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    U32Str *u = as_u32(vm, MSELF, "upper");
    return v_ptrv(u32_map_case(vm, u->data, u->len, 0));
}
static Value m_u32_lower(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    U32Str *u = as_u32(vm, MSELF, "lower");
    return v_ptrv(u32_map_case(vm, u->data, u->len, 1));
}
static Value m_u32_title(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    U32Str *u = as_u32(vm, MSELF, "title");
    return v_ptrv(u32_map_case(vm, u->data, u->len, 2));
}
static Value m_u32_capitalize(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    U32Str *u = as_u32(vm, MSELF, "capitalize");
    return v_ptrv(u32_map_case(vm, u->data, u->len, 3));
}
static Value m_u32_swapcase(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    U32Str *u = as_u32(vm, MSELF, "swapcase");
    return v_ptrv(u32_map_case(vm, u->data, u->len, 4));
}
// is* 判定（空串恒 False；isdigit/alpha/alnum/space 维持 ASCII 范围——与 str 同；isupper/islower/istitle 为 Unicode
// 码点级）
static Value m_u32_isXX(VM &vm, uint32_t args_base, int nargs, Dict *, int which) {
    (void)nargs;
    U32Str *u = as_u32(vm, MSELF, "isdigit");
    uint32_t n = u->len;
    if (n == 0)
        return VAL_FALSE;
    const uint32_t *p = u->data;
    if (which >= 4) { // 4=isupper 5=islower 7=istitle：码点级
        bool any_cased = false, ok = true, prev_cased = false;
        for (uint32_t i = 0; i < n && ok; i++) {
            uint32_t cp = p[i];
            bool up = pyl_uni_case_isupper(cp);
            bool low = pyl_uni_case_islower(cp);
            bool cased = pyl_uni_case_cased(cp);
            if (cased)
                any_cased = true;
            if (which == 4)
                ok = !low; // 不得出现小写
            else if (which == 5)
                ok = !up; // 不得出现大写
            else {        // istitle：词首 upper/Lt，词内 lower
                if (cased) {
                    bool head = (up || pyl_uni_case_istitle(cp));
                    ok = prev_cased ? low : head;
                    prev_cased = true;
                } else {
                    prev_cased = false;
                }
            }
        }
        if (!any_cased)
            return VAL_FALSE; // 无大小写字符 → False
        return ok ? VAL_TRUE : VAL_FALSE;
    }
    bool ok = true;
    for (uint32_t i = 0; i < n && ok; i++) {
        uint32_t c = p[i];
        bool dig = c >= '0' && c <= '9';
        bool low = c >= 'a' && c <= 'z';
        bool up = c >= 'A' && c <= 'Z';
        bool alpha = low || up;
        switch (which) {
        case 0:
            ok = dig;
            break; // isdigit
        case 1:
            ok = alpha;
            break; // isalpha
        case 2:
            ok = dig || alpha;
            break; // isalnum
        case 3:
            ok = u32_isws(c);
            break; // isspace
        default:
            ok = false;
        }
    }
    return ok ? VAL_TRUE : VAL_FALSE;
}
static Value m_u32_isdigit(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return m_u32_isXX(vm, args_base, nargs, nullptr, 0);
}
static Value m_u32_isalpha(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return m_u32_isXX(vm, args_base, nargs, nullptr, 1);
}
static Value m_u32_isalnum(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return m_u32_isXX(vm, args_base, nargs, nullptr, 2);
}
static Value m_u32_isspace(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return m_u32_isXX(vm, args_base, nargs, nullptr, 3);
}
static Value m_u32_isupper(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return m_u32_isXX(vm, args_base, nargs, nullptr, 4);
}
static Value m_u32_islower(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return m_u32_isXX(vm, args_base, nargs, nullptr, 5);
}
static Value m_u32_istitle(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    return m_u32_isXX(vm, args_base, nargs, nullptr, 7);
}

// isidentifier：镜像词法器标识符规则
static Value m_u32_isidentifier(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    U32Str *u = as_u32(vm, MSELF, "isidentifier");
    uint32_t n = u->len;
    if (n == 0)
        return VAL_FALSE;
    const uint32_t *p = u->data;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t c = p[i];
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80 ||
                  (i > 0 && c >= '0' && c <= '9');
        if (!ok)
            return VAL_FALSE;
    }
    return VAL_TRUE;
}

// ---- format / encode：经 to_str 复用 str 的同语法引擎，产物提升回 u32str / bytes ----
static Value m_u32_format(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    U32Str *u = as_u32(vm, MSELF, "format");
    Root<Value> pu(vm, MSELF); // self 跨 to_str 分配窗
    Str *fmt = pyl_u32str_to_str(vm, u);
    Root<Value> pf(vm, v_ptrv(fmt)); // fmt 跨格式化内部分配/用户 __str__ 重入
    Str *r = str_format_impl(vm, fmt, args_base, nargs, kw);
    return v_ptrv(pyl_u32str_from_str(vm, r));
}
static Value m_u32_encode(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    Value encv, errsv;
    codec_args(vm, args_base, nargs, kw, pyl_str_c(vm, "encode"), &encv, &errsv);
    Root<Value> penc(vm, encv), perrs(vm, errsv);
    Str *enc = (Str *)v_ptr(penc.get());
    U32Str *u = as_u32(vm, MSELF, "encode");
    if (pyl_codec_is_utf8(enc)) {
        // 编码名归一为 UTF-8：码点直写 bytes，省掉"先 to_str 再整串拷贝"的中间 Str
        uint32_t bytes = u32str_utf8_byte_len(u);
        Bytes *b = (Bytes *)gc_alloc(vm, T_BYTES, sizeof(Bytes) + bytes);
        b->hash = 0;
        b->len = bytes;
        uint32_t w = 0;
        for (uint32_t i = 0; i < u->len; i++)
            w += pyl_utf8_enc(b->data + w, u->data[i]);
        return v_ptrv(b);
    }
    Str *s = pyl_u32str_to_str(vm, u);
    return v_ptrv(pyl_codec_encode(vm, s, (Str *)v_ptr(penc.get()), (Str *)v_ptr(perrs.get())));
}

// 扩展方法：文本的 UTF-8 字节数（len() 给码点数；u32str 侧现算，不缓存）
static Value m_u32_byte_len(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)args_base;
    (void)nargs;
    U32Str *u = as_u32(vm, MSELF, "byte_len");
    return pyl_int(vm, (int64_t)u32str_utf8_byte_len(u));
}

// str.translate 的码点版：table 为 dict（int→int/str/None），产物保持 u32str
static Value m_u32_translate(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    if (kw && kw->elive)
        pyl_error(vm, EXC_TYPE, "translate() takes no keyword arguments");
    if (nargs != 2)
        pyl_error(vm, EXC_TYPE, "translate() takes exactly one argument (%d given)", nargs - 1);
    Value selfv = MSELF, tv = MARG(1);
    Root<Value> ps(RootLocalTag{}, vm, selfv), pt(RootLocalTag{}, vm, tv);
    if (!(v_is_ptr(pt.get()) && v_ptr(pt.get())->tt == T_DICT))
        pyl_error(vm, EXC_TYPE, "translate() argument must be a dict");
    U32Str *u = as_u32(vm, ps.get(), "translate");
    std::vector<uint32_t> out;
    out.reserve(u->len);
    auto push_cp = [&](uint32_t cp) {
        if (out.size() > 0xFFFFFFFFull)
            pyl_error(vm, EXC_OVERFLOW, "translate: result too large");
        out.push_back(cp);
    };
    for (uint32_t i = 0; i < u->len; i++) {
        uint32_t cp = u->data[i];
        Dict *td = (Dict *)v_ptr(pt.get());
        Value mv = VAL_UNDEF;
        // 统一走 dict_get（generic 映射表同样查表；M39）
        bool found = dict_get(vm, ::pyl::root_arg(vm, td), pyl_int(vm, (int64_t)cp), &mv);
        if (!found) {
            push_cp(cp);
            continue;
        }
        if (v_is_none(mv))
            continue;
        if (v_is_ptr(mv) && v_ptr(mv)->tt == T_STR) {
            Str *r = (Str *)v_ptr(mv);
            const uint8_t *p = (const uint8_t *)r->data;
            uint32_t j = 0;
            while (j < r->len) {
                uint32_t adv = 1;
                push_cp(pyl_utf8_get(p + j, r->len - j, &adv));
                j += adv ? adv : 1;
            }
            continue;
        }
        if (v_is_ptr(mv) && v_ptr(mv)->tt == T_U32STR) {
            U32Str *r = (U32Str *)v_ptr(mv);
            for (uint32_t j = 0; j < r->len; j++)
                push_cp(r->data[j]);
            continue;
        }
        int64_t ocp = 0;
        if (!v_as_int64(vm, mv, &ocp) || ocp < 0 || ocp > 0x10FFFF)
            pyl_error(vm, EXC_VALUE, "character mapping must be in range(0x110000)");
        push_cp((uint32_t)ocp);
    }
    if (out.size() > 0xFFFFFFFFull)
        pyl_error(vm, EXC_OVERFLOW, "translate: result too large");
    return v_ptrv(pyl_new_u32str(vm, out.data(), (uint32_t)out.size()));
}

// ---- 方法表登记（rt_register_methods 尾部调用；形参名/顺序与 str 逐项对应） ----
void rt_register_u32str_methods(VM &vm) {
    reg_method(vm, PK_U32STR, "upper", m_u32_upper);
    reg_method(vm, PK_U32STR, "lower", m_u32_lower);
    reg_method(vm, PK_U32STR, "strip", m_u32_strip);
    reg_method(vm, PK_U32STR, "lstrip", m_u32_lstrip);
    reg_method(vm, PK_U32STR, "rstrip", m_u32_rstrip);
    reg_method(vm, PK_U32STR, "split", m_u32_split);
    reg_method(vm, PK_U32STR, "rsplit", m_u32_rsplit);
    reg_method(vm, PK_U32STR, "splitlines", m_u32_splitlines);
    reg_method(vm, PK_U32STR, "join", m_u32_join);
    reg_method(vm, PK_U32STR, "insert_boundaries",
               m_u32_insert_boundaries); // 引擎专有：≡CPython s.replace('', to, count)
    reg_method(vm, PK_U32STR, "find", m_u32_find);
    reg_method(vm, PK_U32STR, "rfind", m_u32_rfind);
    reg_method(vm, PK_U32STR, "index", m_u32_index);
    reg_method(vm, PK_U32STR, "rindex", m_u32_rindex);
    reg_method(vm, PK_U32STR, "replace", m_u32_replace);
    reg_method(vm, PK_U32STR, "startswith", m_u32_startswith);
    reg_method(vm, PK_U32STR, "endswith", m_u32_endswith);
    reg_method(vm, PK_U32STR, "removeprefix", m_u32_removeprefix);
    reg_method(vm, PK_U32STR, "removesuffix", m_u32_removesuffix);
    reg_method(vm, PK_U32STR, "partition", m_u32_partition);
    reg_method(vm, PK_U32STR, "rpartition", m_u32_rpartition);
    reg_method(vm, PK_U32STR, "count", m_u32_count);
    reg_method(vm, PK_U32STR, "zfill", m_u32_zfill);
    reg_method(vm, PK_U32STR, "ljust", m_u32_ljust);
    reg_method(vm, PK_U32STR, "rjust", m_u32_rjust);
    reg_method(vm, PK_U32STR, "center", m_u32_center);
    reg_method(vm, PK_U32STR, "title", m_u32_title);
    reg_method(vm, PK_U32STR, "capitalize", m_u32_capitalize);
    reg_method(vm, PK_U32STR, "swapcase", m_u32_swapcase);
    reg_method(vm, PK_U32STR, "isdigit", m_u32_isdigit);
    reg_method(vm, PK_U32STR, "isalpha", m_u32_isalpha);
    reg_method(vm, PK_U32STR, "isalnum", m_u32_isalnum);
    reg_method(vm, PK_U32STR, "isidentifier", m_u32_isidentifier); // 对等补齐
    reg_method(vm, PK_U32STR, "isspace", m_u32_isspace);
    reg_method(vm, PK_U32STR, "isupper", m_u32_isupper);
    reg_method(vm, PK_U32STR, "islower", m_u32_islower);
    reg_method(vm, PK_U32STR, "istitle", m_u32_istitle);
    reg_method(vm, PK_U32STR, "format", m_u32_format);
    reg_method(vm, PK_U32STR, "translate", m_u32_translate);
    reg_method(vm, PK_U32STR, "encode", m_u32_encode);     // → bytes（str.encode 同形）
    reg_method(vm, PK_U32STR, "byte_len", m_u32_byte_len); // 扩展：UTF-8 字节数（现算）
    { // maketrans 与 str 共用同一静态表构造器（纯输入输出，不依赖 self 类型）
        Value sm;
        if (dict_get_str(vm, ::pyl::root_arg(vm, vm.prim_types[PK_STR]->dict), pyl_str_c(vm, "maketrans"), &sm))
            dict_set_str(vm, ::pyl::root_arg(vm, vm.prim_types[PK_U32STR]->dict), pyl_str_c(vm, "maketrans"), sm);
    }
}

} // namespace pyl

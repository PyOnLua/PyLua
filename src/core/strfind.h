// strfind.h — str 子串搜索原语。
#ifndef PYL_STRFIND_H
#define PYL_STRFIND_H

#include "../simd/simd.h"
#include <stdint.h>
#include <string.h>

namespace pyl {
namespace strfind {

// GCC 会把跳转循环里的条件赋值改写成 cmov（RTL if-conversion），而 cmov 的新下标必须等
// "取字节 → 变量移位 → 与"这条链算完，循环被串行化：262 KB 未命中搜索实测 102 µs，保留分支 24 µs
// （CPython 的 MSVC 构建即后者）。带跳转的扫描循环按函数关闭该转换；__builtin_expect 与
// -fno-tree-loop-if-convert 均无效（2026-12-21 实验）。
#if defined(__GNUC__) && !defined(__clang__)
#define STRFIND_KEEP_BRANCH __attribute__((optimize("no-if-conversion")))
#else
#define STRFIND_KEEP_BRANCH
#endif
// Clang 无 optimize("no-if-conversion")，if-conversion 发生在 IR 层：用 __builtin_unpredictable
// 标记循环条件，阻止 select 化（否则 cmov 把下次 i 与满掩码依赖串行化，实测 CJK 计数慢 5×）。
#if defined(__clang__)
#define STRFIND_BRANCH(x) __builtin_unpredictable(x)
#define STRFIND_BARRIER(x) __asm__ __volatile__("" : "+r"(x))
#else
#define STRFIND_BRANCH(x) (x)
#define STRFIND_BARRIER(x) ((void)0)
#endif

// 模式常量（CPython FAST_* 同值）
inline constexpr int FAST_COUNT = 0;
inline constexpr int FAST_SEARCH = 1;
inline constexpr int FAST_RSEARCH = 2;

// ---- 单字符特化（CPython find_char / rfind_char / count_char） ----

// find_char：单字符正向。
inline int64_t find_char(const char *s, int64_t n, char ch) {
    if (n >= 32)
        return ::pyl::simd::find_byte(s, (size_t)n, (uint8_t)ch);
    for (int64_t i = 0; i < n; i++)
        if (s[i] == ch)
            return i;
    return -1;
}

// rfind_char：单字符反向。
inline int64_t rfind_char(const char *s, int64_t n, char ch) {
    if (n >= 16)
        return ::pyl::simd::rfind_byte(s, (size_t)n, (uint8_t)ch);
    for (int64_t i = n - 1; i >= 0; i--)
        if (s[i] == ch)
            return i;
    return -1;
}

inline int64_t count_char(const char *s, int64_t n, char p0, int64_t maxcount) {
    int64_t count = 0;
    for (int64_t i = 0; i < n; i++) {
        if (s[i] == p0) {
            count++;
            if (count == maxcount)
                return maxcount;
        }
    }
    return count;
}

// 无上限特化：循环体无早出口，长串走 SIMD，短串编译器可向量化。
inline int64_t count_char_no_maxcount(const char *s, int64_t n, char p0) {
    if (n >= 32)
        return (int64_t)::pyl::simd::count_byte(s, (size_t)n, (uint8_t)p0);
    int64_t count = 0;
    for (int64_t i = 0; i < n; i++)
        if (s[i] == p0)
            count++;
    return count;
}

// ---- 布隆筛（CPython STRINGLIB_BLOOM_*；位与只看低 6 位，符号不进语义） ----

inline constexpr int BLOOM_WIDTH = 64;
inline uint64_t bloom_add(uint64_t mask, char ch) { return mask | (1ull << ((uint8_t)ch & (BLOOM_WIDTH - 1))); }
inline bool bloom_test(uint64_t mask, char ch) { return mask & (1ull << ((uint8_t)ch & (BLOOM_WIDTH - 1))); }

// ---- Two-Way（Crochemore-Perrin）：词法因子分解 + 周期记忆化窗口 ----

// lex_search（CPython _lex_search）：字典序最大后缀搜索，兼得右半周期。
inline int64_t lex_search(const char *needle, int64_t len_needle, int64_t *return_period, int invert_alphabet) {
    int64_t max_suffix = 0;
    int64_t candidate = 1;
    int64_t k = 0;
    int64_t period = 1; // 右半周期

    while (candidate + k < len_needle) {
        char a = needle[candidate + k];
        char b = needle[max_suffix + k];
        // candidate 后缀是否优于 max_suffix
        if (invert_alphabet ? (b < a) : (a < b)) {
            // 落后于 max_suffix：candidate 起 k+1 个字符非递增，不可能开出最大后缀
            candidate += k + 1;
            k = 0;
            // 自 max_suffix 以来扫过的长度内不存在更小周期
            period = candidate - max_suffix;
        } else if (a == b) {
            if (k + 1 != period) {
                k++; // 相等段继续扫
            } else {
                candidate += period; // 匹满一整个周期，从下一周期起比
                k = 0;
            }
        } else {
            max_suffix = candidate; // 优于 max_suffix，取而代之
            candidate++;
            k = 0;
            period = 1;
        }
    }
    *return_period = period;
    return max_suffix;
}

// factorize（CPython _factorize）
inline int64_t factorize(const char *needle, int64_t len_needle, int64_t *return_period) {
    int64_t cut1, period1, cut2, period2, cut, period;
    cut1 = lex_search(needle, len_needle, &period1, 0);
    cut2 = lex_search(needle, len_needle, &period2, 1);
    if (cut1 > cut2) { // 取更靠后的切割
        period = period1;
        cut = cut1;
    } else {
        period = period2;
        cut = cut2;
    }
    *return_period = period;
    return cut;
}

// 压缩 Boyer-Moore 坏字符表（CPython SHIFT_TYPE/MAX_SHIFT/TABLE_*）
using shift_t = uint8_t;
inline constexpr int64_t SHIFT_MAX = UINT8_MAX;
inline constexpr unsigned TABLE_SIZE_BITS = 6;
inline constexpr unsigned TABLE_SIZE = 1u << TABLE_SIZE_BITS; // 64
inline constexpr uint8_t TABLE_MASK = TABLE_SIZE - 1;         // 63

struct prework { // CPython STRINGLIB(prework)
    const char *needle;
    int64_t len_needle;
    int64_t cut;
    int64_t period;
    int64_t gap;
    int is_periodic;
    shift_t table[TABLE_SIZE];
};

inline void preprocess(const char *needle, int64_t len_needle, prework *p) {
    p->needle = needle;
    p->len_needle = len_needle;
    p->cut = factorize(needle, len_needle, &(p->period));
    // 不变式（CPython assert）：period + cut <= len_needle
    p->is_periodic = (0 == memcmp(needle, needle + p->period, (size_t)p->cut));
    if (!p->is_periodic) {
        // 周期下界
        int64_t a = p->cut > len_needle - p->cut ? p->cut : len_needle - p->cut;
        p->period = a + 1;
    }
    // 末字符与前一等价字符（mod TABLE_SIZE）的间距
    p->gap = len_needle;
    uint8_t last = (uint8_t)needle[len_needle - 1] & TABLE_MASK;
    for (int64_t i = len_needle - 2; i >= 0; i--) {
        uint8_t x = (uint8_t)needle[i] & TABLE_MASK;
        if (x == last) {
            p->gap = len_needle - 1 - i;
            break;
        }
    }
    // 压缩 Boyer-Moore 坏字符表：未出现字符跳 min(m,255)，窗口内出现者跳到末位
    int64_t not_found_shift = len_needle < SHIFT_MAX ? len_needle : SHIFT_MAX;
    for (int64_t i = 0; i < (int64_t)TABLE_SIZE; i++)
        p->table[i] = (shift_t)not_found_shift;
    for (int64_t i = len_needle - not_found_shift; i < len_needle; i++)
        p->table[(uint8_t)needle[i] & TABLE_MASK] = (shift_t)(len_needle - 1 - i);
}

// two_way（CPython _two_way）：主匹配机。
STRFIND_KEEP_BRANCH inline int64_t two_way(const char *haystack, int64_t len_haystack, prework *p) {
    const int64_t len_needle = p->len_needle;
    const int64_t cut = p->cut;
    int64_t period = p->period;
    const char *const needle = p->needle;
    const char *window_last = haystack + len_needle - 1;
    const char *const haystack_end = haystack + len_haystack;
    shift_t *table = p->table;
    const char *window = nullptr; // 两分支先赋值后使用（CPython 原样声明；按 §8 补初始化）

    int64_t gap = p->gap;
    int64_t gap_jump_end = cut + gap < len_needle ? cut + gap : len_needle;
    if (p->is_periodic) {
        int64_t memory = 0;
    periodicwindowloop:
        while (window_last < haystack_end) {
            // 不变式：memory == 0
            for (;;) {
                int64_t shift = table[(uint8_t)(*window_last) & TABLE_MASK];
                window_last += shift;
                if (shift == 0)
                    break;
                if (window_last >= haystack_end)
                    return -1;
            }
        no_shift:
            window = window_last - len_needle + 1;
            // 不变式：window 末字符与 needle 末字符在 TABLE_MASK 下相等
            int64_t i = cut > memory ? cut : memory;
            for (; i < len_needle; i++) {
                if (needle[i] != window[i]) {
                    if (i < gap_jump_end) {
                        // 右半早失配：跳 gap（不变式 gap >= i-cut+1）
                        window_last += gap;
                    } else {
                        // 右半晚失配：跳 i-cut+1（>gap）
                        window_last += i - cut + 1;
                    }
                    memory = 0;
                    goto periodicwindowloop;
                }
            }
            for (i = memory; i < cut; i++) {
                if (needle[i] != window[i]) {
                    // 左半失配：跳 period，记忆已核实的右对齐长度
                    window_last += period;
                    memory = len_needle - period;
                    if (window_last >= haystack_end)
                        return -1;
                    int64_t shift = table[(uint8_t)(*window_last) & TABLE_MASK];
                    if (shift) {
                        // 失配点在 i 下一起点右侧，至少可跳到首字符失配的当量距离
                        int64_t mem_jump = (cut > memory ? cut : memory) - cut + 1;
                        memory = 0;
                        int64_t jump = shift > mem_jump ? shift : mem_jump;
                        window_last += jump;
                        goto periodicwindowloop;
                    }
                    goto no_shift;
                }
            }
            return window - haystack; // 命中
        }
    } else {
        period = gap > period ? gap : period;
    windowloop:
        while (window_last < haystack_end) {
            for (;;) {
                int64_t shift = table[(uint8_t)(*window_last) & TABLE_MASK];
                window_last += shift;
                if (shift == 0)
                    break;
                if (window_last >= haystack_end)
                    return -1;
            }
            window = window_last - len_needle + 1;
            // 不变式：window 末字符与 needle 末字符在 TABLE_MASK 下相等
            int64_t i = cut;
            for (; i < len_needle; i++) {
                if (needle[i] != window[i]) {
                    if (i < gap_jump_end) {
                        window_last += gap; // 右半早失配：跳 gap
                    } else {
                        window_last += i - cut + 1; // 右半晚失配
                    }
                    goto windowloop;
                }
            }
            for (int64_t i = 0; i < cut; i++) {
                if (needle[i] != window[i]) {
                    window_last += period; // 左半失配
                    goto windowloop;
                }
            }
            return window - haystack; // 命中
        }
    }
    return -1;
}

inline int64_t two_way_find(const char *haystack, int64_t len_haystack, const char *needle, int64_t len_needle) {
    prework p;
    preprocess(needle, len_needle, &p);
    return two_way(haystack, len_haystack, &p);
}

inline int64_t two_way_count(const char *haystack, int64_t len_haystack, const char *needle, int64_t len_needle,
                             int64_t maxcount) {
    prework p;
    preprocess(needle, len_needle, &p);
    int64_t index = 0, count = 0;
    while (1) {
        int64_t result = two_way(haystack + index, len_haystack - index, &p);
        if (result == -1)
            return count;
        count++;
        if (count == maxcount)
            return maxcount;
        index += result + len_needle; // 非重叠推进
    }
}

// ---- BMH/布隆主循环（CPython default_find / adaptive_find / default_rfind） ----

STRFIND_KEEP_BRANCH inline int64_t default_find(const char *s, int64_t n, const char *p, int64_t m, int64_t maxcount, int mode) {
    const int64_t w = n - m;
    int64_t mlast = m - 1, count = 0;
    int64_t gap = mlast;
    const char last = p[mlast];
    const char *const ss = &s[mlast];

    uint64_t mask = 0;
    for (int64_t i = 0; i < mlast; i++) {
        mask = bloom_add(mask, p[i]);
        if (p[i] == last)
            gap = mlast - i - 1;
    }
    mask = bloom_add(mask, last);

    // while 写法把原 for 的 i++ 并入各步进（m+1/gap+1/m），热路径只留 2 条跳转：
    // Clang 的 for 布局会给跳过路径多插 2 条无条件 jmp（实测 3× 慢）。语义与原 for(i<=w) 一致。
    int64_t i = 0;
    while (i < w) {
        if (STRFIND_BRANCH(ss[i] == last)) {
            // 候选：末字符对齐后逐位核前缀
            int64_t j;
            for (j = 0; j < mlast; j++) {
                if (s[i + j] != p[j])
                    break;
            }
            if (j == mlast) {
                // 命中
                if (mode != FAST_COUNT)
                    return i;
                count++;
                if (count == maxcount)
                    return maxcount;
                i += m; // 非重叠跳过整针（原 i+increment +mlast，再 +1）
                continue;
            }
            // 失配：下一字符不在针内则整针跳，否则跳 gap
            if (STRFIND_BRANCH(!bloom_test(mask, ss[i + 1]))) {
                STRFIND_BARRIER(i);
                i += m + 1;
            } else {
                i += gap + 1;
            }
            continue;
        }
        // 跳：下一字符不在针内则整针跳
        if (STRFIND_BRANCH(!bloom_test(mask, ss[i + 1]))) {
            STRFIND_BARRIER(i);
            i += m + 1;
        } else {
            i += 1;
        }
    }
    if (i == w && ss[w] == last) { // 尾点（原 i == w 迭代）：无 i+1，只核前缀
        int64_t j;
        for (j = 0; j < mlast; j++) {
            if (s[w + j] != p[j])
                break;
        }
        if (j == mlast) {
            if (mode != FAST_COUNT)
                return w;
            count++;
            if (count == maxcount)
                return maxcount;
        }
    }
    return mode == FAST_COUNT ? count : -1;
}

STRFIND_KEEP_BRANCH inline int64_t adaptive_find(const char *s, int64_t n, const char *p, int64_t m, int64_t maxcount, int mode) {
    const int64_t w = n - m;
    int64_t mlast = m - 1, count = 0;
    int64_t gap = mlast;
    int64_t hits = 0, res;
    const char last = p[mlast];
    const char *const ss = &s[mlast];

    uint64_t mask = 0;
    for (int64_t i = 0; i < mlast; i++) {
        mask = bloom_add(mask, p[i]);
        if (p[i] == last)
            gap = mlast - i - 1;
    }
    mask = bloom_add(mask, last);

    for (int64_t i = 0; i <= w; i++) {
        if (STRFIND_BRANCH(ss[i] == last)) {
            int64_t j;
            for (j = 0; j < mlast; j++) {
                if (s[i + j] != p[j])
                    break;
            }
            if (j == mlast) {
                if (mode != FAST_COUNT)
                    return i;
                count++;
                if (count == maxcount)
                    return maxcount;
                i = i + mlast;
                continue;
            }
            // 部分命中累计：匹配字符数超 m/4 且余量 >2000 时，预测 two_way 的O(m)
            // 预处理成本可回收，中途切换（保证最坏线性）
            hits += j + 1;
            if (hits > m / 4 && w - i > 2000) {
                if (mode == FAST_SEARCH) {
                    res = two_way_find(s + i, n - i, p, m);
                    return res == -1 ? -1 : res + i;
                } else {
                    res = two_way_count(s + i, n - i, p, m, maxcount - count);
                    return res + count;
                }
            }
            if (STRFIND_BRANCH(i + 1 <= w && !bloom_test(mask, ss[i + 1]))) {
                STRFIND_BARRIER(i);
                i = i + m;
            } else
                i = i + gap;
        } else {
            if (STRFIND_BRANCH(i + 1 <= w && !bloom_test(mask, ss[i + 1]))) {
                STRFIND_BARRIER(i);
                i = i + m;
            }
        }
    }
    return mode == FAST_COUNT ? count : -1;
}

STRFIND_KEEP_BRANCH inline int64_t default_rfind(const char *s, int64_t n, const char *p, int64_t m, int64_t maxcount, int mode) {
    (void)maxcount;
    (void)mode;
    // 反向压缩 Boyer-Moore delta1 表：以首字符对齐（针首=窗口首），布隆查前一字符
    uint64_t mask = 0;
    int64_t i, j, mlast = m - 1, skip = m - 1, w = n - m;

    // p[0] 在循环外处理；再处理 pattern[:0:-1]
    mask = bloom_add(mask, p[0]);
    for (i = mlast; i > 0; i--) {
        mask = bloom_add(mask, p[i]);
        if (p[i] == p[0])
            skip = i - 1;
    }

    for (i = w; i >= 0; i--) {
        // 先查末字节（UTF-8/CJK 针首字节常与文本首字节重合，末字节筛选力更强），再查首字节并核中间
        if (STRFIND_BRANCH(s[i + mlast] == p[mlast] && s[i] == p[0])) {
            for (j = mlast - 1; j > 0; j--) {
                if (s[i + j] != p[j])
                    break;
            }
            if (j == 0)
                return i; // 命中（反向首个）
            // 失配：前一字符不在针内则整针跳，否则跳 skip
            if (STRFIND_BRANCH(i > 0 && !bloom_test(mask, s[i - 1]))) {
                STRFIND_BARRIER(i);
                i = i - m;
            } else
                i = i - skip;
        } else {
            if (STRFIND_BRANCH(i > 0 && !bloom_test(mask, s[i - 1]))) {
                STRFIND_BARRIER(i);
                i = i - m;
            }
        }
    }
    return -1;
}

// 短针按码点数判：CPython 的 m < 6 在它“1 字节/码点”的内部表示下就是“不足 6 个码点”。UTF-8 下 2 个汉字
// 是 6 字节，按字节判会被送进 two_way——它在多字节文本上失配后每次只前进 1 字节（实测 0.44 ns/字节，
// default_find 靠布隆跳步 0.089 ns/字节）。只在 6 <= m < 36 时数一遍针里的起始字节（非续字节）。
inline bool needle_short_by_cps(const char *p, int64_t m) {
    if (m < 6 || m >= 36)
        return false;
    int64_t cps = 0;
    for (int64_t i = 0; i < m; i++)
        cps += (((uint8_t)p[i]) & 0xC0) != 0x80;
    return cps < 6;
}

// 单码点 UTF-8 针判定（2–4 字节合法 lead + 精确字节数）；CJK 针尾字节分布均匀，
// 反向搜索用“尾字节 SIMD rfind + 核前缀”可避开逐字节 BMH 的高频首字节误命中。
inline int64_t single_cp_needle_len(const char *p, int64_t m) {
    if (m < 2 || m > 4)
        return 0;
    const uint8_t c = (uint8_t)p[0];
    if (m == 2 && c >= 0xC2 && c <= 0xDF)
        return 2;
    if (m == 3 && c >= 0xE0 && c <= 0xEF)
        return 3;
    if (m == 4 && c >= 0xF0 && c <= 0xF4)
        return 4;
    return 0;
}
inline int64_t rfind_single_cp(const char *s, int64_t n, const char *p, int64_t m) {
    if (n < m)
        return -1;
    const int64_t base = m - 1;
    int64_t end = n; // 尾字节的搜索上界（exclusive），逐候选收缩
    while (end > base) {
        int64_t rel = rfind_char(s + base, end - base, p[m - 1]);
        if (rel < 0)
            return -1;
        const int64_t last = base + rel;
        const int64_t st = last - base;
        bool ok = true;
        for (int64_t k = 0; k < m - 1; k++)
            if (s[st + k] != p[k]) {
                ok = false;
                break;
            }
        if (ok)
            return st;
        end = last;
    }
    return -1;
}

// ---- 入口（CPython FASTSEARCH 分派逻辑） ----

inline int64_t fastsearch(const char *s, int64_t n, const char *p, int64_t m, int64_t maxcount, int mode) {
    if (mode == FAST_COUNT && maxcount == 0)
        return 0; // 计数上限 0 → 计数为 0（返回 -1 是"未找到"；审计-11 L3）
    if (n < m)
        return -1;

    if (m <= 1) {
        if (m <= 0)
            return -1; // 空针：调用方先行处理（CPython 同约）
        if (mode == FAST_SEARCH)
            return find_char(s, n, p[0]);
        if (mode == FAST_RSEARCH)
            return rfind_char(s, n, p[0]);
        if (maxcount == INT64_MAX)
            return count_char_no_maxcount(s, n, p[0]);
        return count_char(s, n, p[0], maxcount);
    }

    if (mode != FAST_RSEARCH) {
        if (mode == FAST_SEARCH && m >= 2 && m <= 64 && n >= 64) {
            return ::pyl::simd::find_substr(s, (size_t)n, p, (size_t)m);
        }
        if (n < 2500 || (m < 100 && n < 30000) || m < 6 || needle_short_by_cps(p, m)) {
            return default_find(s, n, p, m, maxcount, mode);
        } else if ((m >> 2) * 3 < (n >> 2)) {
            // 33% 阈值（防溢出移位形态同 CPython）：针占比足够小时，two_way 的O(m) 预处理成本必然回收
            if (mode == FAST_SEARCH)
                return two_way_find(s, n, p, m);
            return two_way_count(s, n, p, m, maxcount);
        }
        // 其余大针场景走自适应：BMH 起步，部分命中超限即切 two_way 保最坏线性
        return adaptive_find(s, n, p, m, maxcount, mode);
    }
    if (n >= 64 && single_cp_needle_len(p, m) == m)
        return rfind_single_cp(s, n, p, m);
    return default_rfind(s, n, p, m, maxcount, mode);
}

} // namespace strfind
} // namespace pyl

#endif // PYL_STRFIND_H

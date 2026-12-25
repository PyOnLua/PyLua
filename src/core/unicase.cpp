// unicase.cpp — Unicode 大小写映射/判定查询。
#include "../pyl.h"
#include "case_tables.inc"

#include <algorithm>

namespace pyl {

namespace {
// 段表二分：命中返回 delta（或 true），miss 返回哨兵
template <typename SegT> bool seg_lookup(const SegT *segs, size_t n, uint32_t cp, int32_t *delta) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cp < segs[mid].start)
            hi = mid;
        else if (cp >= segs[mid].start + segs[mid].count)
            lo = mid + 1;
        else {
            if (delta)
                *delta = segs[mid].delta;
            return true;
        }
    }
    return false;
}
template <typename SegT> bool flag_lookup(const SegT *segs, size_t n, uint32_t cp) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cp < segs[mid].start)
            hi = mid;
        else if (cp >= segs[mid].start + segs[mid].count)
            lo = mid + 1;
        else
            return true;
    }
    return false;
}
// 例外对二分：命中返回映射目标
template <typename ExcT> bool exc_lookup(const ExcT *exc, size_t n, uint32_t cp, uint32_t *to) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cp < exc[mid].cp)
            hi = mid;
        else if (cp > exc[mid].cp)
            lo = mid + 1;
        else {
            *to = exc[mid].to;
            return true;
        }
    }
    return false;
}
// full 表二分：命中返回 UTF-8 串与长度
template <typename FullT> bool full_lookup(const FullT *tbl, size_t n, uint32_t cp, const char **s, uint32_t *len) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (cp < tbl[mid].cp)
            hi = mid;
        else if (cp > tbl[mid].cp)
            lo = mid + 1;
        else {
            *s = tbl[mid].s;
            *len = tbl[mid].len;
            return true;
        }
    }
    return false;
}
// 快速“码点是否有大小写映射”位图：来自同一套表，按需跳过绝大多数无映射码点（CJK 等）。
constexpr uint32_t kCaseMaxCp = 0x110000;
struct CaseMappedBits {
    uint64_t upper[kCaseMaxCp / 64]{};
    uint64_t lower[kCaseMaxCp / 64]{};
    static void set(uint64_t *b, uint32_t cp) {
        if (cp < kCaseMaxCp)
            b[cp >> 6] |= 1ull << (cp & 63u);
    }
    CaseMappedBits() {
        for (const auto &s : uni_upper_segs)
            for (uint32_t cp = s.start; cp < s.start + s.count; cp++)
                set(upper, cp);
        for (const auto &e : uni_upper_exc)
            set(upper, e.cp);
        for (const auto &e : uni_upper_full)
            set(upper, e.cp);
        for (const auto &s : uni_lower_segs)
            for (uint32_t cp = s.start; cp < s.start + s.count; cp++)
                set(lower, cp);
        for (const auto &e : uni_lower_exc)
            set(lower, e.cp);
        for (const auto &e : uni_lower_full)
            set(lower, e.cp);
    }
};
const CaseMappedBits kCaseMappedBits;
} // namespace

bool pyl_uni_upper_mapped(uint32_t cp) {
    return cp < kCaseMaxCp && ((kCaseMappedBits.upper[cp >> 6] >> (cp & 63u)) & 1u) != 0;
}
bool pyl_uni_lower_mapped(uint32_t cp) {
    return cp < kCaseMaxCp && ((kCaseMappedBits.lower[cp >> 6] >> (cp & 63u)) & 1u) != 0;
}

uint32_t pyl_uni_upper1(uint32_t cp) {
    int32_t d;
    if (seg_lookup(uni_upper_segs, sizeof uni_upper_segs / sizeof uni_upper_segs[0], cp, &d))
        return (uint32_t)((int32_t)cp + d);
    uint32_t to;
    if (exc_lookup(uni_upper_exc, sizeof uni_upper_exc / sizeof uni_upper_exc[0], cp, &to))
        return to;
    return cp;
}
uint32_t pyl_uni_lower1(uint32_t cp) {
    int32_t d;
    if (seg_lookup(uni_lower_segs, sizeof uni_lower_segs / sizeof uni_lower_segs[0], cp, &d))
        return (uint32_t)((int32_t)cp + d);
    uint32_t to;
    if (exc_lookup(uni_lower_exc, sizeof uni_lower_exc / sizeof uni_lower_exc[0], cp, &to))
        return to;
    return cp;
}
uint32_t pyl_uni_title1(uint32_t cp) {
    int32_t d;
    if (seg_lookup(uni_title_segs, sizeof uni_title_segs / sizeof uni_title_segs[0], cp, &d))
        return (uint32_t)((int32_t)cp + d);
    uint32_t to;
    if (exc_lookup(uni_title_exc, sizeof uni_title_exc / sizeof uni_title_exc[0], cp, &to))
        return to;
    return 0xFFFFFFFF; // 无 title 专属映射——调用方回落 upper
}
const char *pyl_uni_upper_full(uint32_t cp, uint32_t *len) {
    const char *s = nullptr; // R12：规范 §8 创建即 nullptr
    if (full_lookup(uni_upper_full, sizeof uni_upper_full / sizeof uni_upper_full[0], cp, &s, len))
        return s;
    return nullptr;
}
const char *pyl_uni_lower_full(uint32_t cp, uint32_t *len) {
    const char *s = nullptr; // R12：规范 §8 创建即 nullptr
    if (full_lookup(uni_lower_full, sizeof uni_lower_full / sizeof uni_lower_full[0], cp, &s, len))
        return s;
    return nullptr;
}
const char *pyl_uni_title_full(uint32_t cp, uint32_t *len) {
    const char *s = nullptr; // R12：规范 §8 创建即 nullptr
    if (full_lookup(uni_title_full, sizeof uni_title_full / sizeof uni_title_full[0], cp, &s, len))
        return s;
    return nullptr;
}
bool pyl_uni_case_isupper(uint32_t cp) {
    return flag_lookup(uni_isupper_segs, sizeof uni_isupper_segs / sizeof uni_isupper_segs[0], cp);
}
bool pyl_uni_case_islower(uint32_t cp) {
    return flag_lookup(uni_islower_segs, sizeof uni_islower_segs / sizeof uni_islower_segs[0], cp);
}
bool pyl_uni_case_istitle(uint32_t cp) {
    return flag_lookup(uni_istitle_segs, sizeof uni_istitle_segs / sizeof uni_istitle_segs[0], cp);
}
bool pyl_uni_case_cased(uint32_t cp) {
    return flag_lookup(uni_cased_segs, sizeof uni_cased_segs / sizeof uni_cased_segs[0], cp);
}
bool pyl_uni_id_start(uint32_t cp) {
    return flag_lookup(uni_id_start_segs, sizeof uni_id_start_segs / sizeof uni_id_start_segs[0], cp);
}
bool pyl_uni_id_continue(uint32_t cp) {
    return flag_lookup(uni_id_cont_segs, sizeof uni_id_cont_segs / sizeof uni_id_cont_segs[0], cp);
}

} // namespace pyl

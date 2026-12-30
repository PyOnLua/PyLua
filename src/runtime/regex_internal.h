#pragma once

#include "../core/strfind.h"
#include "../nat_args.h"
#include "../pyl.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

namespace pyl {


constexpr uint32_t RE_I = 2, RE_S = 4, RE_M = 8;
constexpr uint64_t RE_STEP_LIMIT = 1'000'000;
// 递归深度上限：栈帧主体 snap_inl 已从 512 槽降到 8 槽（组多时改堆分配，见 LookSnap），
// 每层栈开销大幅下降；8000 上限保留以容纳 (ab)+ 这类逐段深递归的合法长输入（审计-11 M14）。
constexpr uint32_t RE_DEPTH_LIMIT = 8000;
// 解析期嵌套深度帽（CPython re._parser MAXDEPTH 同位；3.12 取 200）：解析/发射/AST 析构的递归深度同源于嵌套层级——'
constexpr uint32_t RE_PARSE_MAXDEPTH = 200;
// 发射总量门：单量词限 10 万但嵌套乘积无界——1e6 指令（~12MB prog）远超真实模式，越界即 40
// 字节炸弹型模式（(?:(?:a{100000}){100000})）
constexpr uint32_t RE_PROG_MAX = 1'000'000;

using Bitmap = std::array<uint8_t, 32>;
static void bm_add(Bitmap &b, uint8_t c) { b[c >> 3] |= (uint8_t)(1u << (c & 7)); }
static bool bm_has(const Bitmap &b, uint8_t c) { return (b[c >> 3] >> (c & 7)) & 1u; }
static void bm_fill(Bitmap &b) {
    for (int i = 0; i < 32; i++)
        b[i] = 0xFF;
}

// 审计-15 H-28/H-30：str 模式字符类按 Unicode 码点区间表示（bytes 模式继续用 256 位图）。
using CPRange = std::pair<uint32_t, uint32_t>;
using CPRanges = std::vector<CPRange>;
static void cp_ranges_normalize(CPRanges &v) {
    if (v.empty())
        return;
    std::sort(v.begin(), v.end());
    size_t w = 0;
    for (size_t i = 0; i < v.size(); i++) {
        CPRange r = v[i];
        if (w > 0 && r.first <= v[w - 1].second + 1 && v[w - 1].second != 0xFFFFFFFFu) {
            if (r.second > v[w - 1].second)
                v[w - 1].second = r.second;
        } else {
            v[w++] = r;
        }
    }
    v.resize(w);
}
static void cp_ranges_complement(CPRanges &v) {
    cp_ranges_normalize(v);
    CPRanges out;
    uint32_t next = 0;
    for (const CPRange &r : v) {
        if (next < r.first)
            out.push_back({next, r.first - 1});
        if (r.second >= 0x10FFFFu) {
            next = 0x110000u;
            break;
        }
        next = r.second + 1;
    }
    if (next <= 0x10FFFFu)
        out.push_back({next, 0x10FFFFu});
    v.swap(out);
}
static bool cp_ranges_has(const CPRanges &v, uint32_t cp) {
    size_t lo = 0, hi = v.size();
    while (lo < hi) {
        size_t mid = (lo + hi) >> 1;
        if (cp < v[mid].first)
            hi = mid;
        else if (cp > v[mid].second)
            lo = mid + 1;
        else
            return true;
    }
    return false;
}
// 由码点区间生成首字节候选位图：含非 ASCII 时置全集（安全退化，has_first_set 自动关闭）。
static void bm_from_cp_ranges(const CPRanges &rs, Bitmap &bm) {
    bm = Bitmap{};
    for (const CPRange &r : rs) {
        if (r.second > 127) {
            bm_fill(bm);
            return;
        }
        for (uint32_t c = r.first; c <= r.second; c++)
            bm_add(bm, (uint8_t)c);
    }
}

// ---------------- AST ----
struct RNode {
    enum K : uint8_t {
        CHAR,
        CLASS,
        ANY,
        SEQ,
        ALT,
        GROUP,
        REPEAT,
        BOL,
        EOL,
        BOI,
        EOI,
        EOI_NL,
        WB,
        NWB,
        BACKREF,
        LOOK,
        COND
    } k;
    uint32_t a = 0;                    // CHAR: 字节/码点；GROUP/BACKREF/COND: 组号；LOOK: 种类位（1负向 2后顾）
    Bitmap bm{};                       // CLASS（bytes 位图 / str 首字节保守集合）
    CPRanges ranges;                   // CLASS（str 模式码点区间；已归一，否定已取补）
    std::vector<RNode> kids;           // SEQ: 串联；ALT: 分支；GROUP/REPEAT/LOOK: 单子
    uint32_t mn = 0, mx = 0xFFFFFFFFu; // REPEAT
    bool lazy = false;
    RNode() = default;
    explicit RNode(K kk) : k(kk) {}
};

struct RegexProg {
    std::vector<uint8_t> code_op;
    std::vector<uint32_t> code_x, code_y;
    std::vector<Bitmap> classes;
    std::vector<CPRanges> class_ranges;                  // 与 classes 同索引；非空 = str 模式按码点区间匹配
    bool is_bytes_pattern = true;                        // 模式是 bytes：字符类/点号按字节而非码点
    std::vector<RegexProg> subs;                         // 前后顾子程序（共享组编号空间与 caps）
    std::vector<std::pair<std::string, uint32_t>> names; // 命名组 名→组号
    uint32_t ngroups = 0;
    uint32_t flags = 0;
    uint32_t min_len = 0;        // 任何匹配至少消费的字节数（反向引用/断言/条件组按 0 计：下界）
    std::vector<uint8_t> prefix; // 每个匹配必以之开头的字面前缀（可空）
    Bitmap first_set{};          // 无前缀时的首字节候选集
    bool has_first_set = false;
    bool literal = false;     // 整个模式是纯字面量且无捕获组：search 免进匹配器
    uint32_t fixed_len = 0;   // 定长模式：每次匹配消费的字节数（is_fixed）
    bool is_fixed = false;    // 后顾据此直算唯一起点，免逐位置枚举 O(n²)
    uint32_t max_len = 0;     // 变宽后顾的最大消费字节数上界（has_max_len 时有效）
    bool has_max_len = false; // 无界（反向引用/条件组/开放量词）时为 false
    // 预算模式：false = 搜索总额预算（无零宽结构的模式，单起点成本有界）
    bool per_start_reset = true;
};

enum ROp : uint8_t {
    R_CHAR,
    R_CLASS,
    R_ANY,
    R_SPLIT,
    R_JMP,
    R_SAVE,
    R_BOL,
    R_EOL,
    R_BOI,
    R_EOI,
    R_EOI_NL,
    R_WB,
    R_NWB,
    R_BACKREF,
    R_LOOK,
    R_ANYALL,
    R_MATCH,
    R_COND,
    R_REP,
    R_MARK,
    R_PROGRESS, // 体可能为空的星形循环：记入口位置 / 出口位置没动即判失败（空迭代即停）
};


struct SubjV {
    const char *p;
    uint32_t n;
    bool is_b;
    bool is_ascii = false;
};

Value re_compile_wrapped(VM &vm, Value pat, uint32_t flags);
void re_free_prog(void *prog);

bool re_search_from(VM &vm, const RegexProg &prog, const SubjV &s, uint32_t start, int32_t *caps);
SubjV subj_view(VM &vm, Value v, const char *who);
void subj_check_mix(VM &vm, Regex *re, Value subj);
Value subj_slice(VM &vm, Value subj, int32_t a, int32_t b);
Value subj_empty(VM &vm, bool is_b);
Value make_match(VM &vm, Regex *re, Value subject, const int32_t *caps, int32_t pos = 0, int32_t endpos = -1);
Value re_do_match(VM &vm, Regex *re, Value subj, int mode, uint32_t pos, uint32_t endpos);
Value match_group_val(VM &vm, ReMatch *m, uint32_t g);
bool match_group_index(VM &vm, ReMatch *m, Value v, uint32_t *out);

template <typename F> static void re_iter_all(VM &vm, Regex *re, const SubjV &sv, const F &fn) {
    const RegexProg *prog = (const RegexProg *)re->prog;
    std::vector<int32_t> caps(2 * (prog->ngroups + 1));
    uint32_t pos = 0;
    while (pos <= sv.n) {
        if (!re_search_from(vm, *prog, sv, pos, caps.data()))
            break;
        uint32_t m0 = (uint32_t)caps[0];
        uint32_t m1 = caps[1] >= (int32_t)m0 ? (uint32_t)caps[1] : m0;
        if (!fn(caps.data(), prog->ngroups))
            break;
        if (m1 == m0) {
            pos = m1 + 1;
            if (!sv.is_b)
                while (pos < sv.n && ((unsigned char)sv.p[pos] & 0xC0) == 0x80)
                    pos++;
        } else
            pos = m1;
    }
}

} // namespace pyl

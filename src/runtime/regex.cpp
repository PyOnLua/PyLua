// regex.cpp — re 模块：自研回溯正则引擎（零外部依赖、无异常）。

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

Value re_compile_wrapped(VM &vm, Value pat, uint32_t flags);

namespace {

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

// ---------------- 解析 ----
// 内联标志预扫描：(?ims) 为全局，须位于模式开头（CPython 3.12 语义；连续多个全局组允许）。
static uint32_t prescan_inline_flags(const char *p, uint32_t n, uint32_t base, bool *err, std::string *errmsg) {
    uint32_t f = base;
    uint32_t i = 0;
    bool at_start = true; // 迄今仅出现全局标志组
    while (i < n) {
        char c = p[i];
        if (c == '\\') {
            i += 2;
            at_start = false;
            continue;
        }
        if (c == '(' && i + 2 < n && p[i + 1] == '?' && p[i + 2] == '#') { // (?#…) 注释：整体跳过
            // 注释既不视为"已出现非标志内容"，也不能忽略其内部字符——旧实现不跳过注释，
            // 注释里的 "(?i)" 会被误当全局组、注释里的 '[' 会吞掉后面的全局组（双向误判）。
            i += 3;
            while (i < n && p[i] != ')')
                i++;
            if (i < n)
                i++; // 收掉 ')'
            continue;
        }
        if (c == '[') { // 跳过字符类
            i++;
            if (i < n && p[i] == '^')
                i++;
            if (i < n && p[i] == ']')
                i++;
            while (i < n && p[i] != ']') {
                if (p[i] == '\\')
                    i++;
                i++;
            }
            i++;
            at_start = false;
            continue;
        }
        if (c == '(' && i + 2 < n && p[i + 1] == '?') {
            uint32_t j = i + 2;
            uint32_t lf = 0;
            bool any = false;
            while (j < n && (p[j] == 'i' || p[j] == 'm' || p[j] == 's')) {
                lf |= p[j] == 'i' ? RE_I : p[j] == 'm' ? RE_M : RE_S;
                any = true;
                j++;
            }
            if (any && j < n && p[j] == ')') {
                if (!at_start) {
                    *err = true;
                    *errmsg = "global flags not at the start of the expression";
                    return f;
                }
                f |= lf;
                i = j + 1;
                continue; // 连续全局组仍视为开头
            }
            at_start = false;
            i++;
            continue;
        }
        at_start = false;
        i++;
    }
    return f;
}

struct RParser {
    const char *p;
    uint32_t n, pos = 0;
    uint32_t ngroups = 0;
    uint32_t pdepth = 0; // parse_atom 活递归深度（P0：嵌套护栏）
    uint32_t flags;      // 外部 flags 参数
    uint32_t cur_flags;  // 当前作用域生效 flags（全局内联并入；(?i:...) 压栈切换）
    bool ok = true;
    std::string err;
    std::vector<std::pair<std::string, uint32_t>> names; // 命名组
    Bitmap pre_d{}, pre_w{}, pre_s{};
    bool is_bytes = true;

    RParser(const char *pat, uint32_t len, uint32_t fl, bool bytes_pattern)
        : p(pat), n(len), flags(fl), is_bytes(bytes_pattern) {
        bool ps_err = false;
        std::string ps_msg;
        cur_flags = prescan_inline_flags(pat, len, fl, &ps_err, &ps_msg);
        if (ps_err) {
            ok = false;
            err = ps_msg;
        }
        for (int c = '0'; c <= '9'; c++)
            bm_add(pre_d, (uint8_t)c);
        for (int c = 0; c < 256; c++)
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')
                bm_add(pre_w, (uint8_t)c);
        bm_add(pre_s, ' ');
        bm_add(pre_s, '\t');
        bm_add(pre_s, '\n');
        bm_add(pre_s, '\r');
        bm_add(pre_s, '\f');
        bm_add(pre_s, '\v');
    }

    // 作用域 flags 下 CHAR 的 ASCII 折叠（解析期烘焙，发射器不再折）
    void fold_char_node(RNode &nd) {
        if (!(cur_flags & RE_I))
            return;
        Bitmap bm{};
        bm_add(bm, (uint8_t)nd.a);
        bm_add(bm, (uint8_t)tolower((unsigned char)nd.a));
        bm_add(bm, (uint8_t)toupper((unsigned char)nd.a));
        nd.k = RNode::CLASS;
        nd.bm = bm;
        if (!is_bytes) {
            nd.ranges.clear();
            nd.ranges.push_back({nd.a, nd.a});
            nd.ranges.push_back({(uint32_t)tolower((unsigned char)nd.a), (uint32_t)tolower((unsigned char)nd.a)});
            nd.ranges.push_back({(uint32_t)toupper((unsigned char)nd.a), (uint32_t)toupper((unsigned char)nd.a)});
            cp_ranges_normalize(nd.ranges);
        }
    }
    void make_char_node(RNode &out, uint32_t cp) {
        if (is_bytes || cp < 0x80) {
            out.k = RNode::CHAR;
            out.a = cp;
            return;
        }
        out.k = RNode::CLASS;
        out.ranges.clear();
        out.ranges.push_back({cp, cp});
        out.bm = Bitmap{};
        bm_from_cp_ranges(out.ranges, out.bm);
    }

    bool fail(const std::string &m) {
        if (ok) {
            err = m;
            ok = false;
        }
        return false;
    }
    bool fail(const char *m) { return fail(std::string(m)); }

    int peekc(int off = 0) { return pos + off < n ? (unsigned char)p[pos + off] : -1; }
    bool eat(char c) {
        if (peekc() == c) {
            pos++;
            return true;
        }
        return false;
    }

    bool parse(RNode &root) {
        root.k = RNode::SEQ;
        if (!alt(root))
            return false;
        if (pos < n) {
            if (p[pos] == ')')
                return fail("unbalanced parenthesis");
            return fail(std::string("unexpected character '") + (char)p[pos] + "'");
        }
        return true;
    }

    bool alt(RNode &out_seq) {
        RNode first(RNode::SEQ);
        if (!seq(first))
            return false;
        if (peekc() != '|') {
            out_seq = std::move(first);
            return true;
        }
        RNode alt_n(RNode::ALT);
        alt_n.kids.push_back(std::move(first));
        while (eat('|')) { // nogc: 正则编译器不跑用户代码（分类器保守判重入）
            RNode b(RNode::SEQ);
            if (!seq(b))
                return false;
            alt_n.kids.push_back(std::move(b));
        }
        out_seq = std::move(alt_n);
        return true;
    }

    bool seq(RNode &out_seq) {
        while (ok) { // nogc: 正则编译器不跑用户代码（分类器保守判重入）
            int c = peekc();
            if (c == -1 || c == '|' || c == ')')
                return true;
            if (!repeat(out_seq))
                return false;
        }
        return false;
    }

    static bool node_consumes(const RNode &nd) { // 量词作用对象须可能消费输入
        switch (nd.k) {
        case RNode::CHAR:
        case RNode::CLASS:
        case RNode::ANY:
        case RNode::BACKREF:
            return true; // 反向引用消费（组参与时）
        case RNode::SEQ:
        case RNode::ALT:
            for (auto &k : nd.kids)
                if (node_consumes(k))
                    return true;
            return false;
        case RNode::GROUP:
            return !nd.kids.empty() && node_consumes(nd.kids[0]);
        case RNode::REPEAT:
            return nd.mx != 0;
        default:
            return false; // 锚点/前后顾零宽（量词作用其上按不支持报错）
        }
    }

    bool repeat(RNode &out_seq) {
        RNode atom;
        if (!parse_atom(atom))
            return false;
        int q = peekc();
        if (q != '*' && q != '+' && q != '?' && q != '{') {
            out_seq.kids.push_back(std::move(atom));
            return true;
        }
        if (!node_consumes(atom))
            return fail("nothing to repeat");
        pos++;
        uint32_t mn = 0, mx = 0xFFFFFFFFu;
        if (q == '+')
            mn = 1;
        else if (q == '?')
            mx = 1;
        else if (q == '{') {
            if (!parse_counts(&mn, &mx))
                return false;
        }
        bool lazy = peekc() == '?';
        if (lazy)
            pos++;
        RNode rep(RNode::REPEAT);
        rep.mn = mn;
        rep.mx = mx;
        rep.lazy = lazy;
        rep.kids.push_back(std::move(atom));
        out_seq.kids.push_back(std::move(rep));
        return true;
    }

    bool parse_counts(uint32_t *mn, uint32_t *mx) {
        uint32_t a = 0, b = 0;
        bool has = false;
        while (peekc() >= '0' && peekc() <= '9') {
            a = a * 10 + (uint32_t)(p[pos++] - '0');
            has = true;
            if (a > 100000)
                return fail("repetition count too large");
        }
        // 下限可省略：a{,2} 即 a{0,2}
        if (!has && peekc() != ',')
            return fail("invalid repeat count");
        if (eat(',')) {
            if (peekc() == '}')
                *mx = 0xFFFFFFFFu;
            else {
                while (peekc() >= '0' && peekc() <= '9') {
                    b = b * 10 + (uint32_t)(p[pos++] - '0');
                    if (b > 100000)
                        return fail("repetition count too large");
                }
                *mx = b;
            }
        } else
            *mx = a;
        if (!eat('}'))
            return fail("invalid repeat count");
        if (*mx != 0xFFFFFFFFu && *mx < a)
            return fail("min repeat greater than max repeat");
        *mn = a;
        return true;
    }

    // 嵌套护栏：计活递归深度——顺序原子进出配对不累计，仅嵌套组/前后顾/注释链累计；发射器 node 与 RNode
    // 析构的递归深度同受此帽约束
    bool parse_atom(RNode &out) {
        if (++pdepth > RE_PARSE_MAXDEPTH) {
            pdepth--;
            return fail("sorry, too many nested parentheses");
        }
        bool r = parse_atom_impl(out);
        pdepth--;
        return r;
    }
    bool parse_atom_impl(RNode &out) {
        int c = peekc();
        if (c == '(') {
            pos++;
            int c1 = peekc();
            if (c1 == '?') {
                int c2 = peekc(1);
                // (?:...) 非捕获
                if (c2 == ':') {
                    pos += 2;
                    return group_body(out, 0, false);
                }
                // (?=…) (?!…) 前瞻
                if (c2 == '=' || c2 == '!') {
                    pos += 2;
                    return look_body(out, c2 == '!' ? 1 : 0);
                }
                // (?<=…) (?<!…) 后顾
                if (c2 == '<' && (peekc(2) == '=' || peekc(2) == '!')) {
                    pos += 3;
                    return look_body(out, peekc(-1) == '!' ? 3 : 2);
                }
                // (?P<name>…) / (?P=name)
                if (c2 == 'P') {
                    int c3 = peekc(2);
                    if (c3 == '<') {
                        pos += 3;
                        return named_group(out);
                    }
                    if (c3 == '=') {
                        pos += 3;
                        return named_backref(out);
                    }
                    return fail("unknown extension ?P…");
                }
                // (?(id)yes|no) 条件组：组参与（曾匹配）→ yes，否则 no
                if (c2 == '(') {
                    pos += 2; // ?(
                    uint32_t gid = 0;
                    if (peekc() >= '1' && peekc() <= '9') {
                        uint64_t g64 = 0;
                        while (peekc() >= '0' && peekc() <= '9') {
                            g64 = g64 * 10 + (uint64_t)(p[pos++] - '0');
                            if (g64 > ngroups)
                                return fail("invalid group reference in conditional");
                        }
                        gid = (uint32_t)g64;
                    } else { // 命名组（须已定义——CPython 语义）
                        std::string nm;
                        while (peekc() != -1 && peekc() != ')' && nm.size() < 64)
                            nm.push_back((char)p[pos++]);
                        bool found = false;
                        for (auto &np : names)
                            if (np.first == nm) {
                                gid = np.second;
                                found = true;
                                break;
                            }
                        if (!found)
                            return fail("unknown group name in conditional (?(name)…)");
                    }
                    if (!eat(')'))
                        return fail("missing ) after group reference");
                    out.k = RNode::COND;
                    out.a = gid;
                    RNode yes(RNode::SEQ), no(RNode::SEQ);
                    if (!seq(yes))
                        return false; // yes 分支（顶层 '|' 属 no 分隔——CPython 语法）
                    if (eat('|')) {
                        if (!seq(no))
                            return false;
                    }
                    if (!eat(')'))
                        return fail("missing ), unterminated conditional");
                    out.kids.push_back(std::move(yes));
                    out.kids.push_back(std::move(no));
                    return true;
                }
                if (c2 == '#') {
                    pos += 2; // ?#
                    while (peekc() != -1 && peekc() != ')')
                        pos++;
                    if (peekc() != ')')
                        return fail("missing ), unterminated comment");
                    pos++;               // ')'
                    if (peekc() == -1 || peekc() == '|' || peekc() == ')') { // 注释耗尽或到达分支/组尾：零宽真
                        out.k = RNode::SEQ;
                        return true;
                    }
                    return parse_atom(out); // 继续取后续原子
                }
                // (?ims:…) 作用域标志 / (?ims) 全局内联（预扫描已并入，此处跳过）
                {
                    uint32_t save = pos;
                    pos += 1; // 消费 '?'（'
                    uint32_t lf = 0;
                    bool anyf = false;
                    while (peekc() == 'i' || peekc() == 'm' || peekc() == 's') {
                        int fc = p[pos++];
                        lf |= fc == 'i' ? RE_I : fc == 'm' ? RE_M : RE_S;
                        anyf = true;
                    }
                    if (anyf && peekc() == ':') { // 作用域：压栈
                        pos++;
                        uint32_t saved = cur_flags;
                        cur_flags |= lf;
                        bool r = group_body(out, 0, false);
                        cur_flags = saved;
                        return r;
                    }
                    if (anyf && peekc() == ')') { // 全局：零宽真（flags 已预扫描并入）
                        pos++;
                        out.k = RNode::SEQ; // 空序列 = 恒真零宽
                        return true;
                    }
                    pos = save; // 非标志形式，回退按错误处理
                    return fail("unknown extension (?…");
                }
            }
            if (ngroups >= 65535)
                return fail("too many capturing groups");
            return group_body(out, ++ngroups, true); // 普通捕获组
        }
        if (c == '[') {
            pos++;
            return parse_class(out);
        }
        if (c == '.') {
            pos++;
            out.k = (cur_flags & RE_S) ? RNode::ANY : RNode::ANY; // DOTALL 在发射器按 flags 分流
            out.a = (cur_flags & RE_S) ? 1 : 0;
            return true;
        }
        if (c == '^') {
            pos++;
            out.k = (cur_flags & RE_M) ? RNode::BOL : RNode::BOI;
            return true;
        }
        if (c == '$') {
            pos++;
            out.k = (cur_flags & RE_M) ? RNode::EOL : RNode::EOI_NL;
            return true;
        }
        if (c == '\\') {
            pos++;
            if (!parse_escape(out, false))
                return false;
            if (out.k == RNode::CHAR && !is_bytes && out.a >= 0x80)
                make_char_node(out, out.a);
            if (out.k == RNode::CHAR)
                fold_char_node(out); // \xNN 等转义与普通字面量同受 re.I 折叠
            return true;
        }
        if (c == '*' || c == '+' || c == '?')
            return fail(std::string("nothing to repeat at '") + (char)c + "'");
        // 非 ASCII 字面量（str 模式）：收成单码点字符类原子，量词/回溯以码点为单位。
        if ((unsigned char)c >= 0x80 && !is_bytes) {
            uint32_t adv = 1;
            uint32_t cp = pyl_utf8_decode_tolerant(p + pos, p + n, &adv);
            if (adv >= 2) {
                make_char_node(out, cp);
                pos += adv;
                return true;
            }
        }
        if ((unsigned char)c >= 0x80) {
            // bytes 模式等其它情况：保留逐字节匹配语义。
            const unsigned char uc = (unsigned char)c;
            const uint32_t need = (uc & 0xE0) == 0xC0 ? 2 : (uc & 0xF0) == 0xE0 ? 3 : (uc & 0xF8) == 0xF0 ? 4 : 0;
            bool valid = need >= 2 && pos + need <= n;
            for (uint32_t k = 1; valid && k < need; k++)
                if (((unsigned char)p[pos + k] & 0xC0) != 0x80)
                    valid = false;
            if (valid) {
                RNode seq(RNode::SEQ);
                for (uint32_t k = 0; k < need; k++) {
                    RNode ch(RNode::CHAR);
                    ch.a = (unsigned char)p[pos + k];
                    seq.kids.push_back(std::move(ch));
                }
                pos += need;
                out = std::move(seq);
                return true;
            }
        }
        pos++;
        out.k = RNode::CHAR;
        out.a = (uint32_t)c;
        fold_char_node(out); // I 作用域下烘焙为三形类
        return true;
    }

    // 组体（gidx=0 为非捕获）；')' 由调用方已消费 "(?" 形式后在此收尾
    bool group_body(RNode &out, uint32_t gidx, bool capture) {
        RNode body(RNode::SEQ);
        if (!alt(body))
            return false;
        if (!eat(')'))
            return fail("missing ), unterminated subpattern");
        if (capture) {
            out.k = RNode::GROUP;
            out.a = gidx;
            out.kids.push_back(std::move(body));
        } else {
            out = std::move(body);
        }
        return true;
    }

    // 前后顾体：kind 0(?=) 1(?!) 2(?<=) 3(?<!)
    bool look_body(RNode &out, uint32_t kind) {
        RNode body(RNode::SEQ);
        if (!alt(body))
            return false;
        if (!eat(')'))
            return fail("missing ), unterminated subpattern");
        out.k = RNode::LOOK;
        out.a = kind;
        out.kids.push_back(std::move(body));
        return true;
    }

    bool named_group(RNode &out) { // "(?P<" 已消费
        std::string name;
        while (peekc() != '>' && peekc() != -1)
            name.push_back((char)p[pos++]);
        if (!eat('>') || name.empty())
            return fail("bad character in group name");
        for (char ch : name)
            if (!(isalnum((unsigned char)ch) || ch == '_'))
                return fail("bad character in group name");
        for (auto &np : names)
            if (np.first == name)
                return fail("redefinition of group name '" + name + "'");
        if (ngroups >= 65535)
            return fail("too many capturing groups");
        uint32_t gidx = ++ngroups;
        names.push_back({name, gidx});
        return group_body(out, gidx, true);
    }

    bool named_backref(RNode &out) { // "(?P=" 已消费
        std::string name;
        while (peekc() != ')' && peekc() != -1)
            name.push_back((char)p[pos++]);
        if (!eat(')') || name.empty())
            return fail("bad group name in (?P=…)");
        for (auto &np : names)
            if (np.first == name) {
                out.k = RNode::BACKREF;
                out.a = np.second;
                out.lazy = (cur_flags & RE_I) != 0; // 记录本位置的 I 作用域（(?i:...) 可局部开关）
                return true;
            }
        return fail("unknown group name '" + name + "'");
    }

    bool parse_escape(RNode &out, bool in_class) {
        int e = peekc();
        if (e == -1)
            return fail("bad escape (end of pattern)");
        pos++;
        auto preset = [&](const Bitmap &base, bool neg) -> bool {
            out.k = RNode::CLASS;
            if (!is_bytes) {
                CPRanges rs;
                for (int c = 0; c < 256; c++)
                    if (bm_has(base, (uint8_t)c))
                        rs.push_back({(uint32_t)c, (uint32_t)c});
                if (neg)
                    cp_ranges_complement(rs);
                else
                    cp_ranges_normalize(rs);
                out.ranges = rs;
                bm_from_cp_ranges(rs, out.bm);
                return true;
            }
            Bitmap bm = base;
            if (neg) {
                Bitmap nb{};
                for (int c = 0; c < 256; c++)
                    if (!bm_has(bm, (uint8_t)c))
                        bm_add(nb, (uint8_t)c);
                bm = nb;
            }
            out.bm = bm;
            return true;
        };
        switch (e) {
        case 'd':
            return preset(pre_d, false);
        case 'D':
            return preset(pre_d, true);
        case 'w':
            return preset(pre_w, false);
        case 'W':
            return preset(pre_w, true);
        case 's':
            return preset(pre_s, false);
        case 'S':
            return preset(pre_s, true);
        case 'b':
            if (in_class) {
                out.k = RNode::CHAR;
                out.a = '\b';
                return true;
            }
            out.k = RNode::WB;
            return true;
        case 'B':
            if (in_class)
                return fail("bad escape \\B");
            out.k = RNode::NWB;
            return true;
        case 'A':
            if (in_class)
                return fail("bad escape \\A");
            out.k = RNode::BOI;
            return true;
        case 'Z':
            if (in_class)
                return fail("bad escape \\Z");
            out.k = RNode::EOI;
            return true;
        case 'n':
            out.k = RNode::CHAR;
            out.a = '\n';
            return true;
        case 't':
            out.k = RNode::CHAR;
            out.a = '\t';
            return true;
        case 'r':
            out.k = RNode::CHAR;
            out.a = '\r';
            return true;
        case 'f':
            out.k = RNode::CHAR;
            out.a = '\f';
            return true;
        case 'v':
            out.k = RNode::CHAR;
            out.a = '\v';
            return true;
        case '0': { // 八进制（总计最多 3 位，含前导 0；\0123 = "\n3" 而非 "\123"）
            uint32_t val = 0, cnt = 0;
            while (cnt < 2) {
                int oc = peekc();
                if (oc < '0' || oc > '7')
                    break;
                val = val * 8 + (uint32_t)(oc - '0');
                pos++;
                cnt++;
            }
            out.k = RNode::CHAR;
            out.a = val;
            return true;
        }
        case '1':
        case '2':
        case '3':
        case '4':
        case '5':
        case '6':
        case '7':
        case '8':
        case '9': {
            if (in_class) { // 类内是八进制转义（\8/\9 非法）
                if (e > '7')
                    return fail(std::string("bad escape \\") + (char)e);
                uint32_t val = (uint32_t)(e - '0'), cnt = 1;
                while (cnt < 3) {
                    int oc = peekc();
                    if (oc < '0' || oc > '7')
                        break;
                    val = val * 8 + (uint32_t)(oc - '0');
                    pos++;
                    cnt++;
                }
                out.k = RNode::CHAR;
                out.a = val;
                return true;
            }
            uint32_t g = (uint32_t)(e - '0');
            if (g > ngroups)
                return fail("invalid group reference"); // 仅可引用已定义组（CPython 同）
            out.k = RNode::BACKREF;
            out.a = g;
            out.lazy = (cur_flags & RE_I) != 0; // 同命名引用：记录 I 作用域
            return true;
        }
        case 'x': {
            int h1 = hexval(peekc()), h2 = hexval(peekc(1));
            if (h1 < 0 || h2 < 0)
                return fail("invalid \\x escape");
            pos += 2;
            out.k = RNode::CHAR;
            out.a = (uint32_t)(h1 * 16 + h2);
            return true;
        }
        default:
            if (isalnum(e))
                return fail(std::string("bad escape \\") + (char)e);
            out.k = RNode::CHAR;
            out.a = (uint32_t)e;
            return true;
        }
    }

    static int hexval(int c) { return pyl_hexval(c); }

    // POSIX 字符类 [:name:]（C locale；word 为 Python 扩展）→ 位图
    static bool posix_bitmap(const std::string &name, Bitmap &bm) {
        auto add_range = [&bm](int lo, int hi) {
            for (int c = lo; c <= hi; c++)
                bm_add(bm, (uint8_t)c);
        };
        if (name == "alpha") {
            add_range('A', 'Z');
            add_range('a', 'z');
        } else if (name == "digit")
            add_range('0', '9');
        else if (name == "alnum") {
            add_range('0', '9');
            add_range('A', 'Z');
            add_range('a', 'z');
        } else if (name == "upper")
            add_range('A', 'Z');
        else if (name == "lower")
            add_range('a', 'z');
        else if (name == "space") {
            const char *sp = " \t\n\r\v\f";
            for (int i = 0; sp[i]; i++)
                bm_add(bm, (uint8_t)sp[i]);
        } else if (name == "blank") {
            bm_add(bm, ' ');
            bm_add(bm, '\t');
        } else if (name == "punct") { // 可打印且非字母数字非空格
            add_range(33, 47);
            add_range(58, 64);
            add_range(91, 96);
            add_range(123, 126);
        } else if (name == "xdigit") {
            add_range('0', '9');
            add_range('A', 'F');
            add_range('a', 'f');
        } else if (name == "word") { // Python 扩展：alnum + '_'
            add_range('0', '9');
            add_range('A', 'Z');
            add_range('a', 'z');
            bm_add(bm, '_');
        } else if (name == "graph")
            add_range(33, 126);
        else if (name == "print")
            add_range(32, 126);
        else if (name == "cntrl") {
            add_range(0, 31);
            bm_add(bm, 127);
        } else
            return false;
        return true;
    }

    bool parse_class_unicode(RNode &out) { // str 模式：按 Unicode 码点/区间解析字符类
        CPRanges rs;
        bool neg = eat('^');
        bool any = false;
        auto add_range = [&](uint32_t lo, uint32_t hi) {
            if (lo <= hi)
                rs.push_back({lo, hi});
        };
        while (true) {
            int c = peekc();
            if (c == -1)
                return fail("unterminated character set");
            if (c == ']') {
                if (!any) {
                    pos++;
                    add_range(']', ']');
                    any = true;
                    continue;
                }
                pos++;
                break;
            }
            if (c == '[' && peekc(1) == ':') {
                uint32_t save = pos;
                pos += 2;
                bool pneg = eat('^');
                std::string name;
                while (peekc() != -1 && peekc() != ':' && name.size() < 10)
                    name.push_back((char)p[pos++]);
                if (peekc() == ':' && peekc(1) == ']' && !name.empty()) {
                    pos += 2;
                    Bitmap pb{};
                    if (!posix_bitmap(name, pb))
                        return fail("unknown POSIX class [:name:]");
                    CPRanges prs;
                    for (int x = 0; x < 256; x++)
                        if (bm_has(pb, (uint8_t)x))
                            prs.push_back({(uint32_t)x, (uint32_t)x});
                    if (pneg)
                        cp_ranges_complement(prs);
                    else
                        cp_ranges_normalize(prs);
                    for (auto &r : prs)
                        rs.push_back(r);
                    any = true;
                    continue;
                }
                pos = save;
            }
            uint32_t lo;
            if (c == '\\') {
                pos++;
                RNode tmp;
                if (!parse_escape(tmp, true))
                    return false;
                if (tmp.k == RNode::CLASS) {
                    for (auto &r : tmp.ranges)
                        rs.push_back(r);
                    any = true;
                    if (peekc() == '-' && peekc(1) != ']' && peekc(1) != -1)
                        return fail("bad character range");
                    continue;
                }
                lo = tmp.a;
            } else {
                uint32_t adv = 1;
                lo = pyl_utf8_decode_tolerant(p + pos, p + n, &adv);
                if (!adv)
                    adv = 1;
                pos += adv;
            }
            any = true;
            if (peekc() == '-' && peekc(1) != ']' && peekc(1) != -1) {
                pos++;
                uint32_t hi;
                int c2 = peekc();
                if (c2 == '\\') {
                    pos++;
                    RNode tmp2;
                    if (!parse_escape(tmp2, true))
                        return false;
                    if (tmp2.k != RNode::CHAR)
                        return fail("bad escape in range");
                    hi = tmp2.a;
                } else {
                    uint32_t adv = 1;
                    hi = pyl_utf8_decode_tolerant(p + pos, p + n, &adv);
                    if (!adv)
                        adv = 1;
                    pos += adv;
                }
                if (hi < lo)
                    return fail("bad character range");
                add_range(lo, hi);
            } else {
                add_range(lo, lo);
            }
        }
        if (!any)
            return fail("empty character set");
        cp_ranges_normalize(rs);
        if (cur_flags & RE_I) {
            CPRanges add;
            for (uint32_t cc = 0; cc < 128; cc++) {
                if (!cp_ranges_has(rs, cc))
                    continue;
                add.push_back({cc, cc});
                add.push_back({(uint32_t)tolower((int)cc), (uint32_t)tolower((int)cc)});
                add.push_back({(uint32_t)toupper((int)cc), (uint32_t)toupper((int)cc)});
            }
            for (auto &r : add)
                rs.push_back(r);
            cp_ranges_normalize(rs);
        }
        if (neg)
            cp_ranges_complement(rs);
        out.ranges = rs;
        out.bm = Bitmap{};
        bm_from_cp_ranges(rs, out.bm);
        return true;
    }

    bool parse_class(RNode &out) { // '[' 已消费
        out.k = RNode::CLASS;
        if (!is_bytes)
            return parse_class_unicode(out);
        Bitmap bm{};
        bool neg = eat('^');
        bool any = false;
        while (true) {
            int c = peekc();
            if (c == -1)
                return fail("unterminated character set");
            if (c == ']') {
                if (!any) { // 首 ']' 为字面
                    pos++;
                    bm_add(bm, (uint8_t)']');
                    any = true;
                    continue;
                }
                pos++;
                break;
            }
            // POSIX 类 [:name:] / [:^name:]（类内局部取补）；非法形式回退按 '[' 字面
            if (c == '[' && peekc(1) == ':') {
                uint32_t save = pos;
                pos += 2;
                bool pneg = eat('^');
                std::string name;
                while (peekc() != -1 && peekc() != ':' && name.size() < 10)
                    name.push_back((char)p[pos++]);
                if (peekc() == ':' && peekc(1) == ']' && !name.empty()) {
                    pos += 2;
                    Bitmap pb{};
                    if (!posix_bitmap(name, pb))
                        return fail("unknown POSIX class [:name:]");
                    if (pneg) {
                        Bitmap nb{};
                        for (int x = 0; x < 256; x++)
                            if (!bm_has(pb, (uint8_t)x))
                                bm_add(nb, (uint8_t)x);
                        pb = nb;
                    }
                    for (int x = 0; x < 256; x++)
                        if (bm_has(pb, (uint8_t)x))
                            bm_add(bm, (uint8_t)x);
                    any = true;
                    continue;
                }
                pos = save; // 非 [:name:] 形态：'[' 作普通字符
            }
            uint8_t lo;
            RNode tmp;
            if (c == '\\') {
                pos++;
                if (!parse_escape(tmp, true))
                    return false;
                if (tmp.k == RNode::CLASS) { // 预设类（\d\w\s）并入位图；后随 '-' 仅能在类尾作字面
                    for (int x = 0; x < 256; x++)
                        if (bm_has(tmp.bm, (uint8_t)x))
                            bm_add(bm, (uint8_t)x);
                    any = true;
                    // CPython：[\d-a] 是非法区间（bad character range），不是把 '-' 吞成字面量。
                    if (peekc() == '-' && peekc(1) != ']' && peekc(1) != -1)
                        return fail("bad character range");
                    continue;
                }
                lo = (uint8_t)tmp.a;
            } else {
                lo = (uint8_t)p[pos++];
            }
            any = true;
            if (peekc() == '-' && peekc(1) != ']' && peekc(1) != -1) {
                pos++;
                uint8_t hi;
                int c2 = peekc();
                if (c2 == '\\') {
                    pos++;
                    RNode tmp2;
                    if (!parse_escape(tmp2, true))
                        return false;
                    if (tmp2.k != RNode::CHAR)
                        return fail("bad escape in range");
                    hi = (uint8_t)tmp2.a;
                } else {
                    hi = (uint8_t)p[pos++];
                }
                if (hi < lo)
                    return fail("bad character range");
                for (int x = lo; x <= hi; x++)
                    bm_add(bm, (uint8_t)x);
            } else {
                bm_add(bm, lo);
            }
        }
        if (!any)
            return fail("empty character set");
        if (cur_flags & RE_I) { // 作用域 I：类位图折叠（解析期烘焙）
            Bitmap fb = bm;
            for (int c = 0; c < 128; c++)
                if (bm_has(bm, (uint8_t)c)) {
                    bm_add(fb, (uint8_t)tolower((unsigned char)c));
                    bm_add(fb, (uint8_t)toupper((unsigned char)c));
                }
            bm = fb;
        }
        if (neg) {
            Bitmap nb{};
            for (int c = 0; c < 256; c++)
                if (!bm_has(bm, (uint8_t)c))
                    bm_add(nb, (uint8_t)c);
            bm = nb;
        }
        out.bm = bm;
        return true;
    }
};

// 节点是否定长（所有匹配消费相同字节数）；是则写 *out。
// str 模式的字符类/点号按码点消费（1–4 字节），不能按固定 1 字节直算后顾起点。
static bool node_fixed_len(const RNode &n, uint32_t *out, bool bytes_pattern) {
    switch (n.k) {
    case RNode::CHAR:
        *out = 1;
        return true;
    case RNode::CLASS:
    case RNode::ANY:
        if (!bytes_pattern)
            return false;
        *out = 1;
        return true;
    case RNode::BACKREF:
    case RNode::COND:
        return false;
    case RNode::SEQ: {
        uint64_t s = 0;
        for (const RNode &k : n.kids) {
            uint32_t v = 0;
            if (!node_fixed_len(k, &v, bytes_pattern))
                return false;
            s += v;
            if (s > 0xFFFFFFu)
                return false;
        }
        *out = (uint32_t)s;
        return true;
    }
    case RNode::ALT: {
        if (n.kids.empty()) {
            *out = 0;
            return true;
        }
        uint32_t v0 = 0;
        if (!node_fixed_len(n.kids[0], &v0, bytes_pattern))
            return false;
        for (size_t i = 1; i < n.kids.size(); i++) {
            uint32_t v = 0;
            if (!node_fixed_len(n.kids[i], &v, bytes_pattern) || v != v0)
                return false;
        }
        *out = v0;
        return true;
    }
    case RNode::GROUP:
        if (n.kids.empty()) {
            *out = 0;
            return true;
        }
        return node_fixed_len(n.kids[0], out, bytes_pattern);
    case RNode::REPEAT: {
        if (n.mx == 0xFFFFFFFFu || n.mn != n.mx)
            return false;
        uint32_t c = 0;
        if (!node_fixed_len(n.kids[0], &c, bytes_pattern))
            return false;
        uint64_t s = (uint64_t)c * n.mn;
        if (s > 0xFFFFFFu)
            return false;
        *out = (uint32_t)s;
        return true;
    }
    default:
        *out = 0;
        return true; // 锚点/前后顾：零宽
    }
}

// 节点最大消费字节数上界（仅用于变宽后顾起点窗口收紧；无法确定返回 false）。
static bool node_max_len(const RNode &n, uint32_t *out, bool bytes_pattern) {
    switch (n.k) {
    case RNode::CHAR:
        *out = 1;
        return true;
    case RNode::CLASS:
    case RNode::ANY:
        *out = bytes_pattern ? 1u : 4u; // str 模式按码点消费：UTF-8 最多 4 字节
        return true;
    case RNode::BACKREF:
    case RNode::COND:
        return false;
    case RNode::SEQ: {
        uint64_t s = 0;
        for (const RNode &k : n.kids) {
            uint32_t v = 0;
            if (!node_max_len(k, &v, bytes_pattern))
                return false;
            s += v;
            if (s > 0xFFFFFFu)
                return false;
        }
        *out = (uint32_t)s;
        return true;
    }
    case RNode::ALT: {
        uint32_t m = 0;
        for (const RNode &k : n.kids) {
            uint32_t v = 0;
            if (!node_max_len(k, &v, bytes_pattern))
                return false;
            if (v > m)
                m = v;
        }
        *out = m;
        return true;
    }
    case RNode::GROUP:
        if (n.kids.empty()) {
            *out = 0;
            return true;
        }
        return node_max_len(n.kids[0], out, bytes_pattern);
    case RNode::REPEAT: {
        if (n.mx == 0xFFFFFFFFu)
            return false;
        uint32_t c = 0;
        if (!n.kids.empty() && !node_max_len(n.kids[0], &c, bytes_pattern))
            return false;
        uint64_t s = (uint64_t)c * n.mx;
        if (s > 0xFFFFFFu)
            return false;
        *out = (uint32_t)s;
        return true;
    }
    default:
        *out = 0;
        return true; // 锚点/前后顾：零宽
    }
}

// ---------------- 发射 ----
struct REmitter {
    RegexProg &prog;
    // 指令上限为整个正则（含所有嵌套 LOOK 子程序）共享的累计计数：子 REmitter 复用根计数，
    // 防止 (?:a(?=a{100000})){10000} 这类结构只检查各子程序局部大小而整体爆炸。
    uint32_t local_total = 0;
    uint32_t *total = &local_total;
    std::vector<uint32_t> pending_jmps;
    bool ok = true;
    std::string err;
    explicit REmitter(RegexProg &p) : prog(p) {}
    REmitter(RegexProg &p, uint32_t &shared_total) : prog(p), total(&shared_total) {}
    uint32_t emit(ROp op, uint32_t x = 0, uint32_t y = 0) {
        // P1：{m,n} 逐份展开 / 嵌套 LOOK 的总量门
        if (ok && (*total >= RE_PROG_MAX || prog.code_op.size() >= RE_PROG_MAX)) {
            err = "regex program too large";
            ok = false;
        }
        if (!ok)
            return (uint32_t)prog.code_op.size();
        prog.code_op.push_back((uint8_t)op);
        prog.code_x.push_back(x);
        prog.code_y.push_back(y);
        (*total)++;
        return (uint32_t)prog.code_op.size() - 1;
    }
    // 单个字符原子：字符类 / 单个字符 / 点号（点号按作用域 DOTALL 分流）
    static bool is_single_atom(const RNode &n) {
        return n.k == RNode::CLASS || n.k == RNode::CHAR || n.k == RNode::ANY;
    }
    // 组体（解析器 group_body 的产物可能是"只含一个节点的 SEQ"）：取出真正的单体
    static const RNode *group_body_atom(const RNode &g) {
        const RNode *b = g.kids.empty() ? nullptr : &g.kids[0];
        if (b && b->k == RNode::SEQ && b->kids.size() == 1)
            b = &b->kids[0];
        return b;
    }
    // 节点是否可能零宽匹配（体可能为空的星形循环需要"空迭代即停"的保护，见
    // R_MARK）：串联要每一节都可能为空，分支有一支可能为空就算，下限为 0 的量词算，锚点 / 前后顾算
    static bool node_may_be_empty(const RNode &n) {
        switch (n.k) {
        case RNode::CHAR:
        case RNode::CLASS:
        case RNode::ANY:
            return false;
        // 反向引用可匹配空串（被引用组捕获了空）：若按"必消费"处理，星形循环体没有
        // R_MARK 保护，空 backref 每轮递归一层，直到撞深度护栏抛 RuntimeError。
        case RNode::BACKREF:
            return true;
        case RNode::SEQ:
            for (auto &k : n.kids)
                if (!node_may_be_empty(k))
                    return false;
            return true;
        case RNode::ALT:
            for (auto &k : n.kids)
                if (node_may_be_empty(k))
                    return true;
            return false;
        case RNode::GROUP:
            return !n.kids.empty() && node_may_be_empty(n.kids[0]);
        case RNode::REPEAT:
            // mn==0 可跳过；mn>0 但体可空（如 (?:a?){2}）在星循环里每轮仍可零消费。
            return n.mn == 0 || (!n.kids.empty() && node_may_be_empty(n.kids[0]));
        default:
            return true;
        }
    }
    uint32_t nloops = 0; // 带"空迭代即停"保护的循环个数（R_MARK 的槽号）
    // 单字符原子的星形循环（child*）发射成 R_REP——迭代执行，不按字符递归。
    void emit_rep_star(const RNode &child, bool lazy, uint32_t g, bool mand, bool zero_e = false, bool whole = false) {
        const bool mandatory = mand, zero_sets_empty = zero_e, whole_span = whole;
        uint32_t x = child.a ? 2u : 1u; // ANY：a=1 即作用域 DOTALL
        if (child.k != RNode::ANY) {
            if (child.k == RNode::CHAR) {
                Bitmap one{};
                bm_add(one, (uint8_t)child.a);
                prog.classes.push_back(one);
                prog.class_ranges.push_back(CPRanges{});
            } else {
                prog.classes.push_back(child.bm);
                prog.class_ranges.push_back(child.ranges);
            }
            x = ((uint32_t)prog.classes.size() - 1) << 2;
        }
        uint32_t y = g;
        if (lazy)
            y |= 1u << 16;
        if (mandatory)
            y |= 1u << 17;
        if (zero_sets_empty)
            y |= 1u << 18;
        if (whole_span)
            y |= 1u << 19;
        emit(R_REP, x, y);
    }
    void node(const RNode &nd) {
        if (!ok)
            return; // 发射已越界：半成品指令流不再回填（旧版向 code_op[size()] 写 → 堆越界）
        switch (nd.k) {
        case RNode::CHAR: // I 折叠已在解析期烘焙为 CLASS
            emit(R_CHAR, nd.a);
            return;
        case RNode::CLASS:
            prog.classes.push_back(nd.bm);
            prog.class_ranges.push_back(nd.ranges);
            emit(R_CLASS, (uint32_t)prog.classes.size() - 1);
            return;
        case RNode::ANY:
            emit(nd.a ? R_ANYALL : R_ANY); // a=1: 作用域 DOTALL（解析期判定）
            return;
        case RNode::BACKREF:
            emit(R_BACKREF, nd.a | (nd.lazy ? 0x80000000u : 0u)); // 高位=本引用受 re.I
            return;
        case RNode::LOOK: { // 前后顾 → 独立子程序（共享组编号/caps）
            RegexProg sub;
            sub.flags = prog.flags;
            sub.is_bytes_pattern = prog.is_bytes_pattern;
            sub.ngroups = prog.ngroups;
            REmitter se(sub, *total);
            se.node(nd.kids[0]);
            se.emit(R_MATCH);
            if (!se.ok) { // 子程序越界 → 传播（半成品 sub 直接弃置，不入 subs）
                ok = false;
                if (err.empty())
                    err = se.err;
                return;
            }
            prog.subs.push_back(std::move(sub));
            {
                uint32_t fl = 0;
                if (node_fixed_len(nd.kids[0], &fl, prog.is_bytes_pattern)) {
                    prog.subs.back().is_fixed = true;
                    prog.subs.back().fixed_len = fl;
                    prog.subs.back().has_max_len = true;
                    prog.subs.back().max_len = fl;
                } else if (node_max_len(nd.kids[0], &fl, prog.is_bytes_pattern)) {
                    prog.subs.back().has_max_len = true;
                    prog.subs.back().max_len = fl;
                }
            }
            emit(R_LOOK, (uint32_t)prog.subs.size() - 1, nd.a);
            return;
        }
        case RNode::BOL:
            emit(R_BOL);
            return;
        case RNode::EOL:
            emit(R_EOL);
            return;
        case RNode::BOI:
            emit(R_BOI);
            return;
        case RNode::EOI:
            emit(R_EOI);
            return;
        case RNode::EOI_NL:
            emit(R_EOI_NL);
            return;
        case RNode::WB:
            emit(R_WB);
            return;
        case RNode::NWB:
            emit(R_NWB);
            return;
        case RNode::SEQ:
            // nogc: 正则编译器不跑用户代码（分类器保守判重入）
            for (auto &k : nd.kids)
                node(k);
            return;
        case RNode::ALT: { // 链式：b1 / SPLIT(b2,next) / b2 …
            size_t wm = pending_jmps.size();
            for (size_t i = 0; i + 1 < nd.kids.size(); i++) { // nogc: 正则编译器不跑用户代码（分类器保守判重入）
                uint32_t sp = emit(R_SPLIT);
                if (!ok)
                    return;
                uint32_t b1 = (uint32_t)prog.code_op.size();
                node(nd.kids[i]);
                if (!ok)
                    return;
                pending_jmps.push_back(emit(R_JMP));
                if (!ok)
                    return; // 回填至整体之后
                uint32_t next = (uint32_t)prog.code_op.size();
                prog.code_op[sp] = R_SPLIT;
                prog.code_x[sp] = b1;
                prog.code_y[sp] = next;
            }
            node(nd.kids.back());
            uint32_t end = (uint32_t)prog.code_op.size();
            for (size_t j = wm; j < pending_jmps.size(); j++)
                prog.code_x[pending_jmps[j]] = end;
            pending_jmps.resize(wm);
            return;
        }
        case RNode::COND: { // 组参与过 → yes 直落；否则跳 no
            uint32_t cp = emit(R_COND, nd.a);
            if (!ok)
                return;
            node(nd.kids[0]);
            if (!ok)
                return;
            uint32_t j = emit(R_JMP);
            if (!ok)
                return;
            prog.code_y[cp] = (uint32_t)prog.code_op.size();
            node(nd.kids[1]); // 无 no 时空 SEQ（零指令）
            if (!ok)
                return;
            prog.code_x[j] = (uint32_t)prog.code_op.size();
            return;
        }
        case RNode::GROUP: {
            const RNode &body = *group_body_atom(nd); // 解掉"只含一个节点的 SEQ"（捕获组恒有体）
            // (单字符原子)+ / (单字符原子)*
            if (body.k == RNode::REPEAT && body.mx == 0xFFFFFFFFu && (body.mn == 0 || body.mn == 1) &&
                is_single_atom(body.kids[0])) {
                if (body.mn == 1) {
                    emit(R_SAVE, nd.a * 2);
                    node(body.kids[0]);
                    emit(R_SAVE, nd.a * 2 + 1);
                }
                // 组包着量词：组覆盖整段；(a*) 零次迭代捕获空串，(a+) 零次迭代保留前面那份强制份
                emit_rep_star(body.kids[0], body.lazy, nd.a, body.mn == 1, body.mn == 0, true);
                return;
            }
            emit(R_SAVE, nd.a * 2);
            node(nd.kids[0]);
            emit(R_SAVE, nd.a * 2 + 1);
            return;
        }
        case RNode::REPEAT: {
            const RNode &child = nd.kids[0];
            for (uint32_t i = 0; i < nd.mn; i++)
                node(child);            // nogc: 同上，正则编译器不跑用户代码
            if (nd.mx == 0xFFFFFFFFu) { // 星形循环
                if (is_single_atom(child)) {
                    emit_rep_star(child, nd.lazy, 0, false);
                    return;
                }
                // (a)+ / (a)*：量词作用于"组内只有一个单字符原子"的捕获组——每轮迭代组重新执行、记最后一次迭代。
                if (child.k == RNode::GROUP) {
                    const RNode *ga = group_body_atom(child);
                    if (ga && is_single_atom(*ga)) {
                        emit_rep_star(*ga, nd.lazy, child.a, nd.mn >= 1);
                        return;
                    }
                }
                // 体可能零宽匹配的循环（(|a)*、(a|)*、(a?)*）：加"空迭代即停"保护。
                const bool may_empty = node_may_be_empty(child) && nloops < 256;
                const uint32_t lid = may_empty ? nloops++ : 0;
                uint32_t sp = emit(R_SPLIT);
                if (!ok)
                    return;
                uint32_t body = (uint32_t)prog.code_op.size(); // 分支入口 = R_MARK 本身
                if (may_empty)
                    emit(R_MARK, lid);
                node(child);
                if (!ok)
                    return;
                uint32_t prog_i = may_empty ? emit(R_PROGRESS, lid) : 0;
                if (may_empty && !ok)
                    return;
                emit(R_JMP, sp);
                uint32_t outp = (uint32_t)prog.code_op.size();
                if (may_empty)
                    prog.code_y[prog_i] = outp; // 空迭代 → 循环到此为止，从出口继续
                if (nd.lazy) {
                    prog.code_x[sp] = outp;
                    prog.code_y[sp] = body;
                } else {
                    prog.code_x[sp] = body;
                    prog.code_y[sp] = outp;
                }
            } else {                                       // 可选份链
                for (uint32_t i = nd.mn; i < nd.mx; i++) { // nogc: 正则编译器不跑用户代码（分类器保守判重入）
                    uint32_t sp = emit(R_SPLIT);
                    if (!ok)
                        return;
                    uint32_t body = (uint32_t)prog.code_op.size();
                    node(child);
                    if (!ok)
                        return;
                    uint32_t after = (uint32_t)prog.code_op.size();
                    if (nd.lazy) {
                        prog.code_x[sp] = after;
                        prog.code_y[sp] = body;
                    } else {
                        prog.code_x[sp] = body;
                        prog.code_y[sp] = after;
                    }
                }
            }
            return;
        }
        }
    }
};

// ---------------- 编译期信息 ----
// 供 re_search_from 做候选起点跳跃（见其头注）。
constexpr uint64_t RE_MINLEN_CAP = 0xFFFFFFFFull;
// 任何匹配至少消费的字节数：反向引用 / 锚点 / 断言 / 条件组按 0 计（下界），结果饱和到 u32。
static uint64_t node_min_len(const RNode &n, bool *has_zero_width) {
    switch (n.k) {
    case RNode::CHAR:
    case RNode::CLASS:
    case RNode::ANY:
        return 1;
    case RNode::SEQ: {
        uint64_t s = 0;
        for (auto &k : n.kids) {
            s += node_min_len(k, has_zero_width);
            if (s > RE_MINLEN_CAP)
                return RE_MINLEN_CAP;
        }
        return s;
    }
    case RNode::ALT: { // 至少走一支：取各支最小
        uint64_t m = RE_MINLEN_CAP;
        for (auto &k : n.kids) {
            uint64_t v = node_min_len(k, has_zero_width);
            if (v < m)
                m = v;
        }
        return n.kids.empty() ? 0 : m;
    }
    case RNode::GROUP:
        return n.kids.empty() ? 0 : node_min_len(n.kids[0], has_zero_width);
    case RNode::REPEAT: {
        uint64_t c = n.kids.empty() ? 0 : node_min_len(n.kids[0], has_zero_width);
        uint64_t m = (uint64_t)n.mn * c;
        return m > RE_MINLEN_CAP ? RE_MINLEN_CAP : m;
    }
    case RNode::BACKREF:
    case RNode::COND:
    case RNode::LOOK:
        *has_zero_width = true;
        return 0;
    case RNode::BOL:
    case RNode::EOL:
    case RNode::BOI:
    case RNode::EOI:
    case RNode::EOI_NL:
    case RNode::WB:
    case RNode::NWB:
        *has_zero_width = true;
        return 0;
    default:
        return 0;
    }
}
// 字面前缀：沿"必选路径"下钻。返回 false = 到此无法继续确定（分支 / 可选 / 反向引用 / 断言等），out
// 里已收集的部分仍然成立
static bool collect_prefix(const RNode &n, std::vector<uint8_t> &out) {
    switch (n.k) {
    case RNode::CHAR:
        out.push_back((uint8_t)n.a);
        return true;
    case RNode::SEQ:
        for (auto &k : n.kids)
            if (!collect_prefix(k, out))
                return false;
        return true;
    case RNode::GROUP: {
        const RNode *b = REmitter::group_body_atom(n);
        return b && collect_prefix(*b, out);
    }
    case RNode::REPEAT:
        // mn ≥ 1：第一份必选，收集它的前缀
        if (n.mn >= 1 && !n.kids.empty())
            collect_prefix(n.kids[0], out);
        return false;
    default:
        return false;
    }
}
// 首字节候选集：并入 set；返回"本节点是否可能零宽"（为零宽时后继的首字节也是候选）。反向引用 / 点号置全集（等同无信息）
static bool first_set_walk(const RNode &n, Bitmap &set) {
    switch (n.k) {
    case RNode::CHAR:
        bm_add(set, (uint8_t)n.a);
        return false;
    case RNode::CLASS:
        for (int i = 0; i < 256; i++)
            if (bm_has(n.bm, (uint8_t)i))
                bm_add(set, (uint8_t)i);
        return false;
    case RNode::ANY:
        bm_fill(set);
        return false;
    case RNode::SEQ: { // 逐节并入，遇到必选节即止
        for (auto &k : n.kids)
            if (!first_set_walk(k, set))
                return false;
        return true;
    }
    case RNode::ALT: { // 任一支可能零宽即可能零宽
        bool may = false;
        for (auto &k : n.kids)
            may |= first_set_walk(k, set);
        return may;
    }
    case RNode::GROUP: {
        const RNode *b = REmitter::group_body_atom(n);
        return b ? first_set_walk(*b, set) : true;
    }
    case RNode::REPEAT: // mn == 0：可跳过
        return n.kids.empty() || first_set_walk(n.kids[0], set) || n.mn == 0;
    case RNode::BACKREF:
        bm_fill(set);
        return true;
    case RNode::COND: { // 条件组：yes / no 两支都有可能走
        bool may = false;
        for (auto &k : n.kids)
            may |= first_set_walk(k, set);
        return may;
    }
    default:
        return true; // 锚点 / 断言：零宽，无首字节
    }
}
static bool all_literal(const RNode &n, uint64_t &cnt) {
    if (n.k == RNode::CHAR) {
        cnt++;
        return true;
    }
    if (n.k != RNode::SEQ)
        return false;
    for (auto &k : n.kids)
        if (!all_literal(k, cnt))
            return false;
    return true;
}
static void re_compute_info(RegexProg &prog, const RNode &ast) {
    bool has_zw = false;
    uint64_t ml = node_min_len(ast, &has_zw);
    prog.min_len = ml > RE_MINLEN_CAP ? (uint32_t)RE_MINLEN_CAP : (uint32_t)ml;
    collect_prefix(ast, prog.prefix);
    // 最小长度为 0 =
    // 模式可能在任意位置零宽匹配：字面前缀/首字节集会跳过这些位置——一律不启用（保守但正确；空匹配模式罕见，逐起点本就快）。
    if (prog.min_len == 0 || has_zw) {
        prog.prefix.clear();
        prog.has_first_set = false;
        prog.literal = false;
        return;
    }
    prog.per_start_reset = false; // 无零宽结构：启用总额预算（见 RexCtx 注）
    Bitmap fs{};
    first_set_walk(ast, fs);
    int bits = 0;
    for (int i = 0; i < 256; i++)
        bits += bm_has(fs, (uint8_t)i) ? 1 : 0;
    prog.first_set = fs;
    prog.has_first_set = bits > 0 && bits < 256; // min_len>0 且无零宽结构（上方早退保证）
    uint64_t cnt = 0;
    prog.literal = !prog.prefix.empty() && prog.ngroups == 0 && all_literal(ast, cnt) && cnt == prog.prefix.size();
}

// ---------------- 执行器 ----------------
struct RexCtx {
    VM *vm = nullptr; // 报错入口（显式传递；旧 thread_local+ReVmGuard 在异常展开后留悬垂指针）
    const uint8_t *s;
    uint32_t n;
    const RegexProg *prog;
    int32_t *caps;
    uint64_t steps = 0;
    uint32_t depth = 0;
    uint32_t look_depth = 0; // 嵌套前后顾层数（见 rex_look）
    bool full_anchor = false;
    int32_t loop_sp[256] = {}; // R_MARK：每个"体可能为空"的循环本轮迭代的入口位置（按循环号）
    uint64_t step_base = 0;
    uint64_t step_total = UINT64_MAX;
    uint64_t steps_prior = 0; // per_start_reset：已结束起点的累计步数（总预算用）
    uint64_t look_steps = 0;  // 前后顾子程序累计步数（跨候选起点，不随 per_start_reset 清零）
    uint64_t look_total = UINT64_MAX;
    bool in_look = false;        // 当前处于前后顾子程序：计入 look_steps 总额
    bool per_start_reset = true; // 由 search 驱动按 prog->per_start_reset 设置
    bool in_behind = false;      // 变宽后顾子程序：消费字符计入步数（主模式线性扫描不计）
    int32_t end_require = -1;    // 后顾：子匹配必须恰好结束在此位置（支持变宽回溯；M17）
    bool is_str = false;         // 主串为 str：通配/字符类按 UTF-8 码点消费（bytes 仍按字节）
    bool is_ascii = false;       // 主串为纯 ASCII：R_REP 可走零分配 rex_rep_bytes
};

static bool rex_word(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// str 主串的“一个字符”步长：ASCII 1 字节，非 ASCII 解码整条 UTF-8 序列（非法→1）。
static inline uint32_t rex_char_adv(const RexCtx &c, uint32_t sp) {
    if (!c.is_str || sp >= c.n || (c.s[sp] & 0x80) == 0)
        return 1;
    uint32_t adv = 1;
    (void)pyl_utf8_get(c.s + sp, c.n - sp, &adv);
    return adv ? adv : 1;
}

// 单字符类匹配：str 按解码后的码点与 ranges 比较（并给出消费字节步长）；
// bytes 按字节位图比较，步长恒 1。sp 必须 < c.n（调用方保证）。
static inline bool re_class_match_at(const RegexProg &prog, uint32_t ci, const RexCtx &c, uint32_t sp,
                                     uint32_t *adv_out) {
    if (c.is_str) {
        uint32_t adv = 1;
        uint32_t cp = pyl_utf8_decode_tolerant((const char *)c.s + sp, (const char *)c.s + c.n, &adv);
        if (!adv)
            adv = 1;
        *adv_out = adv;
        const CPRanges &rs = prog.class_ranges[ci];
        if (!rs.empty())
            return cp_ranges_has(rs, cp);
        return cp <= 255 && bm_has(prog.classes[ci], (uint8_t)cp);
    }
    *adv_out = 1;
    return bm_has(prog.classes[ci], c.s[sp]);
}

static bool rex_exec(RexCtx &c, uint32_t pc, uint32_t sp);

// 前后顾：原先两个 512 项的快照数组长在 rex_exec 的栈帧里
constexpr uint32_t RE_LOOK_LIMIT = 100;

// 捕获组快照：组数 ≤255（ncap ≤512）走调用方的栈内数组；更多时改用堆缓冲。
// 原实现固定 512 槽，组数 >255 时回滚只恢复前 255 组——失败的负向断言/后顾分支
// 会把自己的捕获泄漏进最终结果（纯语义错误，无越界）。堆缓冲经 CxxGuard 登记，
// 子程序 pyl_error 长跳时不会泄漏。
struct LookSnap {
    std::vector<int32_t> v;
    int32_t *p;
    LookSnap(VM &vm, uint32_t ncap, int32_t *inl) : p(inl) {
        (void)vm;
        if (ncap > 8) { // 栈内只留 8 槽：组数多时堆分配，避免每层 4KB 快照叠爆线程栈（审计-11 M14）
            v.assign(ncap, 0);
            p = v.data();
        }
    }
};
static bool rex_look(RexCtx &c, uint32_t pc, uint32_t sp) {
    const RegexProg &prog = *c.prog;
    // 子程序独立执行；正向前顾成功的组捕获保留，失败/负向回滚（CPython 语义）
    const RegexProg &sub = c.prog->subs[prog.code_x[pc]];
    bool neg = prog.code_y[pc] & 1, behind = prog.code_y[pc] & 2;
    uint32_t ncap = 2 * (c.prog->ngroups + 1);
    if (c.look_depth >= RE_LOOK_LIMIT)
        pyl_error(*c.vm, EXC_RUNTIME, "regex lookaround nesting too deep");
    c.look_depth++;
    int32_t snap_inl[8];
    LookSnap snap(*c.vm, ncap, snap_inl);
    for (uint32_t i = 0; i < ncap; i++)
        snap.p[i] = c.caps[i];
    bool m = false;
    RexCtx sc = c;          // 共享 caps/subject；步数预算累计
    sc.full_anchor = false; // fullmatch 的到尾判定只作用于主程序（前瞻子程序独立验收）
    sc.prog = &sub;         // step_total/look_total 随主程序共享：前后顾不得各自开新预算
    // 仅正向/负向前瞻计入 look_total：变宽后顾本身每起点枚举 O(剩余长度) 个起点，
    // 单起点预算（392/368 用例冻结的语义）已足够；若把后顾也计入总额，n=400 的
    // 正常用例会被误报。前瞻套后顾时仍算前瞻子树。
    sc.in_look = c.in_look || !behind;
    sc.end_require = -1; // 嵌套断言独立验收（同 full_anchor 重置）
    if (!behind) {
        sc.steps = c.steps;
        sc.depth = c.depth;
        m = rex_exec(sc, 0, sp);
        c.steps = sc.steps;
    } else {
        // 后顾：定长子模式唯一起点 sp-len（旧版每个位置枚举并拷贝 caps → O(n²)）；
        // 变宽后顾按最大长度上界收窄起点窗口（无界时仍逐位置），str 模式跳过 UTF-8 续字节起点。
        uint32_t st_begin = 0, st_end = sp;
        if (sub.is_fixed) {
            if ((uint32_t)sp >= sub.fixed_len) {
                st_begin = st_end = sp - sub.fixed_len;
            } else {
                st_begin = 1;
                st_end = 0; // 空区间：不可能匹配
            }
        } else if (sub.has_max_len && sub.max_len < sp) {
            st_begin = sp - sub.max_len;
        }
        for (uint32_t st = st_begin; st <= st_end && !m; st++) { // nogc: 执行器不分配 GC 对象（caps 为 C 数组）
            if (c.is_str && st > 0 && st < c.n && ((c.s[st] & 0xC0) == 0x80))
                continue;
            int32_t snap2_inl[8];
            LookSnap snap2(*c.vm, ncap, snap2_inl);
            for (uint32_t i = 0; i < ncap; i++)
                snap2.p[i] = c.caps[i];
            sc.steps = c.steps;
            sc.depth = c.depth;
            sc.look_steps = c.look_steps;
            sc.in_behind = true;
            sc.end_require = (int32_t)sp; // 必须回溯到恰好在 sp 结束的匹配（M17）
            // 步数预算每次尝试后无条件写回
            bool hit = rex_exec(sc, 0, st);
            c.steps = sc.steps;
            c.look_steps = sc.look_steps;
            if (hit && sc.caps[1] == (int32_t)sp) {
                m = true;
            } else {
                for (uint32_t i = 0; i < ncap; i++)
                    c.caps[i] = snap2.p[i];
                // sc.caps 与 c.caps 同一数组：恢复即同步
            }
        }
    }
    if (!behind)
        c.look_steps = sc.look_steps;
    if (!m || neg)
        for (uint32_t i = 0; i < ncap; i++)
            c.caps[i] = snap.p[i];
    c.look_depth--;
    return m != neg;
}

// R_REP 拆出独立函数：避免每次 rex_exec 递归帧都带 vector/CxxGuard（长 (ab)+ 4000+ 层
// 递归会因帧膨胀撞 OS 栈）。bytes 路径保持原逐字节公式，无容器。
__attribute__((noinline)) static bool rex_rep_bytes(RexCtx &c, uint32_t pc, uint32_t sp, const RegexProg &prog) {
    const uint32_t x = prog.code_x[pc];
    const uint32_t y = prog.code_y[pc];
    const uint32_t kind = x & 3;
    const uint32_t ci = x >> 2;
    uint32_t p = sp;
    while (p < c.n) {
        uint8_t ch = c.s[p];
        if (kind == 0) {
            if (!bm_has(prog.classes[ci], ch))
                break;
        } else if (kind == 1 && ch == '\n')
            break;
        p++;
    }
    const uint32_t kmax = p - sp;
    if (c.in_behind)
        c.steps += kmax;
    const uint32_t g = y & 0xFFFFu;
    const int32_t old0 = g ? c.caps[2 * g] : 0, old1 = g ? c.caps[2 * g + 1] : 0;
    const bool lazy = (y & (1u << 16)) != 0;
    const bool mand = (y & (1u << 17)) != 0;
    const bool whole = (y & (1u << 19)) != 0;
    const bool zero_sets_empty = (y & (1u << 18)) != 0;
    for (uint32_t t = 0; t <= kmax; t++) { // nogc: 执行器不分配 GC 对象（caps 为 C 数组）
        const uint32_t k = lazy ? t : kmax - t;
        if (g) {
            if (k > 0) {
                if (whole) {
                    c.caps[2 * g] = mand ? old0 : (int32_t)sp;
                    c.caps[2 * g + 1] = (int32_t)(sp + k);
                } else {
                    c.caps[2 * g] = (int32_t)(sp + k - 1);
                    c.caps[2 * g + 1] = (int32_t)(sp + k);
                }
            } else if (zero_sets_empty) {
                c.caps[2 * g] = (int32_t)sp;
                c.caps[2 * g + 1] = (int32_t)sp;
            } else {
                c.caps[2 * g] = old0;
                c.caps[2 * g + 1] = old1;
            }
        }
        if (rex_exec(c, pc + 1, sp + k))
            return true;
    }
    if (g) {
        c.caps[2 * g] = old0;
        c.caps[2 * g + 1] = old1;
    }
    return false;
}

__attribute__((noinline)) static bool rex_rep_str(RexCtx &c, uint32_t pc, uint32_t sp, const RegexProg &prog) {
    const uint32_t x = prog.code_x[pc];
    const uint32_t y = prog.code_y[pc];
    const uint32_t kind = x & 3;
    const uint32_t ci = x >> 2;
    std::vector<uint32_t> bounds;
    bounds.push_back(sp);
    uint32_t p = sp;
    while (p < c.n) {
        uint32_t adv = 1;
        bool ok = true;
        if (kind == 0) {
            ok = re_class_match_at(prog, ci, c, p, &adv);
        } else if (kind == 1) {
            if (c.s[p] == '\n')
                ok = false;
            else
                adv = rex_char_adv(c, p);
        } else {
            adv = rex_char_adv(c, p);
        }
        if (!ok)
            break;
        p += adv;
        bounds.push_back(p);
    }
    const uint32_t kmax = (uint32_t)bounds.size() - 1;
    if (c.in_behind)
        c.steps += kmax;
    const uint32_t g = y & 0xFFFFu;
    const int32_t old0 = g ? c.caps[2 * g] : 0, old1 = g ? c.caps[2 * g + 1] : 0;
    const bool lazy = (y & (1u << 16)) != 0;
    const bool mand = (y & (1u << 17)) != 0;
    const bool whole = (y & (1u << 19)) != 0;
    const bool zero_sets_empty = (y & (1u << 18)) != 0;
    for (uint32_t t = 0; t <= kmax; t++) { // nogc: 执行器不分配 GC 对象（caps 为 C 数组）
        const uint32_t k = lazy ? t : kmax - t;
        const uint32_t end_sp = bounds[k];
        if (g) {
            if (k > 0) {
                if (whole) {
                    c.caps[2 * g] = mand ? old0 : (int32_t)sp;
                    c.caps[2 * g + 1] = (int32_t)end_sp;
                } else {
                    c.caps[2 * g] = (int32_t)bounds[k - 1];
                    c.caps[2 * g + 1] = (int32_t)end_sp;
                }
            } else if (zero_sets_empty) {
                c.caps[2 * g] = (int32_t)sp;
                c.caps[2 * g + 1] = (int32_t)sp;
            } else {
                c.caps[2 * g] = old0;
                c.caps[2 * g + 1] = old1;
            }
        }
        if (rex_exec(c, pc + 1, end_sp))
            return true;
    }
    if (g) {
        c.caps[2 * g] = old0;
        c.caps[2 * g + 1] = old1;
    }
    return false;
}

__attribute__((noinline)) static bool rex_exec(RexCtx &c, uint32_t pc, uint32_t sp) {
    // 单起点上限（steps 自 step_base 起算）+ 总预算：
    // 主模式总预算按 RE_STEP_PER_POS_MAIN 给每个候选起点留出足够回溯（a*b 这类二次回溯
    // 不被误报）；零宽/可空模式每起点重开单起点预算时用 steps_prior 累计，仍受总额约束。
    // 前后顾子程序另记 look_steps（更紧的 RE_STEP_PER_POS），防止每起点重开预算放大。
    if (++c.steps - c.step_base > RE_STEP_LIMIT || (c.in_look && ++c.look_steps > c.look_total) ||
        (!c.per_start_reset && c.steps > c.step_total) || c.steps_prior + (c.steps - c.step_base) > c.step_total ||
        ++c.depth > RE_DEPTH_LIMIT) {
        c.depth--;
        pyl_error(*c.vm, EXC_RUNTIME, "regex backtrack/depth limit exceeded (pathological pattern?)");
    }
    const RegexProg &prog = *c.prog;
    while (true) { // nogc: 执行器不分配 GC 对象（caps 为 C 数组）
        const uint8_t op = prog.code_op[pc];
        switch (op) {
        case R_CHAR:
            if (sp >= c.n || c.s[sp] != prog.code_x[pc]) {
                c.depth--;
                return false;
            }
            pc++;
            sp++;
            continue;
        case R_CLASS: {
            if (sp >= c.n) {
                c.depth--;
                return false;
            }
            uint32_t adv = 1;
            if (!re_class_match_at(prog, prog.code_x[pc], c, sp, &adv)) {
                c.depth--;
                return false;
            }
            pc++;
            sp += adv; // str：按码点区间匹配并消费整个码点
            continue;
        }
        case R_ANY:
            if (sp >= c.n) {
                c.depth--;
                return false;
            }
            if (c.s[sp] == '\n') {
                c.depth--;
                return false;
            } // S 由解析期分流 R_ANYALL
            pc++;
            sp += rex_char_adv(c, sp);
            continue;
        case R_ANYALL:
            if (sp >= c.n) {
                c.depth--;
                return false;
            }
            pc++;
            sp += rex_char_adv(c, sp);
            continue;
        case R_BACKREF: {
            uint32_t arg = prog.code_x[pc];
            uint32_t g = arg & 0x7FFFFFFFu;
            bool ic = (arg >> 31) != 0;
            int32_t a = c.caps[2 * g], b = c.caps[2 * g + 1];
            if (a < 0 || b < a) {
                c.depth--;
                return false;
            }
            uint32_t len = (uint32_t)(b - a);
            bool eq = (uint64_t)sp + len <= c.n;
            if (eq && len) {
                if (ic) { // re.I 作用域：ASCII 大小写折叠（与解析期字面量折叠同口径）
                    for (uint32_t k = 0; k < len; k++) {
                        unsigned char x = (unsigned char)c.s[sp + k], y = (unsigned char)c.s[a + k];
                        if (x >= 'A' && x <= 'Z')
                            x = (unsigned char)(x + 32);
                        if (y >= 'A' && y <= 'Z')
                            y = (unsigned char)(y + 32);
                        if (x != y) {
                            eq = false;
                            break;
                        }
                    }
                } else {
                    eq = memcmp(c.s + sp, c.s + a, len) == 0;
                }
            }
            if (!eq) {
                c.depth--;
                return false;
            }
            pc++;
            sp += len;
            continue;
        }
        case R_LOOK:
            if (rex_look(c, pc, sp)) {
                pc++;
                continue;
            } // 前后顾结果符合预期 → 零宽通过
            c.depth--;
            return false;
        case R_SPLIT:
            if (rex_exec(c, prog.code_x[pc], sp)) {
                c.depth--;
                return true;
            }
            pc = prog.code_y[pc];
            continue;
        case R_MARK: { // 循环入口位置：回溯时必须恢复旧值，否则内层迭代改写 loop_sp 后回溯进空分支
            const uint32_t id = prog.code_x[pc] & 255u;
            const int32_t old = c.loop_sp[id];
            c.loop_sp[id] = (int32_t)sp;
            if (rex_exec(c, pc + 1, sp)) {
                c.depth--;
                return true;
            }
            c.loop_sp[id] = old;
            c.depth--;
            return false;
        }
        case R_PROGRESS: // 体跑完位置没动：这一轮是空迭代——循环到此为止，从出口继续
            // 空匹配终止循环且算成功，这一轮体里的捕获保留
            if (c.loop_sp[prog.code_x[pc] & 255u] == (int32_t)sp) {
                pc = prog.code_y[pc];
                continue;
            }
            pc++;
            continue;
        case R_JMP:
            pc = prog.code_x[pc];
            continue;
        case R_COND: // 组参与（caps 起点非 -1）→ yes 直落；否则 no
            if (c.caps[2 * prog.code_x[pc]] >= 0) {
                pc++;
                continue;
            }
            pc = prog.code_y[pc];
            continue;
        case R_SAVE: {
            int32_t old = c.caps[prog.code_x[pc]];
            c.caps[prog.code_x[pc]] = (int32_t)sp;
            if (rex_exec(c, pc + 1, sp)) {
                c.depth--;
                return true;
            }
            c.caps[prog.code_x[pc]] = old;
            c.depth--;
            return false;
        }
        case R_BOL:
            if (!(sp == 0 || c.s[sp - 1] == '\n')) {
                c.depth--;
                return false;
            }
            pc++;
            continue;
        case R_EOL:
            if (!(sp == c.n || c.s[sp] == '\n')) {
                c.depth--;
                return false;
            }
            pc++;
            continue;
        case R_BOI:
            if (sp != 0) {
                c.depth--;
                return false;
            }
            pc++;
            continue;
        case R_EOI:
            if (sp != c.n) {
                c.depth--;
                return false;
            }
            pc++;
            continue;
        case R_EOI_NL: // 非 M 的 '$'：串尾或最后一个换行之前（CPython AT_END）
            if (!(sp == c.n || (sp + 1 == c.n && c.s[sp] == '\n'))) {
                c.depth--;
                return false;
            }
            pc++;
            continue;
        case R_WB: {
            bool before = sp > 0 && rex_word(c.s[sp - 1]);
            bool after = sp < c.n && rex_word(c.s[sp]);
            if (before == after) {
                c.depth--;
                return false;
            }
            pc++;
            continue;
        }
        case R_NWB: {
            bool before = sp > 0 && rex_word(c.s[sp - 1]);
            bool after = sp < c.n && rex_word(c.s[sp]);
            if (before != after) {
                c.depth--;
                return false;
            }
            pc++;
            continue;
        }
        case R_REP: {
            // 单字符原子的 *：先一口气吃满，再按贪婪 / 惰性序逐个起点尝试后继；纯 ASCII 走零分配字节路径。
            bool r = (c.is_str && !c.is_ascii) ? rex_rep_str(c, pc, sp, prog) : rex_rep_bytes(c, pc, sp, prog);
            c.depth--;
            return r;
        }
        case R_MATCH:
            if (c.full_anchor && sp != c.n) { // fullmatch：未到尾即拒绝本路径，继续回溯
                c.depth--;
                return false;
            }
            if (c.end_require >= 0 && sp != (uint32_t)c.end_require) { // 后顾：结束位置不符须继续回溯
                c.depth--;
                return false;
            }
            c.caps[1] = (int32_t)sp;
            c.depth--;
            return true;
        }
    }
}

// ---- str|bytes 统一视图 ----
struct SubjV {
    const char *p;
    uint32_t n;
    bool is_b;
    bool is_ascii = false;
};

// ---------------- 匹配驱动 ----
// 整次搜索的总预算 = RE_STEP_LIMIT + 每候选起点额度 × 候选起点数（见 re_search_from）。
// 主模式额度按"单起点可能 legitimately 回溯 O(剩余长度)"给足（a*b 等二次回溯不误报）；
// 前后顾额度更紧：断言子程序的成本不应随起点线性放大。
constexpr uint64_t RE_STEP_PER_POS_MAIN = 131'072;
constexpr uint64_t RE_STEP_PER_POS_LOOK = 4096;

static bool re_search_from(VM &vm, const RegexProg &prog, const SubjV &s, uint32_t start, int32_t *caps) {
    if (start > s.n)
        start = s.n;
    const uint32_t plen = (uint32_t)prog.prefix.size();
    if (s.n - start < prog.min_len)
        return false;
    if (prog.literal) { // 纯字面量：整段匹配即前缀本身（ngroups == 0，caps 仅 2 槽）
        int64_t r = strfind::fastsearch(s.p + start, (int64_t)(s.n - start), (const char *)prog.prefix.data(),
                                        (int64_t)plen, INT64_MAX, strfind::FAST_SEARCH);
        if (r < 0)
            return false;
        caps[0] = (int32_t)(start + r);
        caps[1] = (int32_t)(start + r + plen);
        return true;
    }
    const bool anchored = !prog.code_op.empty() && prog.code_op[0] == R_BOI;
    // 最晚候选起点：空匹配合法（min_len 为 0 或模式可能零宽匹配时最晚起点就是 n）。
    const bool may_empty = prog.min_len == 0;
    const uint32_t limit = may_empty ? s.n : s.n - prog.min_len;
    RexCtx ctx;
    ctx.vm = &vm;
    ctx.s = (const uint8_t *)s.p;
    ctx.n = s.n;
    ctx.prog = &prog;
    ctx.caps = caps;
    ctx.per_start_reset = prog.per_start_reset;
    ctx.is_str = !s.is_b;
    ctx.is_ascii = s.is_ascii;
    // 主模式总预算对两类都生效：非重置族用累计 steps，直接比较；重置族用 steps_prior 累计。
    ctx.step_total = RE_STEP_LIMIT + RE_STEP_PER_POS_MAIN * (uint64_t)(limit - start + 1);
    // 前后顾总额：零宽/可空模式的主循环每起点重置，但 look 子程序的累计步数不重置，
    // 否则 `(?=...)*n` 之类可在每个起点各自烧掉满额预算（旧版每 look 还独立预算）。
    ctx.look_total = RE_STEP_LIMIT + RE_STEP_PER_POS_LOOK * (uint64_t)(limit - start + 1);
    uint32_t pos = start;
    while (pos <= limit) { // nogc: 执行器不分配 GC 对象（caps 为 C 数组）
        if (!s.is_b) {     // str 候选起点必须落在码点边界（跳过 UTF-8 续字节）
            while (pos <= limit && pos < s.n && ((unsigned char)s.p[pos] & 0xC0) == 0x80)
                pos++;
            if (pos > limit)
                return false;
        }
        if (!anchored) {
            if (plen) {
                int64_t r = strfind::fastsearch(s.p + pos, (int64_t)(s.n - pos), (const char *)prog.prefix.data(),
                                                (int64_t)plen, INT64_MAX, strfind::FAST_SEARCH);
                if (r < 0)
                    return false;
                pos += (uint32_t)r;
                if (pos > limit)
                    return false;
            } else if (prog.has_first_set) {
                while (pos <= limit && !bm_has(prog.first_set, (uint8_t)s.p[pos]))
                    pos++;
                if (pos > limit)
                    return false;
            }
        }
        if (!s.is_b) { // H-30：快速扫描后也必须是码点边界（拒绝续字节起始匹配）
            while (pos <= limit && pos < s.n && ((unsigned char)s.p[pos] & 0xC0) == 0x80)
                pos++;
            if (pos > limit)
                return false;
        }
        for (uint32_t i = 0; i < 2 * (prog.ngroups + 1); i++)
            caps[i] = -1;
        caps[0] = (int32_t)pos;
        if (prog.per_start_reset) {
            ctx.steps = 0; // 旧语义：每起点一份预算（单起点成本无界的模式）
            ctx.step_base = 0;
        } else {
            ctx.step_base = ctx.steps; // steps 累计不重置（总额预算族）
        }
        ctx.depth = 0;
        if (rex_exec(ctx, 0, pos))
            return true;
        if (prog.per_start_reset)
            ctx.steps_prior += ctx.steps - ctx.step_base;
        if (anchored)
            return false;
        pos++;
    }
    return false;
}

// ---- str|bytes 统一辅助 ----
// 🔴 memoryview 轮偏差：re 主串不收 memoryview（CPython 收）。
static SubjV subj_view(VM &vm, Value v, const char *who) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
        Str *s = (Str *)v_ptr(v);
        return {s->data, s->len, false, (s->h.flags & GC_ASCII) != 0};
    }
    if (v_is_memview(v))
        pyl_error(vm, EXC_TYPE, "%s: memoryview is not supported (use bytes(mv))", who);
    if (v_is_byteslike(v))
        return {(const char *)v_bl_data(v), v_bl_len(v), true, true};
    pyl_error(vm, EXC_TYPE, "%s expects str or bytes", who);
}
// pattern×subject 混型拒绝（CPython：cannot use a string pattern on a bytes-like object）
static void subj_check_mix(VM &vm, Regex *re, Value subj) {
    bool pb = v_is_byteslike(re->pattern), sb = v_is_byteslike(subj);
    if (pb != sb)
        pyl_error(vm, EXC_TYPE, "cannot use a %s pattern on a %s-like object", pb ? "bytes" : "string",
                  pb ? "string" : "bytes");
}
// 组切片：按 subject 类型产 str|bytes
static Value subj_slice(VM &vm, Value subj, int32_t a, int32_t b) {
    if (v_is_byteslike(subj)) {
        // bytearray 可变：Match 建立之后它可能被改短（re.sub 的回调里、或 match
        // 之后）——记下的区间按当前长度夹取，不越界读
        const int32_t len = (int32_t)v_bl_len(subj);
        if (a < 0)
            a = 0;
        if (b > len)
            b = len;
        if (b <= a)
            return v_ptrv(pyl_new_bytes(vm, "", 0));
        return v_ptrv(pyl_new_bytes(vm, (const char *)v_bl_data(subj) + a, (uint32_t)(b - a)));
    }
    Str *s = (Str *)v_ptr(subj);
    return v_ptrv(pyl_str_new(vm, s->data + a, (uint32_t)(b - a), false));
}
static Value subj_empty(VM &vm, bool is_b) {
    return is_b ? v_ptrv(pyl_new_bytes(vm, "", 0)) : v_ptrv(pyl_str_new(vm, "", 0, false));
}

static Value make_match(VM &vm, Regex *re, Value subject, const int32_t *caps, int32_t pos = 0, int32_t endpos = -1) {
    uint32_t ng = ((const RegexProg *)re->prog)->ngroups;
    ReMatch *m = (ReMatch *)gc_alloc(vm, T_REMATCH, sizeof(ReMatch) + 2 * (ng + 1) * sizeof(int32_t));
    m->subject = subject;
    gc_barrier(vm, (GCObject *)m, subject); // subject 可为 T_BYTEARRAY（可搬）；清扫期 ReMatch 出生即 OLD
    m->re = re;
    m->ngrp = ng;
    SubjV sv = subj_view(vm, subject, "subject");
    m->pos = pos;
    m->endpos = endpos < 0 ? (int32_t)sv.n : endpos;
    for (uint32_t i = 0; i < 2 * (ng + 1); i++)
        m->spans[i] = caps[i];
    return v_ptrv(m);
}

// mode: 0=match（锚定起点）1=search 2=fullmatch（起点锚定+消费至尾）。
// pos/endpos 为绝对下标（调用方已钳位）；锚点/后顾/词边界仍按完整主串判定。
static Value re_do_match(VM &vm, Regex *re, Value subj, int mode, uint32_t pos, uint32_t endpos) {
    const RegexProg *prog = (const RegexProg *)re->prog;
    SubjV sv = subj_view(vm, subj, "subject");
    if (endpos > sv.n)
        endpos = sv.n;
    if (pos > endpos || pos > sv.n)
        return VAL_NONE;
    SubjV view{sv.p, endpos, sv.is_b, sv.is_ascii};
    std::vector<int32_t> caps(2 * (prog->ngroups + 1));
    bool ok = false;
    if (view.n - pos < prog->min_len)
        return VAL_NONE;
    if (mode == 0 || mode == 2) {
        RexCtx ctx;
        ctx.vm = &vm;
        ctx.s = (const uint8_t *)view.p;
        ctx.n = view.n;
        ctx.prog = prog;
        ctx.caps = caps.data();
        ctx.full_anchor = (mode == 2);
        ctx.is_str = !view.is_b;
        ctx.is_ascii = view.is_ascii;
        for (uint32_t i = 0; i < caps.size(); i++)
            caps[i] = -1;
        caps[0] = (int32_t)pos;
        if (rex_exec(ctx, 0, pos))
            ok = true; // mode 2 的到末尾已由 full_anchor 保证（caps[1] 必 == n）
    } else {
        ok = re_search_from(vm, *prog, view, pos, caps.data());
    }
    if (!ok)
        return VAL_NONE;
    return make_match(vm, re, subj, caps.data(), (int32_t)pos, (int32_t)endpos);
}

// 全部匹配迭代（findall/finditer/sub/split 共用；模板接收 lambda，免 std::function 类型擦除临时体）
template <typename F> static void re_iter_all(VM &vm, Regex *re, const SubjV &sv, const F &fn) {
    const RegexProg *prog = (const RegexProg *)re->prog;
    std::vector<int32_t> caps(2 * (prog->ngroups + 1));
    uint32_t pos = 0;
    while (pos <= sv.n) {
        // 一个匹配一轮——回调里建的 Match 对象与回调产物由调用方 RootScope 槽在轮末覆盖/释放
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

// 组切片：按 subject 类型产 str|bytes；未参与组返回 VAL_UNDEF
static Value match_group_val(VM &vm, ReMatch *m, uint32_t g) {
    int32_t a = m->spans[2 * g], b = m->spans[2 * g + 1];
    if (a < 0)
        return VAL_UNDEF;
    return subj_slice(vm, m->subject, a, b);
}

// 组索引解析：int 直用；str 查命名组表（Pattern.names）
static bool match_group_index(VM &vm, ReMatch *m, Value v, uint32_t *out) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
        Str *name = (Str *)v_ptr(v);
        const RegexProg *prog = (const RegexProg *)m->re->prog;
        for (auto &np : prog->names)
            if (np.first.size() == name->len && memcmp(np.first.data(), name->data, name->len) == 0) {
                *out = np.second;
                return true;
            }
        pyl_error(vm, EXC_INDEX, "no such group");
    }
    int64_t g;
    // 与 int64 比：原先先截成 uint32 再比——group(2**32) 截成 0，返回整段匹配
    if (!v_as_int64(vm, v, &g) || g < 0 || g > (int64_t)m->ngrp)
        pyl_error(vm, EXC_INDEX, "no such group");
    *out = (uint32_t)g;
    return true;
}

// ---------------- re 模块 natives ----
#define MSELF ARG(0)

static Regex *as_regex(VM &vm, Value v) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_REGEX))
        pyl_error(vm, EXC_TYPE, "expected compiled regex");
    return (Regex *)v_ptr(v);
}
static ReMatch *as_match(VM &vm, Value v) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_REMATCH))
        pyl_error(vm, EXC_TYPE, "expected regex match object");
    return (ReMatch *)v_ptr(v);
}

// pattern 为 str/bytes 时现场编译的 fresh Regex 仅存 C++ 局部（Value 即弃）
static Value re_arg_pattern(VM &vm, Value v, uint32_t flags) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_REGEX)
        return v;
    if ((v_is_ptr(v) && v_ptr(v)->tt == T_STR) || v_is_byteslike(v))
        return re_compile_wrapped(vm, v, flags);
    pyl_error(vm, EXC_TYPE, "re pattern must be str, bytes or compiled pattern");
}
static int64_t opt_int(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, int idx, const char *name) {
    int64_t v = 0;
    if (nargs > idx)
        return v_as_int64(vm, vm.co->vs.slots[args_base + idx], &v) ? v : 0;
    Value kv;
    if (kw && dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, name), &kv) && v_as_int64(vm, kv, &v))
        return v;
    return 0;
}
static uint32_t opt_flags(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, int idx) {
    return (uint32_t)opt_int(vm, args_base, nargs, kw, idx, "flags");
}

// ---- 模块形实现——不对外注册，Pattern 方法 rm_* 与 stdlib/re.pyl 前端经此复用
static Value rn_compile(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    uint32_t flags = opt_flags(vm, args_base, nargs, KW(), 1);
    Value pat = nargs >= 1 ? ARG(0) : VAL_NONE;
    if (nargs < 1 || !((v_is_ptr(pat) && v_ptr(pat)->tt == T_STR) || v_is_byteslike(pat)))
        pyl_error(vm, EXC_TYPE, "re.compile(pattern, flags=0) expects str or bytes");
    return re_compile_wrapped(vm, pat, flags);
}
// 实参个数下限：模块级入口与 Pattern 方法此前不设防——re.search("ab") / re.search / pat.search
// 把调用方寄存器的残留当成模式和主串
static void need_args(VM &vm, int nargs, int n, const char *who) {
    if (nargs < n)
        pyl_error(vm, EXC_TYPE, "%s() missing required argument%s (%d given, need %d)", who, n - 1 == 1 ? "" : "s",
                  nargs < 0 ? 0 : nargs, n);
}
static Value rn_match(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    need_args(vm, nargs, 2, "match");
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    uint32_t flags = opt_flags(vm, args_base, nargs, KW(), 2);
    Value pat = ARG(0); // flags 的 kw 查询可重入搬迁：之后按当前栈槽重取
    RootScope s(vm);
    Value rev = re_arg_pattern(vm, pat, flags);
    Root<Value> lpre(RootLocalTag{}, vm, rev);
    Regex *re = (Regex *)v_ptr(rev);
    subj_check_mix(vm, re, ARG(1));
    SubjV sv = subj_view(vm, ARG(1), "subject");
    return re_do_match(vm, re, ARG(1), 0, 0, sv.n);
}
static Value rn_findall(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    need_args(vm, nargs, 2, "findall");
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    uint32_t flags = opt_flags(vm, args_base, nargs, KW(), 2);
    Value pat = ARG(0);
    RootScope s(vm);
    Value rev = re_arg_pattern(vm, pat, flags);
    Root<Value> lpre(RootLocalTag{}, vm, rev);
    Regex *re = (Regex *)v_ptr(rev);
    subj_check_mix(vm, re, ARG(1));
    Value subj = ARG(1);
    SubjV sv = subj_view(vm, subj, "subject");
    List *out = pyl_new_list(vm);
    s.pin(v_ptrv(out));
    RootScope::Slot pin_it = s.slot(VAL_NONE);
    RootScope::Slot pin_scratch = s.slot(VAL_NONE);
    re_iter_all(vm, re, sv, [&](const int32_t *caps, uint32_t ng) {
        Value item;
        if (ng == 0) {
            item = subj_slice(vm, subj, caps[0], caps[1]);
        } else if (ng == 1) {
            int32_t a = caps[2], b = caps[3];
            item = a < 0 ? subj_empty(vm, sv.is_b) : subj_slice(vm, subj, a, b);
        } else {
            List *t = nullptr;
            Value sv_t = s.get(pin_scratch);
            if (sv_t == VAL_NONE) {
                t = pyl_new_list(vm);
                s.set(pin_scratch, v_ptrv(t));
            } else {
                t = (List *)v_ptr(sv_t);
                t->size = 0;
            }
            for (uint32_t g = 1; g <= ng; g++) {
                int32_t a = caps[2 * g];
                Value gs = a < 0 ? subj_empty(vm, sv.is_b) : subj_slice(vm, subj, a, caps[2 * g + 1]);
                t = (List *)v_ptr(s.get(pin_scratch));
                list_push(vm, t, gs);
            }
            t = (List *)v_ptr(s.get(pin_scratch));
            item = v_ptrv(pyl_new_tuple(vm, t->items, t->size));
            ((List *)v_ptr(s.get(pin_scratch)))->size = 0;
        }
        s.set(pin_it, item); // push 前临时根
        list_push(vm, out, item);
        return true;
    });
    return v_ptrv(out);
}
static Value rn_finditer(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    need_args(vm, nargs, 2, "finditer");
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    uint32_t flags = opt_flags(vm, args_base, nargs, KW(), 2);
    Value pat = ARG(0);
    RootScope s(vm); // re / out / Match 槽统一由作用域回收
    Value rev = re_arg_pattern(vm, pat, flags);
    Root<Value> lpre(RootLocalTag{}, vm, rev);
    Regex *re = (Regex *)v_ptr(rev);
    subj_check_mix(vm, re, ARG(1));
    Value subj = ARG(1);
    SubjV sv = subj_view(vm, subj, "subject");
    List *out = pyl_new_list(vm);
    s.pin(v_ptrv(out));
    RootScope::Slot pin_m = s.slot(VAL_NONE);
    re_iter_all(vm, re, sv, [&](const int32_t *caps, uint32_t) {
        Value m = make_match(vm, re, subj, caps);
        s.set(pin_m, m);
        list_push(vm, out, m);
        return true;
    });
    return v_ptrv(out);
}
// sub(subn=false) / subn(subn=true)：单次扫描完成替换并统计命中次数
static Value re_sub_common(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, bool want_count) {
    need_args(vm, nargs, 3, want_count ? "subn" : "sub");
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    uint32_t flags = opt_flags(vm, args_base, nargs, KW(), 4);
    Value pat = ARG(0);
    RootScope s(vm); // re / subj / Match 槽统一由作用域回收
    Value rev = re_arg_pattern(vm, pat, flags);
    Root<Value> lpre(RootLocalTag{}, vm, rev);
    Regex *re = (Regex *)v_ptr(rev);
    Value repl = ARG(1);
    Root<Value> lprepl(RootLocalTag{}, vm, repl); // 回调可搬（T_FUNCTION/T_BOUND）：每轮 pyl_call 用更新后的局部
    bool fn_repl = !((v_is_ptr(repl) && v_ptr(repl)->tt == T_STR) || v_is_byteslike(repl));
    subj_check_mix(vm, re, ARG(2));
    if (!fn_repl)
        subj_check_mix(vm, re, repl); // 字面 repl 须与 pattern 同型
    Value subj = ARG(2);
    Root<Value> lpsubj(RootLocalTag{}, vm, subj);
    int64_t count = opt_int(vm, args_base, nargs, KW(), 3, "count");
    SubjV sv = subj_view(vm, subj, "subject");
    // 主题是 bytearray 且替换是回调
    if (fn_repl && v_is_ptr(subj) && v_ptr(subj)->tt == T_BYTEARRAY) {
        Bytes *snap = pyl_new_bytes(vm, v_bl_data(subj), v_bl_len(subj));
        s.pin(v_ptrv(snap));
        sv = SubjV{(const char *)snap->data, snap->len, sv.is_b};
    }
    // W6b：短 Str/Bytes 可在 make_match / pyl_call(repl) 期间被 minor GC 搬移；拷贝为稳定缓冲。
    std::string subj_buf(sv.p ? sv.p : "", sv.n);
    sv.p = subj_buf.data();
    SubjV rv = fn_repl ? SubjV{nullptr, 0, sv.is_b} : subj_view(vm, repl, "repl");
    std::string repl_buf;
    if (!fn_repl) {
        repl_buf.assign(rv.p ? rv.p : "", rv.n);
        rv.p = repl_buf.data();
    }
    // count 在位置 3 或关键字；flags 在位置 4（模块级 pattern, repl, string, count, flags）
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb); // put 的 OOM/用户异常窗——异常出口兜底；多路径出口自动摘登记
    uint32_t last = 0, done = 0;
    RootScope::Slot pin_m = s.slot(VAL_NONE);
    re_iter_all(vm, re, sv, [&](const int32_t *caps, uint32_t ng) -> bool {
        // 0 = 不限；负数 = 零次（同 rn_split）。已达上限：余下主串由循环后的 tail 拼回——停止扫描
        if (count < 0 || (count > 0 && done >= (uint64_t)count))
            return false;
        sb.put(vm, sv.p + last, (uint32_t)caps[0] - last);
        Value m = make_match(vm, re, subj, caps);
        s.set(pin_m, m);
        if (fn_repl) {
            Value r = pyl_call(vm, repl, &m, 1);
            SubjV rs = subj_view(vm, r, "repl callback result");
            if (rs.is_b != sv.is_b)
                pyl_error(vm, EXC_TYPE, "sequence item: expected %s, %s found", sv.is_b ? "bytes-like object" : "str",
                          rs.is_b ? "bytes-like object" : "str");
            sb.put(vm, rs.p, rs.n);
        } else {
            uint32_t i = 0;
            while (i < rv.n) {
                char ch = rv.p[i];
                if (ch != '\\') {
                    sb.putc1(vm, ch);
                    i++;
                    continue;
                }
                if (i + 1 >= rv.n) {
                    sb.putc1(vm, '\\');
                    i++;
                    continue;
                }
                char nx = rv.p[i + 1];
                if (nx == '\\') {
                    sb.putc1(vm, '\\');
                    i += 2;
                    continue;
                }
                if (nx == 'g' && i + 2 < rv.n && rv.p[i + 2] == '<') {
                    uint32_t j = i + 3, name_at = j;
                    while (j < rv.n && rv.p[j] != '>')
                        j++;
                    if (j >= rv.n)
                        pyl_throw_module_exc(vm, "_re", "error", "%s", "missing '>' in group name");
                    uint32_t nlen = j - name_at;
                    if (nlen == 0)
                        pyl_throw_module_exc(vm, "_re", "error", "%s", "missing group name in replacement template");
                    bool all_digits = true;
                    for (uint32_t k = name_at; k < j; k++)
                        if (rv.p[k] < '0' || rv.p[k] > '9') {
                            all_digits = false;
                            break;
                        }
                    uint32_t g = 0;
                    if (all_digits) {
                        for (uint32_t k = name_at; k < j; k++)
                            if (g <= 1000000u)
                                g = g * 10 + (uint32_t)(rv.p[k] - '0');
                        if (g > ng) {
                            char eb[64];
                            snprintf(eb, sizeof eb, "invalid group reference %u", g);
                            pyl_throw_module_exc(vm, "_re", "error", "%s", eb);
                        }
                    } else {
                        // 命名组引用 \g<name>（CPython 支持；此前非数字一律误报 missing '>'，审计-11 L8）
                        const RegexProg *prog = (const RegexProg *)re->prog;
                        bool found = false;
                        for (auto &np : prog->names)
                            if (np.first.size() == nlen && memcmp(np.first.data(), rv.p + name_at, nlen) == 0) {
                                g = np.second;
                                found = true;
                                break;
                            }
                        if (!found)
                            pyl_throw_module_exc(vm, "_re", "error", "%s",
                                                 "unknown group name in replacement template");
                    }
                    if (caps[2 * g] >= 0)
                        sb.put(vm, sv.p + caps[2 * g], (uint32_t)(caps[2 * g + 1] - caps[2 * g]));
                    i = j + 1;
                    continue;
                }
                if (nx >= '0' && nx <= '9') { // 组引用（0=整匹配；1–2 位；\12 引用第 12 组）
                    uint32_t g = (uint32_t)(nx - '0'), k = i + 2;
                    if (k < rv.n && rv.p[k] >= '0' && rv.p[k] <= '9') {
                        g = g * 10 + (uint32_t)(rv.p[k] - '0');
                        k++;
                    }
                    if (g > ng) {
                        char eb[64];
                        snprintf(eb, sizeof eb, "invalid group reference %u", g);
                        pyl_throw_module_exc(vm, "_re", "error", "%s", eb);
                    }
                    if (caps[2 * g] >= 0)
                        sb.put(vm, sv.p + caps[2 * g], (uint32_t)(caps[2 * g + 1] - caps[2 * g]));
                    i = k;
                    continue;
                }
                switch (nx) {
                case 'n':
                    sb.putc1(vm, '\n');
                    break;
                case 'r':
                    sb.putc1(vm, '\r');
                    break;
                case 't':
                    sb.putc1(vm, '\t');
                    break;
                case 'f':
                    sb.putc1(vm, '\f');
                    break;
                case 'v':
                    sb.putc1(vm, '\v');
                    break;
                case 'a':
                    sb.putc1(vm, '\a');
                    break;
                case 'b':
                    sb.putc1(vm, '\b');
                    break;
                default:
                    if ((nx >= 'A' && nx <= 'Z') || (nx >= 'a' && nx <= 'z')) {
                        char eb[32];
                        snprintf(eb, sizeof eb, "bad escape \\%c", nx);
                        pyl_throw_module_exc(vm, "_re", "error", "%s", eb);
                    }
                    sb.putc1(vm, nx);
                    break;
                }
                i += 2;
            }
        }
        done++;
        last = caps[1] >= caps[0] ? (uint32_t)caps[1] : (uint32_t)caps[0];
        return count <= 0 || done < (uint64_t)count; // 够数即停：不再找下一个匹配
    });
    if (sv.n > last)
        sb.put(vm, sv.p + last, sv.n - last);
    Value res;
    if (sv.is_b) { // bytes 模式：缓冲直转 bytes
        Bytes *b = pyl_new_bytes(vm, sb.p, sb.len);
        sb.free_buf(vm);
        res = v_ptrv(b);
    } else {
        res = v_ptrv(sb.finish(vm, false));
    }
    if (!want_count)
        return res;
    auto sres = s.slot(res);
    Value cntv = pyl_int(vm, (int64_t)done);
    Value vals[2] = {s.get(sres), cntv};
    return v_ptrv(pyl_new_tuple(vm, vals, 2));
}
static Value rn_sub(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return re_sub_common(vm, args_base, nargs, kw, false);
}
static Value rn_split(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    need_args(vm, nargs, 2, "split");
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    uint32_t flags = opt_flags(vm, args_base, nargs, KW(), 3);
    Value pat = ARG(0);
    RootScope s(vm); // re / out / 临时项槽统一由作用域回收
    Value rev = re_arg_pattern(vm, pat, flags);
    Root<Value> lpre(RootLocalTag{}, vm, rev);
    Regex *re = (Regex *)v_ptr(rev);
    subj_check_mix(vm, re, ARG(1));
    Value subj = ARG(1);
    Root<Value> lpsubj(RootLocalTag{}, vm, subj);
    int64_t maxsplit = opt_int(vm, args_base, nargs, KW(), 2, "maxsplit");
    re = (Regex *)v_ptr(lpre.get());
    subj = lpsubj.get();
    SubjV sv = subj_view(vm, subj, "subject");
    List *out = pyl_new_list(vm);
    s.pin(v_ptrv(out));
    RootScope::Slot pin_it = s.slot(VAL_NONE);
    uint32_t last = 0, nsplits = 0;
    re_iter_all(vm, re, sv, [&](const int32_t *caps, uint32_t ng) -> bool {
        // 0 = 不限；负数 = 零次（CPython 3.12 同：re.split(p, s, -1) 不切、re.sub(p, r, s, -1) 不换）。
        if (maxsplit < 0 || (maxsplit > 0 && nsplits >= (uint64_t)maxsplit))
            return false;
        Value piece = subj_slice(vm, subj, (int32_t)last, caps[0]);
        s.set(pin_it, piece);
        list_push(vm, out, piece);
        for (uint32_t g = 1; g <= ng; g++) {
            int32_t a = caps[2 * g];
            Value gp = a < 0 ? VAL_NONE // CPython：未参与匹配的捕获组输出 None（str/bytes 同）
                             : subj_slice(vm, subj, a, caps[2 * g + 1]);
            s.set(pin_it, gp);
            list_push(vm, out, gp);
        }
        nsplits++;
        last = caps[1] >= caps[0] ? (uint32_t)caps[1] : (uint32_t)caps[0];
        return maxsplit <= 0 || nsplits < (uint64_t)maxsplit; // 够数即停
    });
    Value tail = subj_slice(vm, subj, (int32_t)last, (int32_t)sv.n);
    s.set(pin_it, tail);
    list_push(vm, out, tail);
    return v_ptrv(out);
}
static Value rn_escape(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || !((v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR) || v_is_byteslike(ARG(0))))
        pyl_error(vm, EXC_TYPE, "re.escape expects str or bytes");
    SubjV sv = subj_view(vm, ARG(0), "escape");
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    for (uint32_t i = 0; i < sv.n; i++) {
        unsigned char c = (unsigned char)sv.p[i];
        if (isalnum(c) || c == '_' || (!sv.is_b && c >= 0x80))
            sb.putc1(vm, (char)c);
        else {
            sb.putc1(vm, '\\');
            sb.putc1(vm, (char)c);
        }
    }
    if (sv.is_b) {
        Bytes *b = pyl_new_bytes(vm, sb.p, sb.len);
        sb.free_buf(vm);
        return v_ptrv(b);
    }
    Value _sb_r = v_ptrv(sb.finish(vm, false));
    return _sb_r;
}

// ---- Pattern 方法（MSELF = Regex；ARG(0)=self 与模块级 pattern 形位对齐） ----
// Pattern.match/search/fullmatch 的可选 pos/endpos（位置参数或关键字）。
// 语义对齐 CPython：pos<0 钳到 0；endpos<0 或 pos>endpos/len → 无匹配；
// endpos>len 钳到 len；锚点/后顾仍按完整主串判定。
static bool re_bounds(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, const SubjV &sv, const char *who,
                      uint32_t *pos, uint32_t *endpos) {
    if (nargs > 4)
        pyl_error(vm, EXC_TYPE, "%s() takes at most 3 arguments (%d given)", who, nargs - 1);
    // pos/endpos 两次查 kw：generic 键的 __eq__ 可搬迁字典，Handle 槽随 GC 更新。
    int64_t p = 0, e = (int64_t)sv.n;
    bool has_end = false;
    auto rd = [&](int idx, const char *name, int64_t *out) -> bool {
        if (nargs > idx) {
            if (!v_as_int64(vm, ARG(idx), out))
                pyl_error(vm, EXC_TYPE, "%s must be an integer", name);
            return true;
        }
        Value kv;
        if (kw && dict_get_str(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, name), &kv)) {
            if (!v_as_int64(vm, kv, out))
                pyl_error(vm, EXC_TYPE, "%s must be an integer", name);
            return true;
        }
        return false;
    };
    rd(2, "pos", &p);
    has_end = rd(3, "endpos", &e);
    if (p < 0)
        p = 0;
    if (p > (int64_t)sv.n)
        return false;
    if (!has_end)
        e = (int64_t)sv.n;
    if (e < 0)
        return false;
    if (e > (int64_t)sv.n)
        e = (int64_t)sv.n;
    if (e < p)
        return false;
    *pos = (uint32_t)p;
    *endpos = (uint32_t)e;
    return true;
}

// pos/endpos 的对外单位：str=码点，bytes=字节。re_bounds 按对外单位钳位后，
// 匹配器仍用字节偏移，这里统一换算（str 主串的锚点/后顾也按完整主串字节判定）。
static bool re_bounds_units(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, const SubjV &sv,
                            const char *who, uint32_t *pos, uint32_t *endpos) {
    // 默认 pos=0/endpos=len：str 主串免整串码点计数与两次码点→字节换算（长非 ASCII 热路径）
    if (nargs <= 2 && (!kw || kw->elive == 0)) {
        *pos = 0;
        *endpos = sv.n;
        return true;
    }
    SubjV bsv = sv;
    if (!sv.is_b)
        bsv.n = pyl_str_cplen_vm(vm, (Str *)v_ptr(ARG(1)));
    if (!re_bounds(vm, args_base, nargs, kw, bsv, who, pos, endpos))
        return false;
    if (!sv.is_b) {
        Str *s = (Str *)v_ptr(ARG(1));
        *pos = pyl_str_cp_to_byte_vm(vm, s, *pos);
        *endpos = pyl_str_cp_to_byte_vm(vm, s, *endpos);
    } else {
        SubjV sv2 = subj_view(vm, ARG(1), "subject");
        if (*pos > sv2.n)
            *pos = sv2.n;
        if (*endpos > sv2.n)
            *endpos = sv2.n;
        if (*pos > *endpos)
            return false;
    }
    return true;
}

static Value rm_match(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    need_args(vm, nargs, 2, "match");
    Regex *re = as_regex(vm, MSELF);
    subj_check_mix(vm, re, ARG(1));
    SubjV sv = subj_view(vm, ARG(1), "subject");
    uint32_t p, e;
    if (!re_bounds_units(vm, args_base, nargs, kw, sv, "prefixmatch", &p, &e))
        return VAL_NONE;
    re = as_regex(vm, MSELF);
    return re_do_match(vm, re, ARG(1), 0, p, e);
}
static Value rm_search(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    need_args(vm, nargs, 2, "search");
    Regex *re = as_regex(vm, MSELF);
    subj_check_mix(vm, re, ARG(1));
    SubjV sv = subj_view(vm, ARG(1), "subject");
    uint32_t p, e;
    if (!re_bounds_units(vm, args_base, nargs, kw, sv, "search", &p, &e))
        return VAL_NONE;
    re = as_regex(vm, MSELF);
    return re_do_match(vm, re, ARG(1), 1, p, e);
}
static Value rm_fullmatch(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    need_args(vm, nargs, 2, "fullmatch");
    Regex *re = as_regex(vm, MSELF);
    subj_check_mix(vm, re, ARG(1));
    SubjV sv = subj_view(vm, ARG(1), "subject");
    uint32_t p, e;
    if (!re_bounds_units(vm, args_base, nargs, kw, sv, "fullmatch", &p, &e))
        return VAL_NONE;
    re = as_regex(vm, MSELF);
    return re_do_match(vm, re, ARG(1), 2, p, e);
}
static Value rm_findall(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return rn_findall(vm, args_base, nargs, kw);
}
static Value rm_finditer(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return rn_finditer(vm, args_base, nargs, kw);
}
static Value rm_sub(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) { return rn_sub(vm, args_base, nargs, kw); }
static Value rm_subn(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return re_sub_common(vm, args_base, nargs, kw, true);
}
static Value rm_split(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return rn_split(vm, args_base, nargs, kw);
}
// Pattern.groupindex → {名: 组号}（方法形——CPython 为属性，见语言规范 §9a）Pattern.pattern
static Value rm_pattern(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    return as_regex(vm, MSELF)->pattern;
}
static Value rm_groupindex(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Regex *re = as_regex(vm, MSELF);
    const RegexProg *prog = (const RegexProg *)re->prog;
    Dict *d = pyl_new_dict(vm);
    for (auto &np : prog->names) {
        Str *name = pyl_str_new(vm, np.first.data(), (uint32_t)np.first.size(), true);
        dict_set_str(vm, ::pyl::root_arg(vm, d), name, pyl_int(vm, (int64_t)np.second));
    }
    return v_ptrv(d);
}

// ---- Match 方法 ----
static Value mm_group(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ReMatch *m = as_match(vm, MSELF);
    if (nargs <= 2) { // 无索引（=0）或单索引（int/命名）→ 字符串
        uint32_t g = 0;
        if (nargs == 2 && !match_group_index(vm, m, ARG(1), &g))
            return VAL_NONE;
        Value gv = match_group_val(vm, m, g);
        return gv == VAL_UNDEF ? VAL_NONE : gv;
    }
    // 多索引 → tuple
    Root<List> t(vm, pyl_new_list(vm));
    for (int i = 1; i < nargs; i++) {
        uint32_t gi;
        if (!match_group_index(vm, m, ARG(i), &gi))
            return VAL_NONE;
        Value gs = match_group_val(vm, m, gi);
        Value gv = gs == VAL_UNDEF ? VAL_NONE : gs;
        list_push(vm, t, gv);
    }
    return v_ptrv(pyl_new_tuple(vm, t->items, t->size));
}
static Value mm_groupdict(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ReMatch *m = as_match(vm, MSELF);
    const RegexProg *prog = (const RegexProg *)m->re->prog;
    Dict *d = pyl_new_dict(vm);
    for (auto &np : prog->names) {
        Str *name = pyl_str_new(vm, np.first.data(), (uint32_t)np.first.size(), true);
        Value gs = match_group_val(vm, m, np.second);
        dict_set_str(vm, ::pyl::root_arg(vm, d), name, gs == VAL_UNDEF ? VAL_NONE : gs);
    }
    return v_ptrv(d);
}
static Value mm_groups(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ReMatch *m = as_match(vm, MSELF);
    List *t = pyl_new_list(vm);
    for (uint32_t g = 1; g <= m->ngrp; g++) {
        Value gs = match_group_val(vm, m, g);
        list_push(vm, t, gs == VAL_UNDEF ? VAL_NONE : gs);
    }
    return v_ptrv(pyl_new_tuple(vm, t->items, t->size));
}
static uint32_t opt_group_idx(VM &vm, ReMatch *m, uint32_t args_base, int nargs) {
    if (nargs < 2)
        return 0;
    uint32_t gi = 0;
    match_group_index(vm, m, ARG(1), &gi);
    return gi;
}
// 对外位置单位：str=码点，bytes=字节（内部 caps 始终是字节偏移，group() 切片仍用字节）。
static int32_t match_span_unit(VM &vm, ReMatch *m, int32_t b) {
    if (b < 0)
        return -1;
    const Value sv = m->subject;
    if (!(v_is_ptr(sv) && v_ptr(sv)->tt == T_STR))
        return b;
    Str *s = (Str *)v_ptr(sv);
    uint32_t ub = (uint32_t)b > s->len ? s->len : (uint32_t)b;
    if (s->h.marked & GC_ASCII)
        return (int32_t)ub; // 全 ASCII：码点下标==字节偏移（免 O(offset) 扫描）
    if (s->h.marked & GC_STR_SIDE) {
        if (const uint32_t *offs = pyl_str_pos_offsets(vm, s)) {
            uint32_t cplen = pyl_str_cplen_vm(vm, s);
            return (int32_t)(std::lower_bound(offs, offs + cplen, ub) - offs);
        }
    }
    uint32_t i = 0, cp = 0;
    while (i < ub) {
        uint32_t adv = 1;
        (void)pyl_utf8_get((const uint8_t *)s->data + i, s->len - i, &adv);
        i += adv ? adv : 1;
        cp++;
    }
    return (int32_t)cp;
}
static Value mm_start(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ReMatch *m = as_match(vm, MSELF);
    uint32_t g = opt_group_idx(vm, m, args_base, nargs);
    return pyl_int(vm, match_span_unit(vm, m, m->spans[2 * g]));
}
static Value mm_end(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ReMatch *m = as_match(vm, MSELF);
    uint32_t g = opt_group_idx(vm, m, args_base, nargs);
    return pyl_int(vm, match_span_unit(vm, m, m->spans[2 * g + 1]));
}
static Value mm_span(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ReMatch *m = as_match(vm, MSELF);
    uint32_t g = opt_group_idx(vm, m, args_base, nargs);
    Value kv[2] = {pyl_int(vm, match_span_unit(vm, m, m->spans[2 * g])),
                   pyl_int(vm, match_span_unit(vm, m, m->spans[2 * g + 1]))};
    return v_ptrv(pyl_new_tuple(vm, kv, 2));
}

static void re_mod_fn(VM &vm, Module *m, const char *name, NativeFn fn) {
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), name, fn);
}
static void re_method(VM &vm, PrimKind k, const char *name, NativeFn fn) {
    reg_method(vm, k, name, fn); // 唯一实身（methods.cpp）
}

} // namespace

// GC 回收 T_REGEX 时释放 C++ 编译产物（gc.cpp 经此导出，类型不外泄）
void re_free_prog(void *prog) { delete (RegexProg *)prog; }

// 编译 + 失败抛 re.error（供模块函数与 re_arg_pattern 复用；非 static 供内部前向引用）v0.11
Value re_compile_wrapped(VM &vm, Value pat, uint32_t flags) {
    SubjV pv = subj_view(vm, pat, "pattern");
    RParser parser(pv.p, pv.n, flags, pv.is_b);
    RNode ast;
    // 解析失败 / 发射越界的统一报错口（公共实身 pyl_throw_module_exc；bytes 模式错误消息不带原文——回落消息恒不带
    // pattern 上下文，故 exc_msg 显式分传）
    auto throw_re_error = [&](const std::string &msg) {
        std::string m = msg;
        if (!pv.is_b)
            m += " in pattern: " + std::string(pv.p, pv.n);
        pyl_throw_module_exc(vm, "_re", "error", "invalid regex: %s", msg.c_str(), m.c_str());
    };
    if (!parser.parse(ast))
        throw_re_error(parser.err);
    // OOM 泄漏重排：原顺序先 new RegexProg 再 gc_alloc
    Regex *re = (Regex *)gc_alloc(vm, T_REGEX, sizeof(Regex));
    re->pattern = VAL_NONE; // 先清字段（trav 安全）
    re->prog = nullptr;
    Root<Regex> rre(vm, re);
    struct ProgOwner {
        RegexProg *p = nullptr;
        ~ProgOwner() { delete p; }
    } po;
    RegexProg *prog = new RegexProg();
    po.p = prog;
    prog->flags = parser.cur_flags; // 含内联全局标志
    prog->is_bytes_pattern = pv.is_b;
    prog->ngroups = parser.ngroups;
    prog->names = parser.names;
    REmitter em(*prog);
    em.node(ast);
    em.emit(R_MATCH);
    if (!em.ok) { // 发射总量越界（RE_PROG_MAX）：半成品 prog 由 ProgOwner 在异常出口释放
        throw_re_error(em.err);
    }
    re_compute_info(*prog, ast);
    re->pattern = pat;
    gc_barrier(vm, (GCObject *)re, pat); // 模式可为 T_BYTEARRAY（可搬）；清扫期 Regex 出生即 OLD
    re->flags = flags;
    re->prog = prog;
    po.p = nullptr; // 所有权移交 Regex（GC free 回调 delete）
    return v_ptrv(re);
}

void rt_register_re(VM &vm) {
    // 建并注册（native_register_module 唯一实身；注册进 vm.modules 即生根）
    Module *m = (Module *)v_ptr(native_register_module(vm, "_re"));

    // re.error（继承 Exception；编译错误抛其实例）
    {
        Value cc;
        if (dict_get_str(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__create_class__"), &cc) &&
            vm.exc_types[EXC_EXCEPTION]) {
            // 惰性注册期 GC 已开启：实参须挂根（bootstrap 冻结窗内无此风险）
            Root<Value> pname(vm, v_ptrv(pyl_str_c(vm, "error")));
            Root<Value> pbases(vm, v_ptrv(pyl_new_tuple(
                                      vm, (Value[]){v_ptrv(vm.exc_types[EXC_EXCEPTION])}, 1)));
            Root<Value> pdict(vm, v_ptrv(pyl_new_dict(vm)));
            Value args[3] = {pname.get(), pbases.get(), pdict.get()};
            Value cls = pyl_call(vm, cc, args, 3);
            Root<Value> pcls(vm, cls);
            dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "error"), pcls.get());
        }
    }

    // 模块名 _re（单下划线=原生内核）：只挂编译、转义与 error 类
    re_mod_fn(vm, m, "compile", rn_compile);
    re_mod_fn(vm, m, "escape", rn_escape);
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "I"), pyl_int(vm, RE_I));
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "IGNORECASE"), pyl_int(vm, RE_I));
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "S"), pyl_int(vm, RE_S));
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "DOTALL"), pyl_int(vm, RE_S));
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "M"), pyl_int(vm, RE_M));
    dict_set_str(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "MULTILINE"), pyl_int(vm, RE_M));

    re_method(vm, PK_REGEX, "match", rm_match);
    re_method(vm, PK_REGEX, "search", rm_search);
    re_method(vm, PK_REGEX, "fullmatch", rm_fullmatch);
    re_method(vm, PK_REGEX, "findall", rm_findall);
    re_method(vm, PK_REGEX, "finditer", rm_finditer);
    re_method(vm, PK_REGEX, "sub", rm_sub);
    re_method(vm, PK_REGEX, "subn", rm_subn);
    re_method(vm, PK_REGEX, "split", rm_split);
    re_method(vm, PK_REGEX, "pattern", rm_pattern);
    re_method(vm, PK_REGEX, "groupindex", rm_groupindex);
    re_method(vm, PK_REMATCH, "group", mm_group);
    re_method(vm, PK_REMATCH, "groupdict", mm_groupdict);
    re_method(vm, PK_REMATCH, "groups", mm_groups);
    re_method(vm, PK_REMATCH, "start", mm_start);
    re_method(vm, PK_REMATCH, "end", mm_end);
    re_method(vm, PK_REMATCH, "span", mm_span);
}

} // namespace pyl

// regex_compile.cpp — 正则 AST 解析、字节码发射与编译期优化信息
#include "regex_internal.h"

namespace pyl {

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

    // 尝试解析 [:name:] / [:^name:]（调用时 c=='[' 且下一位 ':'）：
    // 返回 1=成功填 out_bm/pneg；0=非该形态（pos 已恢复，按 '[' 字面处理）；-1=非法 POSIX 类（已 fail）。
    int try_parse_posix_class(Bitmap &out_bm, bool &pneg) {
        uint32_t save = pos;
        pos += 2;
        pneg = eat('^');
        std::string name;
        while (peekc() != -1 && peekc() != ':' && name.size() < 10)
            name.push_back((char)p[pos++]);
        if (peekc() == ':' && peekc(1) == ']' && !name.empty()) {
            pos += 2;
            out_bm = Bitmap{};
            if (!posix_bitmap(name, out_bm)) {
                fail("unknown POSIX class [:name:]");
                return -1;
            }
            return 1;
        }
        pos = save;
        return 0;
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
                Bitmap pb{};
                bool pneg = false;
                int pr = try_parse_posix_class(pb, pneg);
                if (pr < 0)
                    return false;
                if (pr > 0) {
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
                Bitmap pb{};
                bool pneg = false;
                int pr = try_parse_posix_class(pb, pneg);
                if (pr < 0)
                    return false;
                if (pr > 0) {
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


} // namespace pyl

// regex.cpp — re 模块：自研回溯正则引擎（零外部依赖、无异常）。
// 设计：模式 → AST → 线性指令（CHAR/CLASS/ANY/SPLIT/JMP/SAVE/锚点/MATCH；
// 跳转目标发射后回填，地址只增不移）。执行器递归回溯（Henry Spencer /
// CPython sre 同型）。按字节匹配——UTF-8 字面序列按字节精确匹配（Python bytes 语义）。
// 语法子集：. [] [^] 及范围 | () (?:...) 贪婪/懒惰量词 * + ? {m,n}
//           \d\D\w\W\s\S \b\B \A\Z \xHH \n 等转义；锚点 ^ $
//           反向引用/命名组/前后顾未实现。标志 I(2)/S(4)/M(8)；I 为 ASCII 折叠。
// 防病态回溯：每次匹配尝试步数(1e6)与递归深度(8k)上限，超限抛 RuntimeError。
// 内核禁异常：解析/编译错误经 fail() 布尔通道传播（err 字符串带出）。

#include "../pyl.h"
#include "../nat_args.h"
#include "../core/strfind.h"  // search 的字面前缀定位（2026-11-28 批次5A-A3）
#include <vector>
#include <array>
#include <string>
#include <functional>
#include <cstring>
#include <cctype>

namespace pyl {

Value re_compile_wrapped(VM& vm, Value pat, uint32_t flags);  // 文件尾定义（模块级与 Pattern 共用；v0.11 pat=str|bytes）

namespace {

constexpr uint32_t RE_I = 2, RE_S = 4, RE_M = 8;
constexpr uint64_t RE_STEP_LIMIT = 1'000'000;
constexpr uint32_t RE_DEPTH_LIMIT = 8000;
// 解析期嵌套深度帽（CPython re._parser MAXDEPTH 同位；3.12 取 200）：解析/发射/AST 析构
// 的递归深度同源于嵌套层级——'('*3000 一类模式曾打爆 1MB C 栈（访问冲突，无异常）
constexpr uint32_t RE_PARSE_MAXDEPTH = 200;
// 发射总量门：单量词限 10 万但嵌套乘积无界——1e6 指令（~12MB prog）远超真实模式，
// 越界即 40 字节炸弹型模式（(?:(?:a{100000}){100000})）
constexpr uint32_t RE_PROG_MAX = 1'000'000;

using Bitmap = std::array<uint8_t, 32>;
static void bm_add(Bitmap& b, uint8_t c) { b[c >> 3] |= (uint8_t)(1u << (c & 7)); }
static bool bm_has(const Bitmap& b, uint8_t c) { return (b[c >> 3] >> (c & 7)) & 1u; }

// ---------------- AST ----------------
struct RNode {
  enum K : uint8_t { CHAR, CLASS, ANY, SEQ, ALT, GROUP, REPEAT, BOL, EOL, BOI, EOI, WB, NWB,
                     BACKREF, LOOK, COND } k;
  uint32_t a = 0;                       // CHAR: 字节；GROUP/BACKREF/COND: 组号；LOOK: 种类位（1负向 2后顾）
  Bitmap bm{};                          // CLASS
  std::vector<RNode> kids;              // SEQ: 串联；ALT: 分支；GROUP/REPEAT/LOOK: 单子
  uint32_t mn = 0, mx = 0xFFFFFFFFu;    // REPEAT
  bool lazy = false;
  RNode() = default;
  explicit RNode(K kk) : k(kk) {}
};

struct RegexProg {
  std::vector<uint8_t> code_op;
  std::vector<uint32_t> code_x, code_y;
  std::vector<Bitmap> classes;
  std::vector<RegexProg> subs;          // 前后顾子程序（共享组编号空间与 caps）
  std::vector<std::pair<std::string, uint32_t>> names;  // 命名组 名→组号
  uint32_t ngroups = 0;
  uint32_t flags = 0;
  // 编译期信息（2026-11-28 批次5A-A3；CPython SRE_OP_INFO 同型）：search 的候选起点跳跃。
  // 由 re_compute_info 自 AST 求得，全部保守——拿不准就少给（少给只是慢，多给会漏匹配）。
  // 只有主程序有（前后顾子程序不做搜索）
  uint32_t min_len = 0;            // 任何匹配至少消费的字节数（反向引用/断言/条件组按 0 计：下界）
  std::vector<uint8_t> prefix;     // 每个匹配必以之开头的字面前缀（可空）
  Bitmap first_set{};              // 无前缀时的首字节候选集
  bool has_first_set = false;
  bool literal = false;            // 整个模式是纯字面量且无捕获组：search 免进匹配器
  // 预算模式（批次5A-A3）：false = 搜索总额预算（无零宽结构的模式，单起点成本有界）；
  // true = 每起点重置（含断言/反向引用等，单起点成本无界——累计制会误伤，见 RexCtx 注）
  bool per_start_reset = true;
};

enum ROp : uint8_t {
  R_CHAR, R_CLASS, R_ANY, R_SPLIT, R_JMP, R_SAVE,
  R_BOL, R_EOL, R_BOI, R_EOI, R_WB, R_NWB,
  R_BACKREF, R_LOOK, R_ANYALL, R_MATCH, R_COND,  // R_COND(v0.7)：条件组 x=组号 y=no 起点
  R_REP,  // 单字符原子的 *（迭代执行，不按字符递归；2026-11-25）：x = 类号<<4 | lazy<<3 | kind
          // kind：0 字符类（类号见高位）/ 1 任意非换行 / 2 任意；标志位在 y（见 emit_rep_star）
  R_MARK, R_PROGRESS,  // 体可能为空的星形循环：记入口位置 / 出口位置没动即判失败（空迭代即停）
};

// ---------------- 解析 ----------------
// 内联标志预扫描：(?ims) 为全局，须位于模式开头（CPython 3.12 语义；
// 连续多个全局组允许）。跳过字符类与转义。作用域 (?ims:…) 不在此处理。
static uint32_t prescan_inline_flags(const char* p, uint32_t n, uint32_t base,
                                     bool* err, std::string* errmsg) {
  uint32_t f = base;
  uint32_t i = 0;
  bool at_start = true;  // 迄今仅出现全局标志组
  while (i < n) {
    char c = p[i];
    if (c == '\\') { i += 2; at_start = false; continue; }
    if (c == '[') {  // 跳过字符类
      i++;
      if (i < n && p[i] == '^') i++;
      if (i < n && p[i] == ']') i++;
      while (i < n && p[i] != ']') { if (p[i] == '\\') i++; i++; }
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
        continue;  // 连续全局组仍视为开头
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
  const char* p;
  uint32_t n, pos = 0;
  uint32_t ngroups = 0;
  uint32_t pdepth = 0;   // parse_atom 活递归深度（P0：嵌套护栏）
  uint32_t flags;        // 外部 flags 参数
  uint32_t cur_flags;    // 当前作用域生效 flags（全局内联并入；(?i:...) 压栈切换）
  bool ok = true;
  std::string err;
  std::vector<std::pair<std::string, uint32_t>> names;  // 命名组
  Bitmap pre_d{}, pre_w{}, pre_s{};

  RParser(const char* pat, uint32_t len, uint32_t fl) : p(pat), n(len), flags(fl) {
    bool ps_err = false;
    std::string ps_msg;
    cur_flags = prescan_inline_flags(pat, len, fl, &ps_err, &ps_msg);
    if (ps_err) { ok = false; err = ps_msg; }
    for (int c = '0'; c <= '9'; c++) bm_add(pre_d, (uint8_t)c);
    for (int c = 0; c < 256; c++)
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')
        bm_add(pre_w, (uint8_t)c);
    bm_add(pre_s, ' '); bm_add(pre_s, '\t'); bm_add(pre_s, '\n');
    bm_add(pre_s, '\r'); bm_add(pre_s, '\f'); bm_add(pre_s, '\v');
  }

  // 作用域 flags 下 CHAR 的 ASCII 折叠（解析期烘焙，发射器不再折）
  void fold_char_node(RNode& nd) {
    if (!(cur_flags & RE_I)) return;
    Bitmap bm{};
    bm_add(bm, (uint8_t)nd.a);
    bm_add(bm, (uint8_t)tolower((unsigned char)nd.a));
    bm_add(bm, (uint8_t)toupper((unsigned char)nd.a));
    nd.k = RNode::CLASS;
    nd.bm = bm;
  }

  bool fail(const std::string& m) {
    if (ok) { err = m; ok = false; }
    return false;
  }
  bool fail(const char* m) { return fail(std::string(m)); }

  int peekc(int off = 0) { return pos + off < n ? (unsigned char)p[pos + off] : -1; }
  bool eat(char c) { if (peekc() == c) { pos++; return true; } return false; }

  bool parse(RNode& root) {
    root.k = RNode::SEQ;
    if (!alt(root)) return false;
    if (pos < n) {
      if (p[pos] == ')') return fail("unbalanced parenthesis");
      return fail(std::string("unexpected character '") + (char)p[pos] + "'");
    }
    return true;
  }

  bool alt(RNode& out_seq) {
    RNode first(RNode::SEQ);
    if (!seq(first)) return false;
    if (peekc() != '|') { out_seq = std::move(first); return true; }
    RNode alt_n(RNode::ALT);
    alt_n.kids.push_back(std::move(first));
    while (eat('|')) {  // nokeep: 正则编译器不跑用户代码（分类器保守判重入）
      RNode b(RNode::SEQ);
      if (!seq(b)) return false;
      alt_n.kids.push_back(std::move(b));
    }
    out_seq = std::move(alt_n);
    return true;
  }

  bool seq(RNode& out_seq) {
    while (ok) {  // nokeep: 正则编译器不跑用户代码（分类器保守判重入）
      int c = peekc();
      if (c == -1 || c == '|' || c == ')') return true;
      if (!repeat(out_seq)) return false;
    }
    return false;
  }

  static bool node_consumes(const RNode& nd) {  // 量词作用对象须可能消费输入
    switch (nd.k) {
      case RNode::CHAR: case RNode::CLASS: case RNode::ANY:
      case RNode::BACKREF: return true;  // 反向引用消费（组参与时）
      case RNode::SEQ: case RNode::ALT:
        for (auto& k : nd.kids) if (node_consumes(k)) return true;
        return false;
      case RNode::GROUP: return !nd.kids.empty() && node_consumes(nd.kids[0]);
      case RNode::REPEAT: return nd.mx != 0;
      default: return false;  // 锚点/前后顾零宽（量词作用其上按不支持报错）
    }
  }

  bool repeat(RNode& out_seq) {
    RNode atom;
    if (!parse_atom(atom)) return false;
    int q = peekc();
    if (q != '*' && q != '+' && q != '?' && q != '{') { out_seq.kids.push_back(std::move(atom)); return true; }
    if (!node_consumes(atom)) return fail("nothing to repeat");
    pos++;
    uint32_t mn = 0, mx = 0xFFFFFFFFu;
    if (q == '+') mn = 1;
    else if (q == '?') mx = 1;
    else if (q == '{') {
      if (!parse_counts(&mn, &mx)) return false;
    }
    bool lazy = peekc() == '?';
    if (lazy) pos++;
    RNode rep(RNode::REPEAT);
    rep.mn = mn; rep.mx = mx; rep.lazy = lazy;
    rep.kids.push_back(std::move(atom));
    out_seq.kids.push_back(std::move(rep));
    return true;
  }

  bool parse_counts(uint32_t* mn, uint32_t* mx) {
    uint32_t a = 0, b = 0;
    bool has = false;
    while (peekc() >= '0' && peekc() <= '9') {
      a = a * 10 + (uint32_t)(p[pos++] - '0');
      has = true;
      if (a > 100000) return fail("repetition count too large");
    }
    // 下限可省略：a{,2} 即 a{0,2}（CPython 同；2026-11-26）
    if (!has && peekc() != ',') return fail("invalid repeat count");
    if (eat(',')) {
      if (peekc() == '}') *mx = 0xFFFFFFFFu;
      else {
        while (peekc() >= '0' && peekc() <= '9') {
          b = b * 10 + (uint32_t)(p[pos++] - '0');
          if (b > 100000) return fail("repetition count too large");
        }
        *mx = b;
      }
    } else *mx = a;
    if (!eat('}')) return fail("invalid repeat count");
    // 与局部量 a 比（2026-11-26，中低危清单）：原先比 *mn，而 *mn 此刻还是调用方的初值 0，
    // 条件恒假——a{5,2} 被静默接受
    if (*mx != 0xFFFFFFFFu && *mx < a) return fail("min repeat greater than max repeat");
    *mn = a;
    return true;
  }

  // 嵌套护栏（2026-11-28 全量审查 P0）：计活递归深度——顺序原子进出配对不累计，仅
  // 嵌套组/前后顾/注释链累计；发射器 node() 与 RNode 析构的递归深度同受此帽约束
  bool parse_atom(RNode& out) {
    if (++pdepth > RE_PARSE_MAXDEPTH) {
      pdepth--;
      return fail("sorry, too many nested parentheses");
    }
    bool r = parse_atom_impl(out);
    pdepth--;
    return r;
  }
  bool parse_atom_impl(RNode& out) {
    int c = peekc();
    if (c == '(') {
      pos++;
      int c1 = peekc();
      if (c1 == '?') {
        int c2 = peekc(1);
        // (?:...) 非捕获
        if (c2 == ':') { pos += 2; return group_body(out, 0, false); }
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
        // (?(id)yes|no) 条件组（v0.7）：组参与（曾匹配）→ yes，否则 no
        if (c2 == '(') {
          pos += 2;  // ?(
          uint32_t gid = 0;
          if (peekc() >= '1' && peekc() <= '9') {
            while (peekc() >= '0' && peekc() <= '9') gid = gid * 10 + (uint32_t)(p[pos++] - '0');
            if (gid > ngroups) return fail("invalid group reference in conditional");
          } else {  // 命名组（须已定义——CPython 语义）
            std::string nm;
            while (peekc() != -1 && peekc() != ')' && nm.size() < 64)
              nm.push_back((char)p[pos++]);
            bool found = false;
            for (auto& np : names)
              if (np.first == nm) { gid = np.second; found = true; break; }
            if (!found) return fail("unknown group name in conditional (?(name)…)");
          }
          if (!eat(')')) return fail("missing ) after group reference");
          out.k = RNode::COND;
          out.a = gid;
          RNode yes(RNode::SEQ), no(RNode::SEQ);
          if (!seq(yes)) return false;  // yes 分支（顶层 '|' 属 no 分隔——CPython 语法）
          if (eat('|')) {
            if (!seq(no)) return false;
          }
          if (!eat(')')) return fail("missing ), unterminated conditional");
          out.kids.push_back(std::move(yes));
          out.kids.push_back(std::move(no));
          return true;
        }
        // (?#…) 注释：跳过至 ')'，零宽不参与匹配（v0.6，D10 裁剪后增补）
        if (c2 == '#') {
          pos += 2;  // ?#
          while (peekc() != -1 && peekc() != ')') pos++;
          if (peekc() != ')') return fail("missing ), unterminated comment");
          pos++;  // ')'
          if (peekc() == -1) {  // 注释耗尽模式：零宽真
            out.k = RNode::SEQ;
            return true;
          }
          return parse_atom(out);  // 继续取后续原子
        }
        // (?ims:…) 作用域标志 / (?ims) 全局内联（预扫描已并入，此处跳过）
        {
          uint32_t save = pos;
          pos += 1;  // 消费 '?'（'(' 已由外层消费）
          uint32_t lf = 0;
          bool anyf = false;
          while (peekc() == 'i' || peekc() == 'm' || peekc() == 's') {
            int fc = p[pos++];
            lf |= fc == 'i' ? RE_I : fc == 'm' ? RE_M : RE_S;
            anyf = true;
          }
          if (anyf && peekc() == ':') {  // 作用域：压栈
            pos++;
            uint32_t saved = cur_flags;
            cur_flags |= lf;
            bool r = group_body(out, 0, false);
            cur_flags = saved;
            return r;
          }
          if (anyf && peekc() == ')') {  // 全局：零宽真（flags 已预扫描并入）
            pos++;
            out.k = RNode::SEQ;  // 空序列 = 恒真零宽
            return true;
          }
          pos = save;  // 非标志形式，回退按错误处理
          return fail("unknown extension (?…");
        }
      }
      return group_body(out, ++ngroups, true);  // 普通捕获组
    }
    if (c == '[') { pos++; return parse_class(out); }
    if (c == '.') {
      pos++;
      out.k = (cur_flags & RE_S) ? RNode::ANY : RNode::ANY;  // DOTALL 在发射器按 flags 分流
      out.a = (cur_flags & RE_S) ? 1 : 0;
      return true;
    }
    if (c == '^') { pos++; out.k = (cur_flags & RE_M) ? RNode::BOL : RNode::BOI; return true; }
    if (c == '$') { pos++; out.k = (cur_flags & RE_M) ? RNode::EOL : RNode::EOI; return true; }
    if (c == '\\') { pos++; return parse_escape(out, false); }
    if (c == '*' || c == '+' || c == '?')
      return fail(std::string("nothing to repeat at '") + (char)c + "'");
    pos++;
    out.k = RNode::CHAR;
    out.a = (uint32_t)c;
    fold_char_node(out);  // I 作用域下烘焙为三形类
    return true;
  }

  // 组体（gidx=0 为非捕获）；')' 由调用方已消费 "(?" 形式后在此收尾
  bool group_body(RNode& out, uint32_t gidx, bool capture) {
    RNode body(RNode::SEQ);
    if (!alt(body)) return false;
    if (!eat(')')) return fail("missing ), unterminated subpattern");
    if (capture) {
      out.k = RNode::GROUP;
      out.a = gidx;
      out.kids.push_back(std::move(body));
    } else {
      out = std::move(body);
    }
    return true;
  }

  // 前后顾体：kind 0(?=) 1(?!) 2(?<=) 3(?<!)（"(?" 前缀已消费至种类符后）
  bool look_body(RNode& out, uint32_t kind) {
    RNode body(RNode::SEQ);
    if (!alt(body)) return false;
    if (!eat(')')) return fail("missing ), unterminated subpattern");
    out.k = RNode::LOOK;
    out.a = kind;
    out.kids.push_back(std::move(body));
    return true;
  }

  bool named_group(RNode& out) {  // "(?P<" 已消费
    std::string name;
    while (peekc() != '>' && peekc() != -1) name.push_back((char)p[pos++]);
    if (!eat('>') || name.empty())
      return fail("bad character in group name");
    for (char ch : name)
      if (!(isalnum((unsigned char)ch) || ch == '_'))
        return fail("bad character in group name");
    for (auto& np : names)
      if (np.first == name) return fail("redefinition of group name '" + name + "'");
    uint32_t gidx = ++ngroups;
    names.push_back({name, gidx});
    return group_body(out, gidx, true);
  }

  bool named_backref(RNode& out) {  // "(?P=" 已消费
    std::string name;
    while (peekc() != ')' && peekc() != -1) name.push_back((char)p[pos++]);
    if (!eat(')') || name.empty()) return fail("bad group name in (?P=…)");
    for (auto& np : names)
      if (np.first == name) {
        out.k = RNode::BACKREF;
        out.a = np.second;
        return true;
      }
    return fail("unknown group name '" + name + "'");
  }

  bool parse_escape(RNode& out, bool in_class) {
    int e = peekc();
    if (e == -1) return fail("bad escape (end of pattern)");
    pos++;
    auto preset = [&](const Bitmap& base, bool neg) -> bool {
      out.k = RNode::CLASS;
      Bitmap bm = base;
      if (neg) {
        Bitmap nb{};
        for (int c = 0; c < 256; c++)
          if (!bm_has(bm, (uint8_t)c)) bm_add(nb, (uint8_t)c);
        bm = nb;
      }
      out.bm = bm;
      return true;
    };
    switch (e) {
      case 'd': return preset(pre_d, false);
      case 'D': return preset(pre_d, true);
      case 'w': return preset(pre_w, false);
      case 'W': return preset(pre_w, true);
      case 's': return preset(pre_s, false);
      case 'S': return preset(pre_s, true);
      case 'b':
        if (in_class) { out.k = RNode::CHAR; out.a = '\b'; return true; }
        out.k = RNode::WB;
        return true;
      case 'B': out.k = RNode::NWB; return true;
      case 'A': out.k = RNode::BOI; return true;
      case 'Z': out.k = RNode::EOI; return true;
      case 'n': out.k = RNode::CHAR; out.a = '\n'; return true;
      case 't': out.k = RNode::CHAR; out.a = '\t'; return true;
      case 'r': out.k = RNode::CHAR; out.a = '\r'; return true;
      case 'f': out.k = RNode::CHAR; out.a = '\f'; return true;
      case 'v': out.k = RNode::CHAR; out.a = '\v'; return true;
      case '0': out.k = RNode::CHAR; out.a = 0; return true;
      case '1': case '2': case '3': case '4':
      case '5': case '6': case '7': case '8': case '9': {
        if (in_class) return fail("backreference not allowed in character set");
        uint32_t g = (uint32_t)(e - '0');
        if (g > ngroups) return fail("invalid group reference");  // 仅可引用已定义组（CPython 同）
        out.k = RNode::BACKREF;
        out.a = g;
        return true;
      }
      case 'x': {
        int h1 = hexval(peekc()), h2 = hexval(peekc(1));
        if (h1 < 0 || h2 < 0) return fail("invalid \\x escape");
        pos += 2;
        out.k = RNode::CHAR;
        out.a = (uint32_t)(h1 * 16 + h2);
        return true;
      }
      default:
        if (isalnum(e)) return fail(std::string("bad escape \\") + (char)e);
        out.k = RNode::CHAR;
        out.a = (uint32_t)e;
        return true;
    }
  }

  static int hexval(int c) { return pyl_hexval(c); }

  // POSIX 字符类 [:name:]（C locale；word 为 Python 扩展）→ 位图（v0.6）
  static bool posix_bitmap(const std::string& name, Bitmap& bm) {
    auto add_range = [&bm](int lo, int hi) {
      for (int c = lo; c <= hi; c++) bm_add(bm, (uint8_t)c);
    };
    if (name == "alpha") { add_range('A', 'Z'); add_range('a', 'z'); }
    else if (name == "digit") add_range('0', '9');
    else if (name == "alnum") { add_range('0', '9'); add_range('A', 'Z'); add_range('a', 'z'); }
    else if (name == "upper") add_range('A', 'Z');
    else if (name == "lower") add_range('a', 'z');
    else if (name == "space") {
      const char* sp = " \t\n\r\v\f";
      for (int i = 0; sp[i]; i++) bm_add(bm, (uint8_t)sp[i]);
    } else if (name == "blank") {
      bm_add(bm, ' ');
      bm_add(bm, '\t');
    } else if (name == "punct") {  // 可打印且非字母数字非空格
      add_range(33, 47);
      add_range(58, 64);
      add_range(91, 96);
      add_range(123, 126);
    } else if (name == "xdigit") {
      add_range('0', '9');
      add_range('A', 'F');
      add_range('a', 'f');
    } else if (name == "word") {  // Python 扩展：alnum + '_'
      add_range('0', '9');
      add_range('A', 'Z');
      add_range('a', 'z');
      bm_add(bm, '_');
    } else if (name == "graph") add_range(33, 126);
    else if (name == "print") add_range(32, 126);
    else if (name == "cntrl") {
      add_range(0, 31);
      bm_add(bm, 127);
    } else return false;
    return true;
  }

  bool parse_class(RNode& out) {  // '[' 已消费
    out.k = RNode::CLASS;
    Bitmap bm{};
    bool neg = eat('^');
    bool any = false;
    while (true) {
      int c = peekc();
      if (c == -1) return fail("unterminated character set");
      if (c == ']') {
        if (!any) {  // 首 ']' 为字面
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
          if (!posix_bitmap(name, pb)) return fail("unknown POSIX class [:name:]");
          if (pneg) {
            Bitmap nb{};
            for (int x = 0; x < 256; x++)
              if (!bm_has(pb, (uint8_t)x)) bm_add(nb, (uint8_t)x);
            pb = nb;
          }
          for (int x = 0; x < 256; x++)
            if (bm_has(pb, (uint8_t)x)) bm_add(bm, (uint8_t)x);
          any = true;
          continue;
        }
        pos = save;  // 非 [:name:] 形态：'[' 作普通字符
      }
      uint8_t lo;
      RNode tmp;
      if (c == '\\') {
        pos++;
        if (!parse_escape(tmp, true)) return false;
        if (tmp.k == RNode::CLASS) {  // 预设类（\d\w\s）并入位图；后随 '-' 视为字面
          for (int x = 0; x < 256; x++)
            if (bm_has(tmp.bm, (uint8_t)x)) bm_add(bm, (uint8_t)x);
          any = true;
          if (peekc() == '-' && peekc(1) != ']' && peekc(1) != -1) pos++;  // 字面 '-'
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
          if (!parse_escape(tmp2, true)) return false;
          if (tmp2.k != RNode::CHAR) return fail("bad escape in range");
          hi = (uint8_t)tmp2.a;
        } else {
          hi = (uint8_t)p[pos++];
        }
        if (hi < lo) return fail("bad character range");
        for (int x = lo; x <= hi; x++) bm_add(bm, (uint8_t)x);
      } else {
        bm_add(bm, lo);
      }
    }
    if (!any) return fail("empty character set");
    if (cur_flags & RE_I) {  // 作用域 I：类位图折叠（解析期烘焙）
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
        if (!bm_has(bm, (uint8_t)c)) bm_add(nb, (uint8_t)c);
      bm = nb;
    }
    out.bm = bm;
    return true;
  }
};

// ---------------- 发射 ----------------
struct REmitter {
  RegexProg& prog;
  std::vector<uint32_t> pending_jmps;
  bool ok = true;
  std::string err;
  explicit REmitter(RegexProg& p) : prog(p) {}
  uint32_t emit(ROp op, uint32_t x = 0, uint32_t y = 0) {
    // P1（2026-11-28 全量审查）：{m,n} 逐份展开的总量门——单量词限 10 万（parse_counts）
    // 但嵌套乘积无界（实测 (?:(?:a{10000}){10000}) 的 1e7 份 0.088s 编完=无上限实锤），
    // 40 字节模式可要求 10^10 指令：编译期挂死/OOM（-fno-exceptions 下分配失败=terminate）。
    // 置旗不直抛（发射中途 pyl_error 的 longjmp 会跳过驱动处的 delete prog——OOM 泄漏纪律）；
    // 越界后不再入列（返回当前 size 兜底，半成品 prog 整体作废）
    if (ok && prog.code_op.size() >= RE_PROG_MAX) {
      err = "regex program too large";
      ok = false;
    }
    if (!ok) return (uint32_t)prog.code_op.size();
    prog.code_op.push_back((uint8_t)op);
    prog.code_x.push_back(x);
    prog.code_y.push_back(y);
    return (uint32_t)prog.code_op.size() - 1;
  }
  // 单个字符原子：字符类 / 单个字符 / 点号（点号按作用域 DOTALL 分流）
  static bool is_single_atom(const RNode& n) {
    return n.k == RNode::CLASS || n.k == RNode::CHAR || n.k == RNode::ANY;
  }
  // 组体（解析器 group_body 的产物可能是"只含一个节点的 SEQ"）：取出真正的单体
  static const RNode* group_body_atom(const RNode& g) {
    const RNode* b = g.kids.empty() ? nullptr : &g.kids[0];
    if (b && b->k == RNode::SEQ && b->kids.size() == 1) b = &b->kids[0];
    return b;
  }
  // 节点是否可能零宽匹配（体可能为空的星形循环需要"空迭代即停"的保护，见 R_MARK）：
  // 串联要每一节都可能为空，分支有一支可能为空就算，下限为 0 的量词算，锚点 / 前后顾算
  static bool node_may_be_empty(const RNode& n) {
    switch (n.k) {
      case RNode::CHAR: case RNode::CLASS: case RNode::ANY: case RNode::BACKREF: return false;
      case RNode::SEQ:
        for (auto& k : n.kids)
          if (!node_may_be_empty(k)) return false;
        return true;
      case RNode::ALT:
        for (auto& k : n.kids)
          if (node_may_be_empty(k)) return true;
        return false;
      case RNode::GROUP: return !n.kids.empty() && node_may_be_empty(n.kids[0]);
      case RNode::REPEAT: return n.mn == 0;
      default: return true;
    }
  }
  uint32_t nloops = 0;  // 带"空迭代即停"保护的循环个数（R_MARK 的槽号）
  // 单字符原子的星形循环（child*）发射成 R_REP——迭代执行，不按字符递归。2026-11-25，审核报告
  // "致命 29"：\d+、\w*、.*、[a-z]+、(\w+) 这类最常见的量词原先走 SPLIT + 回跳，贪婪量词每匹配
  // 一个字符就递归一到两层——长输入上要么打爆栈（(a)+ 匹配 400 个字符即段错误）、要么撞深度
  // 上限。单字符原子不可能匹配空串，迭代版不存在空体死循环；体里有多字符序列、嵌套捕获、
  // 反向引用、断言的仍走递归版。
  // 两种语法形状，捕获规则不同（都对拍 CPython）：
  //   量词作用于组 (a)* / (a)+：每轮迭代组重新执行，k > 0 时组记最后一次迭代 [sp+k-1, sp+k)；
  //     (a)* 零次迭代时组根本没执行——保持原值；(a)+ 的第一份带自己的 R_SAVE 对（mandatory）
  //   组包着量词 (a*) / (a+)：组覆盖整段 [sp, sp+k)（whole_span）；(a*) 零次迭代时组照样执行过，
  //     捕获是空串（zero_sets_empty）；(a+) 零次迭代时捕获是前面强制的那一份
  // 编码：x = 类号 << 2 | kind（0 字符类 / 1 任意非换行 / 2 任意）；
  //       y = g | lazy << 16 | mandatory << 17 | zero_sets_empty << 18 | whole_span << 19
  void emit_rep_star(const RNode& child, bool lazy, uint32_t g, bool mand, bool zero_e = false, bool whole = false) {
    const bool mandatory = mand, zero_sets_empty = zero_e, whole_span = whole;
    uint32_t x = child.a ? 2u : 1u;  // ANY：a=1 即作用域 DOTALL
    if (child.k != RNode::ANY) {
      if (child.k == RNode::CHAR) {
        Bitmap one{};
        bm_add(one, (uint8_t)child.a);
        prog.classes.push_back(one);
      } else {
        prog.classes.push_back(child.bm);
      }
      x = ((uint32_t)prog.classes.size() - 1) << 2;
    }
    uint32_t y = g;
    if (lazy) y |= 1u << 16;
    if (mandatory) y |= 1u << 17;
    if (zero_sets_empty) y |= 1u << 18;
    if (whole_span) y |= 1u << 19;
    emit(R_REP, x, y);
  }
  void node(const RNode& nd) {
    switch (nd.k) {
      case RNode::CHAR:  // I 折叠已在解析期烘焙为 CLASS
        emit(R_CHAR, nd.a);
        return;
      case RNode::CLASS:
        prog.classes.push_back(nd.bm);
        emit(R_CLASS, (uint32_t)prog.classes.size() - 1);
        return;
      case RNode::ANY:
        emit(nd.a ? R_ANYALL : R_ANY);  // a=1: 作用域 DOTALL（解析期判定）
        return;
      case RNode::BACKREF:
        emit(R_BACKREF, nd.a);
        return;
      case RNode::LOOK: {  // 前后顾 → 独立子程序（共享组编号/caps）
        RegexProg sub;
        sub.flags = prog.flags;
        sub.ngroups = prog.ngroups;
        REmitter se(sub);
        se.node(nd.kids[0]);
        se.emit(R_MATCH);
        if (!se.ok) {  // 子程序越界 → 传播（半成品 sub 直接弃置，不入 subs）
          ok = false;
          if (err.empty()) err = se.err;
          return;
        }
        prog.subs.push_back(std::move(sub));
        emit(R_LOOK, (uint32_t)prog.subs.size() - 1, nd.a);
        return;
      }
      case RNode::BOL: emit(R_BOL); return;
      case RNode::EOL: emit(R_EOL); return;
      case RNode::BOI: emit(R_BOI); return;
      case RNode::EOI: emit(R_EOI); return;
      case RNode::WB: emit(R_WB); return;
      case RNode::NWB: emit(R_NWB); return;
      case RNode::SEQ:
        // nokeep: 正则编译器不跑用户代码（分类器保守判重入）
        for (auto& k : nd.kids) node(k);
        return;
      case RNode::ALT: {  // 链式：b1 / SPLIT(b2,next) / b2 …
        // 只回填本层新增的跳转（2026-11-26，审核报告高危 32：pending_jmps 是成员——分支里再嵌套
        // 一层 ALT 时，内层结尾会把外层前一个分支的 R_JMP 一并回填到内层末尾并清空。
        // "a|(b|c)d" 匹配 "a"：前一个分支的 JMP 被改指到内层末尾的 'd'，整体匹配失败）
        size_t wm = pending_jmps.size();
        for (size_t i = 0; i + 1 < nd.kids.size(); i++) {  // nokeep: 正则编译器不跑用户代码（分类器保守判重入）
          uint32_t sp = emit(R_SPLIT);
          uint32_t b1 = (uint32_t)prog.code_op.size();
          node(nd.kids[i]);
          pending_jmps.push_back(emit(R_JMP));  // 回填至整体之后
          uint32_t next = (uint32_t)prog.code_op.size();
          prog.code_op[sp] = R_SPLIT;
          prog.code_x[sp] = b1;
          prog.code_y[sp] = next;
        }
        node(nd.kids.back());
        uint32_t end = (uint32_t)prog.code_op.size();
        for (size_t j = wm; j < pending_jmps.size(); j++) prog.code_x[pending_jmps[j]] = end;
        pending_jmps.resize(wm);
        return;
      }
      case RNode::COND: {  // 组参与过 → yes 直落；否则跳 no（v0.7）
        uint32_t cp = emit(R_COND, nd.a);
        node(nd.kids[0]);
        uint32_t j = emit(R_JMP);
        prog.code_y[cp] = (uint32_t)prog.code_op.size();
        node(nd.kids[1]);  // 无 no 时空 SEQ（零指令）
        prog.code_x[j] = (uint32_t)prog.code_op.size();
        return;
      }
      case RNode::GROUP: {
        const RNode& body = *group_body_atom(nd);  // 解掉"只含一个节点的 SEQ"（捕获组恒有体）
        // (单字符原子)+ / (单字符原子)*：组内只有一个星形量词时同样走 R_REP——组记录最后一次迭代
        //（mn == 1 时前面那份强制的用一对 R_SAVE 单独捕获；mn ≥ 2 的组跨整个区间，语义不同，
        // 不在此列）。(\w+)、(\S+)、([0-9]+) 这类形态很常见，原先每轮迭代各有一层 R_SAVE 递归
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
        const RNode& child = nd.kids[0];
        for (uint32_t i = 0; i < nd.mn; i++) node(child);  // nokeep: 同上，正则编译器不跑用户代码
        if (nd.mx == 0xFFFFFFFFu) {  // 星形循环
          if (is_single_atom(child)) { emit_rep_star(child, nd.lazy, 0, false); return; }
          // (a)+ / (a)*：量词作用于"组内只有一个单字符原子"的捕获组——每轮迭代组重新执行、
          // 记最后一次迭代。上面 mn 份强制的已经各带一对 R_SAVE；星形部分交给 R_REP(g)
          if (child.k == RNode::GROUP) {
            const RNode* ga = group_body_atom(child);
            if (ga && is_single_atom(*ga)) {
              emit_rep_star(*ga, nd.lazy, child.a, nd.mn >= 1);
              return;
            }
          }
          // 体可能零宽匹配的循环（(|a)*、(a|)*、(a?)*）：加"空迭代即停"保护。此前这类模式每轮迭代
          // 都能走零宽分支，直到撞步数 / 深度上限报 RuntimeError——(|a)*b 在 "aab" 上都匹配不了
          //（2026-11-25）。CPython 的规则是空匹配终止循环；这里在体的前后各放一条指令记住 / 比较
          // 入口位置（按循环号存进 RexCtx::loop_sp，不需要栈——同号循环的迭代是串行的）
          const bool may_empty = node_may_be_empty(child) && nloops < 64;
          const uint32_t lid = may_empty ? nloops++ : 0;
          uint32_t sp = emit(R_SPLIT);
          uint32_t body = (uint32_t)prog.code_op.size();  // 分支入口 = R_MARK 本身
          if (may_empty) emit(R_MARK, lid);
          node(child);
          uint32_t prog_i = may_empty ? emit(R_PROGRESS, lid) : 0;
          emit(R_JMP, sp);
          uint32_t outp = (uint32_t)prog.code_op.size();
          if (may_empty) prog.code_y[prog_i] = outp;  // 空迭代 → 循环到此为止，从出口继续
          if (nd.lazy) { prog.code_x[sp] = outp; prog.code_y[sp] = body; }
          else { prog.code_x[sp] = body; prog.code_y[sp] = outp; }
        } else {  // 可选份链
          for (uint32_t i = nd.mn; i < nd.mx; i++) {  // nokeep: 正则编译器不跑用户代码（分类器保守判重入）
            uint32_t sp = emit(R_SPLIT);
            uint32_t body = (uint32_t)prog.code_op.size();
            node(child);
            uint32_t after = (uint32_t)prog.code_op.size();
            if (nd.lazy) { prog.code_x[sp] = after; prog.code_y[sp] = body; }
            else { prog.code_x[sp] = body; prog.code_y[sp] = after; }
          }
        }
        return;
      }
    }
  }
};

// ---------------- 编译期信息（2026-11-28 批次5A-A3；CPython SRE_OP_INFO 同型）----------------
// 供 re_search_from 做候选起点跳跃（见其头注）。全部保守：拿不准就少给——少给只是慢，
// 多给会漏匹配。忽略大小写在解析期已把 CHAR 烘焙为 CLASS（REmitter::node 的 CHAR 分支），
// 故 AST 里的 CHAR 恒为精确字节，前缀无需再看标志位
constexpr uint64_t RE_MINLEN_CAP = 0xFFFFFFFFull;
// 任何匹配至少消费的字节数：反向引用 / 锚点 / 断言 / 条件组按 0 计（下界），结果饱和到 u32。
// 另判定"含零宽结构"（锚点/断言/反向引用/条件组）——这些模式下候选起点跳跃会让病态回溯的
// 触顶报错（392_lookbudget 防线）被绕开：(?<=a+)b 对 'a'*n 的 first_set 是 {'b'}，全串无 b
// 时直接跳出、后顾从不执行，n 再大也不报错。跳跃只为提速，安全门优先
static uint64_t node_min_len(const RNode& n, bool* has_zero_width) {
  switch (n.k) {
    case RNode::CHAR: case RNode::CLASS: case RNode::ANY: return 1;
    case RNode::SEQ: {
      uint64_t s = 0;
      for (auto& k : n.kids) {
        s += node_min_len(k, has_zero_width);
        if (s > RE_MINLEN_CAP) return RE_MINLEN_CAP;
      }
      return s;
    }
    case RNode::ALT: {  // 至少走一支：取各支最小
      uint64_t m = RE_MINLEN_CAP;
      for (auto& k : n.kids) {
        uint64_t v = node_min_len(k, has_zero_width);
        if (v < m) m = v;
      }
      return n.kids.empty() ? 0 : m;
    }
    case RNode::GROUP: return n.kids.empty() ? 0 : node_min_len(n.kids[0], has_zero_width);
    case RNode::REPEAT: {
      uint64_t c = n.kids.empty() ? 0 : node_min_len(n.kids[0], has_zero_width);
      uint64_t m = (uint64_t)n.mn * c;
      return m > RE_MINLEN_CAP ? RE_MINLEN_CAP : m;
    }
    case RNode::BACKREF: case RNode::COND: case RNode::LOOK:
      *has_zero_width = true;
      return 0;
    case RNode::BOL: case RNode::EOL: case RNode::BOI: case RNode::EOI: case RNode::WB: case RNode::NWB:
      *has_zero_width = true;
      return 0;
    default: return 0;
  }
}
// 字面前缀：沿"必选路径"下钻。返回 false = 到此无法继续确定（分支 / 可选 / 反向引用 / 断言等），
// out 里已收集的部分仍然成立
static bool collect_prefix(const RNode& n, std::vector<uint8_t>& out) {
  switch (n.k) {
    case RNode::CHAR:
      out.push_back((uint8_t)n.a);
      return true;
    case RNode::SEQ:
      for (auto& k : n.kids)
        if (!collect_prefix(k, out)) return false;
      return true;
    case RNode::GROUP: {
      const RNode* b = REmitter::group_body_atom(n);
      return b && collect_prefix(*b, out);
    }
    case RNode::REPEAT:
      // mn ≥ 1：第一份必选，收集它的前缀；其后既可能是第二份的开头也可能是后继，无法继续确定。
      // mn == 0：整个量词可跳过，后继可从任意状态开始——什么都不收集
      if (n.mn >= 1 && !n.kids.empty()) collect_prefix(n.kids[0], out);
      return false;
    default: return false;
  }
}
// 首字节候选集：并入 set；返回"本节点是否可能零宽"（为零宽时后继的首字节也是候选）。
// 反向引用 / 点号置全集（等同无信息）
static void bm_fill(Bitmap& b) {
  for (int i = 0; i < 32; i++) b[i] = 0xFF;
}
static bool first_set_walk(const RNode& n, Bitmap& set) {
  switch (n.k) {
    case RNode::CHAR:
      bm_add(set, (uint8_t)n.a);
      return false;
    case RNode::CLASS:
      for (int i = 0; i < 256; i++)
        if (bm_has(n.bm, (uint8_t)i)) bm_add(set, (uint8_t)i);
      return false;
    case RNode::ANY:
      bm_fill(set);
      return false;
    case RNode::SEQ: {  // 逐节并入，遇到必选节即止
      for (auto& k : n.kids)
        if (!first_set_walk(k, set)) return false;
      return true;
    }
    case RNode::ALT: {  // 任一支可能零宽即可能零宽
      bool may = false;
      for (auto& k : n.kids) may |= first_set_walk(k, set);
      return may;
    }
    case RNode::GROUP: {
      const RNode* b = REmitter::group_body_atom(n);
      return b ? first_set_walk(*b, set) : true;
    }
    case RNode::REPEAT:  // mn == 0：可跳过
      return n.kids.empty() || first_set_walk(n.kids[0], set) || n.mn == 0;
    case RNode::BACKREF:
      bm_fill(set);
      return true;
    case RNode::COND: {  // 条件组：yes / no 两支都有可能走
      bool may = false;
      for (auto& k : n.kids) may |= first_set_walk(k, set);
      return may;
    }
    default: return true;  // 锚点 / 断言：零宽，无首字节
  }
}
static bool all_literal(const RNode& n, uint64_t& cnt) {
  if (n.k == RNode::CHAR) {
    cnt++;
    return true;
  }
  if (n.k != RNode::SEQ) return false;
  for (auto& k : n.kids)
    if (!all_literal(k, cnt)) return false;
  return true;
}
static void re_compute_info(RegexProg& prog, const RNode& ast) {
  bool has_zw = false;
  uint64_t ml = node_min_len(ast, &has_zw);
  prog.min_len = ml > RE_MINLEN_CAP ? (uint32_t)RE_MINLEN_CAP : (uint32_t)ml;
  collect_prefix(ast, prog.prefix);
  // 最小长度为 0 = 模式可能在任意位置零宽匹配：字面前缀/首字节集会跳过这些位置——
  // 一律不启用（保守但正确；空匹配模式罕见，逐起点本就快）。纯字面量模式 min_len 恒 > 0。
  // 含零宽结构（锚点/断言/反向引用/条件组）同样不启用：候选跳跃会让病态回溯的触顶报错被
  // 绕开（392_lookbudget 防线：(?<=a+)b 对 'a'*n 的 first_set={b}，全串无 b 直接跳出）
  if (prog.min_len == 0 || has_zw) {
    prog.prefix.clear();
    prog.has_first_set = false;
    prog.literal = false;
    return;
  }
  prog.per_start_reset = false;  // 无零宽结构：启用总额预算（见 RexCtx 注）
  Bitmap fs{};
  first_set_walk(ast, fs);
  int bits = 0;
  for (int i = 0; i < 256; i++) bits += bm_has(fs, (uint8_t)i) ? 1 : 0;
  prog.first_set = fs;
  prog.has_first_set = bits > 0 && bits < 256;  // min_len>0 且无零宽结构（上方早退保证）
  uint64_t cnt = 0;
  prog.literal = !prog.prefix.empty() && prog.ngroups == 0 && all_literal(ast, cnt) &&
                 cnt == prog.prefix.size();
}

// ---------------- 执行器 ----------------
// 递归回溯；抛错需要 VM——经线程局部槽保存（嵌套 re 调用保存/恢复）。
// thread_local：一线程一 VM 多 universe 并发 regex 时错误各归各 VM（2026-11-23 审计：
// 进程级 static 曾使深层回溯超限的 pyl_error 可能打到别的线程的 VM）
static VM*& re_vm_slot() { static thread_local VM* v = nullptr; return v; }
struct ReVmGuard {
  VM* saved;
  explicit ReVmGuard(VM& vm) : saved(re_vm_slot()) { re_vm_slot() = &vm; }
  ~ReVmGuard() { re_vm_slot() = saved; }
};

struct RexCtx {
  const uint8_t* s;
  uint32_t n;
  const RegexProg* prog;
  int32_t* caps;
  uint64_t steps = 0;
  uint32_t depth = 0;
  uint32_t look_depth = 0;  // 嵌套前后顾层数（见 rex_look）
  bool full_anchor = false;  // P1（2026-11-28 全量审查）：fullmatch——R_MATCH 仅在 sp==n 处接受，
                             // 回溯自然转向更长分支（等价编译期 R_MATCH 前置 R_EOI，免重编译）
  int32_t loop_sp[64] = {};  // R_MARK：每个"体可能为空"的循环本轮迭代的入口位置（按循环号）
  // 步数预算两段（2026-11-28 批次5A-A3）：单起点上限 RE_STEP_LIMIT 照旧（steps 自 step_base 起算）；
  // step_total 是整次搜索的总额外预算（仅无零宽结构的模式启用，见 RegexProg::per_start_reset：
  // 含断言/反向引用的模式单起点成本无界——变宽后顾 O(pos²)，累计制会在中等主串上把合法工作量
  // 误判为病态，368/392 的 400×a 用例实锤；这类维持旧的每起点重置）。
  // 原先每起点重置的问题：各起点都差一点不到上限的模式可耗 起点数×上限 步（ReDoS 窗）
  uint64_t step_base = 0;
  uint64_t step_total = UINT64_MAX;
  bool per_start_reset = true;  // 由 search 驱动按 prog->per_start_reset 设置
};

static bool rex_word(uint8_t c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static bool rex_exec(RexCtx& c, uint32_t pc, uint32_t sp);

// 前后顾（2026-11-25 从 rex_exec 的 case 块拆出，审核报告"致命 29"）：原先两个 512 项的快照数组
// 长在 rex_exec 的栈帧里——一个函数只有一种帧布局，于是每一次 R_SPLIT / R_SAVE 递归（贪婪量词
// 每匹配一个字符就是一层）都背上这约 4KB：re.search("(a)+", "a" * 400) 就把 2MB 的栈打爆
//（段错误，连 CRASH 横幅都没有），远早于 RE_DEPTH_LIMIT。拆出去之后只有真正执行前后顾的那一层
// 才占这 4KB；前后顾自身的嵌套另设计数上限。返回 true = 零宽通过
constexpr uint32_t RE_LOOK_LIMIT = 100;
static bool rex_look(RexCtx& c, uint32_t pc, uint32_t sp) {
  const RegexProg& prog = *c.prog;
  // 子程序独立执行；正向前顾成功的组捕获保留，失败/负向回滚（CPython 语义）
  const RegexProg& sub = c.prog->subs[prog.code_x[pc]];
  bool neg = prog.code_y[pc] & 1, behind = prog.code_y[pc] & 2;
  uint32_t ncap = 2 * (c.prog->ngroups + 1);
  if (c.look_depth >= RE_LOOK_LIMIT)
    pyl_error(*re_vm_slot(), EXC_RUNTIME, "regex lookaround nesting too deep");
  c.look_depth++;
  int32_t snap[512];
  for (uint32_t i = 0; i < ncap && i < 512; i++) snap[i] = c.caps[i];
  bool m = false;
  RexCtx sc = c;  // 共享 caps/subject；步数预算累计
  sc.full_anchor = false;  // fullmatch 的到尾判定只作用于主程序（前瞻子程序独立验收）
  // 总额预算不带入子程序（2026-11-28 批次5A-A3）：变宽后顾本身就是 O(sp²) 的合法工作量，
  // 记入 step_total 会在中等长度主串上误伤（368/392 的 400×a 用例实锤）。子程序仍受单起点
  // RE_STEP_LIMIT 约束——主上下文的 steps 随写回继续累计，总额度耗尽时由外层触发
  sc.step_total = UINT64_MAX;
  sc.prog = &sub;
  if (!behind) {
    sc.steps = c.steps; sc.depth = c.depth;
    m = rex_exec(sc, 0, sp);
    c.steps = sc.steps;
  } else {
    // 后顾：任意起点尝试，要求子匹配恰在 sp 结束（变宽后顾为本引擎扩展）
    for (uint32_t st = 0; st <= sp && !m; st++) {
      int32_t snap2[512];
      for (uint32_t i = 0; i < ncap && i < 512; i++) snap2[i] = c.caps[i];
      sc.steps = c.steps; sc.depth = c.depth;
      // 步数预算每次尝试后无条件写回：原先只有成功才写回，失败的尝试不计数——变宽后顾对每个
      // 起点各拿一整份预算，(?<=a+)b 匹配 400 个 a 要走约 10^7 步，是上限的 10 倍（ReDoS）
      bool hit = rex_exec(sc, 0, st);
      c.steps = sc.steps;
      if (hit && sc.caps[1] == (int32_t)sp) {
        m = true;
      } else {
        for (uint32_t i = 0; i < ncap && i < 512; i++) c.caps[i] = snap2[i];
        // sc.caps 与 c.caps 同一数组：恢复即同步
      }
    }
  }
  if (!m || neg)
    for (uint32_t i = 0; i < ncap && i < 512; i++) c.caps[i] = snap[i];
  c.look_depth--;
  return m != neg;
}

static bool rex_exec(RexCtx& c, uint32_t pc, uint32_t sp) {
  // 单起点上限（steps 自 step_base 起算）+ 总额预算（per_start_reset 族无总额——见 RexCtx 注）
  if (++c.steps - c.step_base > RE_STEP_LIMIT || (!c.per_start_reset && c.steps > c.step_total) ||
      ++c.depth > RE_DEPTH_LIMIT) {
    c.depth--;
    pyl_error(*re_vm_slot(), EXC_RUNTIME,
              "regex backtrack/depth limit exceeded (pathological pattern?)");
  }
  const RegexProg& prog = *c.prog;
  while (true) {
    const uint8_t op = prog.code_op[pc];
    switch (op) {
      case R_CHAR:
        if (sp >= c.n || c.s[sp] != prog.code_x[pc]) { c.depth--; return false; }
        pc++; sp++;
        continue;
      case R_CLASS:
        if (sp >= c.n || !bm_has(prog.classes[prog.code_x[pc]], c.s[sp])) { c.depth--; return false; }
        pc++; sp++;
        continue;
      case R_ANY:
        if (sp >= c.n) { c.depth--; return false; }
        if (c.s[sp] == '\n') { c.depth--; return false; }  // S 由解析期分流 R_ANYALL
        pc++; sp++;
        continue;
      case R_ANYALL:
        if (sp >= c.n) { c.depth--; return false; }
        pc++; sp++;
        continue;
      case R_BACKREF: {
        int32_t a = c.caps[2 * prog.code_x[pc]], b = c.caps[2 * prog.code_x[pc] + 1];
        // a < 0：组未参与，失败（CPython 语义）。b < a：引用了尚未闭合的组（(?=(a\1)) 这种，
        // CPython 编译期就拒绝）——起止是 (起点, -1) 时 b - a 为负，转成 uint32 回绕成 ~0u，
        // sp + len 再回绕绕过边界检查，memcmp 越界读约 4GB（2026-11-25，审核报告"致命 29"）
        if (a < 0 || b < a) { c.depth--; return false; }
        uint32_t len = (uint32_t)(b - a);
        if ((uint64_t)sp + len > c.n || (len > 0 && memcmp(c.s + sp, c.s + a, len) != 0)) {
          c.depth--;
          return false;
        }
        pc++; sp += len;
        continue;
      }
      case R_LOOK:
        if (rex_look(c, pc, sp)) { pc++; continue; }  // 前后顾结果符合预期 → 零宽通过
        c.depth--;
        return false;
      case R_SPLIT:
        if (rex_exec(c, prog.code_x[pc], sp)) { c.depth--; return true; }
        pc = prog.code_y[pc];
        continue;
      case R_MARK: {  // 循环入口位置：回溯时必须恢复旧值，否则内层迭代改写 loop_sp 后回溯进空分支
        // 会使 R_PROGRESS 误判推进而无限递归撞深度上限（第二轮审核 Reg-8）
        const uint32_t id = prog.code_x[pc] & 63u;
        const int32_t old = c.loop_sp[id];
        c.loop_sp[id] = (int32_t)sp;
        if (rex_exec(c, pc + 1, sp)) { c.depth--; return true; }
        c.loop_sp[id] = old;
        c.depth--;
        return false;
      }
      case R_PROGRESS:  // 体跑完位置没动：这一轮是空迭代——循环到此为止，从出口继续（CPython 同：
        // 空匹配终止循环且算成功，这一轮体里的捕获保留）。不这样判的话零宽分支会无限空转
        if (c.loop_sp[prog.code_x[pc] & 63u] == (int32_t)sp) { pc = prog.code_y[pc]; continue; }
        pc++;
        continue;
      case R_JMP: pc = prog.code_x[pc]; continue;
      case R_COND:  // 组参与（caps 起点非 -1）→ yes 直落；否则 no（v0.7）
        if (c.caps[2 * prog.code_x[pc]] >= 0) { pc++; continue; }
        pc = prog.code_y[pc];
        continue;
      case R_SAVE: {
        int32_t old = c.caps[prog.code_x[pc]];
        c.caps[prog.code_x[pc]] = (int32_t)sp;
        if (rex_exec(c, pc + 1, sp)) { c.depth--; return true; }
        c.caps[prog.code_x[pc]] = old;
        c.depth--;
        return false;
      }
      case R_BOL:
        if (!(sp == 0 || c.s[sp - 1] == '\n')) { c.depth--; return false; }
        pc++; continue;
      case R_EOL:
        if (!(sp == c.n || c.s[sp] == '\n')) { c.depth--; return false; }
        pc++; continue;
      case R_BOI:
        if (sp != 0) { c.depth--; return false; }
        pc++; continue;
      case R_EOI:
        if (sp != c.n) { c.depth--; return false; }
        pc++; continue;
      case R_WB: {
        bool before = sp > 0 && rex_word(c.s[sp - 1]);
        bool after = sp < c.n && rex_word(c.s[sp]);
        if (before == after) { c.depth--; return false; }
        pc++; continue;
      }
      case R_NWB: {
        bool before = sp > 0 && rex_word(c.s[sp - 1]);
        bool after = sp < c.n && rex_word(c.s[sp]);
        if (before != after) { c.depth--; return false; }
        pc++; continue;
      }
      case R_REP: {
        // 单字符原子的 *：先一口气吃满，再按贪婪 / 惰性序逐个起点尝试后继。每次尝试是一次并行的
        // 递归（返回后才试下一个），栈深度不随匹配长度增长。编码见 REmitter::emit_rep_star
        const uint32_t x = prog.code_x[pc];
        const uint32_t y = prog.code_y[pc];
        const uint32_t kind = x & 3;
        uint32_t kmax = 0;
        while (sp + kmax < c.n) {
          uint8_t ch = c.s[sp + kmax];
          if (kind == 0) { if (!bm_has(prog.classes[x >> 2], ch)) break; }
          else if (kind == 1 && ch == '\n') break;  // 任意非换行（S 由解析期分流）
          kmax++;
        }
        c.steps += kmax;  // 吃掉的每个字符计入步数预算（病态模式仍受 RE_STEP_LIMIT 约束）
        // 外层捕获组（0 = 无）。k > 0：组包着量词（(a*)）记整段 [sp, sp+k)；量词作用于组
        //（(a)*、(a)+）记最后一次迭代。k == 0：(a*) 记空串（组执行过）；(a)+ 保留前面强制份的
        // 捕获；(a)* 保持原值（组没执行——递归版零次迭代不跑 R_SAVE）。见 emit_rep_star
        const uint32_t g = y & 0xFFFFu;
        const int32_t old0 = g ? c.caps[2 * g] : 0, old1 = g ? c.caps[2 * g + 1] : 0;
        for (uint32_t t = 0; t <= kmax; t++) {
          const uint32_t k = (y & (1u << 16)) ? t : kmax - t;  // 惰性：短优先；贪婪：长优先
          if (g) {
            if (k > 0) {
              // 组包着量词：整段 [起点, sp+k)——有强制份（(a+)）时起点是那一份的起点 sp-1
              const bool whole = (y & (1u << 19)) != 0;
              const bool mand = (y & (1u << 17)) != 0;
              c.caps[2 * g] = (int32_t)(whole ? (mand ? sp - 1 : sp) : sp + k - 1);
              c.caps[2 * g + 1] = (int32_t)(sp + k);
            } else if (y & (1u << 18)) {
              c.caps[2 * g] = (int32_t)sp;
              c.caps[2 * g + 1] = (int32_t)sp;
            } else {
              // 贪婪回溯到 k == 0（如 (a+)a / (a)*ab / (a)+ab）：恢复进入 R_REP 前的旧捕获，
              // 否则残留 k == 1 轮写入的 spans（第二轮审核 Reg-7）
              c.caps[2 * g] = old0;
              c.caps[2 * g + 1] = old1;
            }
          }
          if (rex_exec(c, pc + 1, sp + k)) { c.depth--; return true; }
        }
        if (g) { c.caps[2 * g] = old0; c.caps[2 * g + 1] = old1; }  // 整体失败：组捕获复原
        c.depth--;
        return false;
      }
      case R_MATCH:
        if (c.full_anchor && sp != c.n) {  // fullmatch：未到尾即拒绝本路径，继续回溯
          c.depth--;
          return false;
        }
        c.caps[1] = (int32_t)sp;
        c.depth--;
        return true;
    }
  }
}

// ---- str|bytes 统一视图（v0.11：re 收 bytes pattern/subject；引擎本按字节匹配）----
struct SubjV { const char* p; uint32_t n; bool is_b; };

// ---------------- 匹配驱动 ----------------
// 整次搜索的总额外步数预算 = RE_STEP_LIMIT + RE_STEP_PER_POS × 候选起点数（见 re_search_from）。
// 自然文本上常见模式每起点只要几步到几十步；均摊超过千步的模式本就病态
constexpr uint64_t RE_STEP_PER_POS = 1024;

// search：自 start 逐起点；首指令 BOI（^ 无 M）时仅起点 0 可能成功
//（v0.11：入参 str|bytes 视图——引擎本按字节匹配）
// 候选起点跳跃（2026-11-28 批次5A-A3；CPython SRE(search) 的 INFO 块同型）：
//   · 主串剩余不足 min_len → 直接判空；最晚起点相应收缩（limit）
//   · 有字面前缀 → strfind::fastsearch（eb112df 移植）直接定位下一处候选，不逐起点调匹配器
//   · 无前缀但有首字节候选集 → 按位图跳过
//   · 纯字面量模式（无捕获组）→ 不进匹配器
// 引擎按字节匹配；前缀首字节若是 UTF-8 多字节序列的首字节则不可能是续字节，命中处必是码点边界。
// 步数预算：每起点的 RE_STEP_LIMIT 照旧，另加整次搜索的总额外预算——原先每起点重置，
// 各起点都差一点不到上限的模式可耗 起点数×上限 步（ReDoS 窗）
static bool re_search_from(VM& vm, const RegexProg& prog, const SubjV& s, uint32_t start, int32_t* caps) {
  ReVmGuard g(vm);
  if (start > s.n) start = s.n;
  const uint32_t plen = (uint32_t)prog.prefix.size();
  if (s.n - start < prog.min_len) return false;
  if (prog.literal) {  // 纯字面量：整段匹配即前缀本身（ngroups == 0，caps 仅 2 槽）
    int64_t r = strfind::fastsearch(s.p + start, (int64_t)(s.n - start), (const char*)prog.prefix.data(),
                                    (int64_t)plen, INT64_MAX, strfind::FAST_SEARCH);
    if (r < 0) return false;
    caps[0] = (int32_t)(start + r);
    caps[1] = (int32_t)(start + r + plen);
    return true;
  }
  const bool anchored = !prog.code_op.empty() && prog.code_op[0] == R_BOI;
  // 最晚候选起点：空匹配合法（min_len 为 0 或模式可能零宽匹配时最晚起点就是 n）。前缀跳
  // 过的定位本身保证 pos ≤ n（fastsearch 的窗口），仅需防越过后按情形夹回：零宽可能 → n；
  // 否则 n - min_len（min_len ≥ 1 时模式必然消费字符）
  const bool may_empty = prog.min_len == 0;
  const uint32_t limit = may_empty ? s.n : s.n - prog.min_len;
  RexCtx ctx;
  ctx.s = (const uint8_t*)s.p;
  ctx.n = s.n;
  ctx.prog = &prog;
  ctx.caps = caps;
  ctx.per_start_reset = prog.per_start_reset;
  if (!prog.per_start_reset)
    ctx.step_total = RE_STEP_LIMIT + RE_STEP_PER_POS * (uint64_t)(limit - start + 1);
  uint32_t pos = start;
  while (pos <= limit) {
    if (!anchored) {
      if (plen) {
        int64_t r = strfind::fastsearch(s.p + pos, (int64_t)(s.n - pos), (const char*)prog.prefix.data(),
                                        (int64_t)plen, INT64_MAX, strfind::FAST_SEARCH);
        if (r < 0) return false;
        pos += (uint32_t)r;
        if (pos > limit) return false;
      } else if (prog.has_first_set) {
        while (pos <= limit && !bm_has(prog.first_set, (uint8_t)s.p[pos])) pos++;
        if (pos > limit) return false;
      }
    }
    for (uint32_t i = 0; i < 2 * (prog.ngroups + 1); i++) caps[i] = -1;
    caps[0] = (int32_t)pos;
    if (prog.per_start_reset) {
      ctx.steps = 0;  // 旧语义：每起点一份预算（单起点成本无界的模式）
      ctx.step_base = 0;
    } else {
      ctx.step_base = ctx.steps;  // steps 累计不重置（总额预算族）
    }
    ctx.depth = 0;
    if (rex_exec(ctx, 0, pos)) return true;
    if (anchored) return false;
    pos++;
  }
  return false;
}

// ---- str|bytes 统一辅助（SubjV 定义见匹配驱动段；v0.11）----
// 🔴 memoryview 轮偏差：re 主串不收 memoryview（CPython 收）。原因：SubjV 持裸指针横跨
// re.sub 的脚本回调——回调里 mv.release() 会让基 bytearray 恢复变长（realloc 搬移）→
// 悬垂。CPython 靠 buffer 重导出计数（PyObject_GetBuffer 增 mv.exports → release 抛
// BufferError）挡住，本引擎视图无此机制。后补形态=subj_view 物化拷贝并经调用方 RootScope
// 槽挂根。str/match 等无回调入口本可直收，统一拒收避免两套口径
static SubjV subj_view(VM& vm, Value v, const char* who) {
  if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
    Str* s = (Str*)v_ptr(v);
    return {s->data, s->len, false};
  }
  if (v_is_memview(v))
    pyl_error(vm, EXC_TYPE, "%s: memoryview is not supported (use bytes(mv))", who);
  if (v_is_byteslike(v))
    return {(const char*)v_bl_data(v), v_bl_len(v), true};
  pyl_error(vm, EXC_TYPE, "%s expects str or bytes", who);
}
// pattern×subject 混型拒绝（CPython：cannot use a string pattern on a bytes-like object）
static void subj_check_mix(VM& vm, Regex* re, Value subj) {
  bool pb = v_is_byteslike(re->pattern), sb = v_is_byteslike(subj);
  if (pb != sb)
    pyl_error(vm, EXC_TYPE, "cannot use a %s pattern on a %s-like object",
              pb ? "bytes" : "string", pb ? "string" : "bytes");
}
// 组切片：按 subject 类型产 str|bytes
static Value subj_slice(VM& vm, Value subj, int32_t a, int32_t b) {
  if (v_is_byteslike(subj)) {
    // bytearray 可变：Match 建立之后它可能被改短（re.sub 的回调里、或 match 之后）——记下的
    // 区间按当前长度夹取，不越界读
    const int32_t len = (int32_t)v_bl_len(subj);
    if (a < 0) a = 0;
    if (b > len) b = len;
    if (b <= a) return v_ptrv(pyl_new_bytes(vm, "", 0));
    return v_ptrv(pyl_new_bytes(vm, (const char*)v_bl_data(subj) + a, (uint32_t)(b - a)));
  }
  Str* s = (Str*)v_ptr(subj);
  return v_ptrv(pyl_str_new(vm, s->data + a, (uint32_t)(b - a), false));
}
static Value subj_empty(VM& vm, bool is_b) {
  return is_b ? v_ptrv(pyl_new_bytes(vm, "", 0))
              : v_ptrv(pyl_str_new(vm, "", 0, false));
}

static Value make_match(VM& vm, Regex* re, Value subject, const int32_t* caps) {
  uint32_t ng = ((const RegexProg*)re->prog)->ngroups;
  ReMatch* m = (ReMatch*)gc_alloc(vm, T_REMATCH, sizeof(ReMatch) + 2 * (ng + 1) * sizeof(int32_t));
  m->subject = subject;
  m->re = re;
  m->ngrp = ng;
  for (uint32_t i = 0; i < 2 * (ng + 1); i++) m->spans[i] = caps[i];
  return v_ptrv(m);
}

// mode: 0=match（锚定起点）1=search 2=fullmatch（起点锚定+消费至尾）
static Value re_do_match(VM& vm, Regex* re, Value subj, int mode) {
  const RegexProg* prog = (const RegexProg*)re->prog;
  SubjV sv = subj_view(vm, subj, "subject");
  std::vector<int32_t> caps(2 * (prog->ngroups + 1));
  bool ok = false;
  if (sv.n < prog->min_len) return VAL_NONE;  // 放不下最小匹配（批次5A-A3）
  if (mode == 0 || mode == 2) {
    ReVmGuard g(vm);
    RexCtx ctx;
    ctx.s = (const uint8_t*)sv.p;
    ctx.n = sv.n;
    ctx.prog = prog;
    ctx.caps = caps.data();
    ctx.full_anchor = (mode == 2);  // fullmatch：R_MATCH 处到尾判定（此前首个匹配即判负，
                                    // 'a|aa' fullmatch 'aa' 误报 None——不回溯取长分支）
    for (uint32_t i = 0; i < caps.size(); i++) caps[i] = -1;
    caps[0] = 0;
    if (rex_exec(ctx, 0, 0))
      ok = true;  // mode 2 的到尾已由 full_anchor 保证（caps[1] 必 == n）
  } else {
    ok = re_search_from(vm, *prog, sv, 0, caps.data());
  }
  if (!ok) return VAL_NONE;
  return make_match(vm, re, subj, caps.data());
}

// 全部匹配迭代（findall/finditer/sub/split 共用）；空匹配推进 +1（CPython 语义）。
// 回调返回 false = 不再需要后续匹配，立即停止扫描（2026-11-28 批次5A-A3）：sub 达到 count、
// split 达到 maxsplit 之后余下主串本就整体拼回，原先却仍逐轮搜索到结尾
static void re_iter_all(VM& vm, Regex* re, const SubjV& sv,
                        const std::function<bool(const int32_t*, uint32_t)>& fn) {
  const RegexProg* prog = (const RegexProg*)re->prog;
  std::vector<int32_t> caps(2 * (prog->ngroups + 1));
  uint32_t pos = 0;
  while (pos <= sv.n) {
    // 保活表释放点（2026-11-25）：一个匹配一轮——回调里建的 Match 对象与回调产物在轮末放掉
    KeepRelease kr(vm);
    if (!re_search_from(vm, *prog, sv, pos, caps.data())) break;
    uint32_t m0 = (uint32_t)caps[0];
    uint32_t m1 = caps[1] >= (int32_t)m0 ? (uint32_t)caps[1] : m0;
    if (!fn(caps.data(), prog->ngroups)) break;
    if (m1 == m0) {
      // 空匹配推进一个字符（2026-11-26，中低危清单）：str 主串按 UTF-8 跳过续字节——原先推进
      // 一个字节，落点切在多字节字符中间，sub/split 的分段成了坏字符
      pos = m1 + 1;
      if (!sv.is_b)
        while (pos < sv.n && ((unsigned char)sv.p[pos] & 0xC0) == 0x80) pos++;
    } else pos = m1;
  }
}

// 组切片（v0.11）：按 subject 类型产 str|bytes；未参与组返回 VAL_UNDEF
static Value match_group_val(VM& vm, ReMatch* m, uint32_t g) {
  int32_t a = m->spans[2 * g], b = m->spans[2 * g + 1];
  if (a < 0) return VAL_UNDEF;
  return subj_slice(vm, m->subject, a, b);
}

// 组索引解析：int 直用；str 查命名组表（Pattern.names）
static bool match_group_index(VM& vm, ReMatch* m, Value v, uint32_t* out) {
  if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
    Str* name = (Str*)v_ptr(v);
    const RegexProg* prog = (const RegexProg*)m->re->prog;
    for (auto& np : prog->names)
      if (np.first.size() == name->len && memcmp(np.first.data(), name->data, name->len) == 0) {
        *out = np.second;
        return true;
      }
    pyl_error(vm, EXC_INDEX, "no such group");
  }
  int64_t g;
  // 与 int64 比（2026-11-26，中低危清单）：原先先截成 uint32 再比——group(2**32) 截成 0，返回整段匹配
  if (!v_as_int64(vm, v, &g) || g < 0 || g > (int64_t)m->ngrp)
    pyl_error(vm, EXC_INDEX, "no such group");
  *out = (uint32_t)g;
  return true;
}

// ---------------- re 模块 natives ----------------
#define MSELF ARG(0)

static Regex* as_regex(VM& vm, Value v) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_REGEX))
    pyl_error(vm, EXC_TYPE, "expected compiled regex");
  return (Regex*)v_ptr(v);
}
static ReMatch* as_match(VM& vm, Value v) {
  if (!(v_is_ptr(v) && v_ptr(v)->tt == T_REMATCH))
    pyl_error(vm, EXC_TYPE, "expected regex match object");
  return (ReMatch*)v_ptr(v);
}

// pattern 为 str/bytes 时现场编译的 fresh Regex 仅存 C++ 局部（Value 即弃）——
// findall/split 的迭代循环（__next__/匹配回调可重入）、make_match、sub 回调链都跑
// 用户代码（GC 点），被回收即 gc_free_regex delete prog → re_iter_all 捕获的 prog
// 悬垂。返回 Regex 的 Value（已编译对象原样返回）——调用方一律放进作用域根
//（RootScope::keep）后再取指针；原"出参句柄 pin_out（0=未钉）"与各调用方的逐出口
// 摘根退役（2026-11-25 去句柄化轮）
static Value re_arg_pattern(VM& vm, Value v, uint32_t flags) {
  if (v_is_ptr(v) && v_ptr(v)->tt == T_REGEX) return v;
  if ((v_is_ptr(v) && v_ptr(v)->tt == T_STR) || v_is_byteslike(v))  // v0.11
    return re_compile_wrapped(vm, v, flags);
  pyl_error(vm, EXC_TYPE, "re pattern must be str, bytes or compiled pattern");
}
// 可选整数实参：位置槽 idx 有值取它，否则看关键字 name（2026-11-26，中低危清单）。re 模块各函数
// 此前完全不读关键字实参——re.split(p, s, maxsplit=1) / re.findall(p, s, flags=re.I) 被静默忽略
static int64_t opt_int(VM& vm, uint32_t args_base, int nargs, Dict* kw, int idx, const char* name) {
  int64_t v = 0;
  if (nargs > idx) return v_as_int64(vm, vm.co->stack[args_base + idx], &v) ? v : 0;
  Value kv;
  if (kw && dict_get_str(vm, kw, pyl_str_c(vm, name), &kv) && v_as_int64(vm, kv, &v)) return v;
  return 0;
}
static uint32_t opt_flags(VM& vm, uint32_t args_base, int nargs, Dict* kw, int idx) {
  return (uint32_t)opt_int(vm, args_base, nargs, kw, idx, "flags");
}

// ---- 模块形实现（pattern 实参可为 str/bytes 或已编译对象；v0.11）——不对外注册，
// Pattern 方法 rm_* 与 stdlib/re.pyl 前端经此复用 ----
static Value rn_compile(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  if (nargs < 1 || !((v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR) ||
                     v_is_byteslike(ARG(0))))
    pyl_error(vm, EXC_TYPE, "re.compile(pattern, flags=0) expects str or bytes");
  return re_compile_wrapped(vm, ARG(0), opt_flags(vm, args_base, nargs, kw, 1));
}
// 实参个数下限（2026-11-26，审核报告高危 27）：模块级入口与 Pattern 方法此前不设防——
// re.search("ab") / re.search() / pat.search() 把调用方寄存器的残留当成模式和主串
static void need_args(VM& vm, int nargs, int n, const char* who) {
  if (nargs < n)
    pyl_error(vm, EXC_TYPE, "%s() missing required argument%s (%d given, need %d)", who,
              n - 1 == 1 ? "" : "s", nargs < 0 ? 0 : nargs, n);
}
static Value rn_match(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  need_args(vm, nargs, 2, "match");
  RootScope s(vm);
  Regex* re = (Regex*)v_ptr(s.keep(re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, kw, 2))));
  subj_check_mix(vm, re, ARG(1));
  return re_do_match(vm, re, ARG(1), 0);
}
static Value rn_findall(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  need_args(vm, nargs, 2, "findall");
  RootScope s(vm);  // re / out / 临时项槽统一由作用域回收（原三句柄退役，2026-11-25）
  Regex* re = (Regex*)v_ptr(s.keep(re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, kw, 2))));
  subj_check_mix(vm, re, ARG(1));
  Value subj = ARG(1);
  SubjV sv = subj_view(vm, subj, "subject");
  List* out = pyl_new_list(vm);
  s.keep(v_ptrv(out));
  RootScope::Slot pin_it = s.slot(VAL_NONE);
  re_iter_all(vm, re, sv, [&](const int32_t* caps, uint32_t ng) {
    Value item;
    if (ng == 0) {
      item = subj_slice(vm, subj, caps[0], caps[1]);
    } else if (ng == 1) {
      int32_t a = caps[2], b = caps[3];
      item = a < 0 ? subj_empty(vm, sv.is_b) : subj_slice(vm, subj, a, b);
    } else {
      List* t = pyl_new_list(vm);
      s.set(pin_it, v_ptrv(t));
      for (uint32_t g = 1; g <= ng; g++) {
        int32_t a = caps[2 * g];
        Value gs = a < 0 ? subj_empty(vm, sv.is_b)
                         : subj_slice(vm, subj, a, caps[2 * g + 1]);
        list_push(vm, t, gs);
        s.set(pin_it, v_ptrv(t));
      }
      item = v_ptrv(pyl_new_tuple(vm, t->items, t->size));
    }
    s.set(pin_it, item);  // push 前临时根
    list_push(vm, out, item);
    return true;
  });
  return v_ptrv(out);
}
static Value rn_finditer(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  need_args(vm, nargs, 2, "finditer");
  RootScope s(vm);  // re / out / Match 槽统一由作用域回收
  Regex* re = (Regex*)v_ptr(s.keep(re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, kw, 2))));
  subj_check_mix(vm, re, ARG(1));
  Value subj = ARG(1);
  SubjV sv = subj_view(vm, subj, "subject");
  List* out = pyl_new_list(vm);
  s.keep(v_ptrv(out));
  RootScope::Slot pin_m = s.slot(VAL_NONE);
  re_iter_all(vm, re, sv, [&](const int32_t* caps, uint32_t) {
    Value m = make_match(vm, re, subj, caps);
    s.set(pin_m, m);
    list_push(vm, out, m);
    return true;
  });
  return v_ptrv(out);
}
// sub(pattern, repl, string, count=0)：repl 为 str|bytes（\0..\9 \\）或 callable(Match)
// v0.11：bytes pattern → repl/结果均 bytes（与 subject 同型；StrBuf 按字节累积天然通用）
static Value rn_sub(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  need_args(vm, nargs, 3, "sub");
  RootScope s(vm);  // re / subj / Match 槽统一由作用域回收
  Regex* re = (Regex*)v_ptr(s.keep(re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, kw, 4))));
  Value repl = ARG(1);
  bool fn_repl = !((v_is_ptr(repl) && v_ptr(repl)->tt == T_STR) || v_is_byteslike(repl));
  subj_check_mix(vm, re, ARG(2));
  if (!fn_repl) subj_check_mix(vm, re, repl);  // 字面 repl 须与 pattern 同型
  Value subj = ARG(2);
  SubjV sv = subj_view(vm, subj, "subject");
  // 主题是 bytearray 且替换是回调：回调里可以改它（extend 触发 realloc，旧块随即释放）——下面
  // 迭代与拷贝缓存的 sv.p / sv.n 会读到已释放内存（2026-11-25，审核报告"致命 29"的第三处；
  // 2MB 主题 + 回调里 extend，确定性访问冲突）。先拷一份快照用来匹配；Match 仍指向原 bytearray
  //（group 取值按当前长度夹取，见 subj_slice）。CPython 对有缓冲区导出的 bytearray 禁止扩缩
  //（BufferError），这里不引入那个限制
  if (fn_repl && v_is_ptr(subj) && v_ptr(subj)->tt == T_BYTEARRAY) {
    Bytes* snap = pyl_new_bytes(vm, v_bl_data(subj), v_bl_len(subj));
    s.keep(v_ptrv(snap));
    sv = SubjV{(const char*)snap->data, snap->len, sv.is_b};
  }
  SubjV rv = fn_repl ? SubjV{nullptr, 0, sv.is_b} : subj_view(vm, repl, "repl");
  // count 在位置 3 或关键字；flags 在位置 4（模块级 pattern, repl, string, count, flags）——此前两者都不读
  int64_t count = opt_int(vm, args_base, nargs, kw, 3, "count");
  StrBuf sb;
  sb.init();
  SbGuard sbg(vm, sb);  // put 的 OOM/用户异常窗——longjmp 出口兜底；多路径出口自动摘登记
  uint32_t last = 0, done = 0;
  s.keep(subj);
  RootScope::Slot pin_m = s.slot(VAL_NONE);
  re_iter_all(vm, re, sv, [&](const int32_t* caps, uint32_t ng) -> bool {
    // 0 = 不限；负数 = 零次（同 rn_split）。已达上限：余下主串由循环后的 tail 拼回——停止扫描
    if (count < 0 || (count > 0 && done >= (uint64_t)count)) return false;
    sb.put(vm, sv.p + last, (uint32_t)caps[0] - last);
    Value m = make_match(vm, re, subj, caps);
    s.set(pin_m, m);
    if (fn_repl) {
      Value r = pyl_call(vm, repl, &m, 1);
      SubjV rs = subj_view(vm, r, "repl callback result");  // str|bytes 均拼
      sb.put(vm, rs.p, rs.n);
    } else {
      for (uint32_t i = 0; i < rv.n; i++) {
        char ch = rv.p[i];
        if (ch == '\\' && i + 1 < rv.n) {
          char nx = rv.p[i + 1];
          if (nx >= '0' && nx <= '9') {
            i++;
            uint32_t g = (uint32_t)(nx - '0');
            if (g <= ng && caps[2 * g] >= 0)
              sb.put(vm, sv.p + caps[2 * g], (uint32_t)(caps[2 * g + 1] - caps[2 * g]));
            continue;
          }
          if (nx == '\\') { i++; sb.putc1(vm, '\\'); continue; }
        }
        sb.putc1(vm, ch);
      }
    }
    done++;
    last = caps[1] >= caps[0] ? (uint32_t)caps[1] : (uint32_t)caps[0];
    return count <= 0 || done < (uint64_t)count;  // 够数即停：不再找下一个匹配
  });
  if (sv.n > last) sb.put(vm, sv.p + last, sv.n - last);
  if (sv.is_b) {  // bytes 模式：缓冲直转 bytes
    Bytes* b = pyl_new_bytes(vm, sb.p, sb.len);
    sb.free_buf(vm);
    return v_ptrv(b);
  }
  return v_ptrv(sb.finish(vm, false));
}
static Value rn_split(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  need_args(vm, nargs, 2, "split");
  RootScope s(vm);  // re / out / 临时项槽统一由作用域回收
  Regex* re = (Regex*)v_ptr(s.keep(re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, kw, 3))));
  subj_check_mix(vm, re, ARG(1));
  Value subj = ARG(1);
  SubjV sv = subj_view(vm, subj, "subject");
  // maxsplit 在位置 2（模块级 pattern, string, maxsplit, flags；方法形 self, string, maxsplit）。
  // 原先从 ARG(3) 读（那是 flags）、又把 ARG(2) 的 maxsplit 当 flags（2026-11-26，中低危清单）
  int64_t maxsplit = opt_int(vm, args_base, nargs, kw, 2, "maxsplit");
  List* out = pyl_new_list(vm);
  s.keep(v_ptrv(out));
  RootScope::Slot pin_it = s.slot(VAL_NONE);
  uint32_t last = 0, nsplits = 0;
  re_iter_all(vm, re, sv, [&](const int32_t* caps, uint32_t ng) -> bool {
    // 0 = 不限；负数 = 零次（CPython 3.12 同：re.split(p, s, -1) 不切、re.sub(p, r, s, -1) 不换）。
    // 已达上限：余下主串是循环后的 tail——停止扫描
    if (maxsplit < 0 || (maxsplit > 0 && nsplits >= (uint64_t)maxsplit)) return false;
    Value piece = subj_slice(vm, subj, (int32_t)last, caps[0]);
    s.set(pin_it, piece);
    list_push(vm, out, piece);
    for (uint32_t g = 1; g <= ng; g++) {
      int32_t a = caps[2 * g];
      Value gp = a < 0 ? subj_empty(vm, sv.is_b)
                       : subj_slice(vm, subj, a, caps[2 * g + 1]);
      s.set(pin_it, gp);
      list_push(vm, out, gp);
    }
    nsplits++;
    last = caps[1] >= caps[0] ? (uint32_t)caps[1] : (uint32_t)caps[0];
    return maxsplit <= 0 || nsplits < (uint64_t)maxsplit;  // 够数即停
  });
  Value tail = subj_slice(vm, subj, (int32_t)last, (int32_t)sv.n);
  s.set(pin_it, tail);
  list_push(vm, out, tail);
  return v_ptrv(out);
}
static Value rn_escape(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs < 1 || !((v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR) ||
                     v_is_byteslike(ARG(0))))
    pyl_error(vm, EXC_TYPE, "re.escape expects str or bytes");
  SubjV sv = subj_view(vm, ARG(0), "escape");
  StrBuf sb;
  sb.init();
  pyl_sb_register(vm, &sb);  // P2（2026-11-23）：put 的 OOM/用户异常窗——longjmp 出口兜底
  for (uint32_t i = 0; i < sv.n; i++) {
    unsigned char c = (unsigned char)sv.p[i];
    if (isalnum(c) || c == '_' || (!sv.is_b && c >= 0x80)) sb.putc1(vm, (char)c);
    else { sb.putc1(vm, '\\'); sb.putc1(vm, (char)c); }
  }
  if (sv.is_b) {
    Bytes* b = pyl_new_bytes(vm, sb.p, sb.len);
    sb.free_buf(vm);
    pyl_sb_unregister(vm, &sb);  // bytes 分支提前 return——先摘登记
    return v_ptrv(b);
  }
  Value _sb_r = v_ptrv(sb.finish(vm, false));
  pyl_sb_unregister(vm, &sb);
  return _sb_r;
}

// ---- Pattern 方法（MSELF = Regex；ARG(0)=self 与模块级 pattern 形位对齐）----
static Value rm_match(VM& vm, uint32_t args_base, int nargs, Dict*) {
  need_args(vm, nargs, 2, "match");  // 含 self（ARG(0)），ARG(1) 为 subject（第二轮审核 Reg-9）
  Regex* re = as_regex(vm, MSELF);
  subj_check_mix(vm, re, ARG(1));
  return re_do_match(vm, re, ARG(1), 0);
}
static Value rm_search(VM& vm, uint32_t args_base, int nargs, Dict*) {
  need_args(vm, nargs, 2, "search");
  Regex* re = as_regex(vm, MSELF);
  subj_check_mix(vm, re, ARG(1));
  return re_do_match(vm, re, ARG(1), 1);
}
static Value rm_fullmatch(VM& vm, uint32_t args_base, int nargs, Dict*) {
  need_args(vm, nargs, 2, "fullmatch");
  Regex* re = as_regex(vm, MSELF);
  subj_check_mix(vm, re, ARG(1));
  return re_do_match(vm, re, ARG(1), 2);
}
static Value rm_findall(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  return rn_findall(vm, args_base, nargs, kw);
}
static Value rm_finditer(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  return rn_finditer(vm, args_base, nargs, kw);
}
static Value rm_sub(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  return rn_sub(vm, args_base, nargs, kw);
}
static Value rm_split(VM& vm, uint32_t args_base, int nargs, Dict* kw) {
  return rn_split(vm, args_base, nargs, kw);
}
// Pattern.groupindex() → {名: 组号}（方法形——CPython 为属性，见语言规范 §9a）
// Pattern.pattern（方法形——CPython 为属性；返回原 str|bytes，v0.11）
static Value rm_pattern(VM& vm, uint32_t args_base, int nargs, Dict*) {
  (void)nargs;
  return as_regex(vm, MSELF)->pattern;
}
static Value rm_groupindex(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Regex* re = as_regex(vm, MSELF);
  const RegexProg* prog = (const RegexProg*)re->prog;
  Dict* d = pyl_new_dict(vm);
  for (auto& np : prog->names) {
    Str* name = pyl_str_new(vm, np.first.data(), (uint32_t)np.first.size(), true);
    dict_set_str(vm, d, name, pyl_int(vm, (int64_t)np.second));
  }
  return v_ptrv(d);
}

// ---- Match 方法 ----
static Value mm_group(VM& vm, uint32_t args_base, int nargs, Dict*) {
  ReMatch* m = as_match(vm, MSELF);
  if (nargs <= 2) {  // 无索引（=0）或单索引（int/命名）→ 字符串
    uint32_t g = 0;
    if (nargs == 2 && !match_group_index(vm, m, ARG(1), &g)) return VAL_NONE;
    Value gv = match_group_val(vm, m, g);
    return gv == VAL_UNDEF ? VAL_NONE : gv;
  }
  // 多索引 → tuple
  List* t = pyl_new_list(vm);
  for (int i = 1; i < nargs; i++) {
    uint32_t gi;
    if (!match_group_index(vm, m, ARG(i), &gi)) return VAL_NONE;
    Value gs = match_group_val(vm, m, gi);
    Value gv = gs == VAL_UNDEF ? VAL_NONE : gs;
    list_push(vm, t, gv);
  }
  return v_ptrv(pyl_new_tuple(vm, t->items, t->size));
}
static Value mm_groupdict(VM& vm, uint32_t args_base, int nargs, Dict*) {
  ReMatch* m = as_match(vm, MSELF);
  const RegexProg* prog = (const RegexProg*)m->re->prog;
  Dict* d = pyl_new_dict(vm);
  for (auto& np : prog->names) {
    Str* name = pyl_str_new(vm, np.first.data(), (uint32_t)np.first.size(), true);
    Value gs = match_group_val(vm, m, np.second);
    dict_set_str(vm, d, name, gs == VAL_UNDEF ? VAL_NONE : gs);
  }
  return v_ptrv(d);
}
static Value mm_groups(VM& vm, uint32_t args_base, int nargs, Dict*) {
  ReMatch* m = as_match(vm, MSELF);
  List* t = pyl_new_list(vm);
  for (uint32_t g = 1; g <= m->ngrp; g++) {
    Value gs = match_group_val(vm, m, g);
    list_push(vm, t, gs == VAL_UNDEF ? VAL_NONE : gs);
  }
  return v_ptrv(pyl_new_tuple(vm, t->items, t->size));
}
static int64_t opt_group_idx(VM& vm, uint32_t args_base, int nargs) {
  int64_t g = 0;
  if (nargs >= 2 && !v_as_int64(vm, ARG(1), &g)) g = 0;
  return g;
}
static Value mm_start(VM& vm, uint32_t args_base, int nargs, Dict*) {
  ReMatch* m = as_match(vm, MSELF);
  int64_t g = opt_group_idx(vm, args_base, nargs);
  if (g < 0 || (uint32_t)g > m->ngrp) pyl_error(vm, EXC_INDEX, "no such group");
  return pyl_int(vm, m->spans[2 * (uint32_t)g]);
}
static Value mm_end(VM& vm, uint32_t args_base, int nargs, Dict*) {
  ReMatch* m = as_match(vm, MSELF);
  int64_t g = opt_group_idx(vm, args_base, nargs);
  if (g < 0 || (uint32_t)g > m->ngrp) pyl_error(vm, EXC_INDEX, "no such group");
  return pyl_int(vm, m->spans[2 * (uint32_t)g + 1]);
}
static Value mm_span(VM& vm, uint32_t args_base, int nargs, Dict*) {
  ReMatch* m = as_match(vm, MSELF);
  int64_t g = opt_group_idx(vm, args_base, nargs);
  if (g < 0 || (uint32_t)g > m->ngrp) pyl_error(vm, EXC_INDEX, "no such group");
  Value kv[2] = {pyl_int(vm, m->spans[2 * (uint32_t)g]), pyl_int(vm, m->spans[2 * (uint32_t)g + 1])};
  return v_ptrv(pyl_new_tuple(vm, kv, 2));
}

static void re_mod_fn(VM& vm, Module* m, const char* name, NativeFn fn) {
  pyl_reg_native(vm, m->globals, name, fn);
}
static void re_method(VM& vm, PrimKind k, const char* name, NativeFn fn) {
  reg_method(vm, k, name, fn);  // 唯一实身（methods.cpp）
}

}  // namespace

// GC 回收 T_REGEX 时释放 C++ 编译产物（gc.cpp 经此导出，类型不外泄）
void re_free_prog(void* prog) { delete (RegexProg*)prog; }

// 编译 + 失败抛 re.error（供模块函数与 re_arg_pattern 复用；非 static 供内部前向引用）
// v0.11：pat 为 str|bytes（bytes 模式错误消息不带原文——repr 拼接略）
Value re_compile_wrapped(VM& vm, Value pat, uint32_t flags) {
  SubjV pv = subj_view(vm, pat, "pattern");
  RParser parser(pv.p, pv.n, flags);
  RNode ast;
  // 解析失败 / 发射越界的统一报错口（公共实身 pyl_throw_module_exc；bytes 模式
  // 错误消息不带原文——回落消息恒不带 pattern 上下文，故 exc_msg 显式分传）
  auto throw_re_error = [&](const std::string& msg) {
    std::string m = msg;
    if (!pv.is_b) m += " in pattern: " + std::string(pv.p, pv.n);
    pyl_throw_module_exc(vm, "_re", "error", "invalid regex: %s", msg.c_str(), m.c_str());
  };
  if (!parser.parse(ast)) throw_re_error(parser.err);
  // OOM 泄漏重排（2026-11-23）：原顺序先 new RegexProg 再 gc_alloc——gc_alloc 失败
  // 的 MemoryError longjmp 会跳过 delete（prog 永久泄漏）。先建 GC 宿主（挂根），
  // C++ 编译产物后建即挂入，无跨分配窗。
  Regex* re = (Regex*)gc_alloc(vm, T_REGEX, sizeof(Regex));
  re->pattern = VAL_NONE;  // 先清字段（trav 安全）
  re->prog = nullptr;  // 同上（2026-11-26，审核报告高危 32）：下面 Rooted 的 gc_pin 可触发栈扩容分配而
                       // 抛错，re->prog 留着垃圾——sweep 时 delete 野指针
  Rooted<Regex*> rre(vm, re);
  RegexProg* prog = new RegexProg();
  prog->flags = parser.cur_flags;  // 含内联全局标志
  prog->ngroups = parser.ngroups;
  prog->names = parser.names;
  REmitter em(*prog);
  em.node(ast);
  em.emit(R_MATCH);
  if (!em.ok) {  // 发射总量越界（RE_PROG_MAX）：半成品 prog 先释放再报（裸 new 无根）
    delete prog;
    throw_re_error(em.err);
  }
  re_compute_info(*prog, ast);  // search 的候选起点跳跃信息（批次5A-A3）
  re->pattern = pat;
  re->flags = flags;
  re->prog = prog;
  return v_ptrv(re);
}

void rt_register_re(VM& vm) {
  // 建并注册（native_register_module 唯一实身；注册进 vm.modules 即生根）
  Module* m = (Module*)v_ptr(native_register_module(vm, "_re"));

  // re.error（继承 Exception；编译错误抛其实例）
  {
    Value cc;
    if (dict_get_str(vm, vm.builtins, pyl_str_c(vm, "__create_class__"), &cc) &&
        vm.exc_types[EXC_EXCEPTION]) {
      // 传不钉（2026-11-25）：三个实参到 pyl_call 入口复制入栈之间只有分配——不是
      // GC 点，无需挂根（原"参数位构造窗"的三个 pin 退役；zlib_mod 同型已清）
      Value args[3] = {v_ptrv(pyl_str_c(vm, "error")),
                       v_ptrv(pyl_new_tuple(vm, (Value[]){v_ptrv(vm.exc_types[EXC_EXCEPTION])}, 1)),
                       v_ptrv(pyl_new_dict(vm))};
      Value cls = pyl_call(vm, cc, args, 3);
      dict_set_str(vm, m->globals, pyl_str_c(vm, "error"), cls);
    }
  }

  // 模块名 _re（单下划线=原生内核）：只挂编译、转义与 error 类；模块级
  // match/search/sub/… 在 stdlib/re.pyl 前端（经编译缓存转发到 Pattern 方法，CPython re.py 同型）。
  // rn_match 等"pattern 可为 str|bytes"的模块形实现保留——rm_* 方法经它们复用。
  re_mod_fn(vm, m, "compile", rn_compile);
  re_mod_fn(vm, m, "escape", rn_escape);
  dict_set_str(vm, m->globals, pyl_str_c(vm, "I"), pyl_int(vm, RE_I));
  dict_set_str(vm, m->globals, pyl_str_c(vm, "IGNORECASE"), pyl_int(vm, RE_I));
  dict_set_str(vm, m->globals, pyl_str_c(vm, "S"), pyl_int(vm, RE_S));
  dict_set_str(vm, m->globals, pyl_str_c(vm, "DOTALL"), pyl_int(vm, RE_S));
  dict_set_str(vm, m->globals, pyl_str_c(vm, "M"), pyl_int(vm, RE_M));
  dict_set_str(vm, m->globals, pyl_str_c(vm, "MULTILINE"), pyl_int(vm, RE_M));

  re_method(vm, PK_REGEX, "match", rm_match);
  re_method(vm, PK_REGEX, "search", rm_search);
  re_method(vm, PK_REGEX, "fullmatch", rm_fullmatch);
  re_method(vm, PK_REGEX, "findall", rm_findall);
  re_method(vm, PK_REGEX, "finditer", rm_finditer);
  re_method(vm, PK_REGEX, "sub", rm_sub);
  re_method(vm, PK_REGEX, "split", rm_split);
  re_method(vm, PK_REGEX, "pattern", rm_pattern);      // v0.11（方法形，同 groupindex）
  re_method(vm, PK_REGEX, "groupindex", rm_groupindex);
  re_method(vm, PK_REMATCH, "group", mm_group);
  re_method(vm, PK_REMATCH, "groupdict", mm_groupdict);
  re_method(vm, PK_REMATCH, "groups", mm_groups);
  re_method(vm, PK_REMATCH, "start", mm_start);
  re_method(vm, PK_REMATCH, "end", mm_end);
  re_method(vm, PK_REMATCH, "span", mm_span);
}

}  // namespace pyl

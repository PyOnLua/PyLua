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
  explicit RNode(K kk) : k(kk) {}  // notneedpin
};

struct RegexProg {
  std::vector<uint8_t> code_op;
  std::vector<uint32_t> code_x, code_y;
  std::vector<Bitmap> classes;
  std::vector<RegexProg> subs;          // 前后顾子程序（共享组编号空间与 caps）
  std::vector<std::pair<std::string, uint32_t>> names;  // 命名组 名→组号
  uint32_t ngroups = 0;
  uint32_t flags = 0;
};

enum ROp : uint8_t {
  R_CHAR, R_CLASS, R_ANY, R_SPLIT, R_JMP, R_SAVE,
  R_BOL, R_EOL, R_BOI, R_EOI, R_WB, R_NWB,
  R_BACKREF, R_LOOK, R_ANYALL, R_MATCH, R_COND,  // R_COND(v0.7)：条件组 x=组号 y=no 起点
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
  void fold_char_node(RNode& nd) {  // notneedpin
    if (!(cur_flags & RE_I)) return;
    Bitmap bm{};
    bm_add(bm, (uint8_t)nd.a);
    bm_add(bm, (uint8_t)tolower((unsigned char)nd.a));
    bm_add(bm, (uint8_t)toupper((unsigned char)nd.a));
    nd.k = RNode::CLASS;
    nd.bm = bm;
  }

  bool fail(const std::string& m) {  // notneedpin
    if (ok) { err = m; ok = false; }
    return false;
  }
  bool fail(const char* m) { return fail(std::string(m)); }  // notneedpin

  int peekc(int off = 0) { return pos + off < n ? (unsigned char)p[pos + off] : -1; }  // notneedpin
  bool eat(char c) { if (peekc() == c) { pos++; return true; } return false; }  // notneedpin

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
    while (eat('|')) {
      RNode b(RNode::SEQ);
      if (!seq(b)) return false;
      alt_n.kids.push_back(std::move(b));
    }
    out_seq = std::move(alt_n);
    return true;
  }

  bool seq(RNode& out_seq) {
    while (ok) {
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

  bool parse_counts(uint32_t* mn, uint32_t* mx) {  // notneedpin
    uint32_t a = 0, b = 0;
    bool has = false;
    while (peekc() >= '0' && peekc() <= '9') {
      a = a * 10 + (uint32_t)(p[pos++] - '0');
      has = true;
      if (a > 100000) return fail("repetition count too large");
    }
    if (!has) return fail("invalid repeat count");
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
    if (*mx != 0xFFFFFFFFu && *mx < *mn) return fail("min repeat greater than max repeat");
    *mn = a;
    return true;
  }

  bool parse_atom(RNode& out) {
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

  // notneedpin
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

  bool parse_escape(RNode& out, bool in_class) {  // notneedpin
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

  static int hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  }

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

  // notneedpin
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
  explicit REmitter(RegexProg& p) : prog(p) {}  // notneedpin
  uint32_t emit(ROp op, uint32_t x = 0, uint32_t y = 0) {  // notneedpin
    prog.code_op.push_back((uint8_t)op);
    prog.code_x.push_back(x);
    prog.code_y.push_back(y);
    return (uint32_t)prog.code_op.size() - 1;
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
        for (auto& k : nd.kids) node(k);
        return;
      case RNode::ALT: {  // 链式：b1 / SPLIT(b2,next) / b2 …
        for (size_t i = 0; i + 1 < nd.kids.size(); i++) {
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
        for (uint32_t j : pending_jmps) prog.code_x[j] = end;
        pending_jmps.clear();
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
      case RNode::GROUP:
        emit(R_SAVE, nd.a * 2);
        node(nd.kids[0]);
        emit(R_SAVE, nd.a * 2 + 1);
        return;
      case RNode::REPEAT: {
        const RNode& child = nd.kids[0];
        for (uint32_t i = 0; i < nd.mn; i++) node(child);
        if (nd.mx == 0xFFFFFFFFu) {  // 星形循环
          uint32_t sp = emit(R_SPLIT);
          uint32_t body = (uint32_t)prog.code_op.size();
          node(child);
          emit(R_JMP, sp);
          uint32_t outp = (uint32_t)prog.code_op.size();
          if (nd.lazy) { prog.code_x[sp] = outp; prog.code_y[sp] = body; }
          else { prog.code_x[sp] = body; prog.code_y[sp] = outp; }
        } else {  // 可选份链
          for (uint32_t i = nd.mn; i < nd.mx; i++) {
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

// ---------------- 执行器 ----------------
// 递归回溯；抛错需要 VM——经线程局部槽保存（嵌套 re 调用保存/恢复）。
// thread_local：一线程一 VM 多 universe 并发 regex 时错误各归各 VM（2026-11-23 审计：
// 进程级 static 曾使深层回溯超限的 pyl_error 可能打到别的线程的 VM）
static VM*& re_vm_slot() { static thread_local VM* v = nullptr; return v; }
struct ReVmGuard {
  VM* saved;
  explicit ReVmGuard(VM& vm) : saved(re_vm_slot()) { re_vm_slot() = &vm; }  // notneedpin
  ~ReVmGuard() { re_vm_slot() = saved; }  // notneedpin
};

struct RexCtx {
  const uint8_t* s;
  uint32_t n;
  const RegexProg* prog;
  int32_t* caps;
  uint64_t steps = 0;
  uint32_t depth = 0;
};

static bool rex_word(uint8_t c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static bool rex_exec(RexCtx& c, uint32_t pc, uint32_t sp) {
  if (++c.steps > RE_STEP_LIMIT || ++c.depth > RE_DEPTH_LIMIT) {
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
        if (a < 0) { c.depth--; return false; }  // 组未参与：失败（CPython 语义）
        uint32_t len = (uint32_t)(b - a);
        if (sp + len > c.n || (len > 0 && memcmp(c.s + sp, c.s + a, len) != 0)) {
          c.depth--;
          return false;
        }
        pc++; sp += len;
        continue;
      }
      case R_LOOK: {
        // 前后顾：子程序独立执行；正向前顾成功的组捕获保留，失败/负向回滚（CPython 语义）
        const RegexProg& sub = c.prog->subs[prog.code_x[pc]];
        bool neg = prog.code_y[pc] & 1, behind = prog.code_y[pc] & 2;
        uint32_t ncap = 2 * (c.prog->ngroups + 1);
        int32_t snap[512];
        for (uint32_t i = 0; i < ncap && i < 512; i++) snap[i] = c.caps[i];
        bool m = false;
        RexCtx sc = c;  // 共享 caps/subject；步数预算累计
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
            if (rex_exec(sc, 0, st) && sc.caps[1] == (int32_t)sp) {
              m = true;
              c.steps = sc.steps;
            } else {
              for (uint32_t i = 0; i < ncap && i < 512; i++) c.caps[i] = snap2[i];
              // sc.caps 与 c.caps 同一数组：恢复即同步
            }
          }
        }
        if (!m || neg)
          for (uint32_t i = 0; i < ncap && i < 512; i++) c.caps[i] = snap[i];
        if (m != neg) { pc++; continue; }  // 前顾结果符合预期 → 零宽通过
        c.depth--;
        return false;
      }
      case R_SPLIT:
        if (rex_exec(c, prog.code_x[pc], sp)) { c.depth--; return true; }
        pc = prog.code_y[pc];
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
      case R_MATCH:
        c.caps[1] = (int32_t)sp;
        c.depth--;
        return true;
    }
  }
}

// ---- str|bytes 统一视图（v0.11：re 收 bytes pattern/subject；引擎本按字节匹配）----
struct SubjV { const char* p; uint32_t n; bool is_b; };

// ---------------- 匹配驱动 ----------------
// search：自 start 逐起点；首指令 BOI（^ 无 M）时仅起点 0 可能成功
//（v0.11：入参 str|bytes 视图——引擎本按字节匹配）
static bool re_search_from(VM& vm, const RegexProg& prog, const SubjV& s, uint32_t start, int32_t* caps) {
  ReVmGuard g(vm);
  bool anchored = !prog.code_op.empty() && prog.code_op[0] == R_BOI;
  RexCtx ctx;
  ctx.s = (const uint8_t*)s.p;
  ctx.n = s.n;
  ctx.prog = &prog;
  ctx.caps = caps;
  for (uint32_t pos = start; pos <= s.n; pos++) {
    for (uint32_t i = 0; i < 2 * (prog.ngroups + 1); i++) caps[i] = -1;
    caps[0] = (int32_t)pos;
    ctx.steps = 0;
    ctx.depth = 0;
    if (rex_exec(ctx, 0, pos)) return true;
    if (anchored) return false;
  }
  return false;
}

// ---- str|bytes 统一辅助（SubjV 定义见匹配驱动段；v0.11）----
static SubjV subj_view(VM& vm, Value v, const char* who) {
  if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
    Str* s = (Str*)v_ptr(v);
    return {s->data, s->len, false};
  }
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
  if (v_is_byteslike(subj))
    return v_ptrv(pyl_new_bytes(vm, (const char*)v_bl_data(subj) + a,
                                (uint32_t)(b - a)));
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
  if (mode == 0 || mode == 2) {
    ReVmGuard g(vm);
    RexCtx ctx;
    ctx.s = (const uint8_t*)sv.p;
    ctx.n = sv.n;
    ctx.prog = prog;
    ctx.caps = caps.data();
    for (uint32_t i = 0; i < caps.size(); i++) caps[i] = -1;
    caps[0] = 0;
    if (rex_exec(ctx, 0, 0))
      ok = (mode == 2) ? ((uint32_t)caps[1] == sv.n) : true;
  } else {
    ok = re_search_from(vm, *prog, sv, 0, caps.data());
  }
  if (!ok) return VAL_NONE;
  return make_match(vm, re, subj, caps.data());
}

// 全部匹配迭代（findall/finditer/sub/split 共用）；空匹配推进 +1（CPython 语义）
static void re_iter_all(VM& vm, Regex* re, const SubjV& sv,
                        const std::function<void(const int32_t*, uint32_t)>& fn) {
  const RegexProg* prog = (const RegexProg*)re->prog;
  std::vector<int32_t> caps(2 * (prog->ngroups + 1));
  uint32_t pos = 0;
  while (pos <= sv.n) {
    if (!re_search_from(vm, *prog, sv, pos, caps.data())) break;
    uint32_t m0 = (uint32_t)caps[0];
    uint32_t m1 = caps[1] >= (int32_t)m0 ? (uint32_t)caps[1] : m0;
    fn(caps.data(), prog->ngroups);
    pos = (m1 == m0) ? m1 + 1 : m1;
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
  if (!v_as_int64(vm, v, &g) || g < 0 || (uint32_t)g > m->ngrp)
    pyl_error(vm, EXC_INDEX, "no such group");
  *out = (uint32_t)g;
  return true;
}

// ---------------- re 模块 natives ----------------
#define ARG(i) (vm.co->stack[args_base + (i)])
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

// 构造窗修复（2026-11-23）：pattern 为 str/bytes 时现场编译的 fresh Regex
// 仅存 C++ 局部（Value 即弃）——findall/split 全循环 / make_match 首分配 /
// sub 回调链的 emergency GC 可回收（gc_free_regex 会 delete prog → re_iter_all
// 捕获的 prog 悬垂）。*pin_out 非零时调用方用毕须 gc_unpin；已编译对象实参
// 本经栈根保活（pin_out=0）。
static Regex* re_arg_pattern(VM& vm, Value v, uint32_t flags, uint32_t* pin_out) {
  if (v_is_ptr(v) && v_ptr(v)->tt == T_REGEX) { *pin_out = 0; return (Regex*)v_ptr(v); }
  if ((v_is_ptr(v) && v_ptr(v)->tt == T_STR) || v_is_byteslike(v)) {  // v0.11
    Value r = re_compile_wrapped(vm, v, flags);
    *pin_out = gc_pin(vm, r);
    return (Regex*)v_ptr(r);
  }
  pyl_error(vm, EXC_TYPE, "re pattern must be str, bytes or compiled pattern");
}
static uint32_t opt_flags(VM& vm, uint32_t args_base, int nargs, int idx) {
  int64_t f = 0;
  if (nargs > idx && v_as_int64(vm, vm.co->stack[args_base + idx], &f)) return (uint32_t)f;
  return 0;
}

// ---- 模块级（pattern 实参可为 str/bytes 或已编译对象；v0.11）----
static Value rn_compile(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs < 1 || !((v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR) ||
                     v_is_byteslike(ARG(0))))
    pyl_error(vm, EXC_TYPE, "re.compile(pattern, flags=0) expects str or bytes");
  return re_compile_wrapped(vm, ARG(0), opt_flags(vm, args_base, nargs, 1));
}
static Value rn_match(VM& vm, uint32_t args_base, int nargs, Dict*) {
  uint32_t pin_re;
  Regex* re = re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, 2), &pin_re);
  subj_check_mix(vm, re, ARG(1));
  Value r = re_do_match(vm, re, ARG(1), 0);
  if (pin_re) gc_unpin(vm, pin_re);
  return r;
}
static Value rn_search(VM& vm, uint32_t args_base, int nargs, Dict*) {
  uint32_t pin_re;
  Regex* re = re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, 2), &pin_re);
  subj_check_mix(vm, re, ARG(1));
  Value r = re_do_match(vm, re, ARG(1), 1);
  if (pin_re) gc_unpin(vm, pin_re);
  return r;
}
static Value rn_fullmatch(VM& vm, uint32_t args_base, int nargs, Dict*) {
  uint32_t pin_re;
  Regex* re = re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, 2), &pin_re);
  subj_check_mix(vm, re, ARG(1));
  Value r = re_do_match(vm, re, ARG(1), 2);
  if (pin_re) gc_unpin(vm, pin_re);
  return r;
}
static Value rn_findall(VM& vm, uint32_t args_base, int nargs, Dict*) {
  uint32_t pin_re;
  Regex* re = re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, 2), &pin_re);
  subj_check_mix(vm, re, ARG(1));
  Value subj = ARG(1);
  SubjV sv = subj_view(vm, subj, "subject");
  List* out = pyl_new_list(vm);
  uint32_t pin_out = gc_pin(vm, v_ptrv(out));
  uint32_t pin_it = gc_pin(vm, VAL_NONE);
  re_iter_all(vm, re, sv, [&](const int32_t* caps, uint32_t ng) {
    Value item;
    if (ng == 0) {
      item = subj_slice(vm, subj, caps[0], caps[1]);
    } else if (ng == 1) {
      int32_t a = caps[2], b = caps[3];
      item = a < 0 ? subj_empty(vm, sv.is_b) : subj_slice(vm, subj, a, b);
    } else {
      List* t = pyl_new_list(vm);
      vm.co->stack[pin_it] = v_ptrv(t);
      for (uint32_t g = 1; g <= ng; g++) {
        int32_t a = caps[2 * g];
        Value gs = a < 0 ? subj_empty(vm, sv.is_b)
                         : subj_slice(vm, subj, a, caps[2 * g + 1]);
        list_push(vm, t, gs);
        vm.co->stack[pin_it] = v_ptrv(t);
      }
      item = v_ptrv(pyl_new_tuple(vm, t->items, t->size));
    }
    vm.co->stack[pin_it] = item;  // push 前临时根
    list_push(vm, out, item);
  });
  gc_unpin(vm, pin_it);
  gc_unpin(vm, pin_out);
  if (pin_re) gc_unpin(vm, pin_re);
  return v_ptrv(out);
}
static Value rn_finditer(VM& vm, uint32_t args_base, int nargs, Dict*) {
  uint32_t pin_re;
  Regex* re = re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, 2), &pin_re);
  subj_check_mix(vm, re, ARG(1));
  Value subj = ARG(1);
  SubjV sv = subj_view(vm, subj, "subject");
  List* out = pyl_new_list(vm);
  uint32_t pin_out = gc_pin(vm, v_ptrv(out));
  uint32_t pin_m = gc_pin(vm, VAL_NONE);
  re_iter_all(vm, re, sv, [&](const int32_t* caps, uint32_t) {
    Value m = make_match(vm, re, subj, caps);
    vm.co->stack[pin_m] = m;
    list_push(vm, out, m);
  });
  gc_unpin(vm, pin_m);
  gc_unpin(vm, pin_out);
  if (pin_re) gc_unpin(vm, pin_re);
  return v_ptrv(out);
}
// sub(pattern, repl, string, count=0)：repl 为 str|bytes（\0..\9 \\）或 callable(Match)
// v0.11：bytes pattern → repl/结果均 bytes（与 subject 同型；StrBuf 按字节累积天然通用）
static Value rn_sub(VM& vm, uint32_t args_base, int nargs, Dict*) {
  uint32_t pin_re;
  Regex* re = re_arg_pattern(vm, ARG(0), 0, &pin_re);
  Value repl = ARG(1);
  bool fn_repl = !((v_is_ptr(repl) && v_ptr(repl)->tt == T_STR) || v_is_byteslike(repl));
  subj_check_mix(vm, re, ARG(2));
  if (!fn_repl) subj_check_mix(vm, re, repl);  // 字面 repl 须与 pattern 同型
  Value subj = ARG(2);
  SubjV sv = subj_view(vm, subj, "subject");
  SubjV rv = fn_repl ? SubjV{nullptr, 0, sv.is_b} : subj_view(vm, repl, "repl");
  int64_t count = 0;
  if (nargs >= 4 && !v_as_int64(vm, ARG(3), &count)) count = 0;
  StrBuf sb;
  sb.init();
  pyl_sb_register(vm, &sb);  // P2（2026-11-23）：put 的 OOM/用户异常窗——longjmp 出口兜底
  uint32_t last = 0, done = 0;
  uint32_t pin_s = gc_pin(vm, subj);
  uint32_t pin_m = gc_pin(vm, VAL_NONE);
  re_iter_all(vm, re, sv, [&](const int32_t* caps, uint32_t ng) {
    if (count > 0 && done >= (uint32_t)count) return;
    sb.put(vm, sv.p + last, (uint32_t)caps[0] - last);
    Value m = make_match(vm, re, subj, caps);
    vm.co->stack[pin_m] = m;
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
  });
  if (sv.n > last) sb.put(vm, sv.p + last, sv.n - last);
  gc_unpin(vm, pin_m);
  gc_unpin(vm, pin_s);
  if (sv.is_b) {  // bytes 模式：缓冲直转 bytes
    Bytes* b = pyl_new_bytes(vm, sb.p, sb.len);
    sb.free_buf(vm);
    pyl_sb_unregister(vm, &sb);  // bytes 分支提前 return——先摘登记防死栈帧滞留活动链
    if (pin_re) gc_unpin(vm, pin_re);
    return v_ptrv(b);
  }
  Value _sb_r = v_ptrv(sb.finish(vm, false));
  pyl_sb_unregister(vm, &sb);
  if (pin_re) gc_unpin(vm, pin_re);
  return _sb_r;
}
static Value rn_split(VM& vm, uint32_t args_base, int nargs, Dict*) {
  uint32_t pin_re;
  Regex* re = re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, 2), &pin_re);
  subj_check_mix(vm, re, ARG(1));
  Value subj = ARG(1);
  SubjV sv = subj_view(vm, subj, "subject");
  int64_t maxsplit = 0;
  if (nargs >= 4 && !v_as_int64(vm, ARG(3), &maxsplit)) maxsplit = 0;
  List* out = pyl_new_list(vm);
  uint32_t pin_out = gc_pin(vm, v_ptrv(out));
  uint32_t pin_it = gc_pin(vm, VAL_NONE);
  uint32_t last = 0, nsplits = 0;
  bool stop = false;
  re_iter_all(vm, re, sv, [&](const int32_t* caps, uint32_t ng) {
    if (stop) return;
    if (maxsplit > 0 && nsplits >= (uint32_t)maxsplit) { stop = true; return; }
    Value piece = subj_slice(vm, subj, (int32_t)last, caps[0]);
    vm.co->stack[pin_it] = piece;
    list_push(vm, out, piece);
    for (uint32_t g = 1; g <= ng; g++) {
      int32_t a = caps[2 * g];
      Value gp = a < 0 ? subj_empty(vm, sv.is_b)
                       : subj_slice(vm, subj, a, caps[2 * g + 1]);
      vm.co->stack[pin_it] = gp;
      list_push(vm, out, gp);
    }
    nsplits++;
    last = caps[1] >= caps[0] ? (uint32_t)caps[1] : (uint32_t)caps[0];
  });
  Value tail = subj_slice(vm, subj, (int32_t)last, (int32_t)sv.n);
  vm.co->stack[pin_it] = tail;
  list_push(vm, out, tail);
  gc_unpin(vm, pin_it);
  gc_unpin(vm, pin_out);
  if (pin_re) gc_unpin(vm, pin_re);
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
  Regex* re = as_regex(vm, MSELF);
  subj_check_mix(vm, re, ARG(1));
  return re_do_match(vm, re, ARG(1), 0);
}
static Value rm_search(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Regex* re = as_regex(vm, MSELF);
  subj_check_mix(vm, re, ARG(1));
  return re_do_match(vm, re, ARG(1), 1);
}
static Value rm_fullmatch(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Regex* re = as_regex(vm, MSELF);
  subj_check_mix(vm, re, ARG(1));
  return re_do_match(vm, re, ARG(1), 2);
}
static Value rm_findall(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return rn_findall(vm, args_base, nargs, nullptr);
}
static Value rm_finditer(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return rn_finditer(vm, args_base, nargs, nullptr);
}
static Value rm_sub(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return rn_sub(vm, args_base, nargs, nullptr);
}
static Value rm_split(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return rn_split(vm, args_base, nargs, nullptr);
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
  uint32_t pin = gc_pin(vm, v_ptrv(d));
  for (auto& np : prog->names) {
    Str* name = pyl_str_new(vm, np.first.data(), (uint32_t)np.first.size(), true);
    dict_set(vm, d, v_ptrv(name), pyl_int(vm, (int64_t)np.second));
    vm.co->stack[pin] = v_ptrv(d);
  }
  gc_unpin(vm, pin);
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
  uint32_t pin = gc_pin(vm, v_ptrv(t));
  for (int i = 1; i < nargs; i++) {
    uint32_t gi;
    if (!match_group_index(vm, m, ARG(i), &gi)) return VAL_NONE;
    Value gs = match_group_val(vm, m, gi);
    Value gv = gs == VAL_UNDEF ? VAL_NONE : gs;
    list_push(vm, t, gv);
    vm.co->stack[pin] = v_ptrv(t);
  }
  Value r = v_ptrv(pyl_new_tuple(vm, t->items, t->size));
  gc_unpin(vm, pin);
  return r;
}
static Value mm_groupdict(VM& vm, uint32_t args_base, int nargs, Dict*) {
  ReMatch* m = as_match(vm, MSELF);
  const RegexProg* prog = (const RegexProg*)m->re->prog;
  Dict* d = pyl_new_dict(vm);
  uint32_t pin = gc_pin(vm, v_ptrv(d));
  for (auto& np : prog->names) {
    Str* name = pyl_str_new(vm, np.first.data(), (uint32_t)np.first.size(), true);
    Value gs = match_group_val(vm, m, np.second);
    dict_set(vm, d, v_ptrv(name), gs == VAL_UNDEF ? VAL_NONE : gs);
    vm.co->stack[pin] = v_ptrv(d);
  }
  gc_unpin(vm, pin);
  return v_ptrv(d);
}
static Value mm_groups(VM& vm, uint32_t args_base, int nargs, Dict*) {
  ReMatch* m = as_match(vm, MSELF);
  List* t = pyl_new_list(vm);
  uint32_t pin = gc_pin(vm, v_ptrv(t));
  for (uint32_t g = 1; g <= m->ngrp; g++) {
    Value gs = match_group_val(vm, m, g);
    list_push(vm, t, gs == VAL_UNDEF ? VAL_NONE : gs);
    vm.co->stack[pin] = v_ptrv(t);
  }
  Value r = v_ptrv(pyl_new_tuple(vm, t->items, t->size));
  gc_unpin(vm, pin);
  return r;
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
  // B 级（2026-11-23 NTH 收口轮）：构造窗挂根（reg_native 同型）
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  Rooted<Native*> rn(vm, n);
  n->name = nullptr;  // 先清（2026-11-23）：半建窗 emergency traverse 安全
  n->name = pyl_str_c(vm, name);
  n->fn = fn;
  n->user = nullptr;
  dict_set(vm, m->globals, v_ptrv(n->name), v_ptrv(n));
}
static void re_method(VM& vm, PrimKind k, const char* name, NativeFn fn) {
  // B 级（2026-11-23 NTH 收口轮）：构造窗挂根（reg_method 同型）
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  Rooted<Native*> rn(vm, n);
  n->name = nullptr;  // 先清（2026-11-23）：半建窗 emergency traverse 安全
  n->name = pyl_str_c(vm, name);
  n->fn = fn;
  n->user = nullptr;
  dict_set(vm, vm.method_tables[k], v_ptrv(n->name), v_ptrv(n));
}

}  // namespace

// GC 回收 T_REGEX 时释放 C++ 编译产物（gc.cpp 经此导出，类型不外泄）
void re_free_prog(void* prog) { delete (RegexProg*)prog; }  // notneedpin

// 编译 + 失败抛 re.error（供模块函数与 re_arg_pattern 复用；非 static 供内部前向引用）
// v0.11：pat 为 str|bytes（bytes 模式错误消息不带原文——repr 拼接略）
Value re_compile_wrapped(VM& vm, Value pat, uint32_t flags) {
  SubjV pv = subj_view(vm, pat, "pattern");
  RParser parser(pv.p, pv.n, flags);
  RNode ast;
  if (!parser.parse(ast)) {
    Value mv, cls;
    if (dict_get(vm, vm.modules, v_ptrv(pyl_str_c(vm, "re")), &mv) && v_is_ptr(mv) &&
        v_ptr(mv)->tt == T_MODULE &&
        dict_get(vm, ((Module*)v_ptr(mv))->globals, v_ptrv(pyl_str_c(vm, "error")), &cls) &&
        v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE) {
      std::string msg = parser.err;
      if (!pv.is_b) msg += " in pattern: " + std::string(pv.p, pv.n);
      Value args[1] = {v_ptrv(pyl_str_new(vm, msg.data(), (uint32_t)msg.size(), false))};
      Value inst = pyl_call(vm, cls, args, 1);
      pyl_throw(vm, inst);
    }
    pyl_error(vm, EXC_VALUE, "invalid regex: %s", parser.err.c_str());
  }
  // OOM 泄漏重排（2026-11-23）：原顺序先 new RegexProg 再 gc_alloc——gc_alloc 失败
  // 的 MemoryError longjmp 会跳过 delete（prog 永久泄漏）。先建 GC 宿主（挂根），
  // C++ 编译产物后建即挂入，无跨分配窗。
  Regex* re = (Regex*)gc_alloc(vm, T_REGEX, sizeof(Regex));
  re->pattern = VAL_NONE;  // 先清字段（trav 安全）
  Rooted<Regex*> rre(vm, re);
  RegexProg* prog = new RegexProg();
  prog->flags = parser.cur_flags;  // 含内联全局标志
  prog->ngroups = parser.ngroups;
  prog->names = parser.names;
  REmitter em(*prog);
  em.node(ast);
  em.emit(R_MATCH);
  re->pattern = pat;
  re->flags = flags;
  re->prog = prog;
  return v_ptrv(re);
}

void rt_register_re(VM& vm) {
  // B 级（2026-11-23 NTH 收口轮同型，本轮补齐）：构造窗挂根 + 先清字段
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  m->name = nullptr;
  m->globals = nullptr;
  Rooted<Module*> rm(vm, m);
  m->name = pyl_str_c(vm, "re");
  m->globals = pyl_new_dict(vm);
  dict_set(vm, m->globals, v_ptrv(pyl_str_c(vm, "__name__")), v_ptrv(m->name));
  dict_set(vm, vm.modules, v_ptrv(m->name), v_ptrv(m));

  // re.error（继承 Exception；编译错误抛其实例）
  {
    Value cc;
    if (dict_get(vm, vm.builtins, v_ptrv(pyl_str_c(vm, "__create_class__")), &cc) &&
        vm.exc_types[EXC_EXCEPTION]) {
      // 参数位构造窗（2026-11-23）：嵌套构造先求值产物无根——先建先钉
      Value ename = v_ptrv(pyl_str_c(vm, "error"));
      uint32_t pn = gc_pin(vm, ename);
      Value bt = v_ptrv(pyl_new_tuple(vm, (Value[]){v_ptrv(vm.exc_types[EXC_EXCEPTION])}, 1));
      uint32_t pb = gc_pin(vm, bt);
      Value dv = v_ptrv(pyl_new_dict(vm));
      uint32_t pd = gc_pin(vm, dv);
      Value args[3] = {ename, bt, dv};
      Value cls = pyl_call(vm, cc, args, 3);
      gc_unpin(vm, pd);
      gc_unpin(vm, pb);
      gc_unpin(vm, pn);
      dict_set(vm, m->globals, v_ptrv(pyl_str_c(vm, "error")), cls);
    }
  }

  re_mod_fn(vm, m, "compile", rn_compile);
  re_mod_fn(vm, m, "match", rn_match);
  re_mod_fn(vm, m, "search", rn_search);
  re_mod_fn(vm, m, "fullmatch", rn_fullmatch);
  re_mod_fn(vm, m, "findall", rn_findall);
  re_mod_fn(vm, m, "finditer", rn_finditer);
  re_mod_fn(vm, m, "sub", rn_sub);
  re_mod_fn(vm, m, "split", rn_split);
  re_mod_fn(vm, m, "escape", rn_escape);
  dict_set(vm, m->globals, v_ptrv(pyl_str_c(vm, "I")), pyl_int(vm, RE_I));
  dict_set(vm, m->globals, v_ptrv(pyl_str_c(vm, "IGNORECASE")), pyl_int(vm, RE_I));
  dict_set(vm, m->globals, v_ptrv(pyl_str_c(vm, "S")), pyl_int(vm, RE_S));
  dict_set(vm, m->globals, v_ptrv(pyl_str_c(vm, "DOTALL")), pyl_int(vm, RE_S));
  dict_set(vm, m->globals, v_ptrv(pyl_str_c(vm, "M")), pyl_int(vm, RE_M));
  dict_set(vm, m->globals, v_ptrv(pyl_str_c(vm, "MULTILINE")), pyl_int(vm, RE_M));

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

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

Value re_compile_wrapped(VM& vm, Str* pat, uint32_t flags);  // 文件尾定义（模块级与 Pattern 共用）

namespace {

constexpr uint32_t RE_I = 2, RE_S = 4, RE_M = 8;
constexpr uint64_t RE_STEP_LIMIT = 1'000'000;
constexpr uint32_t RE_DEPTH_LIMIT = 8000;

using Bitmap = std::array<uint8_t, 32>;
static void bm_add(Bitmap& b, uint8_t c) { b[c >> 3] |= (uint8_t)(1u << (c & 7)); }
static bool bm_has(const Bitmap& b, uint8_t c) { return (b[c >> 3] >> (c & 7)) & 1u; }

// ---------------- AST ----------------
struct RNode {
  enum K : uint8_t { CHAR, CLASS, ANY, SEQ, ALT, GROUP, REPEAT, BOL, EOL, BOI, EOI, WB, NWB } k;
  uint32_t a = 0;                       // CHAR: 字节；GROUP: 组号
  Bitmap bm{};                          // CLASS
  std::vector<RNode> kids;              // SEQ: 串联；ALT: 分支；GROUP/REPEAT: 单子
  uint32_t mn = 0, mx = 0xFFFFFFFFu;    // REPEAT
  bool lazy = false;
  RNode() = default;
  explicit RNode(K kk) : k(kk) {}
};

struct RegexProg {
  std::vector<uint8_t> code_op;
  std::vector<uint32_t> code_x, code_y;
  std::vector<Bitmap> classes;
  uint32_t ngroups = 0;
  uint32_t flags = 0;
};

enum ROp : uint8_t {
  R_CHAR, R_CLASS, R_ANY, R_SPLIT, R_JMP, R_SAVE,
  R_BOL, R_EOL, R_BOI, R_EOI, R_WB, R_NWB, R_MATCH,
};

// ---------------- 解析 ----------------
struct RParser {
  const char* p;
  uint32_t n, pos = 0;
  uint32_t ngroups = 0;
  uint32_t flags;
  bool ok = true;
  std::string err;
  Bitmap pre_d{}, pre_w{}, pre_s{};

  RParser(const char* pat, uint32_t len, uint32_t fl) : p(pat), n(len), flags(fl) {
    for (int c = '0'; c <= '9'; c++) bm_add(pre_d, (uint8_t)c);
    for (int c = 0; c < 256; c++)
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')
        bm_add(pre_w, (uint8_t)c);
    bm_add(pre_s, ' '); bm_add(pre_s, '\t'); bm_add(pre_s, '\n');
    bm_add(pre_s, '\r'); bm_add(pre_s, '\f'); bm_add(pre_s, '\v');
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
      case RNode::CHAR: case RNode::CLASS: case RNode::ANY: return true;
      case RNode::SEQ: case RNode::ALT:
        for (auto& k : nd.kids) if (node_consumes(k)) return true;
        return false;
      case RNode::GROUP: return !nd.kids.empty() && node_consumes(nd.kids[0]);
      case RNode::REPEAT: return nd.mx != 0;
      default: return false;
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
      bool capture = true;
      if (peekc() == '?' && peekc(1) == ':') { pos += 2; capture = false; }
      uint32_t gidx = 0;
      if (capture) gidx = ++ngroups;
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
    if (c == '[') { pos++; return parse_class(out); }
    if (c == '.') { pos++; out.k = RNode::ANY; return true; }
    if (c == '^') { pos++; out.k = (flags & RE_M) ? RNode::BOL : RNode::BOI; return true; }
    if (c == '$') { pos++; out.k = (flags & RE_M) ? RNode::EOL : RNode::EOI; return true; }
    if (c == '\\') { pos++; return parse_escape(out, false); }
    if (c == '*' || c == '+' || c == '?')
      return fail(std::string("nothing to repeat at '") + (char)c + "'");
    pos++;
    out.k = RNode::CHAR;
    out.a = (uint32_t)c;
    return true;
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
    if (flags & RE_I) {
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
  explicit REmitter(RegexProg& p) : prog(p) {}
  uint32_t emit(ROp op, uint32_t x = 0, uint32_t y = 0) {
    prog.code_op.push_back((uint8_t)op);
    prog.code_x.push_back(x);
    prog.code_y.push_back(y);
    return (uint32_t)prog.code_op.size() - 1;
  }
  void node(const RNode& nd) {
    switch (nd.k) {
      case RNode::CHAR: {
        if (prog.flags & RE_I) {  // 不敏感 → 三形位图
          Bitmap bm{};
          bm_add(bm, (uint8_t)nd.a);
          bm_add(bm, (uint8_t)tolower((unsigned char)nd.a));
          bm_add(bm, (uint8_t)toupper((unsigned char)nd.a));
          prog.classes.push_back(bm);
          emit(R_CLASS, (uint32_t)prog.classes.size() - 1);
        } else {
          emit(R_CHAR, nd.a);
        }
        return;
      }
      case RNode::CLASS:
        prog.classes.push_back(nd.bm);
        emit(R_CLASS, (uint32_t)prog.classes.size() - 1);
        return;
      case RNode::ANY: emit(R_ANY); return;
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
// 递归回溯；抛错需要 VM——经线程局部槽保存（嵌套 re 调用保存/恢复）
static VM*& re_vm_slot() { static VM* v = nullptr; return v; }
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
        if (sp >= c.n || (!(prog.flags & RE_S) && c.s[sp] == '\n')) { c.depth--; return false; }
        pc++; sp++;
        continue;
      case R_SPLIT:
        if (rex_exec(c, prog.code_x[pc], sp)) { c.depth--; return true; }
        pc = prog.code_y[pc];
        continue;
      case R_JMP: pc = prog.code_x[pc]; continue;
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

// ---------------- 匹配驱动 ----------------
// search：自 start 逐起点；首指令 BOI（^ 无 M）时仅起点 0 可能成功
static bool re_search_from(VM& vm, const RegexProg& prog, Str* s, uint32_t start, int32_t* caps) {
  ReVmGuard g(vm);
  bool anchored = !prog.code_op.empty() && prog.code_op[0] == R_BOI;
  RexCtx ctx;
  ctx.s = (const uint8_t*)s->data;
  ctx.n = s->len;
  ctx.prog = &prog;
  ctx.caps = caps;
  for (uint32_t pos = start; pos <= s->len; pos++) {
    for (uint32_t i = 0; i < 2 * (prog.ngroups + 1); i++) caps[i] = -1;
    caps[0] = (int32_t)pos;
    ctx.steps = 0;
    ctx.depth = 0;
    if (rex_exec(ctx, 0, pos)) return true;
    if (anchored) return false;
  }
  return false;
}

static Value make_match(VM& vm, Regex* re, Str* subject, const int32_t* caps) {
  uint32_t ng = ((const RegexProg*)re->prog)->ngroups;
  ReMatch* m = (ReMatch*)gc_alloc(vm, T_REMATCH, sizeof(ReMatch) + 2 * (ng + 1) * sizeof(int32_t));
  m->subject = subject;
  m->re = re;
  m->ngrp = ng;
  for (uint32_t i = 0; i < 2 * (ng + 1); i++) m->spans[i] = caps[i];
  return v_ptrv(m);
}

// mode: 0=match（锚定起点）1=search 2=fullmatch（起点锚定+消费至尾）
static Value re_do_match(VM& vm, Regex* re, Str* s, int mode) {
  const RegexProg* prog = (const RegexProg*)re->prog;
  std::vector<int32_t> caps(2 * (prog->ngroups + 1));
  bool ok = false;
  if (mode == 0 || mode == 2) {
    ReVmGuard g(vm);
    RexCtx ctx;
    ctx.s = (const uint8_t*)s->data;
    ctx.n = s->len;
    ctx.prog = prog;
    ctx.caps = caps.data();
    for (uint32_t i = 0; i < caps.size(); i++) caps[i] = -1;
    caps[0] = 0;
    if (rex_exec(ctx, 0, 0))
      ok = (mode == 2) ? ((uint32_t)caps[1] == s->len) : true;
  } else {
    ok = re_search_from(vm, *prog, s, 0, caps.data());
  }
  if (!ok) return VAL_NONE;
  return make_match(vm, re, s, caps.data());
}

// 全部匹配迭代（findall/finditer/sub/split 共用）；空匹配推进 +1（CPython 语义）
static void re_iter_all(VM& vm, Regex* re, Str* s,
                        const std::function<void(const int32_t*, uint32_t)>& fn) {
  const RegexProg* prog = (const RegexProg*)re->prog;
  std::vector<int32_t> caps(2 * (prog->ngroups + 1));
  uint32_t pos = 0;
  while (pos <= s->len) {
    if (!re_search_from(vm, *prog, s, pos, caps.data())) break;
    uint32_t m0 = (uint32_t)caps[0];
    uint32_t m1 = caps[1] >= (int32_t)m0 ? (uint32_t)caps[1] : m0;
    fn(caps.data(), prog->ngroups);
    pos = (m1 == m0) ? m1 + 1 : m1;
  }
}

static Str* match_group_str(VM& vm, ReMatch* m, uint32_t g) {
  int32_t a = m->spans[2 * g], b = m->spans[2 * g + 1];
  if (a < 0) return nullptr;
  return pyl_str_new(vm, m->subject->data + a, (uint32_t)(b - a), false);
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

static Regex* re_arg_pattern(VM& vm, Value v, uint32_t flags) {
  if (v_is_ptr(v) && v_ptr(v)->tt == T_REGEX) return (Regex*)v_ptr(v);
  if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
    Value r = re_compile_wrapped(vm, (Str*)v_ptr(v), flags);
    return (Regex*)v_ptr(r);
  }
  pyl_error(vm, EXC_TYPE, "re pattern must be str or compiled pattern");
}
static uint32_t opt_flags(VM& vm, uint32_t args_base, int nargs, int idx) {
  int64_t f = 0;
  if (nargs > idx && v_as_int64(vm, vm.co->stack[args_base + idx], &f)) return (uint32_t)f;
  return 0;
}

// ---- 模块级（pattern 实参可为 str 或已编译对象）----
static Value rn_compile(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs < 1 || !(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "re.compile(pattern, flags=0) expects str");
  return re_compile_wrapped(vm, (Str*)v_ptr(ARG(0)), opt_flags(vm, args_base, nargs, 1));
}
static Value rn_match(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Regex* re = re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, 2));
  return re_do_match(vm, re, pyl_strvalue(vm, ARG(1)), 0);
}
static Value rn_search(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Regex* re = re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, 2));
  return re_do_match(vm, re, pyl_strvalue(vm, ARG(1)), 1);
}
static Value rn_fullmatch(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Regex* re = re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, 2));
  return re_do_match(vm, re, pyl_strvalue(vm, ARG(1)), 2);
}
static Value rn_findall(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Regex* re = re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, 2));
  Str* s = pyl_strvalue(vm, ARG(1));
  List* out = pyl_new_list(vm);
  uint32_t pin_out = gc_pin(vm, v_ptrv(out));
  uint32_t pin_it = gc_pin(vm, VAL_NONE);
  re_iter_all(vm, re, s, [&](const int32_t* caps, uint32_t ng) {
    Value item;
    if (ng == 0) {
      item = v_ptrv(pyl_str_new(vm, s->data + caps[0], (uint32_t)(caps[1] - caps[0]), false));
    } else if (ng == 1) {
      int32_t a = caps[2], b = caps[3];
      item = a < 0 ? v_ptrv(pyl_str_new(vm, "", 0, false))
                   : v_ptrv(pyl_str_new(vm, s->data + a, (uint32_t)(b - a), false));
    } else {
      List* t = pyl_new_list(vm);
      vm.co->stack[pin_it] = v_ptrv(t);
      for (uint32_t g = 1; g <= ng; g++) {
        int32_t a = caps[2 * g];
        Str* gs = a < 0 ? nullptr : pyl_str_new(vm, s->data + a, (uint32_t)(caps[2 * g + 1] - a), false);
        list_push(vm, t, gs ? v_ptrv(gs) : v_ptrv(pyl_str_new(vm, "", 0, false)));
        vm.co->stack[pin_it] = v_ptrv(t);
      }
      item = v_ptrv(pyl_new_tuple(vm, t->items, t->size));
    }
    vm.co->stack[pin_it] = item;  // push 前临时根
    list_push(vm, out, item);
  });
  gc_unpin(vm, pin_it);
  gc_unpin(vm, pin_out);
  return v_ptrv(out);
}
static Value rn_finditer(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Regex* re = re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, 2));
  Str* s = pyl_strvalue(vm, ARG(1));
  List* out = pyl_new_list(vm);
  uint32_t pin_out = gc_pin(vm, v_ptrv(out));
  uint32_t pin_m = gc_pin(vm, VAL_NONE);
  re_iter_all(vm, re, s, [&](const int32_t* caps, uint32_t) {
    Value m = make_match(vm, re, s, caps);
    vm.co->stack[pin_m] = m;
    list_push(vm, out, m);
  });
  gc_unpin(vm, pin_m);
  gc_unpin(vm, pin_out);
  return v_ptrv(out);
}
// sub(pattern, repl, string, count=0)：repl 为 str（\0..\9 \\）或 callable(Match)
static Value rn_sub(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Regex* re = re_arg_pattern(vm, ARG(0), 0);
  Value repl = ARG(1);
  bool fn_repl = !(v_is_ptr(repl) && v_ptr(repl)->tt == T_STR);
  Str* s = pyl_strvalue(vm, ARG(2));
  int64_t count = 0;
  if (nargs >= 4 && !v_as_int64(vm, ARG(3), &count)) count = 0;
  StrBuf sb;
  sb.init();
  uint32_t last = 0, done = 0;
  uint32_t pin_s = gc_pin(vm, v_ptrv(s));
  uint32_t pin_m = gc_pin(vm, VAL_NONE);
  re_iter_all(vm, re, s, [&](const int32_t* caps, uint32_t ng) {
    if (count > 0 && done >= (uint32_t)count) return;
    sb.put(vm, s->data + last, (uint32_t)caps[0] - last);
    Value m = make_match(vm, re, s, caps);
    vm.co->stack[pin_m] = m;
    if (fn_repl) {
      Value r = pyl_call(vm, repl, &m, 1);
      Str* rs = pyl_strvalue(vm, r);
      sb.put(vm, rs->data, rs->len);
    } else {
      Str* r = (Str*)v_ptr(repl);
      for (uint32_t i = 0; i < r->len; i++) {
        char ch = r->data[i];
        if (ch == '\\' && i + 1 < r->len) {
          char nx = r->data[i + 1];
          if (nx >= '0' && nx <= '9') {
            i++;
            uint32_t g = (uint32_t)(nx - '0');
            if (g <= ng && caps[2 * g] >= 0)
              sb.put(vm, s->data + caps[2 * g], (uint32_t)(caps[2 * g + 1] - caps[2 * g]));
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
  if (s->len > last) sb.put(vm, s->data + last, s->len - last);
  gc_unpin(vm, pin_m);
  gc_unpin(vm, pin_s);
  return v_ptrv(sb.finish(vm, false));
}
static Value rn_split(VM& vm, uint32_t args_base, int nargs, Dict*) {
  Regex* re = re_arg_pattern(vm, ARG(0), opt_flags(vm, args_base, nargs, 2));
  Str* s = pyl_strvalue(vm, ARG(1));
  int64_t maxsplit = 0;
  if (nargs >= 4 && !v_as_int64(vm, ARG(3), &maxsplit)) maxsplit = 0;
  List* out = pyl_new_list(vm);
  uint32_t pin_out = gc_pin(vm, v_ptrv(out));
  uint32_t pin_it = gc_pin(vm, VAL_NONE);
  uint32_t last = 0, nsplits = 0;
  bool stop = false;
  re_iter_all(vm, re, s, [&](const int32_t* caps, uint32_t ng) {
    if (stop) return;
    if (maxsplit > 0 && nsplits >= (uint32_t)maxsplit) { stop = true; return; }
    Value piece = v_ptrv(pyl_str_new(vm, s->data + last, (uint32_t)caps[0] - last, false));
    vm.co->stack[pin_it] = piece;
    list_push(vm, out, piece);
    for (uint32_t g = 1; g <= ng; g++) {
      int32_t a = caps[2 * g];
      Value gp = a < 0 ? v_ptrv(pyl_str_new(vm, "", 0, false))
                       : v_ptrv(pyl_str_new(vm, s->data + a, (uint32_t)(caps[2 * g + 1] - a), false));
      vm.co->stack[pin_it] = gp;
      list_push(vm, out, gp);
    }
    nsplits++;
    last = caps[1] >= caps[0] ? (uint32_t)caps[1] : (uint32_t)caps[0];
  });
  Value tail = v_ptrv(pyl_str_new(vm, s->data + last, s->len - last, false));
  vm.co->stack[pin_it] = tail;
  list_push(vm, out, tail);
  gc_unpin(vm, pin_it);
  gc_unpin(vm, pin_out);
  return v_ptrv(out);
}
static Value rn_escape(VM& vm, uint32_t args_base, int nargs, Dict*) {
  if (nargs < 1 || !(v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR))
    pyl_error(vm, EXC_TYPE, "re.escape expects str");
  Str* s = (Str*)v_ptr(ARG(0));
  StrBuf sb;
  sb.init();
  for (uint32_t i = 0; i < s->len; i++) {
    unsigned char c = (unsigned char)s->data[i];
    if (isalnum(c) || c == '_' || c >= 0x80) sb.putc1(vm, (char)c);
    else { sb.putc1(vm, '\\'); sb.putc1(vm, (char)c); }
  }
  return v_ptrv(sb.finish(vm, false));
}

// ---- Pattern 方法（MSELF = Regex；ARG(0)=self 与模块级 pattern 形位对齐）----
static Value rm_match(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return re_do_match(vm, as_regex(vm, MSELF), pyl_strvalue(vm, ARG(1)), 0);
}
static Value rm_search(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return re_do_match(vm, as_regex(vm, MSELF), pyl_strvalue(vm, ARG(1)), 1);
}
static Value rm_fullmatch(VM& vm, uint32_t args_base, int nargs, Dict*) {
  return re_do_match(vm, as_regex(vm, MSELF), pyl_strvalue(vm, ARG(1)), 2);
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

// ---- Match 方法 ----
static Value mm_group(VM& vm, uint32_t args_base, int nargs, Dict*) {
  ReMatch* m = as_match(vm, MSELF);
  if (nargs <= 2) {  // 无索引（=0）或单索引 → 字符串
    int64_t g = 0;
    if (nargs == 2 && !v_as_int64(vm, ARG(1), &g))
      pyl_error(vm, EXC_TYPE, "group index must be int");
    if (g < 0 || (uint32_t)g > m->ngrp) pyl_error(vm, EXC_INDEX, "no such group");
    Str* gs = match_group_str(vm, m, (uint32_t)g);
    return gs ? v_ptrv(gs) : VAL_NONE;
  }
  // 多索引 → tuple
  List* t = pyl_new_list(vm);
  uint32_t pin = gc_pin(vm, v_ptrv(t));
  for (int i = 1; i < nargs; i++) {
    int64_t gi;
    if (!v_as_int64(vm, ARG(i), &gi) || gi < 0 || (uint32_t)gi > m->ngrp)
      pyl_error(vm, EXC_INDEX, "no such group");
    Str* gs = match_group_str(vm, m, (uint32_t)gi);
    Value gv = gs ? v_ptrv(gs) : VAL_NONE;
    list_push(vm, t, gv);
    vm.co->stack[pin] = v_ptrv(t);
  }
  Value r = v_ptrv(pyl_new_tuple(vm, t->items, t->size));
  gc_unpin(vm, pin);
  return r;
}
static Value mm_groups(VM& vm, uint32_t args_base, int nargs, Dict*) {
  ReMatch* m = as_match(vm, MSELF);
  List* t = pyl_new_list(vm);
  uint32_t pin = gc_pin(vm, v_ptrv(t));
  for (uint32_t g = 1; g <= m->ngrp; g++) {
    Str* gs = match_group_str(vm, m, g);
    list_push(vm, t, gs ? v_ptrv(gs) : VAL_NONE);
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
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = pyl_str_c(vm, name);
  n->fn = fn;
  n->user = nullptr;
  dict_set(vm, m->globals, v_ptrv(n->name), v_ptrv(n));
}
static void re_method(VM& vm, PrimKind k, const char* name, NativeFn fn) {
  Native* n = (Native*)gc_alloc(vm, T_NATIVE, sizeof(Native));
  n->name = pyl_str_c(vm, name);
  n->fn = fn;
  n->user = nullptr;
  dict_set(vm, vm.method_tables[k], v_ptrv(n->name), v_ptrv(n));
}

}  // namespace

// GC 回收 T_REGEX 时释放 C++ 编译产物（gc.cpp 经此导出，类型不外泄）
void re_free_prog(void* prog) { delete (RegexProg*)prog; }

// 编译 + 失败抛 re.error（供模块函数与 re_arg_pattern 复用；非 static 供内部前向引用）
Value re_compile_wrapped(VM& vm, Str* pat, uint32_t flags) {
  RParser parser(pat->data, pat->len, flags);
  RNode ast;
  if (!parser.parse(ast)) {
    Value mv, cls;
    if (dict_get(vm, vm.modules, v_ptrv(pyl_str_c(vm, "re")), &mv) && v_is_ptr(mv) &&
        v_ptr(mv)->tt == T_MODULE &&
        dict_get(vm, ((Module*)v_ptr(mv))->globals, v_ptrv(pyl_str_c(vm, "error")), &cls) &&
        v_is_ptr(cls) && v_ptr(cls)->tt == T_TYPE) {
      std::string msg = parser.err + " in pattern: " + std::string(pat->data, pat->len);
      Value args[1] = {v_ptrv(pyl_str_new(vm, msg.data(), (uint32_t)msg.size(), false))};
      Value inst = pyl_call(vm, cls, args, 1);
      pyl_throw(vm, inst);
    }
    pyl_error(vm, EXC_VALUE, "invalid regex: %s", parser.err.c_str());
  }
  RegexProg* prog = new RegexProg();
  prog->flags = flags;
  prog->ngroups = parser.ngroups;
  REmitter em(*prog);
  em.node(ast);
  em.emit(R_MATCH);
  Regex* re = (Regex*)gc_alloc(vm, T_REGEX, sizeof(Regex));
  re->pattern = pat;
  re->flags = flags;
  re->prog = prog;
  return v_ptrv(re);
}

void rt_register_re(VM& vm) {
  Module* m = (Module*)gc_alloc(vm, T_MODULE, sizeof(Module));
  m->name = pyl_str_c(vm, "re");
  m->globals = pyl_new_dict(vm);
  dict_set(vm, m->globals, v_ptrv(pyl_str_c(vm, "__name__")), v_ptrv(m->name));
  dict_set(vm, vm.modules, v_ptrv(m->name), v_ptrv(m));

  // re.error（继承 Exception；编译错误抛其实例）
  {
    Value cc;
    if (dict_get(vm, vm.builtins, v_ptrv(pyl_str_c(vm, "__create_class__")), &cc) &&
        vm.exc_types[EXC_EXCEPTION]) {
      Value bases[1] = {v_ptrv(vm.exc_types[EXC_EXCEPTION])};
      Value args[3] = {v_ptrv(pyl_str_c(vm, "error")),
                       v_ptrv(pyl_new_tuple(vm, bases, 1)),
                       v_ptrv(pyl_new_dict(vm))};
      Value cls = pyl_call(vm, cc, args, 3);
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
  re_method(vm, PK_REMATCH, "group", mm_group);
  re_method(vm, PK_REMATCH, "groups", mm_groups);
  re_method(vm, PK_REMATCH, "start", mm_start);
  re_method(vm, PK_REMATCH, "end", mm_end);
  re_method(vm, PK_REMATCH, "span", mm_span);
}

}  // namespace pyl

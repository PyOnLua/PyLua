// lexer.cpp — 缩进敏感词法分析实现。
// 规则：Tab = 前进到 8 的倍数列；同文件混用空格/Tab 宽容处理（按列宽计算）；
// 括号内换行与反斜杠续行不产生 NEWLINE；f-string 解析为 字面量+表达式源码+规格。

#include "lexer.h"
#include <algorithm>

namespace pyl {

Lexer::Lexer(VM& v, const char* s, uint32_t n, const char* name)
    : vm(v), src(s), len(n), chunkname(name ? name : "<string>") {
  indent_stack.push_back(0);
  // UTF-8 BOM（Windows 记事本默认）：跳过，否则会被当作标识符起始字节
  if (n >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) {
    pos = 3;
    col_origin = 3;  // 行 1 列号起点偏移（BOM 不计列）
  }
}

// 当前列号（1 基）：自 pos 回扫至行首（\n 或 col_origin）；O(行长)，仅诊断路径
uint16_t Lexer::tok_col() {
  uint32_t p = pos;
  uint32_t c = 1;
  while (p > col_origin && src[p - 1] != '\n') {
    p--;
    c++;
  }
  return (uint16_t)(c > 0xFFFF ? 0xFFFF : c);
}

int Lexer::peekc(int off) { return pos + off < len ? (unsigned char)src[pos + off] : -1; }
int Lexer::getc_() { return pos < len ? (unsigned char)src[pos++] : -1; }

static bool is_name_start(int c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c >= 0x80;
}
static bool is_name_char(int c) {
  return is_name_start(c) || (c >= '0' && c <= '9');
}

void Lexer::handle_indentation(std::vector<Token>& out) {
  // 跳过空行与注释行，计算缩进
  while (true) {
    uint32_t save = pos;
    int col = 0;
    while (true) {
      int c = peekc();
      if (c == ' ') { col += 1; pos++; }
      // Tab 计 4 列（用户裁定，v0.11）：一个 Tab 与 4 个空格完全等价（原为
      // CPython 同款 8 列制对齐）；"2 空格 + Tab" = 6 列，非对齐取整
      else if (c == '\t') { col += 4; pos++; }
      else break;
    }
    int c = peekc();
    if (c == -1) { pos = save; break; }
    if (c == '\r') { pos++; continue; }
    if (c == '\n') { pos++; line++; continue; }  // 空行
    if (c == '#') {
      while (peekc() != -1 && peekc() != '\n') pos++;
      continue;  // 注释行 → 视为空行重来（pos 已推进）
    }
    // 实内容行
    if (col > indent_stack.back()) {
      indent_stack.push_back(col);
      Token t{};
      t.kind = TK_INDENT;
      t.line = line;
      out.push_back(t);
    } else if (col < indent_stack.back()) {
      while (indent_stack.size() > 1 && col < indent_stack.back()) {
        indent_stack.pop_back();
        Token t{};
        t.kind = TK_DEDENT;
        t.line = line;
        out.push_back(t);
      }
      if (col != indent_stack.back()) {
        err = {line, "unindent does not match any outer indentation level"};
      }
    }
    break;
  }
}

std::vector<Token> Lexer::run() {
  std::vector<Token> out;
  at_line_start = true;
  last_was_newline = true;
  while (true) {
    if (at_line_start && paren_depth == 0) {
      uint32_t before = pos;
      handle_indentation(out);
      if (err.msg.size()) return {};
      if (pos == before && peekc() == -1) {
        // EOF：补齐
        if (!last_was_newline) {
          // src_pos=pos：PEP 526 语句注解以 NEWLINE 终止（2026-11-22 借鉴轮 B；
          // v0.12 def 参注解终止符为 ')'/','，不受影响）
          Token t{}; t.kind = TK_NEWLINE; t.line = line; t.src_pos = pos; out.push_back(t);
          last_was_newline = true;
        }
        while (indent_stack.size() > 1) {
          indent_stack.pop_back();
          Token t{}; t.kind = TK_DEDENT; t.line = line; out.push_back(t);
        }
        Token t{}; t.kind = TK_EOF; t.line = line; out.push_back(t);
        return out;
      }
      at_line_start = false;
    }
    int c = peekc();
    if (c == -1) {
      // EOF 且括号未闭合：88 行守卫（paren_depth==0）不满足 →
      // 必须在此报错，否则 at_line_start 循环死转（预存在缺陷，v0.4 修复）
      if (paren_depth > 0) {
        static const char* OPEN_PAREN[3] = {"'(' was never closed",
                                            "'[' was never closed",
                                            "'{' was never closed"};
        err = {outermost_open_line, OPEN_PAREN[outermost_open]};
        err_col = outermost_open_col;
        return {};
      }
      at_line_start = true; continue;
    }
    if (c == ' ' || c == '\t') { pos++; continue; }
    if (c == '\r') { pos++; continue; }
    if (c == '\\') {  // 续行
      pos++;
      if (peekc() == '\r') pos++;
      if (peekc() == '\n') { pos++; line++; continue; }
      err = {line, "unexpected character after line continuation character"};
      return {};
    }
    if (c == '#') {
      while (peekc() != -1 && peekc() != '\n') pos++;
      continue;
    }
    if (c == '\n') {
      pos++;
      line++;
      if (paren_depth > 0) continue;  // 括号内
      if (!last_was_newline) {
        Token t{}; t.kind = TK_NEWLINE; t.line = line - 1; t.col = 1; t.src_pos = pos;  // 语句注解终止位
        out.push_back(t);
        last_was_newline = true;
      }
      at_line_start = true;
      continue;
    }
    Token t{};
    t.line = line;
    t.col = tok_col();  // token 起始列（诊断）
    t.src_pos = pos;    // v0.12：注解源码回切
    // 字符串前缀（r/f/rf/fr/b/rb/br）
    bool raw = false, fstr = false, byts = false;
    if ((c == 'r' || c == 'f' || c == 'b' || c == 'R' || c == 'F' || c == 'B') &&
        (peekc(1) == '"' || peekc(1) == '\'' ||
         ((peekc(1) == 'r' || peekc(1) == 'f' || peekc(1) == 'b' ||
           peekc(1) == 'R' || peekc(1) == 'F' || peekc(1) == 'B') &&
          (peekc(2) == '"' || peekc(2) == '\'')))) {
      int p1 = peekc(1);
      char lo = (char)tolower(c);
      char lo1 = (char)tolower((char)p1);
      if (p1 == '"' || p1 == '\'') {
        raw = lo == 'r';
        fstr = lo == 'f';
        byts = lo == 'b';
        pos++;
      } else {
        raw = lo == 'r' || lo1 == 'r';
        fstr = lo == 'f' || lo1 == 'f';
        byts = lo == 'b' || lo1 == 'b';
        pos += 2;
      }
      if (fstr && byts) {
        err = {line, "bytes literal cannot have 'f' prefix"};
        return {};
      }
    }
    if (peekc() == '"' || peekc() == '\'') {
      if (!lex_string(t, raw, fstr, byts)) return {};
      if (fstr) t.kind = TK_FSTRING;
      t.byts = byts ? 1 : 0;
      last_was_newline = false;
      out.push_back(t);
      continue;
    }
    if (c >= '0' && c <= '9') {
      if (!lex_number(t)) return {};
      last_was_newline = false;
      out.push_back(t);
      continue;
    }
    if (c == '.' && peekc(1) >= '0' && peekc(1) <= '9') {  // .5 / .5e3 字面量（2026-11-25，审核报告"高危 24"）
      if (!lex_number(t)) return {};
      last_was_newline = false;
      out.push_back(t);
      continue;
    }
    if (is_name_start(c)) {
      if (!lex_name(t)) return {};
      last_was_newline = false;
      out.push_back(t);
      continue;
    }
    if (!lex_op(t)) return {};
    if (t.kind == TK_OP) {
      if (t.op == P_LP || t.op == P_LB || t.op == P_LC) {
        if (paren_depth == 0) {  // 最外层未闭合开括号（EOF 报错用）
          outermost_open = t.op == P_LP ? 0 : (t.op == P_LB ? 1 : 2);
          outermost_open_line = t.line;
          outermost_open_col = t.col;
        }
        paren_depth++;
      }
      if (t.op == P_RP || t.op == P_RB || t.op == P_RC) {
        if (paren_depth) paren_depth--;
      }
    }
    last_was_newline = false;
    out.push_back(t);
  }
}

bool Lexer::lex_name(Token& t) {
  uint32_t start = pos;
  while (is_name_char(peekc())) pos++;
  std::string s(src + start, pos - start);
  // 关键字表
  static const struct { const char* name; Pkw kw; } KW_TABLE[] = {
    {"False", KW_FALSE}, {"None", KW_NONE}, {"True", KW_TRUE}, {"and", KW_AND},
    {"as", KW_AS}, {"assert", KW_ASSERT}, {"async", KW_ASYNC}, {"await", KW_AWAIT},
    {"break", KW_BREAK}, {"class", KW_CLASS}, {"continue", KW_CONTINUE}, {"def", KW_DEF},
    {"del", KW_DEL}, {"elif", KW_ELIF}, {"else", KW_ELSE}, {"except", KW_EXCEPT},
    {"finally", KW_FINALLY}, {"for", KW_FOR}, {"from", KW_FROM}, {"global", KW_GLOBAL},
    {"if", KW_IF}, {"import", KW_IMPORT}, {"in", KW_IN}, {"is", KW_IS},
    {"lambda", KW_LAMBDA}, {"nonlocal", KW_NONLOCAL}, {"not", KW_NOT}, {"or", KW_OR},
    {"pass", KW_PASS}, {"raise", KW_RAISE}, {"return", KW_RETURN}, {"try", KW_TRY},
    {"while", KW_WHILE}, {"with", KW_WITH}, {"yield", KW_YIELD},
  };
  for (auto& e : KW_TABLE) {
    if (s == e.name) {
      t.kind = TK_KEYWORD;
      t.kw = (uint8_t)e.kw;
      t.str = pyl_str_c(vm, e.name);
      return true;
    }
  }
  t.kind = TK_NAME;
  t.str = pyl_str_new(vm, s.data(), (uint32_t)s.size(), true);
  return true;
}

bool Lexer::lex_number(Token& t) {
  uint32_t start = pos;
  bool is_float = false;
  // 进制前缀
  if (peekc() == '0' && (peekc(1) == 'x' || peekc(1) == 'X' ||
                         peekc(1) == 'o' || peekc(1) == 'O' ||
                         peekc(1) == 'b' || peekc(1) == 'B')) {
    int base = peekc(1) == 'x' || peekc(1) == 'X' ? 16 : (peekc(1) == 'o' || peekc(1) == 'O' ? 8 : 2);
    pos += 2;
    uint64_t v = 0;
    bool any = false, over = false;
    std::string digits;
    while (true) {
      int c = peekc();
      if (c == '_') { pos++; continue; }
      int d;
      if (c >= '0' && c <= '9') d = c - '0';
      else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
      else break;
      if (d >= base) break;
      digits.push_back((char)c);
      if (!over) {
        if (v > (UINT64_MAX - (uint64_t)d) / (uint64_t)base) over = true;  // 超 u64：仍收数字
        else v = v * (uint64_t)base + (uint64_t)d;
      }
      any = true;
      pos++;
    }
    if (!any) {
      err = {line, "invalid number literal"};
      return false;
    }
    if (!over && v <= (uint64_t)INT64_MAX) {
      t.kind = TK_INT;
      t.ival = (int64_t)v;
      return true;
    }
    // 超 i64 界：大整数字面量（v0.5；op=2 标记 + 数字串 + 进制，codegen 解析为常量）
    t.kind = TK_INT;
    t.op = 2;
    t.ival = base;
    t.str = pyl_str_new(vm, digits.data(), (uint32_t)digits.size(), false);
    return true;
  }
  while (true) {
    int c = peekc();
    if ((c >= '0' && c <= '9') || c == '_') { pos++; continue; }
    break;
  }
  if (peekc() == '.' && peekc(1) != '.') {  // 排除 "1.."
    is_float = true;
    pos++;
    while (true) {
      int c = peekc();
      if ((c >= '0' && c <= '9') || c == '_') { pos++; continue; }
      break;
    }
  }
  if (peekc() == 'e' || peekc() == 'E') {
    int off = 1;
    if (peekc(1) == '+' || peekc(1) == '-') off = 2;
    if (peekc(off) >= '0' && peekc(off) <= '9') {
      is_float = true;
      pos += off;
      while ((peekc() >= '0' && peekc() <= '9') || peekc() == '_') pos++;
    }
  }
  std::string s(src + start, pos - start);
  s.erase(std::remove(s.begin(), s.end(), '_'), s.end());
  if (is_float) {
    t.kind = TK_FLOAT;
    t.dval = strtod(s.c_str(), nullptr);
    return true;
  }
  int64_t v = 0;
  if (!str_to_int64(s.data(), (uint32_t)s.size(), &v) || v < 0) {
    // 超 i64 界：大整数字面量（v0.5；原按 float 兜底静默丢精度）
    t.kind = TK_INT;
    t.op = 2;
    t.ival = 10;
    t.str = pyl_str_new(vm, s.data(), (uint32_t)s.size(), false);
    return true;
  }
  t.kind = TK_INT;
  t.ival = v;
  return true;
}

static int hexval(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// 转义解码，写入 buf（普通串 / f-string 字面段共用——2026-11-25 起字面段也走转义）。
// byts：bytes 字面量语境（\x / 八进制直塞字节，\u / \U 原样保留）
bool Lexer::read_escape(std::string& buf, bool byts) {
  int e = getc_();
  switch (e) {
    case 'n': buf.push_back('\n'); break;
    case 't': buf.push_back('\t'); break;
    case 'r': buf.push_back('\r'); break;
    case '\\': buf.push_back('\\'); break;
    case '\'': buf.push_back('\''); break;
    case '"': buf.push_back('"'); break;
    case 'a': buf.push_back('\a'); break;
    case 'b': buf.push_back('\b'); break;
    case 'f': buf.push_back('\f'); break;
    case 'v': buf.push_back('\v'); break;
    case 'z': {  // v0.12 续行转义（Lua \z 同型）：跳过其后全部空白（含换行——长串排版糖）
      int c2 = peekc();
      while (c2 == ' ' || c2 == '\t' || c2 == '\r' || c2 == '\n') {
        if (c2 == '\n') line++;
        pos++;
        c2 = peekc();
      }
      break;
    }
    case '\n': line++; break;  // 串内 \<LF> 续行：两字符都不入串
    case '\r':  // 串内 \<CRLF> 续行（2026-11-25，审核报告"高危 24"；此前只认 \n，报 unknown escape）
      if (peekc() == '\n') pos++;
      line++;
      break;
    case 'x': {
      int h1 = hexval(getc_()), h2 = hexval(getc_());
      if (h1 < 0 || h2 < 0) { err = {line, "invalid \\x escape"}; return false; }
      uint32_t cp = (uint32_t)(h1 * 16 + h2);
      // 语境分流：bytes 字面量直塞字节（b'\xff' 即 0xFF，CPython 同）；
      // str 字面量 \xNN 是码点 U+00NN——≥0x80 须 UTF-8 编码（曾直塞单字节，
      // 破坏"str 恒合法 UTF-8"不变量；v0.11 多编码轮修正，与 \u/\U 路径同型）
      if (byts || cp < 0x80) {
        buf.push_back((char)cp);
      } else {
        char ub[2] = { (char)(0xC0 | (cp >> 6)), (char)(0x80 | (cp & 0x3F)) };
        buf.append(ub, 2);
      }
      break;
    }
    case 'u': case 'U': {
      // bytes 字面量不认 \u / \U：反斜杠与字母原样保留（CPython 同：b"\u0041" 是 6 字节
      // b'\\u0041'）。此前照 str 路径解码成 'A'（2026-11-25，审核报告"高危 24"）
      if (byts) {
        buf.push_back('\\');
        buf.push_back((char)e);
        break;
      }
      int n = e == 'u' ? 4 : 8;
      uint32_t cp = 0;
      for (int i = 0; i < n; i++) {
        int h = hexval(getc_());
        if (h < 0) { err = {line, "invalid unicode escape"}; return false; }
        cp = cp * 16 + (uint32_t)h;
      }
      // A5：拒绝非法码点（>0x10FFFF 与代理对）——防产出非最短/非法 UTF-8，
      // 破坏"str 恒合法 UTF-8"不变量（CPython 同报 SyntaxError；bytes 語境 \u 在上方已原样返回）
      if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        err = {line, "unicode escape out of range"}; return false;
      }
      char ub[4];
      if (cp < 0x80) ub[0] = (char)cp, buf.append(ub, 1);
      else if (cp < 0x800) {
        ub[0] = (char)(0xC0 | (cp >> 6)); ub[1] = (char)(0x80 | (cp & 0x3F));
        buf.append(ub, 2);
      } else if (cp < 0x10000) {
        ub[0] = (char)(0xE0 | (cp >> 12)); ub[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        ub[2] = (char)(0x80 | (cp & 0x3F));
        buf.append(ub, 3);
      } else {
        ub[0] = (char)(0xF0 | (cp >> 18)); ub[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        ub[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); ub[3] = (char)(0x80 | (cp & 0x3F));
        buf.append(ub, 4);
      }
      break;
    }
    default:
      if (e >= '0' && e <= '7') {  // 八进制 \NNN（至多 3 位；'\0' 同路径，"\070"=chr(0o70)）
        int v = e - '0', n = 1;
        while (n < 3 && peekc() >= '0' && peekc() <= '7') { v = v * 8 + (getc_() - '0'); n++; }
        if (v > 0xFF) { err = {line, "octal escape out of range"}; return false; }  // A5
        uint32_t cp = (uint32_t)v;
        if (byts || cp < 0x80) {
          buf.push_back((char)cp);  // bytes 直塞字节 / ASCII 同形
        } else {
          // A5：str 语境 \NNN 是码点 U+0NNN——≥0x80 须 UTF-8 编码（\x 路径同型）
          char ub[2] = { (char)(0xC0 | (cp >> 6)), (char)(0x80 | (cp & 0x3F)) };
          buf.append(ub, 2);
        }
      } else {
        err = {line, "unknown escape sequence"};
        return false;
      }
  }
  return true;
}

bool Lexer::lex_string(Token& t, bool raw, bool fstr, bool byts) {
  char quote = (char)getc_();
  bool triple = false;
  if (peekc() == quote) {
    pos++;
    if (peekc() == quote) { pos++; triple = true; }
    else {  // 空字符串
      t.kind = TK_STRING;
      t.str = pyl_str_new(vm, "", 0, true);
      return true;
    }
  }
  std::string buf;
  if (fstr) return lex_fstring_inner(t.fparts, quote, triple, raw);
  while (true) {
    int c = getc_();
    if (c == -1 || (!triple && c == '\n')) {
      err = {line, "unterminated string literal"};
      return false;
    }
    if (c == quote) {
      if (!triple) break;
      if (peekc() == quote && peekc(1) == quote) { pos += 2; break; }
      buf.push_back((char)c);
      continue;
    }
    if (c == '\n') line++;
    if (c == '\\' && !raw) {
      if (!read_escape(buf, byts)) return false;
      continue;
    }
    // raw 串：反斜杠与紧随的字符成对原样保留（CPython 的词法规则）——r"a\"b" 是 a\"b（引号不结束
    // 字符串）、r"a\\" 是 a 加两个反斜杠（第二个反斜杠吞掉的是第一个的配对，后面的引号照常结束）。
    // 2026-11-26（中低危清单）：此前只推入反斜杠，r"a\"b" 在 \" 处提前结束
    if (c == '\\' && raw) {
      int n = getc_();
      if (n == -1 || (!triple && (n == '\n' || n == '\r'))) {
        err = {line, "unterminated string literal"};
        return false;
      }
      if (n == '\n') line++;
      buf.push_back('\\');
      buf.push_back((char)n);
      continue;
    }
    buf.push_back((char)c);
  }
  t.kind = TK_STRING;
  t.str = pyl_str_new(vm, buf.data(), (uint32_t)buf.size(), false);
  return true;
}

// f-string 内部：字面量 {expr[:spec][!conv]} 字面量 ...
// raw：rf"…" 前缀（2026-11-25 起传入——此前进 f-string 时丢掉 raw 标志）
bool Lexer::lex_fstring_inner(std::vector<FStrPart>& parts, char quote, bool triple, bool raw) {
  std::string lit;
  while (true) {
    int c = peekc();
    if (c == -1 || (!triple && c == '\n')) {
      err = {line, "unterminated f-string"};
      return false;
    }
    if (c == quote) {
      pos++;
      if (!triple) break;
      if (peekc() == quote && peekc(1) == quote) { pos += 2; break; }
      lit.push_back((char)quote);
      continue;
    }
    if (c == '\n') { line++; lit.push_back('\n'); pos++; continue; }
    if (c == '{') {
      if (peekc(1) == '{') { lit.push_back('{'); pos += 2; continue; }  // {{ 转义：入一个 {（2026-11-25 起；原入两个）
      pos++;  // 进入表达式
      // 读表达式源码到深度0的 '}' 或 ':'；支持嵌套括号与字符串中的 ':'/'}'
      std::string expr;
      int depth = 0;
      char instr = 0;
      bool esc = false;  // A5：串内反斜杠奇偶追踪（'\\'' 的被转义反斜杠不得再转义引号）
      while (true) {
        int e = peekc();
        if (e == -1 || e == '\n') { err = {line, "unterminated f-string expression"}; return false; }
        if (instr) {
          expr.push_back((char)e);
          if (esc) esc = false;              // 前置反斜杠已消费本字符
          else if (e == '\\') esc = true;
          else if (e == instr) instr = 0;
          pos++;
          continue;
        }
        if (e == '\'' || e == '"') { instr = (char)e; esc = false; expr.push_back((char)e); pos++; continue; }
        if (e == '(' || e == '[' || e == '{') { depth++; expr.push_back((char)e); pos++; continue; }
        if (e == ')' || e == ']') { depth--; expr.push_back((char)e); pos++; continue; }
        if (e == '}') {  // 括号深度内的 '}'（字典 / 集合字面量）：减深度，不是表达式结束
          //（2026-11-25，审核报告"高危 24"：此前只加不减，f"{ {1: 2} }" 报 unterminated）
          if (depth == 0) break;
          depth--;
          expr.push_back((char)e);
          pos++;
          continue;
        }
        // depth 0 的 "!r/s/a" 紧跟 ':' 或 '}' → 转换分隔符，表达式到此为止
        //（"!=" 后随 '='，不受影响）
        if (e == '!' && depth == 0) {
          int c1 = peekc(1), c2 = peekc(2);
          if ((c1 == 'r' || c1 == 's' || c1 == 'a') && (c2 == ':' || c2 == '}' || c2 == -1))
            break;
        }
        if (e == ':' && depth == 0) break;
        expr.push_back((char)e);
        pos++;
      }
      FStrPart p{};
      p.lit = pyl_str_new(vm, lit.data(), (uint32_t)lit.size(), false);
      lit.clear();
      p.expr = expr;
      p.conv = 0;
      // v0.7 自文档 {expr=}：expr 尾（跳空白）为 '=' 且其前为表达式字符
      //（名/数字/右括号/引号——排除 ==/<=/>=/!= 等比较尾），则 '=' 及其后空格
      // 全部转为回显文本（CPython 语义：f'{x = }' → "x = " + str(x)）
      {
        size_t el = expr.size(), eqp = el;
        while (eqp > 0 && (expr[eqp - 1] == ' ' || expr[eqp - 1] == '\t')) eqp--;
        if (eqp > 0 && expr[eqp - 1] == '=' && eqp >= 2) {
          size_t pv = eqp - 1;
          while (pv > 0 && (expr[pv - 1] == ' ' || expr[pv - 1] == '\t')) pv--;  // 名与 = 间空格
          char prev = pv > 0 ? expr[pv - 1] : 0;
          bool exprish = (prev >= 'a' && prev <= 'z') || (prev >= 'A' && prev <= 'Z') ||
                          (prev >= '0' && prev <= '9') || prev == '_' || (unsigned char)prev >= 0x80 ||
                          prev == ')' || prev == ']' || prev == '\'' || prev == '"';
          if (exprish) {
            p.eq = expr.substr(0, el);          // 原文整体（含 '=' 与尾空格）
            p.expr = expr.substr(0, pv);        // 真表达式（去空白/=: 保留原文其余部分）
          }
        }
      }
      // 转换 / 规格（Python 语法次序：{expr!conv:spec}，转换在前）
      if (peekc() == '!') {
        pos++;
        int cv = getc_();
        if (cv != 's' && cv != 'r' && cv != 'a') {
          err = {line, "invalid f-string conversion"};
          return false;
        }
        p.conv = (char)cv;
      }
      if (peekc() == ':') {
        pos++;
        std::string spec;
        int sdepth = 0;
        while (true) {
          int e = peekc();
          if (e == -1 || e == '\n') { err = {line, "unterminated f-string spec"}; return false; }
          if (e == '{') {  // 嵌套 {expr} 规格：整体透传（v1 不展开嵌套表达式）
            sdepth++;
            spec.push_back((char)e);
            pos++;
            continue;
          }
          if (e == '}') {
            if (sdepth > 0) { sdepth--; spec.push_back((char)e); pos++; continue; }
            break;
          }
          spec.push_back((char)e);
          pos++;
        }
        p.spec = spec;
      }
      if (peekc() != '}') { err = {line, "expected '}' in f-string"}; return false; }
      pos++;
      parts.push_back(p);
      continue;
    }
    if (c == '}' && peekc(1) == '}') { lit.push_back('}'); pos += 2; continue; }  // }} 转义：入一个 }
    if (c == '\\') {
      // 字面段的反斜杠（2026-11-25，审核报告"高危 24"；此前一律报错，CPython 3.12 起允许）：
      // 非 raw 走与普通串同一套转义（含 \n、\t、\u…），raw 的反斜杠与下一个字符成对原样保留
      if (raw) {
        int n = peekc(1);
        // raw f-string 字面段（第二轮审核 Reg-12b）：只对 \\ 与 \" 成对吞下防提前闭串，
        // 遇到 \{ / \} 仅保留 '\'，把 '{' / '}' 留给下一轮按插值/转义界符处理（CPython: rf"\{x}" → "\1"）
        if (n == -1 || (!triple && n == '\n')) { err = {line, "unterminated string literal"}; return false; }
        if (n == quote || n == '\\') {
          lit.push_back('\\');
          lit.push_back((char)n);
          pos += 2;
        } else {
          lit.push_back('\\');
          pos += 1;
        }
        continue;
      }
      pos++;
      if (!read_escape(lit, false)) return false;
      continue;
    }
    lit.push_back((char)c);
    pos++;
  }
  if (lit.size() || parts.empty()) {
    FStrPart p{};
    p.lit = pyl_str_new(vm, lit.data(), (uint32_t)lit.size(), false);
    p.conv = 0;
    parts.push_back(p);
  }
  return true;
}

bool Lexer::lex_op(Token& t) {
  struct OpEntry { const char* s; Pop p; };
  static const OpEntry OPS[] = {
    {"...", P_DOT3}, {"->", P_ARROW},
    {"??=", P_AUG_QQ},  // 须先于 "??"（线性首匹配）
    {"??.", P_QQDOT},  // 须先于 "??"（线性首匹配）
    {"?.", P_OPTDOT}, {"??", P_QQ},
    {"**=", P_AUG_POW}, {"//=", P_AUG_DSLASH}, {"<<=", P_AUG_SHL}, {">>=", P_AUG_SHR},
    {"**", P_DSTAR}, {"//", P_DSLASH}, {"<<", P_SHL}, {">>", P_SHR},
    {"<=", P_LE}, {">=", P_GE}, {"==", P_EQ}, {"!=", P_NE},
    {"+=", P_AUG_PLUS}, {"-=", P_AUG_MINUS}, {"*=", P_AUG_STAR}, {"/=", P_AUG_DIV},
    {"%=", P_AUG_MOD}, {"&=", P_AUG_AND}, {"|=", P_AUG_OR}, {"^=", P_AUG_XOR},
    {"@", P_AT}, {"@=", P_AUG_AT},
    {"(", P_LP}, {")", P_RP}, {"[", P_LB}, {"]", P_RB}, {"{", P_LC}, {"}", P_RC},
    {",", P_COMMA}, {":", P_COLON}, {";", P_SEMI}, {".", P_DOT},
    {"+", P_PLUS}, {"-", P_MINUS}, {"*", P_STAR}, {"/", P_SLASH}, {"%", P_MOD},
    {"<", P_LT}, {">", P_GT}, {"=", P_ASSIGN},
    {"&", P_BAND}, {"|>", P_PIPE}, {"|", P_BOR}, {"^", P_BXOR}, {"~", P_BNOT},
  };
  for (auto& e : OPS) {
    size_t n = strlen(e.s);
    if (pos + n <= len && memcmp(src + pos, e.s, n) == 0) {
      pos += (uint32_t)n;
      t.kind = TK_OP;
      t.op = (uint8_t)e.p;
      return true;
    }
  }
  err = {line, "unexpected character"};
  return false;
}

}  // namespace pyl

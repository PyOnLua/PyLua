// lexer.cpp — 缩进敏感词法分析实现。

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
  line_starts.reserve(64);
  line_starts.push_back(col_origin);
  for (uint32_t i = col_origin; i < n; i++)
    if (s[i] == '\n') line_starts.push_back(i + 1);
}

// 当前列号（1 基）：二分定位行首（O(log 行数)）
uint16_t Lexer::tok_col() {
  if (line_starts.empty() || pos < line_starts[0]) return 1;
  auto it = std::upper_bound(line_starts.begin(), line_starts.end(), pos);
  uint32_t start = *(it - 1);
  uint32_t c = pos - start + 1;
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
      // EOF 且括号未闭合：88 行守卫（paren_depth==0）不满足 →必须在此报错，否则 at_line_start 循环死转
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
    t.src_pos = pos;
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
        // 双字符前缀只允许 r 与 b/f 组合（rb/br/rf/fr）：rr""、ff""、bb"" 等非法
        bool ok2 = (lo == 'r' && (lo1 == 'b' || lo1 == 'f')) ||
                   (lo1 == 'r' && (lo == 'b' || lo == 'f'));
        if (!ok2) {
          err = {line, "invalid string prefix"};
          return {};
        }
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
    if (c == '.' && peekc(1) >= '0' && peekc(1) <= '9') {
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
    bool any = false, over = false, prev_digit = false, lead_us = false;
    std::string digits;
    while (true) {
      int c = peekc();
      if (c == '_') {
        // PEP 515：前缀后允许一个下划线；其余下划线必须夹在数字之间。
        int nd = pyl_hexval(peekc(1));
        if (!((prev_digit || (!any && !lead_us)) && nd >= 0 && nd < base)) {
          err = {line, "invalid number literal"};
          return false;
        }
        lead_us = !prev_digit;
        prev_digit = false;
        pos++;
        continue;
      }
      int d = pyl_hexval(c);
      if (d < 0 || d >= base) break;
      digits.push_back((char)c);
      if (!over) {
        if (v > (UINT64_MAX - (uint64_t)d) / (uint64_t)base) over = true;  // 超 u64：仍收数字
        else v = v * (uint64_t)base + (uint64_t)d;
      }
      any = true;
      prev_digit = true;
      pos++;
    }
    if (!any || !prev_digit) {
      err = {line, "invalid number literal"};
      return false;
    }
    if (!over && v <= (uint64_t)INT64_MAX) {
      t.kind = TK_INT;
      t.ival = (int64_t)v;
      return true;
    }
    // 超 i64 界：大整数字面量
    t.kind = TK_INT;
    t.op = 2;
    t.ival = base;
    t.str = pyl_str_new(vm, digits.data(), (uint32_t)digits.size(), false);
    return true;
  }
  bool prev_digit = false;
  if (peekc() != '.') {  // 前导点小数（.5）没有整数部分
    while (true) {
      int c = peekc();
      if (c >= '0' && c <= '9') { prev_digit = true; pos++; continue; }
      if (c == '_') {
        int nx = peekc(1);
        if (!prev_digit || nx < '0' || nx > '9') {
          err = {line, "invalid number literal"};
          return false;
        }
        prev_digit = false;
        pos++;
        continue;
      }
      break;
    }
    if (!prev_digit) {
      err = {line, "invalid number literal"};
      return false;
    }
  }
  if (peekc() == '.' && peekc(1) != '.') {  // 排除 "1.."
    is_float = true;
    pos++;
    bool frac_digit = false;
    while (true) {
      int c = peekc();
      if (c >= '0' && c <= '9') { frac_digit = true; pos++; continue; }
      if (c == '_') {
        int nx = peekc(1);
        if (!frac_digit || nx < '0' || nx > '9') {
          err = {line, "invalid number literal"};
          return false;
        }
        frac_digit = false;
        pos++;
        continue;
      }
      break;
    }
  }
  if (peekc() == 'e' || peekc() == 'E') {
    int off = 1;
    if (peekc(1) == '+' || peekc(1) == '-') off = 2;
    if (peekc(off) >= '0' && peekc(off) <= '9') {
      is_float = true;
      pos += off;
      bool exp_digit = false;
      while (true) {
        int c = peekc();
        if (c >= '0' && c <= '9') { exp_digit = true; pos++; continue; }
        if (c == '_') {
          int nx = peekc(1);
          if (!exp_digit || nx < '0' || nx > '9') {
            err = {line, "invalid number literal"};
            return false;
          }
          exp_digit = false;
          pos++;
          continue;
        }
        break;
      }
    }
  }
  std::string s(src + start, pos - start);
  s.erase(std::remove(s.begin(), s.end(), '_'), s.end());
  if (is_float) {
    t.kind = TK_FLOAT;
    // strtod 受 LC_NUMERIC 影响（宿主 setlocale 后 "1.5" 会被截断成 1）——走 locale 无关解析
    double dv = 0.0;
    str_to_double_l10n(s.c_str(), &dv);  // 文法已确保可解析，失败不可达
    t.dval = dv;
    return true;
  }
  int64_t v = 0;
  if (!str_to_int64(s.data(), (uint32_t)s.size(), &v) || v < 0) {
    // 超 i64 界：大整数字面量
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

static int hexval(int c) { return pyl_hexval(c); }

// 转义解码，写入 buf。byts：bytes 字面量语境（\x / 八进制直塞字节，\u / \U 原样保留）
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
    case 'z': {
      int c2 = peekc();
      while (c2 == ' ' || c2 == '\t' || c2 == '\r' || c2 == '\n') {
        if (c2 == '\n') line++;
        pos++;
        c2 = peekc();
      }
      break;
    }
    case '\n': line++; break;  // 串内 \<LF> 续行：两字符都不入串
    case '\r':
      if (peekc() == '\n') pos++;
      line++;
      break;
    case 'x': {
      int h1 = hexval(getc_()), h2 = hexval(getc_());
      if (h1 < 0 || h2 < 0) { err = {line, "invalid \\x escape"}; return false; }
      uint32_t cp = (uint32_t)(h1 * 16 + h2);
      // 语境分流：bytes 字面量直塞字节（b'\xff' 即 0xFF，CPython 同）
      if (byts || cp < 0x80) {
        buf.push_back((char)cp);
      } else {
        char ub[2] = { (char)(0xC0 | (cp >> 6)), (char)(0x80 | (cp & 0x3F)) };
        buf.append(ub, 2);
      }
      break;
    }
    case 'u': case 'U': {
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
      // 拒绝非法码点（>0x10FFFF 与代理对）
      if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        err = {line, "unicode escape out of range"}; return false;
      }
      char ub[4];
      buf.append(ub, pyl_utf8_enc(ub, cp));
      break;
    }
    default:
      if (e >= '0' && e <= '7') {  // 八进制 \NNN（至多 3 位；'\0' 同路径，"\070"=chr(0o70)）
        int v = e - '0', n = 1;
        while (n < 3 && peekc() >= '0' && peekc() <= '7') { v = v * 8 + (getc_() - '0'); n++; }
        if (v > 0xFF) { err = {line, "octal escape out of range"}; return false; }
        uint32_t cp = (uint32_t)v;
        if (byts || cp < 0x80) {
          buf.push_back((char)cp);  // bytes 直塞字节 / ASCII 同形
        } else {
          // str 语境 \NNN 是码点 U+0NNN——≥0x80 须 UTF-8 编码（\x 路径同型）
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
    // raw 串：反斜杠与紧随的字符成对原样保留（CPython 的词法规则）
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
      if (peekc(1) == '{') { lit.push_back('{'); pos += 2; continue; }
      pos++;  // 进入表达式
      // 读表达式源码到深度0的 '}' 或 ':'；支持嵌套括号与字符串中的 ':'/'}'
      std::string expr;
      int depth = 0;
      char instr = 0;
      bool esc = false;  // 串内反斜杠奇偶追踪（'\\'' 的被转义反斜杠不得再转义引号）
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
        if (e == ')' || e == ']') {
          if (depth == 0) {  // 表达式内无对应开括号：按语法错误报（此前会损害后续深度判定）
            err = {line, e == ')' ? "f-string: unmatched ')'" : "f-string: unmatched ']'"};
            return false;
          }
          depth--;
          expr.push_back((char)e);
          pos++;
          continue;
        }
        if (e == '}') {
          if (depth == 0) break;
          depth--;
          expr.push_back((char)e);
          pos++;
          continue;
        }
        // depth 0 的 "!r/s/a" 紧跟 ':' 或 '}' → 转换分隔符，表达式到此为止（"!=" 后随 '='，不受影响）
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
    if (c == '}') { err = {line, "f-string: single '}' is not allowed"}; return false; }  // 孤立 }（CPython 同）
    if (c == '\\') {
      if (raw) {
        int n = peekc(1);
        // raw f-string 字面段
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
    {"\?\?=", P_AUG_QQ},  // 须先于 "??"（线性首匹配）
    {"??.", P_QQDOT},  // 须先于 "??"（线性首匹配）
    {"?.", P_OPTDOT}, {"??", P_QQ},
    {"**=", P_AUG_POW}, {"//=", P_AUG_DSLASH}, {"<<=", P_AUG_SHL}, {">>=", P_AUG_SHR},
    {"**", P_DSTAR}, {"//", P_DSLASH}, {"<<", P_SHL}, {">>", P_SHR},
    {"<=", P_LE}, {">=", P_GE}, {"==", P_EQ}, {"!=", P_NE},
    {"+=", P_AUG_PLUS}, {"-=", P_AUG_MINUS}, {"*=", P_AUG_STAR}, {"/=", P_AUG_DIV},
    {"%=", P_AUG_MOD}, {"&=", P_AUG_AND}, {"|=", P_AUG_OR}, {"^=", P_AUG_XOR},
    {"@=", P_AUG_AT}, {"@", P_AT},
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

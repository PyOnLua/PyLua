// lexer.h — 缩进敏感词法分析器（INDENT/DEDENT token，Python 风格）。
#pragma once
#include "../pyl.h"
#include <vector>
#include <string>

namespace pyl {

enum Tk : uint8_t {
  TK_EOF = 0, TK_NEWLINE, TK_INDENT, TK_DEDENT,
  TK_NAME, TK_INT, TK_FLOAT, TK_STRING, TK_FSTRING,
  TK_KEYWORD, TK_OP,
  TK_ERROR
};

struct FStrPart {
  Str* lit;     // 字面前缀（可为空）
  std::string expr;  // 子表达式源码
  std::string spec;  // 格式规格（':' 后）
  char conv;     // '!s' '!r' '!a' 或 0
};

struct Token {
  Tk kind;
  uint8_t kw;        // TK_KEYWORD: 关键字 id（KW_*）
  uint8_t op;        // TK_OP: OP_* 运算符 id（复用解析器自定义枚举 P_*）
  uint32_t line;
  int64_t ival;
  double dval;
  Str* str;          // TK_STRING / TK_NAME / TK_KEYWORD 名
  std::vector<FStrPart> fparts;  // TK_FSTRING
};

// 运算符/分隔符 id
enum Pop : uint8_t {
  P_LP, P_RP, P_LB, P_RB, P_LC, P_RC, P_COMMA, P_COLON, P_SEMI, P_DOT,
  P_DOT3,           // ...
  P_PLUS, P_MINUS, P_STAR, P_DSTAR, P_SLASH, P_DSLASH, P_MOD, P_AT,
  P_LT, P_GT, P_LE, P_GE, P_EQ, P_NE, P_ASSIGN,
  P_AUG_PLUS, P_AUG_MINUS, P_AUG_STAR, P_AUG_DIV, P_AUG_DSLASH, P_AUG_MOD,
  P_AUG_AND, P_AUG_OR, P_AUG_XOR, P_AUG_SHL, P_AUG_SHR, P_AUG_POW, P_AUG_AT,
  P_BAND, P_BOR, P_BXOR, P_SHL, P_SHR, P_BNOT,
  P_ARROW,  // ->
  P_OPTDOT, // ?.（空安全属性访问，PyLua 扩展）
  P_QQ,     // ??（空值合并，PyLua 扩展）
  P_QQDOT,  // ??.（全吞可选链：缺键/缺属性亦得 None，PyLua 扩展）
  P_PIPE    // |>（管道：值注入为右侧调用首个实参，PyLua 扩展）
};

// 关键字 id
enum Pkw : uint8_t {
  KW_FALSE, KW_NONE, KW_TRUE, KW_AND, KW_AS, KW_ASSERT, KW_ASYNC, KW_AWAIT,
  KW_BREAK, KW_CLASS, KW_CONTINUE, KW_DEF, KW_DEL, KW_ELIF, KW_ELSE, KW_EXCEPT,
  KW_FINALLY, KW_FOR, KW_FROM, KW_GLOBAL, KW_IF, KW_IMPORT, KW_IN, KW_IS,
  KW_LAMBDA, KW_NONLOCAL, KW_NOT, KW_OR, KW_PASS, KW_RAISE, KW_RETURN,
  KW_TRY, KW_WHILE, KW_WITH, KW_YIELD
};

struct LexError {
  uint32_t line;
  std::string msg;
};

// 词法分析：产出全部 token（一次性，无流式；源码规模有限）
struct Lexer {
  VM& vm;
  const char* src;
  uint32_t len;
  uint32_t pos = 0;
  uint32_t line = 1;
  int indent = 0;                 // 当前缩进列
  std::vector<int> indent_stack;  // 栈：{0}
  uint32_t paren_depth = 0;       // 括号内不产生 NEWLINE/INDENT
  bool at_line_start = true;
  bool last_was_newline = true;   // 逻辑行是否已结束
  std::string chunkname;
  LexError err;

  Lexer(VM& v, const char* s, uint32_t n, const char* name);
  std::vector<Token> run();       // 失败时 err 有效，返回空

private:
  int peekc(int off = 0);
  int getc_();
  bool lex_number(Token& t);
  bool lex_name(Token& t);
  bool lex_string(Token& t, bool raw, bool fstr);
  bool lex_fstring_inner(std::vector<FStrPart>& parts, char quote, bool triple);
  bool lex_op(Token& t);
  void handle_indentation(std::vector<Token>& out);
};

}  // namespace pyl

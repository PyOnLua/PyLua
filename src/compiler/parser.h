// parser.h — 递归下降（语句）+ Pratt（表达式）解析器（header-only）。
// NK_Try 布局：kids=body；a=handler 链头（Handler.d=下一个）；c=orelse；b=finally。
// NK_Def/Lambda：kids = [参数 ArgDef × ival] + body 语句。
#pragma once
#include "ast.h"
#include <new>

namespace pyl {

struct ParseError {
  uint32_t line;
  std::string msg;
};

struct Parser {
  VM& vm;
  std::vector<Token> toks;
  size_t p = 0;
  NodeArena& arena;
  ParseError err;
  std::string chunkname;

  Parser(VM& v, std::vector<Token> t, NodeArena& ar, const char* name)
      : vm(v), toks(std::move(t)), arena(ar), chunkname(name ? name : "<string>") {}

  Token& cur() { return toks[p]; }
  Token& peek(int n = 1) { return toks[p + n < toks.size() ? p + n : toks.size() - 1]; }
  bool at(Tk k) { return cur().kind == k; }
  bool at_kw(Pkw k) { return cur().kind == TK_KEYWORD && cur().kw == k; }
  bool at_op(Pop o) { return cur().kind == TK_OP && cur().op == o; }
  void advance() { if (cur().kind != TK_EOF) p++; }
  bool expect_op(Pop o, const char* what) {
    if (at_op(o)) { advance(); return true; }
    err = {cur().line, std::string("expected ") + what};
    return false;
  }
  bool expect_newline() {
    if (at(TK_EOF)) return true;
    if (at(TK_NEWLINE)) { advance(); return true; }
    err = {cur().line, "expected newline"};
    return false;
  }
  Node* nd(NK k) {
    Node* n = arena.alloc();
    n->kind = k;
    n->line = cur().line;
    n->col = cur().col;
    return n;
  }

  Node* parse_module() {
    Node* m = nd(NK_Block);
    while (!at(TK_EOF)) {
      if (at(TK_NEWLINE)) { advance(); continue; }
      if (at(TK_INDENT) || at(TK_DEDENT)) { err = {cur().line, "unexpected indent"}; return nullptr; }
      Node* s = parse_statement();
      if (!s) return nullptr;
      m->kids.push_back(s);
    }
    return m;
  }

  Node* parse_block() {
    if (!expect_op(P_COLON, "':'")) return nullptr;
    return parse_block_tail();
  }
  // ':' 已消费后的块体（换行+INDENT 或同行简单语句）
  Node* parse_block_tail() {
    if (at(TK_NEWLINE)) {
      advance();
      if (!at(TK_INDENT)) { err = {cur().line, "expected an indented block"}; return nullptr; }
      advance();
      Node* b = nd(NK_Block);
      while (!at(TK_DEDENT) && !at(TK_EOF)) {
        if (at(TK_NEWLINE)) { advance(); continue; }
        Node* s = parse_statement();
        if (!s) return nullptr;
        b->kids.push_back(s);
      }
      if (!at(TK_DEDENT)) { err = {cur().line, "expected dedent"}; return nullptr; }
      advance();
      return b;
    }
    Node* b = nd(NK_Block);
    while (true) {
      Node* s = parse_simple_statement();
      if (!s) return nullptr;
      b->kids.push_back(s);
      if (at_op(P_SEMI)) { advance(); if (at(TK_NEWLINE) || at(TK_EOF)) break; continue; }
      break;
    }
    if (!expect_newline()) return nullptr;
    return b;
  }

  Node* parse_statement() {
    if (at_op(P_AT)) {  // 装饰器
      std::vector<Node*> decos;
      while (at_op(P_AT)) {
        advance();
        Node* d = parse_expr();
        if (!d) return nullptr;
        decos.push_back(d);
        if (!expect_newline()) return nullptr;
        while (at(TK_NEWLINE)) advance();
      }
      Node* target = nullptr;
      if (at_kw(KW_DEF)) target = parse_def();
      else if (at_kw(KW_CLASS)) target = parse_class();
      else {
        err = {cur().line, "decorators may only precede def or class"};
        return nullptr;
      }
      if (!target) return nullptr;
      Str* tname = target->str;  // 包装前捕获 def/class 名
      for (int i = (int)decos.size() - 1; i >= 0; i--) {
        Node* call = nd(NK_Call);
        call->a = decos[i];
        call->kids.push_back(target);
        call->line = decos[i]->line;
        target = call;
      }
      // 脱糖为赋值：name = deco(...)(def/class)。原实现直接返回 Call 当语句，
      // codegen 无对应分支（"bad stmt node"），且 def/class 名从未绑定——装饰器从未生效
      Node* nm = nd(NK_Name);
      nm->str = tname;
      nm->line = target->line;
      Node* assign = nd(NK_Assign);
      assign->kids.push_back(nm);
      assign->a = target;
      assign->line = target->line;
      return assign;
    }
    if (cur().kind == TK_KEYWORD) {
      switch (cur().kw) {
        case KW_IF: return parse_if();
        case KW_WHILE: return parse_while();
        case KW_FOR: return parse_for();
        case KW_DEF: return parse_def();
        case KW_CLASS: return parse_class();
        case KW_TRY: return parse_try();
        case KW_WITH: return parse_with();
        default: break;
      }
    }
    // match 软关键字：NAME("match") 且同行深度 0 处有 ':' → match 语句；
    // 否则是普通表达式（match(x) 调用 / match=1 赋值不受扰）
    if (at_name_kw("match") && match_stmt_ahead()) return parse_match();
    Node* b = nd(NK_Block);
    while (true) {
      Node* s = parse_simple_statement();
      if (!s) return nullptr;
      b->kids.push_back(s);
      if (at_op(P_SEMI)) { advance(); if (at(TK_NEWLINE) || at(TK_EOF)) break; continue; }
      break;
    }
    if (!expect_newline()) return nullptr;
    if (b->kids.size() == 1) return b->kids[0];
    return b;
  }

  Node* parse_simple_statement() {
    if (at_kw(KW_PASS)) { advance(); return nd(NK_Pass); }
    if (at_kw(KW_BREAK)) { advance(); return nd(NK_Break); }
    if (at_kw(KW_CONTINUE)) { advance(); return nd(NK_Continue); }
    if (at_kw(KW_RETURN)) {
      advance();
      Node* n = nd(NK_Return);
      if (at(TK_NEWLINE) || at(TK_EOF) || at_op(P_SEMI)) return n;
      n->a = parse_exprlist();
      return n;
    }
    if (at_kw(KW_RAISE)) {
      advance();
      Node* n = nd(NK_Raise);
      if (at(TK_NEWLINE) || at(TK_EOF) || at_op(P_SEMI)) return n;
      n->a = parse_expr();
      if (!n->a) return nullptr;
      if (at_kw(KW_FROM)) {
        advance();
        n->b = parse_expr();
      }
      return n;
    }
    if (at_kw(KW_GLOBAL) || at_kw(KW_NONLOCAL)) {
      bool is_global = at_kw(KW_GLOBAL);
      advance();
      Node* n = nd(is_global ? NK_Global : NK_Nonlocal);
      while (true) {
        if (!at(TK_NAME)) { err = {cur().line, "expected name"}; return nullptr; }
        Node* nm = nd(NK_Name);
        nm->str = cur().str;
        nm->line = cur().line;
        n->kids.push_back(nm);
        advance();
        if (at_op(P_COMMA)) { advance(); continue; }
        break;
      }
      return n;
    }
    if (at_kw(KW_IMPORT)) return parse_import();
    if (at_kw(KW_FROM)) return parse_import_from();
    if (at_kw(KW_DEL)) {
      advance();
      Node* n = nd(NK_Del);
      n->a = parse_target_list();
      return n;
    }
    if (at_kw(KW_ASSERT)) {
      advance();
      Node* n = nd(NK_Assert);
      n->a = parse_expr();
      if (!n->a) return nullptr;
      if (at_op(P_COMMA)) { advance(); n->b = parse_expr(); }
      return n;
    }
    if (at_kw(KW_ASYNC) || at_kw(KW_AWAIT)) {
      err = {cur().line, "async/await is not supported in this version"};
      return nullptr;
    }
    Node* lhs = parse_exprlist();
    if (!lhs) return nullptr;
    if (at_op(P_ASSIGN)) {
      Node* n = nd(NK_Assign);
      n->kids.push_back(lhs);
      while (at_op(P_ASSIGN)) {
        advance();
        Node* t = parse_exprlist();
        if (!t) return nullptr;
        if (at_op(P_ASSIGN)) {
          n->kids.push_back(t);
          continue;
        }
        n->a = t;
        return n;
      }
    }
    int aug = 0;
    if (cur().kind == TK_OP) {
      switch (cur().op) {
        case P_AUG_PLUS: aug = P_PLUS; break;     case P_AUG_MINUS: aug = P_MINUS; break;
        case P_AUG_STAR: aug = P_STAR; break;     case P_AUG_DIV: aug = P_SLASH; break;
        case P_AUG_DSLASH: aug = P_DSLASH; break; case P_AUG_MOD: aug = P_MOD; break;
        case P_AUG_POW: aug = P_DSTAR; break;     case P_AUG_AND: aug = P_BAND; break;
        case P_AUG_OR: aug = P_BOR; break;        case P_AUG_XOR: aug = P_BXOR; break;
        case P_AUG_SHL: aug = P_SHL; break;       case P_AUG_SHR: aug = P_SHR; break;
        default: aug = 0; break;
      }
    }
    if (aug) {
      advance();
      Node* n = nd(NK_AugAssign);
      n->a = lhs;
      n->op = aug;
      n->b = parse_expr();
      return n;
    }
    Node* n = nd(NK_ExprStmt);
    n->a = lhs;
    return n;
  }

  Node* parse_if() {
    advance();
    Node* n = nd(NK_If);
    n->a = parse_expr();
    if (!n->a) return nullptr;
    Node* blk = parse_block();
    if (!blk) return nullptr;
    n->kids = std::move(blk->kids);
    Node* cur_if = n;
    while (at_kw(KW_ELIF)) {
      advance();
      Node* e = nd(NK_If);
      e->a = parse_expr();
      if (!e->a) return nullptr;
      Node* eb = parse_block();
      if (!eb) return nullptr;
      e->kids = std::move(eb->kids);
      cur_if->c = e;
      cur_if = e;
    }
    if (at_kw(KW_ELSE)) {
      advance();
      Node* eb = parse_block();
      if (!eb) return nullptr;
      cur_if->c = eb;
    }
    return n;
  }

  Node* parse_while() {
    advance();
    Node* n = nd(NK_While);
    n->a = parse_expr();
    if (!n->a) return nullptr;
    Node* blk = parse_block();
    if (!blk) return nullptr;
    n->kids = std::move(blk->kids);
    if (at_kw(KW_ELSE)) {
      advance();
      Node* eb = parse_block();
      if (!eb) return nullptr;
      n->c = eb;
    }
    return n;
  }

  Node* parse_for() {
    advance();
    Node* n = nd(NK_For);
    n->a = parse_target_list();
    if (!n->a) return nullptr;
    if (!at_kw(KW_IN)) { err = {cur().line, "expected 'in'"}; return nullptr; }
    advance();
    n->b = parse_expr();
    if (!n->b) return nullptr;
    Node* blk = parse_block();
    if (!blk) return nullptr;
    n->kids = std::move(blk->kids);
    if (at_kw(KW_ELSE)) {
      advance();
      Node* eb = parse_block();
      if (!eb) return nullptr;
      n->c = eb;
    }
    return n;
  }

  Node* parse_def() {
    advance();  // def
    if (!at(TK_NAME)) { err = {cur().line, "expected function name"}; return nullptr; }
    Node* n = nd(NK_Def);
    n->str = cur().str;
    advance();
    if (!expect_op(P_LP, "'('")) return nullptr;
    // 参数注解 a: int——解析后丢弃（v0.4 兼容：让带注解代码可跑；lambda 不支持，同 Python）
    auto skip_annot = [&]() -> bool {
      if (at_op(P_COLON)) {
        advance();
        return parse_expr() != nullptr;
      }
      return true;
    };
    bool defaults_done = false;
    bool vararg_seen = false;      // 已见 *args 或裸 *：其后普通参数为仅关键字
    bool kwonly_mode = false;
    while (!at_op(P_RP)) {
      if (at_op(P_STAR)) {
        advance();
        if (at_op(P_COMMA) || at_op(P_RP)) {  // 裸 '*'：仅关键字分隔符
          if (vararg_seen || kwonly_mode) { err = {cur().line, "multiple '*' in parameters"}; return nullptr; }
          kwonly_mode = true;
          if (at_op(P_COMMA)) { advance(); continue; }
          break;
        }
        if (!at(TK_NAME)) { err = {cur().line, "expected name after '*'"}; return nullptr; }
        Node* pa = nd(NK_ArgDef);
        pa->str = cur().str;
        pa->star = true;
        advance();
        if (!skip_annot()) return nullptr;  // *args: tuple
        n->kids.push_back(pa);
        vararg_seen = true;
        kwonly_mode = true;  // *args 之后同样进入仅关键字区
        if (at_op(P_COMMA)) { advance(); continue; }
        break;
      }
      if (at_op(P_DSTAR)) {
        advance();
        if (!at(TK_NAME)) { err = {cur().line, "expected name after '**'"}; return nullptr; }
        Node* pa = nd(NK_ArgDef);
        pa->str = cur().str;
        pa->dstar = true;
        advance();
        if (!skip_annot()) return nullptr;  // **kw: dict
        n->kids.push_back(pa);
        if (at_op(P_COMMA)) { advance(); continue; }
        break;
      }
      if (!at(TK_NAME)) { err = {cur().line, "expected parameter name"}; return nullptr; }
      Node* pa = nd(NK_ArgDef);
      pa->str = cur().str;
      if (kwonly_mode) pa->op = 1;  // 仅关键字形参标记（codegen/绑定按此分流）
      advance();
      if (!skip_annot()) return nullptr;  // a: int
      if (at_op(P_ASSIGN)) {
        advance();
        pa->b = parse_expr();
        if (!pa->b) return nullptr;
        defaults_done = true;
      } else if (defaults_done && !kwonly_mode) {
        err = {cur().line, "non-default argument follows default argument"};
        return nullptr;
      }
      n->kids.push_back(pa);
      if (at_op(P_COMMA)) { advance(); continue; }
      break;
    }
    if (!expect_op(P_RP, "')'")) return nullptr;
    if (at_op(P_ARROW)) {
      advance();
      if (!parse_expr()) return nullptr;  // 返回注解忽略
    }
    Node* blk = parse_block();
    if (!blk) return nullptr;
    n->ival = (int64_t)n->kids.size();
    n->kids.insert(n->kids.end(), blk->kids.begin(), blk->kids.end());
    return n;
  }

  Node* parse_class() {
    advance();
    if (!at(TK_NAME)) { err = {cur().line, "expected class name"}; return nullptr; }
    Node* n = nd(NK_Class);
    n->str = cur().str;
    advance();
    if (at_op(P_LP)) {
      advance();
      while (!at_op(P_RP)) {
        Node* b = parse_expr();
        if (!b) return nullptr;
        n->kids.push_back(b);
        if (at_op(P_COMMA)) { advance(); continue; }
        break;
      }
      if (!expect_op(P_RP, "')'")) return nullptr;
    }
    Node* blk = parse_block();
    if (!blk) return nullptr;
    n->c = blk;
    return n;
  }

  Node* parse_try() {
    advance();
    Node* n = nd(NK_Try);
    Node* blk = parse_block();
    if (!blk) return nullptr;
    n->kids = std::move(blk->kids);
    Node* htail = nullptr;
    bool have_handler = false;
    while (at_kw(KW_EXCEPT)) {
      advance();
      Node* h = nd(NK_Handler);
      if (!at_op(P_COLON)) {
        h->a = parse_expr();
        if (!h->a) return nullptr;
      }
      if (at_kw(KW_AS)) {
        advance();
        if (!at(TK_NAME)) { err = {cur().line, "expected name after 'as'"}; return nullptr; }
        h->str = cur().str;
        advance();
      }
      Node* hb = parse_block();
      if (!hb) return nullptr;
      h->kids = std::move(hb->kids);
      if (!htail) n->a = h;
      else htail->d = h;
      htail = h;
      have_handler = true;
    }
    if (at_kw(KW_ELSE)) {
      if (!have_handler) { err = {cur().line, "'else' without 'except'"}; return nullptr; }
      advance();
      Node* eb = parse_block();
      if (!eb) return nullptr;
      n->c = eb;
    }
    if (at_kw(KW_FINALLY)) {
      advance();
      Node* fb = parse_block();
      if (!fb) return nullptr;
      n->b = fb;
    }
    if (!have_handler && !n->b) {
      err = {cur().line, "expected 'except' or 'finally' block"};
      return nullptr;
    }
    return n;
  }

  Node* parse_with() {
    advance();
    Node* n = nd(NK_With);
    while (true) {
      Node* it = nd(NK_WithItem);
      it->a = parse_expr();
      if (!it->a) return nullptr;
      if (at_kw(KW_AS)) {
        advance();
        if (!at(TK_NAME)) { err = {cur().line, "expected name after 'as'"}; return nullptr; }
        it->str = cur().str;
        advance();
      }
      n->kids.push_back(it);
      if (at_op(P_COMMA)) { advance(); continue; }
      break;
    }
    Node* blk = parse_block();
    if (!blk) return nullptr;
    n->c = blk;
    return n;
  }

  // ============ 模式匹配（v0.4）============
  // 软关键字判定：当前 NAME 与给定串相同
  bool at_name_kw(const char* s) {
    if (cur().kind != TK_NAME || !cur().str) return false;
    Str* t = cur().str;
    return t->len == strlen(s) && memcmp(t->data, s, t->len) == 0;
  }
  // "match" 后续 token 扫描：同一逻辑行内、括号深度 0 处出现 ':' → match 语句。
  // match(x) 调用（':' 在 () 内或不存在）、match = 1（无 ':')均不触发。
  bool match_stmt_ahead() {
    size_t i = p + 1;
    int depth = 0;
    while (i < toks.size()) {
      const Token& t = toks[i];
      if (t.kind == TK_NEWLINE || t.kind == TK_EOF) return false;
      if (t.kind == TK_OP) {
        if (t.op == P_LP || t.op == P_LB || t.op == P_LC) depth++;
        else if (t.op == P_RP || t.op == P_RB || t.op == P_RC) { if (depth) depth--; }
        else if (depth == 0 && t.op == P_COLON) return true;
      }
      i++;
    }
    return false;
  }

  Node* parse_match() {
    advance();  // match
    Node* n = nd(NK_Match);
    n->a = parse_expr();
    if (!n->a) return nullptr;
    if (!expect_op(P_COLON, "':'")) return nullptr;
    if (!expect_newline()) return nullptr;
    if (!at(TK_INDENT)) { err = {cur().line, "expected an indented block of 'case' clauses"}; return nullptr; }
    advance();
    while (!at(TK_DEDENT) && !at(TK_EOF)) {
      if (at(TK_NEWLINE)) { advance(); continue; }
      if (!at_name_kw("case")) { err = {cur().line, "expected 'case' clause"}; return nullptr; }
      advance();
      Node* cs = nd(NK_Case);
      cs->a = parse_pattern();
      if (!cs->a) return nullptr;
      if (at_kw(KW_IF)) {
        advance();
        cs->b = parse_expr();
        if (!cs->b) return nullptr;
      }
      if (!expect_op(P_COLON, "':'")) return nullptr;
      Node* blk = parse_block_tail();
      if (!blk) return nullptr;
      cs->kids = std::move(blk->kids);
      n->kids.push_back(cs);
    }
    if (!at(TK_DEDENT)) { err = {cur().line, "expected dedent"}; return nullptr; }
    advance();
    if (n->kids.empty()) { err = {n->line, "match statement requires at least one case"}; return nullptr; }
    return n;
  }

  // 模式：或 p1|p2（最低优先级）
  Node* parse_pattern() {
    Node* first = parse_pattern_term();
    if (!first) return nullptr;
    if (!at_op(P_BOR)) return first;
    Node* n = nd(NK_PatOr);
    n->kids.push_back(first);
    while (at_op(P_BOR)) {
      advance();
      Node* alt = parse_pattern_term();
      if (!alt) return nullptr;
      n->kids.push_back(alt);
    }
    return n;
  }

  Node* parse_pattern_term() {
    if (at_op(P_LB)) return parse_pattern_seq('[');
    if (at_op(P_LP)) {
      advance();
      if (at_op(P_RP)) {  // ()：空序列模式
        advance();
        return nd(NK_PatSeq);
      }
      Node* first = parse_pattern();
      if (!first) return nullptr;
      if (at_op(P_COMMA)) return parse_pattern_seq_tail(first, ')');
      if (!expect_op(P_RP, "')'")) return nullptr;  // (p)：分组
      return first;
    }
    return parse_pattern_atom();
  }

  Node* parse_pattern_seq(char open) {
    advance();  // [ 或 (
    if (open == '[' && at_op(P_RB)) {
      advance();
      return nd(NK_PatSeq);  // []：空序列
    }
    Node* first = at_op(P_STAR) ? parse_pattern_star_elem() : parse_pattern();
    if (!first) return nullptr;
    return parse_pattern_seq_tail(first, open == '[' ? ']' : ')');
  }
  // first 已解析；循环到闭括号。close = ']' 或 ')'
  Node* parse_pattern_seq_tail(Node* first, char close) {
    Pop closeop = close == ']' ? P_RB : P_RP;
    Node* n = nd(NK_PatSeq);
    n->kids.push_back(first);
    if (at_op(P_COMMA)) {
      advance();
      while (true) {
        if (cur().kind == TK_OP && cur().op == closeop) break;
        Node* el = at_op(P_STAR) ? parse_pattern_star_elem() : parse_pattern();
        if (!el) return nullptr;
        n->kids.push_back(el);
        if (at_op(P_COMMA)) { advance(); continue; }
        break;
      }
    }
    int stars = 0;
    for (Node* k : n->kids)
      if (k->star) stars++;
    if (stars > 1) { err = {n->line, "multiple starred patterns in sequence"}; return nullptr; }
    if (!expect_op(closeop, close == ']' ? "']'" : "')'")) return nullptr;
    return n;
  }
  // *rest（序列中段捕获；rest 为 NAME 或 _）
  Node* parse_pattern_star_elem() {
    advance();  // *
    if (!at(TK_NAME)) { err = {cur().line, "expected name after '*' in pattern"}; return nullptr; }
    Node* nm = nd(NK_Name);
    nm->str = cur().str;
    nm->star = true;
    advance();
    return nm;
  }

  Node* parse_pattern_atom() {
    if (at(TK_INT) || at(TK_FLOAT)) return parse_atom();
    if (at(TK_STRING)) return parse_atom();
    if (at_kw(KW_NONE)) { advance(); return nd(NK_None); }
    if (at_kw(KW_TRUE)) { advance(); return nd(NK_True); }
    if (at_kw(KW_FALSE)) { advance(); return nd(NK_False); }
    if (at_op(P_MINUS) || at_op(P_PLUS)) {  // -1 / +2.5（仅数值字面量）
      int sign = cur().op;
      advance();
      if (!at(TK_INT) && !at(TK_FLOAT)) { err = {cur().line, "expected number in pattern"}; return nullptr; }
      Node* num = parse_atom();
      if (sign == P_MINUS) {
        Node* u = nd(NK_UnaryOp);
        u->op = P_MINUS;
        u->a = num;
        return u;
      }
      return num;
    }
    if (at_op(P_LC)) return parse_pattern_map();
    if (at(TK_NAME)) {
      Node* e = nd(NK_Name);
      e->str = cur().str;
      advance();
      while (at_op(P_DOT) && peek().kind == TK_NAME) {  // 点分：值模式/类名
        advance();
        Node* at = nd(NK_Attribute);
        at->a = e;
        at->str = cur().str;
        advance();
        e = at;
      }
      if (at_op(P_LP)) {  // 类模式：仅关键字模式实参（位置模式实参报错）
        advance();
        Node* cp = nd(NK_ClassPat);
        cp->a = e;
        while (!at_op(P_RP)) {
          if (!at(TK_NAME)) { err = {cur().line, "expected attribute name in class pattern"}; return nullptr; }
          Str* attr = cur().str;
          advance();
          if (!at_op(P_ASSIGN)) {
            err = {cur().line, "positional patterns are not supported in class patterns (use name=pattern)"};
            return nullptr;
          }
          advance();
          Node* sub = parse_pattern();
          if (!sub) return nullptr;
          cp->names.push_back(attr);
          cp->kids.push_back(sub);
          if (at_op(P_COMMA)) { advance(); continue; }
          break;
        }
        if (!expect_op(P_RP, "')'")) return nullptr;
        return cp;
      }
      return e;  // 捕获名 / _（codegen 区分）/ 值模式（点分）
    }
    err = {cur().line, "invalid pattern"};
    return nullptr;
  }

  // {"k": p, ...}：字面量字符串键（部分匹配——多出的键不影响）
  Node* parse_pattern_map() {
    advance();  // {
    Node* n = nd(NK_PatMap);
    if (!at_op(P_RC)) {
      while (true) {
        if (!at(TK_STRING)) { err = {cur().line, "expected literal string key in mapping pattern"}; return nullptr; }
        Str* key = cur().str;
        advance();
        if (!expect_op(P_COLON, "':'")) return nullptr;
        Node* sub = parse_pattern();
        if (!sub) return nullptr;
        n->names.push_back(key);
        n->kids.push_back(sub);
        if (at_op(P_COMMA)) { advance(); if (at_op(P_RC)) break; continue; }
        break;
      }
    }
    if (!expect_op(P_RC, "'}'")) return nullptr;
    return n;
  }

  Node* parse_import() {
    advance();
    Node* n = nd(NK_Import);
    while (true) {
      if (!at(TK_NAME)) { err = {cur().line, "expected module name"}; return nullptr; }
      Node* im = nd(NK_Import);
      im->str = cur().str;
      advance();
      while (at_op(P_DOT) && peek().kind == TK_NAME) {  // 点分模块名：import a.b.c
        advance();  // .
        if (!at(TK_NAME)) { err = {cur().line, "expected module name after '.'"}; return nullptr; }
        Str* seg = cur().str;
        advance();
        std::string dotted(im->str->data, im->str->len);
        dotted.push_back('.');
        dotted.append(seg->data, seg->len);
        im->str = pyl_str_new(vm, dotted.data(), (uint32_t)dotted.size(), true);
      }
      if (at_kw(KW_AS)) {
        advance();
        if (!at(TK_NAME)) { err = {cur().line, "expected name"}; return nullptr; }
        im->names.push_back(cur().str);
        advance();
      }
      n->kids.push_back(im);
      if (at_op(P_COMMA)) { advance(); continue; }
      break;
    }
    return n;
  }

  Node* parse_import_from() {
    advance();
    Node* n = nd(NK_ImportFrom);
    if (!at(TK_NAME)) { err = {cur().line, "expected module name"}; return nullptr; }
    std::string mod = cur().str->data;
    advance();
    while (at_op(P_DOT)) {
      if (peek().kind == TK_NAME) {  // 点分：from a.b import ...
        advance();  // .
        if (!at(TK_NAME)) { err = {cur().line, "expected module name after '.'"}; return nullptr; }
        mod.push_back('.');
        mod.append(cur().str->data, cur().str->len);
        advance();
        continue;
      }
      err = {cur().line, "relative imports are not supported"};
      return nullptr;
    }
    n->str = pyl_str_new(vm, mod.data(), (uint32_t)mod.size(), true);
    if (!at_kw(KW_IMPORT)) { err = {cur().line, "expected 'import'"}; return nullptr; }
    advance();
    if (at_op(P_STAR)) {
      advance();
      n->star = true;
      return n;
    }
    auto parse_names = [&]() -> bool {
      while (true) {
        if (!at(TK_NAME)) { err = {cur().line, "expected name"}; return false; }
        Str* nm = cur().str;
        advance();
        Str* asname = nullptr;
        if (at_kw(KW_AS)) {
          advance();
          if (!at(TK_NAME)) { err = {cur().line, "expected name"}; return false; }
          asname = cur().str;
          advance();
        }
        n->names.push_back(nm);
        n->names.push_back(asname);
        if (at_op(P_COMMA)) { advance(); continue; }
        return true;
      }
    };
    if (at_op(P_LP)) {
      advance();
      if (!parse_names()) return nullptr;
      if (!expect_op(P_RP, "')'")) return nullptr;
      return n;
    }
    if (!parse_names()) return nullptr;
    return n;
  }

  Node* parse_target_list() {
    Node* first = parse_star_or_postfix();
    if (!first) return nullptr;
    if (!at_op(P_COMMA)) return first;
    Node* t = nd(NK_TupleE);
    t->kids.push_back(first);
    while (at_op(P_COMMA)) {
      advance();
      if (at_kw(KW_IN) || at_op(P_ASSIGN) || at(TK_NEWLINE) || at(TK_EOF) || at_op(P_COLON)) break;
      Node* e = parse_star_or_postfix();
      if (!e) return nullptr;
      t->kids.push_back(e);
    }
    return t;
  }

  // 目标元素：'*name' 星号解包目标（star 标记；至多一个，codegen 校验）
  Node* parse_star_or_postfix() {
    if (at_op(P_STAR)) {
      advance();
      Node* e = parse_postfix_expr();
      if (!e) return nullptr;
      if (e->kind != NK_Name) { err = {e->line, "starred assignment target must be a name"}; return nullptr; }
      e->star = true;
      return e;
    }
    return parse_postfix_expr();
  }

  Node* parse_exprlist() {
    Node* first = parse_star_or_postfix_expr();
    if (!first) return nullptr;
    if (!at_op(P_COMMA)) return first;
    Node* t = nd(NK_TupleE);
    t->kids.push_back(first);
    while (at_op(P_COMMA)) {
      advance();
      if (at(TK_NEWLINE) || at(TK_EOF) || at_op(P_ASSIGN) || at_op(P_SEMI) ||
          at_op(P_RP) || at_op(P_RB) || at_op(P_RC) || at_kw(KW_IN) || at_kw(KW_FOR))
        break;
      Node* e = parse_star_or_postfix_expr();
      if (!e) return nullptr;
      t->kids.push_back(e);
    }
    return t;
  }

  Node* parse_star_or_postfix_expr() {
    if (at_op(P_STAR)) {
      advance();
      Node* e = parse_postfix_expr();
      if (!e) return nullptr;
      if (e->kind != NK_Name) { err = {e->line, "starred assignment target must be a name"}; return nullptr; }
      e->star = true;
      return e;
    }
    return parse_expr();
  }

  Node* parse_expr() { return parse_ternary(); }

  // x |> f(args) ⟺ f(x, args...)：管道值注入为右侧调用首个位置实参（PyLua 扩展）。
  // 优先级：介于 ?? 与三元之间（比算术/比较/or/?? 更松——与算术混用需括号）
  Node* parse_ternary() {
    Node* val = parse_pipe();
    if (!val) return nullptr;
    if (at_kw(KW_IF)) {
      advance();
      Node* n = nd(NK_IfExp);
      n->b = val;
      n->a = parse_pipe();
      if (!n->a) return nullptr;
      if (!at_kw(KW_ELSE)) { err = {cur().line, "expected 'else'"}; return nullptr; }
      advance();
      n->c = parse_ternary();
      return n;
    }
    return val;
  }

  Node* parse_pipe() {
    Node* left = parse_qq();
    if (!left) return nullptr;
    while (at_op(P_PIPE)) {
      Node* n = nd(NK_BinOp);
      n->op = (int)P_PIPE;
      n->a = left;
      n->line = cur().line;
      advance();
      n->b = parse_qq();
      if (!n->b) return nullptr;
      left = n;
    }
    return left;
  }

  // a ?? b：空值合并（仅 None 触发；优先级介于 or 与管道之间，PyLua 扩展）
  Node* parse_qq() {
    Node* left = parse_or();
    if (!left) return nullptr;
    while (at_op(P_QQ)) {
      Node* n = nd(NK_BinOp);
      n->op = (int)P_QQ;
      n->a = left;
      n->line = cur().line;
      advance();
      n->b = parse_or();
      if (!n->b) return nullptr;
      left = n;
    }
    return left;
  }

  Node* parse_or() {
    Node* left = parse_and();
    if (!left) return nullptr;
    while (at_kw(KW_OR)) {
      Node* n = nd(NK_BoolOp);
      n->op = KW_OR;
      n->a = left;
      n->line = cur().line;
      advance();
      n->b = parse_and();
      if (!n->b) return nullptr;
      left = n;
    }
    return left;
  }
  Node* parse_and() {
    Node* left = parse_not();
    if (!left) return nullptr;
    while (at_kw(KW_AND)) {
      Node* n = nd(NK_BoolOp);
      n->op = KW_AND;
      n->a = left;
      n->line = cur().line;
      advance();
      n->b = parse_not();
      if (!n->b) return nullptr;
      left = n;
    }
    return left;
  }
  Node* parse_not() {
    if (at_kw(KW_NOT)) {
      Node* n = nd(NK_UnaryOp);
      n->op = KW_NOT;
      advance();
      n->a = parse_not();
      return n;
    }
    return parse_comparison();
  }

  enum { OP_IN_S = 100, OP_IS_S = 101, OP_NOT_IN_S = 102, OP_IS_NOT_S = 103 };

  Node* parse_comparison() {
    Node* first = parse_bitor();
    if (!first) return nullptr;
    std::vector<int> ops;
    std::vector<Node*> vals;
    vals.push_back(first);
    while (true) {
      int op = 0;
      if (cur().kind == TK_OP) {
        switch (cur().op) {
          case P_LT: op = P_LT; break; case P_GT: op = P_GT; break;
          case P_LE: op = P_LE; break; case P_GE: op = P_GE; break;
          case P_EQ: op = P_EQ; break; case P_NE: op = P_NE; break;
          default: op = 0; break;
        }
      } else if (at_kw(KW_IN)) op = OP_IN_S;
      else if (at_kw(KW_IS)) op = OP_IS_S;
      else if (at_kw(KW_NOT) && peek().kind == TK_KEYWORD && peek().kw == KW_IN) op = OP_NOT_IN_S;
      if (!op) break;
      if (op == OP_NOT_IN_S) { advance(); advance(); }
      else if (op == OP_IS_S) {
        advance();
        if (at_kw(KW_NOT)) { advance(); op = OP_IS_NOT_S; }
      } else advance();
      Node* rhs = parse_bitor();
      if (!rhs) return nullptr;
      ops.push_back(op);
      vals.push_back(rhs);
    }
    if (ops.empty()) return first;
    Node* n = nd(NK_Compare);
    n->a = vals[0];
    n->ops = std::move(ops);
    for (size_t i = 1; i < vals.size(); i++) n->kids.push_back(vals[i]);
    return n;
  }

  Node* binchain1(Node* (Parser::*next)(), Pop op) {
    Node* left = (this->*next)();
    while (left && at_op(op)) {
      Node* n = nd(NK_BinOp);
      n->op = (int)op;
      n->a = left;
      advance();
      n->b = (this->*next)();
      if (!n->b) return nullptr;
      left = n;
    }
    return left;
  }
  Node* binchain2(Node* (Parser::*next)(), Pop op1, Pop op2) {
    Node* left = (this->*next)();
    while (left && (at_op(op1) || at_op(op2))) {
      Node* n = nd(NK_BinOp);
      n->op = (int)cur().op;
      n->a = left;
      advance();
      n->b = (this->*next)();
      if (!n->b) return nullptr;
      left = n;
    }
    return left;
  }
  Node* binchain4(Node* (Parser::*next)(), Pop op1, Pop op2, Pop op3, Pop op4) {
    Node* left = (this->*next)();
    while (left && (at_op(op1) || at_op(op2) || at_op(op3) || at_op(op4))) {
      Node* n = nd(NK_BinOp);
      n->op = (int)cur().op;
      n->a = left;
      advance();
      n->b = (this->*next)();
      if (!n->b) return nullptr;
      left = n;
    }
    return left;
  }
  Node* parse_bitor() { return binchain1(&Parser::parse_bitxor, P_BOR); }
  Node* parse_bitxor() { return binchain1(&Parser::parse_bitand, P_BXOR); }
  Node* parse_bitand() { return binchain1(&Parser::parse_shift, P_BAND); }
  Node* parse_shift() { return binchain2(&Parser::parse_arith, P_SHL, P_SHR); }
  Node* parse_arith() { return binchain2(&Parser::parse_term, P_PLUS, P_MINUS); }
  Node* parse_term() { return binchain4(&Parser::parse_factor, P_STAR, P_SLASH, P_DSLASH, P_MOD); }

  Node* parse_factor() {
    if (at_op(P_PLUS) || at_op(P_MINUS) || at_op(P_BNOT)) {
      Node* n = nd(NK_UnaryOp);
      n->op = cur().op;
      advance();
      n->a = parse_factor();
      return n;
    }
    return parse_power();
  }
  Node* parse_power() {
    Node* base = parse_postfix_expr();
    if (base && at_op(P_DSTAR)) {
      Node* n = nd(NK_BinOp);
      n->op = P_DSTAR;
      n->a = base;
      advance();
      n->b = parse_factor();
      return n;
    }
    return base;
  }

  Node* parse_postfix_expr() {
    Node* e = parse_atom();
    if (!e) return nullptr;
    while (true) {
      if (at_op(P_DOT)) {
        advance();
        if (!at(TK_NAME)) { err = {cur().line, "expected attribute name"}; return nullptr; }
        Node* n = nd(NK_Attribute);
        n->a = e;
        n->str = cur().str;
        advance();
        e = n;
        continue;
      }
      if (at_op(P_OPTDOT)) {  // a?.b / a?.[i] / f?.(args)（空安全，PyLua 扩展）
        advance();
        if (at_op(P_LP)) {  // f?.(args)：可选调用（None → None 且实参不求值；仅位置实参）
          advance();
          Node* n = nd(NK_OptCall);
          n->a = e;
          while (!at_op(P_RP)) {
            if (at_op(P_STAR) || at_op(P_DSTAR) ||
                (at(TK_NAME) && peek().kind == TK_OP && peek().op == P_ASSIGN)) {
              err = {cur().line, "optional call supports positional arguments only"};
              return nullptr;
            }
            Node* arg = parse_expr();
            if (!arg) return nullptr;
            n->kids.push_back(arg);
            if (at_op(P_COMMA)) { advance(); continue; }
            break;
          }
          if (!expect_op(P_RP, "')'")) return nullptr;
          e = n;
          continue;
        }
        if (at_op(P_LB)) {  // a?.[i]
          advance();
          Node* n = nd(NK_OptSub);
          n->a = e;
          n->b = at_op(P_COLON) ? parse_slice(nullptr) : parse_subscript_list();
          if (!n->b) return nullptr;
          if (!expect_op(P_RB, "']'")) return nullptr;
          e = n;
          continue;
        }
        if (!at(TK_NAME)) { err = {cur().line, "expected attribute name after '?.'"}; return nullptr; }
        Node* n = nd(NK_OptAttr);
        n->a = e;
        n->str = cur().str;
        advance();
        e = n;
        continue;
      }
      if (at_op(P_QQDOT)) {  // a??.b / a??.[i]（全吞：缺键/缺属性亦得 None，PyLua 扩展）
        advance();
        if (at_op(P_LB)) {
          advance();
          Node* n = nd(NK_OptSub);
          n->op = 1;  // 全吞标记
          n->a = e;
          n->b = at_op(P_COLON) ? parse_slice(nullptr) : parse_subscript_list();
          if (!n->b) return nullptr;
          if (!expect_op(P_RB, "']'")) return nullptr;
          e = n;
          continue;
        }
        if (!at(TK_NAME)) { err = {cur().line, "expected attribute name after '??.'"}; return nullptr; }
        Node* n = nd(NK_OptAttr);
        n->op = 1;  // 全吞标记
        n->a = e;
        n->str = cur().str;
        advance();
        e = n;
        continue;
      }
      if (at_op(P_LP)) {
        advance();
        Node* n = nd(NK_Call);
        n->a = e;
        bool seen_kw = false;  // 关键字实参后禁普通位置实参（CPython SyntaxError；
        while (!at_op(P_RP)) {  // 否则 kw 尾置假设被打破 → 静默错位解释）
          if (at_op(P_STAR)) {
            advance();
            Node* arg = parse_expr();
            if (!arg) return nullptr;
            arg->star = true;
            n->kids.push_back(arg);
          } else if (at_op(P_DSTAR)) {
            advance();
            Node* arg = parse_expr();
            if (!arg) return nullptr;
            arg->dstar = true;
            n->kids.push_back(arg);
          } else if (at(TK_NAME) && peek().kind == TK_OP && peek().op == P_ASSIGN) {
            Str* nm = cur().str;
            advance();
            advance();
            Node* val = parse_expr();
            if (!val) return nullptr;
            n->names.push_back(nm);
            n->kids.push_back(val);
            seen_kw = true;
          } else {
            if (seen_kw) { err = {cur().line, "positional argument follows keyword argument"}; return nullptr; }
            Node* arg = parse_expr();
            if (!arg) return nullptr;
            if (at_kw(KW_FOR) && !arg->star && !arg->dstar)
              arg = parse_compr(arg, true, false, false);  // 生成器作实参：'(' 已由调用吃掉
            n->kids.push_back(arg);
          }
          if (at_op(P_COMMA)) { advance(); continue; }
          break;
        }
        if (!expect_op(P_RP, "')'")) return nullptr;
        e = n;
        continue;
      }
      if (at_op(P_LB)) {
        advance();
        Node* n = nd(NK_Subscript);
        n->a = e;
        n->b = at_op(P_COLON) ? parse_slice(nullptr) : parse_subscript_list();
        if (!n->b) return nullptr;
        if (!expect_op(P_RB, "']'")) return nullptr;
        e = n;
        continue;
      }
      break;
    }
    return e;
  }

  Node* parse_subscript_list() {
    Node* first = parse_slice_item();
    if (!first) return nullptr;
    if (!at_op(P_COMMA)) return first;
    Node* t = nd(NK_TupleE);
    t->kids.push_back(first);
    while (at_op(P_COMMA)) {
      advance();
      if (at_op(P_RB)) break;
      Node* e2 = parse_slice_item();
      if (!e2) return nullptr;
      t->kids.push_back(e2);
    }
    return t;
  }
  Node* parse_slice_item() {
    if (at_op(P_COLON)) return parse_slice(nullptr);
    Node* lo = parse_expr();
    if (!lo) return nullptr;
    if (at_op(P_COLON)) return parse_slice(lo);
    return lo;
  }
  Node* parse_slice(Node* lo) {
    Node* s = nd(NK_Slice);
    s->a = lo;
    if (at_op(P_COLON)) advance();
    if (!at_op(P_COLON) && !at_op(P_RB) && !at_op(P_COMMA)) {
      s->b = parse_expr();
      if (!s->b) return nullptr;
    }
    if (at_op(P_COLON)) {
      advance();
      if (!at_op(P_RB) && !at_op(P_COMMA)) {
        s->c = parse_expr();
        if (!s->c) return nullptr;
      }
    }
    return s;
  }

  Node* parse_atom() {
    Token& t = cur();
    switch (t.kind) {
      case TK_INT: {
        Node* n = nd(NK_Num);
        n->ival = t.ival;
        n->op = (t.op == 2) ? 2 : 0;  // v0.5：op=2 大整数字面量（str=数字串，ival=进制）
        if (t.op == 2) n->str = t.str;
        advance();
        return n;
      }
      case TK_FLOAT: {
        Node* n = nd(NK_Num);
        n->dval = t.dval;
        n->op = 1;
        advance();
        return n;
      }
      case TK_STRING: {
        Str* s = t.str;
        advance();
        while (at(TK_STRING)) {
          StrBuf sb;
          sb.init();
          sb.put(vm, s->data, s->len);
          sb.put(vm, cur().str->data, cur().str->len);
          s = sb.finish(vm, false);
          advance();
        }
        Node* n = nd(NK_Str);
        n->str = s;
        return n;
      }
      case TK_FSTRING: {
        Node* n = nd(NK_FStr);
        n->fparts = t.fparts;
        advance();
        return n;
      }
      case TK_NAME: {
        Node* n = nd(NK_Name);
        n->str = t.str;
        n->line = t.line;
        advance();
        return n;
      }
      case TK_KEYWORD: {
        switch (t.kw) {
          case KW_TRUE: advance(); return nd(NK_True);
          case KW_FALSE: advance(); return nd(NK_False);
          case KW_NONE: advance(); return nd(NK_None);
          case KW_LAMBDA: return parse_lambda();
          case KW_YIELD: {
            advance();
            Node* n = nd(NK_Yield);
            if (at_kw(KW_FROM)) {  // yield from expr：op=1 标记
              advance();
              n->op = 1;
              n->a = parse_expr();
              if (!n->a) return nullptr;
              return n;
            }
            if (!at(TK_NEWLINE) && !at(TK_EOF) && !at_op(P_RP) && !at_op(P_RB) && !at_op(P_RC) &&
                !at_op(P_COMMA) && !at_op(P_COLON) && !at_kw(KW_FOR) && !at_kw(KW_IF) &&
                !at_kw(KW_ELSE) && !at_kw(KW_IN))
              n->a = parse_expr();
            return n;
          }
          case KW_NOT: return parse_not();
          default:
            err = {t.line, "unexpected keyword in expression"};
            return nullptr;
        }
      }
      case TK_OP: {
        switch (t.op) {
          case P_LP: {
            advance();
            if (at_op(P_RP)) {
              advance();
              Node* n = nd(NK_TupleE);
              n->paren_tuple = true;
              return n;
            }
            Node* first = parse_expr();
            if (!first) return nullptr;
            if (at_op(P_COMMA)) {
              Node* tup = nd(NK_TupleE);
              tup->paren_tuple = true;
              tup->kids.push_back(first);
              while (at_op(P_COMMA)) {
                advance();
                if (at_op(P_RP)) break;
                Node* e2 = parse_expr();
                if (!e2) return nullptr;
                tup->kids.push_back(e2);
              }
              if (!expect_op(P_RP, "')'")) return nullptr;
              return tup;
            }
            if (at_kw(KW_FOR)) return parse_compr(first, true);  // 生成器表达式
            if (!expect_op(P_RP, "')'")) return nullptr;
            return first;
          }
          case P_LB: return parse_list_or_comp();
          case P_LC: return parse_dict_or_comp();
          default:
            err = {t.line, "unexpected token in expression"};
            return nullptr;
        }
      }
      default:
        err = {t.line, "unexpected token"};
        return nullptr;
    }
  }

  Node* parse_lambda() {
    advance();
    Node* n = nd(NK_Lambda);
    while (!at_op(P_COLON) && !at(TK_NEWLINE) && !at(TK_EOF)) {
      if (at_op(P_STAR) || at_op(P_DSTAR)) {
        err = {cur().line, "lambda *args not supported"};
        return nullptr;
      }
      if (!at(TK_NAME)) { err = {cur().line, "expected parameter"}; return nullptr; }
      Node* pa = nd(NK_ArgDef);
      pa->str = cur().str;
      advance();
      if (at_op(P_ASSIGN)) {
        advance();
        pa->b = parse_expr();
        if (!pa->b) return nullptr;
      }
      n->kids.push_back(pa);
      if (at_op(P_COMMA)) { advance(); continue; }
      break;
    }
    if (!expect_op(P_COLON, "':'")) return nullptr;
    n->b = parse_expr();
    if (!n->b) return nullptr;
    n->ival = (int64_t)n->kids.size();
    return n;
  }

  Node* parse_list_or_comp() {
    advance();
    if (at_op(P_RB)) {
      advance();
      return nd(NK_ListE);
    }
    Node* first = parse_expr();
    if (!first) return nullptr;
    if (at_kw(KW_FOR)) return parse_compr(first, false);
    Node* n = nd(NK_ListE);
    n->kids.push_back(first);
    while (at_op(P_COMMA)) {
      advance();
      if (at_op(P_RB)) break;
      Node* e2 = parse_expr();
      if (!e2) return nullptr;
      n->kids.push_back(e2);
    }
    if (!expect_op(P_RB, "']'")) return nullptr;
    return n;
  }

  Node* parse_dict_or_comp() {
    advance();
    if (at_op(P_RC)) {
      advance();
      return nd(NK_DictE);  // {} = 空 dict（与 Python 一致）
    }
    Node* k = parse_expr();
    if (!k) return nullptr;
    if (at_op(P_COLON)) {  // dict 路径
      advance();
      Node* v = parse_expr();
      if (!v) return nullptr;
      if (at_kw(KW_FOR)) {
        Node* pair = nd(NK_Pair);
        pair->a = k;
        pair->b = v;
        return parse_compr(pair, false, true);
      }
      Node* n = nd(NK_DictE);
      Node* p0 = nd(NK_Pair);
      p0->a = k;
      p0->b = v;
      n->kids.push_back(p0);
      while (at_op(P_COMMA)) {
        advance();
        if (at_op(P_RC)) break;
        Node* k2 = parse_expr();
        if (!k2) return nullptr;
        if (!expect_op(P_COLON, "':'")) return nullptr;
        Node* v2 = parse_expr();
        if (!v2) return nullptr;
        Node* pair = nd(NK_Pair);
        pair->a = k2;
        pair->b = v2;
        n->kids.push_back(pair);
      }
      if (!expect_op(P_RC, "'}'")) return nullptr;
      return n;
    }
    // set 路径：{expr, ...} / {expr for ...}
    if (at_kw(KW_FOR)) return parse_compr(k, false, false, true, true);
    Node* n = nd(NK_SetE);
    n->kids.push_back(k);
    while (at_op(P_COMMA)) {
      advance();
      if (at_op(P_RC)) break;
      Node* e2 = parse_expr();
      if (!e2) return nullptr;
      n->kids.push_back(e2);
    }
    if (!expect_op(P_RC, "'}'")) return nullptr;
    return n;
  }

  Node* parse_compr(Node* first, bool generator, bool is_dict = false, bool need_close = true,
                    bool is_set = false) {
    Node* n = nd(NK_Comp);
    n->a = first;
    n->star = generator;
    n->paren_tuple = is_dict;
    n->setlike = is_set;
    while (at_kw(KW_FOR)) {
      advance();
      Node* cf = nd(NK_CompFor);
      cf->a = parse_target_list();
      if (!cf->a) return nullptr;
      if (!at_kw(KW_IN)) { err = {cur().line, "expected 'in'"}; return nullptr; }
      advance();
      cf->b = parse_or();
      if (!cf->b) return nullptr;
      n->kids.push_back(cf);
      while (at_kw(KW_IF)) {
        advance();
        Node* ci = nd(NK_CompIf);
        ci->a = parse_or();
        if (!ci->a) return nullptr;
        n->kids.push_back(ci);
      }
    }
    if (generator) {
      if (need_close && !expect_op(P_RP, "')'")) return nullptr;  // 实参语境：')' 属外层调用
    } else if (is_set) {
      if (!expect_op(P_RC, "'}'")) return nullptr;
    } else if (is_dict) {
      if (!expect_op(P_RC, "'}'")) return nullptr;
    } else {
      if (!expect_op(P_RB, "']'")) return nullptr;
    }
    return n;
  }
};

}  // namespace pyl

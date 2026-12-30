// parser_pattern.cpp — PEP 634 模式匹配解析
#include "parser.h"

namespace pyl {

bool Parser::at_name_kw(const char *s) {
    if (cur().kind != TK_NAME || !cur().str)
        return false;
    Str *t = cur().str;
    return t->len == strlen(s) && memcmp(t->data, s, t->len) == 0;
}
// "match" 后续 token 扫描：同一逻辑行内、括号深度 0 处出现 ':' 且其后（跳换行）是 'case' → match 语句。
bool Parser::match_stmt_ahead() {
    size_t i = p + 1;
    int depth = 0;
    while (i < toks.size()) {
        const Token &t = toks[i];
        if (t.kind == TK_NEWLINE || t.kind == TK_EOF)
            return false;
        if (t.kind == TK_OP) {
            if (t.op == P_LP || t.op == P_LB || t.op == P_LC)
                depth++;
            else if (t.op == P_RP || t.op == P_RB || t.op == P_RC) {
                if (depth)
                    depth--;
            } else if (depth == 0 && t.op == P_COLON) {
                // 冒号后（跳换行与缩进 token）须是 'case' 软关键字
                size_t j = i + 1;
                while (j < toks.size() && (toks[j].kind == TK_NEWLINE || toks[j].kind == TK_INDENT))
                    j++;
                if (j >= toks.size())
                    return false;
                const Token &nt = toks[j];
                if (nt.kind != TK_NAME || !nt.str)
                    return false;
                Str *cs = nt.str;
                return cs->len == 4 && memcmp(cs->data, "case", 4) == 0;
            }
        }
        i++;
    }
    return false;
}

Node *Parser::parse_match() {
    advance(); // match
    Node *n = nd(NK_Match);
    n->a = parse_expr();
    if (!n->a)
        return nullptr;
    if (!expect_op(P_COLON, "':'"))
        return nullptr;
    if (!expect_newline())
        return nullptr;
    if (!at(TK_INDENT)) {
        err = {cur().line, "expected an indented block of 'case' clauses"};
        return nullptr;
    }
    advance();
    while (!at(TK_DEDENT) && !at(TK_EOF)) {
        if (at(TK_NEWLINE)) {
            advance();
            continue;
        }
        if (!at_name_kw("case")) {
            err = {cur().line, "expected 'case' clause"};
            return nullptr;
        }
        advance();
        Node *cs = nd(NK_Case);
        cs->a = parse_pattern();
        if (!cs->a)
            return nullptr;
        if (at_kw(KW_IF)) {
            advance();
            cs->b = parse_expr();
            if (!cs->b)
                return nullptr;
        }
        if (!expect_op(P_COLON, "':'"))
            return nullptr;
        Node *blk = parse_block_tail();
        if (!blk)
            return nullptr;
        cs->kids = std::move(blk->kids);
        n->kids.push_back(cs);
    }
    if (!at(TK_DEDENT)) {
        err = {cur().line, "expected dedent"};
        return nullptr;
    }
    advance();
    if (n->kids.empty()) {
        err = {n->line, "match statement requires at least one case"};
        return nullptr;
    }
    return n;
}

// 模式：或 p1|p2（最低优先级）。
Node *Parser::wrap_as_pattern(Node *top, std::vector<Str *> *caps) {
    if (!at_kw(KW_AS))
        return top;
    advance();
    if (!at(TK_NAME)) {
        err = {cur().line, "expected capture name after 'as'"};
        return nullptr;
    }
    Str *nm = cur().str;
    advance();
    if (nm->len == 1 && nm->data[0] == '_') {
        err = {cur().line, "cannot use '_' as a target"};
        return nullptr;
    }
    pat_capture(caps, nm);
    if (err.msg.size())
        return nullptr;
    Node *w = nd(NK_PatAs);
    w->a = top;
    w->str = nm;
    return w;
}

bool Parser::pat_caps_has(const std::vector<Str *> &caps, Str *nm) {
    for (Str *s : caps)
        if (s == nm || str_eq(s, nm))
            return true;
    return false;
}
bool Parser::pat_caps_merge(std::vector<Str *> *outer, const std::vector<Str *> &branch, uint32_t line) {
    for (Str *nm : branch) {
        if (pat_caps_has(*outer, nm)) {
            err = {line, "multiple assignments to name '" + std::string(nm->data, nm->len) + "' in pattern"};
            return false;
        }
    }
    for (Str *nm : branch)
        outer->push_back(nm);
    return true;
}
bool Parser::pat_caps_same(const std::vector<Str *> &a, const std::vector<Str *> &b) {
    if (a.size() != b.size())
        return false;
    for (Str *nm : a)
        if (!pat_caps_has(b, nm))
            return false;
    return true;
}
// 解析或模式（p1 | p2）：每个备选独立捕获集合，集合必须一致；捕获并入外层 caps
Node *Parser::parse_pat_or(std::vector<Str *> *caps) {
    std::vector<Str *> b0;
    Node *first = parse_pattern_term(&b0);
    if (!first)
        return nullptr;
    if (!at_op(P_BOR)) {
        if (!pat_caps_merge(caps, b0, cur().line))
            return nullptr;
        return first;
    }
    Node *n = nd(NK_PatOr);
    n->kids.push_back(first);
    while (at_op(P_BOR)) {
        advance();
        std::vector<Str *> bn;
        Node *alt = parse_pattern_term(&bn);
        if (!alt)
            return nullptr;
        if (!pat_caps_same(b0, bn)) {
            err = {alt->line, "alternative patterns bind different names"};
            return nullptr;
        }
        n->kids.push_back(alt);
    }
    if (!pat_caps_merge(caps, b0, first->line))
        return nullptr;
    return n;
}
Node *Parser::parse_pattern() {
    std::vector<Str *> caps;
    Node *top = parse_pat_or(&caps);
    if (!top)
        return nullptr;
    return wrap_as_pattern(top, &caps);
}
// 嵌套模式（序列元素/分组/类实参/映射值）：支持 |，捕获并入外层集合
Node *Parser::parse_pattern_nested(std::vector<Str *> *caps) {
    if (!nest_enter("patterns"))
        return nullptr;
    NestGuard ng_pat{depth};
    Node *top = parse_pat_or(caps);
    if (!top)
        return nullptr;
    return wrap_as_pattern(top, caps);
}
void Parser::pat_capture(std::vector<Str *> *caps, Str *name) {
    if (!name || (name->len == 1 && name->data[0] == '_'))
        return; // _ 通配可重复
    for (Str *s : *caps)
        if (s == name) {
            err = {cur().line,
                   "multiple assignments to name '" + std::string(name->data, name->len) + "' in pattern"};
            return;
        }
    caps->push_back(name);
}

Node *Parser::parse_pattern_term(std::vector<Str *> *caps) {
    if (at_op(P_LB))
        return parse_pattern_seq(caps, '[');
    if (at_op(P_LP)) {
        advance();
        if (at_op(P_RP)) { // 空序列模式
            advance();
            return nd(NK_PatSeq);
        }
        Node *first = parse_pattern_nested(caps);
        if (!first)
            return nullptr;
        if (at_op(P_COMMA))
            return parse_pattern_seq_tail(first, ')', caps);
        if (!expect_op(P_RP, "')'"))
            return nullptr; // (p)：分组
        return first;
    }
    return parse_pattern_atom(caps);
}

Node *Parser::parse_pattern_seq(std::vector<Str *> *caps, char open) {
    advance(); // [ 或
    if (open == '[' && at_op(P_RB)) {
        advance();
        return nd(NK_PatSeq); // []：空序列
    }
    Node *first = at_op(P_STAR) ? parse_pattern_star_elem(caps) : parse_pattern_nested(caps);
    if (!first)
        return nullptr;
    return parse_pattern_seq_tail(first, open == '[' ? ']' : ')', caps);
}
// first 已解析；循环到闭括号。close = ']' 或 ')'
Node *Parser::parse_pattern_seq_tail(Node *first, char close, std::vector<Str *> *caps) {
    Pop closeop = close == ']' ? P_RB : P_RP;
    Node *n = nd(NK_PatSeq);
    n->kids.push_back(first);
    if (at_op(P_COMMA)) {
        advance();
        while (true) {
            if (cur().kind == TK_OP && cur().op == closeop)
                break;
            Node *el = at_op(P_STAR) ? parse_pattern_star_elem(caps) : parse_pattern_nested(caps);
            if (!el)
                return nullptr;
            n->kids.push_back(el);
            if (at_op(P_COMMA)) {
                advance();
                continue;
            }
            break;
        }
    }
    int stars = 0;
    for (Node *k : n->kids)
        if (k->star)
            stars++;
    if (stars > 1) {
        err = {n->line, "multiple starred patterns in sequence"};
        return nullptr;
    }
    if (!expect_op(closeop, close == ']' ? "']'" : "')'"))
        return nullptr;
    return n;
}
// *rest（序列中段捕获；rest 为 NAME 或 _）
Node *Parser::parse_pattern_star_elem(std::vector<Str *> *caps) {
    advance();
    if (!at(TK_NAME)) {
        err = {cur().line, "expected name after '*' in pattern"};
        return nullptr;
    }
    Node *nm = nd(NK_Name);
    nm->str = cur().str;
    nm->star = true;
    pat_capture(caps, nm->str);
    if (err.msg.size())
        return nullptr;
    advance();
    return nm;
}

Node *Parser::parse_pattern_atom(std::vector<Str *> *caps) {
    if (at(TK_INT) || at(TK_FLOAT))
        return parse_atom();
    if (at(TK_STRING))
        return parse_atom();
    if (at_kw(KW_NONE)) {
        advance();
        return nd(NK_None);
    }
    if (at_kw(KW_TRUE)) {
        advance();
        return nd(NK_True);
    }
    if (at_kw(KW_FALSE)) {
        advance();
        return nd(NK_False);
    }
    if (at_op(P_MINUS) || at_op(P_PLUS)) { // -1 / +2.5（仅数值字面量）
        int sign = cur().op;
        advance();
        if (!at(TK_INT) && !at(TK_FLOAT)) {
            err = {cur().line, "expected number in pattern"};
            return nullptr;
        }
        Node *num = parse_atom();
        if (sign == P_MINUS) {
            Node *u = nd(NK_UnaryOp);
            u->op = P_MINUS;
            u->a = num;
            return u;
        }
        return num;
    }
    if (at_op(P_LC))
        return parse_pattern_map(caps);
    if (at(TK_NAME)) {
        Node *e = nd(NK_Name);
        e->str = cur().str;
        advance();
        while (at_op(P_DOT) && peek().kind == TK_NAME) { // 点分：值模式/类名
            advance();
            Node *at = nd(NK_Attribute);
            at->a = e;
            at->str = cur().str;
            advance();
            e = at;
        }
        if (at_op(P_LP)) {
            advance();
            Node *cp = nd(NK_ClassPat);
            cp->a = e;
            cp->ival = 0; // 前缀位置模式个数
            while (!at_op(P_RP)) {
                if (at_op(P_STAR)) {
                    err = {cur().line, "starred sub-patterns are not supported"};
                    return nullptr;
                }
                if (at(TK_NAME) && peek().kind == TK_OP && peek().op == P_ASSIGN) {
                    Str *attr = cur().str;
                    advance();
                    advance(); // '='
                    Node *sub = parse_pattern_nested(caps);
                    if (!sub)
                        return nullptr;
                    cp->names.push_back(attr);
                    cp->kids.push_back(sub);
                } else { // 位置：模式（__match_args__ 映射；须先于关键字——CPython 语法序）
                    if (cp->names.size()) {
                        err = {cur().line, "positional sub-pattern follows keyword sub-pattern"};
                        return nullptr;
                    }
                    Node *sub = parse_pattern_nested(caps);
                    if (!sub)
                        return nullptr;
                    cp->kids.push_back(sub);
                    cp->ival++;
                }
                if (at_op(P_COMMA)) {
                    advance();
                    continue;
                }
                break;
            }
            if (!expect_op(P_RP, "')'"))
                return nullptr;
            return cp;
        }
        if (e->kind == NK_Name)
            pat_capture(caps, e->str); // 裸名捕获（点分值模式不捕获）
        if (err.msg.size())
            return nullptr;
        return e; // 捕获名 / _（codegen 区分）/ 值模式（点分）
    }
    err = {cur().line, "invalid pattern"};
    return nullptr;
}

// 映射模式键：字面量（str/int[大整数]/-int/None/True/False）→ 常量节点
Node *Parser::parse_map_key() {
    if (at(TK_STRING))
        return parse_atom();
    if (at(TK_INT))
        return parse_atom();
    if (at_kw(KW_NONE)) {
        advance();
        return nd(NK_None);
    }
    if (at_kw(KW_TRUE)) {
        advance();
        return nd(NK_True);
    }
    if (at_kw(KW_FALSE)) {
        advance();
        return nd(NK_False);
    }
    if (at_op(P_MINUS) && peek().kind == TK_INT) {
        Node *u = nd(NK_UnaryOp);
        u->op = P_MINUS;
        advance();
        u->a = parse_atom();
        return u;
    }
    err = {cur().line, "mapping pattern keys must be literals (str/int/bool/None)"};
    return nullptr;
}

// {"k": p, 1: q, **rest}：字面量键（部分匹配）
Node *Parser::parse_pattern_map(std::vector<Str *> *caps) {
    advance();
    Node *n = nd(NK_PatMap);
    if (!at_op(P_RC)) {
        while (true) {
            if (n->b) {
                err = {cur().line, "mapping rest pattern '**' must be the last element"};
                return nullptr;
            }
            if (at_op(P_DSTAR)) { // **rest（至多一个，置尾；CPython 拒绝 **_ —— 对齐）
                if (n->b) {
                    err = {cur().line, "multiple ** patterns in mapping pattern"};
                    return nullptr;
                }
                advance();
                if (!at(TK_NAME)) {
                    err = {cur().line, "expected name after '**' in mapping pattern"};
                    return nullptr;
                }
                Node *rest = nd(NK_Name);
                rest->str = cur().str;
                if (rest->str->len == 1 && rest->str->data[0] == '_') {
                    err = {cur().line, "cannot use '_' as a mapping rest pattern (use a name)"};
                    return nullptr;
                }
                rest->dstar = true;
                pat_capture(caps, rest->str);
                if (err.msg.size())
                    return nullptr;
                advance();
                n->b = rest;
                if (at_op(P_COMMA)) {
                    advance();
                    if (at_op(P_RC))
                        break;
                    continue;
                }
                break;
            }
            Node *key = parse_map_key();
            if (!key)
                return nullptr;
            if (!expect_op(P_COLON, "':'"))
                return nullptr;
            Node *sub = parse_pattern_nested(caps);
            if (!sub)
                return nullptr;
            Node *pair = nd(NK_Pair);
            pair->a = key;
            pair->b = sub;
            n->kids.push_back(pair);
            if (at_op(P_COMMA)) {
                advance();
                if (at_op(P_RC))
                    break;
                continue;
            }
            break;
        }
    }
    if (!expect_op(P_RC, "'}'"))
        return nullptr;
    return n;
}


} // namespace pyl

// parser_stmt.cpp — 语句与模块解析
#include "parser.h"

namespace pyl {

uint32_t Parser::prev_end_pos() {
    if (p > 0 && p <= toks.size()) {
        const Token &pt = toks[p - 1];
        if (pt.src_end)
            return pt.src_end;
        return pt.src_pos;
    }
    return annot_src_len;
}

// 递归深度（NestGuard 出栈）。
bool Parser::nest_enter(const char *what) {
    if (++depth > MAX_NEST) {
        --depth;
        if (!err.msg.size())
            err = {cur().line, std::string("too many nested ") + what};
        return false;
    }
    return true;
}
bool Parser::expect_op(Pop o, const char *what) {
    if (at_op(o)) {
        advance();
        return true;
    }
    if (!err.msg.size())
        err = {cur().line, std::string("expected ") + what};
    return false;
}
bool Parser::expect_newline() {
    if (at(TK_EOF))
        return true;
    if (at(TK_NEWLINE)) {
        advance();
        return true;
    }
    if (!err.msg.size())
        err = {cur().line, "expected newline"};
    return false;
}
Node *Parser::nd(NK k) {
    Node *n = arena.alloc();
    n->kind = k;
    n->line = cur().line;
    n->col = cur().col;
    return n;
}

// docstring 脱糖：体首语句为纯字符串字面量 → __doc__ = "..."赋值（模块=全局 / 类=类属性 / 函数=局部绑定——CPython
// 位点；f-string/bytes 不算）。函数对象的 f.__doc__ 属性位依赖"函数属性承载"基建（现缺），记为已知缺口。
void Parser::desugar_docstring(std::vector<Node *> &kids, size_t start) {
    if (kids.size() <= start)
        return;
    Node *s = kids[start];
    if (s->kind != NK_ExprStmt || !s->a || s->a->kind != NK_Str)
        return;
    if (strip_meta) { // --strip：文档串常量与赋值语句都不落入 .plc
        kids.erase(kids.begin() + (std::ptrdiff_t)start);
        return;
    }
    Node *tgt = nd(NK_Name);
    tgt->str = pyl_str_c(vm, "__doc__");
    tgt->line = s->line;
    Node *n = nd(NK_Assign);
    n->kids.push_back(tgt);
    n->a = s->a;
    n->line = s->line;
    kids[start] = n;
}

// 函数 docstring：CPython 里文档串是代码对象的常量、不作为语句执行（函数体内引用 __doc__取到的是模块全局
// __doc__）。
void Parser::capture_docstring(Node *fn, size_t start) {
    std::vector<Node *> &kids = fn->kids;
    if (kids.size() <= start)
        return;
    Node *s = kids[start];
    if (s->kind != NK_ExprStmt || !s->a || s->a->kind != NK_Str)
        return;
    if (!strip_meta)
        fn->doc = s->a->str;
    kids.erase(kids.begin() + (std::ptrdiff_t)start);
}

Node *Parser::parse_module() {
    Node *m = nd(NK_Block);
    while (!at(TK_EOF)) {
        if (at(TK_NEWLINE)) {
            advance();
            continue;
        }
        if (at(TK_INDENT) || at(TK_DEDENT)) {
            err = {cur().line, "unexpected indent"};
            return nullptr;
        }
        Node *s = parse_statement();
        if (!s)
            return nullptr;
        // from __future__ import annotations（PEP 563）：其后全模块的注解恒为源码串（见 ann_node）
        // names 为 (name, alias) 成对布局：只认导入名本身，`import x as annotations` 不启用（L4）
        if (s->kind == NK_ImportFrom && s->str && str_eq(s->str, pyl_str_c(vm, "__future__"))) {
            for (size_t i = 0; i + 1 < s->names.size(); i += 2) {
                Str *fn = s->names[i];
                if (fn && str_eq(fn, pyl_str_c(vm, "annotations")))
                    future_annotations = true;
            }
        }
        m->kids.push_back(s);
    }
    desugar_docstring(m->kids, 0);
    if (ann_stmt_count > 0) // 模块含注解语句（PEP 649）：先置 __annotate__ = None
        m->kids.insert(m->kids.begin(), mk_annotate_none());
    return m;
}

// PEP 649：作用域含注解语句时先置 __annotate__ = None
Node *Parser::mk_annotate_none() {
    Node *tgt = nd(NK_Name);
    tgt->str = pyl_str_c(vm, "__annotate__");
    Node *a = nd(NK_Assign);
    a->kids.push_back(tgt);
    a->a = nd(NK_None);
    return a;
}

// 注解表达式节点。raw=注解源码原文。
std::pair<Node *, Str *> Parser::ann_node(Node *e, Str *raw) {
    if (future_annotations) {
        Node *s = nd(NK_Str);
        s->str = raw;
        s->line = e->line;
        return {s, raw};
    }
    return {e, e->kind == NK_Str ? e->str : raw};
}

Node *Parser::parse_block() {
    if (!expect_op(P_COLON, "':'"))
        return nullptr;
    return parse_block_tail();
}
// ':' 已消费后的块体（换行+INDENT 或同行简单语句）
Node *Parser::parse_block_tail() {
    if (!nest_enter("blocks"))
        return nullptr;
    NestGuard ng_blk{depth};
    if (at(TK_NEWLINE)) {
        advance();
        if (!at(TK_INDENT)) {
            err = {cur().line, "expected an indented block"};
            return nullptr;
        }
        advance();
        Node *b = nd(NK_Block);
        while (!at(TK_DEDENT) && !at(TK_EOF)) {
            if (at(TK_NEWLINE)) {
                advance();
                continue;
            }
            Node *s = parse_statement();
            if (!s)
                return nullptr;
            b->kids.push_back(s);
        }
        if (!at(TK_DEDENT)) {
            err = {cur().line, "expected dedent"};
            return nullptr;
        }
        advance();
        return b;
    }
    Node *b = nd(NK_Block);
    while (true) {
        Node *s = parse_simple_statement();
        if (!s)
            return nullptr;
        b->kids.push_back(s);
        if (at_op(P_SEMI)) {
            advance();
            if (at(TK_NEWLINE) || at(TK_EOF))
                break;
            continue;
        }
        break;
    }
    if (!expect_newline())
        return nullptr;
    return b;
}

Node *Parser::parse_statement() {
    if (at_op(P_AT)) { // 装饰器
        std::vector<Node *> decos;
        while (at_op(P_AT)) {
            advance();
            Node *d = parse_expr();
            if (!d)
                return nullptr;
            decos.push_back(d);
            if (!expect_newline())
                return nullptr;
            while (at(TK_NEWLINE))
                advance();
        }
        Node *target = nullptr;
        bool deco_async = false;
        if (at_kw(KW_ASYNC)) {
            advance();
            deco_async = true;
        }
        if (at_kw(KW_DEF))
            target = parse_def();
        else if (!deco_async && at_kw(KW_CLASS))
            target = parse_class();
        else {
            err = {cur().line, deco_async ? "expected 'def' after 'async' with decorator"
                                          : "decorators may only precede def or class"};
            return nullptr;
        }
        if (!target)
            return nullptr;
        if (deco_async)
            target->async_fn = true;
        if (!decos.empty()) {
            // 首行号（函数的 co_firstlineno、类的 __firstlineno__）记首个装饰器所在行（CPython 3.9+ 同）。
            target->deco_line = decos[0]->line;
            if (!strip_meta && target->kind == NK_Class && target->c && target->c->kids.size() > 1) {
                Node *fa = target->c->kids[1];
                if (fa->kind == NK_Assign && fa->a && fa->a->kind == NK_Num && fa->a->op == 0 &&
                    fa->kids.size() == 1 && fa->kids[0] && fa->kids[0]->kind == NK_Name && fa->kids[0]->str &&
                    str_eq(fa->kids[0]->str, pyl_str_c(vm, "__firstlineno__")))
                    fa->a->ival = (int64_t)target->deco_line;
            }
        }
        Str *tname = target->str; // 包装前捕获 def/class 名
        for (int i = (int)decos.size() - 1; i >= 0; i--) {
            Node *call = nd(NK_Call);
            call->a = decos[i];
            call->kids.push_back(target);
            call->line = decos[i]->line;
            target = call;
        }
        // 脱糖为赋值：name = deco(...)(def/class)。
        Node *nm = nd(NK_Name);
        nm->str = tname;
        nm->line = target->line;
        Node *assign = nd(NK_Assign);
        assign->kids.push_back(nm);
        assign->a = target;
        assign->line = target->line;
        return assign;
    }
    if (cur().kind == TK_KEYWORD) {
        switch (cur().kw) {
        case KW_IF:
            return parse_if();
        case KW_WHILE:
            return parse_while();
        case KW_FOR:
            return parse_for();
        case KW_DEF:
            return parse_def();
        case KW_CLASS:
            return parse_class();
        case KW_TRY:
            return parse_try();
        case KW_WITH:
            return parse_with();
        case KW_ASYNC: {
            advance();
            if (at_kw(KW_DEF)) {
                Node *d = parse_def();
                if (!d)
                    return nullptr;
                d->async_fn = true;
                return d;
            }
            if (at_kw(KW_WITH)) {
                Node *w = parse_with();
                if (!w)
                    return nullptr;
                w->async_stmt = true;
                return w;
            }
            if (at_kw(KW_FOR)) {
                Node *f = parse_for();
                if (!f)
                    return nullptr;
                f->async_stmt = true;
                return f;
            }
            err = {cur().line, "expected 'def', 'with' or 'for' after 'async'"};
            return nullptr;
        }
        default:
            break;
        }
    }
    // match 软关键字：NAME("match") 且同行深度 0 处有 ':' → match 语句
    if (at_name_kw("match") && match_stmt_ahead())
        return parse_match();
    Node *b = nd(NK_Block);
    while (true) {
        Node *s = parse_simple_statement();
        if (!s)
            return nullptr;
        b->kids.push_back(s);
        if (at_op(P_SEMI)) {
            advance();
            if (at(TK_NEWLINE) || at(TK_EOF))
                break;
            continue;
        }
        break;
    }
    if (!expect_newline())
        return nullptr;
    if (b->kids.size() == 1)
        return b->kids[0];
    return b;
}

// LHS 语境判定：本逻辑行深度 0 处有 '=' / 增强赋值 → 目标语境（parse_target_list 支持嵌套星号解包目标）
bool Parser::stmt_is_assignment() {
    int depth = 0;
    int lam_depth[64];
    int lam_n = 0;
    for (size_t i = p; i < toks.size(); i++) {
        const Token &t = toks[i];
        if (t.kind == TK_NEWLINE || t.kind == TK_EOF || t.kind == TK_DEDENT)
            break;
        if (t.kind == TK_KEYWORD && t.kw == KW_LAMBDA) {
            if (depth == 0 && lam_n < 64)
                lam_depth[lam_n++] = depth; // lambda 形参段：跳过其默认值 '='（M8）
            continue;
        }
        if (t.kind != TK_OP)
            continue;
        if (t.op == P_LP || t.op == P_LB || t.op == P_LC) {
            depth++;
            continue;
        }
        if (t.op == P_RP || t.op == P_RB || t.op == P_RC) {
            if (depth)
                depth--;
            continue;
        }
        if (depth != 0)
            continue;
        if (lam_n > 0 && lam_depth[lam_n - 1] == 0) {
            if (t.op == P_COLON) { // lambda 形参列表结束
                lam_n--;
                continue;
            }
            if (t.op == P_ASSIGN)
                continue; // lambda 形参默认值
        }
        if (t.op == P_ASSIGN)
            return true;
        if (t.op == P_SEMI)
            break;
        switch (t.op) {
        case P_AUG_PLUS:
        case P_AUG_MINUS:
        case P_AUG_STAR:
        case P_AUG_DIV:
        case P_AUG_DSLASH:
        case P_AUG_MOD:
        case P_AUG_POW:
        case P_AUG_AND:
        case P_AUG_OR:
        case P_AUG_XOR:
        case P_AUG_SHL:
        case P_AUG_SHR:
        case P_AUG_AT:
            return true;
        default:
            break;
        }
    }
    return false;
}

// 注解语句 `name: T [ = value ]`
Node *Parser::parse_annassign() {
    Str *name = cur().str;
    uint32_t nline = cur().line;
    advance(); // name
    advance(); // ':'
    uint32_t start = cur().src_pos;
    Node *ann = parse_expr();
    if (!ann)
        return nullptr;
    uint32_t end = prev_end_pos();
    Str *anns = pyl_str_c(vm, "");
    if (annot_src && end > start && end <= annot_src_len) {
        uint32_t len = end - start;
        while (len > 0 && (annot_src[start + len - 1] == ' ' || annot_src[start + len - 1] == '\t' ||
                           annot_src[start + len - 1] == '\r' || annot_src[start + len - 1] == '\n'))
            len--; // 尾部空白剥离（索引须带 start 基址——曾漏致剥离失效）
        if (len)
            anns = pyl_str_new(vm, annot_src + start, len, false);
    }
    Node *a = nd(NK_Ann);
    a->str = name;
    a->line = nline;
    auto an = ann_node(ann, anns);
    a->a = an.first;
    a->ann_src = an.second; // 字符串字面量：给字符串本身
    if (at_op(P_ASSIGN)) {
        advance();
        a->b = at_kw(KW_YIELD) ? parse_yield_expr(true) : parse_expr();
        if (!a->b)
            return nullptr;
    }
    if (!in_fn_body)
        ann_stmt_count++;
    return a;
}

Node *Parser::parse_simple_statement() {
    // 语句级 yield_expr（含 `yield;` / `yield a, b`）：操作数为 exprlist（H11）。
    if (at_kw(KW_YIELD)) {
        Node *y = parse_yield_expr(true);
        if (!y)
            return nullptr;
        Node *n = nd(NK_ExprStmt);
        n->a = y;
        return n;
    }
    // 类型别名语句 type X = 值 / type X[T] = 值
    if (at(TK_NAME) && cur().str == pyl_str_c(vm, "type") && peek().kind == TK_NAME && peek(2).kind == TK_OP &&
        (peek(2).op == P_ASSIGN || peek(2).op == P_LB))
        return parse_type_alias();
    // PEP 526 注解语句：`name: T` / `name: T = v`
    if (at(TK_NAME) && peek().kind == TK_OP && peek().op == P_COLON)
        return parse_annassign();
    if (at_kw(KW_PASS)) {
        advance();
        return nd(NK_Pass);
    }
    if (at_kw(KW_BREAK)) {
        advance();
        return nd(NK_Break);
    }
    if (at_kw(KW_CONTINUE)) {
        advance();
        return nd(NK_Continue);
    }
    if (at_kw(KW_RETURN)) {
        if (!in_func_body && !(allow_top_return && !in_class_body)) {
            err = {cur().line, "'return' outside function"};
            return nullptr;
        }
        advance();
        Node *n = nd(NK_Return);
        if (at(TK_NEWLINE) || at(TK_EOF) || at_op(P_SEMI))
            return n;
        n->a = parse_exprlist();
        if (!n->a)
            return nullptr;
        return n;
    }
    if (at_kw(KW_RAISE)) {
        advance();
        Node *n = nd(NK_Raise);
        if (at(TK_NEWLINE) || at(TK_EOF) || at_op(P_SEMI))
            return n;
        n->a = parse_expr();
        if (!n->a)
            return nullptr;
        if (at_kw(KW_FROM)) {
            advance();
            n->b = parse_expr();
            if (!n->b)
                return nullptr;
        }
        return n;
    }
    if (at_kw(KW_GLOBAL) || at_kw(KW_NONLOCAL)) {
        bool is_global = at_kw(KW_GLOBAL);
        advance();
        Node *n = nd(is_global ? NK_Global : NK_Nonlocal);
        while (true) {
            if (!at(TK_NAME)) {
                err = {cur().line, "expected name"};
                return nullptr;
            }
            Node *nm = nd(NK_Name);
            nm->str = cur().str;
            nm->line = cur().line;
            n->kids.push_back(nm);
            advance();
            if (at_op(P_COMMA)) {
                advance();
                continue;
            }
            break;
        }
        return n;
    }
    if (at_kw(KW_IMPORT))
        return parse_import();
    if (at_kw(KW_FROM))
        return parse_import_from();
    if (at_kw(KW_DEL)) {
        advance();
        Node *t = parse_target_list();
        if (!t)
            return nullptr; // 目标列取失败即失败（原样返回会让 codegen 解引用空 a）
        if (target_has_star(t)) {
            err = {t->line, "cannot delete starred"};
            return nullptr;
        }
        if (t->kind == NK_TupleE) {
            Node *blk = nd(NK_Block);
            blk->line = t->line;
            for (Node *k : t->kids) {
                if (k->star) {
                    err = {k->line, "cannot delete starred"};
                    return nullptr;
                } // 文案同 CPython
                Node *d = nd(NK_Del);
                d->a = k;
                d->line = t->line;
                blk->kids.push_back(d);
            }
            return blk;
        }
        Node *n = nd(NK_Del);
        n->a = t;
        n->line = t->line;
        return n;
    }
    if (at_kw(KW_ASSERT)) {
        advance();
        Node *n = nd(NK_Assert);
        n->a = parse_expr();
        if (!n->a)
            return nullptr;
        if (at_op(P_COMMA)) {
            advance();
            n->b = parse_expr();
            if (!n->b)
                return nullptr;
        }
        return n;
    }
    Node *lhs = stmt_is_assignment() ? parse_target_list() : parse_exprlist();
    if (!lhs)
        return nullptr;
    if (at_op(P_COLON)) {
        // PEP 526：属性/下标注解赋值（`obj.x: T [= v]` / `obj[k]: T [= v]`）。
        // 目标须为单个 attribute/subscript；注解表达式不进入 __annotations__，也不求值。
        if (lhs->kind != NK_Attribute && lhs->kind != NK_Subscript) {
            err = {cur().line, "illegal target for annotation"};
            return nullptr;
        }
        advance(); // ':'
        Node *ann = parse_expr();
        if (!ann)
            return nullptr;
        Node *a = nd(NK_Ann);
        a->line = lhs->line;
        a->kids.push_back(lhs);
        if (at_op(P_ASSIGN)) {
            advance();
            a->b = at_kw(KW_YIELD) ? parse_yield_expr(true) : parse_expr();
            if (!a->b)
                return nullptr;
        }
        return a;
    }
    if (at_op(P_ASSIGN)) {
        Node *n = nd(NK_Assign);
        n->kids.push_back(lhs);
        while (at_op(P_ASSIGN)) {
            advance();
            Node *t = at_kw(KW_YIELD) ? parse_yield_expr(true) : parse_exprlist();
            if (!t)
                return nullptr;
            if (at_op(P_ASSIGN)) {
                n->kids.push_back(t);
                continue;
            }
            n->a = t;
            return n;
        }
    }
    if (at_op(P_AUG_QQ)) {
        advance();                // 读侧走空安全形态（o?.a / o?.[k]）——缺键/缺属性得 None 而非抛错
        Node *val = parse_expr(); // 与 ?. 家族语义衔接；写侧常规赋值。目标对象表达式双求值（文档记录）
        if (!val)
            return nullptr;
        Node *read = nullptr;
        if (lhs->kind == NK_Name) {
            read = nd(NK_Name);
            read->str = lhs->str;
        } else if (lhs->kind == NK_Attribute) {
            read = nd(NK_OptAttr);
            read->a = lhs->a;
            read->str = lhs->str;
            read->op = 1; // ??. 全吞形态：缺属性得 None（读侧不抛）
        } else if (lhs->kind == NK_Subscript) {
            read = nd(NK_OptSub);
            read->a = lhs->a;
            read->b = lhs->b;
            read->op = 1; // ??. 全吞形态：缺键得 None（读侧不抛）
        } else {
            err = {cur().line, "invalid target for \?\?="};
            return nullptr;
        }
        read->line = lhs->line;
        Node *merge = nd(NK_BinOp);
        merge->op = (int)P_QQ;
        merge->a = read;
        merge->b = val;
        merge->line = lhs->line;
        Node *n = nd(NK_Assign);
        n->kids.push_back(lhs);
        n->a = merge;
        return n;
    }
    int aug = 0;
    if (cur().kind == TK_OP) {
        switch (cur().op) {
        case P_AUG_PLUS:
            aug = P_PLUS;
            break;
        case P_AUG_MINUS:
            aug = P_MINUS;
            break;
        case P_AUG_STAR:
            aug = P_STAR;
            break;
        case P_AUG_DIV:
            aug = P_SLASH;
            break;
        case P_AUG_DSLASH:
            aug = P_DSLASH;
            break;
        case P_AUG_MOD:
            aug = P_MOD;
            break;
        case P_AUG_POW:
            aug = P_DSTAR;
            break;
        case P_AUG_AND:
            aug = P_BAND;
            break;
        case P_AUG_OR:
            aug = P_BOR;
            break;
        case P_AUG_XOR:
            aug = P_BXOR;
            break;
        case P_AUG_SHL:
            aug = P_SHL;
            break;
        case P_AUG_SHR:
            aug = P_SHR;
            break;
        case P_AUG_AT:
            err = {cur().line, "'@=' operator is not supported"};
            return nullptr;
        default:
            aug = 0;
            break;
        }
    }
    if (aug) {
        advance();
        Node *n = nd(NK_AugAssign);
        n->a = lhs;
        n->op = aug;
        n->b = at_kw(KW_YIELD) ? parse_yield_expr(true) : parse_expr();
        if (!n->b)
            return nullptr;
        return n;
    }
    Node *n = nd(NK_ExprStmt);
    n->a = lhs;
    return n;
}

Node *Parser::parse_if() {
    advance();
    Node *n = nd(NK_If);
    n->a = at_walrus() ? parse_walrus() : parse_expr();
    if (!n->a)
        return nullptr;
    Node *blk = parse_block();
    if (!blk)
        return nullptr;
    n->kids = std::move(blk->kids);
    Node *cur_if = n;
    while (at_kw(KW_ELIF)) {
        advance();
        Node *e = nd(NK_If);
        e->a = parse_expr();
        if (!e->a)
            return nullptr;
        Node *eb = parse_block();
        if (!eb)
            return nullptr;
        e->kids = std::move(eb->kids);
        cur_if->c = e;
        cur_if = e;
    }
    if (at_kw(KW_ELSE)) {
        advance();
        Node *eb = parse_block();
        if (!eb)
            return nullptr;
        cur_if->c = eb;
    }
    return n;
}

Node *Parser::parse_while() {
    advance();
    Node *n = nd(NK_While);
    n->a = at_walrus() ? parse_walrus() : parse_expr();
    if (!n->a)
        return nullptr;
    Node *blk = parse_block();
    if (!blk)
        return nullptr;
    n->kids = std::move(blk->kids);
    if (at_kw(KW_ELSE)) {
        advance();
        Node *eb = parse_block();
        if (!eb)
            return nullptr;
        n->c = eb;
    }
    return n;
}

Node *Parser::parse_for() {
    advance();
    Node *n = nd(NK_For);
    n->a = parse_target_list();
    if (!n->a)
        return nullptr;
    if (!at_kw(KW_IN)) {
        err = {cur().line, "expected 'in'"};
        return nullptr;
    }
    advance();
    n->b = parse_exprlist();
    if (!n->b)
        return nullptr;
    Node *blk = parse_block();
    if (!blk)
        return nullptr;
    n->kids = std::move(blk->kids);
    if (at_kw(KW_ELSE)) {
        advance();
        Node *eb = parse_block();
        if (!eb)
            return nullptr;
        n->c = eb;
    }
    return n;
}

bool Parser::params_ok(Node *fn, size_t np) {
    bool vararg = false, kwonly = false, kwarg = false, deflt = false;
    for (size_t i = 0; i < np; i++) {
        Node *p = fn->kids[i];
        if (kwarg && !p->dstar) {
            err = {p->line, "parameters cannot follow var-keyword parameter"}; // 文案同 CPython 3.15
            return false;
        }
        for (size_t j = 0; j < i; j++) {
            Node *q = fn->kids[j];
            if (!q->str || !p->str || q->str->len != p->str->len ||
                memcmp(q->str->data, p->str->data, p->str->len) != 0)
                continue;
            std::string msg = "duplicate parameter '";
            msg.append(p->str->data, p->str->len);
            msg += "' in function definition";
            err = {p->line, msg};
            return false;
        }
        if (p->star) {
            if (vararg || kwonly) {
                err = {p->line, "* may appear only once"};
                return false;
            }
            vararg = true;
            continue;
        }
        if (p->dstar) {
            if (kwarg) {
                err = {p->line, "parameters cannot follow var-keyword parameter"};
                return false;
            }
            kwarg = true;
            continue;
        }
        if (p->op == 1) {
            kwonly = true; // 仅关键字形参：缺省可有可无，不受"缺省之后"约束
        } else if (p->b) {
            deflt = true;
        } else if (deflt) {
            err = {p->line, "parameter without a default follows parameter with a default"};
            return false;
        }
    }
    return true;
}

Node *Parser::parse_def() {
    advance(); // def
    if (!at(TK_NAME)) {
        err = {cur().line, "expected function name"};
        return nullptr;
    }
    Node *n = nd(NK_Def);
    n->str = cur().str;
    advance();
    if (at_op(P_LB) && !parse_type_params(n))
        return nullptr; // def f[T](…)（PEP 695）
    if (!expect_op(P_LP, "'('"))
        return nullptr;
    // 参数注解 a: int：保留表达式树（pa->ann，codegen 编成注解 thunk，取 __annotations__ 时才求值）+
    // 源码原文（pa->ann_src：回切 [表达式首 token src_pos, 下一 token src_pos) 并去尾随空白——源码串格式的数据来源）
    auto annot_text = [&](uint32_t start) -> Str * {
        uint32_t end = prev_end_pos();
        if (!annot_src || end <= start || end > annot_src_len)
            return pyl_str_c(vm, "");
        uint32_t len = end - start;
        while (len > 0 && (annot_src[start + len - 1] == ' ' || annot_src[start + len - 1] == '\t' ||
                           annot_src[start + len - 1] == '\n' || annot_src[start + len - 1] == '\r'))
            len--; // 去尾随空白（终点=下一 token 起点，含 token 间隙）
        return len ? pyl_str_new(vm, annot_src + start, len, false) : pyl_str_c(vm, "");
    };
    auto cap_annot = [&](Node *pa) -> bool {
        if (!at_op(P_COLON))
            return true;
        advance();
        uint32_t start = cur().src_pos;
        Node *ae = parse_expr();
        if (!ae)
            return false;
        auto an = ann_node(ae, annot_text(start));
        pa->ann = an.first;
        pa->ann_src = an.second; // 字符串字面量：源码串格式给字符串本身（CPython 3.15 同）
        return true;
    };
    bool defaults_done = false;
    bool vararg_seen = false; // 已见 *args 或裸 *：其后普通参数为仅关键字
    bool kwarg_seen = false;  // 已见 **kwargs：其后不能再有参数（`/` 等也是——CPython 报 var-keyword 文案）
    bool kwonly_mode = false;
    uint32_t bare_star_line = 0; // 非 0 表示见过裸 '*'（其后必须有至少一个命名仅关键字形参）
    uint32_t kwonly_count = 0;
    uint32_t npos = 0;       // 到目前为止的位置形参数（`/` 之前至少要有一个）
    bool slash_seen = false; // `/` 只能出现一次
    while (!at_op(P_RP)) {
        if (at_op(P_STAR)) {
            uint32_t sline = cur().line;
            advance();
            if (at_op(P_COMMA) || at_op(P_RP)) { // 裸 '*'：仅关键字分隔符
                if (vararg_seen || kwonly_mode) {
                    err = {sline, "multiple '*' in parameters"};
                    return nullptr;
                }
                kwonly_mode = true;
                bare_star_line = sline;
                if (at_op(P_COMMA)) {
                    advance();
                    continue;
                }
                break;
            }
            if (vararg_seen || kwonly_mode) {
                err = {sline, "* may appear only once"};
                return nullptr;
            }
            if (!at(TK_NAME)) {
                err = {cur().line, "expected name after '*'"};
                return nullptr;
            }
            Node *pa = nd(NK_ArgDef);
            pa->str = cur().str;
            pa->star = true;
            advance();
            if (!cap_annot(pa))
                return nullptr; // *args: tuple
            n->kids.push_back(pa);
            vararg_seen = true;
            kwonly_mode = true; // *args 之后同样进入仅关键字区
            if (at_op(P_COMMA)) {
                advance();
                continue;
            }
            break;
        }
        if (at_op(P_DSTAR)) {
            advance();
            if (!at(TK_NAME)) {
                err = {cur().line, "expected name after '**'"};
                return nullptr;
            }
            Node *pa = nd(NK_ArgDef);
            pa->str = cur().str;
            pa->dstar = true;
            advance();
            if (!cap_annot(pa))
                return nullptr; // **kw: dict
            n->kids.push_back(pa);
            kwarg_seen = true;
            if (at_op(P_COMMA)) {
                advance();
                continue;
            }
            break;
        }
        if (at_op(P_SLASH)) { // `/`：其前的位置形参是仅位置的（PEP 570）。报错顺序同 CPython 3.15
            uint32_t sline = cur().line;
            if (slash_seen) {
                err = {sline, "/ may appear only once"};
                return nullptr;
            }
            if (kwarg_seen) {
                err = {sline, "parameters cannot follow var-keyword parameter"};
                return nullptr;
            }
            if (vararg_seen || kwonly_mode) {
                err = {sline, "/ must be ahead of *"};
                return nullptr;
            }
            if (npos == 0) {
                err = {sline, "invalid syntax"};
                return nullptr;
            }
            slash_seen = true;
            advance();
            for (Node *pa : n->kids)
                if (!pa->star && !pa->dstar)
                    pa->posonly = true;
            if (at_op(P_COMMA)) {
                advance();
                continue;
            }
            break;
        }
        if (!at(TK_NAME)) {
            err = {cur().line, "expected parameter name"};
            return nullptr;
        }
        Node *pa = nd(NK_ArgDef);
        pa->str = cur().str;
        if (kwonly_mode) {
            pa->op = 1;
            kwonly_count++;
        } // 仅关键字形参标记（codegen/绑定按此分流）
        else
            npos++;
        advance();
        if (!cap_annot(pa))
            return nullptr; // a: int
        if (at_op(P_ASSIGN) || at_op(P_FATARROW)) {
            pa->late_default = at_op(P_FATARROW);
            advance();
            pa->b = parse_expr();
            if (!pa->b)
                return nullptr;
            defaults_done = true;
        } else if (defaults_done && !kwonly_mode) {
            err = {cur().line, "parameter without a default follows parameter with a default"};
            return nullptr;
        }
        n->kids.push_back(pa);
        if (at_op(P_COMMA)) {
            advance();
            continue;
        }
        break;
    }
    if (!expect_op(P_RP, "')'"))
        return nullptr;
    if (bare_star_line && kwonly_count == 0) {
        err = {bare_star_line, "named parameters must follow bare *"};
        return nullptr;
    }
    if (!params_ok(n, n->kids.size()))
        return nullptr;
    if (at_op(P_ARROW)) { // 返回注解 -> T：表达式树 n->ann + 源码原文 n->ann_src
        advance();
        uint32_t start = cur().src_pos;
        Node *re = parse_expr();
        if (!re)
            return nullptr;
        auto rn = ann_node(re, annot_text(start));
        n->ann = rn.first;
        n->ann_src = rn.second;
    }
    // 形参 / 返回注解已逐个记在节点的 ann / ann_src 上
    bool saved_fn = in_fn_body;
    bool saved_func = in_func_body;
    in_fn_body = true;   // PEP 526：函数体内裸注解无运行时效应
    in_func_body = true; // return/yield 允许
    Node *blk = parse_block();
    in_fn_body = saved_fn;
    in_func_body = saved_func;
    if (!blk)
        return nullptr;
    n->ival = (int64_t)n->kids.size();
    n->kids.insert(n->kids.end(), blk->kids.begin(), blk->kids.end());
    capture_docstring(n, (size_t)n->ival); // 函数 docstring → 节点字段（codegen 落 Proto.doc）
    return n;
}

// type X = 值 / type X[T, …] = 值（PEP 695）：NK_TypeAlias（str=名，a=值表达式，tparams=类型参数表）。
Node *Parser::parse_type_alias() {
    uint32_t nline = cur().line;
    advance(); // type
    Node *n = nd(NK_TypeAlias);
    n->line = nline;
    n->str = cur().str;
    advance();
    if (at_op(P_LB) && !parse_type_params(n))
        return nullptr;
    if (!expect_op(P_ASSIGN, "'='"))
        return nullptr;
    n->a = parse_expr();
    if (!n->a)
        return nullptr;
    return n;
}

// 类型参数表 `[T, U: 上界, *Ts, **P, D = 默认值]`：def / class 名之后。
bool Parser::parse_type_params(Node *n) {
    advance(); // '['
    if (at_op(P_RB)) {
        err = {cur().line, "Type parameter list cannot be empty"};
        return false;
    } // 文案同 CPython
    bool seen_default = false;
    while (!at_op(P_RB)) {
        Node *tp = nd(NK_ArgDef);
        if (at_op(P_DSTAR)) {
            tp->dstar = true;
            advance();
        } else if (at_op(P_STAR)) {
            tp->star = true;
            advance();
        }
        if (!at(TK_NAME)) {
            err = {cur().line, "expected type parameter name"};
            return false;
        }
        tp->str = cur().str;
        for (Node *q : n->tparams)
            if (q->str == tp->str) {
                err = {cur().line, std::string("duplicate type parameter '") + tp->str->data + "'"};
                return false;
            }
        advance();
        if (at_op(P_COLON)) { // 上界
            if (tp->star || tp->dstar) {
                err = {cur().line, "cannot use bound on TypeVarTuple or ParamSpec"};
                return false;
            }
            advance();
            tp->a = parse_expr();
            if (!tp->a)
                return false;
        }
        if (at_op(P_ASSIGN)) { // 默认值（PEP 696）
            advance();
            tp->b = parse_expr();
            if (!tp->b)
                return false;
        }
        n->tparams.push_back(tp);
        // 带默认值的类型参数之后不能再跟无默认值的（任何种类；文案同 CPython）
        if (tp->b)
            seen_default = true;
        else if (seen_default) {
            err = {cur().line, std::string("non-default type parameter '") + tp->str->data +
                                   "' follows default type parameter"};
            return false;
        }
        if (at_op(P_COMMA)) {
            advance();
            continue;
        }
        break;
    }
    return expect_op(P_RB, "']'");
}

Node *Parser::parse_class() {
    advance();
    if (!at(TK_NAME)) {
        err = {cur().line, "expected class name"};
        return nullptr;
    }
    Node *n = nd(NK_Class);
    n->str = cur().str;
    advance();
    if (at_op(P_LB) && !parse_type_params(n))
        return nullptr; // class C[T]:（PEP 695）
    if (at_op(P_LP)) {
        advance();
        while (!at_op(P_RP)) {
            // 类头（3.11+）：普通表达式是基类
            if (at_op(P_STAR)) {
                err = {cur().line, "iterable unpacking in class bases is not supported"};
                return nullptr;
            } else if (at_op(P_DSTAR)) {
                advance();
                Node *b = parse_expr();
                if (!b)
                    return nullptr;
                b->dstar = true;
                n->kids.push_back(b);
            } else if (at(TK_NAME) && peek().kind == TK_OP && peek().op == P_ASSIGN) {
                Str *nm = cur().str;
                advance();
                advance();
                Node *val = parse_expr();
                if (!val)
                    return nullptr;
                n->names.push_back(nm);
                val->kwarg = true;
                n->kids.push_back(val);
            } else {
                Node *b = parse_expr();
                if (!b)
                    return nullptr;
                n->kids.push_back(b);
            }
            if (at_op(P_COMMA)) {
                advance();
                continue;
            }
            break;
        }
        if (!expect_op(P_RP, "')'"))
            return nullptr;
    }
    int saved_ann = ann_stmt_count;
    bool saved_fn = in_fn_body;
    bool saved_func = in_func_body;
    bool saved_cls = in_class_body;
    in_fn_body = false;   // 类体：PEP 526 注解生效
    in_func_body = false; // 类体不是函数体：return/yield 非法
    in_class_body = true;
    Node *blk = parse_block();
    in_fn_body = saved_fn;
    in_func_body = saved_func;
    in_class_body = saved_cls;
    if (!blk)
        return nullptr;
    n->c = blk;
    desugar_docstring(n->c->kids, 0); // 类 docstring → 类属性 __doc__
    if (ann_stmt_count > saved_ann)   // 类体含注解语句：先置 __annotate__ = None（仍是 None 时建类会摘掉它）
        n->c->kids.insert(n->c->kids.begin(), mk_annotate_none());
    ann_stmt_count = saved_ann; // 类体注解计数不泄漏到外层（模块不应因类带注解而生成 __annotate__）
    // __module__：CPython 编译器在类体最前面生成 __module__ = __name__（读所在模块的全局名；落类字典、排第一）。
    {
        Node *ma = nd(NK_Assign);
        Node *mt = nd(NK_Name);
        mt->str = pyl_str_c(vm, "__module__");
        Node *mn = nd(NK_Name);
        mn->str = pyl_str_c(vm, "__name__");
        ma->kids.push_back(mt);
        ma->a = mn;
        n->c->kids.insert(n->c->kids.begin(), ma);
        // __firstlineno__（3.13+）；--strip 档不生成其赋值（源行号不泄漏）
        if (!strip_meta) {
            Node *fa = nd(NK_Assign);
            Node *ft = nd(NK_Name);
            ft->str = pyl_str_c(vm, "__firstlineno__");
            Node *fv = nd(NK_Num);
            fv->ival = (int64_t)n->line;
            fv->op = 0;
            fa->kids.push_back(ft);
            fa->a = fv;
            n->c->kids.insert(n->c->kids.begin() + 1, fa);
        }
    }
    return n;
}

Node *Parser::parse_try() {
    advance();
    Node *n = nd(NK_Try);
    Node *blk = parse_block();
    if (!blk)
        return nullptr;
    n->kids = std::move(blk->kids);
    Node *htail = nullptr;
    bool have_handler = false;
    while (at_kw(KW_EXCEPT)) {
        advance();
        Node *h = nd(NK_Handler);
        if (!at_op(P_COLON)) {
            h->a = parse_expr();
            if (!h->a)
                return nullptr;
        }
        if (at_kw(KW_AS)) {
            advance();
            if (!at(TK_NAME)) {
                err = {cur().line, "expected name after 'as'"};
                return nullptr;
            }
            h->str = cur().str;
            advance();
        }
        Node *hb = parse_block();
        if (!hb)
            return nullptr;
        h->kids = std::move(hb->kids);
        if (!htail)
            n->a = h;
        else
            htail->d = h;
        htail = h;
        have_handler = true;
    }
    if (at_kw(KW_ELSE)) {
        if (!have_handler) {
            err = {cur().line, "'else' without 'except'"};
            return nullptr;
        }
        advance();
        Node *eb = parse_block();
        if (!eb)
            return nullptr;
        n->c = eb;
    }
    if (at_kw(KW_FINALLY)) {
        advance();
        Node *fb = parse_block();
        if (!fb)
            return nullptr;
        n->b = fb;
    }
    if (!have_handler && !n->b) {
        err = {cur().line, "expected 'except' or 'finally' block"};
        return nullptr;
    }
    return n;
}

Node *Parser::parse_with() {
    advance();
    Node *n = nd(NK_With);
    while (true) {
        Node *it = nd(NK_WithItem);
        it->a = parse_expr();
        if (!it->a)
            return nullptr;
        if (at_kw(KW_AS)) {
            advance();
            if (!at(TK_NAME)) {
                err = {cur().line, "expected name after 'as'"};
                return nullptr;
            }
            it->str = cur().str;
            advance();
        }
        n->kids.push_back(it);
        if (at_op(P_COMMA)) {
            advance();
            continue;
        }
        break;
    }
    Node *blk = parse_block();
    if (!blk)
        return nullptr;
    n->c = blk;
    return n;
}

// ============ 模式匹配============
// 软关键字判定：当前 NAME 与给定串相同
Node *Parser::parse_import() {
    advance();
    Node *n = nd(NK_Import);
    while (true) {
        if (!at(TK_NAME)) {
            err = {cur().line, "expected module name"};
            return nullptr;
        }
        Node *im = nd(NK_Import);
        im->str = cur().str;
        advance();
        while (at_op(P_DOT) && peek().kind == TK_NAME) { // 点分模块名：import a.b.c
            advance();
            if (!at(TK_NAME)) {
                err = {cur().line, "expected module name after '.'"};
                return nullptr;
            }
            Str *seg = cur().str;
            advance();
            std::string dotted(im->str->data, im->str->len);
            dotted.push_back('.');
            dotted.append(seg->data, seg->len);
            im->str = pyl_str_new(vm, dotted.data(), (uint32_t)dotted.size(), true);
        }
        if (at_kw(KW_AS)) {
            advance();
            if (!at(TK_NAME)) {
                err = {cur().line, "expected name"};
                return nullptr;
            }
            im->names.push_back(cur().str);
            advance();
        }
        n->kids.push_back(im);
        if (at_op(P_COMMA)) {
            advance();
            continue;
        }
        break;
    }
    return n;
}

Node *Parser::parse_import_from() {
    advance();
    Node *n = nd(NK_ImportFrom);
    int level = 0;
    while (at_op(P_DOT) || at_op(P_DOT3)) {
        level += at_op(P_DOT3) ? 3 : 1;
        advance();
    }
    n->op = level; // 相对层级（0 = 绝对）
    std::string mod;
    if (at(TK_NAME)) {
        mod = cur().str->data;
        advance();
        while (at_op(P_DOT) && peek().kind == TK_NAME) { // 点分：from a.b import ...
            advance();
            if (!at(TK_NAME)) {
                err = {cur().line, "expected module name after '.'"};
                return nullptr;
            }
            mod.push_back('.');
            mod.append(cur().str->data, cur().str->len);
            advance();
            continue;
        }
    } else if (level == 0) {
        err = {cur().line, "expected module name"};
        return nullptr;
    }
    // n->str：相对 → "."×level + rest；绝对 → 原名
    if (level) {
        std::string rel(level, '.');
        rel += mod;
        n->str = pyl_str_new(vm, rel.data(), (uint32_t)rel.size(), true);
    } else {
        n->str = pyl_str_new(vm, mod.data(), (uint32_t)mod.size(), true);
    }
    if (!at_kw(KW_IMPORT)) {
        err = {cur().line, "expected 'import'"};
        return nullptr;
    }
    advance();
    if (at_op(P_STAR)) {
        advance();
        n->star = true;
        return n;
    }
    auto parse_names = [&](bool paren) -> bool {
        while (true) {
            if (!at(TK_NAME)) {
                err = {cur().line, "expected name"};
                return false;
            }
            Str *nm = cur().str;
            advance();
            Str *asname = nullptr;
            if (at_kw(KW_AS)) {
                advance();
                if (!at(TK_NAME)) {
                    err = {cur().line, "expected name"};
                    return false;
                }
                asname = cur().str;
                advance();
            }
            n->names.push_back(nm);
            n->names.push_back(asname);
            // 括号内允许尾随逗号：from m import (a,)；括号外仍报错（CPython 同）
            if (at_op(P_COMMA)) {
                advance();
                if (paren && at_op(P_RP))
                    return true;
                continue;
            }
            return true;
        }
    };
    if (at_op(P_LP)) {
        advance();
        if (!parse_names(true))
            return nullptr;
        if (!expect_op(P_RP, "')'"))
            return nullptr;
        return n;
    }
    if (!parse_names(false))
        return nullptr;
    return n;
}


} // namespace pyl

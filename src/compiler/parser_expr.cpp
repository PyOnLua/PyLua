// parser_expr.cpp — 表达式与推导式解析
#include "parser.h"

namespace pyl {

bool Parser::target_has_star(Node *n) {
    if (!n)
        return false;
    if (n->star)
        return true;
    for (Node *k : n->kids)
        if (target_has_star(k))
            return true;
    return false;
}

Node *Parser::parse_target_list() {
    if (!nest_enter("targets"))
        return nullptr;
    NestGuard ng_tl{depth};
    Node *first = parse_star_or_postfix();
    if (!first)
        return nullptr;
    if (!at_op(P_COMMA))
        return first;
    Node *t = nd(NK_TupleE);
    t->kids.push_back(first);
    while (at_op(P_COMMA)) {
        advance();
        if (at_kw(KW_IN) || at_op(P_ASSIGN) || at(TK_NEWLINE) || at(TK_EOF) || at_op(P_COLON))
            break;
        Node *e = parse_star_or_postfix();
        if (!e)
            return nullptr;
        t->kids.push_back(e);
    }
    return t;
}

// 目标元素：'*name' 星号解包目标（star 标记；至多一个，codegen 校验）。
Node *Parser::parse_star_or_postfix() {
    if (at_op(P_STAR)) {
        advance();
        Node *e = parse_postfix_expr();
        if (!e)
            return nullptr;
        if (e->kind != NK_Name) {
            err = {e->line, "starred assignment target must be a name"};
            return nullptr;
        }
        e->star = true;
        return e;
    }
    if (at_op(P_LB))
        return parse_target_bracket();
    if (at_op(P_LP))
        return parse_target_paren();
    return parse_postfix_expr();
}

// 目标语境 [...]：元素 = parse_star_or_postfix（无推导式语义）
Node *Parser::parse_target_bracket() {
    if (!nest_enter("target brackets"))
        return nullptr;
    NestGuard ng_tb{depth};
    advance();
    Node *t = nd(NK_ListE);
    if (at_op(P_RB)) {
        advance();
        return t;
    }
    while (true) {
        Node *e = parse_star_or_postfix();
        if (!e)
            return nullptr;
        t->kids.push_back(e);
        if (at_op(P_COMMA)) {
            advance();
            if (at_op(P_RB))
                break;
            continue;
        }
        break;
    }
    if (!expect_op(P_RB, "']'"))
        return nullptr;
    return t;
}

// 目标语境 (...)：单元素 = 分组；含逗号 = 元组（元素可含 *name）
Node *Parser::parse_target_paren() {
    if (!nest_enter("target parentheses"))
        return nullptr; // 同 parse_target_bracket
    NestGuard ng_tp{depth};
    advance();
    if (at_op(P_RP)) {
        advance();
        return nd(NK_TupleE);
    } // 空元组目标（= 必须丢弃 0 值）
    Node *first = parse_star_or_postfix();
    if (!first)
        return nullptr;
    if (!at_op(P_COMMA)) {
        if (!expect_op(P_RP, "')'"))
            return nullptr;
        return first;
    }
    Node *t = nd(NK_TupleE);
    t->kids.push_back(first);
    while (at_op(P_COMMA)) {
        advance();
        if (at_op(P_RP))
            break;
        Node *e = parse_star_or_postfix();
        if (!e)
            return nullptr;
        t->kids.push_back(e);
    }
    if (!expect_op(P_RP, "')'"))
        return nullptr;
    return t;
}

Node *Parser::parse_exprlist() {
    Node *first = parse_star_or_postfix_expr();
    if (!first)
        return nullptr;
    if (!at_op(P_COMMA)) {
        // 裸星号表达式（return *x / a = *x / f"{*x}"）须拒绝（M8）；(*x,) / [*x] 等
        // 元组/列表显示走 display 元素路径（unpack 标志），不受此限。
        if (first->unpack) { // 仅星号解包节点（NK_Comp.star 是生成器表达式标志，不在此列）
            err = {first->line, "can't use starred expression here"};
            return nullptr;
        }
        return first;
    }
    Node *t = nd(NK_TupleE);
    t->kids.push_back(first);
    while (at_op(P_COMMA)) {
        advance();
        if (at(TK_NEWLINE) || at(TK_EOF) || at_op(P_ASSIGN) || at_op(P_SEMI) || at_op(P_RP) || at_op(P_RB) ||
            at_op(P_RC) || at_kw(KW_IN) || at_kw(KW_FOR))
            break;
        Node *e = parse_star_or_postfix_expr();
        if (!e)
            return nullptr;
        t->kids.push_back(e);
    }
    return t;
}

Node *Parser::parse_star_or_postfix_expr() {
    if (at_op(P_STAR)) {
        advance();
        Node *e = parse_postfix_expr();
        if (!e)
            return nullptr;
        if (e->kind != NK_Name) {
            err = {e->line, "starred assignment target must be a name"};
            return nullptr;
        }
        e->star = true;
        e->unpack = true;
        return e;
    }
    return parse_expr();
}

// := 海象前视：NAME ':' '='
bool Parser::at_walrus() {
    return cur().kind == TK_NAME && peek().kind == TK_OP && peek().op == P_COLON && peek(2).kind == TK_OP &&
           peek(2).op == P_ASSIGN;
}
// 解析一个海象（已由 at_walrus 确认；值取右侧三元表达式）
Node *Parser::parse_walrus() {
    Node *n = nd(NK_Walrus);
    Node *tgt = nd(NK_Name);
    tgt->str = cur().str;
    tgt->line = cur().line;
    n->a = tgt;
    advance(); // name
    advance();
    advance();
    n->b = parse_ternary();
    if (!n->b)
        return nullptr;
    n->line = tgt->line;
    return n;
}

Node *Parser::parse_ternary() {
    if (!nest_enter("expressions"))
        return nullptr;
    NestGuard ng_expr{depth};
    if (at_walrus())
        return parse_walrus();
    Node *val = parse_pipe();
    if (!val)
        return nullptr;
    if (at_kw(KW_IF)) {
        advance();
        Node *n = nd(NK_IfExp);
        n->b = val;
        n->a = parse_pipe();
        if (!n->a)
            return nullptr;
        if (!at_kw(KW_ELSE)) {
            err = {cur().line, "expected 'else'"};
            return nullptr;
        }
        advance();
        n->c = parse_ternary();
        if (!n->c)
            return nullptr;
        return n;
    }
    return val;
}

Node *Parser::parse_pipe() {
    Node *left = parse_qq();
    if (!left)
        return nullptr;
    while (at_op(P_PIPE)) {
        Node *n = nd(NK_BinOp);
        n->op = (int)P_PIPE;
        n->a = left;
        n->line = cur().line;
        advance();
        n->b = parse_qq();
        if (!n->b)
            return nullptr;
        left = n;
    }
    return left;
}

// a ?? b：空值合并（仅 None 触发；优先级介于 or 与管道之间，PyLua 扩展）
Node *Parser::parse_qq() {
    Node *left = parse_or();
    if (!left)
        return nullptr;
    while (at_op(P_QQ)) {
        Node *n = nd(NK_BinOp);
        n->op = (int)P_QQ;
        n->a = left;
        n->line = cur().line;
        advance();
        n->b = parse_or();
        if (!n->b)
            return nullptr;
        left = n;
    }
    return left;
}

Node *Parser::parse_or() {
    Node *left = parse_and();
    if (!left)
        return nullptr;
    while (at_kw(KW_OR)) {
        Node *n = nd(NK_BoolOp);
        n->op = KW_OR;
        n->a = left;
        n->line = cur().line;
        advance();
        n->b = parse_and();
        if (!n->b)
            return nullptr;
        left = n;
    }
    return left;
}
Node *Parser::parse_and() {
    Node *left = parse_not();
    if (!left)
        return nullptr;
    while (at_kw(KW_AND)) {
        Node *n = nd(NK_BoolOp);
        n->op = KW_AND;
        n->a = left;
        n->line = cur().line;
        advance();
        n->b = parse_not();
        if (!n->b)
            return nullptr;
        left = n;
    }
    return left;
}
Node *Parser::parse_not() {
    if (at_kw(KW_NOT)) {
        if (!nest_enter("expressions"))
            return nullptr;
        NestGuard ng_not{depth};
        Node *n = nd(NK_UnaryOp);
        n->op = KW_NOT;
        advance();
        n->a = parse_not();
        if (!n->a)
            return nullptr; // 保序首错
        return n;
    }
    return parse_comparison();
}

enum { OP_IN_S = 100, OP_IS_S = 101, OP_NOT_IN_S = 102, OP_IS_NOT_S = 103 };

Node *Parser::parse_comparison() {
    Node *first = parse_bitor();
    if (!first)
        return nullptr;
    std::vector<int> ops;
    std::vector<Node *> vals;
    vals.push_back(first);
    while (true) {
        int op = 0;
        if (cur().kind == TK_OP) {
            switch (cur().op) {
            case P_LT:
                op = P_LT;
                break;
            case P_GT:
                op = P_GT;
                break;
            case P_LE:
                op = P_LE;
                break;
            case P_GE:
                op = P_GE;
                break;
            case P_EQ:
                op = P_EQ;
                break;
            case P_NE:
                op = P_NE;
                break;
            default:
                op = 0;
                break;
            }
        } else if (at_kw(KW_IN))
            op = OP_IN_S;
        else if (at_kw(KW_IS))
            op = OP_IS_S;
        else if (at_kw(KW_NOT) && peek().kind == TK_KEYWORD && peek().kw == KW_IN)
            op = OP_NOT_IN_S;
        if (!op)
            break;
        if (op == OP_NOT_IN_S) {
            advance();
            advance();
        } else if (op == OP_IS_S) {
            advance();
            if (at_kw(KW_NOT)) {
                advance();
                op = OP_IS_NOT_S;
            }
        } else
            advance();
        Node *rhs = parse_bitor();
        if (!rhs)
            return nullptr;
        ops.push_back(op);
        vals.push_back(rhs);
    }
    if (ops.empty())
        return first;
    Node *n = nd(NK_Compare);
    n->a = vals[0];
    n->ops = std::move(ops);
    for (size_t i = 1; i < vals.size(); i++)
        n->kids.push_back(vals[i]);
    return n;
}

Node *Parser::binchain1(Node *(Parser::*next)(), Pop op) {
    Node *left = (this->*next)();
    while (left && at_op(op)) {
        Node *n = nd(NK_BinOp);
        n->op = (int)op;
        n->a = left;
        advance();
        n->b = (this->*next)();
        if (!n->b)
            return nullptr;
        left = n;
    }
    return left;
}
Node *Parser::binchain2(Node *(Parser::*next)(), Pop op1, Pop op2) {
    Node *left = (this->*next)();
    while (left && (at_op(op1) || at_op(op2))) {
        Node *n = nd(NK_BinOp);
        n->op = (int)cur().op;
        n->a = left;
        advance();
        n->b = (this->*next)();
        if (!n->b)
            return nullptr;
        left = n;
    }
    return left;
}
Node *Parser::binchain4(Node *(Parser::*next)(), Pop op1, Pop op2, Pop op3, Pop op4) {
    Node *left = (this->*next)();
    while (left && (at_op(op1) || at_op(op2) || at_op(op3) || at_op(op4))) {
        Node *n = nd(NK_BinOp);
        n->op = (int)cur().op;
        n->a = left;
        advance();
        n->b = (this->*next)();
        if (!n->b)
            return nullptr;
        left = n;
    }
    return left;
}
Node *Parser::parse_factor() {
    if (at_op(P_PLUS) || at_op(P_MINUS) || at_op(P_BNOT)) {
        if (!nest_enter("expressions"))
            return nullptr;
        NestGuard ng_fac{depth};
        Node *n = nd(NK_UnaryOp);
        n->op = cur().op;
        advance();
        n->a = parse_factor();
        if (!n->a)
            return nullptr; // 保序首错
        return n;
    }
    return parse_power();
}
// await_primary: 'await' primary | primary（Python 语法优先级：高于算术/比较，低于幂与后缀）
// await_primary: 'await' primary | 'spawn' call_expr | primary（Python 语法优先级：高于算术/比较，低于幂与后缀）
Node *Parser::parse_await_primary() {
    if (at_kw(KW_AWAIT)) {
        if (!nest_enter("expressions"))
            return nullptr;
        NestGuard ng_aw{depth};
        advance();
        Node *n = nd(NK_Yield);
        n->op = 2;                    // await 专用脱糖（codegen）
        n->a = parse_await_primary(); // await await x 合法（右结合）
        if (!n->a)
            return nullptr;
        return n;
    }
    // spawn 软关键字表达式：NAME("spawn") 紧跟 TK_NAME → spawn call_expr
    // 参数在当前求值点即时求值，脱糖为 __pyl_spawn__(callee, *args, **kwargs)。
    if (at_name_kw("spawn") && peek().kind == TK_NAME) {
        if (!nest_enter("expressions"))
            return nullptr;
        NestGuard ng_sp{depth};
        uint32_t sp_line = cur().line;
        uint16_t sp_col = cur().col;
        advance(); // consume 'spawn'
        Node *call = parse_postfix_expr();
        if (!call)
            return nullptr;
        if (call->kind != NK_Call) {
            err = {sp_line, "spawn expression requires a function call (e.g. spawn fn(args))"};
            return nullptr;
        }
        Node *helper = nd(NK_Name);
        helper->line = sp_line;
        helper->col = sp_col;
        helper->str = pyl_str_c(vm, "__pyl_spawn__");
        Node *des = nd(NK_Call);
        des->line = sp_line;
        des->col = sp_col;
        des->a = helper;
        des->kids.reserve(1 + call->kids.size());
        des->kids.push_back(call->a);
        for (Node *arg : call->kids)
            des->kids.push_back(arg);
        des->names = call->names;
        return des;
    }
    return parse_postfix_expr();
}
Node *Parser::parse_power() {
    Node *base = parse_await_primary();
    if (base && at_op(P_DSTAR)) {
        if (!nest_enter("expressions"))
            return nullptr;
        NestGuard ng_pw{depth};
        Node *n = nd(NK_BinOp);
        n->op = P_DSTAR;
        n->a = base;
        advance();
        n->b = parse_factor();
        if (!n->b)
            return nullptr;
        return n;
    }
    return base;
}

Node *Parser::parse_postfix_expr() {
    Node *e = parse_atom();
    if (!e)
        return nullptr;
    while (true) {
        if (at_op(P_DOT)) {
            advance();
            if (!at(TK_NAME)) {
                err = {cur().line, "expected attribute name"};
                return nullptr;
            }
            Node *n = nd(NK_Attribute);
            n->a = e;
            n->str = cur().str;
            advance();
            e = n;
            continue;
        }
        if (at_op(P_OPTDOT)) { // a?.b / a?.[i] / f?.(args)（空安全，PyLua 扩展）
            advance();
            if (at_op(P_LP)) { // f?.(args)：可选调用（None → None 且实参不求值；仅位置实参）
                advance();
                Node *n = nd(NK_OptCall);
                n->a = e;
                while (!at_op(P_RP)) {
                    if (at_op(P_STAR) || at_op(P_DSTAR) ||
                        (at(TK_NAME) && peek().kind == TK_OP && peek().op == P_ASSIGN)) {
                        err = {cur().line, "optional call supports positional arguments only"};
                        return nullptr;
                    }
                    Node *arg = parse_expr();
                    if (!arg)
                        return nullptr;
                    n->kids.push_back(arg);
                    if (at_op(P_COMMA)) {
                        advance();
                        continue;
                    }
                    break;
                }
                if (!expect_op(P_RP, "')'"))
                    return nullptr;
                e = n;
                continue;
            }
            if (at_op(P_LB)) { // a?.[i]
                advance();
                Node *n = nd(NK_OptSub);
                n->a = e;
                n->b = at_op(P_COLON) ? parse_slice(nullptr) : parse_subscript_list();
                if (!n->b)
                    return nullptr;
                if (!expect_op(P_RB, "']'"))
                    return nullptr;
                e = n;
                continue;
            }
            if (!at(TK_NAME)) {
                err = {cur().line, "expected attribute name after '?.'"};
                return nullptr;
            }
            Node *n = nd(NK_OptAttr);
            n->a = e;
            n->str = cur().str;
            advance();
            e = n;
            continue;
        }
        if (at_op(P_QQDOT)) { // a??.b / a??.[i]（全吞：缺键/缺属性亦得 None，PyLua 扩展）
            advance();
            if (at_op(P_LB)) {
                advance();
                Node *n = nd(NK_OptSub);
                n->op = 1; // 全吞标记
                n->a = e;
                n->b = at_op(P_COLON) ? parse_slice(nullptr) : parse_subscript_list();
                if (!n->b)
                    return nullptr;
                if (!expect_op(P_RB, "']'"))
                    return nullptr;
                e = n;
                continue;
            }
            if (!at(TK_NAME)) {
                err = {cur().line, "expected attribute name after '??.'"};
                return nullptr;
            }
            Node *n = nd(NK_OptAttr);
            n->op = 1; // 全吞标记
            n->a = e;
            n->str = cur().str;
            advance();
            e = n;
            continue;
        }
        if (at_op(P_LP)) {
            advance();
            Node *n = nd(NK_Call);
            n->a = e;
            bool seen_kw = false;    // 关键字实参后禁普通位置实参
            bool seen_dstar = false; // ** 解包后禁位置/星号解包实参
            while (!at_op(P_RP)) {   // 否则 kw 尾置假设被打破 → 静默错位解释
                if (at_op(P_STAR)) {
                    if (seen_dstar) {
                        err = {cur().line, "iterable argument unpacking follows keyword argument unpacking"};
                        return nullptr;
                    }
                    advance();
                    Node *arg = parse_expr();
                    if (!arg)
                        return nullptr;
                    arg->unpack = true; // 星号展开独立标志（NK_Comp.star 是生成器标志）
                    n->kids.push_back(arg);
                } else if (at_op(P_DSTAR)) {
                    advance();
                    Node *arg = parse_expr();
                    if (!arg)
                        return nullptr;
                    arg->dstar = true;
                    n->kids.push_back(arg);
                    seen_dstar = true;
                } else if (at(TK_NAME) && peek().kind == TK_OP && peek().op == P_ASSIGN) {
                    Str *nm = cur().str;
                    for (Str *prev : n->names) {
                        if (str_eq(prev, nm)) {
                            err = {cur().line, "keyword argument repeated"};
                            return nullptr;
                        }
                    }
                    advance();
                    advance();
                    Node *val = parse_expr();
                    if (!val)
                        return nullptr;
                    n->names.push_back(nm);
                    val->kwarg = true; // 值节点带标记：关键字实参不必在尾部（可先于 *xs / **d）
                    n->kids.push_back(val);
                    seen_kw = true;
                } else {
                    if (seen_dstar) {
                        err = {cur().line, "positional argument follows keyword argument unpacking"};
                        return nullptr;
                    }
                    if (seen_kw) {
                        err = {cur().line, "positional argument follows keyword argument"};
                        return nullptr;
                    }
                    Node *arg = parse_expr();
                    if (!arg)
                        return nullptr;
                    if ((at_kw(KW_FOR) || at_kw(KW_ASYNC)) && !arg->unpack && !arg->dstar) {
                        arg = parse_compr(arg, true, false, false); // 生成器作实参：'
                        if (!arg)
                            return nullptr;
                    }
                    n->kids.push_back(arg);
                }
                if (at_op(P_COMMA)) {
                    advance();
                    continue;
                }
                break;
            }
            if (!expect_op(P_RP, "')'"))
                return nullptr;
            e = n;
            continue;
        }
        if (at_op(P_LB)) {
            advance();
            Node *n = nd(NK_Subscript);
            n->a = e;
            n->b = at_op(P_COLON) ? parse_slice(nullptr) : parse_subscript_list();
            if (!n->b)
                return nullptr;
            if (!expect_op(P_RB, "']'"))
                return nullptr;
            e = n;
            continue;
        }
        break;
    }
    return e;
}

Node *Parser::parse_subscript_list() {
    Node *first = parse_slice_item();
    if (!first)
        return nullptr;
    if (!at_op(P_COMMA))
        return first;
    Node *t = nd(NK_TupleE);
    t->kids.push_back(first);
    while (at_op(P_COMMA)) {
        advance();
        if (at_op(P_RB))
            break;
        Node *e2 = parse_slice_item();
        if (!e2)
            return nullptr;
        t->kids.push_back(e2);
    }
    return t;
}
Node *Parser::parse_slice_item() {
    if (at_op(P_COLON))
        return parse_slice(nullptr);
    Node *lo = parse_expr();
    if (!lo)
        return nullptr;
    if (at_op(P_COLON))
        return parse_slice(lo);
    return lo;
}
Node *Parser::parse_slice(Node *lo) {
    Node *s = nd(NK_Slice);
    s->a = lo;
    if (at_op(P_COLON))
        advance();
    if (!at_op(P_COLON) && !at_op(P_RB) && !at_op(P_COMMA)) {
        s->b = parse_expr();
        if (!s->b)
            return nullptr;
    }
    if (at_op(P_COLON)) {
        advance();
        if (!at_op(P_RB) && !at_op(P_COMMA)) {
            s->c = parse_expr();
            if (!s->c)
                return nullptr;
        }
    }
    return s;
}

// yield_expr：allow_list=true 用于语句/赋值右值/括号等 CPython 允许裸 yield_expr 的位置，
// 其操作数按 star_expressions（exprlist）解析，`yield a, b` 得 Yield((a,b))（H11）；
// 其余位置保留单表达式解析，避免把 `f(yield x, y)` 这类需括号的上下文改成合法形态。
Node *Parser::parse_yield_expr(bool allow_list) {
    if (!in_func_body) {
        err = {cur().line, "'yield' outside function"};
        return nullptr;
    }
    advance();
    Node *n = nd(NK_Yield);
    if (at_kw(KW_FROM)) { // yield from expr：op=1 标记
        advance();
        n->op = 1;
        n->a = parse_expr();
        if (!n->a)
            return nullptr;
        return n;
    }
    if (!at(TK_NEWLINE) && !at(TK_EOF) && !at_op(P_RP) && !at_op(P_RB) && !at_op(P_RC) && !at_op(P_COMMA) &&
        !at_op(P_COLON) && !at_op(P_SEMI) && !at_kw(KW_FOR) && !at_kw(KW_IF) && !at_kw(KW_ELSE) && !at_kw(KW_IN)) {
        n->a = allow_list ? parse_exprlist() : parse_expr();
        if (!n->a)
            return nullptr;
    }
    return n;
}

Node *Parser::parse_atom() {
    Token &t = cur();
    switch (t.kind) {
    case TK_INT: {
        Node *n = nd(NK_Num);
        n->ival = t.ival;
        n->op = (t.op == 2) ? 2 : 0;
        if (t.op == 2)
            n->str = t.str;
        advance();
        return n;
    }
    case TK_FLOAT: {
        Node *n = nd(NK_Num);
        n->dval = t.dval;
        n->op = 1;
        advance();
        return n;
    }
    case TK_STRING:
    case TK_FSTRING: {
        // 字符串 / f-string 字面量 + 隐式相邻拼接（CPython 语义：str 与 f-string 可互拼，结果含f-string 即
        // f-string；bytes 只能与 bytes 拼）。typing.py 等大量用 f"…" "…" 折行
        bool is_fstr = (t.kind == TK_FSTRING);
        bool byts = (t.kind == TK_STRING && t.byts != 0);
        std::vector<FStrPart> parts;
        Str *s = nullptr; // 纯 str 拼接结果（is_fstr == false 时用）
        StrBuf cat;       // 相邻普通串累积缓冲（循环外复用——旧版每步新建并复制全前缀 O(N²)）
        cat.init();
        SbGuard gcat(vm, cat);
        bool cat_used = false;
        StrBuf flit; // f-string 模式下连续纯字面量段累积缓冲（消除 merge_lit O(N²)）
        flit.init();
        SbGuard gflit(vm, flit);
        bool flit_used = false;
        if (is_fstr)
            parts = t.fparts;
        else
            s = t.str;
        advance();
        auto flush_flit = [&]() {
            if (!flit_used)
                return;
            if (!parts.empty() && parts.back().expr.empty() && parts.back().eq.empty())
                parts.back().lit = flit.finish(vm, false);
            else {
                FStrPart p{};
                p.lit = flit.finish(vm, false);
                parts.push_back(p);
            }
            flit.init();
            flit_used = false;
        };
        auto merge_lit = [&](Str *x) { // 把纯字面量 x 并入 flit/parts 尾部
            if (!flit_used) {
                if (!parts.empty() && parts.back().expr.empty() && parts.back().eq.empty()) {
                    if (parts.back().lit)
                        flit.put(vm, parts.back().lit->data, parts.back().lit->len);
                } else {
                    FStrPart p{};
                    parts.push_back(p);
                }
                flit_used = true;
            }
            if (x)
                flit.put(vm, x->data, x->len);
        };
        while (true) {
            if (at(TK_FSTRING) && !byts) {
                if (!is_fstr) { // "a" f"b"：普通串转成 f-string 的字面量首段
                    if (cat_used) {
                        s = cat.finish(vm, false);
                        cat.init();
                        cat_used = false;
                    }
                    FStrPart p{};
                    p.lit = s;
                    parts.push_back(p);
                    is_fstr = true;
                    s = nullptr;
                }
                for (FStrPart &p : cur().fparts) {
                    if (p.expr.empty() && p.eq.empty())
                        merge_lit(p.lit);
                    else {
                        flush_flit();
                        parts.push_back(p);
                    }
                }
                advance();
            } else if (at(TK_STRING) && (cur().byts != 0) == byts) {
                Str *t2 = cur().str;
                if (is_fstr)
                    merge_lit(t2);
                else { // 普通 str 拼接（同族）：复用单个 StrBuf 累积
                    if (!cat_used) {
                        if (s)
                            cat.put(vm, s->data, s->len);
                        cat_used = true;
                    }
                    cat.put(vm, t2->data, t2->len);
                }
                advance();
            } else {
                break;
            }
        }
        flush_flit();
        if (cat_used) {
            s = cat.finish(vm, false);
            cat.init();
            cat_used = false;
        }
        if (byts) {
            Node *n = nd(NK_Bytes);
            n->str = s;
            return n;
        }
        if (is_fstr) {
            Node *n = nd(NK_FStr);
            n->fparts = std::move(parts);
            return n;
        }
        Node *n = nd(NK_Str);
        n->str = s;
        return n;
    }
    case TK_NAME: {
        Node *n = nd(NK_Name);
        n->str = t.str;
        n->line = t.line;
        advance();
        return n;
    }
    case TK_KEYWORD: {
        switch (t.kw) {
        case KW_TRUE:
            advance();
            return nd(NK_True);
        case KW_FALSE:
            advance();
            return nd(NK_False);
        case KW_NONE:
            advance();
            return nd(NK_None);
        case KW_LAMBDA:
            return parse_lambda();
        case KW_YIELD:
            return parse_yield_expr(false);
        case KW_NOT:
            return parse_not();
        default:
            err = {t.line, "unexpected keyword in expression"};
            return nullptr;
        }
    }
    case TK_OP: {
        switch (t.op) {
        case P_LP: {
            advance();
            // 括号内 yield 是 CPython yield_expr 合法位置：操作数按 exprlist 解析（H11）。
            if (at_kw(KW_YIELD)) {
                Node *y = parse_yield_expr(true);
                if (!y)
                    return nullptr;
                if (!expect_op(P_RP, "')'"))
                    return nullptr;
                return y;
            }
            // (a := 1) 与 (a := 1, b := 2) 统一走 display 元素/元组路径
            if (at_op(P_RP)) {
                advance();
                Node *n = nd(NK_TupleE);
                n->paren_tuple = true;
                return n;
            }
            Node *first = parse_display_elem();
            if (!first)
                return nullptr;
            if (at_op(P_COMMA)) {
                Node *tup = nd(NK_TupleE);
                tup->paren_tuple = true;
                tup->kids.push_back(first);
                while (at_op(P_COMMA)) {
                    advance();
                    if (at_op(P_RP))
                        break;
                    Node *e2 = parse_display_elem();
                    if (!e2)
                        return nullptr;
                    tup->kids.push_back(e2);
                }
                if (!expect_op(P_RP, "')'"))
                    return nullptr;
                return tup;
            }
            if (at_kw(KW_FOR) || at_kw(KW_ASYNC)) {
                if (first->unpack) {
                    err = {cur().line, "iterable unpacking cannot be used in comprehension"};
                    return nullptr;
                }
                return parse_compr(first, true); // 生成器表达式
            }
            if (!expect_op(P_RP, "')'"))
                return nullptr;
            if (first->unpack) {
                err = {first->line, "can't use starred expression here"};
                return nullptr;
            }
            return first;
        }
        case P_LB:
            return parse_list_or_comp();
        case P_LC:
            return parse_dict_or_comp();
        case P_DOT3:
            advance();
            return nd(NK_Ellipsis);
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

Node *Parser::parse_lambda() {
    advance();
    Node *n = nd(NK_Lambda);
    bool star_seen = false; // *args/裸* 之后 → 后续具名参为仅关键字（与 def 同语义）
    bool bare_star = false;
    uint32_t bare_star_line = 0;
    while (!at_op(P_COLON) && !at(TK_NEWLINE) && !at(TK_EOF)) {
        if (at_op(P_STAR) || at_op(P_DSTAR)) {
            bool ds = at_op(P_DSTAR);
            uint32_t sline = cur().line;
            advance();
            if (!ds && (at_op(P_COMMA) || at_op(P_COLON))) { // lambda *, x=1: …（裸 *）
                if (star_seen) {
                    err = {sline, "multiple '*' in parameters"};
                    return nullptr;
                }
                star_seen = true;
                bare_star = true;
                bare_star_line = sline;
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
            pa->star = !ds;
            pa->dstar = ds;
            advance();
            n->kids.push_back(pa);
            star_seen = true;
            if (at_op(P_COMMA)) {
                advance();
                continue;
            }
            break;
        }
        if (at_op(P_SLASH)) { // lambda a, /, b: …（PEP 570）：`/` 之前的位置形参是仅位置的
            uint32_t sline = cur().line;
            if (star_seen) {
                err = {sline, "/ must be ahead of *"};
                return nullptr;
            }
            bool any = false, dup = false;
            for (Node *pa : n->kids)
                if (!pa->star && !pa->dstar) {
                    any = true;
                    if (pa->posonly)
                        dup = true; // 已有一组仅位置形参：重复的 '/'（审计-11 M11）
                    pa->posonly = true;
                }
            if (!any || dup) {
                err = {sline, "invalid syntax"};
                return nullptr;
            }
            advance();
            if (at_op(P_COMMA)) {
                advance();
                continue;
            }
            break;
        }
        if (!at(TK_NAME)) {
            err = {cur().line, "expected parameter"};
            return nullptr;
        }
        Node *pa = nd(NK_ArgDef);
        pa->str = cur().str;
        if (star_seen)
            pa->op = 1; // 仅关键字形参标记
        advance();
        if (at_op(P_ASSIGN) || at_op(P_FATARROW)) {
            pa->late_default = at_op(P_FATARROW);
            advance();
            pa->b = parse_expr();
            if (!pa->b)
                return nullptr;
        }
        n->kids.push_back(pa);
        if (at_op(P_COMMA)) {
            advance();
            continue;
        }
        break;
    }
    if (!params_ok(n, n->kids.size()))
        return nullptr; // 重名 / 多个 * / 缺省后无缺省（同 def）
    if (bare_star) {
        bool any_kw = false;
        for (Node *pa : n->kids)
            if (pa->op == 1) {
                any_kw = true;
                break;
            }
        if (!any_kw) {
            err = {bare_star_line, "named parameters must follow bare *"};
            return nullptr;
        }
    }
    if (!expect_op(P_COLON, "':'"))
        return nullptr;
    bool saved_func = in_func_body;
    in_func_body = true; // lambda 是函数体：允许 yield 表达式（CPython `lambda: (yield 1)`）
    n->b = parse_expr();
    in_func_body = saved_func;
    if (!n->b)
        return nullptr;
    n->ival = (int64_t)n->kids.size();
    return n;
}

// 显示位元素：[*x] / {*x} / (a, *x) 星号解包——unpack 标记随元素节点（与 NK_Comp.star 解耦）
Node *Parser::parse_display_elem() {
    if (at_op(P_STAR)) {
        advance();
        Node *inner = parse_expr();
        if (!inner)
            return nullptr;
        inner->unpack = true;
        return inner;
    }
    return parse_expr();
}

Node *Parser::parse_list_or_comp() {
    advance();
    if (at_op(P_RB)) {
        advance();
        return nd(NK_ListE);
    }
    Node *first = parse_display_elem();
    if (!first)
        return nullptr;
    if (first->unpack && (at_kw(KW_FOR) || at_kw(KW_ASYNC))) {
        err = {cur().line, "iterable unpacking cannot be used in comprehension"};
        return nullptr;
    }
    if (at_kw(KW_FOR) || at_kw(KW_ASYNC))
        return parse_compr(first, false);
    Node *n = nd(NK_ListE);
    n->kids.push_back(first);
    while (at_op(P_COMMA)) {
        advance();
        if (at_op(P_RB))
            break;
        Node *e2 = parse_display_elem();
        if (!e2)
            return nullptr;
        n->kids.push_back(e2);
    }
    if (!expect_op(P_RB, "']'"))
        return nullptr;
    return n;
}

Node *Parser::parse_dict_or_comp() {
    advance();
    if (at_op(P_RC)) {
        advance();
        return nd(NK_DictE); // {} = 空 dict（与 Python 一致）
    }
    if (at_op(P_DSTAR)) { // {**m, ...}：星号解包首项（dict 路径；CPython 3.5+）
        Node *n = nd(NK_DictE);
        auto star_pair = [&]() -> bool {
            advance(); // **
            Node *m = parse_expr();
            if (!m)
                return false;
            Node *pr = nd(NK_Pair);
            pr->star = true;
            pr->a = m;
            n->kids.push_back(pr);
            return true;
        };
        if (!star_pair())
            return nullptr;
        while (at_op(P_COMMA)) {
            advance();
            if (at_op(P_RC))
                break;
            if (at_op(P_DSTAR)) {
                if (!star_pair())
                    return nullptr;
                continue;
            }
            Node *k2 = parse_expr();
            if (!k2)
                return nullptr;
            if (!expect_op(P_COLON, "':'"))
                return nullptr;
            Node *v2 = parse_expr();
            if (!v2)
                return nullptr;
            Node *pair = nd(NK_Pair);
            pair->a = k2;
            pair->b = v2;
            n->kids.push_back(pair);
        }
        if (!expect_op(P_RC, "'}'"))
            return nullptr;
        return n;
    }
    Node *k = parse_display_elem();
    if (!k)
        return nullptr;
    if (k->unpack && at_op(P_COLON)) {
        err = {cur().line, "invalid starred key"};
        return nullptr;
    }
    if (at_op(P_COLON)) { // dict 路径
        advance();
        Node *v = parse_expr();
        if (!v)
            return nullptr;
        if (at_kw(KW_FOR) || at_kw(KW_ASYNC)) {
            Node *pair = nd(NK_Pair);
            pair->a = k;
            pair->b = v;
            return parse_compr(pair, false, true);
        }
        Node *n = nd(NK_DictE);
        Node *p0 = nd(NK_Pair);
        p0->a = k;
        p0->b = v;
        n->kids.push_back(p0);
        while (at_op(P_COMMA)) {
            advance();
            if (at_op(P_RC))
                break;
            if (at_op(P_DSTAR)) { // {"k": v, **m}：循环内星号项
                advance();
                Node *m2 = parse_expr();
                if (!m2)
                    return nullptr;
                Node *pr = nd(NK_Pair);
                pr->star = true;
                pr->a = m2;
                n->kids.push_back(pr);
                continue;
            }
            Node *k2 = parse_expr();
            if (!k2)
                return nullptr;
            if (!expect_op(P_COLON, "':'"))
                return nullptr;
            Node *v2 = parse_expr();
            if (!v2)
                return nullptr;
            Node *pair = nd(NK_Pair);
            pair->a = k2;
            pair->b = v2;
            n->kids.push_back(pair);
        }
        if (!expect_op(P_RC, "'}'"))
            return nullptr;
        return n;
    }
    // set 路径：{expr, ...} / {expr for ...} / {*x, ...}（星号元素=集合解包）
    if (k->unpack && (at_kw(KW_FOR) || at_kw(KW_ASYNC))) {
        err = {cur().line, "iterable unpacking cannot be used in comprehension"};
        return nullptr;
    }
    if (at_kw(KW_FOR) || at_kw(KW_ASYNC))
        return parse_compr(k, false, false, true, true);
    Node *n = nd(NK_SetE);
    n->kids.push_back(k);
    while (at_op(P_COMMA)) {
        advance();
        if (at_op(P_RC))
            break;
        Node *e2 = parse_display_elem();
        if (!e2)
            return nullptr;
        n->kids.push_back(e2);
    }
    if (!expect_op(P_RC, "'}'"))
        return nullptr;
    return n;
}

Node *Parser::parse_compr(Node *first, bool generator, bool is_dict, bool need_close, bool is_set) {
    if (!nest_enter("expressions"))
        return nullptr;
    NestGuard ng_compr{depth};
    Node *n = nd(NK_Comp);
    n->a = first;
    n->star = generator;
    n->paren_tuple = is_dict;
    n->setlike = is_set;
    while (true) {
        bool is_async = false;
        if (at_kw(KW_ASYNC)) {
            advance();
            is_async = true;
        }
        if (!at_kw(KW_FOR)) {
            if (is_async) {
                err = {cur().line, "expected 'for' after 'async'"};
                return nullptr;
            }
            break;
        }
        advance();
        Node *cf = nd(NK_CompFor);
        cf->async_stmt = is_async;
        cf->a = parse_target_list();
        if (!cf->a)
            return nullptr;
        if (!at_kw(KW_IN)) {
            err = {cur().line, "expected 'in'"};
            return nullptr;
        }
        advance();
        cf->b = parse_or();
        if (!cf->b)
            return nullptr;
        n->kids.push_back(cf);
        while (at_kw(KW_IF)) {
            advance();
            Node *ci = nd(NK_CompIf);
            ci->a = parse_or();
            if (!ci->a)
                return nullptr;
            n->kids.push_back(ci);
        }
    }
    if (generator) {
        if (need_close && !expect_op(P_RP, "')'"))
            return nullptr; // 实参语境：')' 属外层调用
    } else if (is_set) {
        if (!expect_op(P_RC, "'}'"))
            return nullptr;
    } else if (is_dict) {
        if (!expect_op(P_RC, "'}'"))
            return nullptr;
    } else {
        if (!expect_op(P_RB, "']'"))
            return nullptr;
    }
    return n;
}

} // namespace pyl

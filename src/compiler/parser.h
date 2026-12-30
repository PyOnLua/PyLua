// parser.h — 递归下降（语句）+ Pratt（表达式）解析器（header-only）。
#pragma once
#include "ast.h"
#include <new>

namespace pyl {

struct ParseError {
    uint32_t line;
    std::string msg;
};

// 解析递归深度护栏——嵌套括号/列表/pattern/块过深在解析期报错（防 C 栈溢出；CPython 同型限制。RAII
// 出栈，早退路径不漏减）
struct NestGuard {
    int &d;
    ~NestGuard() { --d; }
};

struct Parser {
    VM &vm;
    std::vector<Token> toks;
    size_t p = 0;
    NodeArena &arena;
    ParseError err;
    std::string chunkname;
    const char *annot_src = nullptr;
    uint32_t annot_src_len = 0;
    bool in_fn_body = false;
    bool in_func_body = false; // return/yield 语法上下文（模块/类体为 false，def/lambda 体内为 true）
    bool in_class_body = false;
    bool allow_top_return = false;   // eval 包装的 `return (expr)` 顶层模块体专用
    bool strip_meta = false;         // --strip 编译：源码不保留 docstring / 类 __firstlineno__ 赋值
    int ann_stmt_count = 0;          // 模块/类体的注解语句计数（先置 __annotate__ = None 的依据）
    bool future_annotations = false; // 模块顶部有 from __future__ import annotations（PEP 563）：注解恒为源码串

    Parser(VM &v, std::vector<Token> t, NodeArena &ar, const char *name, const char *asrc = nullptr,
           uint32_t asrc_len = 0, bool top_ret = false, bool strip = false)
        : vm(v), toks(std::move(t)), arena(ar), chunkname(name ? name : "<string>"), annot_src(asrc),
          annot_src_len(asrc_len), allow_top_return(top_ret), strip_meta(strip) {}

    Token &cur() { return toks[p]; }
    Token &peek(int n = 1) { return toks[p + n < toks.size() ? p + n : toks.size() - 1]; }
    bool at(Tk k) { return cur().kind == k; }
    bool at_kw(Pkw k) { return cur().kind == TK_KEYWORD && cur().kw == k; }
    bool at_op(Pop o) { return cur().kind == TK_OP && cur().op == o; }
    void advance() {
        if (cur().kind != TK_EOF)
            p++;
    }
    // 刚消费完的表达式末尾 token 的真实结束偏移（避开下一 token 前的空白/行注释）。
    uint32_t prev_end_pos() {
        if (p > 0 && p <= toks.size()) {
            const Token &pt = toks[p - 1];
            if (pt.src_end)
                return pt.src_end;
            return pt.src_pos;
        }
        return annot_src_len;
    }

    // 递归深度（NestGuard 出栈）。
    inline static thread_local int depth = 0;
    static constexpr int MAX_NEST = 250;
    bool nest_enter(const char *what) {
        if (++depth > MAX_NEST) {
            --depth;
            if (!err.msg.size())
                err = {cur().line, std::string("too many nested ") + what};
            return false;
        }
        return true;
    }
    bool expect_op(Pop o, const char *what) {
        if (at_op(o)) {
            advance();
            return true;
        }
        if (!err.msg.size())
            err = {cur().line, std::string("expected ") + what};
        return false;
    }
    bool expect_newline() {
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
    Node *nd(NK k) {
        Node *n = arena.alloc();
        n->kind = k;
        n->line = cur().line;
        n->col = cur().col;
        return n;
    }

    // docstring 脱糖：体首语句为纯字符串字面量 → __doc__ = "..."赋值（模块=全局 / 类=类属性 / 函数=局部绑定——CPython
    // 位点；f-string/bytes 不算）。函数对象的 f.__doc__ 属性位依赖"函数属性承载"基建（现缺），记为已知缺口。
    void desugar_docstring(std::vector<Node *> &kids, size_t start) {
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
    void capture_docstring(Node *fn, size_t start) {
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

    Node *parse_module() {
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
    Node *mk_annotate_none() {
        Node *tgt = nd(NK_Name);
        tgt->str = pyl_str_c(vm, "__annotate__");
        Node *a = nd(NK_Assign);
        a->kids.push_back(tgt);
        a->a = nd(NK_None);
        return a;
    }

    // 注解表达式节点。raw=注解源码原文。
    std::pair<Node *, Str *> ann_node(Node *e, Str *raw) {
        if (future_annotations) {
            Node *s = nd(NK_Str);
            s->str = raw;
            s->line = e->line;
            return {s, raw};
        }
        return {e, e->kind == NK_Str ? e->str : raw};
    }

    Node *parse_block() {
        if (!expect_op(P_COLON, "':'"))
            return nullptr;
        return parse_block_tail();
    }
    // ':' 已消费后的块体（换行+INDENT 或同行简单语句）
    Node *parse_block_tail() {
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

    Node *parse_statement() {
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
    bool stmt_is_assignment() {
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
    Node *parse_annassign() {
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

    Node *parse_simple_statement() {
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

    Node *parse_if() {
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

    Node *parse_while() {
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

    Node *parse_for() {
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

    bool params_ok(Node *fn, size_t np) {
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

    Node *parse_def() {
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
            if (at_op(P_ASSIGN)) {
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
    Node *parse_type_alias() {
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
    bool parse_type_params(Node *n) {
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

    Node *parse_class() {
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

    Node *parse_try() {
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

    Node *parse_with() {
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
    bool at_name_kw(const char *s) {
        if (cur().kind != TK_NAME || !cur().str)
            return false;
        Str *t = cur().str;
        return t->len == strlen(s) && memcmp(t->data, s, t->len) == 0;
    }
    // "match" 后续 token 扫描：同一逻辑行内、括号深度 0 处出现 ':' 且其后（跳换行）是 'case' → match 语句。
    bool match_stmt_ahead() {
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

    Node *parse_match() {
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
    Node *wrap_as_pattern(Node *top, std::vector<Str *> *caps) {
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

    bool pat_caps_has(const std::vector<Str *> &caps, Str *nm) {
        for (Str *s : caps)
            if (s == nm || str_eq(s, nm))
                return true;
        return false;
    }
    bool pat_caps_merge(std::vector<Str *> *outer, const std::vector<Str *> &branch, uint32_t line) {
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
    bool pat_caps_same(const std::vector<Str *> &a, const std::vector<Str *> &b) {
        if (a.size() != b.size())
            return false;
        for (Str *nm : a)
            if (!pat_caps_has(b, nm))
                return false;
        return true;
    }
    // 解析或模式（p1 | p2）：每个备选独立捕获集合，集合必须一致；捕获并入外层 caps
    Node *parse_pat_or(std::vector<Str *> *caps) {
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
    Node *parse_pattern() {
        std::vector<Str *> caps;
        Node *top = parse_pat_or(&caps);
        if (!top)
            return nullptr;
        return wrap_as_pattern(top, &caps);
    }
    // 嵌套模式（序列元素/分组/类实参/映射值）：支持 |，捕获并入外层集合
    Node *parse_pattern_nested(std::vector<Str *> *caps) {
        if (!nest_enter("patterns"))
            return nullptr;
        NestGuard ng_pat{depth};
        Node *top = parse_pat_or(caps);
        if (!top)
            return nullptr;
        return wrap_as_pattern(top, caps);
    }
    void pat_capture(std::vector<Str *> *caps, Str *name) {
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

    Node *parse_pattern_term(std::vector<Str *> *caps) {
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

    Node *parse_pattern_seq(std::vector<Str *> *caps, char open) {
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
    Node *parse_pattern_seq_tail(Node *first, char close, std::vector<Str *> *caps) {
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
    Node *parse_pattern_star_elem(std::vector<Str *> *caps) {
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

    Node *parse_pattern_atom(std::vector<Str *> *caps) {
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
    Node *parse_map_key() {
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
    Node *parse_pattern_map(std::vector<Str *> *caps) {
        advance();
        Node *n = nd(NK_PatMap);
        if (!at_op(P_RC)) {
            while (true) {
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

    Node *parse_import() {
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

    Node *parse_import_from() {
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

    static bool target_has_star(Node *n) {
        if (!n)
            return false;
        if (n->star)
            return true;
        for (Node *k : n->kids)
            if (target_has_star(k))
                return true;
        return false;
    }

    Node *parse_target_list() {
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
    Node *parse_star_or_postfix() {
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
    Node *parse_target_bracket() {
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
    Node *parse_target_paren() {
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

    Node *parse_exprlist() {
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

    Node *parse_star_or_postfix_expr() {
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
    bool at_walrus() {
        return cur().kind == TK_NAME && peek().kind == TK_OP && peek().op == P_COLON && peek(2).kind == TK_OP &&
               peek(2).op == P_ASSIGN;
    }
    // 解析一个海象（已由 at_walrus 确认；值取右侧三元表达式）
    Node *parse_walrus() {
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

    Node *parse_expr() { return parse_ternary(); }

    // x |> f(args) ⟺ f(x, args...)：管道值注入为右侧调用首个位置实参（PyLua 扩展）。
    Node *parse_ternary() {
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

    Node *parse_pipe() {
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
    Node *parse_qq() {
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

    Node *parse_or() {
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
    Node *parse_and() {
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
    Node *parse_not() {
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

    Node *parse_comparison() {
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

    Node *binchain1(Node *(Parser::*next)(), Pop op) {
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
    Node *binchain2(Node *(Parser::*next)(), Pop op1, Pop op2) {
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
    Node *binchain4(Node *(Parser::*next)(), Pop op1, Pop op2, Pop op3, Pop op4) {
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
    Node *parse_bitor() { return binchain1(&Parser::parse_bitxor, P_BOR); }
    Node *parse_bitxor() { return binchain1(&Parser::parse_bitand, P_BXOR); }
    Node *parse_bitand() { return binchain1(&Parser::parse_shift, P_BAND); }
    Node *parse_shift() { return binchain2(&Parser::parse_arith, P_SHL, P_SHR); }
    Node *parse_arith() { return binchain2(&Parser::parse_term, P_PLUS, P_MINUS); }
    Node *parse_term() { return binchain4(&Parser::parse_factor, P_STAR, P_SLASH, P_DSLASH, P_MOD); }

    Node *parse_factor() {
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
    // await_primary: 'await' primary | 'spawn' call_expr | primary（Python 语法优先级：高于算术/比较，低于幂与后缀）
    Node *parse_await_primary() {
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
    Node *parse_power() {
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

    Node *parse_postfix_expr() {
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

    Node *parse_subscript_list() {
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
    Node *parse_slice_item() {
        if (at_op(P_COLON))
            return parse_slice(nullptr);
        Node *lo = parse_expr();
        if (!lo)
            return nullptr;
        if (at_op(P_COLON))
            return parse_slice(lo);
        return lo;
    }
    Node *parse_slice(Node *lo) {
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
    Node *parse_yield_expr(bool allow_list) {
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

    Node *parse_atom() {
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

    Node *parse_lambda() {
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
            if (at_op(P_ASSIGN)) {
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
    Node *parse_display_elem() {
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

    Node *parse_list_or_comp() {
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

    Node *parse_dict_or_comp() {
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

    Node *parse_compr(Node *first, bool generator, bool is_dict = false, bool need_close = true, bool is_set = false) {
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
};

} // namespace pyl

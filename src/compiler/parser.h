// parser.h — 递归下降（语句）+ Pratt（表达式）解析器声明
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
    uint32_t prev_end_pos();

    // 递归深度（NestGuard 出栈）。
    inline static thread_local int depth = 0;
    static constexpr int MAX_NEST = 250;
    bool nest_enter(const char *what);
    bool expect_op(Pop o, const char *what);
    bool expect_newline();
    Node *nd(NK k);

    // 语句解析（parser_stmt.cpp）
    void desugar_docstring(std::vector<Node *> &kids, size_t start);
    void capture_docstring(Node *fn, size_t start);
    Node *parse_module();
    Node *mk_annotate_none();
    std::pair<Node *, Str *> ann_node(Node *e, Str *raw);
    Node *parse_block();
    Node *parse_block_tail();
    Node *parse_statement();
    bool stmt_is_assignment();
    Node *parse_annassign();
    Node *parse_simple_statement();
    Node *parse_if();
    Node *parse_while();
    Node *parse_for();
    bool params_ok(Node *fn, size_t np);
    Node *parse_def();
    Node *parse_type_alias();
    bool parse_type_params(Node *n);
    Node *parse_class();
    Node *parse_try();
    Node *parse_with();
    Node *parse_import();
    Node *parse_import_from();

    // 模式匹配解析（parser_pattern.cpp）
    bool at_name_kw(const char *s);
    bool match_stmt_ahead();
    Node *parse_match();
    Node *wrap_as_pattern(Node *top, std::vector<Str *> *caps);
    bool pat_caps_has(const std::vector<Str *> &caps, Str *nm);
    bool pat_caps_merge(std::vector<Str *> *outer, const std::vector<Str *> &branch, uint32_t line);
    bool pat_caps_same(const std::vector<Str *> &a, const std::vector<Str *> &b);
    Node *parse_pat_or(std::vector<Str *> *caps);
    Node *parse_pattern();
    Node *parse_pattern_nested(std::vector<Str *> *caps);
    void pat_capture(std::vector<Str *> *caps, Str *name);
    Node *parse_pattern_term(std::vector<Str *> *caps);
    Node *parse_pattern_seq(std::vector<Str *> *caps, char open);
    Node *parse_pattern_seq_tail(Node *first, char close, std::vector<Str *> *caps);
    Node *parse_pattern_star_elem(std::vector<Str *> *caps);
    Node *parse_pattern_atom(std::vector<Str *> *caps);
    Node *parse_map_key();
    Node *parse_pattern_map(std::vector<Str *> *caps);

    // 表达式与推导式解析（parser_expr.cpp）
    static bool target_has_star(Node *n);
    Node *parse_target_list();
    Node *parse_star_or_postfix();
    Node *parse_target_bracket();
    Node *parse_target_paren();
    Node *parse_exprlist();
    Node *parse_star_or_postfix_expr();
    bool at_walrus();
    Node *parse_walrus();
    Node *parse_expr() { return parse_ternary(); }
    Node *parse_ternary();
    Node *parse_pipe();
    Node *parse_qq();
    Node *parse_or();
    Node *parse_and();
    Node *parse_not();
    Node *parse_comparison();
    Node *binchain1(Node *(Parser::*next)(), Pop op);
    Node *binchain2(Node *(Parser::*next)(), Pop op1, Pop op2);
    Node *binchain4(Node *(Parser::*next)(), Pop op1, Pop op2, Pop op3, Pop op4);
    Node *parse_bitor() { return binchain1(&Parser::parse_bitxor, P_BOR); }
    Node *parse_bitxor() { return binchain1(&Parser::parse_bitand, P_BXOR); }
    Node *parse_bitand() { return binchain1(&Parser::parse_shift, P_BAND); }
    Node *parse_shift() { return binchain2(&Parser::parse_arith, P_SHL, P_SHR); }
    Node *parse_arith() { return binchain2(&Parser::parse_term, P_PLUS, P_MINUS); }
    Node *parse_term() { return binchain4(&Parser::parse_factor, P_STAR, P_SLASH, P_DSLASH, P_MOD); }
    Node *parse_factor();
    Node *parse_await_primary();
    Node *parse_power();
    Node *parse_postfix_expr();
    Node *parse_subscript_list();
    Node *parse_slice_item();
    Node *parse_slice(Node *lo);
    Node *parse_yield_expr(bool allow_list);
    Node *parse_atom();
    Node *parse_lambda();
    Node *parse_display_elem();
    Node *parse_list_or_comp();
    Node *parse_dict_or_comp();
    Node *parse_compr(Node *first, bool generator, bool is_dict = false, bool need_close = true, bool is_set = false);
};

} // namespace pyl

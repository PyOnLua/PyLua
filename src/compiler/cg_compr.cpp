// cg_compr.cpp — 列表/集合/字典推导式与生成器表达式代码生成
#include "codegen_internal.h"

namespace pyl {

bool Codegen::compr_node_fallback(Node *n, int depth, bool allow_await) {
    if (!n)
        return false;
    if (depth > 64)
        return true;
    switch (n->kind) {
    case NK_Yield:
        if (allow_await && n->op == 2)
            return false; // async 语境：await 可内联编译
        return true;
    case NK_Walrus:
    case NK_Lambda:
    case NK_Def:
    case NK_Class:
        return true;
    case NK_Comp:
        if (n->star)
            return true; // 内嵌生成器表达式创建逃逸协程闭包
        break;           // list/set/dict 嵌套推导式继续递归，防其内含 lambda/生成器
    case NK_FStr: {      // f-string 子表达式是源码串：解析后同口径判定
        bool fb = false;
        for_each_fstr_sub(n, [&](Node *sub) {
            if (compr_node_fallback(sub, depth + 1, allow_await))
                fb = true;
        });
        return fb;
    }
    default:
        break;
    }
    if (compr_node_fallback(n->a, depth + 1, allow_await) || compr_node_fallback(n->b, depth + 1, allow_await) ||
        compr_node_fallback(n->c, depth + 1, allow_await) || compr_node_fallback(n->d, depth + 1, allow_await))
        return true;
    for (Node *k : n->kids)
        if (compr_node_fallback(k, depth + 1, allow_await))
            return true;
    return false;
}
// 推导式是否含 async for 子句或 await 表达式（决定内联/闭包协程化及 async generator 化）
bool Codegen::compr_has_async(Node *n, int depth) {
    if (!n || depth > 64)
        return false;
    if (n->kind == NK_Yield && n->op == 2)
        return true;
    if (n->kind == NK_CompFor && n->async_stmt)
        return true;
    if (n->kind == NK_Def || n->kind == NK_Class || n->kind == NK_Lambda)
        return false;
    if (n->kind == NK_FStr) { // f-string 子表达式在 fparts 中：解析后逐项递归（审计-16 H10）
        bool fb = false;
        for_each_fstr_sub(n, [&](Node *sub) {
            if (compr_has_async(sub, depth + 1))
                fb = true;
        });
        return fb;
    }
    if (compr_has_async(n->a, depth + 1) || compr_has_async(n->b, depth + 1) || compr_has_async(n->c, depth + 1) ||
        compr_has_async(n->d, depth + 1))
        return true;
    for (Node *k : n->kids)
        if (compr_has_async(k, depth + 1))
            return true;
    return false;
}
bool Codegen::compr_pure_name_target(Node *t, bool in_seq) {
    if (!t)
        return false;
    if (t->kind == NK_Name)
        return in_seq || !t->star;
    if (t->kind == NK_TupleE || t->kind == NK_ListE) {
        for (Node *k : t->kids)
            if (!compr_pure_name_target(k, true))
                return false;
        return true;
    }
    return false;
}
bool Codegen::expr_uses_any_of(Node *n, const std::set<Str *> &names, int depth) {
    if (!n || names.empty())
        return false;
    if (depth > 64)
        return true;
    switch (n->kind) {
    case NK_Def:
    case NK_Class:
        return false;
    case NK_Name:
        return names.count(n->str) != 0;
    case NK_FStr:
        for (const FStrPart &fp : n->fparts)
            if (!fp.expr.empty())
                return true;
        return false;
    default:
        break;
    }
    if (expr_uses_any_of(n->a, names, depth + 1) || expr_uses_any_of(n->b, names, depth + 1) ||
        expr_uses_any_of(n->c, names, depth + 1) || expr_uses_any_of(n->d, names, depth + 1))
        return true;
    for (Node *k : n->kids)
        if (expr_uses_any_of(k, names, depth + 1))
            return true;
    return false;
}
bool Codegen::compr_scope_fallback(Node *e, bool allow_await) {
    if (e->kids.empty() || e->kids[0]->kind != NK_CompFor)
        return true;
    if (compr_node_fallback(e->a, 0, allow_await))
        return true;
    for (Node *cl : e->kids)
        if (compr_node_fallback(cl, 0, allow_await))
            return true;
    // 前向引用检查（[y for x in [1,2] for y in y] 等）
    std::set<Str *> all_targets;
    std::vector<Str *> tmp_ord;
    for (Node *cl : e->kids) {
        if (cl->kind == NK_CompFor) {
            if (!compr_pure_name_target(cl->a))
                return true;
            bind_name_into(cl->a, all_targets, tmp_ord);
        }
    }
    std::set<Str *> bound_so_far;
    std::set<Str *> unbound(all_targets.begin(), all_targets.end());
    for (size_t ci = 0; ci < e->kids.size(); ci++) {
        Node *cl = e->kids[ci];
        if (cl->kind == NK_CompFor) {
            if (ci > 0) {
                if (!unbound.empty() && expr_uses_any_of(cl->b, unbound))
                    return true;
            }
            tmp_ord.clear();
            bind_name_into(cl->a, bound_so_far, tmp_ord);
            for (Str *s : tmp_ord)
                unbound.erase(s); // 增量维护未绑定集：O(n log n)
        } else if (cl->kind == NK_CompIf) {
            if (!unbound.empty() && expr_uses_any_of(cl->a, unbound))
                return true;
        }
    }
    return false;
}

int Codegen::gen_compr_inline(FnState *fs, Node *e, bool is_dict) {
    int acc = fs->reg();
    if (is_dict)
        fs->emit(mk_iABC(OP_NEWDICT, acc, 0, 0));
    else if (e->setlike)
        fs->emit(mk_misc(MISC_NEWSET, acc));
    else
        fs->emit(mk_iABC(OP_NEWLIST, acc, 0, 0));
    fs->cur_line = e->kids[0]->line;
    fs->cur_col = e->kids[0]->col;
    int src0 = exp(fs, e->kids[0]->b);
    if (err.msg.size())
        return 0;
    fs->nregs = src0 + 3; // 首层 FORPREP 状态块 src0..src0+2
    int val0 = fs->reg(); // 首层循环变量值槽（目标局部槽分配于其上方）
    std::vector<Node *> targets;
    for (Node *cl : e->kids)
        if (cl->kind == NK_CompFor)
            collect_targets(cl->a, targets);
    std::set<Str *> seen_targets;
    std::vector<Str *> ungdecl; // 临时摘除 global_decl 的目标名（循环后恢复全局性）
    // OOM 异常路径的局部容器析构由栈展开执行，CxxGuard 仅做幂等兜底（审计-11 H14c）
    size_t locals_base = fs->locals.size();
    int first_target_reg = fs->nregs;
    std::set<Str *> b1;
    std::vector<Str *> o1;
    for (Node *t : targets) {
        o1.clear();
        b1.clear();
        bind_name_into(t, b1, o1);
        for (Str *s : o1) {
            if (!seen_targets.insert(s).second)
                continue;
            if (fs->global_decl.count(s)) {
                fs->global_decl.erase(s);
                ungdecl.push_back(s);
            }
            int r = fs->reg();
            fs->locals.push_back({s, (uint8_t)r, false});
            fs->locals.back().start = fs->here(); // 推导式循环变量的生效起点
        }
    }
    if (!err.msg.size()) {
        fs->compr_depth++;
        compr_loops(fs, e, 0, acc, src0, val0);
        fs->compr_depth--;
    }
    bool any_cap = false;
    for (size_t i = locals_base; i < fs->locals.size(); i++)
        if (fs->locals[i].captured) {
            any_cap = true;
            break;
        }
    if (any_cap && !err.msg.size())
        fs->emit(mk_misc(MISC_CLOSE, first_target_reg));
    { // 回填推导式局部变量的生效终点（区间外不可见），转存调试信息后弹出
        uint32_t end_off = fs->here();
        for (size_t i = locals_base; i < fs->locals.size(); i++) {
            fs->locals[i].end = end_off;
            fs->extra_locals.push_back(fs->locals[i]);
        }
    }
    fs->locals.resize(locals_base);
    for (Str *s : ungdecl)
        fs->global_decl.insert(s);
    if (err.msg.size())
        return 0;
    fs->nregs = acc + 1;
    return acc;
}

int Codegen::gen_compr(FnState *fs, Node *e) {
    bool is_gen = e->star;
    bool is_dict = e->paren_tuple;
    bool has_async = compr_has_async(e);
    bool async_ctx = (fs->flags & PF_ASYNC) != 0;
    if (has_async && !async_ctx) {
        *fs->err = {e->line, "asynchronous comprehension outside of an asynchronous function"};
        return 0;
    }
    if (!is_gen && !fs->is_class_body && fs->compr_depth < 2 && !compr_scope_fallback(e, async_ctx))
        return gen_compr_inline(fs, e, is_dict);
    if (e->kids.empty() || e->kids[0]->kind != NK_CompFor) {
        *fs->err = {e->line, "internal: invalid comprehension"};
        return 0;
    }
    int dst = fs->reg();
    fs->nregs = dst + 2; // 预留 dst(闭包) 与 dst+1(最外层可迭代对象实参)
    exp_to(fs, e->kids[0]->b, dst + 1);
    if (err.msg.size())
        return 0;
    char nm[32];
    snprintf(nm, sizeof(nm), "<compr%d>", compr_counter++);
    FnState child(fs->vm);
    child.prev = fs;
    child.err = &err;
    child.chunkname = fs->chunkname;
    child.source = fs->source;
    child.name = fs->intern_c(nm);
    child.cur_line = e->line;
    child.cur_col = e->col;
    // 局部：@iter0(形参 0) + @acc(槽 1) + 去重后的各 for 目标
    Str *p0 = fs->intern_c("@iter0");
    child.locals.push_back({p0, 0, false});
    child.locals.push_back({fs->intern_c("@acc"), 1, false});
    std::vector<Node *> targets;
    for (Node *cl : e->kids)
        if (cl->kind == NK_CompFor)
            collect_targets(cl->a, targets);
    std::set<Str *> seen_t;
    for (Node *t : targets) {
        std::set<Str *> b1;
        std::vector<Str *> o1;
        bind_name_into(t, b1, o1); // 目标名直接收集（collect_bound 不处理表达式节点）
        for (Str *s : o1) {
            if (!seen_t.insert(s).second)
                continue;
            child.locals.push_back({s, (uint8_t)child.locals.size(), false});
        }
    }
    if (child.locals.size() > 245) {
        *fs->err = {e->line, "too many local variables"};
        return 0;
    }
    child.bound.insert(p0);
    child.bound.insert(fs->intern_c("@acc"));
    child.nregs = (int)child.locals.size();
    int acc = 1;
    if (is_gen)
        child.emit(mk_iABC(OP_LOADNIL, acc, 0, 0));
    else if (is_dict)
        child.emit(mk_iABC(OP_NEWDICT, acc, 0, 0));
    else if (e->setlike)
        child.emit(mk_misc(MISC_NEWSET, acc));
    else
        child.emit(mk_iABC(OP_NEWLIST, acc, 0, 0));
    int src0 = child.reg();
    child.nregs = src0 + 3;
    int val0 = child.reg();
    child.emit(mk_iABC(OP_MOVE, src0, 0, 0));
    if (is_gen) {
        child.flags |= PF_GENERATOR;
        if (has_async) {
            child.flags |= PF_ASYNC | PF_ASYNCGEN;
            child.async_gen = true;
        }
    } else if (has_async) {
        child.flags |= PF_GENERATOR | PF_ASYNC; // 闭包协程：外层 await 取回结果
    }
    compr_loops(&child, e, 0, acc, src0, val0);
    if (err.msg.size())
        return 0;
    child.emit(mk_iABC(OP_RETURN, acc, 0, 0));
    std::vector<Str *> comp_params = {p0};
    std::vector<Str *> no_kwonly;
    Proto *p = finish_proto(&child, nm, 1, nullptr, nullptr, comp_params, no_kwonly);
    if (!p)
        return 0;
    fs->protos.push_back(p);
    fs->emit(mk_iABx(OP_CLOSURE, dst, (int)fs->protos.size() - 1));
    if (fs->nregs < dst + 2)
        fs->nregs = dst + 2;
    fs->emit(mk_iABC(OP_CALL, dst, 2, 0));
    if (has_async && !is_gen) {
        int ad = fs->reg();
        dst = gen_await_to(fs, ad, dst);
        if (err.msg.size())
            return 0;
    }
    fs->nregs = dst + 1;
    return dst;
}
void Codegen::collect_targets(Node *t, std::vector<Node *> &out) {
    if (!t)
        return;
    if (t->kind == NK_TupleE || t->kind == NK_ListE)
        for (Node *k : t->kids)
            collect_targets(k, out);
    else
        out.push_back(t);
}
void Codegen::compr_loops(FnState *fs, Node *e, size_t ci, int acc, int pre_src, int pre_val) {
    GenGuard gg(exp_depth, &err, e->line);
    if (err.msg.size())
        return;
    if (ci >= e->kids.size()) {
        // 核心：产出元素
        fs->cur_line = e->a->line;
        fs->cur_col = e->a->col;
        if (e->star) { // 生成器：yield 元素
            int r = exp(fs, e->a);
            if (err.msg.size())
                return;
            if (fs->async_gen) { // 异步生成器表达式：元素同样打 __agv__ 标记
                int w = fs->reg();
                fs->nregs = w + 2;
                fs->emit(mk_iABx(OP_GETGLOBAL, w, fs->kstr(fs->intern_c("__agv__"))));
                fs->emit(mk_iABC(OP_MOVE, w + 1, r, 0));
                fs->emit(mk_iABC(OP_CALL, w, 2, 0));
                fs->emit(mk_misc(MISC_YIELD, w));
                fs->emit(mk_misc(MISC_RESUMEVAL, r));
                fs->nregs = w + 1;
            } else {
                fs->emit(mk_misc(MISC_YIELD, r));
                fs->emit(mk_misc(MISC_RESUMEVAL, r));
            }
            fs->flags |= PF_GENERATOR;
        } else if (e->paren_tuple) { // dict comp
            Node *pr = e->a;
            int wm = fs->nregs;
            int kreg = fs->reg();
            exp_to(fs, pr->a, kreg);
            if (err.msg.size())
                return;
            fs->nregs = kreg + 1; // 键求值用过的临时槽已死，让给值
            int vreg = fs->reg();
            exp_to(fs, pr->b, vreg);
            if (err.msg.size())
                return;
            fs->emit(mk_iABC(OP_DICT_INSERT, acc, kreg, vreg));
            fs->nregs = wm;
        } else if (e->setlike) { // set comp
            int wm = fs->nregs;
            int r = exp(fs, e->a);
            if (err.msg.size())
                return;
            fs->emit(mk_misc(MISC_SET_INSERT, acc, r));
            fs->nregs = wm;
        } else {
            int wm = fs->nregs;
            int r = exp(fs, e->a);
            if (err.msg.size())
                return;
            fs->emit(mk_iABC(OP_LIST_APPEND, acc, r, 0));
            fs->nregs = wm;
        }
        return;
    }
    Node *cl = e->kids[ci];
    if (cl->kind == NK_CompFor) {
        fs->cur_line = cl->line;
        fs->cur_col = cl->col;
        bool use_pre = (ci == 0 && pre_src >= 0);
        if (cl->async_stmt) {
            // async for 子句：it = obj.__aiter__(); 循环 await it.__anext__()（StopAsyncIteration 结束）
            int src;
            if (use_pre) {
                src = pre_src;
            } else {
                src = exp(fs, cl->b);
                if (err.msg.size())
                    return;
            }
            int it = fs->reg();
            fs->kname_op(OP_GETFIELD, it, src, fs->intern_c("__aiter__"));
            fs->emit(mk_iABC(OP_CALL, it, 1, 0));
            int val = fs->reg();
            uint8_t adep = (uint8_t)(val + 1 > (int)fs->locals.size() ? val + 1 : fs->locals.size());
            uint32_t head = fs->here();
            fs->tryb.push_back({head, 0, 0, adep, 0});
            size_t tb_idx = fs->tryb.size() - 1;
            int f = fs->reg();
            fs->kname_op(OP_GETFIELD, f, it, fs->intern_c("__anext__"));
            fs->emit(mk_iABC(OP_CALL, f, 1, 0));
            int ad = fs->reg();
            f = gen_await_to(fs, ad, f);
            if (err.msg.size())
                return;
            uint32_t end = fs->here();
            fs->emit(mk_iABC(OP_MOVE, val, f, 0));
            store_target(fs, cl->a, val);
            if (err.msg.size())
                return;
            fs->nregs = adep + 1;
            compr_loops(fs, e, ci + 1, acc);
            if (err.msg.size())
                return;
            fs->emit(mk_iJ(OP_JMP, (int32_t)(head - fs->here() - 1)));
            uint32_t handler = fs->here();
            {
                int m = fs->reg();
                fs->nregs = m + 3;
                fs->emit(mk_iABx(OP_GETGLOBAL, m, fs->kstr(fs->intern_c("__exc_match__"))));
                fs->emit(mk_iABx(OP_GETGLOBAL, m + 1, fs->kstr(fs->intern_c("StopAsyncIteration"))));
                fs->emit(mk_iABC(OP_MOVE, m + 2, adep, 0));
                fs->emit(mk_iABC(OP_CALL, m, 3, 0));
                uint32_t jdone = fs->emit(mk_iAsBx(OP_JMPT, m, 0));
                fs->emit(mk_misc(MISC_RERAISE, adep));
                fs->set_sbx(jdone, OP_JMPT, m, (int32_t)(fs->here() - jdone - 1));
                fs->nregs = m + 1;
            }
            fs->tryb[tb_idx].end = end;
            fs->tryb[tb_idx].handler = handler;
            fs->tryb[tb_idx].hend = fs->here();
            if (!use_pre)
                fs->nregs = src;
            return;
        }
        int src, val;
        if (use_pre) {
            src = pre_src;
            val = pre_val;
        } else {
            src = exp(fs, cl->b);
            if (err.msg.size())
                return;
            fs->nregs = src + 3;
            val = fs->reg();
        }
        uint32_t jprep = fs->emit(mk_iAsBx(OP_FORPREP, src, 0)); // sBx 占位
        uint32_t head = fs->here();
        fs->emit(mk_iABC(OP_FORLOOP, src, val, 0));
        uint32_t jexit = fs->emit(mk_iJ(OP_JMP, 0));
        store_target(fs, cl->a, val);
        if (err.msg.size())
            return;
        compr_loops(fs, e, ci + 1, acc);
        if (err.msg.size())
            return;
        fs->emit(mk_iJ(OP_JMP, (int32_t)(head - fs->here() - 1)));
        fs->code[jexit] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jexit - 1));
        fs->set_sbx(jprep, OP_FORPREP, src, (int32_t)(fs->here() - jprep - 1));
        if (!use_pre)
            fs->nregs = src; // 状态块已死（首层在目标局部之下，不回退水位）
    } else if (cl->kind == NK_CompIf) {
        fs->cur_line = cl->line;
        fs->cur_col = cl->col;
        int c = exp(fs, cl->a);
        if (err.msg.size())
            return;
        uint32_t j = fs->emit(mk_iAsBx(OP_JMPF, c, 0));
        compr_loops(fs, e, ci + 1, acc);
        fs->set_sbx(j, OP_JMPF, c, (int32_t)(fs->here() - j - 1));
    }
}


} // namespace pyl

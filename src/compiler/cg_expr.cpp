// cg_expr.cpp — 绑定名预扫描、upvalue 捕获、表达式/常量折叠/f-string 代码生成

#include "codegen_internal.h"

namespace pyl {

// ============ 绑定名预扫描 ============
void Codegen::bind_name_into(Node *t, std::set<Str *> &bound, std::vector<Str *> &order) {
    if (!t)
        return;
    if (t->kind == NK_Name) {
        if (!bound.count(t->str)) {
            bound.insert(t->str);
            order.push_back(t->str);
        }
    } else if (t->kind == NK_TupleE || t->kind == NK_ListE) {
        for (Node *k : t->kids)
            bind_name_into(k, bound, order);
    }
}
// f-string 子表达式在 AST 里是源码串（FStrPart::expr），节点树遍历看不到其中的海象/lambda/
// 生成器——作用域分析须经本入口临时解析后下钻（gen_fstr 仍自行解析；节点落 sub_arena，
// 随编译单元回收）。解析失败时 parse_subexpr 已置 err、返回 nullptr，调用方跳过即可。
Node *Codegen::parse_fstr_part(const FStrPart &part, uint32_t line) {
    auto it = fstr_cache.find(&part.expr);
    if (it != fstr_cache.end())
        return it->second;
    if (fstr_depth >= FSTR_MAX_DEPTH) {
        if (err.msg.empty())
            err = {line, "f-string nesting too deep"};
        return nullptr;
    }
    struct FstrDepthGuard {
        int &d;
        ~FstrDepthGuard() { d--; }
    } fg{(fstr_depth++, fstr_depth)};
    Node *sub = parse_subexpr(part.expr, line);
    fstr_cache.emplace(&part.expr, sub);
    return sub;
}
void Codegen::collect_comp_walrus(Node *n, std::set<Str *> &bound, std::vector<Str *> &order, int depth) {
    if (!n || depth > 64)
        return;
    switch (n->kind) {
    case NK_Lambda:
    case NK_Def:
        // 函数体是嵌套作用域；参数默认值在定义处（推导式体内）求值，其中的海象目标同属包含作用域
        for (int i = 0; i < (int)n->ival && i < (int)n->kids.size(); i++)
            collect_comp_walrus(n->kids[i]->b, bound, order, depth + 1);
        return;
    case NK_Class:
        return;
    case NK_Walrus:
        bind_name_into(n->a, bound, order);
        collect_comp_walrus(n->b, bound, order, depth + 1);
        return;
    case NK_FStr:
        for_each_fstr_sub(n, [&](Node *sub) { collect_comp_walrus(sub, bound, order, depth + 1); });
        return;
    default:
        break;
    }
    collect_comp_walrus(n->a, bound, order, depth + 1);
    collect_comp_walrus(n->b, bound, order, depth + 1);
    collect_comp_walrus(n->c, bound, order, depth + 1);
    collect_comp_walrus(n->d, bound, order, depth + 1);
    for (Node *k : n->kids)
        collect_comp_walrus(k, bound, order, depth + 1);
}
// def/lambda 的参数默认值在定义处（本层作用域）就地求值：其中的海象目标按 PEP 572 绑定到本层——
// 收集本层绑定集时须下钻各默认值表达式（函数体是嵌套作用域、注解是延迟求值 thunk，都不下钻）。
void Codegen::collect_dflt_bound(Node *fn, std::set<Str *> &bound, std::set<Str *> &gdecl, std::set<Str *> &nldecl,
                                 std::vector<Str *> &order) {
    for (int i = 0; i < (int)fn->ival && i < (int)fn->kids.size(); i++)
        collect_bound(fn->kids[i]->b, bound, gdecl, nldecl, order);
}
void Codegen::collect_bound(Node *n, std::set<Str *> &bound, std::set<Str *> &gdecl, std::set<Str *> &nldecl,
                            std::vector<Str *> &order) {
    if (!n || err.msg.size())
        return;
    GenGuard gg(bound_depth, &err, n->line);
    if (!gg.ok)
        return;
    auto bind_name = [&](Node *t) { bind_name_into(t, bound, order); };
    switch (n->kind) {
    case NK_Block:
        for (Node *s : n->kids)
            collect_bound(s, bound, gdecl, nldecl, order);
        return;
    case NK_Assign:
        for (Node *t : n->kids) {
            bind_name(t);
            collect_bound(t, bound, gdecl, nldecl, order); // 目标下标/属性表达式内的海象（审计-11 L5）
        }
        collect_bound(n->a, bound, gdecl, nldecl, order);
        return;
    case NK_Ann:                // x: T [= v]（PEP 526）：单名目标在作用域内绑定局部变量；未求值注解表达式不下钻
        if (!n->kids.empty()) { // 属性/下标注解目标：不绑定名，仅下钻目标/右值表达式
            collect_bound(n->kids[0], bound, gdecl, nldecl, order);
            collect_bound(n->b, bound, gdecl, nldecl, order);
            return;
        }
        if (n->str && !bound.count(n->str)) {
            bound.insert(n->str);
            order.push_back(n->str);
        }
        collect_bound(n->b, bound, gdecl, nldecl, order);
        return;
    case NK_TypeAlias: // type X = 值（PEP 695）：绑定别名名；右值在惰性 thunk 作用域内求值
        if (!bound.count(n->str)) {
            bound.insert(n->str);
            order.push_back(n->str);
        }
        return;
    case NK_AugAssign:
        bind_name(n->a);
        collect_bound(n->a, bound, gdecl, nldecl, order); // 目标下标内的海象（审计-11 L5）
        collect_bound(n->b, bound, gdecl, nldecl, order);
        return;
    case NK_ExprStmt:
    case NK_Return:
    case NK_Assert:
    case NK_Raise:
        collect_bound(n->a, bound, gdecl, nldecl, order);
        collect_bound(n->b, bound, gdecl, nldecl, order);
        return;
    case NK_Walrus:
        bind_name(n->a);
        collect_bound(n->b, bound, gdecl, nldecl, order);
        return;
    case NK_If: {
        // elif 链迭代展开：避免长 elif 链递归爆 C 栈
        for (Node *cur = n; cur;) {
            if (cur->kind == NK_If) {
                collect_bound(cur->a, bound, gdecl, nldecl, order);
                for (Node *s : cur->kids)
                    collect_bound(s, bound, gdecl, nldecl, order);
                cur = cur->c;
            } else {
                collect_bound(cur, bound, gdecl, nldecl, order);
                break;
            }
        }
        return;
    }
    case NK_While:
        collect_bound(n->a, bound, gdecl, nldecl, order);
        for (Node *s : n->kids)
            collect_bound(s, bound, gdecl, nldecl, order);
        collect_bound(n->c, bound, gdecl, nldecl, order);
        return;
    case NK_For:
        bind_name(n->a);
        collect_bound(n->a, bound, gdecl, nldecl, order); // 目标下标/属性内海象（M7）
        collect_bound(n->b, bound, gdecl, nldecl, order);
        for (Node *s : n->kids)
            collect_bound(s, bound, gdecl, nldecl, order);
        collect_bound(n->c, bound, gdecl, nldecl, order);
        return;
    case NK_Def:
        if (n->str && !bound.count(n->str)) {
            bound.insert(n->str);
            order.push_back(n->str);
        }
        collect_dflt_bound(n, bound, gdecl, nldecl, order); // 默认值在本层求值：其中的海象目标绑到本层
        return;                                             // 函数体/注解是嵌套作用域，不进入
    case NK_Class:
        if (!bound.count(n->str)) {
            bound.insert(n->str);
            order.push_back(n->str);
        }
        for (Node *k : n->kids)
            collect_bound(k, bound, gdecl, nldecl, order); // 基类/关键字实参（M7）
        return;                                            // 类体是独立作用域，不遍历 n->c
    case NK_Global:
        for (Node *s : n->kids)
            gdecl.insert(s->str);
        return;
    case NK_Nonlocal:
        for (Node *s : n->kids)
            nldecl.insert(s->str);
        return;
    case NK_Import:
        for (Node *im : n->kids) {
            Str *bindto = !im->names.empty() ? im->names[0] : im->str;
            if (im->names.empty()) { // import a.b → 绑定顶层包 a（与 stmt 生成一致）
                uint32_t dl = 0;
                while (dl < im->str->len && im->str->data[dl] != '.')
                    dl++;
                if (dl < im->str->len)
                    bindto = pyl_str_new(vm, im->str->data, dl, true);
            }
            if (!bound.count(bindto)) {
                bound.insert(bindto);
                order.push_back(bindto);
            }
        }
        return;
    case NK_ImportFrom:
        if (n->star)
            return;
        for (size_t i = 0; i + 1 < n->names.size(); i += 2) {
            Str *bindto = n->names[i + 1] ? n->names[i + 1] : n->names[i];
            if (!bound.count(bindto)) {
                bound.insert(bindto);
                order.push_back(bindto);
            }
        }
        return;
    case NK_With:
        for (Node *it : n->kids) {
            collect_bound(it->a, bound, gdecl, nldecl, order);
            if (it->str && !bound.count(it->str)) {
                bound.insert(it->str);
                order.push_back(it->str);
            }
        }
        if (n->c)
            collect_bound(n->c, bound, gdecl, nldecl, order);
        return;
    case NK_Try:
        for (Node *s : n->kids)
            collect_bound(s, bound, gdecl, nldecl, order);
        for (Node *h = n->a; h; h = h->d) {
            if (h->a)
                collect_bound(h->a, bound, gdecl, nldecl, order); // except 类型表达式内海象（M7）
            if (h->str && !bound.count(h->str)) {
                bound.insert(h->str);
                order.push_back(h->str);
            }
            for (Node *s : h->kids)
                collect_bound(s, bound, gdecl, nldecl, order);
        }
        if (n->c)
            collect_bound(n->c, bound, gdecl, nldecl, order);
        if (n->b)
            collect_bound(n->b, bound, gdecl, nldecl, order);
        return;
    case NK_Del:
        bind_name(n->a);
        collect_bound(n->a, bound, gdecl, nldecl, order); // del 目标下标内的海象（审计-11 L5）
        return;
    case NK_Match: // 主体是普通表达式；模式捕获名 + 守卫/体内赋值均入本函数绑定集
        collect_bound(n->a, bound, gdecl, nldecl, order);
        for (Node *cs : n->kids) {
            collect_pat_captures(cs->a, bound, order);
            if (cs->b)
                collect_bound(cs->b, bound, gdecl, nldecl, order);
            for (Node *s : cs->kids)
                collect_bound(s, bound, gdecl, nldecl, order);
        }
        return;
    default: {
        // 表达式节点：下钻找海象目标。
        for (Node *e = n; e;) {
            Node *next = e->a;
            switch (e->kind) {
            case NK_Lambda:
            case NK_Def:
                collect_dflt_bound(e, bound, gdecl, nldecl, order); // 默认值在本层求值：其内的海象目标绑到本层
                next = nullptr;                                     // 函数体是嵌套作用域：不下钻
                break;
            case NK_Class:
            case NK_ArgDef:
                next = nullptr; // 嵌套作用域：不下钻
                break;
            case NK_Comp:
                // 推导式自身是嵌套作用域（不收集 for 目标），但海象目标绑定到包含作用域
                collect_comp_walrus(e, bound, order);
                next = nullptr;
                break;
            case NK_Walrus:
                collect_bound(e, bound, gdecl, nldecl, order); // 走上面的专项分支：绑定目标名
                next = nullptr;
                break;
            case NK_FStr: // 子表达式是源码串：解析后按普通表达式下钻（其内的海象目标进本函数绑定集）
                for_each_fstr_sub(e, [&](Node *sub) { collect_bound(sub, bound, gdecl, nldecl, order); });
                next = nullptr;
                break;
            default:
                collect_bound(e->b, bound, gdecl, nldecl, order);
                collect_bound(e->c, bound, gdecl, nldecl, order);
                collect_bound(e->d, bound, gdecl, nldecl, order);
                for (Node *k : e->kids)
                    collect_bound(k, bound, gdecl, nldecl, order);
                break;
            }
            e = next;
        }
        return;
    }
    }
}
// 模式捕获名（_ 通配除外；与 gen_pattern 的 store_name 集合一致）
void Codegen::collect_pat_captures(Node *p, std::set<Str *> &bound, std::vector<Str *> &order) {
    if (!p)
        return;
    switch (p->kind) {
    case NK_Name:
        if (p->str && p->str->len == 1 && p->str->data[0] == '_')
            return; // 通配不绑定
        if (bound.count(p->str))
            return;
        bound.insert(p->str);
        order.push_back(p->str);
        return;
    case NK_PatOr:
    case NK_PatSeq:
        for (Node *k : p->kids)
            collect_pat_captures(k, bound, order);
        return;
    case NK_PatAs: // p as name：内层捕获 + as 名整体绑定
        collect_pat_captures(p->a, bound, order);
        if (!bound.count(p->str)) {
            bound.insert(p->str);
            order.push_back(p->str);
        }
        return;
    case NK_PatMap: {
        for (Node *k : p->kids)
            collect_pat_captures(k->b, bound, order);
        if (p->b && !(p->b->str->len == 1 && p->b->str->data[0] == '_') && !bound.count(p->b->str)) {
            bound.insert(p->b->str);
            order.push_back(p->b->str);
        }
        return;
    }
    case NK_ClassPat:
        for (Node *k : p->kids)
            collect_pat_captures(k, bound, order);
        return; // 类名表达式只读取不绑定
    default:
        return; // 字面量/值模式
    }
}

// ============ upvalue 捕获 ============
// fs = 捕获者。
int Codegen::capture_upval(FnState *fs, Str *name) {
    for (uint32_t i = 0; i < fs->upvals.size(); i++)
        if (fs->upvals[i].name == name)
            return (int)i;
    FnState *p = fs->prev;
    if (!p)
        return -1;
    // 类体父作用域的局部名默认不直接捕获（类体硬作用域边界：类体里的 lambda / 方法体看不到类体名——CPython 同，`f =
    // lambda: T` 调用时 NameError）。例外=注解 thunk：CPython 的类体 __annotate__ 能看到类体名字（`T = str; z: T` 得
    // str）
    if (!p->is_class_body || fs->ann_thunk) {
        LocalVar *lv = p->find_local(name);
        if (lv) {
            lv->captured = true;
            fs->upvals.push_back({name, 1, lv->reg});
            return (int)fs->upvals.size() - 1;
        }
    }
    int ui = capture_upval(p, name); // 父级（含类体透传）以捕获者身份暴露 name
    if (ui < 0)
        return -1;
    fs->upvals.push_back({name, 0, (uint8_t)(ui + 1)});
    return (int)fs->upvals.size() - 1;
}

Codegen::Res Codegen::resolve(FnState *fs, Str *name, bool writing) {
    if (fs->global_decl.count(name))
        return {Res::GLOBAL, 0};
    LocalVar *lv = fs->find_local(name);
    if (lv) {
        if (!fs->is_class_body || writing || fs->class_assigned.count(name))
            return {Res::LOCAL, lv->reg};
        // 类体 LOAD_NAME：尚未赋值的类局部名先查外层闭包/全局/内建（CPython LOAD_NAME/LOAD_CLASSDEREF）
        if (fs->prev) {
            int ui = capture_upval(fs, name);
            if (ui >= 0)
                return {Res::UPVAL, ui};
        }
        return {Res::GLOBAL, 0};
    }
    if (fs->prev) {
        int ui = capture_upval(fs, name);
        if (ui >= 0)
            return {Res::UPVAL, ui};
    }
    if (fs->nonlocal_decl.count(name))
        *fs->err = {fs->cur_line, "no binding found for nonlocal declaration"};
    return {Res::GLOBAL, 0};
}

// ============ 表达式 ============
int Codegen::exp(FnState *fs, Node *e) {
    if (!e) {
        *fs->err = {fs->cur_line, "internal: null expr"};
        return 0;
    }
    GenGuard gg(exp_depth, fs->err, e->line); // 左倾表达式树按树深递归——护栏见 GenGuard
    if (!gg.ok)
        return 0;
    fs->cur_line = e->line;
    fs->cur_col = e->col;
    switch (e->kind) {
    case NK_Num: {
        int dst = fs->reg();
        if (e->op == 2) {
            BigInt *b = bi_from_base(vm, (int)e->ival, e->str->data, e->str->len);
            fs->emit(mk_iABx(OP_LOADK, dst, fs->kconst(bi_canonical(vm, b))));
            return dst;
        }
        if (e->op == 0) {
            if (e->ival >= -65535 && e->ival <= 65535)
                fs->emit(mk_iAsBx(OP_LOADI, dst, (int32_t)e->ival));
            else
                fs->emit(mk_iABx(OP_LOADK, dst, fs->kint(e->ival)));
        } else {
            fs->emit(mk_iABx(OP_LOADK, dst, fs->kconst(v_dblv(e->dval))));
        }
        return dst;
    }
    case NK_Str: {
        int dst = fs->reg();
        fs->emit(mk_iABx(OP_LOADK, dst, fs->kstr(e->str)));
        return dst;
    }
    case NK_Bytes: {
        int dst = fs->reg();
        Value bv = v_ptrv(pyl_new_bytes(vm, e->str->data, e->str->len));
        if (vm.compile_roots_n < 256)
            vm.compile_roots[vm.compile_roots_n++] = bv;
        fs->emit(mk_iABx(OP_LOADK, dst, fs->kconst(bv)));
        return dst;
    }
    case NK_True: {
        int d = fs->reg();
        fs->emit(mk_iABC(OP_LOADTRUE, d, 0, 0));
        return d;
    }
    case NK_False: {
        int d = fs->reg();
        fs->emit(mk_iABCk(OP_LOADTRUE, d, 0, 0, 1));
        return d;
    }
    case NK_None: {
        int d = fs->reg();
        fs->emit(mk_iABC(OP_LOADNIL, d, 0, 0));
        return d;
    }
    case NK_Ellipsis: { // `...` 字面量走内部 builtin 槽，不被同名全局 Ellipsis 遮蔽
        int d = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, d, fs->kstr(fs->intern_c("<ellipsis>"))));
        return d;
    }
    case NK_Name: {
        Res r = resolve(fs, e->str);
        int dst = fs->reg();
        switch (r.k) {
        case Res::LOCAL:
            fs->emit(mk_iABC(OP_MOVE, dst, r.idx, 0));
            break;
        case Res::UPVAL:
            fs->emit(mk_iABC(OP_GETUPVAL, dst, r.idx + 1, 0));
            break;
        case Res::GLOBAL:
            fs->emit(mk_iABx(OP_GETGLOBAL, dst, fs->kstr(e->str)));
            break;
        }
        return dst;
    }
    case NK_BinOp: {
        if (e->op == P_AT) {
            *fs->err = {e->line, "'@' operator is not supported"};
            return 0;
        }
        if (e->op == P_QQ) { // a ?? b：仅 None 取 b（0/''/[]/False 原样保留）
            int t = exp(fs, e->a);
            if (err.msg.size())
                return 0;
            int isn = fs->reg();
            fs->emit(mk_iABC(OP_ISNONE, isn, t, 0));
            int dst = fs->reg();
            uint32_t jb = fs->emit(mk_iAsBx(OP_JMPT, isn, 0));
            fs->emit(mk_iABC(OP_MOVE, dst, t, 0));
            uint32_t jend = fs->emit(mk_iJ(OP_JMP, 0));
            fs->set_sbx(jb, OP_JMPT, isn, (int32_t)(fs->here() - jb - 1));
            exp_to(fs, e->b, dst);
            if (err.msg.size())
                return 0;
            fs->code[jend] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jend - 1));
            fs->nregs = dst + 1;
            return dst;
        }
        if (e->op == P_PIPE) { // a |> f(args) ⟺ f(a, args...)：管道值为首个位置实参
            Node *right = e->b;
            Node *callee_ast = right;
            bool is_call = right->kind == NK_Call;
            if (is_call) {
                callee_ast = right->a;
                if (callee_ast->kind == NK_OptAttr || callee_ast->kind == NK_OptCall) {
                    *fs->err = {e->line, "pipeline into optional call is not supported (use parentheses)"};
                    return 0;
                }
            }
            bool has_star = false, has_dstar = false;
            if (is_call)
                for (Node *a : right->kids) {
                    if (a->unpack)
                        has_star = true;
                    if (a->dstar)
                        has_dstar = true;
                }
            bool has_kw = is_call && !right->names.empty();
            int piped = exp(fs, e->a); // 管道值先求值（F# 惯例；先于被调表达式）
            if (err.msg.size())
                return 0;
            if (!is_call) { // x |> f：f(x)
                int callee = exp(fs, callee_ast);
                if (err.msg.size())
                    return 0;
                if (!fs->reserve_span(callee, 2, e->line))
                    return 0;
                fs->emit(mk_iABC(OP_MOVE, callee + 1, piped, 0));
                fs->emit(mk_iABC(OP_CALL, callee, 2, 0));
                fs->nregs = callee + 1;
                return callee;
            }
            int callee = exp(fs, callee_ast);
            if (err.msg.size())
                return 0;
            // 寄存器上界按当前基址校验：实参 i 写 callee+2+i，而 exp_to 求值先占其上方一个临时槽
            // （末个即 callee+k+2），须 ≤ 249——多放行一个值就会在边界报 too many registers 而非回退慢路径
            if (!has_kw && !has_star && !has_dstar && callee + 2 + (int)right->kids.size() <= 249) {
                // 快路径：管道值 + 附加实参直写 callee+1..
                fs->emit(mk_iABC(OP_MOVE, callee + 1, piped, 0));
                for (size_t i = 0; i < right->kids.size(); i++) {
                    fs->nregs = callee + 3 + (int)i;
                    exp_to(fs, right->kids[i], callee + 2 + (int)i);
                    if (err.msg.size())
                        return 0;
                }
                fs->nregs = callee + 2 + (int)right->kids.size();
                fs->emit(mk_iABC(OP_CALL, callee, (int)right->kids.size() + 2, 0));
                fs->nregs = callee + 1;
                return callee;
            }
            // 慢路径：List 首元素 = 管道值；其余经 gen_args_slow 装载（关键字 / * / ** 同普通调用）
            int lreg = fs->reg();
            if (err.msg.size())
                return 0;
            fs->emit(mk_iABC(OP_NEWLIST, lreg, 0, 0));
            fs->emit(mk_iABC(OP_LIST_APPEND, lreg, piped, 0));
            int c_op = gen_args_slow(fs, right, lreg);
            if (err.msg.size())
                return 0;
            fs->emit(mk_iABC(OP_CALL_LIST, callee, lreg, c_op));
            fs->nregs = callee + 1;
            return callee;
        }
        {
            Value fv;
            if (fold_const(e, &fv))
                return emit_const_value(fs, fv);
        }
        {
            if ((e->op == P_PLUS || e->op == P_MINUS || e->op == P_STAR) && e->b && e->b->kind == NK_Num &&
                e->b->op == 0 && e->b->ival >= -65535 && e->b->ival <= 65535) {
                int a = exp(fs, e->a);
                if (err.msg.size())
                    return 0;
                Op io = e->op == P_PLUS ? OP_ADDI : e->op == P_MINUS ? OP_SUBI : OP_MULI;
                fs->emit(mk_iAsBx(io, a, (int32_t)e->b->ival));
                fs->nregs = a + 1;
                return a;
            }
        }
        // N 元拼接：只沿左脊展平 ((a+b)+c) → [a,b,c]，一次分配结果串、省掉中途串。
        // 右嵌套 a+(b+c) 不展平（回退/异常语义随结合方向变化）。≥3 个操作数才有收益。
        if (e->op == P_PLUS && fs->nregs < 250) {
            std::vector<Node *> rev;
            Node *cur = e;
            while (cur->kind == NK_BinOp && cur->op == P_PLUS && cur->a && cur->b) {
                rev.push_back(cur->b);
                cur = cur->a;
            }
            rev.push_back(cur);
            int n = (int)rev.size();
            // 段 [base, base+n) 之外必须至少留 1 个临时槽：否则 nregs == 250 时首操作数的
            // 常量/子表达式求值直接报 too many registers（应回退普通二元路径）。
            if (n >= 3 && n <= 32 && fs->nregs + n < 250) {
                int base = fs->reg();
                fs->nregs = base + n; // 预留 [base, base+n)：exp_to 的求值临时从段上方分配
                for (int i = 0; i < n; i++) {
                    exp_to(fs, rev[(size_t)(n - 1 - i)], base + i);
                    if (err.msg.size())
                        return 0;
                    fs->nregs = base + n; // 复位：上一操作数的临时槽已死，不随操作数个数单调泄漏
                }
                fs->emit(mk_iABCk(OP_CONCAT, base, base, base + n - 1)); // k=1：+ 链语义
                fs->nregs = base + 1;
                return base;
            }
        }
        int a = exp(fs, e->a);
        if (err.msg.size())
            return 0;
        int b = exp(fs, e->b);
        if (err.msg.size())
            return 0;
        Op bop = pop_to_op(e->op);
        if (bop == OP_COUNT) {
            *fs->err = {e->line, "internal: unsupported binary operator"};
            return 0;
        }
        fs->emit(mk_iABC(bop, a, a, b));
        fs->nregs = b + 1;
        return a;
    }
    case NK_UnaryOp: {
        {
            Value fv;
            if (fold_const(e, &fv))
                return emit_const_value(fs, fv);
        }
        int a = exp(fs, e->a);
        if (err.msg.size())
            return 0;
        if (e->op == P_PLUS) { // 一元正号：OP_NEG k=1（不能恒等折叠：+True→1、+str→TypeError、__pos__）
            fs->emit(mk_iABCk(OP_NEG, a, a, 0, 1));
            return a;
        }
        Op op = e->op == P_MINUS ? OP_NEG : e->op == P_BNOT ? OP_BNOT : OP_NOT;
        fs->emit(mk_iABC(op, a, a, 0));
        return a;
    }
    case NK_BoolOp: {
        int r = exp(fs, e->a);
        if (err.msg.size())
            return 0;
        int save = fs->nregs;
        if (e->op == KW_AND) {
            uint32_t j = fs->emit(mk_iAsBx(OP_JMPF, r, 0));
            exp_to(fs, e->b, r);
            if (err.msg.size())
                return 0;
            fs->set_sbx(j, OP_JMPF, r, (int32_t)(fs->here() - j - 1));
        } else {
            uint32_t j = fs->emit(mk_iAsBx(OP_JMPT, r, 0));
            exp_to(fs, e->b, r);
            if (err.msg.size())
                return 0;
            fs->set_sbx(j, OP_JMPT, r, (int32_t)(fs->here() - j - 1));
        }
        fs->nregs = save > r + 1 ? save : r + 1;
        return r;
    }
    case NK_Compare: {
        {
            Value fv;
            if (fold_const(e, &fv))
                return emit_const_value(fs, fv);
        }
        int left = exp(fs, e->a);
        if (err.msg.size())
            return 0;
        if (e->ops.size() == 1) {
            int dst = fs->reg();
            int right = exp(fs, e->kids[0]);
            if (err.msg.size())
                return 0;
            emit_cmp(fs, e->ops[0], dst, left, right);
            fs->nregs = dst + 1;
            return dst;
        }
        int dst = fs->reg();
        std::vector<uint32_t> false_js;
        for (size_t i = 0; i < e->ops.size(); i++) {
            int right = exp(fs, e->kids[i]);
            if (err.msg.size())
                return 0;
            int t = fs->reg();
            emit_cmp(fs, e->ops[i], t, left, right);
            if (i + 1 < e->ops.size()) {
                false_js.push_back(fs->emit(mk_iAsBx(OP_JMPF, t, 0)));
                left = right;
                fs->nregs = t + 1;
            } else {
                fs->emit(mk_iABC(OP_MOVE, dst, t, 0));
                uint32_t j2 = fs->emit(mk_iJ(OP_JMP, 0));
                for (uint32_t fj : false_js) // 只改偏移，保留原条件寄存器
                    fs->set_sbx(fj, OP_JMPF, i_a(fs->code[fj]), (int32_t)(fs->here() - fj - 1));
                fs->emit(mk_iABCk(OP_LOADTRUE, dst, 0, 0, 1));
                fs->code[j2] = mk_iJ(OP_JMP, (int32_t)(fs->here() - j2 - 1));
            }
        }
        fs->nregs = dst + 1;
        return dst;
    }
    case NK_Call:
        return gen_call(fs, e);
    case NK_Attribute: {
        int obj = exp(fs, e->a);
        if (err.msg.size())
            return 0;
        fs->kname_op(OP_GETFIELD, obj, obj, e->str);
        return obj;
    }
    case NK_OptAttr: { // a?.b：a 为 None → None；op=1（a??.b）→ 缺属性亦 None
        int obj = exp(fs, e->a);
        if (err.msg.size())
            return 0;
        if (e->op == 1) { // 全吞：单指令（None 接收者/缺失归一为 None）
            int dst = fs->reg();
            fs->kname_op(OP_TRYGETFIELD, dst, obj, e->str);
            fs->nregs = dst + 1;
            return dst;
        }
        int dst = fs->reg();
        int isn = fs->reg();
        fs->emit(mk_iABC(OP_ISNONE, isn, obj, 0));
        uint32_t jget = fs->emit(mk_iAsBx(OP_JMPF, isn, 0));
        fs->emit(mk_iABC(OP_LOADNIL, dst, 0, 0));
        uint32_t jend = fs->emit(mk_iJ(OP_JMP, 0));
        fs->set_sbx(jget, OP_JMPF, isn, (int32_t)(fs->here() - jget - 1));
        fs->kname_op(OP_GETFIELD, dst, obj, e->str);
        fs->code[jend] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jend - 1));
        fs->nregs = dst + 1;
        return dst;
    }
    case NK_OptCall: { // f?.(args)：f 为 None → None 且实参不求值（仅位置实参）
        int callee = exp(fs, e->a);
        if (err.msg.size())
            return 0;
        // 实参直写 callee+1.. 须含基址校验绝对寄存器顶（iABC 8 位字段 + 250 帧上限）；
        // 末个实参的求值临时槽 = callee+k+1，须 ≤ 249
        if (callee + 1 + (int)e->kids.size() > 249) {
            *fs->err = {e->line, "too many arguments"};
            return 0;
        }
        int isn = fs->reg();
        fs->emit(mk_iABC(OP_ISNONE, isn, callee, 0));
        uint32_t jcall = fs->emit(mk_iAsBx(OP_JMPF, isn, 0));
        fs->emit(mk_iABC(OP_LOADNIL, callee, 0, 0));
        uint32_t jend = fs->emit(mk_iJ(OP_JMP, 0));
        fs->set_sbx(jcall, OP_JMPF, isn, (int32_t)(fs->here() - jcall - 1));
        for (size_t i = 0; i < e->kids.size(); i++) {
            fs->nregs = callee + 2 + (int)i;
            exp_to(fs, e->kids[i], callee + 1 + (int)i);
            if (err.msg.size())
                return 0;
        }
        fs->nregs = callee + 1 + (int)e->kids.size();
        fs->emit(mk_iABC(OP_CALL, callee, (int)e->kids.size() + 1, 0));
        fs->code[jend] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jend - 1));
        fs->nregs = callee + 1;
        return callee;
    }
    case NK_OptSub: { // a?.[i]；op=1（a??.[i]）→ 缺键/越界亦 None
        if (e->b->kind == NK_Slice) {
            *fs->err = {e->line, "optional slice is not supported"};
            return 0;
        }
        int obj = exp(fs, e->a);
        if (err.msg.size())
            return 0;
        int key = exp(fs, e->b);
        if (err.msg.size())
            return 0;
        int dst = fs->reg();
        if (e->op == 1) { // 全吞：单指令
            fs->emit(mk_iABCk(OP_TRYGETFIELD, dst, obj, key, 1));
            fs->nregs = dst + 1;
            return dst;
        }
        int isn = fs->reg();
        fs->emit(mk_iABC(OP_ISNONE, isn, obj, 0));
        uint32_t jget = fs->emit(mk_iAsBx(OP_JMPF, isn, 0));
        fs->emit(mk_iABC(OP_LOADNIL, dst, 0, 0));
        uint32_t jend = fs->emit(mk_iJ(OP_JMP, 0));
        fs->set_sbx(jget, OP_JMPF, isn, (int32_t)(fs->here() - jget - 1));
        fs->emit(mk_iABC(OP_GETTABLE, dst, obj, key));
        fs->code[jend] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jend - 1));
        fs->nregs = dst + 1;
        return dst;
    }
    case NK_Subscript: {
        if (e->b->kind == NK_Slice)
            return gen_slice_sub(fs, e);
        int obj = exp(fs, e->a);
        if (err.msg.size())
            return 0;
        int key = exp(fs, e->b);
        if (err.msg.size())
            return 0;
        fs->emit(mk_iABC(OP_GETTABLE, obj, obj, key));
        fs->nregs = obj + 1;
        return obj;
    }
    case NK_ListE: {
        int dst = fs->reg();
        return emit_seq(fs, e, dst, false);
    }
    case NK_TupleE: {
        int dst = fs->reg();
        return emit_seq(fs, e, dst, true);
    }
    case NK_DictE: {
        int dst = fs->reg();
        if (err.msg.size())
            return 0;
        if (e->kids.size() > 127) {
            *fs->err = {e->line, "dict literal too long"};
            return 0;
        }
        // dst+1/dst+2 直写：reg() 在 nregs==249 时仍返回 249，直接 +2 会越 250 上限
        // （空字面量只用 dst，不放这条限制）
        if (!e->kids.empty() && dst + 3 > 250) {
            *fs->err = {e->line, "dict literal too long"};
            return 0;
        }
        // C=非星号对子数：VM 一次性预置 entries/index，避免逐条插入触发 log N 次 rehash
        uint32_t plain = 0;
        for (Node *pr : e->kids)
            if (!pr->star)
                plain++;
        fs->emit(mk_iABC(OP_NEWDICT, dst, 0, (int)plain));
        for (Node *pr : e->kids) {
            if (pr->star) {
                int f = fs->reg();
                if (err.msg.size())
                    return 0;
                if (f + 3 > 250) {
                    *fs->err = {e->line, "dict literal too long"};
                    return 0;
                }
                fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__merge"))));
                fs->emit(mk_iABC(OP_MOVE, f + 1, dst, 0));
                fs->nregs = f + 3; // exp_to 前抬高（同 gen_call 快路径纪律）
                exp_to(fs, pr->a, f + 2);
                if (err.msg.size())
                    return 0;
                fs->emit(mk_iABC(OP_CALL, f, 3, 0));
                fs->nregs = f;
                continue;
            }
            exp_to(fs, pr->a, dst + 1);
            if (err.msg.size())
                return 0;
            exp_to(fs, pr->b, dst + 2);
            if (err.msg.size())
                return 0;
            fs->emit(mk_iABC(OP_DICT_INSERT, dst, dst + 1, dst + 2));
            fs->nregs = dst + 3;
        }
        return dst;
    }
    case NK_SetE: {
        int dst = fs->reg();
        if (err.msg.size())
            return 0;
        // dst+1 直写：reg() 在 nregs==249 时仍返回 249，+1 即越 250 上限（空字面量只用 dst）
        if (!e->kids.empty() && dst + 2 > 250) {
            *fs->err = {e->line, "set literal too long"};
            return 0;
        }
        bool has_star = false;
        for (Node *el : e->kids)
            if (el->unpack) {
                has_star = true;
                break;
            }
        if (has_star) {
            if (e->kids.size() > 250) {
                *fs->err = {e->line, "set literal too long"};
                return 0;
            }
            int save = fs->nregs;
            fs->emit(mk_iABC(OP_NEWLIST, dst, 0, 0));
            for (Node *k : e->kids) {
                if (k->unpack) {
                    int f = fs->reg();
                    if (err.msg.size())
                        return 0;
                    if (f + 3 > 250) {
                        *fs->err = {e->line, "set literal too long"};
                        return 0;
                    }
                    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__extend"))));
                    fs->emit(mk_iABC(OP_MOVE, f + 1, dst, 0));
                    fs->nregs = f + 3; // exp_to 前抬高（同 gen_call 快路径纪律）
                    exp_to(fs, k, f + 2);
                    if (err.msg.size())
                        return 0;
                    fs->emit(mk_iABC(OP_CALL, f, 3, 0));
                    fs->nregs = f;
                } else {
                    fs->nregs = dst + 2;
                    exp_to(fs, k, dst + 1);
                    if (err.msg.size())
                        return 0;
                    fs->emit(mk_iABC(OP_LIST_APPEND, dst, dst + 1, 0));
                    fs->nregs = dst + 2;
                }
            }
            int f = fs->reg();
            if (!fs->reserve_span(f, 2, e->line))
                return 0;
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("set"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, dst, 0));
            fs->emit(mk_iABC(OP_CALL, f, 2, 0));
            fs->emit(mk_iABC(OP_MOVE, dst, f, 0));
            fs->nregs = save > dst + 1 ? save : dst + 1;
            return dst;
        }
        if (e->kids.size() > 250) {
            *fs->err = {e->line, "set literal too long"};
            return 0;
        }
        fs->emit(mk_misc(MISC_NEWSET, dst, (int)e->kids.size()));
        for (Node *el : e->kids) {
            exp_to(fs, el, dst + 1);
            if (err.msg.size())
                return 0;
            fs->emit(mk_misc(MISC_SET_INSERT, dst, dst + 1));
            fs->nregs = dst + 2;
        }
        return dst;
    }
    case NK_Lambda:
    case NK_Def:
        return gen_def(fs, e, false);
    case NK_Class:
        return gen_class(fs, e, false);
    case NK_IfExp: {
        int c = exp(fs, e->a);
        if (err.msg.size())
            return 0;
        int dst = fs->reg();
        uint32_t jf = fs->emit(mk_iAsBx(OP_JMPF, c, 0));
        exp_to(fs, e->b, dst);
        if (err.msg.size())
            return 0;
        uint32_t jend = fs->emit(mk_iJ(OP_JMP, 0));
        fs->set_sbx(jf, OP_JMPF, c, (int32_t)(fs->here() - jf - 1));
        exp_to(fs, e->c, dst);
        if (err.msg.size())
            return 0;
        fs->code[jend] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jend - 1));
        return dst;
    }
    case NK_Yield: {
        fs->flags |= PF_GENERATOR;
        if (e->op == 2) {
            int dst = fs->reg();
            int src = exp(fs, e->a);
            if (err.msg.size())
                return 0;
            return gen_await_to(fs, dst, src);
        }

        if (e->op == 1) { // yield from X：与 await 同一委托序列
            int dst = fs->reg();
            int src = exp(fs, e->a);
            if (err.msg.size())
                return 0;
            return gen_yf_seq(fs, dst, src, "__yf_iter");
        }
        int dst = fs->reg();
        if (e->a) {
            exp_to(fs, e->a, dst);
            if (err.msg.size())
                return 0;
        } else {
            fs->emit(mk_iABC(OP_LOADNIL, dst, 0, 0));
        }
        if (fs->async_gen) {
            // 路线 A：异步生成器用户 yield 打 __agv__ 标记；泵协程剥壳/转发 await 挂起
            int f = fs->reg();
            fs->nregs = f + 2;
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__agv__"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, dst, 0));
            fs->emit(mk_iABC(OP_CALL, f, 2, 0));
            fs->emit(mk_misc(MISC_YIELD, f));
            fs->emit(mk_misc(MISC_RESUMEVAL, dst));
            fs->nregs = f + 1;
            return dst;
        }
        fs->emit(mk_misc(MISC_YIELD, dst));
        fs->emit(mk_misc(MISC_RESUMEVAL, dst));
        return dst;
    }
    case NK_Comp:
        return gen_compr(fs, e);
    case NK_FStr:
        return gen_fstr(fs, e);
    case NK_Walrus: {
        int v = exp(fs, e->b);
        if (err.msg.size())
            return 0;
        store_name(fs, e->a, v);
        return v;
    }
    default:
        *fs->err = {e->line, "internal: bad expr node"};
        return 0;
    }
}

void Codegen::exp_to(FnState *fs, Node *e, int want) {
    int r = exp(fs, e);
    if (err.msg.size())
        return;
    if (r != want)
        fs->emit(mk_iABC(OP_MOVE, want, r, 0));
    if (fs->nregs <= want)
        fs->nregs = want + 1;
}

// ---- 常量折叠 ----
// 纯字面量子集求值：两侧均折得值 → pyl_arith/pyl_cmp 一次算出入常量池。
bool Codegen::fold_const(const Node *n, Value *out, int depth) {
    // 深度护栏：64 层外的子树不折（正常表达式常量远浅于此）
    if (depth > 64)
        return false;
    switch (n->kind) {
    case NK_Num:
        // op==2 是大整数字面量（str=数字串 ival=进制，非 double！）——不折（走原常量路径）。
        if (n->op == 2)
            return false;
        if (n->op != 0) {
            *out = v_dblv(n->dval);
            return true;
        }
        *out = i_fits48(n->ival) ? v_int48(n->ival) : pyl_int(vm, n->ival);
        return true;
    case NK_Str:
        *out = v_ptrv(n->str);
        return true;
    case NK_True:
        *out = VAL_TRUE;
        return true;
    case NK_False:
        *out = VAL_FALSE;
        return true;
    case NK_None:
        *out = VAL_NONE;
        return true;
    case NK_Bytes:
        if (vm.compile_roots_n >= 200)
            return false;
        *out = v_ptrv(pyl_new_bytes(vm, n->str->data, n->str->len));
        vm.compile_roots[vm.compile_roots_n++] = *out;
        return true;
    case NK_UnaryOp: {
        Value v;
        if (n->op == P_PLUS) { // +True→int(1)；数值保原值；str/bytes 不折（运行期 TypeError）
            if (!fold_const(n->a, &v, depth + 1))
                return false;
            if (v_is_bool(v)) {
                *out = pyl_int(vm, v == VAL_TRUE ? 1 : 0);
                return true;
            }
            if (v_is_int(v) || v_is_double(v)) {
                *out = v;
                return true;
            }
            return false;
        }
        if (n->op != P_MINUS && n->op != P_BNOT)
            return false; // not 字面量折叠留给比较链
        if (!fold_const(n->a, &v, depth + 1))
            return false;
        if (v_is_double(v)) {
            if (n->op != P_MINUS)
                return false;
            *out = v_dblv(-v_dbl(v));
            return true;
        }
        if (!v_is_int(v))
            return false;
        int64_t x = v_int(v);
        if (n->op == P_MINUS) {
            if (x == INT64_MIN)
                return false;       // -(-2^63) 升 bigint：留运行时
            *out = pyl_int(vm, -x); // int48 域外自动装箱 Int64（恒定值，池支持）
            return true;
        }
        if (x < -(1ll << 31) || x > (1ll << 31) - 1)
            return false; // ~域
        *out = v_int48(~x);
        return true;
    }
    case NK_BinOp: {
        if (n->op == P_AT || n->op == P_QQ || n->op == P_PIPE)
            return false;
        Value a, b;
        if (!fold_const(n->a, &a, depth + 1) || !fold_const(n->b, &b, depth + 1))
            return false;
        Op op = pop_to_op(n->op);
        if (op == OP_COUNT)
            return false;
        bool ai = v_is_int(a), bi = v_is_int(b);
        bool ad = v_is_double(a), bd = v_is_double(b);
        bool as = v_is_ptr(a) && v_ptr(a)->tt == T_STR;
        bool bs = v_is_ptr(b) && v_ptr(b)->tt == T_STR;
        bool aby = v_is_ptr(a) && v_ptr(a)->tt == T_BYTES;
        bool bby = v_is_ptr(b) && v_ptr(b)->tt == T_BYTES;
        // 数值域（int/double 两两混合）：除族零守卫（int 0 与 double 0.0 都抛）。
        if ((op == OP_SHL || op == OP_SHR || op == OP_BAND || op == OP_BOR || op == OP_BXOR) && !(ai && bi))
            return false;
        if ((ai || ad) && (bi || bd)) {
            if ((op == OP_DIV || op == OP_IDIV || op == OP_MOD) && (bi && v_int(b) == 0) &&
                (bd ? v_dbl(b) == 0.0 : true))
                return false;
            if ((op == OP_DIV || op == OP_IDIV || op == OP_MOD) && bd && v_dbl(b) == 0.0)
                return false;
            if (op == OP_POW && ai && bi) {
                int64_t base = v_int(a), ex = v_int(b);
                if (base > (1ll << 32) || base < -(1ll << 32) || ex < 0 || ex > 64)
                    return false;
                unsigned __int128 mag = base < 0 ? (unsigned __int128)(-(base + 1)) + 1 : (unsigned __int128)base;
                if (mag > 1) {
                    unsigned bits = 0;
                    while (mag) {
                        bits++;
                        mag >>= 1;
                    }
                    if ((unsigned __int128)bits * (unsigned)ex > 128)
                        return false;
                }
            } else if (op == OP_POW && (ad || bd)) {
                // 0.0 ** 负数在运行期抛 ZeroDivisionError：编译期不得折叠（否则合法源码编译失败）
                double base = ai ? (double)v_int(a) : (ad ? v_dbl(a) : 0.0);
                bool bneg = bi ? v_int(b) < 0 : (bd && v_dbl(b) < 0.0);
                if (base == 0.0 && bneg)
                    return false;
                // 浮点幂：inf/nan 结果无妨（恒定值）；巨数照算——double 溢出自身=inf 不挂死
            }
            if ((op == OP_SHL || op == OP_SHR) && bi) {
                int64_t sh = v_int(b);
                if (sh < 0 || sh > 63)
                    return false;
            }
            if (op == OP_MUL && ai && bi) {
                int64_t x = v_int(a), y = v_int(b);
                unsigned __int128 ux = x < 0 ? (unsigned __int128)(-(x + 1)) + 1 : (unsigned __int128)x;
                unsigned __int128 uy = y < 0 ? (unsigned __int128)(-(y + 1)) + 1 : (unsigned __int128)y;
                if (x != 0 && y != 0 && ux * uy > (unsigned __int128)(1ull << 62))
                    return false;
            }
            *out = pyl_arith(vm, op, a, b);
            return true;
        }
        // 文本域：str+str / bytes+bytes 拼接；str*n / bytes*n（与 n*str / n*bytes）重复
        if (op == OP_ADD) {
            if ((as && bs) || (aby && bby)) {
                if ((uint64_t)((Str *)v_ptr(a))->len + (uint64_t)((Str *)v_ptr(b))->len > (1u << 20))
                    return false;
                *out = pyl_arith(vm, op, a, b);
                return true;
            }
            return false;
        }
        if (op == OP_MUL) {
            Value sv = VAL_NONE;
            int64_t cnt = 0;
            if ((as || aby) && bi) {
                sv = a;
                cnt = v_int(b);
            } else if ((bs || bby) && ai) {
                sv = b;
                cnt = v_int(a);
            }
            if (v_is_ptr(sv)) {
                uint64_t unit = ((Str *)v_ptr(sv))->len; // Bytes 同型布局（len 字段同偏移）
                if (cnt <= 0) {                          // cnt<=0 恒空串；按文本侧自身类型取同型空
                    *out = as || bs ? v_ptrv(pyl_str_new(vm, "", 0, false)) : v_ptrv(pyl_new_bytes(vm, "", 0));
                    return true;
                }
                if (cnt > 4096 || unit * (uint64_t)cnt > (1u << 20))
                    return false;
                *out = pyl_arith(vm, op, a, b);
                return true;
            }
        }
        return false;
    }
    case NK_Compare: {
        if (n->ops.size() != 1)
            return false; // 链式不折（中途求值语义）
        Value a, b;
        if (!fold_const(n->a, &a, depth + 1) || !fold_const(n->kids[0], &b, depth + 1))
            return false;
        auto numeric = [](Value v) { return v_is_int(v) || v_is_double(v); };
        bool ok = (numeric(a) && numeric(b)) ||
                  (v_is_ptr(a) && v_ptr(a)->tt == T_STR && v_is_ptr(b) && v_ptr(b)->tt == T_STR) ||
                  (v_is_ptr(a) && v_ptr(a)->tt == T_BYTES && v_is_ptr(b) && v_ptr(b)->tt == T_BYTES);
        if (!ok)
            return false;
        int c = pyl_cmp(vm, a, b, 0);
        if (c == 2)
            return false; // NaN 无序：留运行时
        bool r;
        switch (n->ops[0]) {
        case P_LT:
            r = c < 0;
            break;
        case P_LE:
            r = c <= 0;
            break;
        case P_GT:
            r = c > 0;
            break;
        case P_GE:
            r = c >= 0;
            break;
        case P_EQ:
            r = c == 0;
            break;
        case P_NE:
            r = c != 0;
            break;
        default:
            return false;
        }
        *out = r ? VAL_TRUE : VAL_FALSE;
        return true;
    }
    default:
        return false;
    }
}
// 折叠结果发射：bool/None 走专用指令免常量池；int 小值 LOADI；其余入池 LOADK
int Codegen::emit_const_value(FnState *fs, Value v) {
    int dst = fs->reg();
    if (v == VAL_TRUE) {
        fs->emit(mk_iABC(OP_LOADTRUE, dst, 0, 0));
        return dst;
    }
    if (v == VAL_FALSE) {
        fs->emit(mk_iABCk(OP_LOADTRUE, dst, 0, 0, 1));
        return dst;
    }
    if (v == VAL_NONE) {
        fs->emit(mk_iABC(OP_LOADNIL, dst, 0, 0));
        return dst;
    }
    if (v_is_int(v)) {
        int64_t i = v_int(v);
        if (i >= -65535 && i <= 65535) {
            fs->emit(mk_iAsBx(OP_LOADI, dst, (int32_t)i));
            return dst;
        }
        fs->emit(mk_iABx(OP_LOADK, dst, fs->kint(i)));
        return dst;
    }
    fs->emit(mk_iABx(OP_LOADK, dst, fs->kconst(v)));
    return dst;
}

Op Codegen::pop_to_op(int op) {
    switch (op) {
    case P_PLUS:
        return OP_ADD;
    case P_MINUS:
        return OP_SUB;
    case P_STAR:
        return OP_MUL;
    case P_SLASH:
        return OP_DIV;
    case P_DSLASH:
        return OP_IDIV;
    case P_MOD:
        return OP_MOD;
    case P_DSTAR:
        return OP_POW;
    case P_BAND:
        return OP_BAND;
    case P_BOR:
        return OP_BOR;
    case P_BXOR:
        return OP_BXOR;
    case P_SHL:
        return OP_SHL;
    case P_SHR:
        return OP_SHR;
    default:
        return OP_COUNT;
    }
}

// ---- 比较跳转融合 ----
// 仅语句级 if/while 的"比较直接喂 JMPF"形态
bool Codegen::try_fused_cmp_jmp(FnState *fs, Node *cond, uint32_t *jf_out, int *cond_reg) {
    if (!cond || cond->kind != NK_Compare || cond->ops.size() != 1)
        return false;
    int op = cond->ops[0];
    Op fo;
    switch (op) {
    case P_LT:
        fo = OP_FCMPLT;
        break;
    case P_LE:
        fo = OP_FCMPLE;
        break;
    case P_GT:
        fo = OP_FCMPGT;
        break;
    case P_GE:
        fo = OP_FCMPGE;
        break;
    case P_EQ:
        fo = OP_FCMPEQ;
        break;
    case P_NE:
        fo = OP_FCMPNE;
        break;
    default:
        return false;
    }
    int left = exp(fs, cond->a);
    if (err.msg.size())
        return false;
    int right = exp(fs, cond->kids[0]);
    if (err.msg.size())
        return false;
    int tmp = fs->reg(); // 慢路径 dst 临时（快路径不写）
    *cond_reg = tmp;
    fs->emit(mk_iABC(fo, left, right, tmp));
    // 占位：与 JMPF 同宽（iAsBx）
    *jf_out = fs->emit(mk_iAsBx(OP_JMPF, tmp, 0));
    return true;
}

void Codegen::emit_cmp(FnState *fs, int op, int dst, int a, int b) {
    Op o;
    bool negate = false;
    switch (op) {
    case P_LT:
        o = OP_ISLT;
        break;
    case P_GT:
        o = OP_ISGT;
        break;
    case P_LE:
        o = OP_ISLE;
        break;
    case P_GE:
        o = OP_ISGE;
        break;
    case P_EQ:
        o = OP_ISEQ;
        break;
    case P_NE:
        o = OP_ISNE;
        break;
    case 100:
        o = OP_IN;
        break; // in
    case 102:
        o = OP_IN;
        negate = true;
        break; // not in
    case 101:
        o = OP_ISID;
        break; // is
    case 103:
        o = OP_ISID;
        negate = true;
        break;
    default:
        o = OP_ISEQ;
        break;
    }
    fs->emit(mk_iABC(o, dst, a, b));
    if (negate)
        fs->emit(mk_iABC(OP_NOT, dst, dst, 0));
}

int Codegen::emit_seq(FnState *fs, Node *e, int dst, bool is_tuple) {
    // 元素直写 dst+1.. 含基址校验（原只查元素数，dst>0 时可越 250 帧上限）
    if (dst + 1 + (int)e->kids.size() > 250) {
        *fs->err = {e->line, "literal too long"};
        return 0;
    }
    bool has_star = false;
    for (Node *k : e->kids)
        if (k->unpack) {
            has_star = true;
            break;
        }
    if (!has_star) {
        int save = fs->nregs;
        for (size_t i = 0; i < e->kids.size(); i++) {
            exp_to(fs, e->kids[i], dst + 1 + (int)i);
            if (err.msg.size())
                return 0;
            fs->nregs = dst + 2 + (int)i;
        }
        fs->emit(is_tuple ? mk_iABC(OP_NEWTUPLE, dst, (int)e->kids.size(), 0)
                          : mk_iABC(OP_NEWLIST, dst, (int)e->kids.size(), 0));
        fs->nregs = save > dst + 1 ? save : dst + 1;
        return dst;
    }
    // 星号解包形态：NEWLIST(0) 增量装填（普通元素 LIST_APPEND，*expr 走 __extend 内建）
    int save = fs->nregs;
    fs->emit(mk_iABC(OP_NEWLIST, dst, 0, 0));
    for (Node *k : e->kids) {
        if (k->unpack) {
            int f = fs->reg();
            if (!fs->reserve_span(f, 3, k->line))
                return 0;
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__extend"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, dst, 0));
            exp_to(fs, k, f + 2);
            if (err.msg.size())
                return 0;
            fs->emit(mk_iABC(OP_CALL, f, 3, 0));
            fs->nregs = f;
        } else {
            if (!fs->reserve_span(dst, 2, k->line))
                return 0;
            exp_to(fs, k, dst + 1);
            if (err.msg.size())
                return 0;
            fs->emit(mk_iABC(OP_LIST_APPEND, dst, dst + 1, 0));
            fs->nregs = dst + 2;
        }
    }
    if (is_tuple) {
        int f = fs->reg();
        if (!fs->reserve_span(f, 2, e->line))
            return 0;
        fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("tuple"))));
        fs->emit(mk_iABC(OP_MOVE, f + 1, dst, 0));
        fs->emit(mk_iABC(OP_CALL, f, 2, 0));
        fs->emit(mk_iABC(OP_MOVE, dst, f, 0));
        fs->nregs = f + 2;
    }
    fs->nregs = save > dst + 1 ? save : dst + 1;
    return dst;
}

int Codegen::gen_slice_sub(FnState *fs, Node *e) {
    int obj = exp(fs, e->a);
    if (err.msg.size())
        return 0;
    Node *s = e->b;
    int dst = fs->reg(); // 连续 4 槽：dst=结果、dst+1..dst+3=start/stop/step
    if (err.msg.size())
        return 0;
    if (dst + 3 >= 250) {
        err = {fs->cur_line, "too many registers"};
        return 0;
    }
    for (int i = 0; i < 3; i++) {
        Node *part = i == 0 ? s->a : i == 1 ? s->b : s->c;
        if (part) {
            exp_to(fs, part, dst + 1 + i);
            if (err.msg.size())
                return 0;
        } else {
            fs->emit(mk_iABC(OP_LOADNIL, dst + 1 + i, 0, 0));
            fs->nregs = dst + 2 + i;
        }
    }
    fs->emit(mk_iABC(OP_SLICE_GET, dst, obj, 0));
    fs->nregs = dst + 1;
    return dst;
}

// 目标语境的 slice 构造（l[1:3] = x / del l[1:3]）：返回 slice 对象寄存器
int Codegen::gen_slice_value(FnState *fs, Node *s) {
    int f = fs->reg();
    if (!fs->reserve_span(f, 4, s->line))
        return 0;
    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("slice"))));
    int base = f + 1;
    for (int i = 0; i < 3; i++) {
        Node *part = i == 0 ? s->a : i == 1 ? s->b : s->c;
        if (part) {
            exp_to(fs, part, base + i);
            if (err.msg.size())
                return 0;
        } else {
            fs->emit(mk_iABC(OP_LOADNIL, base + i, 0, 0));
            fs->nregs = base + i + 1;
        }
    }
    fs->emit(mk_iABC(OP_CALL, f, 4, 0));
    return f;
}

// 慢路径实参装载：位置实参（含 * 展开）追加进 lreg 的 List，关键字实参与 ** 展开进 kreg 的 Dict。
int Codegen::gen_args_slow(FnState *fs, Node *args, int lreg) {
    int kreg = 0;
    bool kw_made = false;
    size_t ki = 0;
    for (size_t ai = 0; ai < args->kids.size(); ai++) {
        Node *a = args->kids[ai];
        // 星号展开独立标志；NK_Comp.star 是"生成器实参"标志（f(x for x in y)）
        if (a->unpack) {
            int r = exp(fs, a);
            if (err.msg.size())
                return 0;
            int f = fs->reg();
            if (!fs->reserve_span(f, 3, a->line))
                return 0;
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__extend"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, lreg, 0));
            fs->emit(mk_iABC(OP_MOVE, f + 2, r, 0));
            fs->emit(mk_iABC(OP_CALL, f, 3, 0));
            fs->nregs = f;
        } else if (a->dstar) {
            if (!kw_made) {
                kreg = fs->reg();
                fs->emit(mk_iABC(OP_NEWDICT, kreg, 0, 0));
                kw_made = true;
            }
            int r = exp(fs, a);
            if (err.msg.size())
                return 0;
            int f = fs->reg();
            if (!fs->reserve_span(f, 3, a->line))
                return 0;
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__merge"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, kreg, 0));
            fs->emit(mk_iABC(OP_MOVE, f + 2, r, 0));
            fs->emit(mk_iABC(OP_CALL, f, 3, 0));
            fs->nregs = f;
        } else if (a->kwarg) {
            if (!kw_made) {
                kreg = fs->reg();
                fs->emit(mk_iABC(OP_NEWDICT, kreg, 0, 0));
                kw_made = true;
            }
            // 键先就位并预留寄存器，再求值（防值覆盖键槽）
            if (!fs->reserve_span(kreg, 3, a->line))
                return 0;
            fs->emit(mk_iABx(OP_LOADK, kreg + 1, fs->kstr(args->names[ki])));
            fs->nregs = kreg + 2;
            int r = exp(fs, a);
            if (err.msg.size())
                return 0;
            fs->emit(mk_iABC(OP_MOVE, kreg + 2, r, 0));
            fs->emit(mk_iABC(OP_DICT_INSERT, kreg, kreg + 1, kreg + 2));
            fs->nregs = kreg + 1;
            ki++;
        } else {
            int r = exp(fs, a);
            if (err.msg.size())
                return 0;
            fs->emit(mk_iABC(OP_LIST_APPEND, lreg, r, 0));
            // 值已入列表即消费——仅高水位时回落复用临时槽（解锁 250+ 实参；常规调用保持原水位不动——存量 codegen
            // 对参数区上方的活跃寄存器有隐式依赖，无条件下沉在 threads+stress
            // 下致值损坏，见审核轮复盘）。P1：回落下限不得低于 kreg+1——kwargs 先行时 kreg
            // 就在lreg+1，深表达式推高水位后回落到 lreg+1，下一个位置实参的临时槽直写 kreg 覆写kwargs 字典槽
            if (fs->nregs > 200) {
                int floor = kw_made ? kreg + 1 : lreg + 1;
                fs->nregs = fs->nregs > floor ? floor : fs->nregs;
            }
        }
    }
    return kw_made ? kreg + 1 : 0;
}

// ============ 调用 ============
int Codegen::gen_call(FnState *fs, Node *e) {
    // 纯关键字调用快路径：布局 [callee (+self 槽)] [位置实参] [(name,value)...] → OP_CALL_KW。
    // 调用前已确认无 * / **；寄存器不足/结构异常返回 false（不发射任何指令，调用方回退慢路径）。
    auto emit_call_kw = [&](int base, bool self_mode, Node *at, int npos, int nkw) -> bool {
        int C = npos + (self_mode ? 1 : 0);
        int B = C + 2 * nkw;
        if (B > 255 || C > 255 || base + B + 1 > 249)
            return false;
        if (self_mode) {
            fs->nregs = base + 2;
            fs->kname_op(OP_SELF, base, base, at->str);
        }
        int pi = 0, ki = 0;
        for (Node *kid : e->kids) {
            if (kid->kwarg) {
                int name_off = base + C + 1 + 2 * ki;
                int val_off = name_off + 1;
                fs->nregs = val_off + 1;
                fs->emit(mk_iABx(OP_LOADK, name_off, fs->kstr(e->names[(size_t)ki])));
                exp_to(fs, kid, val_off);
                if (err.msg.size())
                    return false;
                ki++;
            } else {
                int off = base + (self_mode ? 2 : 1) + pi;
                fs->nregs = off + 1;
                exp_to(fs, kid, off);
                if (err.msg.size())
                    return false;
                pi++;
            }
        }
        fs->nregs = base + B + 1;
        fs->emit(mk_iABCk(OP_CALL_KW, base, B, C, self_mode ? 1 : 0));
        fs->nregs = base + 1;
        return true;
    };
    auto count_call_kw = [&](int &npos, int &nkw) -> bool {
        npos = 0;
        nkw = 0;
        for (Node *a : e->kids) {
            if (a->unpack || a->dstar)
                return false;
            if (a->kwarg)
                nkw++;
            else
                npos++;
        }
        return (int)e->names.size() == nkw;
    };
    // a?.m(args) / a??.m(args)：receiver 为 None（及 ??. 的方法缺失）→ 整体 None 且不求值实参
    if (e->a->kind == NK_OptAttr) {
        Node *oa = e->a;
        int obj = exp(fs, oa->a);
        if (err.msg.size())
            return 0;
        int callee = fs->reg();
        uint32_t jend;
        if (oa->op == 1) { // 全吞：TRYGETFIELD 自带 None/缺失归一，仅需对结果判 None 跳过调用
            fs->kname_op(OP_TRYGETFIELD, callee, obj, oa->str);
            int isn = fs->reg();
            fs->emit(mk_iABC(OP_ISNONE, isn, callee, 0));
            uint32_t jcall = fs->emit(mk_iAsBx(OP_JMPF, isn, 0));
            fs->emit(mk_iABC(OP_LOADNIL, callee, 0, 0));
            jend = fs->emit(mk_iJ(OP_JMP, 0));
            fs->set_sbx(jcall, OP_JMPF, isn, (int32_t)(fs->here() - jcall - 1));
        } else { // 只防 None 接收者：条件 GETFIELD
            int isn = fs->reg();
            fs->emit(mk_iABC(OP_ISNONE, isn, obj, 0));
            uint32_t jcall = fs->emit(mk_iAsBx(OP_JMPF, isn, 0));
            fs->emit(mk_iABC(OP_LOADNIL, callee, 0, 0));
            jend = fs->emit(mk_iJ(OP_JMP, 0));
            fs->set_sbx(jcall, OP_JMPF, isn, (int32_t)(fs->here() - jcall - 1));
            fs->kname_op(OP_GETFIELD, callee, obj, oa->str);
        }
        // 末个实参的求值临时槽 = callee+k+1，须 ≤ 249（同管道快路径；多放行即在边界 too many registers）
        bool complex_args = !e->names.empty() || callee + 1 + (int)e->kids.size() > 249;
        for (Node *a : e->kids)
            if (a->unpack || a->dstar)
                complex_args = true;
        if (complex_args) {
            int lreg = fs->reg();
            if (err.msg.size())
                return 0;
            fs->emit(mk_iABC(OP_NEWLIST, lreg, 0, 0));
            int c_op = gen_args_slow(fs, e, lreg);
            if (err.msg.size())
                return 0;
            fs->emit(mk_iABC(OP_CALL_LIST, callee, lreg, c_op));
        } else {
            // 实参直写（与快路径同构）
            for (size_t i = 0; i < e->kids.size(); i++) {
                fs->nregs = callee + 2 + (int)i;
                exp_to(fs, e->kids[i], callee + 1 + (int)i);
                if (err.msg.size())
                    return 0;
            }
            fs->nregs = callee + 1 + (int)e->kids.size();
            fs->emit(mk_iABC(OP_CALL, callee, (int)e->kids.size() + 1, 0));
        }
        fs->code[jend] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jend - 1));
        fs->nregs = callee + 1;
        return callee;
    }
    bool has_star = false, has_dstar = false;
    for (Node *a : e->kids) {
        if (a->unpack)
            has_star = true; // 星号展开独立标志（NK_Comp.star 是"生成器"标志）
        if (a->dstar)
            has_dstar = true;
    }
    bool has_kw = !e->names.empty() || has_dstar;
    if (e->a->kind == NK_Attribute && !has_star && !has_dstar) {
        Node *at = e->a;
        int obj = exp(fs, at->a); // 只求值一次（旧版超界回退到通用路径会二次求值接收者）
        if (err.msg.size())
            return 0;
        if (!e->names.empty()) { // 纯关键字方法调用：SELF + CALL_KW
            int npos = 0, nkw = 0;
            if (count_call_kw(npos, nkw) && emit_call_kw(obj, true, at, npos, nkw))
                return obj;
            if (err.msg.size())
                return 0;
            // 寄存器不足/结构异常：复用已求值的接收者走 GETFIELD + CALL_LIST 慢路径
            fs->nregs = obj + 1;
            int f = fs->reg();
            if (err.msg.size())
                return 0;
            fs->kname_op(OP_GETFIELD, f, obj, at->str);
            int lreg = fs->reg();
            if (err.msg.size())
                return 0;
            fs->emit(mk_iABC(OP_NEWLIST, lreg, 0, 0));
            int c_op = gen_args_slow(fs, e, lreg);
            if (err.msg.size())
                return 0;
            fs->emit(mk_iABC(OP_CALL_LIST, f, lreg, c_op));
            fs->nregs = f + 1;
            return f;
        }
        if (obj + 2 + (int)e->kids.size() <= 249) { // 末个实参的求值临时槽 = obj+k+2，须 ≤ 249
            fs->nregs = obj + 2;                    // obj+1 预留 self
            fs->kname_op(OP_SELF, obj, obj, at->str);
            for (size_t i = 0; i < e->kids.size(); i++) {
                fs->nregs = obj + 3 + (int)i;
                exp_to(fs, e->kids[i], obj + 2 + (int)i);
                if (err.msg.size())
                    return 0;
            }
            fs->nregs = obj + 2 + (int)e->kids.size();
            fs->emit(mk_iABCk(OP_CALL, obj, (int)e->kids.size() + 2, 0, 1)); // k=1：A+1=self/哨兵
            fs->nregs = obj + 1;
            return obj;
        }
        // 寄存器不足以走 SELF 快路径：复用已求值的接收者走 GETFIELD + 实参表慢路径（不再二次求值）
        fs->nregs = obj + 1;
        int f = fs->reg();
        if (err.msg.size())
            return 0;
        fs->kname_op(OP_GETFIELD, f, obj, at->str);
        int lreg = fs->reg();
        if (err.msg.size())
            return 0;
        fs->emit(mk_iABC(OP_NEWLIST, lreg, 0, 0));
        int c_op = gen_args_slow(fs, e, lreg);
        if (err.msg.size())
            return 0;
        fs->emit(mk_iABC(OP_CALL_LIST, f, lreg, c_op));
        fs->nregs = f + 1;
        return f;
    }
    int callee = exp(fs, e->a);
    if (err.msg.size())
        return 0;
    if (!has_star && !has_dstar && !e->names.empty()) { // 纯关键字调用：CALL_KW 直写布局
        int npos = 0, nkw = 0;
        if (count_call_kw(npos, nkw) && emit_call_kw(callee, false, nullptr, npos, nkw))
            return callee;
        if (err.msg.size())
            return 0;
    }
    if (!has_kw && !has_star && callee + 1 + (int)e->kids.size() <= 249) { // 末个实参求值临时槽 = callee+k+1，须 ≤ 249
        // 快路径：参数直写到 callee+1..（省去临时寄存器中转）
        for (size_t i = 0; i < e->kids.size(); i++) {
            fs->nregs = callee + 2 + (int)i;
            exp_to(fs, e->kids[i], callee + 1 + (int)i);
            if (err.msg.size())
                return 0;
        }
        fs->nregs = callee + 1 + (int)e->kids.size();
        fs->emit(mk_iABC(OP_CALL, callee, (int)e->kids.size() + 1, 0));
        fs->nregs = callee + 1;
        return callee;
    }
    // 慢路径：参数 List + kwargs Dict（装载见 gen_args_slow）
    int lreg = fs->reg();
    fs->emit(mk_iABC(OP_NEWLIST, lreg, 0, 0));
    int c_op = gen_args_slow(fs, e, lreg);
    if (err.msg.size())
        return 0;
    fs->emit(mk_iABC(OP_CALL_LIST, callee, lreg, c_op));
    fs->nregs = callee + 1;
    return callee;
}

// ============ f-string ============
Node *Codegen::parse_subexpr(const std::string &src, uint32_t line) {
    size_t b = src.find_first_not_of(" \t\r\n");
    std::string body = b == std::string::npos ? std::string() : src.substr(b);
    while (!body.empty() && (body.back() == ' ' || body.back() == '\t' || body.back() == '\r' || body.back() == '\n'))
        body.pop_back();
    Lexer lex(vm, body.data(), (uint32_t)body.size(), chunkname);
    lex.line = line ? line : 1; // 子表达式行号继承 f-string 所在行（否则诊断掉到 line 1）
    std::vector<Token> toks = lex.run();
    if (lex.err.msg.size()) {
        err = {line, "invalid f-string expression: " + lex.err.msg};
        return nullptr;
    }
    // 每编译单元独立 arena：析构即释放 f-string 子表达式的 Node 块（旧版 static thread_local 无界泄漏）
    Parser ps(vm, std::move(toks), sub_arena, chunkname);
    Node *n = ps.parse_exprlist(); // f"{1, 2}" 允许顶层元组表达式
    if (ps.err.msg.size()) {
        err = {line, "invalid f-string expression: " + ps.err.msg};
        return nullptr;
    }
    if (ps.cur().kind != TK_EOF && ps.cur().kind != TK_NEWLINE) { // 合法表达式后还有残留 token
        err = {line, "invalid f-string expression: unexpected token"};
        return nullptr;
    }
    if (n) {
        bool has_yield = false;
        scan_yield(n, has_yield, true);
        if (has_yield) {
            err = {line, "f-string expression part cannot include 'yield'"};
            return nullptr;
        }
    }
    return n;
}

// 编译 f-string 的嵌套格式规格（如 "{w}.{p}f"）：字面段 + 替换字段求值 + 拼接。
// 字段语法与 f-string 外层一致：{expr[!r|!s|!a][:嵌套规格]}；{{/}} 为字面花括号。
int Codegen::gen_fspec(FnState *fs, const std::string &spec, uint32_t line, int fspec_depth) {
    if (fspec_depth >= 32) {
        *fs->err = {line, "too many nested format specs"};
        return 0;
    }
    int dst = fs->reg();
    int start = dst + 1;
    // 直写 f+1/f+2 的临时窗：寄存器下标上限 249（reg() 在 249 仍合法，但 f+2 会越界）
    auto tmp_need = [&](int f, int span) -> bool {
        if (f + span > 250) {
            *fs->err = {line, "format spec too complex"};
            return false;
        }
        if (f + span > fs->nregs)
            fs->nregs = f + span; // 抬水位/峰值，maxstack 不靠事后反推
        return true;
    };
    int cnt = 0;
    std::string lit;
    auto flush = [&]() {
        if (lit.empty())
            return;
        if (start + cnt >= 250) {
            *fs->err = {line, "format spec too complex"};
            lit.clear();
            return;
        }
        fs->emit(mk_iABx(OP_LOADK, start + cnt, fs->kstr(pyl_str_new(vm, lit.data(), (uint32_t)lit.size(), false))));
        fs->nregs = start + cnt + 1;
        cnt++;
        lit.clear();
    };
    size_t i = 0;
    while (i < spec.size()) {
        char c = spec[i];
        if (c == '{') {
            if (i + 1 < spec.size() && spec[i + 1] == '{') {
                lit.push_back('{');
                i += 2;
                continue;
            }
            flush();
            if (err.msg.size())
                return 0;
            size_t j = i + 1;
            std::string expr;
            int depth = 0;
            char quote = 0;
            bool esc = false;
            while (j < spec.size()) {
                char d = spec[j];
                if (quote) {
                    expr.push_back(d);
                    if (esc)
                        esc = false;
                    else if (d == '\\')
                        esc = true;
                    else if (d == quote)
                        quote = 0;
                    j++;
                    continue;
                }
                if (d == '\'' || d == '"') {
                    quote = d;
                    expr.push_back(d);
                    j++;
                    continue;
                }
                if (d == '(' || d == '[' || d == '{') {
                    depth++;
                    expr.push_back(d);
                    j++;
                    continue;
                }
                if (d == ')' || d == ']' || d == '}') {
                    if (d == '}' && depth == 0)
                        break;
                    if (depth > 0)
                        depth--;
                    expr.push_back(d);
                    j++;
                    continue;
                }
                if (depth == 0 && d == '!') {
                    // `!=` 是表达式运算符，不是转换符起点（审计-11 M11：嵌套 f-string 格式说明）
                    if (j + 1 < spec.size() && spec[j + 1] == '=') {
                        expr.push_back('!');
                        expr.push_back('=');
                        j += 2;
                        continue;
                    }
                    break;
                }
                if (depth == 0 && d == ':')
                    break;
                expr.push_back(d);
                j++;
            }
            if (j >= spec.size()) {
                *fs->err = {line, "unmatched '{' in format spec"};
                return 0;
            }
            char conv = 0;
            if (spec[j] == '!') {
                if (j + 1 >= spec.size() || spec[j + 1] == '}' || spec[j + 1] == ':') {
                    *fs->err = {line, "unmatched '{' in format spec"};
                    return 0;
                }
                conv = spec[j + 1];
                if (conv != 'r' && conv != 's' && conv != 'a') {
                    *fs->err = {line, "Unknown conversion specifier"};
                    return 0;
                }
                j += 2;
            }
            std::string nested;
            bool has_colon = false;
            if (j < spec.size() && spec[j] == ':') {
                has_colon = true;
                j++;
                int sdepth = 0;
                while (j < spec.size()) {
                    char d = spec[j];
                    if (d == '{') {
                        sdepth++;
                        nested.push_back(d);
                        j++;
                        continue;
                    }
                    if (d == '}') {
                        if (sdepth == 0)
                            break;
                        sdepth--;
                        nested.push_back(d);
                        j++;
                        continue;
                    }
                    nested.push_back(d);
                    j++;
                }
            }
            if (j >= spec.size() || spec[j] != '}') {
                *fs->err = {line, "unmatched '{' in format spec"};
                return 0;
            }
            Node *sub = parse_subexpr(expr, line);
            if (!sub)
                return 0;
            int v = exp(fs, sub);
            if (err.msg.size())
                return 0;
            if (conv == 'r') {
                int f = fs->reg();
                fs->emit(mk_iABCk(OP_TOSTR, f, v, 0, 1));
                v = f;
                fs->nregs = f + 1;
            } else if (conv == 's' || conv == 'a') {
                const char *nm = conv == 's' ? "str" : "ascii";
                int f = fs->reg();
                if (!tmp_need(f, 2))
                    return 0;
                fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c(nm))));
                fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
                fs->emit(mk_iABC(OP_CALL, f, 2, 0));
                v = f;
                fs->nregs = f + 1;
            } else if (!has_colon) {
                // 无转换、无规格：CPython 用 format(v, "")
                int f = fs->reg();
                if (!tmp_need(f, 3))
                    return 0;
                fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
                fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
                fs->emit(mk_iABx(OP_LOADK, f + 2, fs->kstr(fs->intern_c(""))));
                fs->emit(mk_iABC(OP_CALL, f, 3, 0));
                v = f;
                fs->nregs = f + 1;
            }
            if (has_colon) {
                int sp = gen_fspec(fs, nested, line, fspec_depth + 1);
                if (err.msg.size())
                    return 0;
                int f = fs->reg();
                if (!tmp_need(f, 3))
                    return 0;
                fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
                fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
                fs->emit(mk_iABC(OP_MOVE, f + 2, sp, 0));
                fs->emit(mk_iABC(OP_CALL, f, 3, 0));
                v = f;
                fs->nregs = f + 1;
            }
            if (start + cnt >= 250) {
                *fs->err = {line, "format spec too complex"};
                return 0;
            }
            fs->emit(mk_iABC(OP_MOVE, start + cnt, v, 0));
            cnt++;
            fs->nregs = start + cnt;
            i = j + 1;
            continue;
        }
        if (c == '}') {
            if (i + 1 < spec.size() && spec[i + 1] == '}') {
                lit.push_back('}');
                i += 2;
                continue;
            }
            lit.push_back('}');
            i++;
            continue;
        }
        lit.push_back(c);
        i++;
    }
    flush();
    if (err.msg.size())
        return 0;
    if (cnt == 0) {
        fs->emit(mk_iABx(OP_LOADK, dst, fs->kstr(fs->intern_c(""))));
        fs->nregs = dst + 1;
        return dst;
    }
    fs->emit(mk_iABC(OP_CONCAT, dst, start, start + cnt - 1));
    fs->nregs = start + cnt;
    return dst;
}

int Codegen::gen_fstr(FnState *fs, Node *e) {
    if (fstr_depth >= FSTR_MAX_DEPTH) {
        *fs->err = {e->line, "f-string nesting too deep"};
        return 0;
    }
    struct FstrDepthGuard {
        int &d;
        ~FstrDepthGuard() { d--; }
    } fg{(fstr_depth++, fstr_depth)};
    int dst = fs->reg();
    int start = dst + 1;
    if (err.msg.size())
        return 0;
    int cnt = 0;
    // 结果槽（start+cnt）与 f+1/f+2 临时窗的边界必须在发射前判：写到 250 只能靠
    // finish_proto 的 code_hi 事后报"frame too large"，文案错且已经产出非法指令。
    auto slot_need = [&]() -> bool {
        if (start + cnt >= 250) {
            *fs->err = {e->line, "f-string too long"};
            return false;
        }
        return true;
    };
    auto tmp_need = [&](int f, int span) -> bool {
        if (f + span > 250) {
            *fs->err = {e->line, "f-string too long"};
            return false;
        }
        if (f + span > fs->nregs)
            fs->nregs = f + span; // 抬水位/峰值，maxstack 不靠事后反推
        return true;
    };
    for (FStrPart &part : e->fparts) {
        if (part.lit && part.lit->len) {
            if (!slot_need())
                return 0;
            fs->emit(mk_iABx(OP_LOADK, start + cnt, fs->kstr(part.lit)));
            fs->nregs = start + cnt + 1; // 占位后推进水位，防表达式求值覆盖
            cnt++;
        }
        if (part.eq.size()) {
            if (!slot_need())
                return 0;
            fs->emit(mk_iABx(OP_LOADK, start + cnt,
                             fs->kstr(pyl_str_new(vm, part.eq.data(), (uint32_t)part.eq.size(), false))));
            fs->nregs = start + cnt + 1;
            cnt++;
        }
        if (part.expr.size()) {
            Node *sub = parse_fstr_part(part, e->line);
            if (!sub)
                return 0;
            int v = exp(fs, sub);
            if (err.msg.size())
                return 0;
            if (part.conv == 'r') {
                int f = fs->reg();
                if (err.msg.size())
                    return 0;
                fs->emit(mk_iABCk(OP_TOSTR, f, v, 0, 1));
                v = f;
                fs->nregs = f + 1;
            } else if (part.conv == 's' || part.conv == 'a' || (part.conv == 0 && part.spec.empty())) {
                // 无转换且无规格 → format(v, '')（调用 __format__，不能直接 OP_TOSTR）；
                // !a → ascii()（非 ASCII 转义，不能走 OP_TOSTR）
                if (part.conv == 'a') {
                    int f = fs->reg();
                    if (err.msg.size())
                        return 0;
                    if (!tmp_need(f, 2))
                        return 0;
                    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("ascii"))));
                    fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
                    fs->emit(mk_iABC(OP_CALL, f, 2, 0));
                    v = f;
                    fs->nregs = f + 1;
                } else if (part.conv == 0 && part.eq.size()) {
                    int f = fs->reg();
                    if (err.msg.size())
                        return 0;
                    fs->emit(mk_iABCk(OP_TOSTR, f, v, 0, 1)); // {y=} 自文档：repr
                    v = f;
                    fs->nregs = f + 1;
                } else if (part.conv == 0) {
                    int f = fs->reg();
                    if (err.msg.size())
                        return 0;
                    if (!tmp_need(f, 2))
                        return 0;
                    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
                    fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
                    fs->emit(mk_iABC(OP_CALL, f, 2, 0));
                    v = f;
                    fs->nregs = f + 1;
                } else {
                    int f = fs->reg();
                    if (err.msg.size())
                        return 0;
                    fs->emit(mk_iABC(OP_TOSTR, f, v, 0)); // str
                    v = f;
                    fs->nregs = f + 1;
                }
            }
            if (part.spec.size()) {
                if (part.spec.find('{') != std::string::npos) {
                    int sp = gen_fspec(fs, part.spec, e->line);
                    if (err.msg.size())
                        return 0;
                    int f = fs->reg();
                    if (err.msg.size())
                        return 0;
                    if (!tmp_need(f, 3))
                        return 0;
                    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
                    fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
                    fs->emit(mk_iABC(OP_MOVE, f + 2, sp, 0));
                    fs->emit(mk_iABC(OP_CALL, f, 3, 0));
                    v = f;
                    fs->nregs = f + 1;
                } else {
                    int f = fs->reg();
                    if (err.msg.size())
                        return 0;
                    if (!tmp_need(f, 3))
                        return 0;
                    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
                    fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
                    fs->emit(mk_iABx(OP_LOADK, f + 2,
                                     fs->kstr(pyl_str_new(vm, part.spec.data(), (uint32_t)part.spec.size(), false))));
                    fs->emit(mk_iABC(OP_CALL, f, 3, 0));
                    v = f;
                    fs->nregs = f + 1;
                }
            }
            if (!slot_need())
                return 0;
            fs->emit(mk_iABC(OP_MOVE, start + cnt, v, 0));
            cnt++;
            fs->nregs = start + cnt;
        }
    }
    if (cnt == 0) {
        fs->emit(mk_iABx(OP_LOADK, dst, fs->kstr(fs->intern_c(""))));
        return dst;
    }
    fs->emit(mk_iABC(OP_CONCAT, dst, start, start + cnt - 1));
    fs->nregs = start + cnt;
    return dst;
}

} // namespace pyl

// cg_scope.cpp — 绑定名预扫描、upvalue 捕获与作用域解析
#include "codegen_internal.h"

namespace pyl {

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
        if (!fn->kids[i]->late_default)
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

} // namespace pyl

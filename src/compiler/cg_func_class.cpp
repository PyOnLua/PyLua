// cg_func_class.cpp — def/lambda、注解、类型参数与 class 代码生成
#include "codegen_internal.h"

namespace pyl {

int Codegen::gen_dflt_thunk(FnState *fs, Node *body, bool ann_thunk) {
    FnState child(fs->vm);
    child.prev = fs;
    child.err = &err;
    child.chunkname = fs->chunkname;
    child.source = fs->source;
    child.name = nullptr; // 匿名层：不贡献 __qualname__ 层级（其中若再嵌 lambda，限定名同 CPython）
    child.cur_line = body->line;
    child.cur_col = body->col;
    child.ann_thunk = ann_thunk; // 注解 thunk：可直接捕获类体父作用域的局部名（见 capture_upval）
    std::set<Str *> bound, gdecl, nldecl;
    std::vector<Str *> order;
    collect_bound(body, bound, gdecl, nldecl, order);
    child.bound = bound;
    child.global_decl = gdecl;
    child.nonlocal_decl = nldecl;
    for (Str *s : order)
        child.locals.push_back({s, (uint8_t)child.locals.size(), false});
    child.nregs = (int)child.locals.size();
    if (child.locals.size() > 250) {
        *fs->err = {body->line, "too many local variables"};
        return 0;
    }
    int r = exp(&child, body);
    if (err.msg.size())
        return 0;
    child.emit(mk_iABC(OP_RETURN, r, 0, 0));
    std::vector<Str *> no_params, no_kwonly;
    Proto *p = finish_proto(&child, "<dflt>", 0, nullptr, nullptr, no_params, no_kwonly);
    if (!p)
        return 0;
    fs->protos.push_back(p);
    int dst = fs->reg();
    fs->emit(mk_iABx(OP_CLOSURE, dst, (int)fs->protos.size() - 1));
    return dst;
}

// ============ 注解模型 ============
// 一条注解 = (名, 源码原文, thunk)：thunk 是无参嵌套函数（捕获定义处的作用域），取 __annotations__
// 时才调用求值。
int Codegen::gen_ann_add(FnState *fs, int t, Str *name, Str *src, Node *expr, const std::string &owner) {
    int f = fs->reg();
    int r_ann = fs->reg(), r_name = fs->reg(), r_src = fs->reg();
    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__ann_add__"))));
    if (t < 0)
        fs->emit(mk_iABC(OP_LOADNIL, r_ann, 0, 0));
    else
        fs->emit(mk_iABC(OP_MOVE, r_ann, t, 0));
    fs->emit(mk_iABx(OP_LOADK, r_name, fs->kstr(name)));
    fs->emit(mk_iABx(OP_LOADK, r_src, fs->kstr(src)));
    gen_dflt_thunk(fs, expr, true); // thunk 占下一个寄存器
    if (err.msg.size())
        return -1;
    int r_owner = fs->reg();
    fs->emit(mk_iABx(OP_LOADK, r_owner, fs->kstr(fs->intern_c(owner.c_str()))));
    fs->emit(mk_iABC(OP_CALL, f, 6, 0));
    return f;
}

// 带注解的 def：逐条登记后 fn.__annotate__ = t。形参按定义序、return 殿后（CPython 同）
void Codegen::gen_def_annotate(FnState *fs, Node *e, int nparams_total, int dst) {
    int base = fs->nregs;
    std::string owner = fn_qual_prefix(fs) + e->str->data;
    int t = -1;
    for (int i = 0; i < nparams_total; i++) {
        Node *pa = e->kids[i];
        if (!pa->ann)
            continue;
        t = gen_ann_add(fs, t, pa->str, pa->ann_src, pa->ann, owner);
        if (err.msg.size())
            return;
        fs->nregs = t + 1; // 只保留累计元组，其余注解临时寄存器回收（≥42 参数不再触顶 250）
    }
    if (e->ann) {
        t = gen_ann_add(fs, t, fs->intern_c("return"), e->ann_src, e->ann, owner);
        if (err.msg.size())
            return;
    }
    // fn.__annotate__ = t
    fs->kname_op(OP_SETFIELD, t, dst, fs->intern_c("__annotate__"));
    fs->kname_op(OP_SETFIELD, dst, t, fs->intern_c("__ann_owner__"));
    fs->nregs = base;
}

// 注解语句（PEP 526 / 649）。
void Codegen::gen_ann_stmt(FnState *fs, Node *n) {
    if (!n->kids.empty()) {
        // 属性/下标注解赋值：带值等价普通赋值；无值只求值目标的基对象/下标（不执行最终 getattr/getitem），
        // 注解表达式不求值也不进 __annotations__（CPython 3.15 同）。
        Node *t = n->kids[0];
        if (n->b) {
            int v = exp(fs, n->b);
            if (err.msg.size())
                return;
            store_target(fs, t, v);
            return;
        }
        if (t->kind == NK_Attribute) {
            exp(fs, t->a);
        } else if (t->kind == NK_Subscript) {
            exp(fs, t->a);
            if (!err.msg.size() && t->b) {
                if (t->b->kind == NK_Slice)
                    gen_slice_value(fs, t->b);
                else
                    exp(fs, t->b);
            }
        }
        if (err.msg.size())
            return;
        return;
    }
    if (n->b) {
        Node nm{};
        nm.kind = NK_Name;
        nm.str = n->str;
        nm.line = n->line;
        int v = exp(fs, n->b);
        if (err.msg.size())
            return;
        store_name(fs, &nm, v);
    }
    if (!fs->is_class_body && fs->prev)
        return; // 函数体
    int base = fs->nregs;
    std::string owner = fs->is_class_body ? fn_qual_prefix(fs->prev) + (fs->name ? fs->name->data : "") : std::string();
    Node an{};
    an.kind = NK_Name;
    an.str = fs->intern_c("__annotate__");
    an.line = n->line;
    int cur = exp(fs, &an); // 当前值：None 或已建函数
    if (err.msg.size())
        return;
    int t = gen_ann_add(fs, cur, n->str, n->ann_src, n->a, owner);
    if (err.msg.size())
        return;
    store_name(fs, &an, t);
    fs->nregs = base;
}

// ============ 类型参数 ============
// 类型参数作用域 = 一个匿名包装函数 w（prev = 定义处作用域）
bool Codegen::gen_tp_scope(FnState *fs, Node *e, FnState &w) {
    w.prev = fs;
    w.err = &err;
    w.chunkname = fs->chunkname;
    w.source = fs->source;
    w.name = nullptr; // 匿名：不贡献 __qualname__ 层级
    w.tp_wrapper = true;
    w.cur_line = e->line;
    w.cur_col = e->col;
    std::set<Str *> bound, gdecl, nldecl;
    std::vector<Str *> order;
    for (Node *tp : e->tparams) {
        if (!bound.count(tp->str)) {
            bound.insert(tp->str);
            order.push_back(tp->str);
        }
        collect_bound(tp->a, bound, gdecl, nldecl, order); // 上界 / 默认值里的海象等
        collect_bound(tp->b, bound, gdecl, nldecl, order);
    }
    w.bound = bound;
    w.global_decl = gdecl;
    w.nonlocal_decl = nldecl;
    for (Str *s : order) {
        if (gdecl.count(s) || nldecl.count(s))
            continue;
        w.locals.push_back({s, (uint8_t)w.locals.size(), false});
    }
    if (w.locals.size() > 250) { // uint8 寄存器号截断防线（与 def/comprehension 同型）
        *w.err = {e->line, "too many local variables"};
        return false;
    }
    w.nregs = (int)w.locals.size();
    for (Node *tp : e->tparams) {
        const char *helper = tp->dstar ? "__param_spec__" : tp->star ? "__type_var_tuple__" : "__type_var__";
        int f = w.reg();
        w.emit(mk_iABx(OP_GETGLOBAL, f, w.kstr(w.intern_c(helper))));
        int rn = w.reg();
        w.emit(mk_iABx(OP_LOADK, rn, w.kstr(tp->str)));
        uint32_t nargs = 1;
        // 实参依次占 f+1、f+2…：thunk 由 gen_dflt_thunk 落在"下一个寄存器"，所以有 thunk 时不预占
        if (!tp->star) { // 上界：TypeVar / ParamSpec 恒占一位（没有则 None）
            if (tp->a)
                gen_dflt_thunk(&w, tp->a);
            else
                w.emit(mk_iABC(OP_LOADNIL, w.reg(), 0, 0));
            if (err.msg.size())
                return false;
            nargs++;
        }
        if (tp->b) { // 默认值：仅显式给出时传（TypeVarTuple 无默认也不能塞 None 占位——哨兵语义）
            gen_dflt_thunk(&w, tp->b);
            if (err.msg.size())
                return false;
            nargs++;
        }
        w.emit(mk_iABC(OP_CALL, f, (int)nargs + 1, 0));
        w.emit(mk_iABC(OP_MOVE, w.find_local(tp->str)->reg, f, 0)); // T = __type_var__(…)
        w.nregs = (int)w.locals.size();
    }
    return true;
}

// 在类型参数作用域 w 里：(T, …) = __type_params__(T, …)。
int Codegen::gen_tp_tuple(FnState &w, Node *e, bool wrap_unpack) {
    int f = w.reg();
    w.emit(mk_iABx(OP_GETGLOBAL, f, w.kstr(w.intern_c(wrap_unpack ? "__unpack_type_params__" : "__type_params__"))));
    for (Node *tp : e->tparams) {
        int r = w.reg();
        w.emit(mk_iABC(OP_MOVE, r, w.find_local(tp->str)->reg, 0));
    }
    w.emit(mk_iABC(OP_CALL, f, (int)e->tparams.size() + 1, 0));
    return f;
}

// 包装函数收尾：return v；在定义处建闭包并立即调用，返回存放结果的寄存器
int Codegen::gen_tp_finish(FnState *fs, FnState &w, int v) {
    w.emit(mk_iABC(OP_RETURN, v, 0, 0));
    std::vector<Str *> no_params, no_kwonly;
    Proto *p = finish_proto(&w, "<typeparams>", 0, nullptr, nullptr, no_params, no_kwonly);
    if (!p)
        return 0;
    fs->protos.push_back(p);
    int dst = fs->reg();
    fs->emit(mk_iABx(OP_CLOSURE, dst, (int)fs->protos.size() - 1));
    fs->emit(mk_iABC(OP_CALL, dst, 1, 0));
    return dst;
}

// 带类型参数的 def / class（def f[T](…) / class C[T]:）
int Codegen::gen_with_tparams(FnState *fs, Node *e, bool bind_name) {
    FnState w(fs->vm);
    if (!gen_tp_scope(fs, e, w))
        return 0;
    int v = e->kind == NK_Def ? gen_def(&w, e, false) : gen_class(&w, e, false);
    if (err.msg.size())
        return 0;
    int f = gen_tp_tuple(w, e);
    w.kname_op(OP_SETFIELD, f, v, w.intern_c("__type_params__"));
    int dst = gen_tp_finish(fs, w, v);
    if (err.msg.size())
        return 0;
    if (bind_name && e->str) {
        Node nm{};
        nm.kind = NK_Name;
        nm.str = e->str;
        nm.line = e->line;
        store_name(fs, &nm, dst);
    }
    return dst;
}

// 类型别名语句 type X[T, …] = 值（PEP 695）：X = __type_alias__('X', 右值 thunk, '限定名', (T, …))。
int Codegen::gen_type_alias(FnState *fs, Node *n) {
    // 限定名 = 定义处作用域给其内部定义用的前缀（模块层空、类体 "K."、函数 "fn.<locals>…"）+ 别名名
    std::string qual = fn_qual_prefix(fs) + n->str->data;
    if (n->tparams.empty()) {
        int f = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__type_alias__"))));
        int rn = fs->reg();
        fs->emit(mk_iABx(OP_LOADK, rn, fs->kstr(n->str)));
        gen_dflt_thunk(fs, n->a); // 右值 thunk 占下一个寄存器
        if (err.msg.size())
            return 0;
        int rq = fs->reg();
        fs->emit(mk_iABx(OP_LOADK, rq, fs->kstr(fs->intern_c(qual.c_str()))));
        fs->emit(mk_iABC(OP_CALL, f, 4, 0));
        return f;
    }
    FnState w(fs->vm);
    if (!gen_tp_scope(fs, n, w))
        return 0;
    int f = w.reg();
    w.emit(mk_iABx(OP_GETGLOBAL, f, w.kstr(w.intern_c("__type_alias__"))));
    int rn = w.reg();
    w.emit(mk_iABx(OP_LOADK, rn, w.kstr(n->str)));
    gen_dflt_thunk(&w, n->a); // 右值 thunk 占下一个寄存器
    if (err.msg.size())
        return 0;
    int rq = w.reg();
    w.emit(mk_iABx(OP_LOADK, rq, w.kstr(w.intern_c(qual.c_str()))));
    gen_tp_tuple(w, n); // 类型参数表占再下一个寄存器
    w.emit(mk_iABC(OP_CALL, f, 5, 0));
    return gen_tp_finish(fs, w, f);
}

int Codegen::gen_def(FnState *fs, Node *e, bool bind_name) {
    if (!e->tparams.empty() && !fs->tp_wrapper)
        return gen_with_tparams(fs, e, bind_name); // def f[T](…)
    int nparams_total = (int)e->ival;
    Node *vararg = nullptr, *kwarg = nullptr;
    int npos = 0;
    std::vector<Node *> kwonlys; // 仅关键字形参（帧布局：pos → *args → **kw → kwonly）
    for (int i = 0; i < nparams_total; i++) {
        Node *pa = e->kids[i];
        if (pa->star)
            vararg = pa;
        else if (pa->dstar)
            kwarg = pa;
        else if (pa->op == 1)
            kwonlys.push_back(pa);
        else
            npos++;
    }
    // 参数总量显式判界（原 250-npos 在 npos>250 时右值为负恒通过 → uint8 截断）。
    if (npos + (vararg ? 1 : 0) + (kwarg ? 1 : 0) + (int)kwonlys.size() > 248) {
        *fs->err = {e->line, "too many parameters"};
        return 0;
    }
    FnState child(fs->vm);
    child.prev = fs;
    child.err = &err;
    child.chunkname = fs->chunkname;
    child.source = fs->source;
    child.name = e->kind == NK_Lambda ? fs->intern_c("<lambda>") : e->str;
    child.doc = e->doc;                                       // 文档串（lambda/无文档串为 null）
    child.first_line = e->deco_line ? e->deco_line : e->line; // 首行号：首个装饰器行，无装饰器=def 行
    child.cur_line = e->line;
    child.cur_col = e->col;
    if (e->kind == NK_Def && e->async_fn)
        child.flags |= PF_GENERATOR | PF_ASYNC;
    if (e->kind == NK_Def && e->async_fn) { // 提前判定 async generator：函数体 yield 需打标记
        bool hy = false;
        for (int i = 0; i < nparams_total && !hy; i++)
            if (e->kids[i]->b && e->kids[i]->late_default)
                scan_yield(e->kids[i]->b, hy, true);
        for (int i = nparams_total; i < (int)e->kids.size() && !hy; i++)
            scan_yield(e->kids[i], hy, true); // 忽略 await：只有真实 yield 才是异步生成器
        if (hy) {
            child.async_gen = true;
            child.flags |= PF_ASYNCGEN;
        }
    }

    std::set<Str *> bound, gdecl, nldecl;
    std::vector<Str *> order;
    // OOM 异常路径的局部容器析构由栈展开执行，CxxGuard 仅做幂等兜底（审计-11 H14c）
    for (int i = 0; i < nparams_total; i++)
        if (e->kids[i]->b && e->kids[i]->late_default)
            collect_bound(e->kids[i]->b, bound, gdecl, nldecl, order);
    for (int i = nparams_total; i < (int)e->kids.size(); i++)
        collect_bound(e->kids[i], bound, gdecl, nldecl, order);
    if (e->kind == NK_Lambda && e->b)
        collect_bound(e->b, bound, gdecl, nldecl, order);

    std::vector<Str *> param_names;
    for (int i = 0; i < nparams_total; i++) {
        Node *pa = e->kids[i];
        if (!pa->star && !pa->dstar && pa->op != 1) {
            child.locals.push_back({pa->str, (uint8_t)child.locals.size(), false});
            param_names.push_back(pa->str);
            bound.erase(pa->str);
        }
    }
    std::vector<Str *> kwonly_names;
    if (vararg) {
        child.locals.push_back({vararg->str, (uint8_t)child.locals.size(), false});
        bound.erase(vararg->str);
    }
    if (kwarg) {
        child.locals.push_back({kwarg->str, (uint8_t)child.locals.size(), false});
        bound.erase(kwarg->str);
    }
    for (Node *pa : kwonlys) {
        child.locals.push_back({pa->str, (uint8_t)child.locals.size(), false});
        kwonly_names.push_back(pa->str);
        bound.erase(pa->str);
    }
    order.erase(std::remove_if(order.begin(), order.end(),
                               [&](Str *s) {
                                   for (auto &lv : child.locals)
                                       if (lv.name == s)
                                           return true;
                                   return false;
                               }),
                order.end());
    child.bound = bound;
    child.global_decl = gdecl;
    child.nonlocal_decl = nldecl;
    // 作用域校验（审计-11 M11）：形参与 global/nonlocal 冲突；nonlocal 必须有外层函数局部绑定
    for (int i = 0; i < nparams_total; i++) {
        Node *pa = e->kids[i];
        if (!pa->str)
            continue;
        if (gdecl.count(pa->str)) {
            err = {pa->line, "name is parameter and global"};
            return 0;
        }
        if (nldecl.count(pa->str)) {
            err = {pa->line, "name is parameter and nonlocal"};
            return 0;
        }
    }
    for (Str *s : nldecl) {
        bool found = false;
        // 模块作用域（prev==nullptr）不是合法 nonlocal 目标；类体作用域须跳过（CPython 同）。
        // 不能按 name==nullptr 截断：PEP 695 泛型包装帧就是 name==nullptr，按它停会把外层
        // 真实函数的绑定漏掉 → 合法 nonlocal 误报。
        for (FnState *p = fs; p && p->prev && !found; p = p->prev) {
            if (p->is_class_body)
                continue;
            found = p->find_local(s) != nullptr;
        }
        if (!found) {
            err = {e->line, "no binding found for nonlocal declaration"};
            return 0;
        }
    }
    child.annot = e->annot;
    // global/nonlocal 声明名不得成为局部寄存器（仍为全局/外层捕获）
    for (Str *s : order) {
        if (gdecl.count(s) || nldecl.count(s))
            continue;
        child.locals.push_back({s, (uint8_t)child.locals.size(), false});
    }
    child.nregs = (int)child.locals.size();
    if (child.locals.size() > 250) {
        *fs->err = {e->line, "too many local variables"};
        return 0;
    } // 防 reg uint8 回绕

    // 生成器判定须在生成函数体前完成：return f() 的尾调用改写依赖 PF_GENERATOR
    // （生成器/协程内不得生成 TAILCALL，否则复用帧破坏 yield 恢复）。
    bool has_yield = false;
    for (int i = 0; i < nparams_total && !has_yield; i++)
        if (e->kids[i]->b && e->kids[i]->late_default)
            scan_yield(e->kids[i]->b, has_yield);
    for (int i = nparams_total; i < (int)e->kids.size() && !has_yield; i++)
        scan_yield(e->kids[i], has_yield);
    if (has_yield)
        child.flags |= PF_GENERATOR;
    // => 延迟求值默认值：在函数体入口按形参顺序检查参数槽是否为 VAL_UNDEF，是则求值并写入形参槽。
    for (int i = 0; i < nparams_total; i++) {
        Node *pa = e->kids[i];
        if (!pa->b || !pa->late_default)
            continue;
        LocalVar *lv = child.find_local(pa->str);
        if (!lv)
            continue;
        uint8_t preg = lv->reg;
        child.cur_line = pa->b->line ? pa->b->line : pa->line;
        int t = child.reg();
        child.emit(mk_iABCk(OP_ISNONE, t, preg, 0, 1)); // k=1：检测 VAL_UNDEF（不触发 UnboundLocalError）
        uint32_t jskip = child.emit(mk_iAsBx(OP_JMPF, t, 0));
        child.nregs = (int)child.locals.size();
        int vr = exp(&child, pa->b);
        if (err.msg.size())
            return 0;
        if (vr != preg)
            child.emit(mk_iABC(OP_MOVE, preg, vr, 0));
        child.nregs = (int)child.locals.size();
        child.set_sbx(jskip, OP_JMPF, t, (int32_t)(child.here() - jskip - 1));
    }
    if (e->kind == NK_Lambda) {
        int r = exp(&child, e->b);
        if (err.msg.size())
            return 0;
        child.emit(mk_iABC(OP_RETURN, r, 0, 0));
    } else {
        for (int i = nparams_total; i < (int)e->kids.size(); i++) {
            stmt(&child, e->kids[i]);
            if (err.msg.size())
                return 0;
            child.nregs = (int)child.locals.size();
        }
        int nr = child.reg();
        child.emit(mk_iABC(OP_LOADNIL, nr, 0, 0));
        child.emit(mk_iABC(OP_RETURN, nr, 0, 0));
    }
    if (e->kind == NK_Def && e->async_fn) {
        bool has_real_yield = false;
        for (int i = 0; i < nparams_total && !has_real_yield; i++)
            if (e->kids[i]->b && e->kids[i]->late_default)
                scan_yield(e->kids[i]->b, has_real_yield, true);
        for (int i = nparams_total; i < (int)e->kids.size() && !has_real_yield; i++)
            scan_yield(e->kids[i], has_real_yield, true); // 忽略 await：仅 yield/yield from 才是 async generator
        if (has_real_yield)
            child.flags |= PF_ASYNCGEN;
    }

    int nposonly = 0; // `/` 之前的位置形参数（它们排在 param_names 最前）
    for (int i = 0; i < nparams_total; i++)
        if (e->kids[i]->posonly)
            nposonly++;
    Proto *p = finish_proto(&child, e->kind == NK_Lambda ? "<lambda>" : (e->str ? e->str->data : "<fn>"), npos, vararg,
                            kwarg, param_names, kwonly_names, nposonly);
    if (!p)
        return 0;
    fs->protos.push_back(p);
    int pi = (int)fs->protos.size() - 1;
    int dst = fs->reg();
    fs->emit(mk_iABx(OP_CLOSURE, dst, pi));
    int ndef = 0;
    for (int i = 0; i < nparams_total; i++) {
        Node *pa = e->kids[i];
        if (pa->star || pa->dstar)
            break;
        if (pa->op == 1)
            break;
        if (pa->b)
            ndef++;
    }
    // 默认值在定义处就地求值一次、以值入表（CPython 同；2026-12-21 取代 v0.11 的调用期 thunk 求值）：
    // 表达式按本层作用域解析名字（函数内=局部/上值/全局，类体=LOAD_NAME 语义），引用本函数形参
    // （def f(a, b=a)）即 NameError；求值抛错则 def 语句失败、函数名不绑定。
    if (ndef) {
        int dl = fs->reg();
        fs->emit(mk_iABC(OP_NEWLIST, dl, 0, 0));
        for (int i = 0; i < nparams_total; i++) {
            Node *pa = e->kids[i];
            if (pa->star || pa->dstar)
                break;
            if (pa->op == 1)
                break;
            if (pa->b) {
                if (pa->late_default) {
                    int r = fs->reg();
                    fs->emit(mk_iABx(OP_LOADK, r, fs->kconst(VAL_UNDEF)));
                    fs->emit(mk_iABCk(OP_LIST_APPEND, dl, r, 0, 1)); // k=1：允许追加 VAL_UNDEF 占位
                    fs->nregs = r;
                } else {
                    int r = exp(fs, pa->b);
                    if (err.msg.size())
                        return 0;
                    fs->emit(mk_iABC(OP_LIST_APPEND, dl, r, 0));
                    fs->nregs = r; // 临时寄存器回收：下一默认值复用（审计-11 M10）
                }
            }
        }
        fs->emit(mk_iABC(OP_SETDEF, dst, dl, 0));
        fs->nregs = dl + 1;
    }
    if (!kwonlys.empty()) { // 仅关键字默认值：list[0]=位掩码(<=31用int, >31用bytes位图)，其后按序为默认值
        if (kwonlys.size() > 255) {
            *fs->err = {e->line, "too many keyword-only parameters"};
            return 0;
        }
        int dl = fs->reg();
        fs->emit(mk_iABC(OP_NEWLIST, dl, 0, 0));
        int mr = fs->reg();
        if (kwonlys.size() <= 31) {
            uint32_t kwmask = 0;
            for (size_t j = 0; j < kwonlys.size(); j++)
                if (kwonlys[j]->b)
                    kwmask |= (1u << j);
            if (kwmask <= 0xFFFFu) {
                fs->emit(mk_iAsBx(OP_LOADI, mr, (int32_t)kwmask));
            } else {
                int mr2 = fs->reg(), ms = fs->reg(), mt = fs->reg();
                fs->emit(mk_iAsBx(OP_LOADI, mr, (int32_t)(kwmask & 0xFFFFu)));
                fs->emit(mk_iAsBx(OP_LOADI, mr2, (int32_t)(kwmask >> 16)));
                fs->emit(mk_iAsBx(OP_LOADI, ms, 16));
                fs->emit(mk_iABC(OP_SHL, mt, mr2, ms));
                fs->emit(mk_iABC(OP_BOR, mr, mr, mt));
                fs->nregs = mr + 1;
            }
        } else {
            uint8_t bm[32] = {};
            size_t nbytes = (kwonlys.size() + 7) / 8;
            for (size_t j = 0; j < kwonlys.size(); j++)
                if (kwonlys[j]->b)
                    bm[j >> 3] |= (uint8_t)(1u << (j & 7));
            Value bv = v_ptrv(pyl_new_bytes(vm, (const char *)bm, (uint32_t)nbytes));
            fs->emit(mk_iABx(OP_LOADK, mr, fs->kconst(bv)));
        }
        fs->emit(mk_iABC(OP_LIST_APPEND, dl, mr, 0));
        for (Node *pa : kwonlys) {
            if (!pa->b)
                continue;
            if (pa->late_default) {
                int r = fs->reg();
                fs->emit(mk_iABx(OP_LOADK, r, fs->kconst(VAL_UNDEF)));
                fs->emit(mk_iABCk(OP_LIST_APPEND, dl, r, 0, 1)); // k=1：允许追加 VAL_UNDEF 占位
                fs->nregs = r;
            } else {
                int r = exp(fs, pa->b);
                if (err.msg.size())
                    return 0;
                fs->emit(mk_iABC(OP_LIST_APPEND, dl, r, 0));
                fs->nregs = r; // 临时寄存器回收（审计-11 M10）
            }
        }
        fs->emit(mk_iABCk(OP_SETDEF, dst, dl, 0, 1));
        fs->nregs = dl + 1;
    }
    // 注解（PEP 649）：有注解的 def 在函数对象上挂 __annotate__(format)——求值推迟到取 __annotations__
    if (e->kind == NK_Def) {
        bool any = e->ann != nullptr;
        for (int i = 0; i < nparams_total && !any; i++)
            any = e->kids[i]->ann != nullptr;
        if (any) {
            gen_def_annotate(fs, e, nparams_total, dst);
            if (err.msg.size())
                return 0;
        }
    }
    if (bind_name && e->kind == NK_Def && e->str) {
        Node nm{};
        nm.kind = NK_Name;
        nm.str = e->str;
        nm.line = e->line;
        store_name(fs, &nm, dst);
    }
    return dst;
}

// ============ class ============
int Codegen::gen_class(FnState *fs, Node *e, bool bind_name) {
    if (!e->tparams.empty() && !fs->tp_wrapper)
        return gen_with_tparams(fs, e, bind_name); // class C[T]
    // 类体 proto
    FnState child(fs->vm);
    child.prev = fs;
    child.err = &err;
    child.chunkname = fs->chunkname;
    child.source = fs->source;
    child.name = e->str;
    child.cur_line = e->line;
    child.cur_col = e->col;
    child.is_class_body = true;
    child.first_line = e->deco_line ? e->deco_line : e->line; // class 语句行（类的 __firstlineno__ 取自类体 Proto）
    std::set<Str *> bound, gdecl, nldecl;
    std::vector<Str *> order;
    if (e->c)
        collect_bound(e->c, bound, gdecl, nldecl, order);
    child.bound = bound;
    child.global_decl = gdecl;
    child.nonlocal_decl = nldecl;
    // 类体 nonlocal 必须在编译期存在外层函数局部绑定（M10；跳过类体作用域）。
    for (Str *s : nldecl) {
        bool found = false;
        for (FnState *p = fs; p && p->prev && !found; p = p->prev) {
            if (p->is_class_body)
                continue;
            found = p->find_local(s) != nullptr;
        }
        if (!found) {
            err = {e->line, "no binding found for nonlocal declaration"};
            return 0;
        }
    }
    for (Str *s : order) {
        // global/nonlocal 声明名不得成为局部寄存器
        if (gdecl.count(s) || nldecl.count(s))
            continue;
        child.locals.push_back({s, (uint8_t)child.locals.size(), false});
    }
    if (child.locals.size() > 250) { // uint8 寄存器号截断防线
        err = {e->line, "too many local variables"};
        return 0;
    }
    child.nregs = (int)child.locals.size() + 1;
    if (e->c) {
        for (Node *s : e->c->kids) {
            stmt(&child, s);
            if (err.msg.size())
                return 0;
            child.nregs = (int)child.locals.size() + 1;
        }
    }
    // 构造属性字典并返回
    int dd = child.reg();
    child.nregs = dd + 3; // 预留 dd+1/dd+2 工作寄存器（防越界）
    child.emit(mk_iABC(OP_NEWDICT, dd, 0, 0));
    for (size_t i = 0; i < child.locals.size(); i++) {
        child.emit(mk_iABx(OP_LOADK, dd + 1, child.kstr(child.locals[i].name)));
        child.emit(mk_iABCk(OP_MOVE, dd + 2, child.locals[i].reg, 0)); // k=1：允许原样搬运 VAL_UNDEF
        child.emit(mk_iABCk(OP_DICT_INSERT, dd, dd + 1, dd + 2));      // k=1：值为 VAL_UNDEF 时跳过插入
    }
    child.emit(mk_iABC(OP_RETURN, dd, 0, 0));
    std::vector<Str *> no_params;
    std::vector<Str *> no_kwonly;
    Proto *body_proto =
        finish_proto(&child, e->str ? e->str->data : "<class>", 0, nullptr, nullptr, no_params, no_kwonly);
    if (!body_proto)
        return 0;
    // finish_proto OOM 返 null 未判
    body_proto->flags |= PF_CLASSBODY;

    // 父层：闭包执行 → 字典；组装 __create_class__
    fs->protos.push_back(body_proto);
    int bp = (int)fs->protos.size() - 1;
    int dst = fs->reg();
    fs->emit(mk_iABx(OP_CLOSURE, dst, bp));
    fs->emit(mk_iABC(OP_CALL, dst, 1, 0)); // 执行类体 → dict
    // 基类表与类头关键字参数分开：普通表达式进基类元组
    std::vector<Node *> pos;
    size_t nkw = 0;
    for (Node *k : e->kids) {
        if (k->kwarg || k->dstar)
            nkw++;
        else
            pos.push_back(k);
    }
    // 泛型类（PEP 695）隐式继承 typing.Generic[T…]（_GenericAlias）
    bool has_gb = !e->tparams.empty();
    size_t nbases = pos.size() + (has_gb ? 1 : 0);
    // bases tuple：值放 dst+2..，NEWTUPLE 结果在 dst+1
    if (dst + 2 + (int)nbases + (nkw ? 6 : 0) > 250) {
        *fs->err = {e->line, "too many bases"};
        return 0;
    } // 含基址
    for (size_t i = 0; i < pos.size(); i++) {
        exp_to(fs, pos[i], dst + 2 + (int)i);
        if (err.msg.size())
            return 0;
        fs->nregs = dst + 3 + (int)i;
    }
    if (has_gb) {                              // 隐式基类占 dst+2+pos.size
        int gbreg = dst + 2 + (int)pos.size(); // 基类区从 dst+2 起，reg 在 0 显式基类时只到 dst+1
        fs->nregs = gbreg + 1;
        fs->emit(mk_iABx(OP_GETGLOBAL, gbreg, fs->kstr(fs->intern_c("__generic_base__"))));
        fs->emit(mk_iABC(OP_CALL, gbreg, 1, 0)); // gbreg = typing.Generic
        bool any_star = false;
        for (Node *tp : e->tparams)
            any_star = any_star || tp->star;
        int tp = gen_tp_tuple(*fs, e, any_star);          // tp = (T, …)（寄存器在 gbreg 之上）
        fs->emit(mk_iABC(OP_GETTABLE, gbreg, gbreg, tp)); // gbreg = Generic[T…]
        fs->nregs = gbreg + 1;
    }
    fs->emit(mk_iABC(OP_NEWTUPLE, dst + 1, (int)nbases, 0));
    if (fs->nregs < dst + 2)
        fs->nregs = dst + 2;
    // 关键字字典 kd（kd+1 值、kd+2 键）；没有关键字实参时不建，调用处传 None
    int kd = 0;
    if (nkw) {
        kd = dst + 2 + (int)pos.size();
        if (fs->nregs < kd + 3)
            fs->nregs = kd + 3; // 求值子表达式前先抬水位：临时位不得压过 kd+1/kd+2
        fs->emit(mk_iABC(OP_NEWDICT, kd, 0, 0));
        size_t kni = 0;
        for (Node *k : e->kids) {
            if (k->kwarg) {
                exp_to(fs, k, kd + 1);
                if (err.msg.size())
                    return 0;
                fs->emit(mk_iABx(OP_LOADK, kd + 2, fs->kstr(e->names[kni++])));
                fs->emit(mk_iABC(OP_DICT_INSERT, kd, kd + 2, kd + 1));
            } else if (k->dstar) {
                // **expr：经编译器辅助 __merge(dict, dict) 并入（实参须为 dict——__merge 自带校验）
                int mf = kd + 3;
                fs->nregs = mf + 3;
                exp_to(fs, k, kd + 1);
                if (err.msg.size())
                    return 0;
                fs->emit(mk_iABx(OP_GETGLOBAL, mf, fs->kstr(fs->intern_c("__merge"))));
                fs->emit(mk_iABC(OP_MOVE, mf + 1, kd, 0));
                fs->emit(mk_iABC(OP_MOVE, mf + 2, kd + 1, 0));
                fs->emit(mk_iABC(OP_CALL, mf, 3, 0));
            }
        }
        fs->nregs = kd + 1;
    }
    // call __create_class__(name, bases, dict, qualname, kwds)
    int f = fs->reg();
    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__create_class__"))));
    fs->emit(mk_iABx(OP_LOADK, f + 1, fs->kstr(e->str)));
    fs->emit(mk_iABC(OP_MOVE, f + 2, dst + 1, 0));
    fs->emit(mk_iABC(OP_MOVE, f + 3, dst, 0));
    fs->emit(mk_iABx(OP_LOADK, f + 4, fs->kstr(fs->intern_c((fn_qual_prefix(fs) + e->str->data).c_str()))));
    if (nkw)
        fs->emit(mk_iABC(OP_MOVE, f + 5, kd, 0));
    else
        fs->emit(mk_iABC(OP_LOADNIL, f + 5, 0, 0));
    fs->emit(mk_iABC(OP_CALL, f, 6, 0));
    fs->emit(mk_iABC(OP_MOVE, dst, f, 0));
    fs->nregs = f + 1;
    if (bind_name) {
        Node nm{};
        nm.kind = NK_Name;
        nm.str = e->str;
        nm.line = e->line;
        store_name(fs, &nm, dst);
    }
    return dst;
}

// ============ 推导式 ============

} // namespace pyl

// cg_func_class.cpp — def/lambda、注解、类型参数、class 与推导式代码生成

#include "codegen_internal.h"

namespace pyl {

// ============ def / lambda ============
void Codegen::scan_yield(Node *n, bool &found, bool ignore_await) {
    if (!n || found)
        return;
    GenGuard gg(exp_depth, &err, n->line); // 表达式树按树深递归——护栏见 GenGuard
    if (!gg.ok)
        return;
    if (n->kind == NK_Def || n->kind == NK_Lambda) {
        // 函数体是嵌套作用域，但参数默认值在定义处（外层函数）求值
        for (int i = 0; i < (int)n->ival && i < (int)n->kids.size(); i++)
            scan_yield(n->kids[i]->b, found, ignore_await);
        return;
    }
    if (n->kind == NK_Class) {
        // 类体是嵌套作用域，但基类与关键字参数在定义处（外层函数）求值
        for (Node *k : n->kids)
            scan_yield(k, found, ignore_await);
        return;
    }
    if (n->kind == NK_FStr) {
        for_each_fstr_sub(n, [&](Node *sub) { scan_yield(sub, found, ignore_await); });
        return;
    }
    if (n->kind == NK_Yield && !(ignore_await && n->op == 2)) {
        found = true;
        return;
    }
    if (n->kind == NK_If) {
        // elif 链按迭代展开：2000 级 elif 不应按递归深度计（否则误触 GEN_MAX_DEPTH）
        Node *cur = n;
        while (cur && cur->kind == NK_If && !found) {
            scan_yield(cur->a, found, ignore_await);
            for (Node *k : cur->kids)
                scan_yield(k, found, ignore_await);
            cur = cur->c;
        }
        if (cur && !found)
            scan_yield(cur, found, ignore_await); // else 块/单语句
        return;
    }
    scan_yield(n->a, found, ignore_await);
    scan_yield(n->b, found, ignore_await);
    scan_yield(n->c, found, ignore_await);
    scan_yield(n->d, found, ignore_await);
    for (Node *k : n->kids)
        scan_yield(k, found, ignore_await);
}

// 限定名前缀（CPython __qualname__ 同型）：fs 的子项名字前面要接的串。
std::string Codegen::fn_qual_prefix(const FnState *fs) {
    if (!fs || !fs->prev)
        return std::string(); // 模块层
    std::string own = fn_qual_prefix(fs->prev);
    if (!fs->name)
        return own; // 匿名层（类型参数包装、thunk）：不贡献层级
    own += fs->name->data;
    return own + (fs->is_class_body ? "." : ".<locals>.");
}

// 跳转线程化（item 7）：把"跳到 JMP"的链收直。只改跳转操作数、不删指令——
// 行表/列表/异常表/局部变量区间全部保持原下标，无重映射负担。
void Codegen::thread_jumps(std::vector<Instruction> &code) {
    const int64_t n = (int64_t)code.size();
    for (int64_t i = 0; i < n; i++) {
        Op op = (Op)i_op(code[(size_t)i]);
        int32_t off;
        if (op == OP_JMP)
            off = i_sj(code[(size_t)i]);
        else if (op == OP_JMPF || op == OP_JMPT || op == OP_FORPREP)
            off = i_sbx(code[(size_t)i]);
        else
            continue;
        int64_t orig = i + 1 + off;
        int64_t t = orig;
        for (int guard = 0; guard < 64; guard++) { // 连跳收直（自环/环链安全退出）
            if (t < 0 || t >= n)
                break;
            Instruction ti = code[(size_t)t];
            if (i_op(ti) != OP_JMP)
                break;
            int64_t t2 = t + 1 + i_sj(ti);
            if (t2 == t)
                break;
            t = t2;
        }
        if (t == orig)
            continue;
        int64_t noff = t - i - 1;
        if (op == OP_JMP) {
            if (noff < -(1ll << 24) || noff >= (1ll << 24))
                continue;
            code[(size_t)i] = mk_iJ(OP_JMP, (int32_t)noff);
        } else {
            if (noff < -SBX_BIAS || noff > SBX_BIAS + 1)
                continue;
            code[(size_t)i] = mk_iAsBx(op, (int)i_a(code[(size_t)i]), (int32_t)noff);
        }
    }
}

Proto *Codegen::finish_proto(FnState *fs, const char *name_c, int npos, Node *vararg, Node *kwarg,
                             std::vector<Str *> &param_names, std::vector<Str *> &kwonly_names, int nposonly) {
    // nposonly：param_names 里开头几个是仅位置的（`/` 之前；PEP 570）
    peephole(fs);
    if (fs->err && !fs->err->msg.empty())
        return nullptr;
    thread_jumps(fs->code);
    Str *qual = nullptr;
    if (fs->name && fs->prev)
        qual = pyl_str_c(fs->vm, (fn_qual_prefix(fs->prev) + fs->name->data).c_str());
    // 窄字段上界：原先直接强转截断——子函数 / try 块超过 65535 个只标记前 65535 个（多出来的不被 GC 标记，OP_CLOSURE
    // 仍会访问 ⇒ UAF）
    if (fs->protos.size() > 0xFFFF || fs->tryb.size() > 0xFFFF || param_names.size() > 255 ||
        kwonly_names.size() > 255 || npos < 0 || npos > 255) {
        *fs->err = {fs->cur_line, "too many nested functions, try blocks or parameters in one function"};
        return nullptr;
    }
    Proto *p = (Proto *)gc_alloc(fs->vm, T_PROTO, sizeof(Proto));
    memset((char *)p + sizeof(GCObject), 0, sizeof(Proto) - sizeof(GCObject));
    p->name = name_c ? pyl_str_c(fs->vm, name_c) : nullptr;
    if (p->name)
        gc_barrier(fs->vm, (GCObject *)p, v_ptrv(p->name));
    p->source = fs->source;
    if (p->source)
        gc_barrier(fs->vm, (GCObject *)p, v_ptrv(p->source));
    p->module_name = nullptr;
    p->doc = fs->doc;
    if (p->doc)
        gc_barrier(fs->vm, (GCObject *)p, v_ptrv(p->doc));
    p->qualname = qual;
    if (p->qualname)
        gc_barrier(fs->vm, (GCObject *)p, v_ptrv(p->qualname));
    p->first_line = fs->first_line;
    p->annot = fs->annot;
    if (p->annot)
        gc_barrier(fs->vm, (GCObject *)p, v_ptrv(p->annot));
    p->code = (Instruction *)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->code.size() + 1) * sizeof(Instruction));
    if (!p->code) {
        *fs->err = {fs->cur_line, "out of memory"};
        return nullptr;
    }
    p->ncode = (uint32_t)fs->code.size();
    memcpy(p->code, fs->code.data(), fs->code.size() * sizeof(Instruction));
    p->lines = (uint32_t *)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->lines.size() + 1) * sizeof(uint32_t));
    if (!p->lines) {
        *fs->err = {fs->cur_line, "out of memory"};
        return nullptr;
    }
    memcpy(p->lines, fs->lines.data(), fs->lines.size() * sizeof(uint32_t));
    // 列号表（诊断；仅源码编译路径存在——.plc 反序列化侧恒 nullptr，运行时须判空）
    if (!fs->cols.empty()) {
        p->cols = (uint16_t *)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->cols.size() + 1) * sizeof(uint16_t));
        if (!p->cols) {
            *fs->err = {fs->cur_line, "out of memory"};
            return nullptr;
        }
        memcpy(p->cols, fs->cols.data(), fs->cols.size() * sizeof(uint16_t));
    }
    p->k = (Value *)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->k.size() + 1) * sizeof(Value));
    if (!p->k) {
        *fs->err = {fs->cur_line, "out of memory"};
        return nullptr;
    }
    p->nk = (uint32_t)fs->k.size();
    memcpy(p->k, fs->k.data(), fs->k.size() * sizeof(Value));
    // 编译可能在 GCS_SWEEP 内进行（import/eval 在清扫窗口里跑脚本）：Proto 为 OLD，常量里的
    // BigInt/元组等可搬类型是幼年——逐项登记 OLD→幼年边（精确记忆集后必需）。
    for (size_t ki = 0; ki < fs->k.size(); ki++)
        gc_barrier(fs->vm, (GCObject *)p, p->k[ki]);
    if (fs->protos.size() > 0xFFFFu) {
        *fs->err = {fs->cur_line, "too many nested functions"};
        return nullptr;
    }
    p->protos = (Proto **)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->protos.size() + 1) * sizeof(Proto *));
    if (!p->protos) {
        *fs->err = {fs->cur_line, "out of memory"};
        return nullptr;
    }
    p->nprotos = (uint16_t)fs->protos.size();
    memcpy(p->protos, fs->protos.data(), fs->protos.size() * sizeof(Proto *));
    for (uint16_t pi = 0; pi < p->nprotos; pi++) {
        if (p->protos[pi])
            gc_barrier(fs->vm, (GCObject *)p, v_ptrv(p->protos[pi]));
    }
    if (fs->upvals.size() + 1 > 255) {
        *fs->err = {fs->cur_line, "too many upvalues"};
        return nullptr;
    } // 防 uint8 截断
    Str *env_name = fs->intern_c("<env>");
    p->upvals = (UpvalDesc *)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->upvals.size() + 1) * sizeof(UpvalDesc));
    if (!p->upvals) {
        *fs->err = {fs->cur_line, "out of memory"};
        return nullptr;
    }
    p->upvals[0] = {env_name, 0, 0};
    if (env_name)
        gc_barrier(fs->vm, (GCObject *)p, v_ptrv(env_name));
    for (size_t i = 0; i < fs->upvals.size(); i++) {
        p->upvals[i + 1].name = fs->upvals[i].name;
        p->upvals[i + 1].instack = fs->upvals[i].instack;
        p->upvals[i + 1].idx = fs->upvals[i].idx;
        if (p->upvals[i + 1].name)
            gc_barrier(fs->vm, (GCObject *)p, v_ptrv(p->upvals[i + 1].name));
    }
    p->nupvals = (uint8_t)(fs->upvals.size() + 1); // env 0 号（全部填充完再写计数）
    p->param_names = (Str **)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (param_names.size() + 1) * sizeof(Str *));
    if (!p->param_names) {
        *fs->err = {fs->cur_line, "out of memory"};
        return nullptr;
    }
    p->nparam_names = (uint8_t)param_names.size();
    memcpy(p->param_names, param_names.data(), param_names.size() * sizeof(Str *));
    for (uint8_t i = 0; i < p->nparam_names; i++) {
        if (p->param_names[i])
            gc_barrier(fs->vm, (GCObject *)p, v_ptrv(p->param_names[i]));
    }
    p->kwonly_names = (Str **)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (kwonly_names.size() + 1) * sizeof(Str *));
    if (!p->kwonly_names) {
        *fs->err = {fs->cur_line, "out of memory"};
        return nullptr;
    }
    p->nkwonly = (uint8_t)kwonly_names.size();
    memcpy(p->kwonly_names, kwonly_names.data(), kwonly_names.size() * sizeof(Str *));
    for (uint8_t i = 0; i < p->nkwonly; i++) {
        if (p->kwonly_names[i])
            gc_barrier(fs->vm, (GCObject *)p, v_ptrv(p->kwonly_names[i]));
    }
    p->nposonly = (uint8_t)nposonly;
    // v18：局部变量调试信息。唯一名表按 locals 顺序去重；条目带寄存器与生效区间。
    // "@" 开头是编译器合成名（推导式 @iter0/@acc、默认值 thunk 前缀等），不属于用户局部——
    // 不暴露给 f_locals/co_varnames。
    {
        std::vector<Str *> vnames;
        std::vector<ProtoLocalVar> lvs;
        auto add_local = [&](const LocalVar &lv) {
            if (!lv.name || lv.name->len == 0 || lv.name->data[0] == '@')
                return;
            uint32_t vi = 0xFFFFFFFFu;
            for (uint32_t i = 0; i < vnames.size(); i++)
                if (vnames[i] == lv.name) {
                    vi = i;
                    break;
                }
            if (vi == 0xFFFFFFFFu) {
                vi = (uint32_t)vnames.size();
                vnames.push_back(lv.name);
            }
            ProtoLocalVar e;
            e.name = (uint16_t)vi;
            e.reg = lv.reg;
            e.start = lv.start;
            e.end = lv.end == 0xFFFFFFFFu ? (uint32_t)fs->code.size() : lv.end;
            lvs.push_back(e);
        };
        for (const LocalVar &lv : fs->locals)
            add_local(lv);
        for (const LocalVar &lv : fs->extra_locals)
            add_local(lv);
        // Proto::nvarnames/nlocalvars 是 uint16（调试信息段与 .plc 格式口径）：超限必须报错，
        // 截断会让唯一名表尾部漏标（GC 泄漏）且 ProtoLocalVar::name 索引错位。
        if (vnames.size() > 0xFFFFu || lvs.size() > 0xFFFFu) {
            *fs->err = {fs->cur_line, "too many local variables"};
            return nullptr;
        }
        if (!vnames.empty()) {
            p->varnames = (Str **)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, vnames.size() * sizeof(Str *));
            if (!p->varnames) {
                *fs->err = {fs->cur_line, "out of memory"};
                return nullptr;
            }
            memcpy(p->varnames, vnames.data(), vnames.size() * sizeof(Str *));
            p->nvarnames = (uint16_t)vnames.size();
            for (uint16_t vi = 0; vi < p->nvarnames; vi++) {
                if (p->varnames[vi])
                    gc_barrier(fs->vm, (GCObject *)p, v_ptrv(p->varnames[vi]));
            }
        }
        if (!lvs.empty()) {
            p->localvars =
                (ProtoLocalVar *)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, lvs.size() * sizeof(ProtoLocalVar));
            if (!p->localvars) {
                *fs->err = {fs->cur_line, "out of memory"};
                return nullptr;
            }
            memcpy(p->localvars, lvs.data(), lvs.size() * sizeof(ProtoLocalVar));
            p->nlocalvars = (uint16_t)lvs.size();
        }
    }
    if (fs->tryb.size() > 0xFFFFu) {
        *fs->err = {fs->cur_line, "too many try blocks"};
        return nullptr;
    }
    p->tryb = (TryBlock *)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->tryb.size() + 1) * sizeof(TryBlock));
    if (!p->tryb) {
        *fs->err = {fs->cur_line, "out of memory"};
        return nullptr;
    }
    p->ntry = (uint16_t)fs->tryb.size();
    for (size_t i = 0; i < fs->tryb.size(); i++) {
        p->tryb[i].start = fs->tryb[i].start;
        p->tryb[i].end = fs->tryb[i].end;
        p->tryb[i].handler = fs->tryb[i].handler;
        p->tryb[i].depth = fs->tryb[i].depth;
        p->tryb[i].hend = fs->tryb[i].hend;
    }
    p->numparams = (uint8_t)npos;
    p->is_vararg = vararg ? 1 : 0;
    p->has_kwargs = kwarg ? 1 : 0;
    int extra = (vararg ? 1 : 0) + (kwarg ? 1 : 0) + (int)kwonly_names.size();
    int ms = fs->nregs.peak > npos + extra ? fs->nregs.peak : npos + extra + 2;
    // 字节码反推的寄存器上界：水位峰值漏抬的 "f + k" 直写与 try 异常槽一并覆盖
    int code_hi = pyl_code_reg_bound(fs->code.data(), (uint32_t)fs->code.size());
    for (const TryGen &tg : fs->tryb)
        if ((int)tg.depth + 1 > code_hi)
            code_hi = (int)tg.depth + 1;
    if (code_hi > ms)
        ms = code_hi;
    if (ms < 4)
        ms = 4;
    // 帧大小上限 250（寄存器是 8 位操作数）：原先超了静默夹到 250——形参多时帧顶越过 maxstack，VM 按被夹小的 frame_top
    // 清窗 / 扩栈，写越帧。
    if (ms > 250) {
        *fs->err = {fs->cur_line, "too many registers (frame too large: too many parameters?)"};
        return nullptr;
    }
    p->maxstack = (uint8_t)ms;
    p->flags = fs->flags;
    return p;
}

// 延迟求值 thunk：表达式编译为无参闭包，留给取值方决定何时调用（PEP 649 注解、PEP 695 类型参数的
// 上界/默认值与类型别名右值）。def/lambda 的参数默认值不走这里——它们在定义处就地求值一次（见 gen_def）。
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
        for (int i = nparams_total; i < (int)e->kids.size(); i++) {
            bool hy = false;
            scan_yield(e->kids[i], hy, true); // 忽略 await：只有真实 yield 才是异步生成器
            if (hy) {
                child.async_gen = true;
                child.flags |= PF_ASYNCGEN;
                break;
            }
        }
    }

    std::set<Str *> bound, gdecl, nldecl;
    std::vector<Str *> order;
    // OOM 异常路径的局部容器析构由栈展开执行，CxxGuard 仅做幂等兜底（审计-11 H14c）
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
    for (int i = nparams_total; i < (int)e->kids.size(); i++)
        scan_yield(e->kids[i], has_yield);
    if (has_yield)
        child.flags |= PF_GENERATOR;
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
        for (int i = nparams_total; i < (int)e->kids.size(); i++)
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
                int r = exp(fs, pa->b);
                if (err.msg.size())
                    return 0;
                fs->emit(mk_iABC(OP_LIST_APPEND, dl, r, 0));
                fs->nregs = r; // 临时寄存器回收：下一默认值复用（审计-11 M10）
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
            int r = exp(fs, pa->b);
            if (err.msg.size())
                return 0;
            fs->emit(mk_iABC(OP_LIST_APPEND, dl, r, 0));
            fs->nregs = r; // 临时寄存器回收（审计-11 M10）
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

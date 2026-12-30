// cg_proto.cpp — 生成器扫描、跳转穿线与 Proto 组装
#include "codegen_internal.h"

namespace pyl {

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

} // namespace pyl

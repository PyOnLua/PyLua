// cg_driver.cpp — 顶层编译入口 pyl_compile/pyl_repl_is_expr 与反汇编

#include "codegen_internal.h"

namespace pyl {

int pyl_inst_reg_hi(Instruction inst) {
    int a = i_a(inst), b = i_b(inst), c = i_c(inst);
    auto mx = [](int x, int y) { return x > y ? x : y; };
    switch ((Op)i_op(inst)) {
    case OP_JMP:
    case OP_EXTEND: // 无寄存器操作数
        return 0;
    case OP_LOADK:
    case OP_LOADI:
    case OP_LOADTRUE:
    case OP_GETGLOBAL:
    case OP_SETGLOBAL:
    case OP_GETUPVAL:
    case OP_SETUPVAL:
    case OP_CLOSURE:
    case OP_RETURN:
    case OP_JMPF:
    case OP_JMPT:
    case OP_ADDI:
    case OP_SUBI:
    case OP_MULI:
    case OP_IADDI:
    case OP_ISUBI:
    case OP_IMULI:
        return a + 1;
    case OP_LOADNIL: {
        // 区间清零：B=count（0=旧字节码的单寄存器形态）
        int cnt = b ? b : 1;
        return a + cnt;
    }
    case OP_FORPREP:
        return a + 3;
    case OP_FORLOOP:
    case OP_FORLOOP_II:
    case OP_FORLOOP_LIST:
    case OP_FORLOOP_TUPLE:
        return mx(a + 2, b) + 1;
    case OP_UNPACK_SEQUENCE:
        if (i_k(inst)) { // k=1：星号解包，C=before|after<<4
            int before = c & 0x0F, after = (c >> 4) & 0x0F;
            return mx(a + before + 1 + after, b) + 1;
        }
        return mx(a + c, b) + 1; // k=0：顺序解包，A=目标基址，B=源，C=元素数
    case OP_MISC: {
        switch ((MiscSub)c) {
        case MISC_NEWSET:
            return a + 1; // B=元素数预留提示（非寄存器）
        case MISC_SET_INSERT:
            return mx(a, b) + 1;
        case MISC_RAISE:
            return (i_k(inst) ? mx(a, b) : a) + 1;
        case MISC_RERAISE:
        case MISC_YIELD:
        case MISC_RESUMEVAL:
        case MISC_CLOSE:
            return a + 1;
        case MISC_YIELD_FROM: // A=it 基址，连续使用 A..A+3（it/sendv/result/alive）
            return a + 4;
        default:
            return a + 1;
        }
    }
    case OP_TRYGETFIELD:
        if (i_k(inst)) // k=1：表键形态，C=键寄存器
            return mx(mx(a, b), c) + 1;
        return mx(a, b) + 1; // k=0：属性名常量低位，不是寄存器
    case OP_MOVE:
    case OP_GETFIELD:
    case OP_SETFIELD:
    case OP_NEG:
    case OP_BNOT:
    case OP_NOT:
    case OP_LEN:
    case OP_ISNONE:
    case OP_GETITER:
    case OP_FORITER:
    case OP_FORITER_LIST:
    case OP_FORITER_TUPLE:
    case OP_FORITER_STR:
    case OP_FORITER_BYTES:
    case OP_FORITER_BYTEARRAY:
    case OP_FORITER_SPEC: // C=子类型（非寄存器）
    case OP_SETDEF:
    case OP_LIST_APPEND:
    case OP_TOSTR:
        return mx(a, b) + 1;
    case OP_SELF:
        return mx(a + 1, b) + 1;
    case OP_SLICE_GET:
        return mx(a + 3, b) + 1;
    case OP_CALL_KW: {
        int minb = i_k(inst) ? 1 : 0;
        return a + (b > minb ? b : minb) + 1; // A=callee 基址，B=callee 后总槽数
    }
    case OP_ADDK:
    case OP_SUBK:
    case OP_MULK:
    case OP_DIVK:
    case OP_IDIVK:
    case OP_MODK:
    case OP_BANDK:
    case OP_BORK:
    case OP_BXORK:
    case OP_SHLK:
    case OP_SHRK:
    case OP_ISEQK:
    case OP_ISNEK:
    case OP_ISLTK:
    case OP_ISLEK:
    case OP_ISGTK:
    case OP_ISGEK:
        return mx(a, b) + 1; // C|k<<8 是常量池下标，不是寄存器
    case OP_CALL_GLOBAL: {
        int minb = 1;
        return mx(a + (b > minb ? b : minb), 0);
    }
    case OP_NEWLIST:
    case OP_NEWTUPLE:
        return a + b + 1;
    case OP_NEWDICT:
        return a + 2 * b + 1;
    case OP_CALL:
    case OP_CALL_PY_EXACT:
    case OP_CALL_NATIVE_FAST: {
        int minb = i_k(inst) ? 2 : 1;
        return a + (b > minb ? b : minb); // C 为调用点 IC 槽下标（非寄存器）
    }
    case OP_TAILCALL: {
        int minb = i_k(inst) ? 2 : 1;
        return mx(a + (b > minb ? b : minb), c);
    }
    case OP_CALL_LIST:
        return mx(mx(a, b) + 1, c);
    case OP_CONCAT:
        return mx(a, mx(b, c)) + 1; // 源区间 [B, C]
    default:
        return mx(mx(a, b), c) + 1;
    }
}
int pyl_code_reg_bound(const Instruction *code, uint32_t n) {
    int hi = 0;
    for (uint32_t i = 0; i < n; i++) {
        int h = pyl_inst_reg_hi(code[i]);
        if (h > hi)
            hi = h;
    }
    return hi;
}

// ============ 顶层 ============
Proto *Codegen::compile_toplevel(Node *mod, const char *modname) {
    FnState fs(vm);
    fs.err = &err;
    fs.chunkname = chunkname;
    fs.source = pyl_str_c(vm, chunkname);
    fs.name = nullptr;
    fs.is_class_body = false;
    std::set<Str *> bound, gdecl, nldecl;
    std::vector<Str *> order;
    collect_bound(mod, bound, gdecl, nldecl, order);
    // 模块顶层：nonlocal 无外层函数作用域可绑定（审计-11 M11）
    if (!nldecl.empty()) {
        err = {1, "nonlocal declaration not allowed at module level"};
        return nullptr;
    }
    fs.bound = bound;
    // 模块顶层：一切绑定即全局（无局部寄存器）；全局声明并入
    for (Str *s : order)
        fs.global_decl.insert(s);
    for (Str *s : gdecl)
        fs.global_decl.insert(s);
    fs.nregs = 0;
    for (Node *s : mod->kids) {
        stmt(&fs, s);
        if (err.msg.size())
            return nullptr;
        fs.nregs = (int)fs.locals.size();
    }
    int nr = fs.reg();
    fs.emit(mk_iABC(OP_LOADNIL, nr, 0, 0));
    fs.emit(mk_iABC(OP_RETURN, nr, 0, 0));
    std::vector<Str *> no_params;
    std::vector<Str *> no_kwonly;
    Proto *p = finish_proto(&fs, "<module>", 0, nullptr, nullptr, no_params, no_kwonly);
    if (!p)
        return nullptr;
    if (p->flags & PF_GENERATOR) { // 模块级 yield/await：整脚本会被当生成器静默不执行
        err = {fs.cur_line, "yield/await outside function"};
        return nullptr;
    }
    p->module_name = pyl_str_c(vm, modname);
    if (p->module_name)
        gc_barrier(vm, (GCObject *)p, v_ptrv(p->module_name));
    return p;
}

// ============ 入口 ============
// 源码换行归一：CPython 读源码按通用换行规则把 \r\n 与孤立的\r 一律当 \n——三引号串里、串内续行里的也一样。
struct SrcNewlineNorm {
    std::string buf;
    SrcNewlineNorm(const char *&src, uint32_t &len) {
        if (!src || !memchr(src, '\r', len))
            return;
        buf.reserve(len);
        for (uint32_t i = 0; i < len; i++) {
            if (src[i] == '\r') {
                buf.push_back('\n');
                if (i + 1 < len && src[i + 1] == '\n')
                    i++;
            } else {
                buf.push_back(src[i]);
            }
        }
        src = buf.data();
        len = (uint32_t)buf.size();
    }
};

// REPL 判定：buf 是否为"单个表达式"（顶层仅一条 ExprStmt，非赋值/语句块）
bool pyl_repl_is_expr(VM &vm, const char *src, uint32_t len, const char *chunkname) {
    Parser::depth = 0; // 上次编译若被 OOM 异常打断
    vm.gc.freeze++;
    // 【审计 P2 2026-11-22】OOM 异常 先解冻再重抛（同 pyl_compile；词法驻留分配）
    try {
        SrcNewlineNorm norm(src, len);
        Lexer lex(vm, src, len, chunkname ? chunkname : "<string>");
        std::vector<Token> toks = lex.run();
        bool ok = !toks.empty() && lex.err.msg.empty();
        if (ok) {
            NodeArena arena;
            Parser ps(vm, std::move(toks), arena, chunkname);
            Node *mod = ps.parse_module();
            ok = mod != nullptr && ps.err.msg.empty() && mod->kids.size() == 1 && mod->kids[0]->kind == NK_ExprStmt;
        }
        vm.gc.freeze--;
        return ok;
    } catch (const PylThrown &) {
        vm.compile_roots_n = 0;
        vm.gc.freeze--;
        throw;
    } catch (...) {
        // 非 PylThrown（词法/解析期 std::bad_alloc 等）：同一收口，绝不让 freeze 永久 +1
        vm.compile_roots_n = 0;
        vm.gc.freeze--;
        throw;
    }
}

// 语法错误诊断：line[:col] + 源码行回显 + 脱字符（col=0 时只出行号）
static void syn_diag(VM &vm, const char *src, uint32_t srclen, const char *chunk, uint32_t line, uint32_t col,
                     const std::string &msg) {
    FILE *out = vm.errout ? vm.errout : stderr; // errout 未初始化时不得把 nullptr 传给 fprintf（L5）
    if (col)
        fprintf(out, "  File \"%s\", line %u, col %u\n", chunk, line, col);
    else
        fprintf(out, "  File \"%s\", line %u\n", chunk, line);
    char lbuf[220];
    if (line > 0 && pyl_diag_extract_line(src, srclen, line, lbuf, sizeof(lbuf))) {
        uint32_t pad = col ? col - 1 : 0;
        if (pad > 199)
            pad = 199;
        fprintf(out, "    %s\n    %*s^\n", lbuf, (int)pad, "");
    }
    fprintf(out, "    SyntaxError: %s\n", msg.c_str());
}

Proto *pyl_compile(VM &vm, const char *src, uint32_t len, const char *chunkname, const char *modname,
                   bool allow_top_return, bool strip) {
    Parser::depth = 0; // 上次编译若被 OOM 异常打断
    const char *chunk = chunkname ? chunkname : "<string>";
    // 【审计 P2 2026-11-22】每次编译复位 compile_roots
    vm.compile_roots_n = 0;
    vm.gc.freeze++;
    // 【审计 P2 2026-11-22】编译期唯一异常 源=OOM MemoryError：曾跳过 freeze--→ 该 VM 永久禁 GC（无界增长）。
    try {
        SrcNewlineNorm norm(src, len);
        Lexer lex(vm, src, len, chunk);
        std::vector<Token> toks = lex.run();
        if (lex.err.msg.size()) {
            vm.gc.freeze--;
            syn_diag(vm, src, len, chunk, lex.err.line, lex.err_col ? lex.err_col : lex.tok_col(), lex.err.msg);
            return nullptr;
        }
        NodeArena arena;
        Parser ps(vm, std::move(toks), arena, chunkname, src, len, allow_top_return, strip);
        Node *mod = ps.parse_module();
        // 吞错族根治——子解析失败但语句节点非空返回（如 return *）时 err 已置位
        if (!mod || ps.err.msg.size()) {
            vm.compile_roots_n = 0;
            vm.gc.freeze--;
            // 列取失败点 token（错误路径即时返回，ps.p 即停在该 token）
            uint32_t pcol = 0;
            if (!ps.toks.empty())
                pcol = ps.toks[ps.p < ps.toks.size() ? ps.p : ps.toks.size() - 1].col;
            syn_diag(vm, src, len, chunk, ps.err.line, pcol, ps.err.msg);
            return nullptr;
        }
        Codegen cg(vm, arena, chunk);
        Proto *p = cg.compile_toplevel(mod, modname ? modname : "__main__");
        if (!p || cg.err.msg.size()) {
            vm.compile_roots_n = 0;
            vm.gc.freeze--;
            syn_diag(vm, src, len, chunk, cg.err.line, 0, cg.err.msg); // codegen 错误仅行号
            return nullptr;
        }
        vm.compile_roots_n = 0;
        vm.gc.freeze--;
        return p;
    } catch (const PylThrown &) {
        vm.compile_roots_n = 0;
        vm.gc.freeze--;
        throw;
    } catch (...) {
        // 非 PylThrown：同一收口（编译期 std::bad_alloc 曾使 gc.freeze 永久 +1）。
        vm.compile_roots_n = 0;
        vm.gc.freeze--;
        throw;
    }
}

// ============ 反汇编 ============
void pyl_dump_proto(Proto *p, FILE *f, int indent) {
    for (int i = 0; i < indent; i++)
        fputc(' ', f);
    fprintf(f, "%s params=%d vararg=%d kwargs=%d upvals=%d maxstack=%d flags=0x%x code=%u\n",
            p->name ? p->name->data : "<module>", p->numparams, p->is_vararg, p->has_kwargs, p->nupvals, p->maxstack,
            p->flags, p->ncode);
    for (uint32_t i = 0; i < p->nk; i++) {
        for (int q = 0; q < indent + 2; q++)
            fputc(' ', f);
        Value v = p->k[i];
        if (v == VAL_UNDEF)
            fprintf(f, "k[%u] = <undef>\n", i);
        else if (v_is_int(v))
            fprintf(f, "k[%u] = %lld\n", i, (long long)v_int(v));
        else if (v_is_double(v))
            fprintf(f, "k[%u] = %g\n", i, v_dbl(v));
        else if (v_is_ptr(v) && v_ptr(v)->tt == T_STR)
            fprintf(f, "k[%u] = \"%s\"\n", i, ((Str *)v_ptr(v))->data);
        else
            fprintf(f, "k[%u] = <obj>\n", i);
    }
    for (uint32_t i = 0; i < p->ncode; i++) {
        Instruction inst = p->code[i];
        Op op = (Op)i_op(inst);
        uint32_t ln = p->lines ? p->lines[i] : 0;
        for (int q = 0; q < indent + 2; q++)
            fputc(' ', f);
        switch (op) {
        case OP_JMP:
            fprintf(f, "%4u  L%-4u %-12s sJ=%-6d (-> %lld)\n", i, ln, op_name(op), (int)i_sj(inst),
                    (long long)i + 1 + i_sj(inst));
            break;
        case OP_LOADK:
        case OP_GETGLOBAL:
        case OP_SETGLOBAL:
        case OP_CLOSURE:
            fprintf(f, "%4u  L%-4u %-12s A=%-3d Bx=%-6u\n", i, ln, op_name(op), (int)i_a(inst), (unsigned)i_bx(inst));
            break;
        case OP_JMPF:
        case OP_JMPT:
        case OP_FORPREP:
            fprintf(f, "%4u  L%-4u %-12s A=%-3d sBx=%-6d (-> %lld)\n", i, ln, op_name(op), (int)i_a(inst),
                    (int)i_sbx(inst), (long long)i + 1 + i_sbx(inst));
            break;
        case OP_LOADI:
        case OP_ADDI:
        case OP_SUBI:
        case OP_MULI:
        case OP_IADDI:
        case OP_ISUBI:
        case OP_IMULI:
            fprintf(f, "%4u  L%-4u %-12s A=%-3d sBx=%-6d\n", i, ln, op_name(op), (int)i_a(inst), (int)i_sbx(inst));
            break;
        default:
            fprintf(f, "%4u  L%-4u %-12s A=%-3d B=%-3d C=%-3d%s\n", i, ln, op_name(op), (int)i_a(inst), (int)i_b(inst),
                    (int)i_c(inst), i_k(inst) ? " k=1" : "");
            break;
        }
    }
    for (uint32_t i = 0; i < p->nprotos; i++)
        pyl_dump_proto(p->protos[i], f, indent + 4);
}

} // namespace pyl

// codegen_internal.h — src/compiler/cg_*.cpp 共享内部声明

#pragma once
#include "../pyl.h"
#include "ast.h"
#include "parser.h"
#include <algorithm>
#include <cstring>
#include <set>
#include <unordered_map>

namespace pyl {

struct CGError {
    uint32_t line = 0;
    std::string msg;
};

// 单条指令触及的寄存器上界（不含：返回最高寄存器下标 + 1；不触及寄存器返回 0）。

int pyl_inst_reg_hi(Instruction inst);
int pyl_code_reg_bound(const Instruction *code, uint32_t n);

struct UpvalGen {
    Str *name;
    uint8_t instack;
    uint8_t idx;
};
struct LocalVar {
    Str *name;
    uint8_t reg;
    bool captured;
    // 调试信息（.plc v18）：局部变量生效的指令区间。函数级局部与形参恒 [0, ncode)；
    // 内联推导式的循环变量只在推导式区间内生效（同名遮蔽外层局部）。
    uint32_t start = 0, end = 0xFFFFFFFFu;
};
struct TryGen {
    uint32_t start, end, handler;
    uint8_t depth;
    uint32_t hend;
};
struct LoopCtx {
    uint32_t cont_pc;
    std::vector<uint32_t> break_pcs;
};
struct FinallyCtx {
    Node *body = nullptr; // finally 块（内联副本）
    int with_local = -1;
    bool with_async = false;
    int loop_depth = 0;     // 压栈时的循环嵌套深度（fs->loops.size）：break/continue 只内联本循环内的层
    int try_group = -1;     // 本层收尾所属的 TryGen 组（跳转内联时须把该组当前开放区间切开）
    uint32_t with_line = 0; // with 管理器退出调用行号（CPython 归 with 语句行，非 body 末行/return 行）
    uint32_t with_col = 0;
};

// 寄存器水位：v 当前值，peak 历史高点（maxstack 依据——语句间复位不丢失高点），
// session 当前语句块内的峰值（语句结束按 [base, session) 清死槽；嵌套语句保存/恢复）
struct RegWater {
    int v = 0, peak = 0;
    int session = 0;
    operator int() const { return v; }
    RegWater &operator=(int x) {
        v = x;
        if (x > peak)
            peak = x;
        if (x > session)
            session = x;
        return *this;
    }
    int operator++(int) {
        int r = v++;
        if (v > peak)
            peak = v;
        if (v > session)
            session = v;
        return r;
    }
};

constexpr int GEN_MAX_DEPTH = 2000;
struct GenGuard {
    int &d;
    bool ok;
    GenGuard(int &d_, CGError *e, uint32_t line) : d(d_), ok(++d_ <= GEN_MAX_DEPTH) {
        if (!ok) {
            --d_;
            if (e && e->msg.empty())
                *e = {line, "expression or statement nested too deeply"};
        }
    }
    ~GenGuard() {
        if (ok)
            --d;
    }
};

struct FnState {
    VM &vm;
    FnState *prev = nullptr;
    std::vector<Instruction> code;
    std::vector<uint32_t> lines;
    std::vector<TryGen> tryb;
    // 同一 try 语句被跳转内联切开的多个保护区间共享 handler/hend：每个组存 TryGen 下标。
    std::vector<std::vector<size_t>> try_groups;
    // 当前发射点语义上仍处于保护中的 try 组栈（外→内）：跳转内联收尾链前统一关闭、
    // 发完整链后按外→内重开，避免收尾体落进内层 try/except（审计-16 H9）。
    std::vector<size_t> active_try_groups;
    std::vector<Value> k;
    std::vector<Proto *> protos;
    std::vector<UpvalGen> upvals; // env 固定 0 号
    std::vector<LocalVar> locals;
    // 已退出作用域但仍需保留调试信息的局部（内联推导式循环变量）：从 locals 弹出后转存于此，
    // finish_proto 一并写入 varnames/localvars（区间已回填，作用域外不可见）。
    std::vector<LocalVar> extra_locals;
    std::set<Str *> bound;
    std::set<Str *> global_decl, nonlocal_decl;
    // 类体已赋值局部名（类体 LOAD_NAME 语义：类命名空间未赋值的局部名回退全局/闭包）
    std::set<Str *> class_assigned;
    bool async_gen = false; // async def + yield：用户 yield 需打 __agv__ 标记（路线 A）
    bool is_class_body = false;
    bool ann_thunk = false;
    bool tp_wrapper = false;
    int compr_depth = 0;
    Str *name = nullptr;
    RegWater nregs;
    uint32_t cur_line = 1;
    uint16_t cur_col = 1; // 诊断列（与 lines 平行压 cols；见 Proto.cols）
    std::vector<uint16_t> cols;
    uint32_t flags = 0;
    std::vector<LoopCtx> loops;
    std::vector<FinallyCtx> finallies;
    // 常量池去重索引：池 ≥64 项才建（O(nk²) 只在 typing.pyl 这类大池函数上发生；小函数保持零分配线性）。
    std::unordered_map<uint64_t, uint32_t> kmap;
    bool kmap_on = false;
    int try_depth = 0;
    Str *annot = nullptr;
    std::vector<int> exc_regs; // 当前异常值寄存器栈（bare raise 用）
    CGError *err = nullptr;
    Str *doc = nullptr;      // 函数文档串（Node.doc → Proto.doc）
    uint32_t first_line = 0; // def/class 语句所在行（→ Proto.first_line；指令行号表首项是体首语句行，不能用）
    const char *chunkname = "";
    Str *source = nullptr;

    FnState(VM &v) : vm(v) {}

    // GC 安全点不占据独立字节码：由解释器各重入/分配 handler 尾部的
    // gc_safepoint_blocked 轮询承接（每实例一次），回边 poll 是 JMP(back)/
    // FORLOOP 的指令属性。
    void raw_emit(Instruction i) {
        code.push_back(i);
        lines.push_back(cur_line);
        cols.push_back(cur_col);
    }
    uint32_t emit(Instruction i) {
        raw_emit(i);
        return (uint32_t)code.size() - 1;
    }
    uint32_t here() const { return (uint32_t)code.size(); }
    void set_sbx(uint32_t at, Op op, int a, int32_t sbx) {
        if (sbx < -65535 || sbx > 65536) {
            if (err && err->msg.empty())
                *err = {cur_line, "jump offset out of range (function too large)"};
            return;
        }
        code[at] = mk_iAsBx(op, a, sbx);
    }
    int reg() {
        if (nregs >= 250) {
            *err = {cur_line, "too many registers"};
            return 249;
        }
        return nregs++;
    }
    bool reserve_span(int base, int span, uint32_t line) {
        if (base < 0 || span < 0 || base + span > 250) {
            if (err && err->msg.empty())
                *err = {line, "too many registers"};
            return false;
        }
        if (base + span > nregs)
            nregs = base + span;
        return true;
    }
    bool check_span(int base, int span, uint32_t line) {
        if (base < 0 || span < 0 || base + span > 250) {
            if (err && err->msg.empty())
                *err = {line, "too many registers"};
            return false;
        }
        if (base + span > nregs.peak)
            nregs.peak = base + span;
        if (base + span > nregs.session)
            nregs.session = base + span;
        return true;
    }
    int kconst(Value v) {
        if (kmap_on) {
            auto it = kmap.find((uint64_t)v);
            if (it != kmap.end())
                return (int)it->second;
        } else {
            for (uint32_t i = 0; i < k.size(); i++) {
                if (v_is_ptr(v)) {
                    if (k[i] == v)
                        return (int)i;
                } else if (k[i] == v)
                    return (int)i;
            }
        }
        if (k.size() >= 0x1FFFF) {
            *err = {cur_line, "too many constants"};
            return 0;
        }
        if (!kmap_on && k.size() >= 64) { // 阈值建索引：回填既有项
            kmap_on = true;
            for (uint32_t i = 0; i < k.size(); i++)
                kmap[(uint64_t)k[i]] = i;
        }
        k.push_back(v);
        if (kmap_on)
            kmap[(uint64_t)v] = (uint32_t)(k.size() - 1);
        return (int)k.size() - 1;
    }
    int kstr(Str *s) { return kconst(v_ptrv(s)); }
    // 属性指令名字常量：kstr8 已退役
    uint32_t kname_op(Op op, int a, int b, Str *s) {
        int kx = kstr(s);
        int low = kx & 0xFF, high = kx >> 8;
        if (high >= 0x100) { // kx > 0xFFFF：9 位高位拆两字节（理论路径；常量池上限 0x1FFFF）
            emit(mk_iABC(OP_EXTEND, 0, 0, (high >> 8) & 0xFF));
            emit(mk_iABC(OP_EXTEND, 0, 0, high & 0xFF));
        } else if (high) {
            emit(mk_iABC(OP_EXTEND, 0, 0, high));
        }
        return emit(mk_iABC(op, a, b, low));
    }
    int kint(int64_t i) { return kconst(pyl_int(vm, i)); }
    LocalVar *find_local(Str *name) {
        for (int i = (int)locals.size() - 1; i >= 0; i--)
            if (locals[i].name == name)
                return &locals[i];
        return nullptr;
    }
    Str *intern_c(const char *s) { return pyl_str_c(vm, s); }
};

void peephole(FnState *fs);

struct Codegen {
    VM &vm;
    NodeArena &arena;
    NodeArena sub_arena; // f-string 子表达式解析区：随编译单元析构（thread_local 版会永不释放）
    std::unordered_map<const std::string *, Node *> fstr_cache; // FStrPart.expr → 解析一次复用
    const char *chunkname;
    CGError err;
    int compr_counter = 0;
    int exp_depth = 0;   // exp / scan_yield 的递归深度（GenGuard）
    int stmt_depth = 0;  // stmt 的递归深度（与表达式分开计：elif 链的层数不该被条件表达式的几层挤占）
    int bound_depth = 0; // collect_bound 递归深度
    int fstr_depth = 0;  // 嵌套 f-string 子表达式编译/分析深度（防绕过 Parser::MAX_NEST 栈溢出）
    static constexpr int FSTR_MAX_DEPTH = 64;

    Codegen(VM &v, NodeArena &ar, const char *name) : vm(v), arena(ar), chunkname(name) {}

    struct Res {
        enum K { LOCAL, UPVAL, GLOBAL } k;
        int idx;
    };
    template <class F> void for_each_fstr_sub(Node *e, F &&f) {
        // 格式说明（spec）内也可嵌套 {...} 子表达式（如 f"{x:{width}.{prec}}"）：
        // 作用域分析须同样下钻，否则其中海象泄漏/推导式/await 检查全部绕过（M9）。
        auto scan_spec = [&](auto &&self, const std::string &sp, int spec_depth) -> void {
            if (spec_depth >= 32) {
                if (err.msg.empty())
                    err = {e->line, "too many nested format specs"};
                return;
            }
            size_t i = 0;
            while (i < sp.size()) {
                char c = sp[i];
                if (c == '{') {
                    if (i + 1 < sp.size() && sp[i + 1] == '{') {
                        i += 2;
                        continue;
                    }
                    size_t j = i + 1;
                    std::string expr;
                    int depth = 0;
                    char quote = 0;
                    bool esc = false;
                    while (j < sp.size()) {
                        char d = sp[j];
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
                        if (d == ')' || d == ']') {
                            if (depth > 0)
                                depth--;
                            expr.push_back(d);
                            j++;
                            continue;
                        }
                        if (d == '}' && depth == 0)
                            break;
                        if (depth == 0 && (d == '!' || d == ':'))
                            break;
                        expr.push_back(d);
                        j++;
                    }
                    if (!expr.empty()) {
                        Node *sub = parse_subexpr(expr, e->line);
                        if (sub)
                            f(sub);
                    }
                    // 跳过转换符与嵌套规格（嵌套规格递归扫描）
                    if (j < sp.size() && sp[j] == '!') {
                        j++;
                        if (j < sp.size())
                            j++;
                    }
                    std::string nested;
                    if (j < sp.size() && sp[j] == ':') {
                        j++;
                        int sdepth = 0;
                        while (j < sp.size()) {
                            char d = sp[j];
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
                    if (!nested.empty())
                        self(self, nested, spec_depth + 1);
                    if (j < sp.size() && sp[j] == '}')
                        j++;
                    i = j;
                    continue;
                }
                if (c == '}' && i + 1 < sp.size() && sp[i + 1] == '}') {
                    i += 2;
                    continue;
                }
                i++;
            }
        };
        for (FStrPart &part : e->fparts) {
            if (!part.expr.empty()) {
                Node *sub = parse_fstr_part(part, e->line);
                if (sub)
                    f(sub);
            }
            if (!part.spec.empty())
                scan_spec(scan_spec, part.spec, 0);
        }
    }
    // 推导式内的海象目标绑定到**包含作用域**（PEP 572）：只收集 NK_Walrus 目标，
    // 不收集 for 目标（那是推导式自身作用域）；不进入嵌套 lambda/def/class。

    static void bind_name_into(Node *t, std::set<Str *> &bound, std::vector<Str *> &order);
    Node *parse_fstr_part(const FStrPart &part, uint32_t line);
    void collect_comp_walrus(Node *n, std::set<Str *> &bound, std::vector<Str *> &order, int depth = 0);
    void collect_bound(Node *n, std::set<Str *> &bound, std::set<Str *> &gdecl, std::set<Str *> &nldecl,
                       std::vector<Str *> &order);
    // def/lambda 的参数默认值在定义处（本层）求值：收集本层绑定集时须下钻其内的海象目标（函数体/注解不下钻）
    void collect_dflt_bound(Node *fn, std::set<Str *> &bound, std::set<Str *> &gdecl, std::set<Str *> &nldecl,
                            std::vector<Str *> &order);
    static void collect_pat_captures(Node *p, std::set<Str *> &bound, std::vector<Str *> &order);
    int capture_upval(FnState *fs, Str *name);
    Res resolve(FnState *fs, Str *name, bool writing = false);
    int exp(FnState *fs, Node *e);
    void exp_to(FnState *fs, Node *e, int want);
    bool fold_const(const Node *n, Value *out, int depth = 0);
    int emit_const_value(FnState *fs, Value v);
    static Op pop_to_op(int op);
    bool try_fused_cmp_jmp(FnState *fs, Node *cond, uint32_t *jf_out, int *cond_reg);
    void emit_cmp(FnState *fs, int op, int dst, int a, int b);
    int emit_seq(FnState *fs, Node *e, int dst, bool is_tuple);
    int gen_slice_sub(FnState *fs, Node *e);
    int gen_slice_value(FnState *fs, Node *s);
    int gen_args_slow(FnState *fs, Node *args, int lreg);
    int gen_call(FnState *fs, Node *e);
    Node *parse_subexpr(const std::string &src, uint32_t line);
    int gen_fspec(FnState *fs, const std::string &spec, uint32_t line, int fspec_depth = 0);
    int gen_fstr(FnState *fs, Node *e);
    void scan_yield(Node *n, bool &found, bool ignore_await = false);
    static std::string fn_qual_prefix(const FnState *fs);
    static void thread_jumps(std::vector<Instruction> &code);
    Proto *finish_proto(FnState *fs, const char *name_c, int npos, Node *vararg, Node *kwarg,
                        std::vector<Str *> &param_names, std::vector<Str *> &kwonly_names, int nposonly = 0);
    // 延迟求值 thunk（注解 / PEP 695 类型参数 / 类型别名右值）；def 的参数默认值不用它，见 gen_def
    int gen_dflt_thunk(FnState *fs, Node *body, bool ann_thunk = false);
    int gen_ann_add(FnState *fs, int t, Str *name, Str *src, Node *expr, const std::string &owner);
    void gen_def_annotate(FnState *fs, Node *e, int nparams_total, int dst);
    void gen_ann_stmt(FnState *fs, Node *n);
    bool gen_tp_scope(FnState *fs, Node *e, FnState &w);
    int gen_tp_tuple(FnState &w, Node *e, bool wrap_unpack = false);
    int gen_tp_finish(FnState *fs, FnState &w, int v);
    int gen_with_tparams(FnState *fs, Node *e, bool bind_name);
    int gen_type_alias(FnState *fs, Node *n);
    int gen_def(FnState *fs, Node *e, bool bind_name);
    int gen_class(FnState *fs, Node *e, bool bind_name);
    bool compr_node_fallback(Node *n, int depth = 0, bool allow_await = false);
    bool compr_has_async(Node *n, int depth = 0);
    static bool compr_pure_name_target(Node *t, bool in_seq = false);
    static bool expr_uses_any_of(Node *n, const std::set<Str *> &names, int depth = 0);
    bool compr_scope_fallback(Node *e, bool allow_await = false);
    int gen_compr_inline(FnState *fs, Node *e, bool is_dict);
    int gen_compr(FnState *fs, Node *e);
    void collect_targets(Node *t, std::vector<Node *> &out);
    void compr_loops(FnState *fs, Node *e, size_t ci, int acc, int pre_src = -1, int pre_val = -1);
    void store_name(FnState *fs, Node *e, int val_reg);
    static void load_int(FnState *fs, int reg, int64_t v);
    void store_target(FnState *fs, Node *t, int val_reg);
    size_t try_group_new(FnState *fs, uint32_t start, uint8_t depth);
    bool try_group_close(FnState *fs, size_t gid, uint8_t *depth);
    void try_group_reopen(FnState *fs, size_t gid, uint8_t depth);
    void try_group_set_handler(FnState *fs, size_t gid, uint32_t handler);
    void try_group_set_hend(FnState *fs, size_t gid, uint32_t hend);
    void try_group_set_end(FnState *fs, size_t gid);
    void try_group_open(FnState *fs, size_t gid);
    void try_group_close_active(FnState *fs, size_t gid);
    void emit_finally_layer(FnState *fs, size_t idx, bool split_region,
                            std::vector<std::pair<size_t, uint8_t>> *reopen_out = nullptr);
    void emit_finally_chain(FnState *fs, size_t from = 0);
    static size_t loop_finally_from(FnState *fs);
    void emit_finally_last(FnState *fs);
    int gen_yf_seq(FnState *fs, int dst, int src, const char *iter_helper);
    int gen_await_to(FnState *fs, int dst, int src);
    void stmt(FnState *fs, Node *n);
    void stmt_core(FnState *fs, Node *n);
    void patch_breaks(FnState *fs);
    void gen_augassign(FnState *fs, Node *n);
    void gen_pattern(FnState *fs, Node *pat, int vreg, std::vector<uint32_t> *fails);
    void gen_match(FnState *fs, Node *n);
    void gen_try(FnState *fs, Node *n);
    void gen_with(FnState *fs, Node *n);
    void with_item(FnState *fs, Node *n, size_t idx, bool is_async);
    Proto *compile_toplevel(Node *mod, const char *modname);
};

} // namespace pyl

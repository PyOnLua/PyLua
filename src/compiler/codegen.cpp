// codegen.cpp — AST → 寄存器字节码：两遍扫描（绑定名预收集，函数级作用域）、LEGB/upvalue 捕获（class body 为捕获屏障）、零开销异常表、finally 内联复制、推导式/with/装饰器脱糖。寄存器分配：Lua 式水位法（locals 低寄存器，临时高水位）。

#include "../pyl.h"
#include "ast.h"
#include "parser.h"
#include <set>
#include <algorithm>
#include <cstring>
#include <unordered_map>

namespace pyl {

struct CGError {
  uint32_t line = 0;
  std::string msg;
};

// 单条指令触及的寄存器上界（不含：返回最高寄存器下标 + 1；不触及寄存器返回 0）。
int pyl_inst_reg_hi(Instruction inst) {
  int a = i_a(inst), b = i_b(inst), c = i_c(inst);
  auto mx = [](int x, int y) { return x > y ? x : y; };
  switch ((Op)i_op(inst)) {
    case OP_JMP: case OP_EXTEND:  // 无寄存器操作数
      return 0;
    case OP_LOADK: case OP_LOADI: case OP_LOADTRUE: case OP_LOADFALSE:
    case OP_GETGLOBAL: case OP_SETGLOBAL: case OP_GETUPVAL: case OP_SETUPVAL:
    case OP_CLOSURE: case OP_RETURN: case OP_CLOSE: case OP_JMPF: case OP_JMPT:
    case OP_RERAISE: case OP_YIELD: case OP_RESUMEVAL: case OP_NEWSET:
    case OP_ADDI: case OP_SUBI: case OP_MULI:
    case OP_IADDI: case OP_ISUBI: case OP_IMULI:
      return a + 1;
    case OP_LOADNIL: {
      // 区间清零：B=count（0=旧字节码的单寄存器形态）
      int cnt = b ? b : 1;
      return a + cnt;
    }
    case OP_FORPREP:
      return a + 3;
    case OP_FORLOOP:
      return mx(a + 2, b) + 1;
    case OP_MOVE: case OP_GETFIELD: case OP_SETFIELD: case OP_TRYGETFIELD:
    case OP_NEG: case OP_BNOT: case OP_NOT: case OP_LEN: case OP_ISNONE:
    case OP_GETITER: case OP_FORITER: case OP_SETDEF: case OP_SETKWDEF:
    case OP_LIST_APPEND: case OP_SET_INSERT:
    case OP_TOSTR: case OP_TOREPR:
      return mx(a, b) + 1;
    case OP_SELF:
      return mx(a + 1, b) + 1;
    case OP_RAISE:
      return (i_k(inst) ? mx(a, b) : a) + 1;
    case OP_NEWLIST: case OP_NEWTUPLE:
      return a + b + 1;
    case OP_NEWDICT:
      return a + 2 * b + 1;
    case OP_CALL: case OP_TAILCALL: {
      int minb = i_k(inst) ? 2 : 1;
      return mx(a + (b > minb ? b : minb), c);
    }
    case OP_CALL_LIST:
      return mx(mx(a, b) + 1, c);
    case OP_CONCAT:
      return mx(a, mx(b, c)) + 1;  // 源区间 [B, C]
    default:
      return mx(mx(a, b), c) + 1;
  }
}
int pyl_code_reg_bound(const Instruction* code, uint32_t n) {
  int hi = 0;
  for (uint32_t i = 0; i < n; i++) {
    int h = pyl_inst_reg_hi(code[i]);
    if (h > hi) hi = h;
  }
  return hi;
}

struct UpvalGen { Str* name; uint8_t instack; uint8_t idx; };
struct LocalVar {
  Str* name; uint8_t reg; bool captured;
  // 调试信息（.plc v18）：局部变量生效的指令区间。函数级局部与形参恒 [0, ncode)；
  // 内联推导式的循环变量只在推导式区间内生效（同名遮蔽外层局部）。
  uint32_t start = 0, end = 0xFFFFFFFFu;
};
struct TryGen { uint32_t start, end, handler; uint8_t depth; uint32_t hend; };
struct LoopCtx {
  uint32_t cont_pc;
  std::vector<uint32_t> break_pcs;
};
struct FinallyCtx {
  Node* body = nullptr;   // finally 块（内联副本）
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
  RegWater& operator=(int x) {
    v = x;
    if (x > peak) peak = x;
    if (x > session) session = x;
    return *this;
  }
  int operator++(int) {
    int r = v++;
    if (v > peak) peak = v;
    if (v > session) session = v;
    return r;
  }
};

constexpr int GEN_MAX_DEPTH = 2000;
struct GenGuard {
  int& d;
  bool ok;
  GenGuard(int& d_, CGError* e, uint32_t line) : d(d_), ok(++d_ <= GEN_MAX_DEPTH) {
    if (!ok) {
      --d_;
      if (e && e->msg.empty()) *e = {line, "expression or statement nested too deeply"};
    }
  }
  ~GenGuard() { if (ok) --d; }
};

struct FnState {
  VM& vm;
  FnState* prev = nullptr;
  std::vector<Instruction> code;
  std::vector<uint32_t> lines;
  std::vector<TryGen> tryb;
  // 同一 try 语句被跳转内联切开的多个保护区间共享 handler/hend：每个组存 TryGen 下标。
  std::vector<std::vector<size_t>> try_groups;
  // 当前发射点语义上仍处于保护中的 try 组栈（外→内）：跳转内联收尾链前统一关闭、
  // 发完整链后按外→内重开，避免收尾体落进内层 try/except（审计-16 H9）。
  std::vector<size_t> active_try_groups;
  std::vector<Value> k;
  std::vector<Proto*> protos;
  std::vector<UpvalGen> upvals;   // env 固定 0 号
  std::vector<LocalVar> locals;
  // 已退出作用域但仍需保留调试信息的局部（内联推导式循环变量）：从 locals 弹出后转存于此，
  // finish_proto 一并写入 varnames/localvars（区间已回填，作用域外不可见）。
  std::vector<LocalVar> extra_locals;
  std::set<Str*> bound;
  std::set<Str*> global_decl, nonlocal_decl;
  // 类体已赋值局部名（类体 LOAD_NAME 语义：类命名空间未赋值的局部名回退全局/闭包）
  std::set<Str*> class_assigned;
  bool async_gen = false;  // async def + yield：用户 yield 需打 __agv__ 标记（路线 A）
  bool is_class_body = false;
  bool ann_thunk = false;
  bool tp_wrapper = false;
  int compr_depth = 0;
  Str* name = nullptr;
  RegWater nregs;
  uint32_t cur_line = 1;
  uint16_t cur_col = 1;   // 诊断列（与 lines 平行压 cols；见 Proto.cols）
  std::vector<uint16_t> cols;
  uint32_t flags = 0;
  std::vector<LoopCtx> loops;
  std::vector<FinallyCtx> finallies;
  // 常量池去重索引：池 ≥64 项才建（O(nk²) 只在 typing.pyl 这类大池函数上发生；小函数保持零分配线性）。
  std::unordered_map<uint64_t, uint32_t> kmap;
  bool kmap_on = false;
  int try_depth = 0;
  Str* annot = nullptr;
  std::vector<int> exc_regs;      // 当前异常值寄存器栈（bare raise 用）
  CGError* err = nullptr;
  Str* doc = nullptr;         // 函数文档串（Node.doc → Proto.doc）
  uint32_t first_line = 0;    // def/class 语句所在行（→ Proto.first_line；指令行号表首项是体首语句行，不能用）
  const char* chunkname = "";
  Str* source = nullptr;

  FnState(VM& v) : vm(v) {}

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
      if (err && err->msg.empty()) *err = {cur_line, "jump offset out of range (function too large)"};
      return;
    }
    code[at] = mk_iAsBx(op, a, sbx);
  }
  int reg() {
    if (nregs >= 250) { *err = {cur_line, "too many registers"}; return 249; }
    return nregs++;
  }
  int kconst(Value v) {
    if (kmap_on) {
      auto it = kmap.find((uint64_t)v);
      if (it != kmap.end()) return (int)it->second;
    } else {
      for (uint32_t i = 0; i < k.size(); i++) {
        if (v_is_ptr(v)) { if (k[i] == v) return (int)i; }
        else if (k[i] == v) return (int)i;
      }
    }
    if (k.size() >= 0x1FFFF) { *err = {cur_line, "too many constants"}; return 0; }
    if (!kmap_on && k.size() >= 64) {  // 阈值建索引：回填既有项
      kmap_on = true;
      for (uint32_t i = 0; i < k.size(); i++) kmap[(uint64_t)k[i]] = i;
    }
    k.push_back(v);
    if (kmap_on) kmap[(uint64_t)v] = (uint32_t)(k.size() - 1);
    return (int)k.size() - 1;
  }
  int kstr(Str* s) { return kconst(v_ptrv(s)); }
  // 属性指令名字常量：kstr8 已退役
  uint32_t kname_op(Op op, int a, int b, Str* s) {
    int kx = kstr(s);
    int low = kx & 0xFF, high = kx >> 8;
    if (high >= 0x100) {  // kx > 0xFFFF：9 位高位拆两字节（理论路径；常量池上限 0x1FFFF）
      emit(mk_iABC(OP_EXTEND, 0, 0, (high >> 8) & 0xFF));
      emit(mk_iABC(OP_EXTEND, 0, 0, high & 0xFF));
    } else if (high) {
      emit(mk_iABC(OP_EXTEND, 0, 0, high));
    }
    return emit(mk_iABC(op, a, b, low));
  }
  int kint(int64_t i) { return kconst(pyl_int(vm, i)); }
  LocalVar* find_local(Str* name) {
    for (int i = (int)locals.size() - 1; i >= 0; i--)
      if (locals[i].name == name) return &locals[i];
    return nullptr;
  }
  Str* intern_c(const char* s) { return pyl_str_c(vm, s); }
};

struct Codegen {
  VM& vm;
  NodeArena& arena;
  NodeArena sub_arena;  // f-string 子表达式解析区：随编译单元析构（thread_local 版会永不释放）
  std::unordered_map<const std::string*, Node*> fstr_cache;  // FStrPart.expr → 解析一次复用
  const char* chunkname;
  CGError err;
  int compr_counter = 0;
  int exp_depth = 0;   // exp / scan_yield 的递归深度（GenGuard）
  int stmt_depth = 0;  // stmt 的递归深度（与表达式分开计：elif 链的层数不该被条件表达式的几层挤占）
  int bound_depth = 0; // collect_bound 递归深度

  Codegen(VM& v, NodeArena& ar, const char* name) : vm(v), arena(ar), chunkname(name) {}

  // ============ 绑定名预扫描 ============
  static void bind_name_into(Node* t, std::set<Str*>& bound, std::vector<Str*>& order) {
    if (!t) return;
    if (t->kind == NK_Name) {
      if (!bound.count(t->str)) { bound.insert(t->str); order.push_back(t->str); }
    } else if (t->kind == NK_TupleE || t->kind == NK_ListE) {
      for (Node* k : t->kids) bind_name_into(k, bound, order);
    }
  }
  // f-string 子表达式在 AST 里是源码串（FStrPart::expr），节点树遍历看不到其中的海象/lambda/
  // 生成器——作用域分析须经本入口临时解析后下钻（gen_fstr 仍自行解析；节点落 sub_arena，
  // 随编译单元回收）。解析失败时 parse_subexpr 已置 err、返回 nullptr，调用方跳过即可。
  Node* parse_fstr_part(const FStrPart& part, uint32_t line) {
    auto it = fstr_cache.find(&part.expr);
    if (it != fstr_cache.end()) return it->second;
    Node* sub = parse_subexpr(part.expr, line);
    fstr_cache.emplace(&part.expr, sub);
    return sub;
  }
  template <class F>
  void for_each_fstr_sub(Node* e, F&& f) {
    // 格式说明（spec）内也可嵌套 {...} 子表达式（如 f"{x:{width}.{prec}}"）：
    // 作用域分析须同样下钻，否则其中海象泄漏/推导式/await 检查全部绕过（M9）。
    auto scan_spec = [&](auto&& self, const std::string& sp) -> void {
      size_t i = 0;
      while (i < sp.size()) {
        char c = sp[i];
        if (c == '{') {
          if (i + 1 < sp.size() && sp[i + 1] == '{') { i += 2; continue; }
          size_t j = i + 1;
          std::string expr;
          int depth = 0;
          char quote = 0;
          bool esc = false;
          while (j < sp.size()) {
            char d = sp[j];
            if (quote) {
              expr.push_back(d);
              if (esc) esc = false;
              else if (d == '\\') esc = true;
              else if (d == quote) quote = 0;
              j++;
              continue;
            }
            if (d == '\'' || d == '"') { quote = d; expr.push_back(d); j++; continue; }
            if (d == '(' || d == '[' || d == '{') { depth++; expr.push_back(d); j++; continue; }
            if (d == ')' || d == ']') { if (depth > 0) depth--; expr.push_back(d); j++; continue; }
            if (d == '}' && depth == 0) break;
            if (depth == 0 && (d == '!' || d == ':')) break;
            expr.push_back(d);
            j++;
          }
          if (!expr.empty()) {
            Node* sub = parse_subexpr(expr, e->line);
            if (sub) f(sub);
          }
          // 跳过转换符与嵌套规格（嵌套规格递归扫描）
          if (j < sp.size() && sp[j] == '!') { j++; if (j < sp.size()) j++; }
          std::string nested;
          if (j < sp.size() && sp[j] == ':') {
            j++;
            int sdepth = 0;
            while (j < sp.size()) {
              char d = sp[j];
              if (d == '{') { sdepth++; nested.push_back(d); j++; continue; }
              if (d == '}') {
                if (sdepth == 0) break;
                sdepth--; nested.push_back(d); j++;
                continue;
              }
              nested.push_back(d);
              j++;
            }
          }
          if (!nested.empty()) self(self, nested);
          if (j < sp.size() && sp[j] == '}') j++;
          i = j;
          continue;
        }
        if (c == '}' && i + 1 < sp.size() && sp[i + 1] == '}') { i += 2; continue; }
        i++;
      }
    };
    for (FStrPart& part : e->fparts) {
      if (!part.expr.empty()) {
        Node* sub = parse_fstr_part(part, e->line);
        if (sub) f(sub);
      }
      if (!part.spec.empty()) scan_spec(scan_spec, part.spec);
    }
  }
  // 推导式内的海象目标绑定到**包含作用域**（PEP 572）：只收集 NK_Walrus 目标，
  // 不收集 for 目标（那是推导式自身作用域）；不进入嵌套 lambda/def/class。
  void collect_comp_walrus(Node* n, std::set<Str*>& bound,
                           std::vector<Str*>& order, int depth = 0) {
    if (!n || depth > 64) return;
    switch (n->kind) {
      case NK_Lambda: case NK_Def: case NK_Class: return;
      case NK_Walrus:
        bind_name_into(n->a, bound, order);
        collect_comp_walrus(n->b, bound, order, depth + 1);
        return;
      case NK_FStr:
        for_each_fstr_sub(n, [&](Node* sub) { collect_comp_walrus(sub, bound, order, depth + 1); });
        return;
      default: break;
    }
    collect_comp_walrus(n->a, bound, order, depth + 1);
    collect_comp_walrus(n->b, bound, order, depth + 1);
    collect_comp_walrus(n->c, bound, order, depth + 1);
    collect_comp_walrus(n->d, bound, order, depth + 1);
    for (Node* k : n->kids) collect_comp_walrus(k, bound, order, depth + 1);
  }
  void collect_bound(Node* n, std::set<Str*>& bound, std::set<Str*>& gdecl,
                     std::set<Str*>& nldecl, std::vector<Str*>& order) {
    if (!n || err.msg.size()) return;
    GenGuard gg(bound_depth, &err, n->line);
    if (!gg.ok) return;
    auto bind_name = [&](Node* t) { bind_name_into(t, bound, order); };
    switch (n->kind) {
      case NK_Block:
        for (Node* s : n->kids) collect_bound(s, bound, gdecl, nldecl, order);
        return;
      case NK_Assign:
        for (Node* t : n->kids) {
          bind_name(t);
          collect_bound(t, bound, gdecl, nldecl, order);  // 目标下标/属性表达式内的海象（审计-11 L5）
        }
        collect_bound(n->a, bound, gdecl, nldecl, order);
        return;
      case NK_Ann:  // x: T [= v]（PEP 526）：带值才绑定名；注解式与值式按普通表达式下钻
        if (!n->kids.empty()) {  // 属性/下标注解目标：不绑定名，仅下钻目标/右值表达式
          collect_bound(n->kids[0], bound, gdecl, nldecl, order);
          collect_bound(n->b, bound, gdecl, nldecl, order);
          return;
        }
        if (n->b && !bound.count(n->str)) { bound.insert(n->str); order.push_back(n->str); }
        collect_bound(n->a, bound, gdecl, nldecl, order);
        collect_bound(n->b, bound, gdecl, nldecl, order);
        return;
      case NK_TypeAlias:  // type X = 值（PEP 695）：绑定别名名；右值按普通表达式下钻（类型参数属包装作用域）
        if (!bound.count(n->str)) { bound.insert(n->str); order.push_back(n->str); }
        collect_bound(n->a, bound, gdecl, nldecl, order);
        return;
      case NK_AugAssign:
        bind_name(n->a);
        collect_bound(n->a, bound, gdecl, nldecl, order);  // 目标下标内的海象（审计-11 L5）
        collect_bound(n->b, bound, gdecl, nldecl, order);
        return;
      case NK_ExprStmt: case NK_Return: case NK_Assert: case NK_Raise:
        collect_bound(n->a, bound, gdecl, nldecl, order);
        collect_bound(n->b, bound, gdecl, nldecl, order);
        return;
      case NK_Walrus:
        bind_name(n->a);
        collect_bound(n->b, bound, gdecl, nldecl, order);
        return;
      case NK_If: {
        // elif 链迭代展开：避免长 elif 链递归爆 C 栈
        for (Node* cur = n; cur; ) {
          if (cur->kind == NK_If) {
            collect_bound(cur->a, bound, gdecl, nldecl, order);
            for (Node* s : cur->kids) collect_bound(s, bound, gdecl, nldecl, order);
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
        for (Node* s : n->kids) collect_bound(s, bound, gdecl, nldecl, order);
        collect_bound(n->c, bound, gdecl, nldecl, order);
        return;
      case NK_For:
        bind_name(n->a);
        collect_bound(n->a, bound, gdecl, nldecl, order);  // 目标下标/属性内海象（M7）
        collect_bound(n->b, bound, gdecl, nldecl, order);
        for (Node* s : n->kids) collect_bound(s, bound, gdecl, nldecl, order);
        collect_bound(n->c, bound, gdecl, nldecl, order);
        return;
      case NK_Def:
        if (!bound.count(n->str)) { bound.insert(n->str); order.push_back(n->str); }
        return;  // 不进入嵌套作用域
      case NK_Class:
        if (!bound.count(n->str)) { bound.insert(n->str); order.push_back(n->str); }
        for (Node* k : n->kids) collect_bound(k, bound, gdecl, nldecl, order);  // 基类/关键字实参（M7）
        return;  // 类体是独立作用域，不遍历 n->c
      case NK_Global:
        for (Node* s : n->kids) gdecl.insert(s->str);
        return;
      case NK_Nonlocal:
        for (Node* s : n->kids) nldecl.insert(s->str);
        return;
      case NK_Import:
        for (Node* im : n->kids) {
          Str* bindto = !im->names.empty() ? im->names[0] : im->str;
          if (im->names.empty()) {  // import a.b → 绑定顶层包 a（与 stmt 生成一致）
            uint32_t dl = 0;
            while (dl < im->str->len && im->str->data[dl] != '.') dl++;
            if (dl < im->str->len)
              bindto = pyl_str_new(vm, im->str->data, dl, true);
          }
          if (!bound.count(bindto)) { bound.insert(bindto); order.push_back(bindto); }
        }
        return;
      case NK_ImportFrom:
        if (n->star) return;
        for (size_t i = 0; i + 1 < n->names.size(); i += 2) {
          Str* bindto = n->names[i + 1] ? n->names[i + 1] : n->names[i];
          if (!bound.count(bindto)) { bound.insert(bindto); order.push_back(bindto); }
        }
        return;
      case NK_With:
        for (Node* it : n->kids) {
          collect_bound(it->a, bound, gdecl, nldecl, order);
          if (it->str && !bound.count(it->str)) { bound.insert(it->str); order.push_back(it->str); }
        }
        if (n->c) collect_bound(n->c, bound, gdecl, nldecl, order);
        return;
      case NK_Try:
        for (Node* s : n->kids) collect_bound(s, bound, gdecl, nldecl, order);
        for (Node* h = n->a; h; h = h->d) {
          if (h->a) collect_bound(h->a, bound, gdecl, nldecl, order);  // except 类型表达式内海象（M7）
          if (h->str && !bound.count(h->str)) { bound.insert(h->str); order.push_back(h->str); }
          for (Node* s : h->kids) collect_bound(s, bound, gdecl, nldecl, order);
        }
        if (n->c) collect_bound(n->c, bound, gdecl, nldecl, order);
        if (n->b) collect_bound(n->b, bound, gdecl, nldecl, order);
        return;
      case NK_Del:
        bind_name(n->a);
        collect_bound(n->a, bound, gdecl, nldecl, order);  // del 目标下标内的海象（审计-11 L5）
        return;
      case NK_Match:  // 主体是普通表达式；模式捕获名 + 守卫/体内赋值均入本函数绑定集
        collect_bound(n->a, bound, gdecl, nldecl, order);
        for (Node* cs : n->kids) {
          collect_pat_captures(cs->a, bound, order);
          if (cs->b) collect_bound(cs->b, bound, gdecl, nldecl, order);
          for (Node* s : cs->kids) collect_bound(s, bound, gdecl, nldecl, order);
        }
        return;
      default: {
        // 表达式节点：下钻找海象目标。
        for (Node* e = n; e; ) {
          Node* next = e->a;
          switch (e->kind) {
            case NK_Lambda: case NK_Def: case NK_Class: case NK_ArgDef:
              next = nullptr;  // 嵌套作用域：不下钻
              break;
            case NK_Comp:
              // 推导式自身是嵌套作用域（不收集 for 目标），但海象目标绑定到包含作用域
              collect_comp_walrus(e, bound, order);
              next = nullptr;
              break;
            case NK_Walrus:
              collect_bound(e, bound, gdecl, nldecl, order);  // 走上面的专项分支：绑定目标名
              next = nullptr;
              break;
            case NK_FStr:  // 子表达式是源码串：解析后按普通表达式下钻（其内的海象目标进本函数绑定集）
              for_each_fstr_sub(e, [&](Node* sub) { collect_bound(sub, bound, gdecl, nldecl, order); });
              next = nullptr;
              break;
            default:
              collect_bound(e->b, bound, gdecl, nldecl, order);
              collect_bound(e->c, bound, gdecl, nldecl, order);
              collect_bound(e->d, bound, gdecl, nldecl, order);
              for (Node* k : e->kids) collect_bound(k, bound, gdecl, nldecl, order);
              break;
          }
          e = next;
        }
        return;
      }
    }
  }
  // 模式捕获名（_ 通配除外；与 gen_pattern 的 store_name 集合一致）
  static void collect_pat_captures(Node* p, std::set<Str*>& bound, std::vector<Str*>& order) {
    if (!p) return;
    switch (p->kind) {
      case NK_Name:
        if (p->str && p->str->len == 1 && p->str->data[0] == '_') return;  // 通配不绑定
        if (bound.count(p->str)) return;
        bound.insert(p->str);
        order.push_back(p->str);
        return;
      case NK_PatOr: case NK_PatSeq:
        for (Node* k : p->kids) collect_pat_captures(k, bound, order);
        return;
      case NK_PatAs:  // p as name：内层捕获 + as 名整体绑定
        collect_pat_captures(p->a, bound, order);
        if (!bound.count(p->str)) {
          bound.insert(p->str);
          order.push_back(p->str);
        }
        return;
      case NK_PatMap: {
        for (Node* k : p->kids) collect_pat_captures(k->b, bound, order);
        if (p->b && !(p->b->str->len == 1 && p->b->str->data[0] == '_') && !bound.count(p->b->str)) {
          bound.insert(p->b->str);
          order.push_back(p->b->str);
        }
        return;
      }
      case NK_ClassPat:
        for (Node* k : p->kids) collect_pat_captures(k, bound, order);
        return;  // 类名表达式只读取不绑定
      default:
        return;  // 字面量/值模式
    }
  }

  // ============ upvalue 捕获 ============
  // fs = 捕获者。
  int capture_upval(FnState* fs, Str* name) {
    for (uint32_t i = 0; i < fs->upvals.size(); i++)
      if (fs->upvals[i].name == name) return (int)i;
    FnState* p = fs->prev;
    if (!p) return -1;
    // 类体父作用域的局部名默认不直接捕获（类体硬作用域边界：类体里的 lambda / 方法体看不到类体名——CPython 同，`f = lambda: T` 调用时 NameError）。例外=注解 thunk：CPython 的类体 __annotate__ 能看到类体名字（`T = str; z: T` 得 str）
    if (!p->is_class_body || fs->ann_thunk) {
      LocalVar* lv = p->find_local(name);
      if (lv) {
        lv->captured = true;
        fs->upvals.push_back({name, 1, lv->reg});
        return (int)fs->upvals.size() - 1;
      }
    }
    int ui = capture_upval(p, name);  // 父级（含类体透传）以捕获者身份暴露 name
    if (ui < 0) return -1;
    fs->upvals.push_back({name, 0, (uint8_t)(ui + 1)});
    return (int)fs->upvals.size() - 1;
  }

  struct Res { enum K { LOCAL, UPVAL, GLOBAL } k; int idx; };
  Res resolve(FnState* fs, Str* name, bool writing = false) {
    if (fs->global_decl.count(name)) return {Res::GLOBAL, 0};
    LocalVar* lv = fs->find_local(name);
    if (lv) {
      if (!fs->is_class_body || writing || fs->class_assigned.count(name))
        return {Res::LOCAL, lv->reg};
      // 类体 LOAD_NAME：尚未赋值的类局部名先查外层闭包/全局/内建（CPython LOAD_NAME/LOAD_CLASSDEREF）
      if (fs->prev) {
        int ui = capture_upval(fs, name);
        if (ui >= 0) return {Res::UPVAL, ui};
      }
      return {Res::GLOBAL, 0};
    }
    if (fs->prev) {
      int ui = capture_upval(fs, name);
      if (ui >= 0) return {Res::UPVAL, ui};
    }
    if (fs->nonlocal_decl.count(name))
      *fs->err = {fs->cur_line, "no binding found for nonlocal declaration"};
    return {Res::GLOBAL, 0};
  }

  // ============ 表达式 ============
  int exp(FnState* fs, Node* e) {
    if (!e) { *fs->err = {fs->cur_line, "internal: null expr"}; return 0; }
    GenGuard gg(exp_depth, fs->err, e->line);  // 左倾表达式树按树深递归——护栏见 GenGuard
    if (!gg.ok) return 0;
    fs->cur_line = e->line;
    fs->cur_col = e->col;
    switch (e->kind) {
      case NK_Num: {
        int dst = fs->reg();
        if (e->op == 2) {
          BigInt* b = bi_from_base(vm, (int)e->ival, e->str->data, e->str->len);
          fs->emit(mk_iABx(OP_LOADK, dst, fs->kconst(bi_canonical(vm, b))));
          return dst;
        }
        if (e->op == 0) {
          if (e->ival >= -65535 && e->ival <= 65535) fs->emit(mk_iAsBx(OP_LOADI, dst, (int32_t)e->ival));
          else fs->emit(mk_iABx(OP_LOADK, dst, fs->kint(e->ival)));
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
        if (vm.compile_roots_n < 256) vm.compile_roots[vm.compile_roots_n++] = bv;
        fs->emit(mk_iABx(OP_LOADK, dst, fs->kconst(bv)));
        return dst;
      }
      case NK_True: { int d = fs->reg(); fs->emit(mk_iABC(OP_LOADTRUE, d, 0, 0)); return d; }
      case NK_False: { int d = fs->reg(); fs->emit(mk_iABC(OP_LOADFALSE, d, 0, 0)); return d; }
      case NK_None: { int d = fs->reg(); fs->emit(mk_iABC(OP_LOADNIL, d, 0, 0)); return d; }
      case NK_Ellipsis: {  // `...` 字面量走内部 builtin 槽，不被同名全局 Ellipsis 遮蔽
        int d = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, d, fs->kstr(fs->intern_c("<ellipsis>"))));
        return d;
      }
      case NK_Name: {
        Res r = resolve(fs, e->str);
        int dst = fs->reg();
        switch (r.k) {
          case Res::LOCAL: fs->emit(mk_iABC(OP_MOVE, dst, r.idx, 0)); break;
          case Res::UPVAL: fs->emit(mk_iABC(OP_GETUPVAL, dst, r.idx + 1, 0)); break;
          case Res::GLOBAL: fs->emit(mk_iABx(OP_GETGLOBAL, dst, fs->kstr(e->str))); break;
        }
        return dst;
      }
      case NK_BinOp: {
        if (e->op == P_AT) { *fs->err = {e->line, "'@' operator is not supported"}; return 0; }
        if (e->op == P_QQ) {  // a ?? b：仅 None 取 b（0/''/[]/False 原样保留）
          int t = exp(fs, e->a);
          if (err.msg.size()) return 0;
          int isn = fs->reg();
          fs->emit(mk_iABC(OP_ISNONE, isn, t, 0));
          int dst = fs->reg();
          uint32_t jb = fs->emit(mk_iAsBx(OP_JMPT, isn, 0));
          fs->emit(mk_iABC(OP_MOVE, dst, t, 0));
          uint32_t jend = fs->emit(mk_iJ(OP_JMP, 0));
          fs->set_sbx(jb, OP_JMPT, isn, (int32_t)(fs->here() - jb - 1));
          exp_to(fs, e->b, dst);
          if (err.msg.size()) return 0;
          fs->code[jend] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jend - 1));
          fs->nregs = dst + 1;
          return dst;
        }
        if (e->op == P_PIPE) {  // a |> f(args) ⟺ f(a, args...)：管道值为首个位置实参
          Node* right = e->b;
          Node* callee_ast = right;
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
            for (Node* a : right->kids) {
              if (a->unpack) has_star = true;
              if (a->dstar) has_dstar = true;
            }
          bool has_kw = is_call && !right->names.empty();
          int piped = exp(fs, e->a);  // 管道值先求值（F# 惯例；先于被调表达式）
          if (err.msg.size()) return 0;
          if (!is_call) {  // x |> f：f(x)
            int callee = exp(fs, callee_ast);
            if (err.msg.size()) return 0;
            fs->emit(mk_iABC(OP_MOVE, callee + 1, piped, 0));
            fs->emit(mk_iABC(OP_CALL, callee, 2, 0));
            fs->nregs = callee + 1;
            return callee;
          }
          int callee = exp(fs, callee_ast);
          if (err.msg.size()) return 0;
          // 寄存器上界按当前基址校验：实参 i 写 callee+2+i，而 exp_to 求值先占其上方一个临时槽
          //（末个即 callee+k+2），须 ≤ 249——多放行一个值就会在边界报 too many registers 而非回退慢路径
          if (!has_kw && !has_star && !has_dstar &&
              callee + 2 + (int)right->kids.size() <= 249) {
            // 快路径：管道值 + 附加实参直写 callee+1..
            fs->emit(mk_iABC(OP_MOVE, callee + 1, piped, 0));
            for (size_t i = 0; i < right->kids.size(); i++) {
              fs->nregs = callee + 3 + (int)i;
              exp_to(fs, right->kids[i], callee + 2 + (int)i);
              if (err.msg.size()) return 0;
            }
            fs->nregs = callee + 2 + (int)right->kids.size();
            fs->emit(mk_iABC(OP_CALL, callee, (int)right->kids.size() + 2, 0));
            fs->nregs = callee + 1;
            return callee;
          }
          // 慢路径：List 首元素 = 管道值；其余经 gen_args_slow 装载（关键字 / * / ** 同普通调用）
          int lreg = fs->reg();
          if (err.msg.size()) return 0;
          fs->emit(mk_iABC(OP_NEWLIST, lreg, 0, 0));
          fs->emit(mk_iABC(OP_LIST_APPEND, lreg, piped, 0));
          int c_op = gen_args_slow(fs, right, lreg);
          if (err.msg.size()) return 0;
          fs->emit(mk_iABC(OP_CALL_LIST, callee, lreg, c_op));
          fs->nregs = callee + 1;
          return callee;
        }
        {
          Value fv;
          if (fold_const(e, &fv)) return emit_const_value(fs, fv);
        }
        {
          if ((e->op == P_PLUS || e->op == P_MINUS || e->op == P_STAR) &&
              e->b && e->b->kind == NK_Num && e->b->op == 0 &&
              e->b->ival >= -65535 && e->b->ival <= 65535) {
            int a = exp(fs, e->a);
            if (err.msg.size()) return 0;
            Op io = e->op == P_PLUS ? OP_ADDI : e->op == P_MINUS ? OP_SUBI : OP_MULI;
            fs->emit(mk_iAsBx(io, a, (int32_t)e->b->ival));
            fs->nregs = a + 1;
            return a;
          }
        }
        // N 元拼接：只沿左脊展平 ((a+b)+c) → [a,b,c]，一次分配结果串、省掉中途串。
        // 右嵌套 a+(b+c) 不展平（回退/异常语义随结合方向变化）。≥3 个操作数才有收益。
        if (e->op == P_PLUS && fs->nregs < 250) {
          std::vector<Node*> rev;
          CxxGuard<std::vector<Node*>> grev(vm, &rev);
          Node* cur = e;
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
            fs->nregs = base + n;  // 预留 [base, base+n)：exp_to 的求值临时从段上方分配
            for (int i = 0; i < n; i++) {
              exp_to(fs, rev[(size_t)(n - 1 - i)], base + i);
              if (err.msg.size()) return 0;
              fs->nregs = base + n;  // 复位：上一操作数的临时槽已死，不随操作数个数单调泄漏
            }
            fs->emit(mk_iABCk(OP_CONCAT, base, base, base + n - 1));  // k=1：+ 链语义
            fs->nregs = base + 1;
            return base;
          }
        }
        int a = exp(fs, e->a);
        if (err.msg.size()) return 0;
        int b = exp(fs, e->b);
        if (err.msg.size()) return 0;
        Op bop = pop_to_op(e->op);
        if (bop == OP_COUNT) { *fs->err = {e->line, "internal: unsupported binary operator"}; return 0; }
        fs->emit(mk_iABC(bop, a, a, b));
        fs->nregs = b + 1;
        return a;
      }
      case NK_UnaryOp: {
        {
          Value fv;
          if (fold_const(e, &fv)) return emit_const_value(fs, fv);
        }
        int a = exp(fs, e->a);
        if (err.msg.size()) return 0;
        if (e->op == P_PLUS) {  // 一元正号：OP_NEG k=1（不能恒等折叠：+True→1、+str→TypeError、__pos__）
          fs->emit(mk_iABCk(OP_NEG, a, a, 0, 1));
          return a;
        }
        Op op = e->op == P_MINUS ? OP_NEG : e->op == P_BNOT ? OP_BNOT : OP_NOT;
        fs->emit(mk_iABC(op, a, a, 0));
        return a;
      }
      case NK_BoolOp: {
        int r = exp(fs, e->a);
        if (err.msg.size()) return 0;
        int save = fs->nregs;
        if (e->op == KW_AND) {
          uint32_t j = fs->emit(mk_iAsBx(OP_JMPF, r, 0));
          exp_to(fs, e->b, r);
          if (err.msg.size()) return 0;
          fs->set_sbx(j, OP_JMPF, r, (int32_t)(fs->here() - j - 1));
        } else {
          uint32_t j = fs->emit(mk_iAsBx(OP_JMPT, r, 0));
          exp_to(fs, e->b, r);
          if (err.msg.size()) return 0;
          fs->set_sbx(j, OP_JMPT, r, (int32_t)(fs->here() - j - 1));
        }
        fs->nregs = save > r + 1 ? save : r + 1;
        return r;
      }
      case NK_Compare: {
        {
          Value fv;
          if (fold_const(e, &fv)) return emit_const_value(fs, fv);
        }
        int left = exp(fs, e->a);
        if (err.msg.size()) return 0;
        if (e->ops.size() == 1) {
          int dst = fs->reg();
          int right = exp(fs, e->kids[0]);
          if (err.msg.size()) return 0;
          emit_cmp(fs, e->ops[0], dst, left, right);
          fs->nregs = dst + 1;
          return dst;
        }
        int dst = fs->reg();
        std::vector<uint32_t> false_js;
        CxxGuard<std::vector<uint32_t>> gfalse(vm, &false_js);  // OOM 异常路径析构保护（审计-11 H14c）
        for (size_t i = 0; i < e->ops.size(); i++) {
          int right = exp(fs, e->kids[i]);
          if (err.msg.size()) return 0;
          int t = fs->reg();
          emit_cmp(fs, e->ops[i], t, left, right);
          if (i + 1 < e->ops.size()) {
            false_js.push_back(fs->emit(mk_iAsBx(OP_JMPF, t, 0)));
            left = right;
            fs->nregs = t + 1;
          } else {
            fs->emit(mk_iABC(OP_MOVE, dst, t, 0));
            uint32_t j2 = fs->emit(mk_iJ(OP_JMP, 0));
            for (uint32_t fj : false_js)  // 只改偏移，保留原条件寄存器
              fs->set_sbx(fj, OP_JMPF, i_a(fs->code[fj]), (int32_t)(fs->here() - fj - 1));
            fs->emit(mk_iABC(OP_LOADFALSE, dst, 0, 0));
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
        if (err.msg.size()) return 0;
        fs->kname_op(OP_GETFIELD, obj, obj, e->str);
        return obj;
      }
      case NK_OptAttr: {  // a?.b：a 为 None → None；op=1（a??.b）→ 缺属性亦 None
        int obj = exp(fs, e->a);
        if (err.msg.size()) return 0;
        if (e->op == 1) {  // 全吞：单指令（None 接收者/缺失归一为 None）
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
      case NK_OptCall: {  // f?.(args)：f 为 None → None 且实参不求值（仅位置实参）
        int callee = exp(fs, e->a);
        if (err.msg.size()) return 0;
        // 实参直写 callee+1.. 须含基址校验绝对寄存器顶（iABC 8 位字段 + 250 帧上限）；
        // 末个实参的求值临时槽 = callee+k+1，须 ≤ 249
        if (callee + 1 + (int)e->kids.size() > 249) {
          *fs->err = {e->line, "too many arguments"}; return 0;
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
          if (err.msg.size()) return 0;
        }
        fs->nregs = callee + 1 + (int)e->kids.size();
        fs->emit(mk_iABC(OP_CALL, callee, (int)e->kids.size() + 1, 0));
        fs->code[jend] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jend - 1));
        fs->nregs = callee + 1;
        return callee;
      }
      case NK_OptSub: {  // a?.[i]；op=1（a??.[i]）→ 缺键/越界亦 None
        if (e->b->kind == NK_Slice) { *fs->err = {e->line, "optional slice is not supported"}; return 0; }
        int obj = exp(fs, e->a);
        if (err.msg.size()) return 0;
        int key = exp(fs, e->b);
        if (err.msg.size()) return 0;
        int dst = fs->reg();
        if (e->op == 1) {  // 全吞：单指令
          fs->emit(mk_iABC(OP_TRYGETTABLE, dst, obj, key));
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
        if (e->b->kind == NK_Slice) return gen_slice_sub(fs, e);
        int obj = exp(fs, e->a);
        if (err.msg.size()) return 0;
        int key = exp(fs, e->b);
        if (err.msg.size()) return 0;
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
        if (err.msg.size()) return 0;
        if (e->kids.size() > 127) { *fs->err = {e->line, "dict literal too long"}; return 0; }
        // dst+1/dst+2 直写：reg() 在 nregs==249 时仍返回 249，直接 +2 会越 250 上限
        //（空字面量只用 dst，不放这条限制）
        if (!e->kids.empty() && dst + 3 > 250) { *fs->err = {e->line, "dict literal too long"}; return 0; }
        // C=非星号对子数：VM 一次性预置 entries/index，避免逐条插入触发 log N 次 rehash
        uint32_t plain = 0;
        for (Node* pr : e->kids) if (!pr->star) plain++;
        fs->emit(mk_iABC(OP_NEWDICT, dst, 0, (int)plain));
        for (Node* pr : e->kids) {
          if (pr->star) {
            int f = fs->reg();
            if (err.msg.size()) return 0;
            if (f + 3 > 250) { *fs->err = {e->line, "dict literal too long"}; return 0; }
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__merge"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, dst, 0));
            fs->nregs = f + 3;  // exp_to 前抬高（同 gen_call 快路径纪律）
            exp_to(fs, pr->a, f + 2);
            if (err.msg.size()) return 0;
            fs->emit(mk_iABC(OP_CALL, f, 3, 0));
            fs->nregs = f;
            continue;
          }
          exp_to(fs, pr->a, dst + 1);
          if (err.msg.size()) return 0;
          exp_to(fs, pr->b, dst + 2);
          if (err.msg.size()) return 0;
          fs->emit(mk_iABC(OP_DICT_INSERT, dst, dst + 1, dst + 2));
          fs->nregs = dst + 3;
        }
        return dst;
      }
      case NK_SetE: {
        int dst = fs->reg();
        if (err.msg.size()) return 0;
        // dst+1 直写：reg() 在 nregs==249 时仍返回 249，+1 即越 250 上限（空字面量只用 dst）
        if (!e->kids.empty() && dst + 2 > 250) { *fs->err = {e->line, "set literal too long"}; return 0; }
        bool has_star = false;
        for (Node* el : e->kids)
          if (el->unpack) { has_star = true; break; }
        if (has_star) {
          if (e->kids.size() > 250) { *fs->err = {e->line, "set literal too long"}; return 0; }
          int save = fs->nregs;
          fs->emit(mk_iABC(OP_NEWLIST, dst, 0, 0));
          for (Node* k : e->kids) {
            if (k->unpack) {
              int f = fs->reg();
              if (err.msg.size()) return 0;
              if (f + 3 > 250) { *fs->err = {e->line, "set literal too long"}; return 0; }
              fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__extend"))));
              fs->emit(mk_iABC(OP_MOVE, f + 1, dst, 0));
              fs->nregs = f + 3;  // exp_to 前抬高（同 gen_call 快路径纪律）
              exp_to(fs, k, f + 2);
              if (err.msg.size()) return 0;
              fs->emit(mk_iABC(OP_CALL, f, 3, 0));
              fs->nregs = f;
            } else {
              fs->nregs = dst + 2;
              exp_to(fs, k, dst + 1);
              if (err.msg.size()) return 0;
              fs->emit(mk_iABC(OP_LIST_APPEND, dst, dst + 1, 0));
              fs->nregs = dst + 2;
            }
          }
          int f = fs->reg();
          fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("set"))));
          fs->emit(mk_iABC(OP_MOVE, f + 1, dst, 0));
          fs->emit(mk_iABC(OP_CALL, f, 2, 0));
          fs->emit(mk_iABC(OP_MOVE, dst, f, 0));
          fs->nregs = save > dst + 1 ? save : dst + 1;
          return dst;
        }
        if (e->kids.size() > 250) { *fs->err = {e->line, "set literal too long"}; return 0; }
        fs->emit(mk_iABC(OP_NEWSET, dst, 0, (int)e->kids.size()));
        for (Node* el : e->kids) {
          exp_to(fs, el, dst + 1);
          if (err.msg.size()) return 0;
          fs->emit(mk_iABC(OP_SET_INSERT, dst, dst + 1, 0));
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
        if (err.msg.size()) return 0;
        int dst = fs->reg();
        uint32_t jf = fs->emit(mk_iAsBx(OP_JMPF, c, 0));
        exp_to(fs, e->b, dst);
        if (err.msg.size()) return 0;
        uint32_t jend = fs->emit(mk_iJ(OP_JMP, 0));
        fs->set_sbx(jf, OP_JMPF, c, (int32_t)(fs->here() - jf - 1));
        exp_to(fs, e->c, dst);
        if (err.msg.size()) return 0;
        fs->code[jend] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jend - 1));
        return dst;
      }
      case NK_Yield: {
        fs->flags |= PF_GENERATOR;
        if (e->op == 2) {
          int dst = fs->reg();
          int src = exp(fs, e->a);
          if (err.msg.size()) return 0;
          return gen_await_to(fs, dst, src);
        }

        if (e->op == 1) {  // yield from X：与 await 同一委托序列
          int dst = fs->reg();
          int src = exp(fs, e->a);
          if (err.msg.size()) return 0;
          return gen_yf_seq(fs, dst, src, "__yf_iter");
        }
        int dst = fs->reg();
        if (e->a) {
          exp_to(fs, e->a, dst);
          if (err.msg.size()) return 0;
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
          fs->emit(mk_iABC(OP_YIELD, f, 0, 0));
          fs->emit(mk_iABC(OP_RESUMEVAL, dst, 0, 0));
          fs->nregs = f + 1;
          return dst;
        }
        fs->emit(mk_iABC(OP_YIELD, dst, 0, 0));
        fs->emit(mk_iABC(OP_RESUMEVAL, dst, 0, 0));
        return dst;
      }
      case NK_Comp:
        return gen_compr(fs, e);
      case NK_FStr:
        return gen_fstr(fs, e);
      case NK_Walrus: {
        int v = exp(fs, e->b);
        if (err.msg.size()) return 0;
        store_name(fs, e->a, v);
        return v;
      }
      default:
        *fs->err = {e->line, "internal: bad expr node"};
        return 0;
    }
  }

  void exp_to(FnState* fs, Node* e, int want) {
    int r = exp(fs, e);
    if (err.msg.size()) return;
    if (r != want) fs->emit(mk_iABC(OP_MOVE, want, r, 0));
    if (fs->nregs <= want) fs->nregs = want + 1;
  }

  // ---- 常量折叠 ----
  // 纯字面量子集求值：两侧均折得值 → pyl_arith/pyl_cmp 一次算出入常量池。
  bool fold_const(const Node* n, Value* out, int depth = 0) {
    // 深度护栏：64 层外的子树不折（正常表达式常量远浅于此）
    if (depth > 64) return false;
    switch (n->kind) {
      case NK_Num:
        // op==2 是大整数字面量（str=数字串 ival=进制，非 double！）——不折（走原常量路径）。
        if (n->op == 2) return false;
        if (n->op != 0) { *out = v_dblv(n->dval); return true; }
        *out = i_fits48(n->ival) ? v_int48(n->ival) : pyl_int(vm, n->ival);
        return true;
      case NK_Str:
        *out = v_ptrv(n->str);
        return true;
      case NK_True: *out = VAL_TRUE; return true;
      case NK_False: *out = VAL_FALSE; return true;
      case NK_None: *out = VAL_NONE; return true;
      case NK_Bytes:
        if (vm.compile_roots_n >= 200) return false;
        *out = v_ptrv(pyl_new_bytes(vm, n->str->data, n->str->len));
        vm.compile_roots[vm.compile_roots_n++] = *out;
        return true;
      case NK_UnaryOp: {
        Value v;
        if (n->op == P_PLUS) {  // +True→int(1)；数值保原值；str/bytes 不折（运行期 TypeError）
          if (!fold_const(n->a, &v, depth + 1)) return false;
          if (v_is_bool(v)) { *out = pyl_int(vm, v == VAL_TRUE ? 1 : 0); return true; }
          if (v_is_int(v) || v_is_double(v)) { *out = v; return true; }
          return false;
        }
        if (n->op != P_MINUS && n->op != P_BNOT) return false;  // not 字面量折叠留给比较链
        if (!fold_const(n->a, &v, depth + 1)) return false;
        if (v_is_double(v)) {
          if (n->op != P_MINUS) return false;
          *out = v_dblv(-v_dbl(v));
          return true;
        }
        if (!v_is_int(v)) return false;
        int64_t x = v_int(v);
        if (n->op == P_MINUS) {
          if (x == INT64_MIN) return false;  // -(-2^63) 升 bigint：留运行时
          *out = pyl_int(vm, -x);  // int48 域外自动装箱 Int64（恒定值，池支持）
          return true;
        }
        if (x < -(1ll << 31) || x > (1ll << 31) - 1) return false;  // ~域
        *out = v_int48(~x);
        return true;
      }
      case NK_BinOp: {
        if (n->op == P_AT || n->op == P_QQ || n->op == P_PIPE) return false;
        Value a, b;
        if (!fold_const(n->a, &a, depth + 1) || !fold_const(n->b, &b, depth + 1)) return false;
        Op op = pop_to_op(n->op);
        if (op == OP_COUNT) return false;
        bool ai = v_is_int(a), bi = v_is_int(b);
        bool ad = v_is_double(a), bd = v_is_double(b);
        bool as = v_is_ptr(a) && v_ptr(a)->tt == T_STR;
        bool bs = v_is_ptr(b) && v_ptr(b)->tt == T_STR;
        bool aby = v_is_ptr(a) && v_ptr(a)->tt == T_BYTES;
        bool bby = v_is_ptr(b) && v_ptr(b)->tt == T_BYTES;
        // 数值域（int/double 两两混合）：除族零守卫（int 0 与 double 0.0 都抛）。
        if ((op == OP_SHL || op == OP_SHR || op == OP_BAND || op == OP_BOR || op == OP_BXOR) &&
            !(ai && bi))
          return false;
        if ((ai || ad) && (bi || bd)) {
          if ((op == OP_DIV || op == OP_IDIV || op == OP_MOD) &&
              (bi && v_int(b) == 0) && (bd ? v_dbl(b) == 0.0 : true))
            return false;
          if ((op == OP_DIV || op == OP_IDIV || op == OP_MOD) && bd && v_dbl(b) == 0.0)
            return false;
          if (op == OP_POW && ai && bi) {
            int64_t base = v_int(a), ex = v_int(b);
            if (base > (1ll << 32) || base < -(1ll << 32) || ex < 0 || ex > 64) return false;
            unsigned __int128 mag = base < 0 ? (unsigned __int128)(-(base + 1)) + 1
                                             : (unsigned __int128)base;
            if (mag > 1) {
              unsigned bits = 0;
              while (mag) { bits++; mag >>= 1; }
              if ((unsigned __int128)bits * (unsigned)ex > 128) return false;
            }
          } else if (op == OP_POW && (ad || bd)) {
            // 0.0 ** 负数在运行期抛 ZeroDivisionError：编译期不得折叠（否则合法源码编译失败）
            double base = ai ? (double)v_int(a) : (ad ? v_dbl(a) : 0.0);
            bool bneg = bi ? v_int(b) < 0 : (bd && v_dbl(b) < 0.0);
            if (base == 0.0 && bneg) return false;
            // 浮点幂：inf/nan 结果无妨（恒定值）；巨数照算——double 溢出自身=inf 不挂死
          }
          if ((op == OP_SHL || op == OP_SHR) && bi) {
            int64_t sh = v_int(b);
            if (sh < 0 || sh > 63) return false;
          }
          if (op == OP_MUL && ai && bi) {
            int64_t x = v_int(a), y = v_int(b);
            unsigned __int128 ux = x < 0 ? (unsigned __int128)(-(x + 1)) + 1 : (unsigned __int128)x;
            unsigned __int128 uy = y < 0 ? (unsigned __int128)(-(y + 1)) + 1 : (unsigned __int128)y;
            if (x != 0 && y != 0 && ux * uy > (unsigned __int128)(1ull << 62)) return false;
          }
          *out = pyl_arith(vm, op, a, b);
          return true;
        }
        // 文本域：str+str / bytes+bytes 拼接；str*n / bytes*n（与 n*str / n*bytes）重复
        if (op == OP_ADD) {
          if ((as && bs) || (aby && bby)) {
            if ((uint64_t)((Str*)v_ptr(a))->len + (uint64_t)((Str*)v_ptr(b))->len > (1u << 20))
              return false;
            *out = pyl_arith(vm, op, a, b);
            return true;
          }
          return false;
        }
        if (op == OP_MUL) {
          Value sv = VAL_NONE;
          int64_t cnt = 0;
          if ((as || aby) && bi) { sv = a; cnt = v_int(b); }
          else if ((bs || bby) && ai) { sv = b; cnt = v_int(a); }
          if (v_is_ptr(sv)) {
            uint64_t unit = ((Str*)v_ptr(sv))->len;  // Bytes 同型布局（len 字段同偏移）
            if (cnt <= 0) {  // cnt<=0 恒空串；按文本侧自身类型取同型空
              *out = as || bs ? v_ptrv(pyl_str_new(vm, "", 0, false))
                              : v_ptrv(pyl_new_bytes(vm, "", 0));
              return true;
            }
            if (cnt > 4096 || unit * (uint64_t)cnt > (1u << 20)) return false;
            *out = pyl_arith(vm, op, a, b);
            return true;
          }
        }
        return false;
      }
      case NK_Compare: {
        if (n->ops.size() != 1) return false;  // 链式不折（中途求值语义）
        Value a, b;
        if (!fold_const(n->a, &a, depth + 1) || !fold_const(n->kids[0], &b, depth + 1)) return false;
        auto numeric = [](Value v) { return v_is_int(v) || v_is_double(v); };
        bool ok = (numeric(a) && numeric(b)) ||
                  (v_is_ptr(a) && v_ptr(a)->tt == T_STR && v_is_ptr(b) && v_ptr(b)->tt == T_STR) ||
                  (v_is_ptr(a) && v_ptr(a)->tt == T_BYTES && v_is_ptr(b) && v_ptr(b)->tt == T_BYTES);
        if (!ok) return false;
        int c = pyl_cmp(vm, a, b, 0);
        if (c == 2) return false;  // NaN 无序：留运行时
        bool r;
        switch (n->ops[0]) {
          case P_LT: r = c < 0; break;
          case P_LE: r = c <= 0; break;
          case P_GT: r = c > 0; break;
          case P_GE: r = c >= 0; break;
          case P_EQ: r = c == 0; break;
          case P_NE: r = c != 0; break;
          default: return false;
        }
        *out = r ? VAL_TRUE : VAL_FALSE;
        return true;
      }
      default:
        return false;
    }
  }
  // 折叠结果发射：bool/None 走专用指令免常量池；int 小值 LOADI；其余入池 LOADK
  int emit_const_value(FnState* fs, Value v) {
    int dst = fs->reg();
    if (v == VAL_TRUE) { fs->emit(mk_iABC(OP_LOADTRUE, dst, 0, 0)); return dst; }
    if (v == VAL_FALSE) { fs->emit(mk_iABC(OP_LOADFALSE, dst, 0, 0)); return dst; }
    if (v == VAL_NONE) { fs->emit(mk_iABC(OP_LOADNIL, dst, 0, 0)); return dst; }
    if (v_is_int(v)) {
      int64_t i = v_int(v);
      if (i >= -65535 && i <= 65535) { fs->emit(mk_iAsBx(OP_LOADI, dst, (int32_t)i)); return dst; }
      fs->emit(mk_iABx(OP_LOADK, dst, fs->kint(i)));
      return dst;
    }
    fs->emit(mk_iABx(OP_LOADK, dst, fs->kconst(v)));
    return dst;
  }

  static Op pop_to_op(int op) {
    switch (op) {
      case P_PLUS: return OP_ADD;
      case P_MINUS: return OP_SUB;
      case P_STAR: return OP_MUL;
      case P_SLASH: return OP_DIV;
      case P_DSLASH: return OP_IDIV;
      case P_MOD: return OP_MOD;
      case P_DSTAR: return OP_POW;
      case P_BAND: return OP_BAND;
      case P_BOR: return OP_BOR;
      case P_BXOR: return OP_BXOR;
      case P_SHL: return OP_SHL;
      case P_SHR: return OP_SHR;
      default: return OP_COUNT;
    }
  }

  // ---- 比较跳转融合 ----
  // 仅语句级 if/while 的"比较直接喂 JMPF"形态
  bool try_fused_cmp_jmp(FnState* fs, Node* cond, uint32_t* jf_out, int* cond_reg) {
    if (!cond || cond->kind != NK_Compare || cond->ops.size() != 1) return false;
    int op = cond->ops[0];
    Op fo;
    switch (op) {
      case P_LT: fo = OP_FCMPLT; break;
      case P_LE: fo = OP_FCMPLE; break;
      case P_GT: fo = OP_FCMPGT; break;
      case P_GE: fo = OP_FCMPGE; break;
      case P_EQ: fo = OP_FCMPEQ; break;
      case P_NE: fo = OP_FCMPNE; break;
      default: return false;
    }
    int left = exp(fs, cond->a);
    if (err.msg.size()) return false;
    int right = exp(fs, cond->kids[0]);
    if (err.msg.size()) return false;
    int tmp = fs->reg();  // 慢路径 dst 临时（快路径不写）
    *cond_reg = tmp;
    fs->emit(mk_iABC(fo, left, right, tmp));
    // 占位：与 JMPF 同宽（iAsBx）
    *jf_out = fs->emit(mk_iAsBx(OP_JMPF, tmp, 0));
    return true;
  }

  void emit_cmp(FnState* fs, int op, int dst, int a, int b) {
    Op o;
    bool negate = false;
    switch (op) {
      case P_LT: o = OP_ISLT; break;
      case P_GT: o = OP_ISGT; break;
      case P_LE: o = OP_ISLE; break;
      case P_GE: o = OP_ISGE; break;
      case P_EQ: o = OP_ISEQ; break;
      case P_NE: o = OP_ISNE; break;
      case 100: o = OP_IN; break;                 // in
      case 102: o = OP_IN; negate = true; break;  // not in
      case 101: o = OP_ISID; break;               // is
      case 103: o = OP_ISID; negate = true; break;
      default: o = OP_ISEQ; break;
    }
    fs->emit(mk_iABC(o, dst, a, b));
    if (negate) fs->emit(mk_iABC(OP_NOT, dst, dst, 0));
  }

  int emit_seq(FnState* fs, Node* e, int dst, bool is_tuple) {
    // 元素直写 dst+1.. 含基址校验（原只查元素数，dst>0 时可越 250 帧上限）
    if (dst + 1 + (int)e->kids.size() > 250) { *fs->err = {e->line, "literal too long"}; return 0; }
    bool has_star = false;
    for (Node* k : e->kids)
      if (k->unpack) { has_star = true; break; }
    if (!has_star) {
      int save = fs->nregs;
      for (size_t i = 0; i < e->kids.size(); i++) {
        exp_to(fs, e->kids[i], dst + 1 + (int)i);
        if (err.msg.size()) return 0;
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
    for (Node* k : e->kids) {
      if (k->unpack) {
        int f = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__extend"))));
        fs->emit(mk_iABC(OP_MOVE, f + 1, dst, 0));
        fs->nregs = f + 3;  // exp_to 前抬高：子表达式临时位不得压过实参位 f+1/f+2
        exp_to(fs, k, f + 2);
        if (err.msg.size()) return 0;
        fs->emit(mk_iABC(OP_CALL, f, 3, 0));
        fs->nregs = f;
      } else {
        fs->nregs = dst + 2;
        exp_to(fs, k, dst + 1);
        if (err.msg.size()) return 0;
        fs->emit(mk_iABC(OP_LIST_APPEND, dst, dst + 1, 0));
        fs->nregs = dst + 2;
      }
    }
    if (is_tuple) {
      int f = fs->reg();
      fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("tuple"))));
      fs->emit(mk_iABC(OP_MOVE, f + 1, dst, 0));
      fs->emit(mk_iABC(OP_CALL, f, 2, 0));
      fs->emit(mk_iABC(OP_MOVE, dst, f, 0));
      fs->nregs = f + 2;
    }
    fs->nregs = save > dst + 1 ? save : dst + 1;
    return dst;
  }

  int gen_slice_sub(FnState* fs, Node* e) {
    int obj = exp(fs, e->a);
    if (err.msg.size()) return 0;
    Node* s = e->b;
    int f = fs->reg();
    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("slice"))));
    int base = f + 1;
    for (int i = 0; i < 3; i++) {
      Node* part = i == 0 ? s->a : i == 1 ? s->b : s->c;
      if (part) {
        exp_to(fs, part, base + i);
        if (err.msg.size()) return 0;
      } else {
        fs->emit(mk_iABC(OP_LOADNIL, base + i, 0, 0));
        fs->nregs = base + i + 1;
      }
    }
    fs->emit(mk_iABC(OP_CALL, f, 4, 0));
    fs->emit(mk_iABC(OP_GETTABLE, obj, obj, f));
    fs->nregs = obj + 1;
    return obj;
  }

  // 目标语境的 slice 构造（l[1:3] = x / del l[1:3]）：返回 slice 对象寄存器
  int gen_slice_value(FnState* fs, Node* s) {
    int f = fs->reg();
    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("slice"))));
    int base = f + 1;
    for (int i = 0; i < 3; i++) {
      Node* part = i == 0 ? s->a : i == 1 ? s->b : s->c;
      if (part) {
        exp_to(fs, part, base + i);
        if (err.msg.size()) return 0;
      } else {
        fs->emit(mk_iABC(OP_LOADNIL, base + i, 0, 0));
        fs->nregs = base + i + 1;
      }
    }
    fs->emit(mk_iABC(OP_CALL, f, 4, 0));
    return f;
  }

  // 慢路径实参装载：位置实参（含 * 展开）追加进 lreg 的 List，关键字实参与 ** 展开进 kreg 的 Dict。
  int gen_args_slow(FnState* fs, Node* args, int lreg) {
    int kreg = 0;
    bool kw_made = false;
    size_t ki = 0;
    for (size_t ai = 0; ai < args->kids.size(); ai++) {
      Node* a = args->kids[ai];
      // 星号展开独立标志；NK_Comp.star 是"生成器实参"标志（f(x for x in y)）
      if (a->unpack) {
        int r = exp(fs, a);
        if (err.msg.size()) return 0;
        int f = fs->reg();
        fs->nregs = f + 3;  // 写 f+1 / f+2 之前抬高水位（maxstack 依据是峰值）——同下方关键字分支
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
        if (err.msg.size()) return 0;
        int f = fs->reg();
        fs->nregs = f + 3;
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
        fs->emit(mk_iABx(OP_LOADK, kreg + 1, fs->kstr(args->names[ki])));
        fs->nregs = kreg + 2;
        int r = exp(fs, a);
        if (err.msg.size()) return 0;
        fs->emit(mk_iABC(OP_MOVE, kreg + 2, r, 0));
        fs->emit(mk_iABC(OP_DICT_INSERT, kreg, kreg + 1, kreg + 2));
        fs->nregs = kreg + 1;
        ki++;
      } else {
        int r = exp(fs, a);
        if (err.msg.size()) return 0;
        fs->emit(mk_iABC(OP_LIST_APPEND, lreg, r, 0));
        // 值已入列表即消费——仅高水位时回落复用临时槽（解锁 250+ 实参；常规调用保持原水位不动——存量 codegen 对参数区上方的活跃寄存器有隐式依赖，无条件下沉在 threads+stress 下致值损坏，见审核轮复盘）。P1：回落下限不得低于 kreg+1——kwargs 先行时 kreg 就在lreg+1，深表达式推高水位后回落到 lreg+1，下一个位置实参的临时槽直写 kreg 覆写kwargs 字典槽
        if (fs->nregs > 200) {
          int floor = kw_made ? kreg + 1 : lreg + 1;
          fs->nregs = fs->nregs > floor ? floor : fs->nregs;
        }
      }
    }
    return kw_made ? kreg + 1 : 0;
  }

  // ============ 调用 ============
  int gen_call(FnState* fs, Node* e) {
    // a?.m(args) / a??.m(args)：receiver 为 None（及 ??. 的方法缺失）→ 整体 None 且不求值实参
    if (e->a->kind == NK_OptAttr) {
      Node* oa = e->a;
      int obj = exp(fs, oa->a);
      if (err.msg.size()) return 0;
      int callee = fs->reg();
      uint32_t jend;
      if (oa->op == 1) {  // 全吞：TRYGETFIELD 自带 None/缺失归一，仅需对结果判 None 跳过调用
        fs->kname_op(OP_TRYGETFIELD, callee, obj, oa->str);
        int isn = fs->reg();
        fs->emit(mk_iABC(OP_ISNONE, isn, callee, 0));
        uint32_t jcall = fs->emit(mk_iAsBx(OP_JMPF, isn, 0));
        fs->emit(mk_iABC(OP_LOADNIL, callee, 0, 0));
        jend = fs->emit(mk_iJ(OP_JMP, 0));
        fs->set_sbx(jcall, OP_JMPF, isn, (int32_t)(fs->here() - jcall - 1));
      } else {  // 只防 None 接收者：条件 GETFIELD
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
      for (Node* a : e->kids)
        if (a->unpack || a->dstar) complex_args = true;
      if (complex_args) {
        int lreg = fs->reg();
        if (err.msg.size()) return 0;
        fs->emit(mk_iABC(OP_NEWLIST, lreg, 0, 0));
        int c_op = gen_args_slow(fs, e, lreg);
        if (err.msg.size()) return 0;
        fs->emit(mk_iABC(OP_CALL_LIST, callee, lreg, c_op));
      } else {
        // 实参直写（与快路径同构）
        for (size_t i = 0; i < e->kids.size(); i++) {
          fs->nregs = callee + 2 + (int)i;
          exp_to(fs, e->kids[i], callee + 1 + (int)i);
          if (err.msg.size()) return 0;
        }
        fs->nregs = callee + 1 + (int)e->kids.size();
        fs->emit(mk_iABC(OP_CALL, callee, (int)e->kids.size() + 1, 0));
      }
      fs->code[jend] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jend - 1));
      fs->nregs = callee + 1;
      return callee;
    }
    bool has_star = false, has_dstar = false;
    for (Node* a : e->kids) {
      if (a->unpack) has_star = true;   // 星号展开独立标志（NK_Comp.star 是"生成器"标志）
      if (a->dstar) has_dstar = true;
    }
    bool has_kw = !e->names.empty() || has_dstar;
    if (e->a->kind == NK_Attribute && !has_kw && !has_star) {
      Node* at = e->a;
      int obj = exp(fs, at->a);  // 只求值一次（旧版超界回退到通用路径会二次求值接收者）
      if (err.msg.size()) return 0;
      if (obj + 2 + (int)e->kids.size() <= 249) {  // 末个实参的求值临时槽 = obj+k+2，须 ≤ 249
        fs->nregs = obj + 2;  // obj+1 预留 self
        fs->kname_op(OP_SELF, obj, obj, at->str);
        for (size_t i = 0; i < e->kids.size(); i++) {
          fs->nregs = obj + 3 + (int)i;
          exp_to(fs, e->kids[i], obj + 2 + (int)i);
          if (err.msg.size()) return 0;
        }
        fs->nregs = obj + 2 + (int)e->kids.size();
        fs->emit(mk_iABCk(OP_CALL, obj, (int)e->kids.size() + 2, 0, 1));  // k=1：A+1=self/哨兵
        fs->nregs = obj + 1;
        return obj;
      }
      // 寄存器不足以走 SELF 快路径：复用已求值的接收者走 GETFIELD + 实参表慢路径（不再二次求值）
      fs->nregs = obj + 1;
      int f = fs->reg();
      if (err.msg.size()) return 0;
      fs->kname_op(OP_GETFIELD, f, obj, at->str);
      int lreg = fs->reg();
      if (err.msg.size()) return 0;
      fs->emit(mk_iABC(OP_NEWLIST, lreg, 0, 0));
      int c_op = gen_args_slow(fs, e, lreg);
      if (err.msg.size()) return 0;
      fs->emit(mk_iABC(OP_CALL_LIST, f, lreg, c_op));
      fs->nregs = f + 1;
      return f;
    }
    int callee = exp(fs, e->a);
    if (err.msg.size()) return 0;
    if (!has_kw && !has_star && callee + 1 + (int)e->kids.size() <= 249) {  // 末个实参求值临时槽 = callee+k+1，须 ≤ 249
      // 快路径：参数直写到 callee+1..（省去临时寄存器中转）
      for (size_t i = 0; i < e->kids.size(); i++) {
        fs->nregs = callee + 2 + (int)i;
        exp_to(fs, e->kids[i], callee + 1 + (int)i);
        if (err.msg.size()) return 0;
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
    if (err.msg.size()) return 0;
    fs->emit(mk_iABC(OP_CALL_LIST, callee, lreg, c_op));
    fs->nregs = callee + 1;
    return callee;
  }

  // ============ f-string ============
  Node* parse_subexpr(const std::string& src, uint32_t line) {
    size_t b = src.find_first_not_of(" \t\r\n");
    std::string body = b == std::string::npos ? std::string() : src.substr(b);
    CxxGuard<std::string> gbody(vm, &body);
    while (!body.empty() && (body.back() == ' ' || body.back() == '\t' || body.back() == '\r' || body.back() == '\n'))
      body.pop_back();
    Lexer lex(vm, body.data(), (uint32_t)body.size(), chunkname);
    CxxGuard<Lexer> glex(vm, &lex);
    lex.line = line ? line : 1;  // 子表达式行号继承 f-string 所在行（否则诊断掉到 line 1）
    std::vector<Token> toks = lex.run();
    CxxGuard<std::vector<Token>> gtoks(vm, &toks);
    if (lex.err.msg.size()) {
      err = {line, "invalid f-string expression: " + lex.err.msg};
      return nullptr;
    }
    // 每编译单元独立 arena：析构即释放 f-string 子表达式的 Node 块（旧版 static thread_local 无界泄漏）
    Parser ps(vm, std::move(toks), sub_arena, chunkname);
    CxxGuard<Parser> gps(vm, &ps);
    Node* n = ps.parse_exprlist();  // f"{1, 2}" 允许顶层元组表达式
    if (ps.err.msg.size()) {
      err = {line, "invalid f-string expression: " + ps.err.msg};
      return nullptr;
    }
    if (ps.cur().kind != TK_EOF && ps.cur().kind != TK_NEWLINE) {  // 合法表达式后还有残留 token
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
  int gen_fspec(FnState* fs, const std::string& spec, uint32_t line, int fspec_depth = 0) {
    if (fspec_depth >= 32) { *fs->err = {line, "too many nested format specs"}; return 0; }
    int dst = fs->reg();
    int start = dst + 1;
    // 直写 f+1/f+2 的临时窗：寄存器下标上限 249（reg() 在 249 仍合法，但 f+2 会越界）
    auto tmp_need = [&](int f, int span) -> bool {
      if (f + span > 250) { *fs->err = {line, "format spec too complex"}; return false; }
      if (f + span > fs->nregs) fs->nregs = f + span;  // 抬水位/峰值，maxstack 不靠事后反推
      return true;
    };
    int cnt = 0;
    std::string lit;
    CxxGuard<std::string> glit(vm, &lit);
    auto flush = [&]() {
      if (lit.empty()) return;
      if (start + cnt >= 250) { *fs->err = {line, "format spec too complex"}; lit.clear(); return; }
      fs->emit(mk_iABx(OP_LOADK, start + cnt,
                       fs->kstr(pyl_str_new(vm, lit.data(), (uint32_t)lit.size(), false))));
      fs->nregs = start + cnt + 1;
      cnt++;
      lit.clear();
    };
    size_t i = 0;
    while (i < spec.size()) {
      char c = spec[i];
      if (c == '{') {
        if (i + 1 < spec.size() && spec[i + 1] == '{') { lit.push_back('{'); i += 2; continue; }
        flush();
        if (err.msg.size()) return 0;
        size_t j = i + 1;
        std::string expr;
        CxxGuard<std::string> gexpr(vm, &expr);
        int depth = 0;
        char quote = 0;
        bool esc = false;
        while (j < spec.size()) {
          char d = spec[j];
          if (quote) {
            expr.push_back(d);
            if (esc) esc = false;
            else if (d == '\\') esc = true;
            else if (d == quote) quote = 0;
            j++;
            continue;
          }
          if (d == '\'' || d == '"') { quote = d; expr.push_back(d); j++; continue; }
          if (d == '(' || d == '[' || d == '{') { depth++; expr.push_back(d); j++; continue; }
          if (d == ')' || d == ']' || d == '}') {
            if (d == '}' && depth == 0) break;
            if (depth > 0) depth--;
            expr.push_back(d); j++;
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
          if (depth == 0 && d == ':') break;
          expr.push_back(d); j++;
        }
        if (j >= spec.size()) { *fs->err = {line, "unmatched '{' in format spec"}; return 0; }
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
        CxxGuard<std::string> gnested(vm, &nested);
        bool has_colon = false;
        if (j < spec.size() && spec[j] == ':') {
          has_colon = true;
          j++;
          int sdepth = 0;
          while (j < spec.size()) {
            char d = spec[j];
            if (d == '{') { sdepth++; nested.push_back(d); j++; continue; }
            if (d == '}') {
              if (sdepth == 0) break;
              sdepth--; nested.push_back(d); j++;
              continue;
            }
            nested.push_back(d); j++;
          }
        }
        if (j >= spec.size() || spec[j] != '}') {
          *fs->err = {line, "unmatched '{' in format spec"};
          return 0;
        }
        Node* sub = parse_subexpr(expr, line);
        if (!sub) return 0;
        int v = exp(fs, sub);
        if (err.msg.size()) return 0;
        if (conv == 'r') {
          int f = fs->reg();
          fs->emit(mk_iABC(OP_TOREPR, f, v, 0));
          v = f;
          fs->nregs = f + 1;
        } else if (conv == 's' || conv == 'a') {
          const char* nm = conv == 's' ? "str" : "ascii";
          int f = fs->reg();
          if (!tmp_need(f, 2)) return 0;
          fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c(nm))));
          fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
          fs->emit(mk_iABC(OP_CALL, f, 2, 0));
          v = f;
          fs->nregs = f + 1;
        } else if (!has_colon) {
          // 无转换、无规格：CPython 用 format(v, "")
          int f = fs->reg();
          if (!tmp_need(f, 3)) return 0;
          fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
          fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
          fs->emit(mk_iABx(OP_LOADK, f + 2, fs->kstr(fs->intern_c(""))));
          fs->emit(mk_iABC(OP_CALL, f, 3, 0));
          v = f;
          fs->nregs = f + 1;
        }
        if (has_colon) {
          int sp = gen_fspec(fs, nested, line, fspec_depth + 1);
          if (err.msg.size()) return 0;
          int f = fs->reg();
          if (!tmp_need(f, 3)) return 0;
          fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
          fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
          fs->emit(mk_iABC(OP_MOVE, f + 2, sp, 0));
          fs->emit(mk_iABC(OP_CALL, f, 3, 0));
          v = f;
          fs->nregs = f + 1;
        }
        if (start + cnt >= 250) { *fs->err = {line, "format spec too complex"}; return 0; }
        fs->emit(mk_iABC(OP_MOVE, start + cnt, v, 0));
        cnt++;
        fs->nregs = start + cnt;
        i = j + 1;
        continue;
      }
      if (c == '}') {
        if (i + 1 < spec.size() && spec[i + 1] == '}') { lit.push_back('}'); i += 2; continue; }
        lit.push_back('}'); i++;
        continue;
      }
      lit.push_back(c);
      i++;
    }
    flush();
    if (err.msg.size()) return 0;
    if (cnt == 0) {
      fs->emit(mk_iABx(OP_LOADK, dst, fs->kstr(fs->intern_c(""))));
      fs->nregs = dst + 1;
      return dst;
    }
    fs->emit(mk_iABC(OP_CONCAT, dst, start, start + cnt - 1));
    fs->nregs = start + cnt;
    return dst;
  }

  int gen_fstr(FnState* fs, Node* e) {
    int dst = fs->reg();
    int start = dst + 1;
    if (err.msg.size()) return 0;
    int cnt = 0;
    // 结果槽（start+cnt）与 f+1/f+2 临时窗的边界必须在发射前判：写到 250 只能靠
    // finish_proto 的 code_hi 事后报"frame too large"，文案错且已经产出非法指令。
    auto slot_need = [&]() -> bool {
      if (start + cnt >= 250) { *fs->err = {e->line, "f-string too long"}; return false; }
      return true;
    };
    auto tmp_need = [&](int f, int span) -> bool {
      if (f + span > 250) { *fs->err = {e->line, "f-string too long"}; return false; }
      if (f + span > fs->nregs) fs->nregs = f + span;  // 抬水位/峰值，maxstack 不靠事后反推
      return true;
    };
    for (FStrPart& part : e->fparts) {
      if (part.lit && part.lit->len) {
        if (!slot_need()) return 0;
        fs->emit(mk_iABx(OP_LOADK, start + cnt, fs->kstr(part.lit)));
        fs->nregs = start + cnt + 1;  // 占位后推进水位，防表达式求值覆盖
        cnt++;
      }
      if (part.eq.size()) {
        if (!slot_need()) return 0;
        fs->emit(mk_iABx(OP_LOADK, start + cnt,
                         fs->kstr(pyl_str_new(vm, part.eq.data(), (uint32_t)part.eq.size(), false))));
        fs->nregs = start + cnt + 1;
        cnt++;
      }
      if (part.expr.size()) {
        Node* sub = parse_fstr_part(part, e->line);
        if (!sub) return 0;
        int v = exp(fs, sub);
        if (err.msg.size()) return 0;
        if (part.conv == 'r') {
          int f = fs->reg();
          if (err.msg.size()) return 0;
          fs->emit(mk_iABC(OP_TOREPR, f, v, 0));
          v = f;
          fs->nregs = f + 1;
        } else if (part.conv == 's' || part.conv == 'a' ||
                   (part.conv == 0 && part.spec.empty())) {
          // 无转换且无规格 → format(v, '')（调用 __format__，不能直接 OP_TOSTR）；
          // !a → ascii()（非 ASCII 转义，不能走 OP_TOSTR）
          if (part.conv == 'a') {
            int f = fs->reg();
            if (err.msg.size()) return 0;
            if (!tmp_need(f, 2)) return 0;
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("ascii"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
            fs->emit(mk_iABC(OP_CALL, f, 2, 0));
            v = f;
            fs->nregs = f + 1;
          } else if (part.conv == 0 && part.eq.size()) {
            int f = fs->reg();
            if (err.msg.size()) return 0;
            fs->emit(mk_iABC(OP_TOREPR, f, v, 0));  // {y=} 自文档：repr
            v = f;
            fs->nregs = f + 1;
          } else if (part.conv == 0) {
            int f = fs->reg();
            if (err.msg.size()) return 0;
            if (!tmp_need(f, 2)) return 0;
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
            fs->emit(mk_iABC(OP_CALL, f, 2, 0));
            v = f;
            fs->nregs = f + 1;
          } else {
            int f = fs->reg();
            if (err.msg.size()) return 0;
            fs->emit(mk_iABC(OP_TOSTR, f, v, 0));  // str
            v = f;
            fs->nregs = f + 1;
          }
        }
        if (part.spec.size()) {
          if (part.spec.find('{') != std::string::npos) {
            int sp = gen_fspec(fs, part.spec, e->line);
            if (err.msg.size()) return 0;
            int f = fs->reg();
            if (err.msg.size()) return 0;
            if (!tmp_need(f, 3)) return 0;
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
            fs->emit(mk_iABC(OP_MOVE, f + 2, sp, 0));
            fs->emit(mk_iABC(OP_CALL, f, 3, 0));
            v = f;
            fs->nregs = f + 1;
          } else {
            int f = fs->reg();
            if (err.msg.size()) return 0;
            if (!tmp_need(f, 3)) return 0;
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
            fs->emit(mk_iABx(OP_LOADK, f + 2, fs->kstr(pyl_str_new(vm, part.spec.data(), (uint32_t)part.spec.size(), false))));
            fs->emit(mk_iABC(OP_CALL, f, 3, 0));
            v = f;
            fs->nregs = f + 1;
          }
        }
        if (!slot_need()) return 0;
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

  // ============ def / lambda ============
  void scan_yield(Node* n, bool& found, bool ignore_await = false) {
    if (!n || found) return;
    GenGuard gg(exp_depth, &err, n->line);  // 表达式树按树深递归——护栏见 GenGuard
    if (!gg.ok) return;
    if (n->kind == NK_Def || n->kind == NK_Class || n->kind == NK_Lambda) return;
    if (n->kind == NK_Yield && !(ignore_await && n->op == 2)) { found = true; return; }
    if (n->kind == NK_If) {
      // elif 链按迭代展开：2000 级 elif 不应按递归深度计（否则误触 GEN_MAX_DEPTH）
      Node* cur = n;
      while (cur && cur->kind == NK_If && !found) {
        scan_yield(cur->a, found, ignore_await);
        for (Node* k : cur->kids) scan_yield(k, found, ignore_await);
        cur = cur->c;
      }
      if (cur && !found) scan_yield(cur, found, ignore_await);  // else 块/单语句
      return;
    }
    scan_yield(n->a, found, ignore_await);
    scan_yield(n->b, found, ignore_await);
    scan_yield(n->c, found, ignore_await);
    scan_yield(n->d, found, ignore_await);
    for (Node* k : n->kids) scan_yield(k, found, ignore_await);
  }

  // 限定名前缀（CPython __qualname__ 同型）：fs 的子项名字前面要接的串。
  static std::string fn_qual_prefix(const FnState* fs) {
    if (!fs || !fs->prev) return std::string();  // 模块层
    std::string own = fn_qual_prefix(fs->prev);
    if (!fs->name) return own;  // 匿名层（类型参数包装、thunk）：不贡献层级
    own += fs->name->data;
    return own + (fs->is_class_body ? "." : ".<locals>.");
  }

  // 跳转线程化（item 7）：把"跳到 JMP"的链收直。只改跳转操作数、不删指令——
  // 行表/列表/异常表/局部变量区间全部保持原下标，无重映射负担。
  static void thread_jumps(std::vector<Instruction>& code) {
    const int64_t n = (int64_t)code.size();
    for (int64_t i = 0; i < n; i++) {
      Op op = (Op)i_op(code[(size_t)i]);
      int32_t off;
      if (op == OP_JMP) off = i_sj(code[(size_t)i]);
      else if (op == OP_JMPF || op == OP_JMPT || op == OP_FORPREP)
        off = i_sbx(code[(size_t)i]);
      else continue;
      int64_t orig = i + 1 + off;
      int64_t t = orig;
      for (int guard = 0; guard < 64; guard++) {  // 连跳收直（自环/环链安全退出）
        if (t < 0 || t >= n) break;
        Instruction ti = code[(size_t)t];
        if (i_op(ti) != OP_JMP) break;
        int64_t t2 = t + 1 + i_sj(ti);
        if (t2 == t) break;
        t = t2;
      }
      if (t == orig) continue;
      int64_t noff = t - i - 1;
      if (op == OP_JMP) {
        if (noff < -(1ll << 24) || noff >= (1ll << 24)) continue;
        code[(size_t)i] = mk_iJ(OP_JMP, (int32_t)noff);
      } else {
        if (noff < -SBX_BIAS || noff > SBX_BIAS + 1) continue;
        code[(size_t)i] = mk_iAsBx(op, (int)i_a(code[(size_t)i]), (int32_t)noff);
      }
    }
  }

  Proto* finish_proto(FnState* fs, const char* name_c, int npos, Node* vararg, Node* kwarg,
                      std::vector<Str*>& param_names, std::vector<Str*>& kwonly_names, int nposonly = 0) {
    // nposonly：param_names 里开头几个是仅位置的（`/` 之前；PEP 570）
    thread_jumps(fs->code);
    Str* qual = nullptr;
    if (fs->name && fs->prev) qual = pyl_str_c(fs->vm, (fn_qual_prefix(fs->prev) + fs->name->data).c_str());
    // 窄字段上界：原先直接强转截断——子函数 / try 块超过 65535 个只标记前 65535 个（多出来的不被 GC 标记，OP_CLOSURE 仍会访问 ⇒ UAF）
    if (fs->protos.size() > 0xFFFF || fs->tryb.size() > 0xFFFF ||
        param_names.size() > 255 || kwonly_names.size() > 255 || npos < 0 || npos > 255) {
      *fs->err = {fs->cur_line, "too many nested functions, try blocks or parameters in one function"};
      return nullptr;
    }
    Proto* p = (Proto*)gc_alloc(fs->vm, T_PROTO, sizeof(Proto));
    memset((char*)p + sizeof(GCObject), 0, sizeof(Proto) - sizeof(GCObject));
    p->name = name_c ? pyl_str_c(fs->vm, name_c) : nullptr;
    p->source = fs->source;
    p->module_name = nullptr;
    p->doc = fs->doc;
    p->qualname = qual;
    p->first_line = fs->first_line;
    p->annot = fs->annot;
    p->code = (Instruction*)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->code.size() + 1) * sizeof(Instruction));
    if (!p->code) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }
    p->ncode = (uint32_t)fs->code.size();
    memcpy(p->code, fs->code.data(), fs->code.size() * sizeof(Instruction));
    p->lines = (uint32_t*)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->lines.size() + 1) * sizeof(uint32_t));
    if (!p->lines) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }
    memcpy(p->lines, fs->lines.data(), fs->lines.size() * sizeof(uint32_t));
    // 列号表（诊断；仅源码编译路径存在——.plc 反序列化侧恒 nullptr，运行时须判空）
    if (!fs->cols.empty()) {
      p->cols = (uint16_t*)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->cols.size() + 1) * sizeof(uint16_t));
      if (!p->cols) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }
      memcpy(p->cols, fs->cols.data(), fs->cols.size() * sizeof(uint16_t));
    }
    p->k = (Value*)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->k.size() + 1) * sizeof(Value));
    if (!p->k) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }
    p->nk = (uint32_t)fs->k.size();
    memcpy(p->k, fs->k.data(), fs->k.size() * sizeof(Value));
    // 编译可能在 GCS_SWEEP 内进行（import/eval 在清扫窗口里跑脚本）：Proto 为 OLD，常量里的
    // BigInt/元组等可搬类型是幼年——逐项登记 OLD→幼年边（精确记忆集后必需）。
    for (size_t ki = 0; ki < fs->k.size(); ki++) gc_barrier(fs->vm, (GCObject*)p, p->k[ki]);
    if (fs->protos.size() > 0xFFFFu) { *fs->err = {fs->cur_line, "too many nested functions"}; return nullptr; }
    p->protos = (Proto**)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->protos.size() + 1) * sizeof(Proto*));
    if (!p->protos) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }
    p->nprotos = (uint16_t)fs->protos.size();
    memcpy(p->protos, fs->protos.data(), fs->protos.size() * sizeof(Proto*));
    if (fs->upvals.size() + 1 > 255) { *fs->err = {fs->cur_line, "too many upvalues"}; return nullptr; }  // 防 uint8 截断
    Str* env_name = fs->intern_c("<env>");
    p->upvals = (UpvalDesc*)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->upvals.size() + 1) * sizeof(UpvalDesc));
    if (!p->upvals) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }
    p->upvals[0] = {env_name, 0, 0};
    for (size_t i = 0; i < fs->upvals.size(); i++) {
      p->upvals[i + 1].name = fs->upvals[i].name;
      p->upvals[i + 1].instack = fs->upvals[i].instack;
      p->upvals[i + 1].idx = fs->upvals[i].idx;
    }
    p->nupvals = (uint8_t)(fs->upvals.size() + 1);  // env 0 号（全部填充完再写计数）
    p->param_names = (Str**)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (param_names.size() + 1) * sizeof(Str*));
    if (!p->param_names) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }
    p->nparam_names = (uint8_t)param_names.size();
    memcpy(p->param_names, param_names.data(), param_names.size() * sizeof(Str*));
    p->kwonly_names = (Str**)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (kwonly_names.size() + 1) * sizeof(Str*));
    if (!p->kwonly_names) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }
    p->nkwonly = (uint8_t)kwonly_names.size();
    memcpy(p->kwonly_names, kwonly_names.data(), kwonly_names.size() * sizeof(Str*));
    p->nposonly = (uint8_t)nposonly;
    // v18：局部变量调试信息。唯一名表按 locals 顺序去重；条目带寄存器与生效区间。
    // "@" 开头是编译器合成名（推导式 @iter0/@acc、默认值 thunk 前缀等），不属于用户局部——
    // 不暴露给 f_locals/co_varnames。
    {
      std::vector<Str*> vnames;
      std::vector<ProtoLocalVar> lvs;
      CxxGuard<std::vector<Str*>> gvn(vm, &vnames);   // OOM 异常路径析构保护（审计-11 H14c）
      CxxGuard<std::vector<ProtoLocalVar>> glv(vm, &lvs);
      auto add_local = [&](const LocalVar& lv) {
        if (!lv.name || lv.name->len == 0 || lv.name->data[0] == '@') return;
        uint32_t vi = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < vnames.size(); i++)
          if (vnames[i] == lv.name) { vi = i; break; }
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
      for (const LocalVar& lv : fs->locals) add_local(lv);
      for (const LocalVar& lv : fs->extra_locals) add_local(lv);
      // Proto::nvarnames/nlocalvars 是 uint16（调试信息段与 .plc 格式口径）：超限必须报错，
      // 截断会让唯一名表尾部漏标（GC 泄漏）且 ProtoLocalVar::name 索引错位。
      if (vnames.size() > 0xFFFFu || lvs.size() > 0xFFFFu) {
        *fs->err = {fs->cur_line, "too many local variables"};
        return nullptr;
      }
      if (!vnames.empty()) {
        p->varnames = (Str**)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, vnames.size() * sizeof(Str*));
        if (!p->varnames) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }
        memcpy(p->varnames, vnames.data(), vnames.size() * sizeof(Str*));
        p->nvarnames = (uint16_t)vnames.size();
      }
      if (!lvs.empty()) {
        p->localvars = (ProtoLocalVar*)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0,
                                                       lvs.size() * sizeof(ProtoLocalVar));
        if (!p->localvars) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }
        memcpy(p->localvars, lvs.data(), lvs.size() * sizeof(ProtoLocalVar));
        p->nlocalvars = (uint16_t)lvs.size();
      }
    }
    if (fs->tryb.size() > 0xFFFFu) { *fs->err = {fs->cur_line, "too many try blocks"}; return nullptr; }
    p->tryb = (TryBlock*)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->tryb.size() + 1) * sizeof(TryBlock));
    if (!p->tryb) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }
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
    for (const TryGen& tg : fs->tryb)
      if ((int)tg.depth + 1 > code_hi) code_hi = (int)tg.depth + 1;
    if (code_hi > ms) ms = code_hi;
    if (ms < 4) ms = 4;
    // 帧大小上限 250（寄存器是 8 位操作数）：原先超了静默夹到 250——形参多时帧顶越过 maxstack，VM 按被夹小的 frame_top 清窗 / 扩栈，写越帧。
    if (ms > 250) { *fs->err = {fs->cur_line, "too many registers (frame too large: too many parameters?)"}; return nullptr; }
    p->maxstack = (uint8_t)ms;
    p->flags = fs->flags;
    return p;
  }

  // 默认值 thunk：默认表达式编译为闭包
  int gen_dflt_thunk(FnState* fs, Node* body, const std::vector<Str*>& prefix, bool ann_thunk = false) {
    FnState child(fs->vm);
    CxxGuard<FnState> gfn(fs->vm, &child);
    child.prev = fs;
    child.err = &err;
    child.chunkname = fs->chunkname;
    child.source = fs->source;
    child.name = nullptr;  // 匿名层：不贡献 __qualname__ 层级（其中若再嵌 lambda，限定名同 CPython）
    child.cur_line = body->line;
    child.cur_col = body->col;
    child.ann_thunk = ann_thunk;  // 注解 thunk：可直接捕获类体父作用域的局部名（见 capture_upval）
    std::set<Str*> bound, gdecl, nldecl;
    std::vector<Str*> order;
    collect_bound(body, bound, gdecl, nldecl, order);
    for (Str* s : prefix) bound.erase(s);  // 前缀形参在 thunk 内为局部（先于捕获）
    child.bound = bound;
    child.global_decl = gdecl;
    child.nonlocal_decl = nldecl;
    for (Str* s : prefix)
      child.locals.push_back({s, (uint8_t)child.locals.size(), false});
    for (Str* s : order) child.locals.push_back({s, (uint8_t)child.locals.size(), false});
    child.nregs = (int)child.locals.size();
    if (child.locals.size() > 250) { *fs->err = {body->line, "too many local variables"}; return 0; }
    int r = exp(&child, body);
    if (err.msg.size()) return 0;
    child.emit(mk_iABC(OP_RETURN, r, 0, 0));
    std::vector<Str*> no_kwonly;
    Proto* p = finish_proto(&child, "<dflt>", (int)prefix.size(), nullptr, nullptr,
                            const_cast<std::vector<Str*>&>(prefix), no_kwonly);
    if (!p) return 0;
    fs->protos.push_back(p);
    int dst = fs->reg();
    fs->emit(mk_iABx(OP_CLOSURE, dst, (int)fs->protos.size() - 1));
    return dst;
  }

  static bool is_const_default(const Node* n) {
    switch (n->kind) {
      case NK_Num: case NK_Str: case NK_Bytes:
      case NK_None: case NK_True: case NK_False:
        return true;
      case NK_UnaryOp:
        return n->op != KW_NOT && n->a && n->a->kind == NK_Num;
      case NK_TupleE:
        for (const Node* k : n->kids)
          if (!k || k->unpack || !is_const_default(k)) return false;
        return true;
      default:
        return false;
    }
  }
  // 默认值入表：不可变常量就地求值到寄存器，其余编译为 thunk（gen_dflt_thunk）
  int gen_dflt_value(FnState* fs, Node* body, const std::vector<Str*>& prefix) {
    if (is_const_default(body)) {
      int r = exp(fs, body);
      if (err.msg.size()) return 0;
      return r;
    }
    return gen_dflt_thunk(fs, body, prefix);
  }

  // ============ 注解模型 ============
  // 一条注解 = (名, 源码原文, thunk)：thunk 是无参嵌套函数（同默认值 thunk——捕获定义处的作用域），取 __annotations__ 时才调用求值。
  int gen_ann_add(FnState* fs, int t, Str* name, Str* src, Node* expr, const std::string& owner) {
    int f = fs->reg();
    int r_ann = fs->reg(), r_name = fs->reg(), r_src = fs->reg();
    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__ann_add__"))));
    if (t < 0) fs->emit(mk_iABC(OP_LOADNIL, r_ann, 0, 0));
    else fs->emit(mk_iABC(OP_MOVE, r_ann, t, 0));
    fs->emit(mk_iABx(OP_LOADK, r_name, fs->kstr(name)));
    fs->emit(mk_iABx(OP_LOADK, r_src, fs->kstr(src)));
    std::vector<Str*> none;
    gen_dflt_thunk(fs, expr, none, true);  // thunk 占下一个寄存器
    if (err.msg.size()) return -1;
    int r_owner = fs->reg();
    fs->emit(mk_iABx(OP_LOADK, r_owner, fs->kstr(fs->intern_c(owner.c_str()))));
    fs->emit(mk_iABC(OP_CALL, f, 6, 0));
    return f;
  }

  // 带注解的 def：逐条登记后 fn.__annotate__ = t。形参按定义序、return 殿后（CPython 同）
  void gen_def_annotate(FnState* fs, Node* e, int nparams_total, int dst) {
    int base = fs->nregs;
    std::string owner = fn_qual_prefix(fs) + e->str->data;
    int t = -1;
    for (int i = 0; i < nparams_total; i++) {
      Node* pa = e->kids[i];
      if (!pa->ann) continue;
      t = gen_ann_add(fs, t, pa->str, pa->ann_src, pa->ann, owner);
      if (err.msg.size()) return;
      fs->nregs = t + 1;  // 只保留累计元组，其余注解临时寄存器回收（≥42 参数不再触顶 250）
    }
    if (e->ann) {
      t = gen_ann_add(fs, t, fs->intern_c("return"), e->ann_src, e->ann, owner);
      if (err.msg.size()) return;
    }
    // fn.__annotate__ = t
    fs->kname_op(OP_SETFIELD, t, dst, fs->intern_c("__annotate__"));
    fs->kname_op(OP_SETFIELD, dst, t, fs->intern_c("__ann_owner__"));
    fs->nregs = base;
  }

  // 注解语句（PEP 526 / 649）。
  void gen_ann_stmt(FnState* fs, Node* n) {
    if (!n->kids.empty()) {
      // 属性/下标注解赋值：带值等价普通赋值；无值只求值目标的基对象/下标（不执行最终 getattr/getitem），
      // 注解表达式不求值也不进 __annotations__（CPython 3.15 同）。
      Node* t = n->kids[0];
      if (n->b) {
        int v = exp(fs, n->b);
        if (err.msg.size()) return;
        store_target(fs, t, v);
        return;
      }
      if (t->kind == NK_Attribute) {
        exp(fs, t->a);
      } else if (t->kind == NK_Subscript) {
        exp(fs, t->a);
        if (!err.msg.size() && t->b) {
          if (t->b->kind == NK_Slice) gen_slice_value(fs, t->b);
          else exp(fs, t->b);
        }
      }
      if (err.msg.size()) return;
      return;
    }
    if (n->b) {
      Node nm{};
      nm.kind = NK_Name;
      nm.str = n->str;
      nm.line = n->line;
      int v = exp(fs, n->b);
      if (err.msg.size()) return;
      store_name(fs, &nm, v);
    }
    if (!fs->is_class_body && fs->prev) return;  // 函数体
    int base = fs->nregs;
    std::string owner = fs->is_class_body
                            ? fn_qual_prefix(fs->prev) + (fs->name ? fs->name->data : "")
                            : std::string();
    Node an{};
    an.kind = NK_Name;
    an.str = fs->intern_c("__annotate__");
    an.line = n->line;
    int cur = exp(fs, &an);  // 当前值：None 或已建函数
    if (err.msg.size()) return;
    int t = gen_ann_add(fs, cur, n->str, n->ann_src, n->a, owner);
    if (err.msg.size()) return;
    store_name(fs, &an, t);
    fs->nregs = base;
  }

  // ============ 类型参数 ============
  // 类型参数作用域 = 一个匿名包装函数 w（prev = 定义处作用域）
  bool gen_tp_scope(FnState* fs, Node* e, FnState& w) {
    w.prev = fs;
    w.err = &err;
    w.chunkname = fs->chunkname;
    w.source = fs->source;
    w.name = nullptr;  // 匿名：不贡献 __qualname__ 层级
    w.tp_wrapper = true;
    w.cur_line = e->line;
    w.cur_col = e->col;
    std::set<Str*> bound, gdecl, nldecl;
    std::vector<Str*> order;
    for (Node* tp : e->tparams) {
      if (!bound.count(tp->str)) { bound.insert(tp->str); order.push_back(tp->str); }
      collect_bound(tp->a, bound, gdecl, nldecl, order);  // 上界 / 默认值里的海象等
      collect_bound(tp->b, bound, gdecl, nldecl, order);
    }
    w.bound = bound;
    w.global_decl = gdecl;
    w.nonlocal_decl = nldecl;
    for (Str* s : order) {
      if (gdecl.count(s) || nldecl.count(s)) continue;
      w.locals.push_back({s, (uint8_t)w.locals.size(), false});
    }
    if (w.locals.size() > 250) {  // uint8 寄存器号截断防线（与 def/comprehension 同型）
      *w.err = {e->line, "too many local variables"};
      return false;
    }
    w.nregs = (int)w.locals.size();
    std::vector<Str*> none;
    for (Node* tp : e->tparams) {
      const char* helper = tp->dstar ? "__param_spec__" : tp->star ? "__type_var_tuple__" : "__type_var__";
      int f = w.reg();
      w.emit(mk_iABx(OP_GETGLOBAL, f, w.kstr(w.intern_c(helper))));
      int rn = w.reg();
      w.emit(mk_iABx(OP_LOADK, rn, w.kstr(tp->str)));
      uint32_t nargs = 1;
      // 实参依次占 f+1、f+2…：thunk 由 gen_dflt_thunk 落在"下一个寄存器"，所以有 thunk 时不预占
      if (!tp->star) {  // 上界：TypeVar / ParamSpec 恒占一位（没有则 None）
        if (tp->a) gen_dflt_thunk(&w, tp->a, none);
        else w.emit(mk_iABC(OP_LOADNIL, w.reg(), 0, 0));
        if (err.msg.size()) return false;
        nargs++;
      }
      if (tp->b) {  // 默认值：仅显式给出时传（TypeVarTuple 无默认也不能塞 None 占位——哨兵语义）
        gen_dflt_thunk(&w, tp->b, none);
        if (err.msg.size()) return false;
        nargs++;
      }
      w.emit(mk_iABC(OP_CALL, f, (int)nargs + 1, 0));
      w.emit(mk_iABC(OP_MOVE, w.find_local(tp->str)->reg, f, 0));  // T = __type_var__(…)
      w.nregs = (int)w.locals.size();
    }
    return true;
  }

  // 在类型参数作用域 w 里：(T, …) = __type_params__(T, …)。
  int gen_tp_tuple(FnState& w, Node* e, bool wrap_unpack = false) {
    int f = w.reg();
    w.emit(mk_iABx(OP_GETGLOBAL, f,
                   w.kstr(w.intern_c(wrap_unpack ? "__unpack_type_params__" : "__type_params__"))));
    for (Node* tp : e->tparams) {
      int r = w.reg();
      w.emit(mk_iABC(OP_MOVE, r, w.find_local(tp->str)->reg, 0));
    }
    w.emit(mk_iABC(OP_CALL, f, (int)e->tparams.size() + 1, 0));
    return f;
  }

  // 包装函数收尾：return v；在定义处建闭包并立即调用，返回存放结果的寄存器
  int gen_tp_finish(FnState* fs, FnState& w, int v) {
    w.emit(mk_iABC(OP_RETURN, v, 0, 0));
    std::vector<Str*> no_params, no_kwonly;
    Proto* p = finish_proto(&w, "<typeparams>", 0, nullptr, nullptr, no_params, no_kwonly);
    if (!p) return 0;
    fs->protos.push_back(p);
    int dst = fs->reg();
    fs->emit(mk_iABx(OP_CLOSURE, dst, (int)fs->protos.size() - 1));
    fs->emit(mk_iABC(OP_CALL, dst, 1, 0));
    return dst;
  }

  // 带类型参数的 def / class（def f[T](…) / class C[T]:）
  int gen_with_tparams(FnState* fs, Node* e, bool bind_name) {
    FnState w(fs->vm);
    CxxGuard<FnState> gfw(fs->vm, &w);
    if (!gen_tp_scope(fs, e, w)) return 0;
    int v = e->kind == NK_Def ? gen_def(&w, e, false) : gen_class(&w, e, false);
    if (err.msg.size()) return 0;
    int f = gen_tp_tuple(w, e);
    w.kname_op(OP_SETFIELD, f, v, w.intern_c("__type_params__"));
    int dst = gen_tp_finish(fs, w, v);
    if (err.msg.size()) return 0;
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
  int gen_type_alias(FnState* fs, Node* n) {
    std::vector<Str*> none;
    // 限定名 = 定义处作用域给其内部定义用的前缀（模块层空、类体 "K."、函数 "fn.<locals>.…"）+ 别名名
    std::string qual = fn_qual_prefix(fs) + n->str->data;
    if (n->tparams.empty()) {
      int f = fs->reg();
      fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__type_alias__"))));
      int rn = fs->reg();
      fs->emit(mk_iABx(OP_LOADK, rn, fs->kstr(n->str)));
      gen_dflt_thunk(fs, n->a, none);  // 右值 thunk 占下一个寄存器
      if (err.msg.size()) return 0;
      int rq = fs->reg();
      fs->emit(mk_iABx(OP_LOADK, rq, fs->kstr(fs->intern_c(qual.c_str()))));
      fs->emit(mk_iABC(OP_CALL, f, 4, 0));
      return f;
    }
    FnState w(fs->vm);
    CxxGuard<FnState> gfw(fs->vm, &w);
    if (!gen_tp_scope(fs, n, w)) return 0;
    int f = w.reg();
    w.emit(mk_iABx(OP_GETGLOBAL, f, w.kstr(w.intern_c("__type_alias__"))));
    int rn = w.reg();
    w.emit(mk_iABx(OP_LOADK, rn, w.kstr(n->str)));
    gen_dflt_thunk(&w, n->a, none);  // 右值 thunk 占下一个寄存器
    if (err.msg.size()) return 0;
    int rq = w.reg();
    w.emit(mk_iABx(OP_LOADK, rq, w.kstr(w.intern_c(qual.c_str()))));
    gen_tp_tuple(w, n);  // 类型参数表占再下一个寄存器
    w.emit(mk_iABC(OP_CALL, f, 5, 0));
    return gen_tp_finish(fs, w, f);
  }

  int gen_def(FnState* fs, Node* e, bool bind_name) {
    if (!e->tparams.empty() && !fs->tp_wrapper) return gen_with_tparams(fs, e, bind_name);  // def f[T](…)
    int nparams_total = (int)e->ival;
    Node* vararg = nullptr, * kwarg = nullptr;
    int npos = 0;
    std::vector<Node*> kwonlys;  // 仅关键字形参（帧布局：pos → *args → **kw → kwonly）
    CxxGuard<std::vector<Node*>> gkwonly(vm, &kwonlys);  // OOM 异常路径析构保护（审计-11 H14c）
    for (int i = 0; i < nparams_total; i++) {
      Node* pa = e->kids[i];
      if (pa->star) vararg = pa;
      else if (pa->dstar) kwarg = pa;
      else if (pa->op == 1) kwonlys.push_back(pa);
      else npos++;
    }
    // 参数总量显式判界（原 250-npos 在 npos>250 时右值为负恒通过 → uint8 截断）。
    if (npos + (vararg ? 1 : 0) + (kwarg ? 1 : 0) + (int)kwonlys.size() > 248) {
      *fs->err = {e->line, "too many parameters"}; return 0;
    }
    FnState child(fs->vm);
    CxxGuard<FnState> gfn(fs->vm, &child);
    child.prev = fs;
    child.err = &err;
    child.chunkname = fs->chunkname;
    child.source = fs->source;
    child.name = e->kind == NK_Lambda ? fs->intern_c("<lambda>") : e->str;
    child.doc = e->doc;        // 文档串（lambda/无文档串为 null）
    child.first_line = e->deco_line ? e->deco_line : e->line;  // 首行号：首个装饰器行，无装饰器=def 行
    child.cur_line = e->line;
    child.cur_col = e->col;
    if (e->kind == NK_Def && e->async_fn)
      child.flags |= PF_GENERATOR | PF_ASYNC;
    if (e->kind == NK_Def && e->async_fn) {  // 提前判定 async generator：函数体 yield 需打标记
      for (int i = nparams_total; i < (int)e->kids.size(); i++) {
        bool hy = false;
        scan_yield(e->kids[i], hy, true);  // 忽略 await：只有真实 yield 才是异步生成器
        if (hy) { child.async_gen = true; child.flags |= PF_ASYNCGEN; break; }
      }
    }

    std::set<Str*> bound, gdecl, nldecl;
    std::vector<Str*> order;
    // OOM 异常路径的局部容器析构由栈展开执行，CxxGuard 仅做幂等兜底（审计-11 H14c）
    CxxGuard<std::set<Str*>> gbound(vm, &bound);
    CxxGuard<std::set<Str*>> ggdecl(vm, &gdecl);
    CxxGuard<std::set<Str*>> gnldecl(vm, &nldecl);
    CxxGuard<std::vector<Str*>> gorder(vm, &order);
    for (int i = nparams_total; i < (int)e->kids.size(); i++)
      collect_bound(e->kids[i], bound, gdecl, nldecl, order);

    std::vector<Str*> param_names;
    CxxGuard<std::vector<Str*>> gpnames(vm, &param_names);
    for (int i = 0; i < nparams_total; i++) {
      Node* pa = e->kids[i];
      if (!pa->star && !pa->dstar && pa->op != 1) {
        child.locals.push_back({pa->str, (uint8_t)child.locals.size(), false});
        param_names.push_back(pa->str);
        bound.erase(pa->str);
      }
    }
    std::vector<Str*> kwonly_names;
    CxxGuard<std::vector<Str*>> gkwnames(vm, &kwonly_names);  // OOM 异常路径析构保护（审计-11 H14c）
    if (vararg) {
      child.locals.push_back({vararg->str, (uint8_t)child.locals.size(), false});
      bound.erase(vararg->str);
    }
    if (kwarg) {
      child.locals.push_back({kwarg->str, (uint8_t)child.locals.size(), false});
      bound.erase(kwarg->str);
    }
    for (Node* pa : kwonlys) {
      child.locals.push_back({pa->str, (uint8_t)child.locals.size(), false});
      kwonly_names.push_back(pa->str);
      bound.erase(pa->str);
    }
    order.erase(std::remove_if(order.begin(), order.end(), [&](Str* s) {
      for (auto& lv : child.locals)
        if (lv.name == s) return true;
      return false;
    }), order.end());
    child.bound = bound;
    child.global_decl = gdecl;
    child.nonlocal_decl = nldecl;
    // 作用域校验（审计-11 M11）：形参与 global/nonlocal 冲突；nonlocal 必须有外层函数局部绑定
    for (int i = 0; i < nparams_total; i++) {
      Node* pa = e->kids[i];
      if (!pa->str) continue;
      if (gdecl.count(pa->str)) {
        err = {pa->line, "name is parameter and global"};
        return 0;
      }
      if (nldecl.count(pa->str)) {
        err = {pa->line, "name is parameter and nonlocal"};
        return 0;
      }
    }
    for (Str* s : nldecl) {
      bool found = false;
      // 模块作用域（prev==nullptr）不是合法 nonlocal 目标；类体作用域须跳过（CPython 同）。
      // 不能按 name==nullptr 截断：PEP 695 泛型包装帧就是 name==nullptr，按它停会把外层
      // 真实函数的绑定漏掉 → 合法 nonlocal 误报。
      for (FnState* p = fs; p && p->prev && !found; p = p->prev) {
        if (p->is_class_body) continue;
        found = p->find_local(s) != nullptr;
      }
      if (!found) {
        err = {e->line, "no binding found for nonlocal declaration"};
        return 0;
      }
    }
    child.annot = e->annot;
    // global/nonlocal 声明名不得成为局部寄存器（仍为全局/外层捕获）
    for (Str* s : order) {
      if (gdecl.count(s) || nldecl.count(s)) continue;
      child.locals.push_back({s, (uint8_t)child.locals.size(), false});
    }
    child.nregs = (int)child.locals.size();
    if (child.locals.size() > 250) { *fs->err = {e->line, "too many local variables"}; return 0; }  // 防 reg uint8 回绕

    // 生成器判定须在生成函数体前完成：return f() 的尾调用改写依赖 PF_GENERATOR
    // （生成器/协程内不得生成 TAILCALL，否则复用帧破坏 yield 恢复）。
    bool has_yield = false;
    for (int i = nparams_total; i < (int)e->kids.size(); i++) scan_yield(e->kids[i], has_yield);
    if (has_yield) child.flags |= PF_GENERATOR;
    if (e->kind == NK_Lambda) {
      int r = exp(&child, e->b);
      if (err.msg.size()) return 0;
      child.emit(mk_iABC(OP_RETURN, r, 0, 0));
    } else {
      for (int i = nparams_total; i < (int)e->kids.size(); i++) {
        stmt(&child, e->kids[i]);
        if (err.msg.size()) return 0;
        child.nregs = (int)child.locals.size();
      }
      int nr = child.reg();
      child.emit(mk_iABC(OP_LOADNIL, nr, 0, 0));
      child.emit(mk_iABC(OP_RETURN, nr, 0, 0));
    }
    if (e->kind == NK_Def && e->async_fn) {
      bool has_real_yield = false;
      for (int i = nparams_total; i < (int)e->kids.size(); i++)
        scan_yield(e->kids[i], has_real_yield, true);  // 忽略 await：仅 yield/yield from 才是 async generator
      if (has_real_yield) child.flags |= PF_ASYNCGEN;
    }

    int nposonly = 0;  // `/` 之前的位置形参数（它们排在 param_names 最前）
    for (int i = 0; i < nparams_total; i++)
      if (e->kids[i]->posonly) nposonly++;
    Proto* p = finish_proto(&child, e->kind == NK_Lambda ? "<lambda>" : (e->str ? e->str->data : "<fn>"),
                            npos, vararg, kwarg, param_names, kwonly_names, nposonly);
    if (!p) return 0;
    fs->protos.push_back(p);
    int pi = (int)fs->protos.size() - 1;
    int dst = fs->reg();
    fs->emit(mk_iABx(OP_CLOSURE, dst, pi));
    int ndef = 0;
    for (int i = 0; i < nparams_total; i++) {
      Node* pa = e->kids[i];
      if (pa->star || pa->dstar) break;
      if (pa->op == 1) break;
      if (pa->b) ndef++;
    }
    if (ndef) {
      int dl = fs->reg();
      fs->emit(mk_iABC(OP_NEWLIST, dl, 0, 0));
      for (int i = 0; i < nparams_total; i++) {
        Node* pa = e->kids[i];
        if (pa->star || pa->dstar) break;
        if (pa->op == 1) break;
        if (pa->b) {
          std::vector<Str*> prefix(param_names.begin(), param_names.begin() + i);
          CxxGuard<std::vector<Str*>> gprefix(vm, &prefix);  // gen_dflt_value 可 OOM 异常（审计-11 H14c）
          int r = gen_dflt_value(fs, pa->b, prefix);
          if (err.msg.size()) return 0;
          fs->emit(mk_iABC(OP_LIST_APPEND, dl, r, 0));
          fs->nregs = r;  // 临时寄存器回收：下一默认值复用（审计-11 M10）
        }
      }
      fs->emit(mk_iABC(OP_SETDEF, dst, dl, 0));
      fs->nregs = dl + 1;
    }
    if (!kwonlys.empty()) {  // 仅关键字默认值：list[0]=位掩码(位j=第j个形参有默认)，其后按序为默认值
      if (kwonlys.size() > 31) { *fs->err = {e->line, "too many keyword-only parameters"}; return 0; }
      uint32_t kwmask = 0;
      for (size_t j = 0; j < kwonlys.size(); j++)
        if (kwonlys[j]->b) kwmask |= (1u << j);
      int dl = fs->reg();
      fs->emit(mk_iABC(OP_NEWLIST, dl, 0, 0));
      int mr = fs->reg();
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
      fs->emit(mk_iABC(OP_LIST_APPEND, dl, mr, 0));
      for (Node* pa : kwonlys) {
        if (!pa->b) continue;
        int r = gen_dflt_value(fs, pa->b, param_names);
        if (err.msg.size()) return 0;
        fs->emit(mk_iABC(OP_LIST_APPEND, dl, r, 0));
        fs->nregs = r;  // 临时寄存器回收（审计-11 M10）
      }
      fs->emit(mk_iABC(OP_SETKWDEF, dst, dl, 0));
      fs->nregs = dl + 1;
    }
    // 注解（PEP 649）：有注解的 def 在函数对象上挂 __annotate__(format)——求值推迟到取 __annotations__
    if (e->kind == NK_Def) {
      bool any = e->ann != nullptr;
      for (int i = 0; i < nparams_total && !any; i++) any = e->kids[i]->ann != nullptr;
      if (any) {
        gen_def_annotate(fs, e, nparams_total, dst);
        if (err.msg.size()) return 0;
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
  int gen_class(FnState* fs, Node* e, bool bind_name) {
    if (!e->tparams.empty() && !fs->tp_wrapper) return gen_with_tparams(fs, e, bind_name);  // class C[T]
    // 类体 proto
    FnState child(fs->vm);
    CxxGuard<FnState> gfn(fs->vm, &child);
    child.prev = fs;
    child.err = &err;
    child.chunkname = fs->chunkname;
    child.source = fs->source;
    child.name = e->str;
    child.cur_line = e->line;
    child.cur_col = e->col;
    child.is_class_body = true;
    child.first_line = e->deco_line ? e->deco_line : e->line;  // class 语句行（类的 __firstlineno__ 取自类体 Proto）
    std::set<Str*> bound, gdecl, nldecl;
    std::vector<Str*> order;
    if (e->c) collect_bound(e->c, bound, gdecl, nldecl, order);
    child.bound = bound;
    child.global_decl = gdecl;
    child.nonlocal_decl = nldecl;
    // 类体 nonlocal 必须在编译期存在外层函数局部绑定（M10；跳过类体作用域）。
    for (Str* s : nldecl) {
      bool found = false;
      for (FnState* p = fs; p && p->prev && !found; p = p->prev) {
        if (p->is_class_body) continue;
        found = p->find_local(s) != nullptr;
      }
      if (!found) {
        err = {e->line, "no binding found for nonlocal declaration"};
        return 0;
      }
    }
    for (Str* s : order) {
      // global/nonlocal 声明名不得成为局部寄存器
      if (gdecl.count(s) || nldecl.count(s)) continue;
      child.locals.push_back({s, (uint8_t)child.locals.size(), false});
    }
    if (child.locals.size() > 250) {  // uint8 寄存器号截断防线
      err = {e->line, "too many local variables"};
      return 0;
    }
    child.nregs = (int)child.locals.size() + 1;
    if (e->c) {
      for (Node* s : e->c->kids) {
        stmt(&child, s);
        if (err.msg.size()) return 0;
        child.nregs = (int)child.locals.size() + 1;
      }
    }
    // 构造属性字典并返回
    int dd = child.reg();
    child.nregs = dd + 3;  // 预留 dd+1/dd+2 工作寄存器（防越界）
    child.emit(mk_iABC(OP_NEWDICT, dd, 0, 0));
    for (size_t i = 0; i < child.locals.size(); i++) {
      child.emit(mk_iABx(OP_LOADK, dd + 1, child.kstr(child.locals[i].name)));
      child.emit(mk_iABCk(OP_MOVE, dd + 2, child.locals[i].reg, 0));   // k=1：允许原样搬运 VAL_UNDEF
      child.emit(mk_iABCk(OP_DICT_INSERT, dd, dd + 1, dd + 2));        // k=1：值为 VAL_UNDEF 时跳过插入
    }
    child.emit(mk_iABC(OP_RETURN, dd, 0, 0));
    std::vector<Str*> no_params;
    std::vector<Str*> no_kwonly;
    Proto* body_proto = finish_proto(&child, e->str ? e->str->data : "<class>", 0, nullptr, nullptr,
                                     no_params, no_kwonly);
    if (!body_proto) return 0;
    // finish_proto OOM 返 null 未判
    body_proto->flags |= PF_CLASSBODY;

    // 父层：闭包执行 → 字典；组装 __create_class__
    fs->protos.push_back(body_proto);
    int bp = (int)fs->protos.size() - 1;
    int dst = fs->reg();
    fs->emit(mk_iABx(OP_CLOSURE, dst, bp));
    fs->emit(mk_iABC(OP_CALL, dst, 1, 0));  // 执行类体 → dict
    // 基类表与类头关键字参数分开：普通表达式进基类元组
    std::vector<Node*> pos;
    size_t nkw = 0;
    for (Node* k : e->kids) {
      if (k->kwarg || k->dstar) nkw++;
      else pos.push_back(k);
    }
    // 泛型类（PEP 695）隐式继承 typing.Generic[T…]（_GenericAlias）
    bool has_gb = !e->tparams.empty();
    size_t nbases = pos.size() + (has_gb ? 1 : 0);
    // bases tuple：值放 dst+2..，NEWTUPLE 结果在 dst+1
    if (dst + 2 + (int)nbases + (nkw ? 6 : 0) > 250) { *fs->err = {e->line, "too many bases"}; return 0; }  // 含基址
    for (size_t i = 0; i < pos.size(); i++) {
      exp_to(fs, pos[i], dst + 2 + (int)i);
      if (err.msg.size()) return 0;
      fs->nregs = dst + 3 + (int)i;
    }
    if (has_gb) {  // 隐式基类占 dst+2+pos.size
      int gbreg = dst + 2 + (int)pos.size();               // 基类区从 dst+2 起，reg 在 0 显式基类时只到 dst+1
      fs->nregs = gbreg + 1;
      fs->emit(mk_iABx(OP_GETGLOBAL, gbreg, fs->kstr(fs->intern_c("__generic_base__"))));
      fs->emit(mk_iABC(OP_CALL, gbreg, 1, 0));             // gbreg = typing.Generic
      bool any_star = false;
      for (Node* tp : e->tparams) any_star = any_star || tp->star;
      int tp = gen_tp_tuple(*fs, e, any_star);             // tp = (T, …)（寄存器在 gbreg 之上）
      fs->emit(mk_iABC(OP_GETTABLE, gbreg, gbreg, tp));    // gbreg = Generic[T…]
      fs->nregs = gbreg + 1;
    }
    fs->emit(mk_iABC(OP_NEWTUPLE, dst + 1, (int)nbases, 0));
    if (fs->nregs < dst + 2) fs->nregs = dst + 2;
    // 关键字字典 kd（kd+1 值、kd+2 键）；没有关键字实参时不建，调用处传 None
    int kd = 0;
    if (nkw) {
      kd = dst + 2 + (int)pos.size();
      if (fs->nregs < kd + 3) fs->nregs = kd + 3;  // 求值子表达式前先抬水位：临时位不得压过 kd+1/kd+2
      fs->emit(mk_iABC(OP_NEWDICT, kd, 0, 0));
      size_t kni = 0;
      for (Node* k : e->kids) {
        if (k->kwarg) {
          exp_to(fs, k, kd + 1);
          if (err.msg.size()) return 0;
          fs->emit(mk_iABx(OP_LOADK, kd + 2, fs->kstr(e->names[kni++])));
          fs->emit(mk_iABC(OP_DICT_INSERT, kd, kd + 2, kd + 1));
        } else if (k->dstar) {
          // **expr：经编译器辅助 __merge(dict, dict) 并入（实参须为 dict——__merge 自带校验）
          int mf = kd + 3;
          fs->nregs = mf + 3;
          exp_to(fs, k, kd + 1);
          if (err.msg.size()) return 0;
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
    fs->emit(mk_iABx(OP_LOADK, f + 4,
                    fs->kstr(fs->intern_c((fn_qual_prefix(fs) + e->str->data).c_str()))));
    if (nkw) fs->emit(mk_iABC(OP_MOVE, f + 5, kd, 0));
    else fs->emit(mk_iABC(OP_LOADNIL, f + 5, 0, 0));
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
  bool compr_node_fallback(Node* n, int depth = 0, bool allow_await = false) {
    if (!n) return false;
    if (depth > 64) return true;
    switch (n->kind) {
      case NK_Yield:
        if (allow_await && n->op == 2) return false;  // async 语境：await 可内联编译
        return true;
      case NK_Walrus: case NK_Lambda: case NK_Def: case NK_Class:
        return true;
      case NK_Comp:
        if (n->star) return true;  // 内嵌生成器表达式创建逃逸协程闭包
        break;                     // list/set/dict 嵌套推导式继续递归，防其内含 lambda/生成器
      case NK_FStr: {  // f-string 子表达式是源码串：解析后同口径判定
        bool fb = false;
        for_each_fstr_sub(n, [&](Node* sub) { if (compr_node_fallback(sub, depth + 1, allow_await)) fb = true; });
        return fb;
      }
      default: break;
    }
    if (compr_node_fallback(n->a, depth + 1, allow_await) ||
        compr_node_fallback(n->b, depth + 1, allow_await) ||
        compr_node_fallback(n->c, depth + 1, allow_await) ||
        compr_node_fallback(n->d, depth + 1, allow_await))
      return true;
    for (Node* k : n->kids)
      if (compr_node_fallback(k, depth + 1, allow_await)) return true;
    return false;
  }
  // 推导式是否含 async for 子句或 await 表达式（决定内联/闭包协程化及 async generator 化）
  bool compr_has_async(Node* n, int depth = 0) {
    if (!n || depth > 64) return false;
    if (n->kind == NK_Yield && n->op == 2) return true;
    if (n->kind == NK_CompFor && n->async_stmt) return true;
    if (n->kind == NK_Def || n->kind == NK_Class || n->kind == NK_Lambda) return false;
    if (n->kind == NK_FStr) {  // f-string 子表达式在 fparts 中：解析后逐项递归（审计-16 H10）
      bool fb = false;
      for_each_fstr_sub(n, [&](Node* sub) { if (compr_has_async(sub, depth + 1)) fb = true; });
      return fb;
    }
    if (compr_has_async(n->a, depth + 1) || compr_has_async(n->b, depth + 1) ||
        compr_has_async(n->c, depth + 1) || compr_has_async(n->d, depth + 1))
      return true;
    for (Node* k : n->kids)
      if (compr_has_async(k, depth + 1)) return true;
    return false;
  }
  static bool compr_pure_name_target(Node* t, bool in_seq = false) {
    if (!t) return false;
    if (t->kind == NK_Name) return in_seq || !t->star;
    if (t->kind == NK_TupleE || t->kind == NK_ListE) {
      for (Node* k : t->kids)
        if (!compr_pure_name_target(k, true)) return false;
      return true;
    }
    return false;
  }
  static bool expr_uses_any_of(Node* n, const std::set<Str*>& names, int depth = 0) {
    if (!n || names.empty()) return false;
    if (depth > 64) return true;
    switch (n->kind) {
      case NK_Def: case NK_Class:
        return false;
      case NK_Name:
        return names.count(n->str) != 0;
      case NK_FStr:
        for (const FStrPart& fp : n->fparts)
          if (!fp.expr.empty()) return true;
        return false;
      default: break;
    }
    if (expr_uses_any_of(n->a, names, depth + 1) || expr_uses_any_of(n->b, names, depth + 1) ||
        expr_uses_any_of(n->c, names, depth + 1) || expr_uses_any_of(n->d, names, depth + 1))
      return true;
    for (Node* k : n->kids)
      if (expr_uses_any_of(k, names, depth + 1)) return true;
    return false;
  }
  bool compr_scope_fallback(Node* e, bool allow_await = false) {
    if (e->kids.empty() || e->kids[0]->kind != NK_CompFor) return true;
    if (compr_node_fallback(e->a, 0, allow_await)) return true;
    for (Node* cl : e->kids)
      if (compr_node_fallback(cl, 0, allow_await)) return true;
    // 前向引用检查（[y for x in [1,2] for y in y] 等）
    std::set<Str*> all_targets;
    std::vector<Str*> tmp_ord;
    for (Node* cl : e->kids) {
      if (cl->kind == NK_CompFor) {
        if (!compr_pure_name_target(cl->a)) return true;
        bind_name_into(cl->a, all_targets, tmp_ord);
      }
    }
    std::set<Str*> bound_so_far;
    std::set<Str*> unbound(all_targets.begin(), all_targets.end());
    for (size_t ci = 0; ci < e->kids.size(); ci++) {
      Node* cl = e->kids[ci];
      if (cl->kind == NK_CompFor) {
        if (ci > 0) {
          if (!unbound.empty() && expr_uses_any_of(cl->b, unbound)) return true;
        }
        tmp_ord.clear();
        bind_name_into(cl->a, bound_so_far, tmp_ord);
        for (Str* s : tmp_ord) unbound.erase(s);  // 增量维护未绑定集：O(n log n)
      } else if (cl->kind == NK_CompIf) {
        if (!unbound.empty() && expr_uses_any_of(cl->a, unbound)) return true;
      }
    }
    return false;
  }

  int gen_compr_inline(FnState* fs, Node* e, bool is_dict) {
    int acc = fs->reg();
    if (is_dict) fs->emit(mk_iABC(OP_NEWDICT, acc, 0, 0));
    else if (e->setlike) fs->emit(mk_iABC(OP_NEWSET, acc, 0, 0));
    else fs->emit(mk_iABC(OP_NEWLIST, acc, 0, 0));
    fs->cur_line = e->kids[0]->line;
    fs->cur_col = e->kids[0]->col;
    int src0 = exp(fs, e->kids[0]->b);
    if (err.msg.size()) return 0;
    fs->nregs = src0 + 3;  // 首层 FORPREP 状态块 src0..src0+2
    int val0 = fs->reg();  // 首层循环变量值槽（目标局部槽分配于其上方）
    std::vector<Node*> targets;
    for (Node* cl : e->kids)
      if (cl->kind == NK_CompFor) collect_targets(cl->a, targets);
    std::set<Str*> seen_targets;
    std::vector<Str*> ungdecl;  // 临时摘除 global_decl 的目标名（循环后恢复全局性）
    // OOM 异常路径的局部容器析构由栈展开执行，CxxGuard 仅做幂等兜底（审计-11 H14c）
    CxxGuard<std::vector<Node*>> gtargets(vm, &targets);
    CxxGuard<std::set<Str*>> gseen(vm, &seen_targets);
    CxxGuard<std::vector<Str*>> gung(vm, &ungdecl);
    size_t locals_base = fs->locals.size();
    int first_target_reg = fs->nregs;
    std::set<Str*> b1;
    std::vector<Str*> o1;
    CxxGuard<std::set<Str*>> gb1(vm, &b1);
    CxxGuard<std::vector<Str*>> go1(vm, &o1);
    for (Node* t : targets) {
      o1.clear();
      b1.clear();
      bind_name_into(t, b1, o1);
      for (Str* s : o1) {
        if (!seen_targets.insert(s).second) continue;
        if (fs->global_decl.count(s)) {
          fs->global_decl.erase(s);
          ungdecl.push_back(s);
        }
        int r = fs->reg();
        fs->locals.push_back({s, (uint8_t)r, false});
        fs->locals.back().start = fs->here();  // 推导式循环变量的生效起点
      }
    }
    if (!err.msg.size()) {
      fs->compr_depth++;
      compr_loops(fs, e, 0, acc, src0, val0);
      fs->compr_depth--;
    }
    bool any_cap = false;
    for (size_t i = locals_base; i < fs->locals.size(); i++)
      if (fs->locals[i].captured) { any_cap = true; break; }
    if (any_cap && !err.msg.size())
      fs->emit(mk_iABC(OP_CLOSE, first_target_reg, 0, 0));
    {  // 回填推导式局部变量的生效终点（区间外不可见），转存调试信息后弹出
      uint32_t end_off = fs->here();
      for (size_t i = locals_base; i < fs->locals.size(); i++) {
        fs->locals[i].end = end_off;
        fs->extra_locals.push_back(fs->locals[i]);
      }
    }
    fs->locals.resize(locals_base);
    for (Str* s : ungdecl) fs->global_decl.insert(s);
    if (err.msg.size()) return 0;
    fs->nregs = acc + 1;
    return acc;
  }

  int gen_compr(FnState* fs, Node* e) {
    bool is_gen = e->star;
    bool is_dict = e->paren_tuple;
    bool has_async = compr_has_async(e);
    bool async_ctx = (fs->flags & PF_ASYNC) != 0;
    if (has_async && !async_ctx) {
      *fs->err = {e->line, "asynchronous comprehension outside of an asynchronous function"};
      return 0;
    }
    if (!is_gen && !fs->is_class_body && fs->compr_depth < 2 &&
        !compr_scope_fallback(e, async_ctx))
      return gen_compr_inline(fs, e, is_dict);
    if (e->kids.empty() || e->kids[0]->kind != NK_CompFor) {
      *fs->err = {e->line, "internal: invalid comprehension"};
      return 0;
    }
    int dst = fs->reg();
    fs->nregs = dst + 2;  // 预留 dst(闭包) 与 dst+1(最外层可迭代对象实参)
    exp_to(fs, e->kids[0]->b, dst + 1);
    if (err.msg.size()) return 0;
    char nm[32];
    snprintf(nm, sizeof(nm), "<compr%d>", compr_counter++);
    FnState child(fs->vm);
    CxxGuard<FnState> gfn(fs->vm, &child);
    child.prev = fs;
    child.err = &err;
    child.chunkname = fs->chunkname;
    child.source = fs->source;
    child.name = fs->intern_c(nm);
    child.cur_line = e->line;
    child.cur_col = e->col;
    // 局部：@iter0(形参 0) + @acc(槽 1) + 去重后的各 for 目标
    Str* p0 = fs->intern_c("@iter0");
    child.locals.push_back({p0, 0, false});
    child.locals.push_back({fs->intern_c("@acc"), 1, false});
    std::vector<Node*> targets;
    CxxGuard<std::vector<Node*>> gtargets2(vm, &targets);  // OOM 异常路径析构保护（审计-11 H14c）
    for (Node* cl : e->kids)
      if (cl->kind == NK_CompFor) collect_targets(cl->a, targets);
    std::set<Str*> seen_t;
    CxxGuard<std::set<Str*>> gseent(vm, &seen_t);
    for (Node* t : targets) {
      std::set<Str*> b1;
      std::vector<Str*> o1;
      CxxGuard<std::set<Str*>> gb12(vm, &b1);
      CxxGuard<std::vector<Str*>> go12(vm, &o1);
      bind_name_into(t, b1, o1);  // 目标名直接收集（collect_bound 不处理表达式节点）
      for (Str* s : o1) {
        if (!seen_t.insert(s).second) continue;
        child.locals.push_back({s, (uint8_t)child.locals.size(), false});
      }
    }
    if (child.locals.size() > 245) { *fs->err = {e->line, "too many local variables"}; return 0; }
    child.bound.insert(p0);
    child.bound.insert(fs->intern_c("@acc"));
    child.nregs = (int)child.locals.size();
    int acc = 1;
    if (is_gen) child.emit(mk_iABC(OP_LOADNIL, acc, 0, 0));
    else if (is_dict) child.emit(mk_iABC(OP_NEWDICT, acc, 0, 0));
    else if (e->setlike) child.emit(mk_iABC(OP_NEWSET, acc, 0, 0));
    else child.emit(mk_iABC(OP_NEWLIST, acc, 0, 0));
    int src0 = child.reg();
    child.nregs = src0 + 3;
    int val0 = child.reg();
    child.emit(mk_iABC(OP_MOVE, src0, 0, 0));
    if (is_gen) {
      child.flags |= PF_GENERATOR;
      if (has_async) { child.flags |= PF_ASYNC | PF_ASYNCGEN; child.async_gen = true; }
    } else if (has_async) {
      child.flags |= PF_GENERATOR | PF_ASYNC;  // 闭包协程：外层 await 取回结果
    }
    compr_loops(&child, e, 0, acc, src0, val0);
    if (err.msg.size()) return 0;
    child.emit(mk_iABC(OP_RETURN, acc, 0, 0));
    std::vector<Str*> comp_params = {p0};
    std::vector<Str*> no_kwonly;
    Proto* p = finish_proto(&child, nm, 1, nullptr, nullptr, comp_params, no_kwonly);
    if (!p) return 0;
    fs->protos.push_back(p);
    fs->emit(mk_iABx(OP_CLOSURE, dst, (int)fs->protos.size() - 1));
    if (fs->nregs < dst + 2) fs->nregs = dst + 2;
    fs->emit(mk_iABC(OP_CALL, dst, 2, 0));
    if (has_async && !is_gen) {
      int ad = fs->reg();
      dst = gen_await_to(fs, ad, dst);
      if (err.msg.size()) return 0;
    }
    fs->nregs = dst + 1;
    return dst;
  }
  void collect_targets(Node* t, std::vector<Node*>& out) {
    if (!t) return;
    if (t->kind == NK_TupleE || t->kind == NK_ListE)
      for (Node* k : t->kids) collect_targets(k, out);
    else out.push_back(t);
  }
  void compr_loops(FnState* fs, Node* e, size_t ci, int acc, int pre_src = -1, int pre_val = -1) {
    if (err.msg.size()) return;
    if (ci >= e->kids.size()) {
      // 核心：产出元素
      fs->cur_line = e->a->line;
      fs->cur_col = e->a->col;
      if (e->star) {  // 生成器：yield 元素
        int r = exp(fs, e->a);
        if (err.msg.size()) return;
        if (fs->async_gen) {  // 异步生成器表达式：元素同样打 __agv__ 标记
          int w = fs->reg();
          fs->nregs = w + 2;
          fs->emit(mk_iABx(OP_GETGLOBAL, w, fs->kstr(fs->intern_c("__agv__"))));
          fs->emit(mk_iABC(OP_MOVE, w + 1, r, 0));
          fs->emit(mk_iABC(OP_CALL, w, 2, 0));
          fs->emit(mk_iABC(OP_YIELD, w, 0, 0));
          fs->emit(mk_iABC(OP_RESUMEVAL, r, 0, 0));
          fs->nregs = w + 1;
        } else {
          fs->emit(mk_iABC(OP_YIELD, r, 0, 0));
          fs->emit(mk_iABC(OP_RESUMEVAL, r, 0, 0));
        }
        fs->flags |= PF_GENERATOR;
      } else if (e->paren_tuple) {  // dict comp
        Node* pr = e->a;
        int wm = fs->nregs;
        int kreg = fs->reg();
        exp_to(fs, pr->a, kreg);
        if (err.msg.size()) return;
        fs->nregs = kreg + 1;  // 键求值用过的临时槽已死，让给值
        int vreg = fs->reg();
        exp_to(fs, pr->b, vreg);
        if (err.msg.size()) return;
        fs->emit(mk_iABC(OP_DICT_INSERT, acc, kreg, vreg));
        fs->nregs = wm;
      } else if (e->setlike) {  // set comp
        int wm = fs->nregs;
        int r = exp(fs, e->a);
        if (err.msg.size()) return;
        fs->emit(mk_iABC(OP_SET_INSERT, acc, r, 0));
        fs->nregs = wm;
      } else {
        int wm = fs->nregs;
        int r = exp(fs, e->a);
        if (err.msg.size()) return;
        fs->emit(mk_iABC(OP_LIST_APPEND, acc, r, 0));
        fs->nregs = wm;
      }
      return;
    }
    Node* cl = e->kids[ci];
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
          if (err.msg.size()) return;
        }
        int it = fs->reg();
        fs->kname_op(OP_GETFIELD, it, src, fs->intern_c("__aiter__"));
        fs->emit(mk_iABC(OP_CALL, it, 1, 0));
        int val = fs->reg();
        uint8_t adep = (uint8_t)(val + 1 > (int)fs->locals.size() ? val + 1
                                                                  : fs->locals.size());
        uint32_t head = fs->here();
        fs->tryb.push_back({head, 0, 0, adep, 0});
        size_t tb_idx = fs->tryb.size() - 1;
        int f = fs->reg();
        fs->kname_op(OP_GETFIELD, f, it, fs->intern_c("__anext__"));
        fs->emit(mk_iABC(OP_CALL, f, 1, 0));
        int ad = fs->reg();
        f = gen_await_to(fs, ad, f);
        if (err.msg.size()) return;
        uint32_t end = fs->here();
        fs->emit(mk_iABC(OP_MOVE, val, f, 0));
        store_target(fs, cl->a, val);
        if (err.msg.size()) return;
        fs->nregs = adep + 1;
        compr_loops(fs, e, ci + 1, acc);
        if (err.msg.size()) return;
        fs->emit(mk_iJ(OP_JMP, (int32_t)(head - fs->here() - 1)));
        uint32_t handler = fs->here();
        {
          int m = fs->reg();
          fs->nregs = m + 3;
          fs->emit(mk_iABx(OP_GETGLOBAL, m, fs->kstr(fs->intern_c("__exc_match__"))));
          fs->emit(mk_iABx(OP_GETGLOBAL, m + 1,
                           fs->kstr(fs->intern_c("StopAsyncIteration"))));
          fs->emit(mk_iABC(OP_MOVE, m + 2, adep, 0));
          fs->emit(mk_iABC(OP_CALL, m, 3, 0));
          uint32_t jdone = fs->emit(mk_iAsBx(OP_JMPT, m, 0));
          fs->emit(mk_iABC(OP_RERAISE, adep, 0, 0));
          fs->set_sbx(jdone, OP_JMPT, m, (int32_t)(fs->here() - jdone - 1));
          fs->nregs = m + 1;
        }
        fs->tryb[tb_idx].end = end;
        fs->tryb[tb_idx].handler = handler;
        fs->tryb[tb_idx].hend = fs->here();
        if (!use_pre) fs->nregs = src;
        return;
      }
      int src, val;
      if (use_pre) {
        src = pre_src;
        val = pre_val;
      } else {
        src = exp(fs, cl->b);
        if (err.msg.size()) return;
        fs->nregs = src + 3;
        val = fs->reg();
      }
      uint32_t jprep = fs->emit(mk_iAsBx(OP_FORPREP, src, 0));  // sBx 占位
      uint32_t head = fs->here();
      fs->emit(mk_iABC(OP_FORLOOP, src, val, 0));
      uint32_t jexit = fs->emit(mk_iJ(OP_JMP, 0));
      store_target(fs, cl->a, val);
      if (err.msg.size()) return;
      compr_loops(fs, e, ci + 1, acc);
      if (err.msg.size()) return;
      fs->emit(mk_iJ(OP_JMP, (int32_t)(head - fs->here() - 1)));
      fs->code[jexit] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jexit - 1));
      fs->set_sbx(jprep, OP_FORPREP, src, (int32_t)(fs->here() - jprep - 1));
      if (!use_pre) fs->nregs = src;  // 状态块已死（首层在目标局部之下，不回退水位）
    } else if (cl->kind == NK_CompIf) {
      fs->cur_line = cl->line;
      fs->cur_col = cl->col;
      int c = exp(fs, cl->a);
      if (err.msg.size()) return;
      uint32_t j = fs->emit(mk_iAsBx(OP_JMPF, c, 0));
      compr_loops(fs, e, ci + 1, acc);
      fs->set_sbx(j, OP_JMPF, c, (int32_t)(fs->here() - j - 1));
    }
  }

  // ============ 赋值目标 ============
  void store_name(FnState* fs, Node* e, int val_reg) {
    Res r = resolve(fs, e->str, true);
    switch (r.k) {
      case Res::LOCAL:
        if (fs->is_class_body) fs->class_assigned.insert(e->str);
        fs->emit(mk_iABC(OP_MOVE, r.idx, val_reg, 0));
        break;
      case Res::UPVAL: fs->emit(mk_iABC(OP_SETUPVAL, val_reg, r.idx + 1, 0)); break;
      case Res::GLOBAL: fs->emit(mk_iABx(OP_SETGLOBAL, val_reg, fs->kstr(e->str))); break;
    }
  }

  // OP_LOADI 是 17 位有符号立即数（sBx）：越界会静默回绕（如解包元素数 >65535 变负数）。
  // 越界改走常量表整数（审计-11 H14b）。
  static void load_int(FnState* fs, int reg, int64_t v) {
    // sBx 17 位有符号域是 [-65535, +65536]（SBX_BIAS=0xFFFF，见 set_sbx 同判据）。
    if (v >= -65535 && v <= 65536)
      fs->emit(mk_iAsBx(OP_LOADI, reg, (int32_t)v));
    else
      fs->emit(mk_iABx(OP_LOADK, reg, fs->kint(v)));
  }

  void store_target(FnState* fs, Node* t, int val_reg) {
    if (!t) return;
    switch (t->kind) {
      case NK_Name:
        if (t->star || t->unpack) {  // 单独 *a = x：非法（须在元组/列表目标内）
          *fs->err = {t->line, "starred assignment target must be inside a tuple or list"};
          return;
        }
        store_name(fs, t, val_reg);
        return;
      case NK_Attribute: {
        int obj = exp(fs, t->a);
        if (err.msg.size()) return;
        fs->kname_op(OP_SETFIELD, val_reg, obj, t->str);
        fs->nregs = obj + 1;
        return;
      }
      case NK_Subscript: {
        int obj = exp(fs, t->a);
        if (err.msg.size()) return;
        int key;
        if (t->b->kind == NK_Slice) {  // 切片赋值：l[1:3] = iterable
          key = gen_slice_value(fs, t->b);
          if (err.msg.size()) return;
        } else {
          key = exp(fs, t->b);
          if (err.msg.size()) return;
        }
        fs->emit(mk_iABC(OP_SETTABLE, obj, key, val_reg));
        fs->nregs = obj + 1;
        return;
      }
      case NK_TupleE: case NK_ListE: {
        // 星号解包：__unpack_ex(val, before, after) → (head_tuple, mid_list, tail_tuple)
        // 目标构造可能来自表达式语境（链式赋值的中间 LHS 走 parse_exprlist）：那里的 `*x`
        // 只置 unpack、不置 star。故两标志都算解包，且元素必须是 Name——NK_Comp 的 star
        // 是"生成器表达式"标志（`[(x for x in y)] = z`），旧逻辑会把它当 *name 目标并
        // 用 str==nullptr 走 store_name（常量表塞空指针 → 运行期段错误）。
        int star_i = -1;
        for (size_t i = 0; i < t->kids.size(); i++) {
          Node* k = t->kids[i];
          if (!(k->star || k->unpack)) continue;
          if (k->kind != NK_Name) {
            *fs->err = {k->line, "starred assignment target must be a name"};
            return;
          }
          if (star_i >= 0) { *fs->err = {t->line, "multiple starred assignment targets"}; return; }
          star_i = (int)i;
        }
        if (star_i < 0) {
          // 常规：__unpack(val, n) → tuple，逐个存
          int f = fs->reg();
          fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__unpack"))));
          fs->emit(mk_iABC(OP_MOVE, f + 1, val_reg, 0));
          load_int(fs, f + 2, (int64_t)t->kids.size());
          fs->emit(mk_iABC(OP_CALL, f, 3, 0));
          int tmp = fs->reg();
          for (size_t i = 0; i < t->kids.size(); i++) {
            load_int(fs, f + 2, (int64_t)i);
            fs->emit(mk_iABC(OP_GETTABLE, tmp, f, f + 2));
            store_target(fs, t->kids[i], tmp);
            if (err.msg.size()) return;
          }
          fs->nregs = f;
          return;
        }
        int nbefore = star_i;
        int nafter = (int)t->kids.size() - star_i - 1;
        int f = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__unpack_ex"))));
        fs->emit(mk_iABC(OP_MOVE, f + 1, val_reg, 0));
        load_int(fs, f + 2, nbefore);
        load_int(fs, f + 3, nafter);
        fs->emit(mk_iABC(OP_CALL, f, 4, 0));
        int tmp = fs->reg();
        int idx = fs->reg();
        auto part_get = [&](int part) {
          load_int(fs, idx, part);
          fs->emit(mk_iABC(OP_GETTABLE, tmp, f, idx));
        };
        for (int i = 0; i < nbefore; i++) {  // 前缀元组逐个存
          load_int(fs, idx, 0);
          fs->emit(mk_iABC(OP_GETTABLE, tmp, f, idx));
          load_int(fs, idx, i);
          fs->emit(mk_iABC(OP_GETTABLE, tmp, tmp, idx));
          store_target(fs, t->kids[i], tmp);
          if (err.msg.size()) return;
        }
        part_get(1);  // 中段列表 → 星号目标（必为 Name；直接 store_name 绕过单星守卫）
        store_name(fs, t->kids[star_i], tmp);
        for (int j = 0; j < nafter; j++) {  // 后缀元组
          load_int(fs, idx, 2);
          fs->emit(mk_iABC(OP_GETTABLE, tmp, f, idx));
          load_int(fs, idx, j);
          fs->emit(mk_iABC(OP_GETTABLE, tmp, tmp, idx));
          store_target(fs, t->kids[star_i + 1 + j], tmp);
          if (err.msg.size()) return;
        }
        fs->nregs = f;
        return;
      }
      default:
        *fs->err = {t->line, "cannot assign to this expression"};
        return;
    }
  }

  // ============ finally 内联 ============
  // 同一 try 语句的保护区间可能被跳转内联切成多段；这些段共享 handler/hend。
  size_t try_group_new(FnState* fs, uint32_t start, uint8_t depth) {
    size_t gid = fs->try_groups.size();
    fs->try_groups.push_back({});
    fs->tryb.push_back({start, 0, 0, depth, 0});
    fs->try_groups[gid].push_back(fs->tryb.size() - 1);
    return gid;
  }
  // 跳转内联前把组内当前开放区间（end==0）在当前位置切开，内联副本落在保护区之外；
  // 内联结束后再 reopen，后续线性代码仍受同组 handler 保护。
  bool try_group_close(FnState* fs, size_t gid, uint8_t* depth) {
    if (gid >= fs->try_groups.size()) return false;
    auto& g = fs->try_groups[gid];
    for (size_t k = g.size(); k-- > 0;) {
      size_t idx = g[k];
      if (idx >= fs->tryb.size() || fs->tryb[idx].end != 0) continue;
      *depth = fs->tryb[idx].depth;
      fs->tryb[idx].end = fs->here();
      return true;
    }
    return false;
  }
  void try_group_reopen(FnState* fs, size_t gid, uint8_t depth) {
    if (gid >= fs->try_groups.size()) return;
    fs->tryb.push_back({fs->here(), 0, 0, depth, 0});
    fs->try_groups[gid].push_back(fs->tryb.size() - 1);
  }
  void try_group_set_handler(FnState* fs, size_t gid, uint32_t handler) {
    if (gid >= fs->try_groups.size()) return;
    for (size_t idx : fs->try_groups[gid])
      if (idx < fs->tryb.size()) fs->tryb[idx].handler = handler;
  }
  void try_group_set_hend(FnState* fs, size_t gid, uint32_t hend) {
    if (gid >= fs->try_groups.size()) return;
    for (size_t idx : fs->try_groups[gid])
      if (idx < fs->tryb.size()) fs->tryb[idx].hend = hend;
  }
  void try_group_set_end(FnState* fs, size_t gid) {
    if (gid >= fs->try_groups.size()) return;
    auto& g = fs->try_groups[gid];
    for (size_t k = g.size(); k-- > 0;) {
      size_t idx = g[k];
      if (idx < fs->tryb.size() && fs->tryb[idx].end == 0) { fs->tryb[idx].end = fs->here(); return; }
    }
  }
  void try_group_open(FnState* fs, size_t gid) { fs->active_try_groups.push_back(gid); }
  void try_group_close_active(FnState* fs, size_t gid) {
    auto& v = fs->active_try_groups;
    if (!v.empty() && v.back() == gid) {
      v.pop_back();
    } else {
      for (auto it = v.begin(); it != v.end(); ++it)
        if (*it == gid) { v.erase(it); break; }
    }
    try_group_set_end(fs, gid);
  }

  // 发射一层收尾（finally 体 / 管理器 exit）。
  // reopen_out 非空：保护区不在本层立刻重开（由 emit_finally_chain 在整条链发射完后统一重开），
  // 否则内层保护区会盖住随后发射的外层 finally 体——外层 finally 抛错被内层 handler 截获，
  // 或内层 finally 被重复执行。
  void emit_finally_layer(FnState* fs, size_t idx, bool split_region,
                          std::vector<std::pair<size_t, uint8_t>>* reopen_out = nullptr) {
    FinallyCtx fc = fs->finallies[idx];
    uint8_t split_depth = 0;
    bool reopened = false;
    if (split_region && fc.try_group >= 0)
      reopened = try_group_close(fs, (size_t)fc.try_group, &split_depth);
    if (fs->code.size() > 200000 || fs->finallies.size() > 32) {
      if (err.msg.empty())
        err = {fc.body ? fc.body->line : 0, "too many nested finally/with blocks"};
      return;
    }
    std::vector<FinallyCtx> tail(fs->finallies.begin() + idx, fs->finallies.end());
    fs->finallies.resize(idx);
    if (fc.body) {
      for (Node* s : fc.body->kids) {
        stmt(fs, s);
        if (err.msg.size()) break;
      }
    } else {
      if (fc.with_line) {
        fs->cur_line = fc.with_line;
        fs->cur_col = fc.with_col;
      }
      // mgr.__exit__(None, None, None)：GETFIELD 已绑定 self，三 None 参数
      int f = fs->reg();
      fs->kname_op(OP_GETFIELD, f, fc.with_local,
                   fs->intern_c(fc.with_async ? "__aexit__" : "__exit__"));
      fs->emit(mk_iABC(OP_LOADNIL, f + 1, 0, 0));
      fs->emit(mk_iABC(OP_LOADNIL, f + 2, 0, 0));
      fs->emit(mk_iABC(OP_LOADNIL, f + 3, 0, 0));
      fs->emit(mk_iABC(OP_CALL, f, 4, 0));
      if (fc.with_async) {
        int ad = fs->reg();
        f = gen_await_to(fs, ad, f);   // await 结果即抑制判定（真值链路不变）
      }
      fs->nregs = f;
    }
    fs->finallies.resize(idx + tail.size());
    std::copy(tail.begin(), tail.end(), fs->finallies.begin() + idx);
    if (reopened) {
      if (reopen_out) reopen_out->push_back({(size_t)fc.try_group, split_depth});
      else try_group_reopen(fs, (size_t)fc.try_group, split_depth);
    }
  }

  // 跳转路径（return / break / continue）内联收尾链：从下标 from 到链尾，由内向外。
  // 每层收尾前关闭当前发射点全部内层保护区（含无 finally 的内层 try/except/with），
  // 直到并含该层自己的 try_group：收尾体不受被放弃的内层 handler 保护，但外层
  // 仍活动的 try/except 保护域得以保留（收尾抛错由外层的 finally/except 接手）。
  // 整条链发完按外→内重开（审计-16 H9）。
  void emit_finally_chain(FnState* fs, size_t from = 0) {
    if (from >= fs->finallies.size()) return;
    std::vector<std::pair<size_t, uint8_t>> closed;
    size_t n = fs->finallies.size();
    for (size_t i = n; i-- > from;) {
      const int base = fs->finallies[i].try_group;
      auto& act = fs->active_try_groups;
      if (base >= 0) {
        const size_t bidx = (size_t)base;
        size_t pos = act.size();
        for (size_t k = act.size(); k-- > 0;)
          if (act[k] == bidx) { pos = k; break; }
        if (pos < act.size()) {
          while (act.size() > pos) {
            size_t gid = act.back();
            act.pop_back();
            uint8_t d = 0;
            if (try_group_close(fs, gid, &d)) closed.push_back({gid, d});
          }
        } else {
          uint8_t d = 0;
          if (try_group_close(fs, bidx, &d)) closed.push_back({bidx, d});
        }
      }
      emit_finally_layer(fs, i, false, nullptr);
      if (err.msg.size()) return;
    }
    for (size_t k = closed.size(); k-- > 0;) {
      try_group_reopen(fs, closed[k].first, closed[k].second);
      fs->active_try_groups.push_back(closed[k].first);
    }
  }
  // 当前最内层循环开始以来压入的层 = 链尾连续一段（loop_depth 等于当前循环深度）
  static size_t loop_finally_from(FnState* fs) {
    size_t i = fs->finallies.size();
    while (i > 0 && fs->finallies[i - 1].loop_depth == (int)fs->loops.size()) i--;
    return i;
  }

  // 正常路径/本层收尾：仅发射链尾本项（避免嵌套 with/finally 提前双发）层自身收尾再调一次 = 双发且时序错乱
  void emit_finally_last(FnState* fs) {
    if (fs->finallies.empty()) return;
    emit_finally_layer(fs, fs->finallies.size() - 1, false);
  }

  // gen_yf_seq(fs, dst, src, iter_helper)：yield from / await 共用委托序列。
  int gen_yf_seq(FnState* fs, int dst, int src, const char* iter_helper) {
    int it = fs->reg();
    fs->emit(mk_iABx(OP_GETGLOBAL, it, fs->kstr(fs->intern_c(iter_helper))));
    fs->emit(mk_iABC(OP_MOVE, it + 1, src, 0));
    fs->emit(mk_iABC(OP_CALL, it, 2, 0));
    int v = fs->reg();
    fs->emit(mk_iABC(OP_LOADNIL, v, 0, 0));
    int r = fs->reg();
    int a = fs->reg();
    int depth = a + 1;  // 异常槽：[depth, maxstack) 全为本表达式死临时（it 低于 depth 存活）
    fs->nregs = depth + 1;
    uint32_t head = fs->here();
    fs->kname_op(OP_GETFIELD, r, it, fs->intern_c("send"));
    fs->emit(mk_iABC(OP_MOVE, r + 1, v, 0));  // Bound 方法：self 已绑，唯一实参 = v（首轮 None）
    fs->emit(mk_iABC(OP_CALL, r, 2, 0));      // 子生成器/协程异常照常穿透
    uint32_t post = fs->here();
    fs->emit(mk_iABx(OP_GETGLOBAL, a, fs->kstr(fs->intern_c("__co_alive"))));
    fs->emit(mk_iABC(OP_MOVE, a + 1, it, 0));
    fs->emit(mk_iABC(OP_CALL, a, 2, 0));
    uint32_t jdone = fs->emit(mk_iAsBx(OP_JMPF, a, 0));
    fs->emit(mk_iABC(OP_YIELD, r, 0, 0));      // 挂起值上浮（逐项产出 / Future / 嵌套链）
    fs->emit(mk_iABC(OP_RESUMEVAL, v, 0, 0));  // 外层 send 值 / loop send 回的结果 → 转投子侧
    fs->emit(mk_iJ(OP_JMP, (int32_t)(head - fs->here() - 1)));
    uint32_t end = fs->here();
    // ---- 注入异常 handler ----（临时槽用 v/r/a——均低于 depth，不得触碰异常槽） ----
    uint32_t handler = fs->here();
    fs->emit(mk_iABx(OP_GETGLOBAL, v, fs->kstr(fs->intern_c("__co_alive"))));
    fs->emit(mk_iABC(OP_MOVE, v + 1, it, 0));
    fs->emit(mk_iABC(OP_CALL, v, 2, 0));
    uint32_t jdead = fs->emit(mk_iAsBx(OP_JMPF, v, 0));  // 子侧已死 → 原样上抛
    fs->kname_op(OP_GETFIELD, r, it, fs->intern_c("throw"));
    fs->emit(mk_iABC(OP_MOVE, r + 1, depth, 0));
    fs->emit(mk_iABC(OP_CALL, r, 2, 0));  // r = it.throw(exc)；其自身异常穿透至外层
    fs->emit(mk_iJ(OP_JMP, (int32_t)(post - fs->here() - 1)));  // 捕获后继续 → 复用三态
    uint32_t hdead = fs->here();
    fs->set_sbx(jdead, OP_JMPF, v, (int32_t)(hdead - jdead - 1));
    fs->emit(mk_iABC(OP_RERAISE, depth, 0, 0));
    fs->tryb.push_back({head, end, handler, (uint8_t)depth, fs->here()});
    fs->set_sbx(jdone, OP_JMPF, a, (int32_t)(fs->here() - jdone - 1));
    fs->emit(mk_iABC(OP_MOVE, dst, r, 0));     // 表达式值 = 子侧 return 值
    fs->nregs = depth + 1;
    return dst;
  }

  // gen_await_to(fs, dst, src)：await 脱糖（寄存器序列 = gen_yf_seq）。
  int gen_await_to(FnState* fs, int dst, int src) {
    fs->flags |= PF_GENERATOR;   // async 语句出现即生成器化（await 宽松口径同）
    return gen_yf_seq(fs, dst, src, "__await_iter");
  }

  // ============ 语句 ============
  // 语句边界清死槽（2026-12-04）：表达式临时寄存器在语句结束后不再被读取，但模块/
  // 常驻函数帧的寄存器窗在帧存活期内一直是 GC 根——已弃的大对象/生成器会被最后一个
  // 临时槽钉住到帧结束。这里在每条语句结束时把 [base, session) 的临时寄存器清
  // VAL_NONE：base 是进入语句时的分配器水位（其下是 locals/外层构造状态），
  // session 是本语句内水位峰值。只清死槽，不动活值；钉住范围从"整个帧生命周期"
  // 缩到"一条语句"。
  void stmt(FnState* fs, Node* n) {
    if (!n) return;
    int base = fs->nregs;
    int saved_session = fs->nregs.session;
    fs->nregs.session = base;
    stmt_core(fs, n);
    int top = fs->nregs.session;
    // 尾部清零可省的两类：
    //  - return/break/continue/raise：其后的指令不可达；
    //  - Block：每个子语句自己的 stmt() 已清过 [base, child_top)，块级再清纯属重复
    //    （continue 跳过块尾、return 离帧的既有口径不变）。
    bool no_tail_clear = n->kind == NK_Block || n->kind == NK_Return ||
                         n->kind == NK_Break || n->kind == NK_Continue ||
                         n->kind == NK_Raise;
    if (!no_tail_clear && top > base && err.msg.empty()) {
      // 一条区间清零替代逐寄存器 N 条 LOADNIL（B=count；单语句临时窗 ≤ 250，u8 足够）
      fs->emit(mk_iABC(OP_LOADNIL, base, top - base, 0));
    }
    fs->nregs.v = base;
    fs->nregs.session = saved_session;
  }

  void stmt_core(FnState* fs, Node* n) {
    if (!n || err.msg.size()) return;
    GenGuard gg(stmt_depth, &err, n->line);  // elif 链等按树深递归——护栏见 GenGuard
    if (!gg.ok) return;
    fs->cur_line = n->line;
    fs->cur_col = n->col;
    int base_nregs = fs->nregs;
    switch (n->kind) {
      case NK_Block:
        for (Node* s : n->kids) {
          stmt(fs, s);
          if (err.msg.size()) return;
          fs->nregs = base_nregs;
        }
        return;
      case NK_Pass:
        return;
      case NK_Ann:  // 注解语句（PEP 649）
        gen_ann_stmt(fs, n);
        fs->nregs = base_nregs;
        return;
      case NK_TypeAlias: {  // 类型别名语句 type X = 值（PEP 695）：X = __type_alias__(…)
        int v = gen_type_alias(fs, n);
        if (err.msg.size()) return;
        Node nm{};
        nm.kind = NK_Name;
        nm.str = n->str;
        nm.line = n->line;
        store_name(fs, &nm, v);
        fs->nregs = base_nregs;
        return;
      }
      case NK_ExprStmt:
        exp(fs, n->a);
        fs->nregs = base_nregs;
        return;
      case NK_Assign: {
        int v = exp(fs, n->a);
        if (err.msg.size()) return;
        for (Node* t : n->kids) {
          store_target(fs, t, v);
          if (err.msg.size()) return;
        }
        fs->nregs = base_nregs;
        return;
      }
      case NK_AugAssign: {
        gen_augassign(fs, n);
        fs->nregs = base_nregs;
        return;
      }
      case NK_If: {
        // elif 链迭代展开：原实现递归 stmt(n->c)，~2000 级 elif 会误触 GEN_MAX_DEPTH。
        std::vector<uint32_t> jends;
        Node* cur = n;
        while (true) {
          int c;
          uint32_t jf;
          int fused_reg = -1;
          if (try_fused_cmp_jmp(fs, cur->a, &jf, &fused_reg)) {
            if (err.msg.size()) return;
            c = fused_reg;  // 已发出 FCMP+JMPF（占位），按同一 sbx 协议回填
          } else {
            if (err.msg.size()) return;  // 融合内部已报错（如 too many registers）：不得再编译一次
            c = exp(fs, cur->a);
            if (err.msg.size()) return;
            jf = fs->emit(mk_iAsBx(OP_JMPF, c, 0));
          }
          for (Node* s : cur->kids) {
            stmt(fs, s);
            if (err.msg.size()) return;
            fs->nregs = base_nregs;
          }
          Node* els = cur->c;
          if (els && els->kind == NK_If) {  // 下一级 elif：先跨过本轮 jend JMP
            jends.push_back(fs->emit(mk_iJ(OP_JMP, 0)));
            fs->set_sbx(jf, OP_JMPF, c, (int32_t)(fs->here() - jf - 1));
            cur = els;
            fs->nregs = base_nregs;
            continue;
          }
          if (els && els->kind == NK_Block) {  // else 块
            jends.push_back(fs->emit(mk_iJ(OP_JMP, 0)));
            fs->set_sbx(jf, OP_JMPF, c, (int32_t)(fs->here() - jf - 1));
            for (Node* s : els->kids) {
              stmt(fs, s);
              if (err.msg.size()) return;
              fs->nregs = base_nregs;
            }
            break;
          }
          if (els) {  // else 单语句
            jends.push_back(fs->emit(mk_iJ(OP_JMP, 0)));
            fs->set_sbx(jf, OP_JMPF, c, (int32_t)(fs->here() - jf - 1));
            stmt(fs, els);
            if (err.msg.size()) return;
            break;
          }
          // 无 else：JMPF 直接落到链尾
          fs->set_sbx(jf, OP_JMPF, c, (int32_t)(fs->here() - jf - 1));
          break;
        }
        for (uint32_t j : jends) fs->code[j] = mk_iJ(OP_JMP, (int32_t)(fs->here() - j - 1));
        fs->nregs = base_nregs;
        return;
      }
      case NK_While: {
        uint32_t head = fs->here();
        int c;
        uint32_t jexit;
        int fused_reg = -1;
        if (try_fused_cmp_jmp(fs, n->a, &jexit, &fused_reg)) {
          if (err.msg.size()) return;
          c = fused_reg;  // 占位 JMPF 的被测寄存器 = 慢路径 dst（不成立时执行且恒 FALSE）  // 占位
        } else {
          if (err.msg.size()) return;
          c = exp(fs, n->a);
          if (err.msg.size()) return;
          jexit = fs->emit(mk_iAsBx(OP_JMPF, c, 0));
        }
        fs->loops.push_back({head, {}});
        for (Node* s : n->kids) {
          stmt(fs, s);
          if (err.msg.size()) return;
          fs->nregs = base_nregs;
        }
        fs->emit(mk_iJ(OP_JMP, (int32_t)(head - fs->here() - 1)));
        fs->set_sbx(jexit, OP_JMPF, c, (int32_t)(fs->here() - jexit - 1));
        if (n->c) {  // else：正常耗尽路径
          // CPython：else 子句不在循环体内——先弹出本循环上下文，else 里的 break/continue
          // 绑定到外层循环；本循环体的 break 目标仍是 else 结束处（审计-11 H14a）。
          LoopCtx lp = fs->loops.back();
          fs->loops.pop_back();
          for (Node* s : n->c->kids) {
            stmt(fs, s);
            if (err.msg.size()) return;
            fs->nregs = base_nregs;
          }
          for (uint32_t pc : lp.break_pcs)
            fs->code[pc] = mk_iJ(OP_JMP, (int32_t)(fs->here() - pc - 1));
          fs->nregs = base_nregs;
          return;
        }
        patch_breaks(fs);
        fs->loops.pop_back();
        fs->nregs = base_nregs;
        return;
      }
      case NK_For: {
        if (n->async_stmt) {
          // it = obj.__aiter__（同步调用，3.10 语义）
          int src = exp(fs, n->b);
          if (err.msg.size()) return;
          int it = fs->reg();
          fs->kname_op(OP_GETFIELD, it, src, fs->intern_c("__aiter__"));
          fs->emit(mk_iABC(OP_CALL, it, 1, 0));
          int val = fs->reg();
          uint8_t adep = (uint8_t)(val + 1 > (int)fs->locals.size() ? val + 1
                                                                    : fs->locals.size());
          uint32_t head = fs->here();
          fs->tryb.push_back({head, 0, 0, adep, 0});
          size_t tb_idx = fs->tryb.size() - 1;
          int f = fs->reg();
          fs->kname_op(OP_GETFIELD, f, it, fs->intern_c("__anext__"));
          fs->emit(mk_iABC(OP_CALL, f, 1, 0));
          int ad = fs->reg();
          f = gen_await_to(fs, ad, f);
          uint32_t end = fs->here();
          fs->emit(mk_iABC(OP_MOVE, val, f, 0));
          store_target(fs, n->a, val);
          if (err.msg.size()) return;
          fs->nregs = adep + 1;  // 保护异常槽：body 临时自 adep+1 起
          fs->loops.push_back({head, {}});
          for (Node* s : n->kids) {
            stmt(fs, s);
            if (err.msg.size()) return;
            fs->nregs = adep + 1;
          }
          fs->emit(mk_iJ(OP_JMP, (int32_t)(head - fs->here() - 1)));
          uint32_t jexit = fs->emit(mk_iJ(OP_JMP, 0));  // 占位（正常路径恒走异常出口）
          uint32_t handler = fs->here();
          {
            int m = fs->reg();
            fs->emit(mk_iABx(OP_GETGLOBAL, m, fs->kstr(fs->intern_c("__exc_match__"))));
            // __exc_match__(cls_or_tuple, exc)：类在前、异常在后（except 匹配同序）
            fs->emit(mk_iABx(OP_GETGLOBAL, m + 1,
                             fs->kstr(fs->intern_c("StopAsyncIteration"))));
            fs->emit(mk_iABC(OP_MOVE, m + 2, adep, 0));
            fs->emit(mk_iABC(OP_CALL, m, 3, 0));
            uint32_t jdone2 = fs->emit(mk_iAsBx(OP_JMPT, m, 0));  // 匹配 → 耗尽
            fs->emit(mk_iABC(OP_RERAISE, adep, 0, 0));
            fs->set_sbx(jdone2, OP_JMPT, m,
                                        (int32_t)(fs->here() - jdone2 - 1));
            fs->nregs = m + 1;
          }
          fs->tryb[tb_idx].end = end;
          fs->tryb[tb_idx].handler = handler;
          fs->tryb[tb_idx].hend = fs->here();
          fs->code[jexit] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jexit - 1));
          if (n->c) {
            // else 不在循环体内：先弹本循环上下文（break/continue 绑定外层；审计-11 H14a）
            LoopCtx lp = fs->loops.back();
            fs->loops.pop_back();
            for (Node* s : n->c->kids) {
              stmt(fs, s);
              if (err.msg.size()) return;
              fs->nregs = adep + 1;
            }
            for (uint32_t pc : lp.break_pcs)
              fs->code[pc] = mk_iJ(OP_JMP, (int32_t)(fs->here() - pc - 1));
            fs->nregs = base_nregs;
            return;
          }
          patch_breaks(fs);
          fs->loops.pop_back();
          fs->nregs = base_nregs;
          return;
        }
        int src = exp(fs, n->b);
        if (err.msg.size()) return;
        fs->nregs = src + 3;
        int val = fs->reg();  // = src+3
        uint32_t jprep = fs->emit(mk_iAsBx(OP_FORPREP, src, 0));  // sBx 占位（空循环/出口偏移）
        uint32_t head = fs->here();
        fs->emit(mk_iABC(OP_FORLOOP, src, val, 0));
        uint32_t jexit = fs->emit(mk_iJ(OP_JMP, 0));
        store_target(fs, n->a, val);
        if (err.msg.size()) return;
        fs->loops.push_back({head, {}});
        for (Node* s : n->kids) {
          stmt(fs, s);
          if (err.msg.size()) return;
          fs->nregs = val + 1;
        }
        fs->emit(mk_iJ(OP_JMP, (int32_t)(head - fs->here() - 1)));
        fs->code[jexit] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jexit - 1));
        fs->set_sbx(jprep, OP_FORPREP, src, (int32_t)(fs->here() - jprep - 1));
        if (n->c) {
          // else 不在循环体内：先弹本循环上下文（break/continue 绑定外层；审计-11 H14a）
          LoopCtx lp = fs->loops.back();
          fs->loops.pop_back();
          for (Node* s : n->c->kids) {
            stmt(fs, s);
            if (err.msg.size()) return;
            fs->nregs = val + 1;
          }
          for (uint32_t pc : lp.break_pcs)
            fs->code[pc] = mk_iJ(OP_JMP, (int32_t)(fs->here() - pc - 1));
          fs->nregs = base_nregs;
          return;
        }
        patch_breaks(fs);
        fs->loops.pop_back();
        fs->nregs = base_nregs;
        return;
      }
      case NK_Def:
        gen_def(fs, n, true);
        fs->nregs = base_nregs;
        return;
      case NK_Class:
        gen_class(fs, n, true);
        fs->nregs = base_nregs;
        return;
      case NK_Return: {
        int r;
        bool tail_cand = n->a && n->a->kind == NK_Call && fs->finallies.empty() &&
                         fs->try_depth == 0 && !(fs->flags & PF_GENERATOR);
        if (n->a) {
          r = exp(fs, n->a);
          if (err.msg.size()) return;
        } else {
          r = fs->reg();
          fs->emit(mk_iABC(OP_LOADNIL, r, 0, 0));
        }
        if (tail_cand && fs->here() > 0) {
          Instruction li = fs->code[fs->here() - 1];
          if ((li & 0x7F) == (Instruction)OP_CALL && i_a(li) == (uint8_t)r)
            fs->code[fs->here() - 1] = (li & ~(Instruction)0x7F) | (Instruction)OP_TAILCALL;
        }
        emit_finally_chain(fs);
        if (err.msg.size()) return;
        fs->emit(mk_iABC(OP_RETURN, r, 0, 0));
        fs->nregs = base_nregs;
        return;
      }
      case NK_Break: {
        if (fs->loops.empty()) { *fs->err = {n->line, "'break' outside loop"}; return; }
        emit_finally_chain(fs, loop_finally_from(fs));
        if (err.msg.size()) return;
        {  // 跳转前的临时寄存器清理：内联 finally/with 退出可能留下结果临时槽，不清会被帧钉住
          int top = fs->nregs.session;
          if (top > base_nregs) fs->emit(mk_iABC(OP_LOADNIL, base_nregs, top - base_nregs, 0));
          fs->nregs = base_nregs;
        }
        fs->loops.back().break_pcs.push_back(fs->emit(mk_iJ(OP_JMP, 0)));
        return;
      }
      case NK_Continue: {
        if (fs->loops.empty()) { *fs->err = {n->line, "'continue' outside loop"}; return; }
        emit_finally_chain(fs, loop_finally_from(fs));  // 同 break：只退本循环内的层
        if (err.msg.size()) return;
        {  // 同 break：清 finally 内联产生的临时槽后再跳回循环头
          int top = fs->nregs.session;
          if (top > base_nregs) fs->emit(mk_iABC(OP_LOADNIL, base_nregs, top - base_nregs, 0));
          fs->nregs = base_nregs;
        }
        fs->emit(mk_iJ(OP_JMP, (int32_t)(fs->loops.back().cont_pc - fs->here() - 1)));
        return;
      }
      case NK_Global: case NK_Nonlocal:
        return;  // 预扫描已处理
      case NK_Import: {
        for (Node* im : n->kids) {
          int f = fs->reg();
          fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__import__"))));
          fs->emit(mk_iABx(OP_LOADK, f + 1, fs->kstr(im->str)));
          fs->emit(mk_iABC(OP_CALL, f, 2, 0));
          // import a.b：__import__ 返回完整模块 a.b；无别名时再导入顶层包 a 绑定之
          Str* bindto = !im->names.empty() ? im->names[0] : im->str;
          if (im->names.empty()) {
            uint32_t dl = 0;
            while (dl < im->str->len && im->str->data[dl] != '.') dl++;
            if (dl < im->str->len) {
              bindto = pyl_str_new(vm, im->str->data, dl, true);
              fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__import__"))));
              fs->emit(mk_iABx(OP_LOADK, f + 1, fs->kstr(bindto)));
              fs->emit(mk_iABC(OP_CALL, f, 2, 0));
            }
          }
          Node nm{};
          nm.kind = NK_Name;
          nm.str = bindto;
          nm.line = n->line;
          store_name(fs, &nm, f);
          fs->nregs = f;  // 临时寄存器回收：每项 import 复用同一槽（审计-11 M10）
        }
        fs->nregs = base_nregs;
        return;
      }
      case NK_ImportFrom: {
        if (n->star) {  // from x import *：导入并整表并入当前 env（跳过 '_' 前缀）
          int f = fs->reg();
          fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__import_star__"))));
          fs->emit(mk_iABx(OP_LOADK, f + 1, fs->kstr(n->str)));
          fs->emit(mk_iABC(OP_CALL, f, 2, 0));
          fs->nregs = f + 1;
          fs->nregs = base_nregs;
          return;
        }
        if (n->op >= 1 && n->str->len == (uint32_t)n->op) {
          for (size_t i = 0; i + 1 < n->names.size(); i += 2) {
            Str* nm = n->names[i];
            Str* asname = n->names[i + 1];
            int f = fs->reg();
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__import_rel__"))));
            fs->emit(mk_iABx(OP_LOADK, f + 1, fs->kstr(n->str)));
            fs->emit(mk_iABx(OP_LOADK, f + 2, fs->kstr(nm)));
            fs->emit(mk_iABC(OP_CALL, f, 3, 0));
            Node tgt{};
            tgt.kind = NK_Name;
            tgt.str = asname ? asname : nm;
            tgt.line = n->line;
            store_name(fs, &tgt, f);
            fs->nregs = f;  // 临时寄存器回收（审计-11 M10）
          }
          fs->nregs = base_nregs;
          return;
        }
        int mod = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, mod, fs->kstr(fs->intern_c("__import__"))));
        fs->emit(mk_iABx(OP_LOADK, mod + 1, fs->kstr(n->str)));
        fs->emit(mk_iABC(OP_CALL, mod, 2, 0));
        for (size_t i = 0; i + 1 < n->names.size(); i += 2) {
          Str* nm = n->names[i];
          Str* asname = n->names[i + 1];
          int f = fs->reg();
          // 取值走 __import_from__（CPython IMPORT_FROM 同型）：模块属性缺失且模块为包时回退导入子模块
          fs->nregs = f + 5;  // 实参位 f+1..f+3：写之前抬高水位（maxstack 依据是峰值）
          fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__import_from__"))));
          fs->emit(mk_iABC(OP_MOVE, f + 1, mod, 0));
          fs->emit(mk_iABx(OP_LOADK, f + 2, fs->kstr(n->str)));
          fs->emit(mk_iABx(OP_LOADK, f + 3, fs->kstr(nm)));
          fs->nregs = f + 1;
          fs->emit(mk_iABC(OP_CALL, f, 4, 0));
          Node tgt{};
          tgt.kind = NK_Name;
          tgt.str = asname ? asname : nm;
          tgt.line = n->line;
          store_name(fs, &tgt, f);
          fs->nregs = f;  // 临时寄存器回收（审计-11 M10）
        }
        fs->nregs = base_nregs;
        return;
      }
      case NK_Raise: {
        if (!n->a) {
          // 裸 raise：RERAISE k=1 由运行期取当前活跃异常（except / 异常传播中的 finally / 被调函数
          // 均可重抛；无活跃异常则 RuntimeError——CPython 同，不再编译期拒绝）。
          fs->emit(mk_iABCk(OP_RERAISE, 0, 0, 0, 1));
          return;
        }
        int r = exp(fs, n->a);
        if (err.msg.size()) return;
        if (n->b) {
          int rc = exp(fs, n->b);  // 求值序：先 A 后 B（CPython 同）
          if (err.msg.size()) return;
          fs->emit(mk_iABCk(OP_RAISE, r, rc, 0, 1));
        } else {
          fs->emit(mk_iABC(OP_RAISE, r, 0, 0));
        }
        fs->nregs = base_nregs;
        return;
      }
      case NK_Match:
        gen_match(fs, n);
        fs->nregs = base_nregs;
        return;
      case NK_Try:
        gen_try(fs, n);
        fs->nregs = base_nregs;
        return;
      case NK_Assert: {
        int c = exp(fs, n->a);
        if (err.msg.size()) return;
        uint32_t jok = fs->emit(mk_iAsBx(OP_JMPT, c, 0));
        int f = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("AssertionError"))));
        if (n->b) {
          int m = exp(fs, n->b);
          if (err.msg.size()) return;
          fs->emit(mk_iABC(OP_MOVE, f + 1, m, 0));
          fs->emit(mk_iABC(OP_CALL, f, 2, 0));
        }
        fs->emit(mk_iABC(OP_RAISE, f, 0, 0));
        fs->set_sbx(jok, OP_JMPT, c, (int32_t)(fs->here() - jok - 1));
        fs->nregs = base_nregs;
        return;
      }
      case NK_With:
        gen_with(fs, n);
        fs->nregs = base_nregs;
        return;
      case NK_Del: {
        if (n->a->kind == NK_Name) {
          Res r = resolve(fs, n->a->str, true);
          // 局部名写 VAL_UNDEF（不是 None）：调度循环的 chk_def 在后续任何读取点抛
          // "local variable referenced before assignment"；先自读一次让重复 del 也报错（审计-11 L5）。
          if (r.k == Res::LOCAL) {
            if (fs->is_class_body) fs->class_assigned.erase(n->a->str);
            fs->emit(mk_iABC(OP_MOVE, r.idx, r.idx, 0));  // k=0：UNDEF 即 chk_def
            fs->emit(mk_iABx(OP_LOADK, r.idx, fs->kconst(VAL_UNDEF)));
          }
          else if (r.k == Res::GLOBAL) {
            // 真删除：__delglobal__(name) 经调用帧 env 删除模块绑定
            int f = fs->reg();
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__delglobal__"))));
            fs->emit(mk_iABx(OP_LOADK, f + 1, fs->kstr(n->a->str)));
            fs->emit(mk_iABC(OP_CALL, f, 2, 0));
            fs->nregs = f + 1;
          }
          else *fs->err = {n->line, "cannot delete this name"};
        } else if (n->a->kind == NK_Attribute) {
          int obj = exp(fs, n->a->a);
          if (err.msg.size()) return;
          int f = fs->reg();
          fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("delattr"))));
          fs->emit(mk_iABC(OP_MOVE, f + 1, obj, 0));
          fs->emit(mk_iABx(OP_LOADK, f + 2, fs->kstr(n->a->str)));
          fs->emit(mk_iABC(OP_CALL, f, 3, 0));
        } else if (n->a->kind == NK_Subscript) {
          int obj = exp(fs, n->a->a);
          if (err.msg.size()) return;
          int key;
          if (n->a->b->kind == NK_Slice) {  // del l[1:3]
            key = gen_slice_value(fs, n->a->b);
            if (err.msg.size()) return;
          } else {
            key = exp(fs, n->a->b);
            if (err.msg.size()) return;
          }
          int f = fs->reg();
          fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__delitem__"))));
          fs->emit(mk_iABC(OP_MOVE, f + 1, obj, 0));
          fs->emit(mk_iABC(OP_MOVE, f + 2, key, 0));
          fs->emit(mk_iABC(OP_CALL, f, 3, 0));
          fs->nregs = f + 1;
        } else {
          *fs->err = {n->line, "cannot delete this target"};
        }
        return;
      }
      default:
        *fs->err = {n->line, "internal: bad stmt node"};
        return;
    }
  }

  void patch_breaks(FnState* fs) {
    LoopCtx& lp = fs->loops.back();
    for (uint32_t pc : lp.break_pcs)
      fs->code[pc] = mk_iJ(OP_JMP, (int32_t)(fs->here() - pc - 1));
    lp.break_pcs.clear();
  }

  void gen_augassign(FnState* fs, Node* n) {
    Node* t = n->a;
    if (t->kind == NK_Name) {
      // 装载 → 运算 → 存回
      Res r = resolve(fs, t->str);
      int cur = fs->reg();
      switch (r.k) {
        case Res::LOCAL: fs->emit(mk_iABC(OP_MOVE, cur, r.idx, 0)); break;
        case Res::UPVAL: fs->emit(mk_iABC(OP_GETUPVAL, cur, r.idx + 1, 0)); break;
        case Res::GLOBAL: fs->emit(mk_iABx(OP_GETGLOBAL, cur, fs->kstr(t->str))); break;
      }
      if ((n->op == P_PLUS || n->op == P_MINUS || n->op == P_STAR) &&
          n->b && n->b->kind == NK_Num && n->b->op == 0 &&
          n->b->ival >= -65535 && n->b->ival <= 65535) {
        Op io = n->op == P_PLUS ? OP_IADDI : n->op == P_MINUS ? OP_ISUBI : OP_IMULI;
        fs->emit(mk_iAsBx(io, cur, (int32_t)n->b->ival));
      } else {
        int rhs = exp(fs, n->b);
        if (err.msg.size()) return;
        fs->emit(mk_iABCk(pop_to_op(n->op), cur, cur, rhs));
      }
      store_name(fs, t, cur);
      fs->nregs = cur + 1;
      return;
    }
    if (t->kind == NK_Attribute) {
      int obj = exp(fs, t->a);
      if (err.msg.size()) return;
      int cur = fs->reg();
      fs->kname_op(OP_GETFIELD, cur, obj, t->str);
      if ((n->op == P_PLUS || n->op == P_MINUS || n->op == P_STAR) &&
          n->b && n->b->kind == NK_Num && n->b->op == 0 &&
          n->b->ival >= -65535 && n->b->ival <= 65535) {
        Op io = n->op == P_PLUS ? OP_IADDI : n->op == P_MINUS ? OP_ISUBI : OP_IMULI;
        fs->emit(mk_iAsBx(io, cur, (int32_t)n->b->ival));
      } else {
        int rhs = exp(fs, n->b);
        if (err.msg.size()) return;
        fs->emit(mk_iABCk(pop_to_op(n->op), cur, cur, rhs));
      }
      fs->kname_op(OP_SETFIELD, cur, obj, t->str);
      fs->nregs = obj + 1;
      return;
    }
    if (t->kind == NK_Subscript) {
      int obj = exp(fs, t->a);
      if (err.msg.size()) return;
      int key = t->b->kind == NK_Slice ? gen_slice_value(fs, t->b) : exp(fs, t->b);
      if (err.msg.size()) return;
      int cur = fs->reg();
      fs->emit(mk_iABC(OP_GETTABLE, cur, obj, key));
      if ((n->op == P_PLUS || n->op == P_MINUS || n->op == P_STAR) &&
          n->b && n->b->kind == NK_Num && n->b->op == 0 &&
          n->b->ival >= -65535 && n->b->ival <= 65535) {
        Op io = n->op == P_PLUS ? OP_IADDI : n->op == P_MINUS ? OP_ISUBI : OP_IMULI;
        fs->emit(mk_iAsBx(io, cur, (int32_t)n->b->ival));
      } else {
        int rhs = exp(fs, n->b);
        if (err.msg.size()) return;
        fs->emit(mk_iABCk(pop_to_op(n->op), cur, cur, rhs));
      }
      fs->emit(mk_iABC(OP_SETTABLE, obj, key, cur));
      fs->nregs = obj + 1;
      return;
    }
    *fs->err = {n->line, "invalid augmented assignment target"};
  }

  // ============ 模式匹配============
  // 主体求值一次存寄存器 vreg（整个 match 存活：nregs 恒 ≥ vreg+1，case 体后不复位到 vreg 以下）。
  void gen_pattern(FnState* fs, Node* pat, int vreg, std::vector<uint32_t>* fails) {
    if (err.msg.size()) return;
    fs->cur_line = pat->line;
    fs->cur_col = pat->col;
    switch (pat->kind) {
      case NK_Name:
        if (pat->str == fs->intern_c("_")) return;  // 通配
        store_name(fs, pat, vreg);                  // 捕获
        return;
      case NK_PatAs: {  // p as name：内层匹配成功后整体捕获（失败跳转由内层收集）
        gen_pattern(fs, pat->a, vreg, fails);
        if (err.msg.size()) return;
        store_name(fs, pat, vreg);
        return;
      }
      case NK_Num: case NK_Str: case NK_UnaryOp: case NK_Attribute: {  // 字面量 / 点分值模式：求值 ==
        int t = exp(fs, pat);
        if (err.msg.size()) return;
        int r = fs->reg();
        fs->emit(mk_iABC(OP_ISEQ, r, vreg, t));
        fails->push_back(fs->emit(mk_iAsBx(OP_JMPF, r, 0)));
        fs->nregs = vreg + 1;
        return;
      }
      // PEP 634：None/True/False 字面量模式按 identity 比较（1 不匹配 True）
      case NK_None: case NK_True: case NK_False: {
        int t = exp(fs, pat);
        if (err.msg.size()) return;
        int r = fs->reg();
        fs->emit(mk_iABC(OP_ISID, r, vreg, t));
        fails->push_back(fs->emit(mk_iAsBx(OP_JMPF, r, 0)));
        fs->nregs = vreg + 1;
        return;
      }
      case NK_PatOr: {  // 备选逐个试；非末位失败跳下一备选，成功跳末位之后
        std::vector<uint32_t> oks;
        for (size_t i = 0; i + 1 < pat->kids.size(); i++) {
          std::vector<uint32_t> local;
          gen_pattern(fs, pat->kids[i], vreg, &local);
          if (err.msg.size()) return;
          oks.push_back(fs->emit(mk_iJ(OP_JMP, 0)));
          uint32_t next_alt = fs->here();
          for (uint32_t j : local)  // 本备选失败 → 下一备选
            fs->set_sbx(j, (Op)i_op(fs->code[j]), i_a(fs->code[j]),
                                   (int32_t)(next_alt - j - 1));
        }
        gen_pattern(fs, pat->kids.back(), vreg, fails);
        if (err.msg.size()) return;
        uint32_t after = fs->here();
        for (uint32_t j : oks)
          fs->code[j] = mk_iJ(OP_JMP, (int32_t)(after - j - 1));
        return;
      }
      case NK_PatSeq: {  // __match_seq(v, nmin, nmax) → 序列|None；nmax=-1 任意上界
        int nmin = 0, star_i = -1;
        for (size_t i = 0; i < pat->kids.size(); i++) {
          if (pat->kids[i]->star) star_i = (int)i;
          else nmin++;
        }
        int nmax = star_i >= 0 ? -1 : nmin;
        int f = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__match_seq"))));
        fs->emit(mk_iABC(OP_MOVE, f + 1, vreg, 0));
        load_int(fs, f + 2, nmin);
        load_int(fs, f + 3, nmax);
        fs->emit(mk_iABC(OP_CALL, f, 4, 0));
        int isn = fs->reg();
        fs->emit(mk_iABC(OP_ISNONE, isn, f, 0));
        fails->push_back(fs->emit(mk_iAsBx(OP_JMPT, isn, 0)));
        int idx = fs->reg();
        int pos = 0;
        int nafter = star_i >= 0 ? (int)pat->kids.size() - star_i - 1 : 0;
        for (size_t i = 0; i < pat->kids.size(); i++) {
          Node* el = pat->kids[i];
          if (el->star) {  // 中段捕获：__match_star(seq, before, after)
            if (el->str != fs->intern_c("_")) {
              int g = fs->reg();
              fs->emit(mk_iABx(OP_GETGLOBAL, g, fs->kstr(fs->intern_c("__match_star"))));
              fs->emit(mk_iABC(OP_MOVE, g + 1, f, 0));
              load_int(fs, g + 2, pos);
              load_int(fs, g + 3, nafter);
              fs->emit(mk_iABC(OP_CALL, g, 4, 0));
              store_name(fs, el, g);
              fs->nregs = g + 1;
            }
            continue;  // 星号自身必匹配（长度检查已过）
          }
          // 星号前的元素按正向下标；星号后的元素按负向下标（旧版沿用 pos → 错取星后剩余段开头）
          int p = pos;
          if (star_i >= 0 && (int)i > star_i) p = (int)i - star_i - 1 - nafter;
          load_int(fs, idx, p);
          fs->emit(mk_iABC(OP_GETTABLE, idx, f, idx));
          gen_pattern(fs, el, idx, fails);
          if (err.msg.size()) return;
          pos++;
          fs->nregs = idx + 1;
        }
        fs->nregs = vreg + 1;
        return;
      }
      case NK_PatMap: {  // __match_map(v) → dict|None；逐键存在性 + 值递归（部分匹配）
        // **rest：__match_rest(d, 排除键列表) → 剩余子 dict 绑定
        int f = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__match_map"))));
        fs->emit(mk_iABC(OP_MOVE, f + 1, vreg, 0));
        fs->emit(mk_iABC(OP_CALL, f, 2, 0));
        int isn = fs->reg();
        fs->emit(mk_iABC(OP_ISNONE, isn, f, 0));
        fails->push_back(fs->emit(mk_iAsBx(OP_JMPT, isn, 0)));
        bool has_rest = pat->b != nullptr;
        int keys = 0;  // rest 场景：排除键列表寄存器
        if (has_rest) {
          keys = fs->reg();
          fs->emit(mk_iABC(OP_NEWLIST, keys, 0, 0));
        }
        const int pm_loop_base = fs->nregs;  // 每项临时寄存器水位复位（防逐个元素泄漏；L8）
        for (size_t i = 0; i < pat->kids.size(); i++) {
          fs->nregs = pm_loop_base;
          Node* pair = pat->kids[i];
          int k = exp(fs, pair->a);  // 键常量（str/int[大整数]/bool/None；-int 一元）
          if (err.msg.size()) return;
          if (has_rest) fs->emit(mk_iABC(OP_LIST_APPEND, keys, k, 0));  // A=list B=elem
          int r = fs->reg();
          fs->emit(mk_iABC(OP_IN, r, k, f));
          fails->push_back(fs->emit(mk_iAsBx(OP_JMPF, r, 0)));
          int v = fs->reg();
          fs->emit(mk_iABC(OP_GETTABLE, v, f, k));
          gen_pattern(fs, pair->b, v, fails);
          if (err.msg.size()) return;
        }
        fs->nregs = pm_loop_base;
        if (has_rest) {  // rest = __match_rest(源 dict, 排除键)
          Node* rest = pat->b;  // NK_Name（dstar 标记；_ 不绑定）
          bool wildcard = rest->str->len == 1 && rest->str->data[0] == '_';
          if (!wildcard) {
            int g = fs->reg();
            fs->nregs = g + 3;  // 预留 g+1/g+2 实参槽（maxstack 峰值；L8）
            fs->emit(mk_iABx(OP_GETGLOBAL, g, fs->kstr(fs->intern_c("__match_rest"))));
            fs->emit(mk_iABC(OP_MOVE, g + 1, f, 0));
            fs->emit(mk_iABC(OP_MOVE, g + 2, keys, 0));
            fs->emit(mk_iABC(OP_CALL, g, 3, 0));
            store_name(fs, rest, g);
          }
        }
        fs->nregs = vreg + 1;
        return;
      }
      case NK_ClassPat: {  // isinstance 过滤 + 逐属性 __match_attr（缺失→哨兵→fail）
        int cls = exp(fs, pat->a);
        if (err.msg.size()) return;
        int f = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("isinstance"))));
        fs->emit(mk_iABC(OP_MOVE, f + 1, vreg, 0));
        fs->emit(mk_iABC(OP_MOVE, f + 2, cls, 0));
        fs->emit(mk_iABC(OP_CALL, f, 3, 0));
        fails->push_back(fs->emit(mk_iAsBx(OP_JMPF, f, 0)));
        int ma = 0;
        int npos = (int)pat->ival;
        if (npos > 0) {  // ma = cls.__match_args__（类型属性）
          ma = fs->reg();
          fs->kname_op(OP_GETFIELD, ma, cls, fs->intern_c("__match_args__"));
        }
        size_t total = pat->names.size() + (size_t)npos;
        const int cp_loop_base = fs->nregs;  // 每项临时寄存器水位复位（L8）
        for (size_t i = 0; i < total; i++) {
          fs->nregs = cp_loop_base;
          int a, g = -1;
          if (i < (size_t)npos) {  // 属性名经 __match_posattr（越界 TypeError，CPython 形态）
            g = fs->reg();       // 先占名值槽，再开 __match_attr 帧防重叠
            fs->nregs = g + 5;   // 预留实参槽 g+1..g+4（maxstack 峰值）
            fs->emit(mk_iABx(OP_GETGLOBAL, g, fs->kstr(fs->intern_c("__match_posattr"))));
            fs->emit(mk_iABC(OP_MOVE, g + 1, cls, 0));
            fs->emit(mk_iABC(OP_MOVE, g + 2, ma, 0));
            load_int(fs, g + 3, (int64_t)i);
            load_int(fs, g + 4, (int64_t)npos);
            fs->emit(mk_iABC(OP_CALL, g, 5, 0));
            fs->nregs = g + 1;   // 结果在 g，实参位释放
          }
          a = fs->reg();
          fs->nregs = a + 3;  // 实参 a+1/a+2（maxstack 峰值）
          fs->emit(mk_iABx(OP_GETGLOBAL, a, fs->kstr(fs->intern_c("__match_attr"))));
          fs->emit(mk_iABC(OP_MOVE, a + 1, vreg, 0));
          if (g >= 0) fs->emit(mk_iABC(OP_MOVE, a + 2, g, 0));
          else fs->emit(mk_iABx(OP_LOADK, a + 2, fs->kstr(pat->names[i - npos])));
          fs->emit(mk_iABC(OP_CALL, a, 3, 0));
          fs->nregs = a + 1;
          int s = fs->reg();
          fs->emit(mk_iABx(OP_LOADK, s, fs->kstr(fs->intern_c("@__match_missing__"))));
          int r = fs->reg();
          fs->emit(mk_iABC(OP_ISID, r, a, s));
          fails->push_back(fs->emit(mk_iAsBx(OP_JMPT, r, 0)));
          gen_pattern(fs, pat->kids[i], a, fails);
          if (err.msg.size()) return;
        }
        fs->nregs = vreg + 1;
        return;
      }
      default:
        *fs->err = {pat->line, "invalid pattern"};
    }
  }

  void gen_match(FnState* fs, Node* n) {
    int vreg = fs->reg();  // 主体槽
    exp_to(fs, n->a, vreg);
    if (err.msg.size()) return;
    std::vector<uint32_t> exits;
    CxxGuard<std::vector<uint32_t>> gexits(vm, &exits);  // OOM 异常路径析构保护（审计-11 H14c）
    for (size_t ci = 0; ci < n->kids.size(); ci++) {
      Node* cs = n->kids[ci];
      std::vector<uint32_t> fails;
      CxxGuard<std::vector<uint32_t>> gfails(vm, &fails);
      gen_pattern(fs, cs->a, vreg, &fails);
      if (err.msg.size()) return;
      if (cs->b) {  // 守卫：失败 → 下一 case
        fs->cur_line = cs->b->line;
        fs->cur_col = cs->b->col;
        int g = exp(fs, cs->b);
        if (err.msg.size()) return;
        fails.push_back(fs->emit(mk_iAsBx(OP_JMPF, g, 0)));
        fs->nregs = vreg + 1;
      }
      for (Node* s : cs->kids) {
        stmt(fs, s);
        if (err.msg.size()) return;
        fs->nregs = vreg + 1;
      }
      if (ci + 1 < n->kids.size())
        exits.push_back(fs->emit(mk_iJ(OP_JMP, 0)));  // 体完 → match 出口（无贯穿）
      uint32_t ftgt = fs->here();
      for (uint32_t j : fails)  // 本 case 全部失败点 → 下一 case
        fs->set_sbx(j, (Op)i_op(fs->code[j]), i_a(fs->code[j]),
                               (int32_t)(ftgt - j - 1));
    }
    uint32_t end = fs->here();
    for (uint32_t j : exits) fs->code[j] = mk_iJ(OP_JMP, (int32_t)(end - j - 1));
  }

  void gen_try(FnState* fs, Node* n) {
    // 异常槽水位 = 当前活跃寄存器峰值
    uint8_t depth = (uint8_t)(fs->nregs > (int)fs->locals.size() ? fs->nregs
                                                                 : fs->locals.size());
    bool has_finally = n->b != nullptr;
    fs->try_depth++;
    size_t body_gid = try_group_new(fs, fs->here(), depth);
    try_group_open(fs, body_gid);
    if (has_finally) {
      fs->finallies.push_back(
          {n->b, -1, false, (int)fs->loops.size(), (int)body_gid});  // try 体/子句编译期内联可见
    }
    for (Node* s : n->kids) {
      stmt(fs, s);
      if (err.msg.size()) return;
    }
    try_group_close_active(fs, body_gid);
    uint32_t j_after = fs->emit(mk_iJ(OP_JMP, 0));
    uint32_t handler = fs->here();
    try_group_set_handler(fs, body_gid, handler);
    // finally 存在时，handler（except 子句）与 else 整体再包一层 TryBlock：
    // 旧版只在各路径末尾内联 finally，except/else 中途抛错直接把异常交给外层 → finally 完全不执行。
    size_t outer_gid = 0;
    if (has_finally) {
      outer_gid = try_group_new(fs, handler, depth);
      try_group_open(fs, outer_gid);
      fs->finallies.back().try_group = (int)outer_gid;  // 子句内跳转要切外层保护区
    }
    // 依次匹配 handler（临时寄存器从 depth+1 起，异常值常驻 R[depth]）
    fs->exc_regs.push_back(depth);
    fs->nregs = depth + 1;
    std::vector<uint32_t> clause_exits;
    for (Node* h = n->a; h; h = h->d) {
      fs->cur_line = h->line;
      fs->cur_col = h->col;
      uint32_t j_body = 0xFFFFFFFF;
      int j_reg = 0;
      if (h->a) {  // except 类型
        int t = exp(fs, h->a);
        if (err.msg.size()) return;
        int f = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__exc_match__"))));
        fs->emit(mk_iABC(OP_MOVE, f + 1, t, 0));
        fs->emit(mk_iABC(OP_MOVE, f + 2, depth, 0));
        fs->emit(mk_iABC(OP_CALL, f, 3, 0));
        j_body = fs->emit(mk_iAsBx(OP_JMPF, f, 0));
        j_reg = f;
        fs->nregs = f + 1;
      }
      if (h->str) {  // except ... as e
        Node nm{};
        nm.kind = NK_Name;
        nm.str = h->str;
        nm.line = h->line;
        store_name(fs, &nm, depth);
      }
      fs->nregs = depth + 1;
      for (Node* s : h->kids) {
        stmt(fs, s);
        if (err.msg.size()) return;
        fs->nregs = depth + 1;
      }
      // finally 统一由公共出口/外层异常处理器执行（不再各子句内联：否则子句抛错时漏执行且路径重复）
      clause_exits.push_back(fs->emit(mk_iJ(OP_JMP, 0)));
      if (j_body != 0xFFFFFFFF)
        // （顺次执行点），TRUE 跳 +0、FALSE 亦落入体内——任何子句恒"匹配"（首个子句吞全部异常，__exc_match__ 形同虚设）。
        fs->set_sbx(j_body, OP_JMPF, (uint8_t)j_reg,
                                    (int32_t)(fs->here() - j_body - 1));
    }
    // 无匹配：重抛；finally 由外层处理器统一执行
    fs->emit(mk_iABC(OP_RERAISE, depth, 0, 0));
    fs->exc_regs.pop_back();
    try_group_set_hend(fs, body_gid, fs->here());  // handler 区间终点（RERAISE 后合并点；else/正常路径在区间外）
    // 正常路径
    fs->code[j_after] = mk_iJ(OP_JMP, (int32_t)(fs->here() - j_after - 1));
    if (n->c) {  // try-else
      for (Node* s : n->c->kids) {
        stmt(fs, s);
        if (err.msg.size()) return;
      }
    }
    uint32_t common_exit = fs->here();  // except 子句完成 + else 完成 + 正常路径的公共汇合点
    if (has_finally) {
      try_group_close_active(fs, outer_gid);  // 外层保护域：handler + else（不含收尾本身）
      emit_finally_last(fs);                  // 正常/子句完成：执行一次
      if (err.msg.size()) return;
      uint32_t j_end = fs->emit(mk_iJ(OP_JMP, 0));
      uint32_t outer_handler = fs->here();
      try_group_set_handler(fs, outer_gid, outer_handler);
      emit_finally_last(fs);                  // except/else 抛错：执行 finally 后重抛
      if (err.msg.size()) return;
      fs->emit(mk_iABC(OP_RERAISE, depth, 0, 0));
      try_group_set_hend(fs, outer_gid, fs->here());
      fs->finallies.pop_back();
      fs->code[j_end] = mk_iJ(OP_JMP, (int32_t)(fs->here() - j_end - 1));
    }
    fs->try_depth--;
    for (uint32_t ce : clause_exits)
      fs->code[ce] = mk_iJ(OP_JMP, (int32_t)(common_exit - ce - 1));
  }

  // with A, B: body ≡ with A: with B: body（CPython 语义）
  void gen_with(FnState* fs, Node* n) {
    with_item(fs, n, 0, n->async_stmt);
  }

  void with_item(FnState* fs, Node* n, size_t idx, bool is_async) {
    Node* item = n->kids[idx];
    int mgr = exp(fs, item->a);
    if (err.msg.size()) return;
    // 管理器存水位临时寄存器。
    int wl = fs->reg();
    fs->emit(mk_iABC(OP_MOVE, wl, mgr, 0));
    // finally 上下文先压栈再编译 body：break/continue/return 内联 exit(None)
    fs->finallies.push_back({nullptr, wl, is_async, (int)fs->loops.size()});
    fs->finallies.back().with_line = n->line;
    fs->finallies.back().with_col = n->col;
    fs->try_depth++;
    // val = mgr.__enter__：GETFIELD 绑定 self，无参调用；async → __aenter__ + await
    int f = fs->reg();
    fs->kname_op(OP_GETFIELD, f, wl, fs->intern_c(is_async ? "__aenter__" : "__enter__"));
    fs->emit(mk_iABC(OP_CALL, f, 1, 0));
    if (is_async) {
      int ad = fs->reg();
      f = gen_await_to(fs, ad, f);
    }
    if (item->str) {
      Node nm{};
      nm.kind = NK_Name;
      nm.str = item->str;
      nm.line = item->line;
      store_name(fs, &nm, f);
    }
    fs->nregs = f + 1;
    // 异常槽水位 = max(nregs, locals)
    uint8_t depth = (uint8_t)(fs->nregs > (int)fs->locals.size() ? fs->nregs
                                                                 : fs->locals.size());
    if (fs->nregs < depth + 1) fs->nregs = depth + 1;
    // body（或嵌套的内层管理器）在本管理器 try 区内
    size_t gid = try_group_new(fs, fs->here(), depth);
    try_group_open(fs, gid);
    fs->finallies.back().try_group = (int)gid;
    if (idx + 1 < n->kids.size()) {
      with_item(fs, n, idx + 1, is_async);
      if (err.msg.size()) return;
    } else {
      for (Node* s : n->c->kids) {
        stmt(fs, s);
        if (err.msg.size()) return;
        fs->nregs = depth + 1;
      }
    }
    try_group_close_active(fs, gid);
    uint32_t j_after = fs->emit(mk_iJ(OP_JMP, 0));
    uint32_t handler = fs->here();
    try_group_set_handler(fs, gid, handler);
    fs->cur_line = n->line;  // handler 的 __exit__/RERAISE 归 with 语句行（CPython 同）
    fs->cur_col = n->col;
    // handler：__exit__(exc_type, exc_val, None)；真值 → 抑制（本管理器吞掉，外层不再见异常）
    int sup = depth + 1;
    fs->emit(mk_iABC(OP_LOADFALSE, sup, 0, 0));
    fs->nregs = sup + 1;
    {
      int f2 = fs->reg();
      fs->kname_op(OP_GETFIELD, f2, wl, fs->intern_c(is_async ? "__aexit__" : "__exit__"));
      // exc_type = type(exc)（经 builtin type 取类型对象）
      int t = fs->reg();
      fs->emit(mk_iABx(OP_GETGLOBAL, t, fs->kstr(fs->intern_c("type"))));
      fs->emit(mk_iABC(OP_MOVE, t + 1, depth, 0));
      fs->emit(mk_iABC(OP_CALL, t, 2, 0));
      fs->emit(mk_iABC(OP_MOVE, f2 + 1, t, 0));       // exc_type
      fs->emit(mk_iABC(OP_MOVE, f2 + 2, depth, 0));   // exc_val
      fs->emit(mk_iABC(OP_LOADNIL, f2 + 3, 0, 0));    // traceback（未实现，恒 None）
      fs->emit(mk_iABC(OP_CALL, f2, 4, 0));
      if (is_async) {              // 抑制判定 = await __aexit__(...) 的结果
        int ad2 = fs->reg();
        f2 = gen_await_to(fs, ad2, f2);
      }
      uint32_t j_sup = fs->emit(mk_iAsBx(OP_JMPF, f2, 0));
      fs->emit(mk_iABC(OP_LOADTRUE, sup, 0, 0));
      fs->set_sbx(j_sup, OP_JMPF, f2, (int32_t)(fs->here() - j_sup - 1));
      fs->nregs = f2 + 1;
    }
    if (fs->nregs < sup + 1) fs->nregs = sup + 1;
    uint32_t j_ok = fs->emit(mk_iAsBx(OP_JMPT, sup, 0));  // 抑制 → 跳过重抛与正常 exit
    fs->emit(mk_iABC(OP_RERAISE, depth, 0, 0));           // 不抑制 → 原异常上抛
    // handler 区间终点（RERAISE 属处理体内）：__exit__ 抛新异常时按此区间挂 __context__
    try_group_set_hend(fs, gid, fs->here());
    fs->code[j_after] = mk_iJ(OP_JMP, (int32_t)(fs->here() - j_after - 1));
    // 正常路径 exit(None)：只发本管理器项
    emit_finally_last(fs);
    if (err.msg.size()) return;
    fs->finallies.pop_back();
    fs->try_depth--;
    // 抑制路径汇合点（__exit__ 已按异常调用过，不再走正常 exit）
    fs->set_sbx(j_ok, OP_JMPT, sup, (int32_t)(fs->here() - j_ok - 1));
  }
  // ============ 顶层 ============
  Proto* compile_toplevel(Node* mod, const char* modname) {
    FnState fs(vm);
    CxxGuard<FnState> gfs(vm, &fs);
    fs.err = &err;
    fs.chunkname = chunkname;
    fs.source = pyl_str_c(vm, chunkname);
    fs.name = nullptr;
    fs.is_class_body = false;
    std::set<Str*> bound, gdecl, nldecl;
    std::vector<Str*> order;
    collect_bound(mod, bound, gdecl, nldecl, order);
    // 模块顶层：nonlocal 无外层函数作用域可绑定（审计-11 M11）
    if (!nldecl.empty()) {
      err = {1, "nonlocal declaration not allowed at module level"};
      return nullptr;
    }
    fs.bound = bound;
    // 模块顶层：一切绑定即全局（无局部寄存器）；全局声明并入
    for (Str* s : order) fs.global_decl.insert(s);
    for (Str* s : gdecl) fs.global_decl.insert(s);
    fs.nregs = 0;
    for (Node* s : mod->kids) {
      stmt(&fs, s);
      if (err.msg.size()) return nullptr;
      fs.nregs = (int)fs.locals.size();
    }
    int nr = fs.reg();
    fs.emit(mk_iABC(OP_LOADNIL, nr, 0, 0));
    fs.emit(mk_iABC(OP_RETURN, nr, 0, 0));
    std::vector<Str*> no_params;
    std::vector<Str*> no_kwonly;
    Proto* p = finish_proto(&fs, "<module>", 0, nullptr, nullptr, no_params, no_kwonly);
    if (!p) return nullptr;
    if (p->flags & PF_GENERATOR) {  // 模块级 yield/await：整脚本会被当生成器静默不执行
      err = {fs.cur_line, "yield/await outside function"};
      return nullptr;
    }
    p->module_name = pyl_str_c(vm, modname);
    return p;
  }
};

// ============ 入口 ============
// 源码换行归一：CPython 读源码按通用换行规则把 \r\n 与孤立的\r 一律当 \n——三引号串里、串内续行里的也一样。
struct SrcNewlineNorm {
  std::string buf;
  SrcNewlineNorm(const char*& src, uint32_t& len) {
    if (!src || !memchr(src, '\r', len)) return;
    buf.reserve(len);
    for (uint32_t i = 0; i < len; i++) {
      if (src[i] == '\r') {
        buf.push_back('\n');
        if (i + 1 < len && src[i + 1] == '\n') i++;
      } else {
        buf.push_back(src[i]);
      }
    }
    src = buf.data();
    len = (uint32_t)buf.size();
  }
};

// REPL 判定：buf 是否为"单个表达式"（顶层仅一条 ExprStmt，非赋值/语句块）
bool pyl_repl_is_expr(VM& vm, const char* src, uint32_t len, const char* chunkname) {
  Parser::depth = 0;  // 上次编译若被 OOM 异常打断
  vm.gc.freeze++;
  // 【审计 P2 2026-11-22】OOM 异常 先解冻再重抛（同 pyl_compile；词法驻留分配）
  jmp_buf dz_jb;  // 本层清理 owner 令牌（仅地址比较）
  jmp_buf* volatile dz_saved = vm.recover;
  uint32_t pause_d0 = vm.pause_n;
  vm.recover = &dz_jb;
  try {
  // CxxGuard 必须在 vm.recover 之后构造，保证清理/展开 owner 一致。
  SrcNewlineNorm norm(src, len);
  CxxGuard<SrcNewlineNorm> gnorm(vm, &norm);
  Lexer lex(vm, src, len, chunkname ? chunkname : "<string>");
  CxxGuard<Lexer> glex(vm, &lex);
  std::vector<Token> toks = lex.run();
  CxxGuard<std::vector<Token>> gtoks(vm, &toks);
  bool ok = !toks.empty() && lex.err.msg.empty();
  if (ok) {
    NodeArena arena;
    CxxGuard<NodeArena> garena(vm, &arena);
    Parser ps(vm, std::move(toks), arena, chunkname);
    CxxGuard<Parser> gps(vm, &ps);
    Node* mod = ps.parse_module();
    ok = mod != nullptr && ps.err.msg.empty() &&
         mod->kids.size() == 1 && mod->kids[0]->kind == NK_ExprStmt;
  }
  vm.gc.freeze--;
  vm.recover = dz_saved;
  return ok;
  } catch (const PylThrown&) {
    vm.compile_roots_n = 0;
    pyl_gc_pause_land(vm, pause_d0);
    pyl_sb_cleanup(vm, &dz_jb);
    pyl_cxx_cleanup(vm, &dz_jb);
    vm.recover = dz_saved;
    vm.gc.freeze--;
    throw;
  } catch (...) {
    // 非 PylThrown（词法/解析期 std::bad_alloc 等）：同一收口，绝不让 freeze 永久 +1
    // 或让 vm.recover 指向已退栈的 jmp_buf。
    vm.compile_roots_n = 0;
    pyl_gc_pause_land(vm, pause_d0);
    pyl_sb_cleanup(vm, &dz_jb);
    pyl_cxx_cleanup(vm, &dz_jb);
    vm.recover = dz_saved;
    vm.gc.freeze--;
    throw;
  }
}

// 语法错误诊断：line[:col] + 源码行回显 + 脱字符（col=0 时只出行号）
static void syn_diag(VM& vm, const char* src, uint32_t srclen, const char* chunk,
                     uint32_t line, uint32_t col, const std::string& msg) {
  FILE* out = vm.errout ? vm.errout : stderr;  // errout 未初始化时不得把 nullptr 传给 fprintf（L5）
  if (col)
    fprintf(out, "  File \"%s\", line %u, col %u\n", chunk, line, col);
  else
    fprintf(out, "  File \"%s\", line %u\n", chunk, line);
  char lbuf[220];
  if (line > 0 && pyl_diag_extract_line(src, srclen, line, lbuf, sizeof(lbuf))) {
    uint32_t pad = col ? col - 1 : 0;
    if (pad > 199) pad = 199;
    fprintf(out, "    %s\n    %*s^\n", lbuf, (int)pad, "");
  }
  fprintf(out, "    SyntaxError: %s\n", msg.c_str());
}

Proto* pyl_compile(VM& vm, const char* src, uint32_t len, const char* chunkname, const char* modname,
                   bool allow_top_return, bool strip) {
  Parser::depth = 0;  // 上次编译若被 OOM 异常打断
  const char* chunk = chunkname ? chunkname : "<string>";
  // 【审计 P2 2026-11-22】每次编译复位 compile_roots
  vm.compile_roots_n = 0;
  vm.gc.freeze++;
  // 【审计 P2 2026-11-22】编译期唯一异常 源=OOM MemoryError：曾跳过 freeze--→ 该 VM 永久禁 GC（无界增长）。
  jmp_buf dz_jb;  // 本层清理 owner 令牌（仅地址比较）
  jmp_buf* volatile dz_saved = vm.recover;
  uint32_t pause_d0 = vm.pause_n;
  vm.recover = &dz_jb;
  try {
  SrcNewlineNorm norm(src, len);  // 置于 owner 之后：异常展开时由 CxxGuard 释放其 std::string
  CxxGuard<SrcNewlineNorm> gnorm(vm, &norm);
  Lexer lex(vm, src, len, chunk);
  CxxGuard<Lexer> glex(vm, &lex);
  std::vector<Token> toks = lex.run();
  CxxGuard<std::vector<Token>> gtoks(vm, &toks);
  if (lex.err.msg.size()) {
    vm.gc.freeze--;
    vm.recover = dz_saved;
    syn_diag(vm, src, len, chunk, lex.err.line,
             lex.err_col ? lex.err_col : lex.tok_col(), lex.err.msg);
    return nullptr;
  }
  NodeArena arena;
  CxxGuard<NodeArena> garena(vm, &arena);
  Parser ps(vm, std::move(toks), arena, chunkname, src, len, allow_top_return, strip);
  CxxGuard<Parser> gps(vm, &ps);
  Node* mod = ps.parse_module();
  // 吞错族根治——子解析失败但语句节点非空返回（如 return *）时 err 已置位
  if (!mod || ps.err.msg.size()) {
    vm.compile_roots_n = 0;
    vm.gc.freeze--;
    vm.recover = dz_saved;
    // 列取失败点 token（错误路径即时返回，ps.p 即停在该 token）
    uint32_t pcol = 0;
    if (!ps.toks.empty())
      pcol = ps.toks[ps.p < ps.toks.size() ? ps.p : ps.toks.size() - 1].col;
    syn_diag(vm, src, len, chunk, ps.err.line, pcol, ps.err.msg);
    return nullptr;
  }
  Codegen cg(vm, arena, chunk);
  CxxGuard<Codegen> gcg(vm, &cg);
  Proto* p = cg.compile_toplevel(mod, modname ? modname : "__main__");
  if (!p || cg.err.msg.size()) {
    vm.compile_roots_n = 0;
    vm.gc.freeze--;
    vm.recover = dz_saved;
    syn_diag(vm, src, len, chunk, cg.err.line, 0, cg.err.msg);  // codegen 错误仅行号
    return nullptr;
  }
  vm.compile_roots_n = 0;
  vm.gc.freeze--;
  vm.recover = dz_saved;
  return p;
  } catch (const PylThrown&) {
    vm.compile_roots_n = 0;
    pyl_gc_pause_land(vm, pause_d0);
    pyl_sb_cleanup(vm, &dz_jb);
    pyl_cxx_cleanup(vm, &dz_jb);
    vm.recover = dz_saved;
    vm.gc.freeze--;
    throw;
  } catch (...) {
    // 非 PylThrown：同一收口（编译期 std::bad_alloc 曾使 gc.freeze 永久 +1）。
    vm.compile_roots_n = 0;
    pyl_gc_pause_land(vm, pause_d0);
    pyl_sb_cleanup(vm, &dz_jb);
    pyl_cxx_cleanup(vm, &dz_jb);
    vm.recover = dz_saved;
    vm.gc.freeze--;
    throw;
  }
}

// ============ 反汇编 ============
void pyl_dump_proto(Proto* p, FILE* f, int indent) {
  for (int i = 0; i < indent; i++) fputc(' ', f);
  fprintf(f, "%s params=%d vararg=%d kwargs=%d upvals=%d maxstack=%d flags=0x%x code=%u\n",
          p->name ? p->name->data : "<module>", p->numparams, p->is_vararg, p->has_kwargs,
          p->nupvals, p->maxstack, p->flags, p->ncode);
  for (uint32_t i = 0; i < p->nk; i++) {
    for (int q = 0; q < indent + 2; q++) fputc(' ', f);
    Value v = p->k[i];
    if (v == VAL_UNDEF) fprintf(f, "k[%u] = <undef>\n", i);
    else if (v_is_int(v)) fprintf(f, "k[%u] = %lld\n", i, (long long)v_int(v));
    else if (v_is_double(v)) fprintf(f, "k[%u] = %g\n", i, v_dbl(v));
    else if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) fprintf(f, "k[%u] = \"%s\"\n", i, ((Str*)v_ptr(v))->data);
    else fprintf(f, "k[%u] = <obj>\n", i);
  }
  for (uint32_t i = 0; i < p->ncode; i++) {
    Instruction inst = p->code[i];
    Op op = (Op)i_op(inst);
    uint32_t ln = p->lines ? p->lines[i] : 0;
    for (int q = 0; q < indent + 2; q++) fputc(' ', f);
    switch (op) {
      case OP_JMP:
        fprintf(f, "%4u  L%-4u %-12s sJ=%-6d (-> %lld)\n", i, ln, op_name(op),
                (int)i_sj(inst), (long long)i + 1 + i_sj(inst));
        break;
      case OP_LOADK: case OP_GETGLOBAL: case OP_SETGLOBAL: case OP_CLOSURE:
        fprintf(f, "%4u  L%-4u %-12s A=%-3d Bx=%-6u\n", i, ln, op_name(op),
                (int)i_a(inst), (unsigned)i_bx(inst));
        break;
      case OP_JMPF: case OP_JMPT: case OP_FORPREP:
        fprintf(f, "%4u  L%-4u %-12s A=%-3d sBx=%-6d (-> %lld)\n", i, ln, op_name(op),
                (int)i_a(inst), (int)i_sbx(inst), (long long)i + 1 + i_sbx(inst));
        break;
      case OP_LOADI:
      case OP_ADDI: case OP_SUBI: case OP_MULI:
      case OP_IADDI: case OP_ISUBI: case OP_IMULI:
        fprintf(f, "%4u  L%-4u %-12s A=%-3d sBx=%-6d\n", i, ln, op_name(op),
                (int)i_a(inst), (int)i_sbx(inst));
        break;
      default:
        fprintf(f, "%4u  L%-4u %-12s A=%-3d B=%-3d C=%-3d%s\n", i, ln, op_name(op),
                (int)i_a(inst), (int)i_b(inst), (int)i_c(inst),
                i_k(inst) ? " k=1" : "");
        break;
    }
  }
  for (uint32_t i = 0; i < p->nprotos; i++) pyl_dump_proto(p->protos[i], f, indent + 4);
}

}  // namespace pyl

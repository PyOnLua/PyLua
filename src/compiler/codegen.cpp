// codegen.cpp — AST → 寄存器字节码：两遍扫描（绑定名预收集，函数级作用域）、
// LEGB/upvalue 捕获（class body 为捕获屏障）、零开销异常表、finally 内联复制、
// 推导式/with/装饰器脱糖。寄存器分配：Lua 式水位法（locals 低寄存器，临时高水位）。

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
// 第二轮审核 Crit-5 / 门禁 R24：maxstack 原先只取 codegen 的水位峰值，十余处 "f + k" 直写
// （管道、f-string 转换、类基、解包、with/async for/match 等）不抬水位——帧顶低于实际使用的
// 寄存器，写越帧 / unwind 漏清。现由字节码反推上界，finish_proto 与 .plc 反序列化共用，
// 新增 codegen 路径无需再手工维护水位。编码约定以 vm.cpp 各 VM_CASE 为准
int pyl_inst_reg_hi(Instruction inst) {
  int a = i_a(inst), b = i_b(inst), c = i_c(inst);
  auto mx = [](int x, int y) { return x > y ? x : y; };
  switch ((Op)i_op(inst)) {
    case OP_JMP: case OP_EXTEND:  // OP_EXTEND 的 C 为常量池高位字节，不触及寄存器
      return 0;
    case OP_LOADK: case OP_LOADI: case OP_LOADNIL: case OP_LOADTRUE: case OP_LOADFALSE:
    case OP_GETGLOBAL: case OP_SETGLOBAL: case OP_GETUPVAL: case OP_SETUPVAL:
    case OP_CLOSURE: case OP_RETURN: case OP_CLOSE: case OP_JMPF: case OP_JMPT:
    case OP_RERAISE: case OP_YIELD: case OP_RESUMEVAL: case OP_NEWSET:
    case OP_ADDI: case OP_SUBI: case OP_MULI:  // 批次5C-C2：iAsBx 立即数——仅 A 是寄存器
    case OP_IADDI: case OP_ISUBI: case OP_IMULI:
      return a + 1;
    case OP_FORPREP:  // 批次5C-C3：数值模式 A..A+2 三状态槽（通用模式仅 A）——足迹 a+3
      return a + 3;
    case OP_FORLOOP:  // 批次5C-C3：读状态块 A..A+2、写循环变量 B
      return mx(a + 2, b) + 1;
    case OP_MOVE: case OP_GETFIELD: case OP_SETFIELD: case OP_TRYGETFIELD:
    case OP_NEG: case OP_BNOT: case OP_NOT: case OP_LEN: case OP_ISNONE:
    case OP_GETITER: case OP_FORITER: case OP_SETDEF: case OP_SETKWDEF:
    case OP_LIST_APPEND: case OP_SET_INSERT:
    case OP_TOSTR: case OP_TOREPR:  // 批次5C-C5：iABC 双操作数（A=dst B=src）
      return mx(a, b) + 1;
    case OP_SELF:
      return mx(a + 1, b) + 1;
    case OP_RAISE:
      return (i_k(inst) ? mx(a, b) : a) + 1;
    case OP_NEWLIST: case OP_NEWTUPLE:
      return a + b + 1;
    case OP_NEWDICT:
      return a + 2 * b + 1;
    case OP_CALL: case OP_TAILCALL:
      return mx(a + (b > 0 ? b : 1), c);  // 函数 A + 实参 A+1..A+B-1；C≠0 时 kw 在 R[C-1]
    case OP_CALL_LIST:
      return mx(mx(a, b) + 1, c);
    case OP_CONCAT:
      return mx(a, mx(b, c)) + 1;  // 源区间 [B, C]
    default:  // GETTABLE / SETTABLE / TRYGETTABLE / 算术 / 比较 / IN / DICT_INSERT / ISID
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
struct LocalVar { Str* name; uint8_t reg; bool captured; };
struct TryGen { uint32_t start, end, handler; uint8_t depth; uint32_t hend; };
struct LoopCtx {
  uint32_t cont_pc;
  std::vector<uint32_t> break_pcs;
};
struct FinallyCtx {
  Node* body = nullptr;   // finally 块（内联副本）
  int with_local = -1;    // with：管理器所在寄存器（exit 调用；2026-11-25 起是水位临时寄存器，不进 locals）
  bool with_async = false;  // async with：exit 调用 __aexit__ + await（v0.12）
  int loop_depth = 0;     // 压栈时的循环嵌套深度（fs->loops.size()）：break/continue 只内联本循环内的层
};

// 寄存器水位：v 当前值，peak 历史高点（maxstack 依据——语句间复位不丢失高点）
struct RegWater {
  int v = 0, peak = 0;
  operator int() const { return v; }
  RegWater& operator=(int x) { v = x; if (x > peak) peak = x; return *this; }
  int operator++(int) { int r = v++; if (v > peak) peak = v; return r; }
};

// codegen 递归深度护栏（2026-11-25，审核报告"高危 17"）：左倾的表达式树（长加法链、长 or/and 链）
// 与 elif 链在解析端是循环，AST 却按树深递归（exp / stmt / scan_yield）——实测 5000 层还能过、
// 10000 层打爆 2MB 栈。解析器的 MAX_NEST 管不到这种形态。上限 2000：留足余量（工作线程的栈
// 可能比主线程小），也远高于正常源码会出现的深度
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
  std::vector<Value> k;
  std::vector<Proto*> protos;
  std::vector<UpvalGen> upvals;   // env 固定 0 号
  std::vector<LocalVar> locals;
  std::set<Str*> bound;
  std::set<Str*> global_decl, nonlocal_decl;
  bool is_class_body = false;
  bool ann_thunk = false;      // 本函数是注解 thunk（typing 轮阶段 5）：允许直接捕获类体父作用域的局部名
  bool tp_wrapper = false;     // 本函数是带类型参数的 def / class 的匿名包装（阶段 6）：其中的 def / class 照常编译
  int compr_depth = 0;         // 批次5C-C4：当前打开的内联推导式层数（≥2 时更深者回落闭包旧路径）
  Str* name = nullptr;
  RegWater nregs;
  uint32_t cur_line = 1;
  uint16_t cur_col = 1;   // 诊断列（与 lines 平行压 cols；见 Proto.cols）
  std::vector<uint16_t> cols;
  uint32_t flags = 0;
  std::vector<LoopCtx> loops;
  std::vector<FinallyCtx> finallies;
  // 常量池去重索引（批次5B-B6）：池 ≥64 项才建（O(nk²) 只在 typing.pyl 这类大池函数上发生；
  // 小函数保持零分配线性）。键 = Value 位型（u64 唯一：int48 标签位与合法 double 的 NaN
  // 规范化互斥、指针按地址）——与线性扫的 k[i]==v 位比较严格等价
  std::unordered_map<uint64_t, uint32_t> kmap;
  bool kmap_on = false;
  int try_depth = 0;  // v0.12 TCO
  Str* annot = nullptr;  // v0.12：def 节点注解串透传（finish_proto 落 Proto）：活跃 try（含 except-only）深度——尾调用识别的排除项
                       //（tailcall 切 proto 后 pc 不在旧 tryb 区间，except 捕获语义会漂移）
  std::vector<int> exc_regs;      // 当前异常值寄存器栈（bare raise 用）
  CGError* err = nullptr;
  Str* doc = nullptr;         // 函数文档串（Node.doc → Proto.doc）
  uint32_t first_line = 0;    // def/class 语句所在行（→ Proto.first_line；指令行号表首项是体首语句行，不能用）
  const char* chunkname = "";
  Str* source = nullptr;

  FnState(VM& v) : vm(v) {}

  uint32_t emit(Instruction i) {
    code.push_back(i);
    lines.push_back(cur_line);
    cols.push_back(cur_col);
    return (uint32_t)code.size() - 1;
  }
  uint32_t here() const { return (uint32_t)code.size(); }
  // 回填 sBx 编码的跳转（2026-11-25，审核报告"高危 22"）。sBx 是 17 位有符号（-65535..65536），
  // mk_iAsBx 直接 & 0x1FFFF——超范围静默回绕，条件跳转跳进指令流中间（6.8 万条指令的 if 体
  // 访问冲突崩溃）。越界记语法错误，编译收尾统一带出；占位指令原样留着（这份产物不会运行）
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
    if (kmap_on) {  // 批次5B-B6：大池哈希去重（等价性见字段注）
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
  // 属性指令名字常量：kstr8 已退役（2026-11-28 H-8）——8 位 C 字段 + >255 编译错的形态在
  // 常量超 255 的函数里误报 SyntaxError（带注解/泛型函数及 with/yield from/match 等语法糖
  // 全中招）；一律走 kname_op 自动前置 OP_EXTEND。常量池回绕混淆的背景见"致命 19"备注
  // 属性指令（GETFIELD/SETFIELD/SELF/TRYGETFIELD）名字常量下标：>255 时前置 OP_EXTEND 携带高位
  //（EXTEND 链 ext = ext<<8 | C 累积、最高位组先发），低 8 位进属性指令的 C 字段。返回属性指令下标。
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
  const char* chunkname;
  CGError err;
  int compr_counter = 0;
  int exp_depth = 0;   // exp / scan_yield 的递归深度（GenGuard）
  int stmt_depth = 0;  // stmt 的递归深度（与表达式分开计：elif 链的层数不该被条件表达式的几层挤占）
  int bound_depth = 0; // collect_bound 递归深度（Crit-6：防止深嵌套 AST 打爆栈）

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
        for (Node* t : n->kids) bind_name(t);
        collect_bound(n->a, bound, gdecl, nldecl, order);
        return;
      case NK_Ann:  // x: T [= v]（PEP 526）：带值才绑定名；注解式与值式按普通表达式下钻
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
        collect_bound(n->b, bound, gdecl, nldecl, order);
        return;
      case NK_ExprStmt: case NK_Return: case NK_Assert: case NK_Raise:
        collect_bound(n->a, bound, gdecl, nldecl, order);
        collect_bound(n->b, bound, gdecl, nldecl, order);
        return;
      case NK_Walrus:  // v0.7：海象在当前函数绑定目标名（推导式内泄漏为 PyLua quirk）
        bind_name(n->a);
        collect_bound(n->b, bound, gdecl, nldecl, order);
        return;
      case NK_If: {
        // elif 链迭代展开（Crit-6）：避免长 elif 链递归爆 C 栈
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
        collect_bound(n->b, bound, gdecl, nldecl, order);
        for (Node* s : n->kids) collect_bound(s, bound, gdecl, nldecl, order);
        collect_bound(n->c, bound, gdecl, nldecl, order);
        return;
      case NK_Def: case NK_Class:
        if (!bound.count(n->str)) { bound.insert(n->str); order.push_back(n->str); }
        return;  // 不进入嵌套作用域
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
          if (h->str && !bound.count(h->str)) { bound.insert(h->str); order.push_back(h->str); }
          for (Node* s : h->kids) collect_bound(s, bound, gdecl, nldecl, order);
        }
        if (n->c) collect_bound(n->c, bound, gdecl, nldecl, order);
        if (n->b) collect_bound(n->b, bound, gdecl, nldecl, order);
        return;
      case NK_Del:
        bind_name(n->a);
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
        // 表达式节点：下钻找海象目标（2026-11-25，审核报告"高危 23"）。原先这里直接 return，
        // 表达式里的 (n := …) 不进绑定集 → store_name 落到 SETGLOBAL，函数局部变量泄漏成全局
        //（if (n := len(xs)) > 0: 之后的 n 是全局，应为局部）。不进入嵌套作用域：lambda /
        // def / 类体 / 参数默认值 / 推导式（推导式内泄漏是既有 quirk，不变）。
        // 左孩子（n->a）用循环走：长加法链 / 属性链 / 一元链都是左倾树，按树深递归会打爆 C 栈
        for (Node* e = n; e; ) {
          Node* next = e->a;
          switch (e->kind) {
            case NK_Lambda: case NK_Def: case NK_Class: case NK_Comp: case NK_ArgDef:
              next = nullptr;  // 嵌套作用域：不下钻（连同其左孩子——NK_Comp 的 a 是元素表达式）
              break;
            case NK_Walrus:
              collect_bound(e, bound, gdecl, nldecl, order);  // 走上面的专项分支：绑定目标名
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
      case NK_PatMap: {  // v0.7：kids = NK_Pair{a=键常量, b=值模式}；b = **rest 目标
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
  // fs = 捕获者。instack=1 仅出现在直接捕获父帧局部时（idx=父帧寄存器号）；
  // 间接捕获为透传 {instack=0, idx=父 proto upval 槽位（含 env 偏移 +1）}。
  int capture_upval(FnState* fs, Str* name) {
    for (uint32_t i = 0; i < fs->upvals.size(); i++)
      if (fs->upvals[i].name == name) return (int)i;
    FnState* p = fs->prev;
    if (!p) return -1;
    // 类体父作用域的局部名默认不直接捕获（类体硬作用域边界：类体里的 lambda / 方法体看不到类体名——
    // CPython 同，`f = lambda: T` 调用时 NameError）。例外=注解 thunk：CPython 的类体 __annotate__ 能看到
    // 类体名字（`T = str; z: T` 得 str）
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
  Res resolve(FnState* fs, Str* name) {
    if (fs->global_decl.count(name)) return {Res::GLOBAL, 0};
    LocalVar* lv = fs->find_local(name);
    if (lv) return {Res::LOCAL, lv->reg};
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
        if (e->op == 2) {  // v0.5 大整数字面量（str=数字串，ival=进制）→ 常量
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
      case NK_Bytes: {  // b'..' 常量（v0.10；转义已在词法层解码为字节序列）
        int dst = fs->reg();
        // 2026-11-22 poison×294 族修复：编译期 Bytes 在 finish_proto 前仅存 FnState.k
        //（C++ 向量，GC 不可见）——固定数组挂根（零分配路径，见 VM.compile_roots 注；
        // 首版 dict 去重方案实测反而放大触发率，弃）
        Value bv = v_ptrv(pyl_new_bytes(vm, e->str->data, e->str->len));
        if (vm.compile_roots_n < 256) vm.compile_roots[vm.compile_roots_n++] = bv;
        fs->emit(mk_iABx(OP_LOADK, dst, fs->kconst(bv)));
        return dst;
      }
      case NK_True: { int d = fs->reg(); fs->emit(mk_iABC(OP_LOADTRUE, d, 0, 0)); return d; }
      case NK_False: { int d = fs->reg(); fs->emit(mk_iABC(OP_LOADFALSE, d, 0, 0)); return d; }
      case NK_None: { int d = fs->reg(); fs->emit(mk_iABC(OP_LOADNIL, d, 0, 0)); return d; }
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
          if (!has_kw && !has_star && !has_dstar && right->kids.size() + 1 <= 250) {
            // 快路径：管道值 + 附加实参直写 callee+1..
            int callee = exp(fs, callee_ast);
            if (err.msg.size()) return 0;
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
          int callee = exp(fs, callee_ast);
          if (err.msg.size()) return 0;
          int lreg = fs->reg();
          fs->emit(mk_iABC(OP_NEWLIST, lreg, 0, 0));
          fs->emit(mk_iABC(OP_LIST_APPEND, lreg, piped, 0));
          int c_op = gen_args_slow(fs, right, lreg);
          if (err.msg.size()) return 0;
          fs->emit(mk_iABC(OP_CALL_LIST, callee, lreg, c_op));
          fs->nregs = callee + 1;
          return callee;
        }
        {  // 批次5C-C0：纯字面量子集先试折（护栏见 fold_const 头注）
          Value fv;
          if (fold_const(e, &fv)) return emit_const_value(fs, fv);
        }
        {  // 批次5C-C2：右操作数为 int 字面量 → 立即数算术（免 LOADI+寄存器）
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
        {  // 批次5C-C0
          Value fv;
          if (fold_const(e, &fv)) return emit_const_value(fs, fv);
        }
        int a = exp(fs, e->a);
        if (err.msg.size()) return 0;
        if (e->op == P_PLUS) return a;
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
        {  // 批次5C-C0：单比较纯字面量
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
        // A4：实参直写 callee+1.. 须含基址校验绝对寄存器顶（iABC 8 位字段 + 250 帧上限）
        if (callee + 1 + (int)e->kids.size() > 250) {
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
        if (e->kids.size() > 127) { *fs->err = {e->line, "dict literal too long"}; return 0; }
        fs->emit(mk_iABC(OP_NEWDICT, dst, 0, 0));
        for (Node* pr : e->kids) {
          if (pr->star) {  // {**m}：__merge(dst, m)（2026-11-22；m 须为 dict）
            int f = fs->reg();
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
        bool has_star = false;
        for (Node* el : e->kids)
          if (el->unpack) { has_star = true; break; }
        if (has_star) {  // {*x, ...}：经 list 增量装填后 set() 转换（2026-11-22）
          if (e->kids.size() > 250) { *fs->err = {e->line, "set literal too long"}; return 0; }
          int save = fs->nregs;
          fs->emit(mk_iABC(OP_NEWLIST, dst, 0, 0));
          for (Node* k : e->kids) {
            if (k->unpack) {
              int f = fs->reg();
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
        fs->emit(mk_iABC(OP_NEWSET, dst, 0, 0));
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
        if (e->op == 2) {  // await X（v0.8 专用脱糖——不复用 yield-from 的偏差路径）
          int dst = fs->reg();
          int src = exp(fs, e->a);
          if (err.msg.size()) return 0;
          return gen_await_to(fs, dst, src);
        }

        if (e->op == 1) {  // yield from X：与 await 同一委托序列（gen_yf_seq；
          // v0.12 偏差详解 #3 重写——send 透传/return 捕获/throw 转投三语义就位）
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
        fs->emit(mk_iABC(OP_YIELD, dst, 0, 0));
        fs->emit(mk_iABC(OP_RESUMEVAL, dst, 0, 0));
        return dst;
      }
      case NK_Comp:
        return gen_compr(fs, e);
      case NK_FStr:
        return gen_fstr(fs, e);
      case NK_Walrus: {  // (x := v)：值为表达式结果；副作用绑定 x（v0.7）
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

  // ---- 常量折叠（2026-11-28 批次5C-C0；CPython flowgraph.c fold_const_binop 同型）----
  // 纯字面量子集求值：两侧均折得值 → pyl_arith/pyl_cmp 一次算出入常量池。白名单外的
  // 组合一律不折（照发运行时指令——错误语义/求值序/可重入面全保持）：
  //   · 会抛的形态不折：除/模零（int 与 double 0）、~i64 域外、负数索引比较序细节、NaN
  //   · 会挂死/巨分配的不折：整幂 |底|>2^32 或 exp∉[0,64] 或位宽积>128；移位 ∉[0,63]；
  //     MUL 结果粗检 >2^62；str/bytes 重复 n>4096 或结果 >1MB
  //   · 仅认 int/double/str/bytes/bool/None 字面量与其 NEG/BNOT/单比较——名字/f-string/
  //     元组/实例不可折（可绑定或可重入）
  //   · Bytes 结果挂 compile_roots（余量 <200 才折，防 256 上限击穿——NK_Bytes 同型）
  bool fold_const(const Node* n, Value* out, int depth = 0) {
    // 深度护栏（🔴左深字面量链 a+a+... 2 万项会先于 GenGuard 保护的 exp() 在本递归打爆
    // C 栈——套件 347 add 段实锤静默崩）：64 层外的子树不折（正常表达式常量远浅于此）
    if (depth > 64) return false;
    switch (n->kind) {
      case NK_Num:
        // op==2 是大整数字面量（str=数字串 ival=进制，非 double！）——不折（走原常量路径）。
        // op==0 int：canonical 化——ival 越 int48 域必须 pyl_int 装箱 Int64，v_int48 直接
        // 截断（2^62 折成 0 → b'x' * 2**62 得空串，套件 362 实锤）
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
        if (n->op == P_PLUS) return fold_const(n->a, out, depth + 1);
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
        // 位运算族（<< >> & | ^）Python 语义要求两侧 int——float 形态是运行时 TypeError，
        // 且 pyl_arith 的 float 位运算路径会失控分配（1.5<<1.0 编译期 OOM 实锤）：不折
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
        auto textual = [](Value v) {
          return v_is_ptr(v) && (v_ptr(v)->tt == T_STR || v_ptr(v)->tt == T_BYTES);
        };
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

  // ---- 比较跳转融合（批次5C-C1；Lua LTI skip-next 同型）----
  // 仅语句级 if/while 的"比较直接喂 JMPF"形态：发 FCMP{dir} A=left B=right（C=慢路径
  // dst 临时）+ 紧随原 JMPF 的占位一条（FCMP 成立 pc+=2 跳过它）。返回 JMPF 占位下标
  // ——补丁语义与原 JMPF 完全一致（set_sbx 回填 continue/exit 目标）。
  // 条件形态判定：NK_Compare 单比较、操作符 ∈ 六向、两侧是可寄存器化的表达式。
  // negate（not in / is not）不融合；链式比较不融合。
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
    // 占位：与 JMPF 同宽（iAsBx）——补丁逻辑复用 set_sbx(jf, OP_JMPF, tmp, ...)
    // 占位指令本身永远被 FCMP 的 pc+=2 跳过（成立）或 pc+=1 执行（不成立——真跳出口）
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
    // A4：元素直写 dst+1.. 含基址校验（原只查元素数，dst>0 时可越 250 帧上限）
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
    // 星号解包形态（2026-11-22）：NEWLIST(0) 增量装填（普通元素 LIST_APPEND，
    // *expr 走 __extend 内建）；tuple/set 结果经内建转换（零新 Op）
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

  // 慢路径实参装载（gen_call / 管道 / ?. 调用三处共用；2026-11-25 抽出）：位置实参（含 * 展开）
  // 追加进 lreg 的 List，关键字实参与 ** 展开进 kreg 的 Dict。返回 CALL_LIST 的 C 操作数
  //（0 = 无关键字实参）。关键字实参按值节点上的 kwarg 标记识别（2026-11-25，审核报告"高危 20"）：
  // 原先按"关键字固定在 kids 尾部 names.size() 个"对齐——h(a=1, **d)、h(a=1, *xs) 里排在
  // ** / * 之前的 a=1 被当成位置实参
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
        fs->nregs = f + 3;  // 同上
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
        // A4：值已入列表即消费——仅高水位时回落复用临时槽（解锁 250+ 实参；常规
        // 调用保持原水位不动——存量 codegen 对参数区上方的活跃寄存器有隐式依赖，
        // 无条件下沉在 threads+stress 下致值损坏，见审核轮复盘）。
        // P1（2026-11-28 全量审查）：回落下限不得低于 kreg+1——kwargs 先行时 kreg 就在
        // lreg+1，深表达式推高水位后回落到 lreg+1，下一个位置实参的临时槽直写 kreg 覆写
        // kwargs 字典槽（CALL_LIST 读到垃圾：实测 200 局部 + f(**d, 深表达式, 普通参) 报
        // "TypeError: **kwargs argument must be a dict"=错代码）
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
      // 关键字 / * / ** 实参（2026-11-25，审核报告"高危 20"）：原先一律按位置直写——
      // c?.m(q=1) 的 q=1 成了位置实参，c?.n(*[1, 2]) 把列表整个传了进去。接收者非 None 时
      // 走与普通调用相同的慢路径装载；None 时照旧整体 None、实参不求值
      bool complex_args = !e->names.empty();
      for (Node* a : e->kids)
        if (a->unpack || a->dstar) complex_args = true;
      if (complex_args) {
        int lreg = fs->reg();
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
    // 批次2（2026-11-28）：obj.m(args) 方法调用超指令——SELF 取方法+保 self 同帧（A=B=obj：
    // 方法落 obj、self 落 obj+1、实参自 obj+2），CALL k=1。免 Bound 分配与解包 memmove；
    // 绑定形态 CALL IC 直落形状 1/2。条件：纯属性访问 callee（?. 链走上方 OptAttr 分支）、
    // 纯位置实参、寄存器界内（self 多占一格）
    if (e->a->kind == NK_Attribute && !has_kw && !has_star) {
      Node* at = e->a;
      int obj = exp(fs, at->a);
      if (err.msg.size()) return 0;
      if (obj + 2 + (int)e->kids.size() <= 250) {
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
    }
    int callee = exp(fs, e->a);
    if (err.msg.size()) return 0;
    if (!has_kw && !has_star && callee + 1 + (int)e->kids.size() <= 250) {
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
    // 去首尾空白（2026-11-25，审核报告"高危 24"）：f"{ 1 }" / f"{ {1: 2} }" 的表达式原文带
    // 前导空白，交给新 Lexer 就成了 INDENT——报 invalid f-string expression: unexpected token
    size_t b = src.find_first_not_of(" \t\r\n");
    std::string body = b == std::string::npos ? std::string() : src.substr(b);
    while (!body.empty() && (body.back() == ' ' || body.back() == '\t' || body.back() == '\r' || body.back() == '\n'))
      body.pop_back();
    Lexer lex(vm, body.data(), (uint32_t)body.size(), chunkname);
    std::vector<Token> toks = lex.run();
    if (lex.err.msg.size()) {
      err = {line, "invalid f-string expression: " + lex.err.msg};
      return nullptr;
    }
    // A7 复盘：曾改为 Codegen 成员（每编译单元析构）以修无界增长——但存量 codegen
    // 存在对节点生命的隐式超窗依赖（静态 arena 的旧节点垫底掩盖之；tests/
    // await_regs_bug_repro.pyl 同族），析构后地址复用即值损坏（threads+stress 必现）。
    // 正确性优先：保留 static 形态，增长问题记档已知问题待根治
    static thread_local NodeArena sub_arena;
    Parser ps(vm, std::move(toks), sub_arena, chunkname);
    Node* n = ps.parse_expr();
    if (ps.err.msg.size()) {
      err = {line, "invalid f-string expression: " + ps.err.msg};
      return nullptr;
    }
    if (n) {
      bool has_yield = false;
      scan_yield(n, has_yield);
      if (has_yield) {
        err = {line, "f-string expression part cannot include 'yield'"};
        return nullptr;
      }
    }
    return n;
  }

  int gen_fstr(FnState* fs, Node* e) {
    int dst = fs->reg();
    int start = dst + 1;
    int cnt = 0;
    for (FStrPart& part : e->fparts) {
      if (part.lit && part.lit->len) {
        fs->emit(mk_iABx(OP_LOADK, start + cnt, fs->kstr(part.lit)));
        fs->nregs = start + cnt + 1;  // 占位后推进水位，防表达式求值覆盖
        cnt++;
      }
      if (part.eq.size()) {  // v0.7 自文档：{expr=} → 'expr=' 原文回显 + 值
        fs->emit(mk_iABx(OP_LOADK, start + cnt,
                         fs->kstr(pyl_str_new(vm, part.eq.data(), (uint32_t)part.eq.size(), false))));
        fs->nregs = start + cnt + 1;
        cnt++;
      }
      if (part.expr.size()) {
        Node* sub = parse_subexpr(part.expr, e->line);
        if (!sub) return 0;
        int v = exp(fs, sub);
        if (err.msg.size()) return 0;
        if (part.conv == 'r') {
          int f = fs->reg();
          fs->emit(mk_iABC(OP_TOREPR, f, v, 0));  // 批次5C-C5：超指令免 GETGLOBAL+CALL
          v = f;
          fs->nregs = f + 1;
        } else if (part.conv == 's' || part.conv == 'a' ||
                   (part.conv == 0 && part.spec.empty())) {
          // 无转换且无规格 → str()；'!a'（ascii）v1 等同 str；有规格时直接 format(v, spec)（v 保持原类型）
          // v0.7 自文档默认 repr（CPython 语义：f'{y=}' → "y='hi'"；有 spec 时仍 format）
          if (part.conv == 0 && part.eq.size()) {
            int f = fs->reg();
            fs->emit(mk_iABC(OP_TOREPR, f, v, 0));  // {y=} 自文档：repr
            v = f;
            fs->nregs = f + 1;
          } else {
            int f = fs->reg();
            fs->emit(mk_iABC(OP_TOSTR, f, v, 0));  // str()
            v = f;
            fs->nregs = f + 1;
          }
        }
        if (part.spec.size()) {
          int f = fs->reg();
          fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
          fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
          fs->emit(mk_iABx(OP_LOADK, f + 2, fs->kstr(pyl_str_new(vm, part.spec.data(), (uint32_t)part.spec.size(), false))));
          fs->emit(mk_iABC(OP_CALL, f, 3, 0));
          v = f;
          fs->nregs = f + 1;
        }
        fs->emit(mk_iABC(OP_MOVE, start + cnt, v, 0));
        cnt++;
      }
      if (start + cnt > 250) { *fs->err = {e->line, "f-string too long"}; return 0; }  // A4：含基址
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
  void scan_yield(Node* n, bool& found) {
    if (!n || found) return;
    GenGuard gg(exp_depth, &err, n->line);  // 表达式树按树深递归——护栏见 GenGuard
    if (!gg.ok) return;
    if (n->kind == NK_Def || n->kind == NK_Class || n->kind == NK_Lambda) return;
    if (n->kind == NK_Yield) { found = true; return; }
    scan_yield(n->a, found);
    scan_yield(n->b, found);
    scan_yield(n->c, found);
    scan_yield(n->d, found);
    for (Node* k : n->kids) scan_yield(k, found);
  }

  // 限定名前缀（CPython __qualname__ 同型）：fs 的子项名字前面要接的串。模块层无前缀；函数的
  // 子项 "f.<locals>."；类体的子项 "C."。自 FnState 链现算（finish_proto 自底向上调用，
  // 父 Proto 尚未建成）；thunk（"<dflt>"）等无名件不贡献层级
  static std::string fn_qual_prefix(const FnState* fs) {
    if (!fs || !fs->prev) return std::string();  // 模块层
    std::string own = fn_qual_prefix(fs->prev);
    if (!fs->name) return own;  // 匿名层（类型参数包装、thunk）：不贡献层级
    own += fs->name->data;
    return own + (fs->is_class_body ? "." : ".<locals>.");
  }

  Proto* finish_proto(FnState* fs, const char* name_c, int npos, Node* vararg, Node* kwarg,
                      std::vector<Str*>& param_names, std::vector<Str*>& kwonly_names, int nposonly = 0) {
    // nposonly：param_names 里开头几个是仅位置的（`/` 之前；PEP 570）——关键字实参不按名匹配它们
    // 限定名串在 gc_alloc 之前驻留：半建 Proto 不持未挂根的临时值（模块 Proto 与无名件无限定名）
    Str* qual = nullptr;
    if (fs->name && fs->prev) qual = pyl_str_c(fs->vm, (fn_qual_prefix(fs->prev) + fs->name->data).c_str());
    // 窄字段上界（2026-11-25，审核报告"高危 22"）：原先直接强转截断——子函数 / try 块超过 65535 个
    // 只标记前 65535 个（多出来的不被 GC 标记，OP_CLOSURE 仍会访问 ⇒ UAF）；参数名表 / 仅关键字
    // 参数数 / 位置参数数是 8 位，超过 255 同样回绕。检查必须在 gc_alloc 之前：gc_alloc 不清零，
    // 半建 Proto 留在堆上会被 GC 遍历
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
    p->annot = fs->annot;  // v0.12：注解源码串（GC trav 挂根）
    // 各数组一律"指针到手才写计数"（2026-11-26，审核报告致命 18）：原先先写计数再分配，
    // 失败留下"计数非零、指针为空"的半建 Proto；现在失败的半建对象计数恒 0
    p->code = (Instruction*)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->code.size() + 1) * sizeof(Instruction));
    if (!p->code) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }  // A10
    p->ncode = (uint32_t)fs->code.size();
    memcpy(p->code, fs->code.data(), fs->code.size() * sizeof(Instruction));
    p->lines = (uint32_t*)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->lines.size() + 1) * sizeof(uint32_t));
    if (!p->lines) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }  // A10
    memcpy(p->lines, fs->lines.data(), fs->lines.size() * sizeof(uint32_t));
    // 列号表（诊断；仅源码编译路径存在——.plc 反序列化侧恒 nullptr，运行时须判空）
    if (!fs->cols.empty()) {
      p->cols = (uint16_t*)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->cols.size() + 1) * sizeof(uint16_t));
      if (!p->cols) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }  // 判空批（2026-11-23）：裸分配返 NULL 即空指针写
      memcpy(p->cols, fs->cols.data(), fs->cols.size() * sizeof(uint16_t));
    }
    p->k = (Value*)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->k.size() + 1) * sizeof(Value));
    if (!p->k) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }
    p->nk = (uint32_t)fs->k.size();
    memcpy(p->k, fs->k.data(), fs->k.size() * sizeof(Value));
    p->protos = (Proto**)fs->vm.alloc_fn(fs->vm.alloc_ud, nullptr, 0, (fs->protos.size() + 1) * sizeof(Proto*));
    if (!p->protos) { *fs->err = {fs->cur_line, "out of memory"}; return nullptr; }
    p->nprotos = (uint16_t)fs->protos.size();
    memcpy(p->protos, fs->protos.data(), fs->protos.size() * sizeof(Proto*));
    if (fs->upvals.size() + 1 > 255) { *fs->err = {fs->cur_line, "too many upvalues"}; return nullptr; }  // A8：防 uint8 截断
    // 先拿到 "<env>" 串再分配并填充 upvals，全部字段填齐后再写 p->nupvals：
    // intern_c 触发 gc_alloc 可能 OOM longjmp，若先写 nupvals 会留半建 Proto 的垃圾 Str*（第二轮审核 Reg-3）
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
    // 字节码反推的寄存器上界（Crit-5 / R24）：水位峰值漏抬的 "f + k" 直写与 try 异常槽一并覆盖
    int code_hi = pyl_code_reg_bound(fs->code.data(), (uint32_t)fs->code.size());
    for (const TryGen& tg : fs->tryb)
      if ((int)tg.depth + 1 > code_hi) code_hi = (int)tg.depth + 1;
    if (code_hi > ms) ms = code_hi;
    if (ms < 4) ms = 4;
    // 帧大小上限 250（寄存器是 8 位操作数）：原先超了静默夹到 250——形参多时帧顶越过 maxstack，
    // VM 按被夹小的 frame_top 清窗 / 扩栈，写越帧（2026-11-25，审核报告"致命 20 / 高危 22"）。
    // 显式寄存器申请由 reg() 在 250 处报错；这里兜住"形参数撑大帧"的那一半
    if (ms > 250) { *fs->err = {fs->cur_line, "too many registers (frame too large: too many parameters?)"}; return nullptr; }
    p->maxstack = (uint8_t)ms;
    p->flags = fs->flags;
    return p;
  }

  // 默认值 thunk（v0.11 语义：默认值**每次调用时求值**——通常语言语义，不做
  // CPython 定义期一次求值兼容）：默认表达式编译为闭包，形参 = **更早的位置
  // 形参前缀**（JS/Ruby 同型：默认值可引用先绑定的形参；bind_args 以 base[0..i)
  // 实调），外层变量经捕获读**当前**绑定。不可变默认行为不变；可变默认
  // （b=[]）每调用得新对象（经典可变默认陷阱不复存在）。
  // 旧 .plc 兼容：defaults 元素为裸值（非 T_FUNCTION）时直取
  int gen_dflt_thunk(FnState* fs, Node* body, const std::vector<Str*>& prefix, bool ann_thunk = false) {
    FnState child(fs->vm);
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
    if (child.locals.size() > 250) { *fs->err = {body->line, "too many local variables"}; return 0; }  // A8
    int r = exp(&child, body);
    if (err.msg.size()) return 0;
    child.emit(mk_iABC(OP_RETURN, r, 0, 0));
    std::vector<Str*> no_kwonly;
    Proto* p = finish_proto(&child, "<dflt>", (int)prefix.size(), nullptr, nullptr,
                            const_cast<std::vector<Str*>&>(prefix), no_kwonly);
    if (!p) return 0;  // 判空批（2026-11-23）：finish_proto OOM/too-many 可返 null（err 已置）
    fs->protos.push_back(p);
    int dst = fs->reg();
    fs->emit(mk_iABx(OP_CLOSURE, dst, (int)fs->protos.size() - 1));
    return dst;
  }

  // 不可变常量默认值（2026-11-28 批次5A-A9）：在 def 处求值一次入 defaults，不走 thunk。
  // v0.11 的"默认值每次调用时求值"对不可变常量无可观察差异（每次求值结果相同），而运行时对
  // defaults 里的裸值本就直取（旧 .plc 兼容路径）。省掉：每个 def 一个 thunk 闭包、每次缺参
  // 调用一次完整调用（缺 4 个字面量默认参的调用比全给实参慢 4 倍，CPython 两者无差）。
  // 认：数值/str/bytes 字面量、None/True/False、数值字面量的一元 +/-/~、全由这些组成的元组。
  // 不认：可变字面量（[]/{}/{}/set()——每调用须得新对象）、名字（可引用更早的形参/外层变量，
  // 须读调用期绑定）、调用、f-string、属性——一律仍走 thunk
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

  // ============ 注解模型（PEP 649，typing 轮阶段 5） ============
  // 一条注解 = (名, 源码原文, thunk)：thunk 是无参嵌套函数（同默认值 thunk——捕获定义处的作用域），
  // 取 __annotations__ 时才调用求值。__ann_add__(ann, 名, 源码, thunk, '所属限定名') 把一条注解登记
  // 进所属作用域的 __annotate__(format) 函数（ann 为 None 时新建），返回该函数。返回存放结果的寄存器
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
    }
    if (e->ann) {
      t = gen_ann_add(fs, t, fs->intern_c("return"), e->ann_src, e->ann, owner);
      if (err.msg.size()) return;
    }
    // fn.__annotate__ = t；t.__ann_owner__ = fn（所属对象随 ForwardRef 走：解释器调 __annotate__ 时也会重写）
    fs->kname_op(OP_SETFIELD, t, dst, fs->intern_c("__annotate__"));
    fs->kname_op(OP_SETFIELD, dst, t, fs->intern_c("__ann_owner__"));
    fs->nregs = base;
  }

  // 注解语句（PEP 526 / 649）。模块与类体：值（若有）照常赋值，然后
  //   __annotate__ = __ann_add__(__annotate__, '名', '源码', thunk, '所属限定名')
  //（作用域开头已置 __annotate__ = None；首条被执行的注解语句把它换成函数）。函数体内：裸注解无
  // 运行时效应，带值只赋值
  void gen_ann_stmt(FnState* fs, Node* n) {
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

  // ============ 类型参数（PEP 695，typing 轮阶段 6） ============
  // 类型参数作用域 = 一个匿名包装函数 w（prev = 定义处作用域）：类型参数名是 w 的局部，
  //   T = __type_var__('T', 上界 thunk | None, 默认值 thunk | None)   # 另有 __param_spec__ / __type_var_tuple__
  // 上界 / 默认值是 thunk，取属性时才求值（CPython 同）。带类型参数的 def / class / type 别名都在 w 里
  // 照常编译：类型参数经上值捕获，注解 thunk、默认值 thunk 也落在 w 里。与 CPython 的内部差别：类型参数
  // 对象在定义处就建（CPython 首次用到才建）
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
      if (!tp->star) {  // 上界：TypeVar / ParamSpec 恒占一位（没有则 None）；TypeVarTuple 没有
        if (tp->a) gen_dflt_thunk(&w, tp->a, none);
        else w.emit(mk_iABC(OP_LOADNIL, w.reg(), 0, 0));
        if (err.msg.size()) return false;
        nargs++;
      }
      if (tp->star || tp->b) {  // 默认值：TypeVarTuple 恒占一位（没有则 None）；其余有才传
        if (tp->b) gen_dflt_thunk(&w, tp->b, none);
        else w.emit(mk_iABC(OP_LOADNIL, w.reg(), 0, 0));
        if (err.msg.size()) return false;
        nargs++;
      }
      w.emit(mk_iABC(OP_CALL, f, (int)nargs + 1, 0));
      w.emit(mk_iABC(OP_MOVE, w.find_local(tp->str)->reg, f, 0));  // T = __type_var__(…)
      w.nregs = (int)w.locals.size();
    }
    return true;
  }

  // 在类型参数作用域 w 里：(T, …) = __type_params__(T, …)。返回存放结果的寄存器。
  // wrap_unpack：给 class 的隐式 Generic[…] 下标用——*Ts 项经 __unpack_type_params__ 包成
  // Unpack[Ts]（H-6；__type_params__ / f.__type_params__ 保持裸 Ts）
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

  // 带类型参数的 def / class（def f[T](…) / class C[T]:）：
  //   def <包装>():
  //       T = __type_var__(…) …
  //       def f(…): …                 # 内层照常编译
  //       f.__type_params__ = (T, …)
  //       return f
  // 返回值即函数 / 类对象（装饰器作用在它上面）
  int gen_with_tparams(FnState* fs, Node* e, bool bind_name) {
    FnState w(fs->vm);
    if (!gen_tp_scope(fs, e, w)) return 0;
    int v = e->kind == NK_Def ? gen_def(&w, e, bind_name) : gen_class(&w, e, bind_name);
    if (err.msg.size()) return 0;
    int f = gen_tp_tuple(w, e);
    w.kname_op(OP_SETFIELD, f, v, w.intern_c("__type_params__"));
    return gen_tp_finish(fs, w, v);
  }

  // 类型别名语句 type X[T, …] = 值（PEP 695）：X = __type_alias__('X', 右值 thunk, '限定名', (T, …))。
  // 右值是 thunk——取 __value__ 时才求值；带类型参数时右值 thunk 与类型参数都在包装作用域里。
  // 限定名按定义处作用域算（类体里 "K.Alias"、函数里 "fn.<locals>.L"）——别名对象的 repr 用它（CPython 同）
  // 返回存放别名对象的寄存器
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
    for (int i = 0; i < nparams_total; i++) {
      Node* pa = e->kids[i];
      if (pa->star) vararg = pa;
      else if (pa->dstar) kwarg = pa;
      else if (pa->op == 1) kwonlys.push_back(pa);
      else npos++;
    }
    // A8：参数总量显式判界（原 250-npos 在 npos>250 时右值为负恒通过 → uint8 截断）。
    // 248 = 250 帧上限 − vararg/kwarg/env 余量（.plc 校验同口径）
    if (npos + (vararg ? 1 : 0) + (kwarg ? 1 : 0) + (int)kwonlys.size() > 248) {
      *fs->err = {e->line, "too many parameters"}; return 0;
    }
    FnState child(fs->vm);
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
      child.flags |= PF_GENERATOR;  // async def 恒协程函数（v0.8）：无 await 体也惰性产 coroutine

    std::set<Str*> bound, gdecl, nldecl;
    std::vector<Str*> order;
    for (int i = nparams_total; i < (int)e->kids.size(); i++)
      collect_bound(e->kids[i], bound, gdecl, nldecl, order);

    std::vector<Str*> param_names;
    for (int i = 0; i < nparams_total; i++) {
      Node* pa = e->kids[i];
      if (!pa->star && !pa->dstar && pa->op != 1) {
        child.locals.push_back({pa->str, (uint8_t)child.locals.size(), false});
        param_names.push_back(pa->str);
        bound.erase(pa->str);
      }
    }
    std::vector<Str*> kwonly_names;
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
    child.annot = e->annot;  // v0.12：注解串（lambda 恒 null）
    // global/nonlocal 声明名不得成为局部寄存器（仍为全局/外层捕获）
    for (Str* s : order) {
      if (gdecl.count(s) || nldecl.count(s)) continue;
      child.locals.push_back({s, (uint8_t)child.locals.size(), false});
    }
    child.nregs = (int)child.locals.size();
    if (child.locals.size() > 250) { *fs->err = {e->line, "too many local variables"}; return 0; }  // A8：防 reg uint8 回绕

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
    bool has_yield = false;
    for (int i = nparams_total; i < (int)e->kids.size(); i++) scan_yield(e->kids[i], has_yield);
    if (has_yield) child.flags |= PF_GENERATOR;

    int nposonly = 0;  // `/` 之前的位置形参数（它们排在 param_names 最前）
    for (int i = 0; i < nparams_total; i++)
      if (e->kids[i]->posonly) nposonly++;
    Proto* p = finish_proto(&child, e->kind == NK_Lambda ? "<lambda>" : (e->str ? e->str->data : "<fn>"),
                            npos, vararg, kwarg, param_names, kwonly_names, nposonly);
    if (!p) return 0;  // 判空批（2026-11-23）：同 <dflt> 路径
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
          // v0.11：默认值调用期求值 thunk（前缀 = 更早的位置形参，可被引用）；不可变常量免
          // thunk 就地求值（批次5A-A9，见 is_const_default）
          std::vector<Str*> prefix(param_names.begin(), param_names.begin() + i);
          int r = gen_dflt_value(fs, pa->b, prefix);
          if (err.msg.size()) return 0;
          fs->emit(mk_iABC(OP_LIST_APPEND, dl, r, 0));
        }
      }
      fs->emit(mk_iABC(OP_SETDEF, dst, dl, 0));
      fs->nregs = dl + 1;
    }
    if (!kwonlys.empty()) {  // 仅关键字默认值：list[0]=位掩码(位j=第j个形参有默认)，其后按序为默认值
      // 上限检查先于移位（2026-11-25，审核报告"高危 22"）：原先先 1u << j 再查 > 31，j ≥ 32 是未定义行为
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
        // 掩码超出 17 位 sBx（第 17 个及以后的仅关键字形参带默认值时）：原先直接截断——位 17 起
        // 丢失，后面的形参该有默认值的被判成必填、或反之（2026-11-25，审核报告"高危 22"）。
        // 拆成低 16 位 + 高位部分左移 16 后按位或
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
        // v0.11：kwonly 默认值 thunk（前缀 = 全部位置形参——此时均已绑定）；不可变常量免 thunk
        int r = gen_dflt_value(fs, pa->b, param_names);
        if (err.msg.size()) return 0;
        fs->emit(mk_iABC(OP_LIST_APPEND, dl, r, 0));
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
    if (!e->tparams.empty() && !fs->tp_wrapper) return gen_with_tparams(fs, e, bind_name);  // class C[T]:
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
    child.first_line = e->deco_line ? e->deco_line : e->line;  // class 语句行（类的 __firstlineno__ 取自类体 Proto）
    std::set<Str*> bound, gdecl, nldecl;
    std::vector<Str*> order;
    if (e->c) collect_bound(e->c, bound, gdecl, nldecl, order);
    child.bound = bound;
    child.global_decl = gdecl;
    child.nonlocal_decl = nldecl;
    for (Str* s : order) {
      // global/nonlocal 声明名不得成为局部寄存器（同 gen_def；2026-11-26，中低危清单：类体漏了
      // 这一句——名字留一个永不写入的槽，被下面的字典构造循环塞进类字典成了哨兵键，类体内的
      // nonlocal 赋值也落进这个槽而到不了外层）
      if (gdecl.count(s) || nldecl.count(s)) continue;
      child.locals.push_back({s, (uint8_t)child.locals.size(), false});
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
    if (!body_proto) return 0;  // 判空批（2026-11-23）：NTH=1500 崩溃真身——
    // finish_proto OOM 返 null 未判，body_proto->flags|= 空指针写（存量：旧 code/
    // lines 判空与 too-many-upvalues 路径同样可返 null，潜伏面更大）
    body_proto->flags |= PF_CLASSBODY;

    // 父层：闭包执行 → 字典；组装 __create_class__
    fs->protos.push_back(body_proto);
    int bp = (int)fs->protos.size() - 1;
    int dst = fs->reg();
    fs->emit(mk_iABx(OP_CLOSURE, dst, bp));
    fs->emit(mk_iABC(OP_CALL, dst, 1, 0));  // 执行类体 → dict
    // 基类表与类头关键字参数分开：普通表达式进基类元组；name=value 与 **expr 进关键字字典——
    // CPython 里作为 kwds 传给元类调用，本 VM 经 __create_class__ 第 5 参接收、转交 __init_subclass__
    std::vector<Node*> pos;
    size_t nkw = 0;
    for (Node* k : e->kids) {
      if (k->kwarg || k->dstar) nkw++;
      else pos.push_back(k);
    }
    // 泛型类（PEP 695）隐式继承 typing.Generic[T…]（_GenericAlias），排在显式基类之后（CPython 同：
    // class C[T] → __bases__=(Generic,)、__orig_bases__=(Generic[T],)）。基类表里放参数化别名——create_class
    // 的 __mro_entries__ 钩子把它展开回 Generic、原始参数化形态落 __orig_bases__，__init_subclass__ 据此
    // 收集 __parameters__（放裸 Generic 则无 __orig_bases__，走错分支）。别名先算进"紧接显式基类之后"的槽。
    bool has_gb = !e->tparams.empty();
    size_t nbases = pos.size() + (has_gb ? 1 : 0);
    // bases tuple：值放 dst+2..，NEWTUPLE 结果在 dst+1
    if (dst + 2 + (int)nbases + (nkw ? 6 : 0) > 250) { *fs->err = {e->line, "too many bases"}; return 0; }  // A4：含基址
    for (size_t i = 0; i < pos.size(); i++) {
      exp_to(fs, pos[i], dst + 2 + (int)i);
      if (err.msg.size()) return 0;
      fs->nregs = dst + 3 + (int)i;
    }
    if (has_gb) {  // 隐式基类占 dst+2+pos.size()（显式基类之后的首个槽；直接指定，不靠 reg()——
      int gbreg = dst + 2 + (int)pos.size();               //   基类区从 dst+2 起，reg() 在 0 显式基类时只到 dst+1）
      fs->nregs = gbreg + 1;
      fs->emit(mk_iABx(OP_GETGLOBAL, gbreg, fs->kstr(fs->intern_c("__generic_base__"))));
      fs->emit(mk_iABC(OP_CALL, gbreg, 1, 0));             // gbreg = typing.Generic
      bool any_star = false;                               // *Ts 项：Generic[Unpack[Ts]]（H-6）
      for (Node* tp : e->tparams) any_star = any_star || tp->star;
      int tp = gen_tp_tuple(*fs, e, any_star);             // tp = (T, …)（寄存器在 gbreg 之上）
      fs->emit(mk_iABC(OP_GETTABLE, gbreg, gbreg, tp));    // gbreg = Generic[T…]
      fs->nregs = gbreg + 1;  // L-2：tp 消费完回退水位——不回退则无关键字实参的泛型类
                              // 在 ~118 个类型参数时即触发 too many registers（上限 250）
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
    // call __create_class__(name, bases, dict, qualname, kwds)——第 4 参是类的限定名（编译期按 FnState
    // 链算出：模块层 "C"、嵌套类 "Outer.Inner"、函数内 "f.<locals>.C"；落类对象的 __qualname__ 槽位）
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
  // 批次5C-C4：内联兜底判定——本层作用域（元素 + 各 for/if 子句 + 可达嵌套推导式）含
  // yield/await（NK_Yield）、海象、Lambda/Def/Class 或内嵌生成器表达式 → 闭包旧路径。
  // 🔴只要子树存在可能捕获本层循环目标并逃逸出本循环的闭包（如生成器表达式、[[lambda: x ...]]），
  // 外层必须同步回退闭包路径，否则内联局部槽在循环结束或复用后无帧可关，开上值读到陈旧/污染槽位。
  static bool compr_node_fallback(Node* n, int depth = 0) {
    if (!n) return false;
    if (depth > 64) return true;
    switch (n->kind) {
      case NK_Yield: case NK_Walrus: case NK_Lambda: case NK_Def: case NK_Class:
        return true;
      case NK_Comp:
        if (n->star) return true;  // 内嵌生成器表达式创建逃逸协程闭包
        break;                     // list/set/dict 嵌套推导式继续递归，防其内含 lambda/生成器
      default: break;
    }
    if (compr_node_fallback(n->a, depth + 1) || compr_node_fallback(n->b, depth + 1) ||
        compr_node_fallback(n->c, depth + 1) || compr_node_fallback(n->d, depth + 1))
      return true;
    for (Node* k : n->kids)
      if (compr_node_fallback(k, depth + 1)) return true;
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
  bool compr_scope_fallback(Node* e) {
    if (e->kids.empty() || e->kids[0]->kind != NK_CompFor) return true;
    if (compr_node_fallback(e->a)) return true;
    for (Node* cl : e->kids)
      if (compr_node_fallback(cl)) return true;
    // 前向引用检查（[y for x in [1,2] for y in y] 等）：若后续子句使用了尚未绑定的更晚
    // 目标名，则内联无法区分外层同名遮蔽与自身未绑定状态，回退闭包路径以保持 NameError
    std::set<Str*> all_targets;
    std::vector<Str*> tmp_ord;
    for (Node* cl : e->kids) {
      if (cl->kind == NK_CompFor) {
        if (!compr_pure_name_target(cl->a)) return true;
        bind_name_into(cl->a, all_targets, tmp_ord);
      }
    }
    std::set<Str*> bound_so_far;
    for (size_t ci = 0; ci < e->kids.size(); ci++) {
      Node* cl = e->kids[ci];
      if (cl->kind == NK_CompFor) {
        if (ci > 0) {
          std::set<Str*> unbound;
          for (Str* s : all_targets)
            if (!bound_so_far.count(s)) unbound.insert(s);
          if (!unbound.empty() && expr_uses_any_of(cl->b, unbound)) return true;
        }
        tmp_ord.clear();
        bind_name_into(cl->a, bound_so_far, tmp_ord);
      } else if (cl->kind == NK_CompIf) {
        std::set<Str*> unbound;
        for (Str* s : all_targets)
          if (!bound_so_far.count(s)) unbound.insert(s);
        if (!unbound.empty() && expr_uses_any_of(cl->a, unbound)) return true;
      }
    }
    return false;
  }

  // 批次5C-C4（PEP 709 型）：list/set/dict 推导式内联进父函数——免子 FnState+CLOSURE+CALL，
  // 外层名字从上值捕获变直读父局部。先在外围作用域求值最外层可迭代对象，再分配新临时局部槽
  // 压入 fs->locals 末尾实现词法遮蔽（不原位覆写外层同名局部变量，避免闭包与异常展开破坏）。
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
    size_t locals_base = fs->locals.size();
    int first_target_reg = fs->nregs;
    std::set<Str*> b1;
    std::vector<Str*> o1;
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
    fs->locals.resize(locals_base);
    for (Str* s : ungdecl) fs->global_decl.insert(s);
    if (err.msg.size()) return 0;
    fs->nregs = acc + 1;
    return acc;
  }

  int gen_compr(FnState* fs, Node* e) {
    bool is_gen = e->star;
    bool is_dict = e->paren_tuple;
    // 批次5C-C4：list/set/dict 推导式优先内联（生成器表达式保持闭包——须独立帧；深度 ≥3 回落）
    if (!is_gen && !fs->is_class_body && fs->compr_depth < 2 && !compr_scope_fallback(e))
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
    for (Node* cl : e->kids)
      if (cl->kind == NK_CompFor) collect_targets(cl->a, targets);
    std::set<Str*> seen_t;
    for (Node* t : targets) {
      std::set<Str*> b1;
      std::vector<Str*> o1;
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
    if (is_dict) child.emit(mk_iABC(OP_NEWDICT, acc, 0, 0));
    else if (e->setlike) child.emit(mk_iABC(OP_NEWSET, acc, 0, 0));
    else child.emit(mk_iABC(OP_NEWLIST, acc, 0, 0));
    int src0 = child.reg();
    child.nregs = src0 + 3;
    int val0 = child.reg();
    child.emit(mk_iABC(OP_MOVE, src0, 0, 0));
    compr_loops(&child, e, 0, acc, src0, val0);
    if (err.msg.size()) return 0;
    child.emit(mk_iABC(OP_RETURN, acc, 0, 0));
    if (is_gen) child.flags |= PF_GENERATOR;
    std::vector<Str*> comp_params = {p0};
    std::vector<Str*> no_kwonly;
    Proto* p = finish_proto(&child, nm, 1, nullptr, nullptr, comp_params, no_kwonly);
    if (!p) return 0;  // 判空批（2026-11-23）：同 <dflt> 路径
    fs->protos.push_back(p);
    fs->emit(mk_iABx(OP_CLOSURE, dst, (int)fs->protos.size() - 1));
    if (fs->nregs < dst + 2) fs->nregs = dst + 2;
    fs->emit(mk_iABC(OP_CALL, dst, 2, 0));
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
        fs->emit(mk_iABC(OP_YIELD, r, 0, 0));
        fs->emit(mk_iABC(OP_RESUMEVAL, r, 0, 0));
        fs->flags |= PF_GENERATOR;
      } else if (e->paren_tuple) {  // dict comp
        Node* pr = e->a;
        // 键、值求到水位临时寄存器（2026-11-25，审核报告"高危 18"）：原先直接写 acc+1 / acc+2
        // ——那正是第 1、2 个循环变量的寄存器，键先落进去，值表达式读到的就是键
        //（{k * 10: k for k in [1, 2]} 得 {10: 10, 20: 20}，应为 {10: 1, 20: 2}）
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
      int src, val;
      if (use_pre) {
        src = pre_src;
        val = pre_val;
      } else {
        src = exp(fs, cl->b);
        if (err.msg.size()) return;
        // 批次5C-C3：源槽即状态块首槽（同 NK_For——FORPREP 原地改写，exp 恒产临时槽）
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
    Res r = resolve(fs, e->str);
    switch (r.k) {
      case Res::LOCAL: fs->emit(mk_iABC(OP_MOVE, r.idx, val_reg, 0)); break;
      case Res::UPVAL: fs->emit(mk_iABC(OP_SETUPVAL, val_reg, r.idx + 1, 0)); break;
      case Res::GLOBAL: fs->emit(mk_iABx(OP_SETGLOBAL, val_reg, fs->kstr(e->str))); break;
    }
  }

  void store_target(FnState* fs, Node* t, int val_reg) {
    if (!t) return;
    switch (t->kind) {
      case NK_Name:
        if (t->star) {  // 单独 *a = x：非法（须在元组/列表目标内）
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
        int star_i = -1;
        for (size_t i = 0; i < t->kids.size(); i++)
          if (t->kids[i]->star) {
            if (star_i >= 0) { *fs->err = {t->line, "multiple starred assignment targets"}; return; }
            star_i = (int)i;
          }
        if (star_i < 0) {
          // 常规：__unpack(val, n) → tuple，逐个存
          int f = fs->reg();
          fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__unpack"))));
          fs->emit(mk_iABC(OP_MOVE, f + 1, val_reg, 0));
          fs->emit(mk_iAsBx(OP_LOADI, f + 2, (int32_t)t->kids.size()));
          fs->emit(mk_iABC(OP_CALL, f, 3, 0));
          int tmp = fs->reg();
          for (size_t i = 0; i < t->kids.size(); i++) {
            fs->emit(mk_iAsBx(OP_LOADI, f + 2, (int32_t)i));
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
        fs->emit(mk_iAsBx(OP_LOADI, f + 2, (int32_t)nbefore));
        fs->emit(mk_iAsBx(OP_LOADI, f + 3, (int32_t)nafter));
        fs->emit(mk_iABC(OP_CALL, f, 4, 0));
        int tmp = fs->reg();
        int idx = fs->reg();
        auto part_get = [&](int part) {
          fs->emit(mk_iAsBx(OP_LOADI, idx, part));
          fs->emit(mk_iABC(OP_GETTABLE, tmp, f, idx));
        };
        for (int i = 0; i < nbefore; i++) {  // 前缀元组逐个存
          fs->emit(mk_iAsBx(OP_LOADI, idx, 0));
          fs->emit(mk_iABC(OP_GETTABLE, tmp, f, idx));
          fs->emit(mk_iAsBx(OP_LOADI, idx, i));
          fs->emit(mk_iABC(OP_GETTABLE, tmp, tmp, idx));
          store_target(fs, t->kids[i], tmp);
          if (err.msg.size()) return;
        }
        part_get(1);  // 中段列表 → 星号目标（必为 Name；直接 store_name 绕过单星守卫）
        store_name(fs, t->kids[star_i], tmp);
        for (int j = 0; j < nafter; j++) {  // 后缀元组
          fs->emit(mk_iAsBx(OP_LOADI, idx, 2));
          fs->emit(mk_iABC(OP_GETTABLE, tmp, f, idx));
          fs->emit(mk_iAsBx(OP_LOADI, idx, j));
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
  // 发射一层收尾（finally 体 / 管理器 exit）。body 发射期间把链截到第 idx 层之外（2026-11-25）：
  // finally 体内再出现 return / break 时，内联链只含更外层的层——否则会把本层再内联一遍，
  // finally 里写 return 就递归到深度 16 的护栏，报 "finally blocks nested too deeply"
  void emit_finally_layer(FnState* fs, size_t idx) {
    FinallyCtx fc = fs->finallies[idx];
    std::vector<FinallyCtx> tail(fs->finallies.begin() + idx, fs->finallies.end());
    fs->finallies.resize(idx);
    if (fc.body) {
      for (Node* s : fc.body->kids) {
        stmt(fs, s);
        if (err.msg.size()) break;
      }
    } else {
      // mgr.__exit__(None, None, None)：GETFIELD 已绑定 self，三 None 参数；
      // async with → __aexit__ + await（break/continue/return 内联链同样 await 化）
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
  }

  // 跳转路径（return / break / continue）内联收尾链：从下标 from 到链尾，由内向外
  //（2026-11-25 改倒序——原正序把外层 finally / exit 发在内层之前，两层 with 里 return 得
  // "exit 1, exit 2"，CPython 是 "exit 2, exit 1"）。return 传 from=0（退出所有层）；
  // break / continue 传 loop_finally_from()（只退本循环内的层，循环外的层留到正常路径）
  void emit_finally_chain(FnState* fs, size_t from = 0) {
    if (from >= fs->finallies.size()) return;
    size_t n = fs->finallies.size();
    for (size_t i = n; i-- > from;) {
      emit_finally_layer(fs, i);
      if (err.msg.size()) return;
    }
  }
  // 当前最内层循环开始以来压入的层 = 链尾连续一段（loop_depth 等于当前循环深度）
  static size_t loop_finally_from(FnState* fs) {
    size_t i = fs->finallies.size();
    while (i > 0 && fs->finallies[i - 1].loop_depth == (int)fs->loops.size()) i--;
    return i;
  }

  // 正常路径/本层收尾：只发射链尾本项（v0.12 修存量双发——原全链发射把外层
  // with 的 exit(None)/外层 finally 提前裹挟调用：内层轮末即调外层 exit，外层
  // 自身收尾再调一次 = 双发且时序错乱（CPython 应 enter..enter,fin,exit 分层
  // 各一次）。跳转路径（return/break/continue 经 emit_finally_chain）不受影响
  void emit_finally_last(FnState* fs) {
    if (fs->finallies.empty()) return;
    emit_finally_layer(fs, fs->finallies.size() - 1);
  }

  // gen_yf_seq(fs, dst, src, iter_helper)：yield from / await 共用委托序列
  //（v0.12 偏差详解 #3 重写形态；两入口仅归一助手名不同：__yf_iter / __await_iter）。
  // it = 助手(src)（生成器/带 send 对象原样，普通 iterable 壳归一）；
  // 循环 r = it.send(v) + __co_alive 三态：活 → v = (yield r)（send 透传：外层
  // send 值经 v 转投子生成器）；死 → 表达式值 = r（return 值捕获）。
  // TryBlock handler：外层 throw/close 注入时子生成器仍活 → it.throw(exc)
  // 转投（嵌套委托链逐层透传）；已死 → RERAISE。dst/src 已由调用方分配就位。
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
    // ---- 注入异常 handler ----（临时槽用 v/r/a——均低于 depth，不得触碰异常槽）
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
  // v0.12 抽参：async with（__aenter__/__aexit__ 后 await）与 async for
  //（__anext__ 后 await）复用同一序列——注入异常透传 TryBlock 语义一致。
  int gen_await_to(FnState* fs, int dst, int src) {
    fs->flags |= PF_GENERATOR;   // async 语句出现即生成器化（await 宽松口径同）
    return gen_yf_seq(fs, dst, src, "__await_iter");
  }

  // ============ 语句 ============
  void stmt(FnState* fs, Node* n) {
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
        int c = exp(fs, n->a);
        if (err.msg.size()) return;
        uint32_t jf = fs->emit(mk_iAsBx(OP_JMPF, c, 0));
        for (Node* s : n->kids) {
          stmt(fs, s);
          if (err.msg.size()) return;
          fs->nregs = base_nregs;
        }
        uint32_t jend = fs->emit(mk_iJ(OP_JMP, 0));
        fs->set_sbx(jf, OP_JMPF, c, (int32_t)(fs->here() - jf - 1));
        if (n->c) {
          if (n->c->kind == NK_Block) {
            for (Node* s : n->c->kids) {
              stmt(fs, s);
              if (err.msg.size()) return;
              fs->nregs = base_nregs;
            }
          } else {
            stmt(fs, n->c);  // elif 链
            if (err.msg.size()) return;
          }
        }
        fs->code[jend] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jend - 1));
        fs->nregs = base_nregs;
        return;
      }
      case NK_While: {
        uint32_t head = fs->here();
        int c;
        uint32_t jexit;
        int fused_reg = -1;
        if (try_fused_cmp_jmp(fs, n->a, &jexit, &fused_reg)) {  // 批次5C-C1：比较喂跳转融合
          if (err.msg.size()) return;
          c = fused_reg;  // 占位 JMPF 的被测寄存器 = 慢路径 dst（不成立时执行且恒 FALSE）  // 占位；回填仍走 set_sbx(jexit, OP_JMPF, …)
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
          for (Node* s : n->c->kids) {
            stmt(fs, s);
            if (err.msg.size()) return;
            fs->nregs = base_nregs;
          }
        }
        patch_breaks(fs);
        fs->loops.pop_back();
        fs->nregs = base_nregs;
        return;
      }
      case NK_For: {
        if (n->async_stmt) {  // async for（v0.12）：__aiter__/__anext__ + await 脱糖
          // it = obj.__aiter__()（同步调用，3.10 语义）；head: val = await it.__anext__()
          // StopAsyncIteration → 耗尽出口（外层 tryb handler 经 __exc_match__ 判型，
          // 其余异常 RERAISE 上抛）；await 内层透传 handler 的 RERAISE 由本层接管。
          // adep 水位 = max(val+1, locals)：body 局部经预扫描已在 locals；head 序列
          // await 内部寄存器在抛点（send 抛出时）已死——同 for 水位纪律
          int src = exp(fs, n->b);
          if (err.msg.size()) return;
          int it = fs->reg();
          fs->kname_op(OP_GETFIELD, it, src, fs->intern_c("__aiter__"));
          fs->emit(mk_iABC(OP_CALL, it, 1, 0));
          int val = fs->reg();
          uint8_t adep = (uint8_t)(val + 1 > (int)fs->locals.size() ? val + 1
                                                                    : fs->locals.size());
          uint32_t head = fs->here();
          // 循环自己的 TryBlock 在编译循环体**之前**压栈（2026-11-25，审核报告"致命 21"）：
          // unwind_find 逆序扫 tryb（下标大者优先）。原先等循环体编完才压——体内的 try / with /
          // await 的 TryBlock 下标更小，循环的 handler 抢先截获，不是 StopAsyncIteration 就
          // RERAISE 逃出循环：体内 try/except 永远接不到、嵌套 async for 只跑一轮。
          // 与 gen_try / with_item 同一写法：先压占位，编完 handler 再回填 end / handler / hend
          fs->tryb.push_back({head, 0, 0, adep});
          size_t tb_idx = fs->tryb.size() - 1;
          int f = fs->reg();
          fs->kname_op(OP_GETFIELD, f, it, fs->intern_c("__anext__"));
          fs->emit(mk_iABC(OP_CALL, f, 1, 0));
          int ad = fs->reg();
          f = gen_await_to(fs, ad, f);
          uint32_t end = fs->here();  // TryBlock 仅覆盖 await it.__anext__()，不覆盖循环体（High-7）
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
            for (Node* s : n->c->kids) {
              stmt(fs, s);
              if (err.msg.size()) return;
              fs->nregs = adep + 1;
            }
          }
          patch_breaks(fs);
          fs->loops.pop_back();
          fs->nregs = base_nregs;
          return;
        }
        int src = exp(fs, n->b);
        if (err.msg.size()) return;
        // 批次5C-C3：源槽即状态块首槽（FORPREP 原地改写 R[src..src+2]=cur/stop/step 或
        // R[src]=Iter；exp 恒产临时槽，无局部被覆写风险）——预留两状态槽后取循环变量槽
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
          for (Node* s : n->c->kids) {
            stmt(fs, s);
            if (err.msg.size()) return;
            fs->nregs = val + 1;
          }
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
        // v0.12 TCO 尾位识别：return 的最外层表达式是单次直呼调用（NK_Call）且
        // 不在 try/finally/with 保护内（tailcall 切 proto 后旧 tryb/finally 语义会
        // 漂移——保守降级为普通 CALL+RETURN，语义零偏差）。识别法：表达式生成后
        // 末指令 op==OP_CALL 且 A==返回寄存器 → 原位改写 OP_TAILCALL（其后的
        // RETURN 作 native/生成器分支的收尾，函数路径永不执行）
        bool tail_cand = n->a && n->a->kind == NK_Call && fs->finallies.empty() &&
                         fs->try_depth == 0;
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
        // 只内联本循环内的层（2026-11-25，审核报告"高危 21"）：原全链内联把循环外面的
        // with / finally 也提前执行了，而落点仍在循环之后——外层 exit 跑了两遍、循环后语句被跳过
        emit_finally_chain(fs, loop_finally_from(fs));
        if (err.msg.size()) return;
        fs->loops.back().break_pcs.push_back(fs->emit(mk_iJ(OP_JMP, 0)));
        return;
      }
      case NK_Continue: {
        if (fs->loops.empty()) { *fs->err = {n->line, "'continue' outside loop"}; return; }
        emit_finally_chain(fs, loop_finally_from(fs));  // 同 break：只退本循环内的层
        if (err.msg.size()) return;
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
          fs->nregs = f + 1;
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
        // v0.7 相对 from . import x[, y]（n->str 全为点）：逐名 __import_rel__(dots, name)
        //（先试子模块导入，回落包属性）；from .mod import x 走下方单导入 + GETFIELD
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
            fs->nregs = f + 1;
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
          fs->kname_op(OP_GETFIELD, f, mod, nm);
          Node tgt{};
          tgt.kind = NK_Name;
          tgt.str = asname ? asname : nm;
          tgt.line = n->line;
          store_name(fs, &tgt, f);
          fs->nregs = f + 1;
        }
        fs->nregs = base_nregs;
        return;
      }
      case NK_Raise: {
        if (!n->a) {
          if (fs->exc_regs.empty()) { *fs->err = {n->line, "'raise' outside except block"}; return; }
          fs->emit(mk_iABC(OP_RERAISE, fs->exc_regs.back(), 0, 0));
          return;
        }
        int r = exp(fs, n->a);
        if (err.msg.size()) return;
        if (n->b) {  // raise A from B（v0.13 真语义）：k=1 → b=cause 寄存器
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
          Res r = resolve(fs, n->a->str);
          if (r.k == Res::LOCAL) fs->emit(mk_iABC(OP_LOADNIL, r.idx, 0, 0));
          else if (r.k == Res::GLOBAL) {
            // 真删除：__delglobal__(name) 经调用帧 env 删除模块绑定（原先误发 SETGLOBAL 写垃圾值）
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

  // break 落点 = 循环结束处（else 子句之后）。循环外面的 with / finally 不在 break 处内联
  //（2026-11-25 起只内联本循环内的层），落点之后顺着正常路径走到它们各自的收尾——
  // 所以恒可直接回填。原先"循环外有 finally 层就推迟到该层弹栈时回填"的机制随之退役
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
      // 批次5C-C2：RHS 为 int 字面量（±65535）且 op ∈ {+,-,*} → 原位立即数变体
      //（IADDI/ISUBI/IMULI——k 位在 iAsBx 中与 Bx 重叠不可用，独立操作码承载
      // "__iXxx__ 优先"语义）；其余形态走原 LOADK+算术 k=1 两发
      if ((n->op == P_PLUS || n->op == P_MINUS || n->op == P_STAR) &&
          n->b && n->b->kind == NK_Num && n->b->op == 0 &&
          n->b->ival >= -65535 && n->b->ival <= 65535) {
        Op io = n->op == P_PLUS ? OP_IADDI : n->op == P_MINUS ? OP_ISUBI : OP_IMULI;
        fs->emit(mk_iAsBx(io, cur, (int32_t)n->b->ival));
      } else {
        int rhs = exp(fs, n->b);
        if (err.msg.size()) return;
        fs->emit(mk_iABCk(pop_to_op(n->op), cur, cur, rhs));  // k=1：原位（v0.12 #2）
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
      // 批次5C-C2：RHS 为 int 字面量（±65535）且 op ∈ {+,-,*} → 原位立即数变体
      //（IADDI/ISUBI/IMULI——k 位在 iAsBx 中与 Bx 重叠不可用，独立操作码承载
      // "__iXxx__ 优先"语义）；其余形态走原 LOADK+算术 k=1 两发
      if ((n->op == P_PLUS || n->op == P_MINUS || n->op == P_STAR) &&
          n->b && n->b->kind == NK_Num && n->b->op == 0 &&
          n->b->ival >= -65535 && n->b->ival <= 65535) {
        Op io = n->op == P_PLUS ? OP_IADDI : n->op == P_MINUS ? OP_ISUBI : OP_IMULI;
        fs->emit(mk_iAsBx(io, cur, (int32_t)n->b->ival));
      } else {
        int rhs = exp(fs, n->b);
        if (err.msg.size()) return;
        fs->emit(mk_iABCk(pop_to_op(n->op), cur, cur, rhs));  // k=1：原位（v0.12 #2）
      }
      fs->kname_op(OP_SETFIELD, cur, obj, t->str);
      fs->nregs = obj + 1;
      return;
    }
    if (t->kind == NK_Subscript) {
      int obj = exp(fs, t->a);
      if (err.msg.size()) return;
      int key = exp(fs, t->b);
      if (err.msg.size()) return;
      int cur = fs->reg();
      fs->emit(mk_iABC(OP_GETTABLE, cur, obj, key));
      // 批次5C-C2：RHS 为 int 字面量（±65535）且 op ∈ {+,-,*} → 原位立即数变体
      //（IADDI/ISUBI/IMULI——k 位在 iAsBx 中与 Bx 重叠不可用，独立操作码承载
      // "__iXxx__ 优先"语义）；其余形态走原 LOADK+算术 k=1 两发
      if ((n->op == P_PLUS || n->op == P_MINUS || n->op == P_STAR) &&
          n->b && n->b->kind == NK_Num && n->b->op == 0 &&
          n->b->ival >= -65535 && n->b->ival <= 65535) {
        Op io = n->op == P_PLUS ? OP_IADDI : n->op == P_MINUS ? OP_ISUBI : OP_IMULI;
        fs->emit(mk_iAsBx(io, cur, (int32_t)n->b->ival));
      } else {
        int rhs = exp(fs, n->b);
        if (err.msg.size()) return;
        fs->emit(mk_iABCk(pop_to_op(n->op), cur, cur, rhs));  // k=1：原位（v0.12 #2）
      }
      fs->emit(mk_iABC(OP_SETTABLE, obj, key, cur));
      fs->nregs = obj + 1;
      return;
    }
    *fs->err = {n->line, "invalid augmented assignment target"};
  }

  // ============ 模式匹配（v0.4）============
  // 主体求值一次存寄存器 vreg（整个 match 存活：nregs 恒 ≥ vreg+1，case 体后
  // 不复位到 vreg 以下）。模式失败 → 跳到下一 case（fails 列表收集 JMPF/JMPT
  // 占位，case 结束统一回填）。绑定走 store_name（match 不引入新作用域；
  // 部分匹配后守卫失败，已绑定名保留——CPython 同型泄漏语义）。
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
        fs->emit(mk_iAsBx(OP_LOADI, f + 2, nmin));
        fs->emit(mk_iAsBx(OP_LOADI, f + 3, nmax));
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
              fs->emit(mk_iAsBx(OP_LOADI, g + 2, pos));
              fs->emit(mk_iAsBx(OP_LOADI, g + 3, nafter));
              fs->emit(mk_iABC(OP_CALL, g, 4, 0));
              store_name(fs, el, g);
              fs->nregs = g + 1;
            }
            continue;  // 星号自身必匹配（长度检查已过）
          }
          fs->emit(mk_iAsBx(OP_LOADI, idx, pos));
          fs->emit(mk_iABC(OP_GETTABLE, idx, f, idx));
          gen_pattern(fs, el, idx, fails);
          if (err.msg.size()) return;
          pos++;
          fs->nregs = idx + 1;
        }
        fs->nregs = vreg + 1;
        return;
      }
      case NK_PatMap: {  // __match_map(v) → dict|None；逐键存在性 + 值递归（部分匹配）；
        // **rest：__match_rest(d, 排除键列表) → 剩余子 dict 绑定（v0.7）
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
        for (size_t i = 0; i < pat->kids.size(); i++) {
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
          fs->nregs = v + 1;
        }
        if (has_rest) {  // rest = __match_rest(源 dict, 排除键)
          Node* rest = pat->b;  // NK_Name（dstar 标记；_ 不绑定）
          bool wildcard = rest->str->len == 1 && rest->str->data[0] == '_';
          if (!wildcard) {
            int g = fs->reg();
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
        // v0.7 位置实参：前 ival 个属性名 = __match_posattr(cls, __match_args__, i)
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
        for (size_t i = 0; i < total; i++) {
          int a, g = -1;
          if (i < (size_t)npos) {  // 属性名经 __match_posattr（越界 TypeError，CPython 形态）
            g = fs->reg();       // 先占名值槽，再开 __match_attr 帧防重叠
            fs->emit(mk_iABx(OP_GETGLOBAL, g, fs->kstr(fs->intern_c("__match_posattr"))));
            fs->emit(mk_iABC(OP_MOVE, g + 1, cls, 0));
            fs->emit(mk_iABC(OP_MOVE, g + 2, ma, 0));
            fs->emit(mk_iAsBx(OP_LOADI, g + 3, (int32_t)i));
            fs->emit(mk_iAsBx(OP_LOADI, g + 4, (int32_t)npos));
            fs->emit(mk_iABC(OP_CALL, g, 5, 0));
          }
          a = fs->reg();
          fs->emit(mk_iABx(OP_GETGLOBAL, a, fs->kstr(fs->intern_c("__match_attr"))));
          fs->emit(mk_iABC(OP_MOVE, a + 1, vreg, 0));
          if (g >= 0) fs->emit(mk_iABC(OP_MOVE, a + 2, g, 0));
          else fs->emit(mk_iABx(OP_LOADK, a + 2, fs->kstr(pat->names[i - npos])));
          fs->emit(mk_iABC(OP_CALL, a, 3, 0));
          int s = fs->reg();
          fs->emit(mk_iABx(OP_LOADK, s, fs->kstr(fs->intern_c("@__match_missing__"))));
          int r = fs->reg();
          fs->emit(mk_iABC(OP_ISID, r, a, s));
          fails->push_back(fs->emit(mk_iAsBx(OP_JMPT, r, 0)));
          gen_pattern(fs, pat->kids[i], a, fails);
          if (err.msg.size()) return;
          fs->nregs = r + 1;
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
    for (size_t ci = 0; ci < n->kids.size(); ci++) {
      Node* cs = n->kids[ci];
      std::vector<uint32_t> fails;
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
    // 异常槽水位 = 当前活跃寄存器峰值（fix v0.11 红灯：try 在 for 体内时
    // locals.size() 会撞迭代器临时槽——it/val 住在 [locals, nregs) 区间，unwind
    // 清空 R[depth..maxstack) 后写入异常实例，曾直接覆盖 for 迭代器 → 下轮
    // FORNEXT "'<异常类>' object is not an iterator"（tests/for_exc_repro.pyl）。
    // max(nregs, locals) 保证清槽区只含死值
    uint8_t depth = (uint8_t)(fs->nregs > (int)fs->locals.size() ? fs->nregs
                                                                 : fs->locals.size());
    bool has_finally = n->b != nullptr;
    if (has_finally) {
      fs->finallies.push_back({n->b, -1, false, (int)fs->loops.size()});  // 先压栈：try 体/子句编译期内联可见
    }
    fs->try_depth++;  // v0.12 TCO：except-only try 也排除尾调用（finally 已由 finallies 覆盖）
    fs->tryb.push_back({fs->here(), 0, 0, depth});
    size_t tb_idx = fs->tryb.size() - 1;
    for (Node* s : n->kids) {
      stmt(fs, s);
      if (err.msg.size()) return;
    }
    fs->tryb[tb_idx].end = fs->here();
    uint32_t j_after = fs->emit(mk_iJ(OP_JMP, 0));
    uint32_t handler = fs->here();
    fs->tryb[tb_idx].handler = handler;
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
      if (has_finally) {
        emit_finally_last(fs);   // v0.12：只发本 try 的 finally（外层项不被裹挟）
        if (err.msg.size()) return;
        fs->nregs = depth + 1;
      }
      clause_exits.push_back(fs->emit(mk_iJ(OP_JMP, 0)));
      if (j_body != 0xFFFFFFFF)  // v0.12 修 except 匹配失效：原 JMPT 补丁目标=体首
        //（顺次执行点），TRUE 跳 +0、FALSE 亦落入体内——任何子句恒"匹配"（首个
        // 子句吞全部异常，__exc_match__ 形同虚设）。改 JMPF：不匹配跳过本子句体
        // 至下一子句测试 / finally 链 / RERAISE
        fs->set_sbx(j_body, OP_JMPF, (uint8_t)j_reg,
                                    (int32_t)(fs->here() - j_body - 1));
    }
    // 无匹配：finally 后重抛（try/finally 无 except 时同样必须重抛）
    if (has_finally) {
      emit_finally_last(fs);     // v0.12：只发本 try 的 finally；外层 with 的异常
                                 // exit 由外层自身 handler 分层负责（CPython 同构）
      if (err.msg.size()) return;
      fs->nregs = depth + 1;
    }
    fs->emit(mk_iABC(OP_RERAISE, depth, 0, 0));
    fs->exc_regs.pop_back();
    fs->tryb[tb_idx].hend = fs->here();  // handler 区间终点（RERAISE 后合并点；else/正常路径在区间外）
    // 正常路径
    fs->code[j_after] = mk_iJ(OP_JMP, (int32_t)(fs->here() - j_after - 1));
    if (n->c) {  // try-else
      for (Node* s : n->c->kids) {
        stmt(fs, s);
        if (err.msg.size()) return;
      }
    }
    if (has_finally) {
      emit_finally_last(fs);    // v0.12：正常路径只发本 try 的 finally 副本
      if (err.msg.size()) return;
      fs->finallies.pop_back();
    }
    fs->try_depth--;  // v0.12 TCO：try 语句生成完毕（finally 有无都减）
    for (uint32_t ce : clause_exits)
      fs->code[ce] = mk_iJ(OP_JMP, (int32_t)(fs->here() - ce - 1));
  }

  // with A, B: body ≡ with A: with B: body（CPython 语义）——逐管理器递归嵌套：
  // ① 后续 __enter__ 失败时已入管理器以异常调用 __exit__；
  // ② 内层管理器抑制异常后，外层以 exit(None) 收尾（非透传异常）。
  void gen_with(FnState* fs, Node* n) {
    with_item(fs, n, 0, n->async_stmt);
  }

  void with_item(FnState* fs, Node* n, size_t idx, bool is_async) {
    Node* item = n->kids[idx];
    int mgr = exp(fs, item->a);
    if (err.msg.size()) return;
    // 管理器存水位临时寄存器（2026-11-25，审核报告"高危 19"）。原先压进 locals、取
    // locals.size()-1——那是语句开始时第一个空闲寄存器，正是外层活临时寄存器的位置：
    // for 的 it/val、待返回的值（for x in …: with A(), B() 第一轮后 TypeError "'B' object
    // is not an iterator"；try: return 1+2 finally: with A(): pass 返回的是 A()）。
    // 不进 locals：下方 depth 取 max(nregs, locals)，body 的临时寄存器从 depth+1 起，落在它
    // 之上；语句结束后寄存器随水位回收。异常路径 unwind 清 [depth, maxstack)，它在清槽区之外
    int wl = fs->reg();
    fs->emit(mk_iABC(OP_MOVE, wl, mgr, 0));
    // finally 上下文先压栈再编译 body：break/continue/return 内联 exit(None)
    // （此前压栈晚于 body，体内控制流跳转时链为空 → __exit__ 从不被调用）
    fs->finallies.push_back({nullptr, wl, is_async, (int)fs->loops.size()});
    fs->try_depth++;  // v0.12 TCO：with 体同 try 排除尾调用
    // val = mgr.__enter__()：GETFIELD 绑定 self，无参调用；async → __aenter__ + await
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
    // 异常槽水位 = max(nregs, locals)（v0.11 红灯同修，与 gen_try 同式：外层 for 的
    // it/val 与 __enter__ 临时 f 均须在清槽区 [depth, maxstack) 之外）
    uint8_t depth = (uint8_t)(fs->nregs > (int)fs->locals.size() ? fs->nregs
                                                                 : fs->locals.size());
    if (fs->nregs < depth + 1) fs->nregs = depth + 1;
    // body（或嵌套的内层管理器）在本管理器 try 区内
    fs->tryb.push_back({fs->here(), 0, 0, depth});
    size_t tb_idx = fs->tryb.size() - 1;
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
    fs->tryb[tb_idx].end = fs->here();
    uint32_t j_after = fs->emit(mk_iJ(OP_JMP, 0));
    uint32_t handler = fs->here();
    fs->tryb[tb_idx].handler = handler;
    // handler：__exit__(exc_type, exc_val, None)；真值 → 抑制（本管理器吞掉，外层不再见异常）
    int sup = depth + 1;
    fs->emit(mk_iABC(OP_LOADFALSE, sup, 0, 0));
    fs->nregs = sup + 1;
    {
      int f2 = fs->reg();
      fs->kname_op(OP_GETFIELD, f2, wl, fs->intern_c(is_async ? "__aexit__" : "__exit__"));
      // exc_type = type(exc)（经 builtin type() 取类型对象）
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
    fs->code[j_after] = mk_iJ(OP_JMP, (int32_t)(fs->here() - j_after - 1));
    // 正常路径 exit(None)：只发本管理器项（v0.12 修双发；全链版错把外层管理器
    // exit 提前裹挟——同步/async 同病，281 撞见后根治）
    emit_finally_last(fs);
    if (err.msg.size()) return;
    fs->finallies.pop_back();
    fs->try_depth--;  // v0.12 TCO
    // 抑制路径汇合点（__exit__ 已按异常调用过，不再走正常 exit）
    fs->set_sbx(j_ok, OP_JMPT, sup, (int32_t)(fs->here() - j_ok - 1));
  }
  // ============ 顶层 ============
  Proto* compile_toplevel(Node* mod, const char* modname) {
    FnState fs(vm);
    fs.err = &err;
    fs.chunkname = chunkname;
    fs.source = pyl_str_c(vm, chunkname);
    fs.name = nullptr;
    fs.is_class_body = false;
    std::set<Str*> bound, gdecl, nldecl;
    std::vector<Str*> order;
    collect_bound(mod, bound, gdecl, nldecl, order);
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
    if (!p) return nullptr;  // 判空批（2026-11-23）：模块级——pyl_compile 的 !p 走 SyntaxError 通道
    p->module_name = pyl_str_c(vm, modname);
    return p;
  }
};

// ============ 入口 ============
// 源码换行归一（2026-11-25，审核报告"高危 24"）：CPython 读源码按通用换行规则把 \r\n 与孤立的
// \r 一律当 \n——三引号串里、串内续行里的也一样。lexer 此前只在语句级换行处零散跳过 \r：
// 三引号串原样保留 \r\n、串内 "\<CRLF>" 续行报 unknown escape sequence。三个编译入口各调一次，
// 下游（token 的 src_pos、注解回切、诊断取行、Proto::source）看到的都是同一份文本。
// 不含 \r 时零拷贝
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
  SrcNewlineNorm norm(src, len);
  Parser::depth = 0;  // 上次编译若被 OOM longjmp 打断，解析器的 NestGuard 不出栈——thread_local 计数泄漏
  vm.gc.freeze++;
  // 【审计 P2 2026-11-22】OOM longjmp 先解冻再重抛（同 pyl_compile；词法驻留分配）
  jmp_buf dz_jb;
  jmp_buf* volatile dz_saved = vm.recover;
  uint32_t pause_d0 = vm.pause_n;  // GcPause 登记栈水位（setjmp 之后不再改）
  if (setjmp(dz_jb)) {
    pyl_gc_pause_land(vm, pause_d0);  // 落点恢复：本层之下被抛弃的 GcPause 一并作废（统一规则，这里不跑脚本）
    vm.recover = dz_saved;
    vm.gc.freeze--;
    pyl_throw(vm, vm.err);
  }
  vm.recover = &dz_jb;
  Lexer lex(vm, src, len, chunkname ? chunkname : "<string>");
  std::vector<Token> toks = lex.run();
  bool ok = !toks.empty() && lex.err.msg.empty();
  if (ok) {
    NodeArena arena;
    Parser ps(vm, std::move(toks), arena, chunkname);
    Node* mod = ps.parse_module();
    ok = mod != nullptr && ps.err.msg.empty() &&
         mod->kids.size() == 1 && mod->kids[0]->kind == NK_ExprStmt;
  }
  vm.gc.freeze--;
  vm.recover = dz_saved;
  return ok;
}

bool pyl_check_syntax(VM& vm, const char* src, uint32_t len, const char* chunkname) {
  SrcNewlineNorm norm(src, len);
  Parser::depth = 0;  // 上次编译若被 OOM longjmp 打断，解析器的 NestGuard 不出栈——thread_local 计数泄漏
  vm.compile_roots_n = 0;  // 同 pyl_compile：codegen 亦填 compile_roots，每次复位
  vm.gc.freeze++;
  // 【审计 P2 2026-11-22】OOM longjmp 先解冻再重抛（同 pyl_compile）
  jmp_buf dz_jb;
  jmp_buf* volatile dz_saved = vm.recover;
  uint32_t pause_d0 = vm.pause_n;  // GcPause 登记栈水位（setjmp 之后不再改）
  if (setjmp(dz_jb)) {
    pyl_gc_pause_land(vm, pause_d0);  // 落点恢复：本层之下被抛弃的 GcPause 一并作废（统一规则，这里不跑脚本）
    vm.recover = dz_saved;
    vm.gc.freeze--;
    pyl_throw(vm, vm.err);
  }
  vm.recover = &dz_jb;
  Lexer lex(vm, src, len, chunkname ? chunkname : "<string>");
  std::vector<Token> toks = lex.run();
  bool ok = toks.size() > 0 && lex.err.msg.empty();
  if (ok) {
    NodeArena arena;
    Parser ps(vm, std::move(toks), arena, chunkname);
    Node* mod = ps.parse_module();
    ok = mod != nullptr && ps.err.msg.empty();
    if (ok) {
      Codegen cg(vm, arena, chunkname ? chunkname : "<string>");
      Proto* p = cg.compile_toplevel(mod, "__check__");
      ok = p != nullptr && cg.err.msg.empty();
    }
  }
  vm.gc.freeze--;
  vm.recover = dz_saved;
  return ok;
}

// 语法错误诊断（v0.4）：line[:col] + 源码行回显 + 脱字符（col=0 时只出行号）
static void syn_diag(VM& vm, const char* src, uint32_t srclen, const char* chunk,
                     uint32_t line, uint32_t col, const std::string& msg) {
  if (col)
    fprintf(vm.errout, "  File \"%s\", line %u, col %u\n", chunk, line, col);
  else
    fprintf(vm.errout, "  File \"%s\", line %u\n", chunk, line);
  char lbuf[220];
  if (line > 0 && pyl_diag_extract_line(src, srclen, line, lbuf, sizeof(lbuf))) {
    uint32_t pad = col ? col - 1 : 0;
    if (pad > 199) pad = 199;
    fprintf(vm.errout, "    %s\n    %*s^\n", lbuf, (int)pad, "");
  }
  fprintf(vm.errout, "    SyntaxError: %s\n", msg.c_str());
}

Proto* pyl_compile(VM& vm, const char* src, uint32_t len, const char* chunkname, const char* modname) {
  SrcNewlineNorm norm(src, len);
  Parser::depth = 0;  // 上次编译若被 OOM longjmp 打断，解析器的 NestGuard 不出栈——thread_local 计数泄漏
  const char* chunk = chunkname ? chunkname : "<string>";
  // 【审计 P2 2026-11-22】每次编译复位 compile_roots：曾仅 vm_create 清零——按
  // VM 生命周期累计，256 饱和后 bytes 常量挂根永久失效（pyl.h 注释承诺的是
  // "256 个并存"）；编译不可重入（import 在编译结束后才执行），入口复位安全
  vm.compile_roots_n = 0;
  vm.gc.freeze++;
  // 【审计 P2 2026-11-22】编译期唯一 longjmp 源=OOM MemoryError：曾跳过 freeze--
  // → 该 VM 永久禁 GC（无界增长）。本地 setjmp 落地先解冻再重抛；lexer/parser/
  // codegen 的语法错误走返回路径（自带解冻），不经此通道
  jmp_buf dz_jb;
  jmp_buf* volatile dz_saved = vm.recover;
  uint32_t pause_d0 = vm.pause_n;  // GcPause 登记栈水位（setjmp 之后不再改）
  if (setjmp(dz_jb)) {
    pyl_gc_pause_land(vm, pause_d0);  // 落点恢复：本层之下被抛弃的 GcPause 一并作废（统一规则，这里不跑脚本）
    vm.recover = dz_saved;
    vm.gc.freeze--;
    pyl_throw(vm, vm.err);
  }
  vm.recover = &dz_jb;
  Lexer lex(vm, src, len, chunk);
  std::vector<Token> toks = lex.run();
  if (lex.err.msg.size()) {
    vm.gc.freeze--;
    vm.recover = dz_saved;
    syn_diag(vm, src, len, chunk, lex.err.line,
             lex.err_col ? lex.err_col : lex.tok_col(), lex.err.msg);
    return nullptr;
  }
  NodeArena arena;
  Parser ps(vm, std::move(toks), arena, chunkname, src, len);
  Node* mod = ps.parse_module();
  // A1：吞错族根治——子解析失败但语句节点非空返回（如 return *）时 err 已置位，
  // 须与 pyl_check_syntax 同口径一并拒绝（否则 codegen 撞空指针或静默改语义）
  if (!mod || ps.err.msg.size()) {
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
  Proto* p = cg.compile_toplevel(mod, modname ? modname : "__main__");
  if (!p || cg.err.msg.size()) {
    vm.gc.freeze--;
    vm.recover = dz_saved;
    syn_diag(vm, src, len, chunk, cg.err.line, 0, cg.err.msg);  // codegen 错误仅行号
    return nullptr;
  }
  vm.gc.freeze--;
  vm.recover = dz_saved;
  return p;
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
    if (v_is_int(v)) fprintf(f, "k[%u] = %lld\n", i, (long long)v_int(v));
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

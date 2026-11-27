// ast.h — AST 节点（编译器侧，不进 GC；arena 分配）。
#pragma once
#include "lexer.h"
#include <vector>
#include <memory>
#include <new>

namespace pyl {

enum NK : uint8_t {
  // 表达式
  NK_Num, NK_Str, NK_FStr, NK_True, NK_False, NK_None, NK_Name,
  NK_BinOp, NK_UnaryOp, NK_BoolOp,        // op: 运算符（Pop 或 KW_AND/KW_OR/KW_NOT）
  NK_Compare,                              // 链式：a<b<c，kids=[a,b,c,...], ops=[op1,op2]
  NK_Call,                                 // a=callee; kids=args; kwnames/kwvals; star/dstar
  NK_Attribute,                            // a=obj; str=name
  NK_Subscript,                            // a=obj; b=index（可为 NK_Slice）
  NK_OptAttr,                              // a?.b：a 为 None 短路得 None（PyLua 扩展；op=1 → ??. 全吞）
  NK_OptSub,                               // a?.[i]：同上（下标形态；op=1 → ??. 全吞）
  NK_OptCall,                              // f?.(args)：f 为 None → None 且实参不求值（仅位置实参）
  NK_Slice,                                // a/b/c = lo/hi/st（可 null）
  NK_TupleE, NK_ListE, NK_DictE, NK_SetE,   // kids / kids / pairs(a=key,b=val) / kids
  NK_Lambda,                               // params 同 NK_Def；b=body(单表达式)
  NK_IfExp,                                // a=cond b=then c=else
  NK_Yield,                                // a=value(可null)
  NK_Comp,                                 // 推导式：a=expr; clauses: NK_CompFor/NK_CompIf
  NK_CompFor, NK_CompIf,                   // 推导式子句：for(target=a, iter=b)/if(a=cond)
  // 语句
  NK_ExprStmt,                             // a=expr
  NK_Assign,                               // targets(kids) + a=value（链式 a=b=c：kids=[a,b], a=c）
  NK_AugAssign,                            // a=target, b=value, op
  NK_If,                                   // 链表：a=cond kids=body orelse(c)
  NK_While, NK_For,                        // a=cond/target/iter; kids=body; c=orelse
  NK_Def,                                  // str=name; params; kids=body; flags
  NK_Class,                                // str=name; kids=bases; body(c: NK_Block)
  NK_Block,                                // kids=语句
  NK_Return, NK_Break, NK_Continue, NK_Pass,
  NK_Global, NK_Nonlocal,                  // names(kids 持 NK_Name)
  NK_Import, NK_ImportFrom,
  NK_Raise,                                // a=exc(可null=重抛), b=from
  NK_Try,                                  // kids=body; handlers(NK_Handler); c=orelse; d=finalbody
  NK_Handler,                              // a=type(可null=裸except) str=name kids=body
  NK_Assert,                               // a=test b=msg
  NK_With,                                 // kids=[ctx...] vars: a=单项 NK_WithItem; body=c
  NK_WithItem,                             // a=ctxexpr b=var(可null)
  NK_Del,                                  // a=target
  NK_Pair,                                 // dict 字面量键值对 a=k b=v
  NK_ArgDef,                               // 参数定义：str=name; b=默认值(可null); flags bit0 vararg bit1 kwarg
  NK_Walrus,                               // (x := expr)：赋值表达式（v0.7）；a=目标名 b=值，值为表达式结果
  // 模式匹配（v0.4；match/case 为软关键字——lexer 仍出 NAME，parser 语境判定）
  NK_Match,                                // a=主体(求值一次)；kids=NK_Case
  NK_Case,                                 // a=模式 b=守卫(可null) kids=体
  NK_PatOr,                                // p1|p2：kids=备选模式（主体绑定仅最后位置模式）
  NK_PatSeq,                               // 序列 [p,*rest]：kids=元素（星号元素 NK_Name.star）
  NK_PatMap,                               // 映射 {"k":p}：names=字面量键 kids=值模式（部分匹配）
  NK_ClassPat,                             // 类模式 Point(x=0)：a=类名(点分)；names=属性 kids=模式
  NK_PatAs,                                // as 模式 p as name：a=内层模式 str=捕获名（case 顶层专属）
  NK_Bytes,                                // bytes 字面量（v0.10）：str=字节序列（lexer 已解码转义）
  NK_Ann,                                  // 注解语句 name: T [= v]（typing 轮阶段 5，PEP 649）：str=名；
                                            // a=注解表达式；b=值表达式（可null）；ann_src=注解源码原文
  NK_TypeAlias,                            // 类型别名语句 type X[T, …] = 值（阶段 6，PEP 695）：str=名；a=值
                                            // 表达式；tparams=类型参数表（右值惰性：codegen 编成 thunk）
};

struct Node {
  NK kind;
  uint32_t line = 0;
  uint16_t col = 0;    // 起始列（诊断链路：Node→FnState.cur_col→Proto.cols，v0.4）
  int op = 0;          // Pop id / 增强赋值 op / BoolOp 关键字
  int64_t ival = 0;
  double dval = 0;
  Str* str = nullptr;  // 名称/字符串
  Str* doc = nullptr;  // 函数文档串（parser 自函数体首语句捕获；codegen 落 Proto.doc）
  uint32_t deco_line = 0;  // 首个装饰器所在行（无装饰器=0）：函数首行号/类 __firstlineno__ 记它
  Node* a = nullptr;
  Node* b = nullptr;
  Node* c = nullptr;
  Node* d = nullptr;
  std::vector<Node*> kids;
  std::vector<Str*> names;   // kwargs 名 / global 名
  std::vector<int> ops;      // Compare 运算符序列
  std::vector<FStrPart> fparts;  // NK_FStr 部件
  bool star = false, dstar = false;  // 调用 */** 或参数 */；NK_Comp: star=生成器表达式标志
  bool unpack = false;               // 调用实参 * 展开（独立于 star——防与推导式
                                     // 生成器标志撞车：f(*[x for ...]) 曾被误判为
                                     // 生成器实参直通 → 星号丢失+列表推导式变惰性
                                     // 生成器+下游崩溃，v0.11 修复）
  bool kwarg = false;                // 调用实参是 name=value 的值节点（名字在 NK_Call::names，按出现序）。
                                     // 独立标记：关键字实参可以出现在 *xs / **d 之前（2026-11-25）
  bool paren_tuple = false;  // 显式括号 tuple（单元素 (x,)）；NK_Comp 上复用为 dict comp 标志
  bool setlike = false;      // NK_Comp：集合推导式标志
  bool async_fn = false;     // NK_Def：async def
  bool async_stmt = false;   // NK_With/NK_For：async with/for（v0.12）
  Node* ann = nullptr;       // 注解表达式（typing 轮阶段 5，PEP 649）：NK_ArgDef（形参注解）/ NK_Def（返回
                             // 注解）/ NK_Ann（同 a）。编译成"注解 thunk"——取 __annotations__ 时才求值
  Str* ann_src = nullptr;    // 注解源码原文（与 ann 配对——源码串格式 Format.STRING 的数据来源）
  bool posonly = false;      // NK_ArgDef：`/` 之前的位置形参（仅位置，PEP 570；typing 轮阶段 6）
  std::vector<Node*> tparams;  // NK_Def / NK_Class：类型参数表（PEP 695）。每项是 NK_ArgDef：str=名，
                               // star=TypeVarTuple（*Ts），dstar=ParamSpec（**P），a=上界（可null），b=默认值（可null）
  Str* annot = nullptr;      // NK_Def（v0.12）：注解源码串（ 分隔 name/src 对，含 return）（v0.8——协程函数，调用产 coroutine；await 语法仅其体内合法）
};

struct NodeArena {
  std::vector<std::unique_ptr<Node[]>> blocks;
  size_t used = 0;
  static const size_t BLOCK = 512;
  Node* alloc() {
    if (blocks.empty() || used == BLOCK) {
      blocks.push_back(std::make_unique<Node[]>(BLOCK));
      used = 0;
    }
    Node* n = &blocks.back()[used++];
    new (n) Node();
    return n;
  }
  void reset() { blocks.clear(); used = 0; }
};

}  // namespace pyl

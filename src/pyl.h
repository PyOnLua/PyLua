// pyl.h — PyLua 内部统一头：值表示(NaN-Boxing)、指令集、对象模型、GC、VM、运行时 API。
#pragma once

// 语言版本单一来源：POSIX 系统库槽 /usr/lib/pylua<PYLUA_VERSION>、sys.version 串共用（勿散落字面量）
#define PYLUA_VERSION "0.14.0"

#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <csetjmp>
#include <cstdarg>
#include <cmath>

// 新轨：内核不再使用非局部跳转。`jmp_buf` 仅作为“受保护帧 owner 令牌”的
// 地址类型保留（清理登记只比较指针，不 setjmp/longjmp）。

#include "host/pylua_ext.h"

namespace pyl {

class VM;
namespace mm { class ImmixSpace; struct Allocator; }  // src/mm Immix 年轻代（M3 opt-in）

// C++ 异常控制流载体（M1 双轨）：异常对象仍只存 VM::err；PylThrown 无载荷。
// PYLUA_CPP_THROW 打开时 pyl_throw 改为 throw，不再 longjmp。
struct PylThrown {};
// 协程 yield：从字节码循环抛到 pyl_resume 的专用载具（后续步骤启用）。
struct PylYield {};

// longjmp 清理项：C++ 容器/OS 句柄在 pyl_error longjmp 时析构被跳过——按 owner jmp_buf 登记，
// 落点统一执行 fn（析构/close/free）。正常出口由 CxxGuard 析构注销（不重复执行）。
struct JmpCleanup {
  void (*fn)(void* p, VM& vm);
  void* p;
  jmp_buf* owner;
  JmpCleanup* next;
};

// ---- §3 值与内存表示：NaN-Boxing（技术方案 §3.1） ----
using Value = uint64_t;
struct GCObject;
struct Type;
struct Shape;
struct LocalPin;
struct PinNode;

namespace box {
constexpr Value PAYLOAD = 0x0000FFFFFFFFFFFFull;
constexpr uint64_t TAG_NAN    = 0x7FF8;  // 规范化 double NaN
constexpr uint64_t TAG_PTR    = 0x7FFC;  // 堆对象指针(低48位)
constexpr uint64_t TAG_INT    = 0x7FFD;  // int48
constexpr uint64_t TAG_SINGLE = 0x7FFE;  // 单例(低16位枚举)
constexpr uint64_t TAG_MISC   = 0x7FFF;  // 预留
// ABI v8：插件/宿主可见的 GC 句柄。0x7FF9 在运行时内部未使用；负载 =
// [47] 持久/临时 | [46:32] 代际(15) | [31:0] 槽号。句柄表是 GC 根，搬迁时就地更新。
constexpr uint64_t TAG_HANDLE = 0x7FF9;
}

// 单例
constexpr Value VAL_NONE      = (0x7FFEull << 48) | 0;
constexpr Value VAL_TRUE      = (0x7FFEull << 48) | 1;
constexpr Value VAL_FALSE     = (0x7FFEull << 48) | 2;
constexpr Value VAL_STOPITER  = (0x7FFEull << 48) | 3;  // 迭代耗尽内部哨兵
constexpr Value VAL_UNDEF     = (0x7FFEull << 48) | 4;  // 未初始化寄存器/已删槽位
constexpr Value VAL_NOSELF    = (0x7FFEull << 48) | 5;

inline uint64_t vtag(Value v) { return v >> 48; }
// 0x7FF8 高位 = 规范化 double NaN（v_dblv 产物）——必须留在 double 域
inline bool v_is_tagged(Value v) { uint64_t t = vtag(v); return t >= 0x7FF9 && t <= 0x7FFF; }
inline bool v_is_double(Value v) { return !v_is_tagged(v); }
inline bool v_is_int(Value v)    { return vtag(v) == 0x7FFD; }
inline int64_t v_int(Value v)    { return (int64_t)(v << 16) >> 16; }
inline bool i_fits48(int64_t i)  { return i >= -(1ll << 47) && i < (1ll << 47); }
inline Value v_int48(int64_t i)  { return (0x7FFDull << 48) | ((uint64_t)i & box::PAYLOAD); }
inline bool v_is_ptr(Value v)    { return vtag(v) == 0x7FFC; }
inline GCObject* v_ptr(Value v)  { return (GCObject*)(v & box::PAYLOAD); }
inline Value v_ptrv(const void* p) {
  uintptr_t a = (uintptr_t)p;
  return (0x7FFCull << 48) | (Value)a;
}
inline double v_dbl(Value v)     { return __builtin_bit_cast(double, v); }
inline Value v_dblv(double d) {
  uint64_t b = __builtin_bit_cast(uint64_t, d);
  if (((b >> 52) & 0x7FF) == 0x7FF && (b & 0xFFFFFFFFFFFFFull) != 0)
    return 0x7FF8ull << 48;  // NaN 规范化
  return b;
}
inline bool v_is_none(Value v) { return v == VAL_NONE; }
inline bool v_is_bool(Value v) { return v == VAL_TRUE || v == VAL_FALSE; }
// 原始真值（不含容器 __len__/__bool__，实例由 VM 层补全）
inline bool v_truthy_raw(Value v) {
  if (v == VAL_TRUE) return true;
  if (v == VAL_NONE || v == VAL_FALSE) return false;
  if (v_is_int(v)) return v_int(v) != 0;
  if (v_is_double(v)) { return v_dbl(v) != 0.0; }  // NaN 为真，与 Python 一致
  return true;
}

// ---- §6.1 指令编码：op(7) A(8) k(1) B(8) C(8)，Lua 5.4 同型 ----
using Instruction = uint32_t;

enum Op : uint8_t {
  OP_MOVE, OP_LOADK, OP_LOADI, OP_LOADNIL, OP_LOADTRUE, OP_LOADFALSE,
  OP_GETGLOBAL, OP_SETGLOBAL, OP_GETUPVAL, OP_SETUPVAL,
  OP_GETFIELD, OP_SETFIELD, OP_GETTABLE, OP_SETTABLE, OP_SELF,
  OP_NEWLIST, OP_LIST_APPEND, OP_NEWTUPLE, OP_NEWDICT, OP_DICT_INSERT, OP_SETDEF,
  OP_CLOSURE, OP_CALL, OP_CALL_LIST, OP_RETURN, OP_CLOSE,
  OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_IDIV, OP_MOD, OP_POW, OP_NEG,
  OP_BAND, OP_BOR, OP_BXOR, OP_SHL, OP_SHR, OP_BNOT, OP_NOT, OP_LEN,
  OP_CONCAT, OP_IN,
  OP_ISEQ, OP_ISNE, OP_ISLT, OP_ISLE, OP_ISGT, OP_ISGE, OP_ISID,
  OP_JMP, OP_JMPF, OP_JMPT,
  OP_GETITER, OP_FORITER,
  OP_RAISE, OP_RERAISE,
  OP_YIELD, OP_RESUMEVAL,
  OP_NEWSET, OP_SET_INSERT,
  OP_SETKWDEF,
  OP_ISNONE,
  OP_TRYGETFIELD, OP_TRYGETTABLE,
  OP_TAILCALL,
  OP_EXTEND,    // 属性指令名字常量下标的高位（EXTENDED_ARG 同型：ext = ext<<8 | C；紧邻前置属性指令）
  OP_TOSTR,
  OP_TOREPR,
  OP_FCMPLT, OP_FCMPLE, OP_FCMPGT, OP_FCMPGE, OP_FCMPEQ, OP_FCMPNE,
  OP_ADDI, OP_SUBI, OP_MULI,
  // 原位变体（iAsBx 无 k 位，需独立操作码）
  OP_IADDI, OP_ISUBI, OP_IMULI,
  OP_FORPREP, OP_FORLOOP,
  OP_SAFEPOINT,   // 旧字节码兼容（v18/v19 .plc 仍可含）：新 codegen 不再发射，GC 轮询在 handler 尾部
  // 自适应特化变体（运行时 quickening 产物，编译器不发射、.plc 不序列化；编码与泛型同型）。
  // 解释器在泛型 ADD/SUB/MUL 的 int48 快路径命中时就地改写操作码；类型/界失效即改回
  // 泛型并转慢路径（纯自改写，无侧表、无版本/调试兼容负担）。见 docs/虚拟机架构优化分析 §二.1。
  OP_ADD_II, OP_SUB_II, OP_MUL_II,
  OP_COUNT
};

inline uint8_t  i_op(Instruction i)   { return i & 0x7F; }
inline uint8_t  i_a(Instruction i)    { return (i >> 7) & 0xFF; }
inline uint8_t  i_k(Instruction i)    { return (i >> 15) & 1; }
inline uint8_t  i_c(Instruction i)    { return (i >> 16) & 0xFF; }
inline uint8_t  i_b(Instruction i)    { return (i >> 24) & 0xFF; }
inline uint32_t i_bx(Instruction i)   { return (i >> 15) & 0x1FFFF; }
inline int32_t  i_sbx(Instruction i)  { return (int32_t)i_bx(i) - 0xFFFF; }
inline int32_t  i_sj(Instruction i)   { return ((int32_t)i) >> 7; }
constexpr int   SBX_BIAS = 0xFFFF;

constexpr Instruction mk_iABC(Op op, int a, int b, int c) {
  // 移位前先转无符号：`(b & 0xFF) << 24` 在 int 上是 0xFF000000 溢出（有符号左移 UB；审计-11 L1）
  return (Instruction)op | ((Instruction)((uint32_t)a & 0xFFu) << 7) |
         ((Instruction)((uint32_t)c & 0xFFu) << 16) | ((Instruction)((uint32_t)b & 0xFFu) << 24);
}
constexpr Instruction mk_iABCk(Op op, int a, int b, int c, int k = 1) {
  return mk_iABC(op, a, b, c) | ((Instruction)(k & 1) << 15);  // k 位（bit15）
  // iABC 专用空闲位（iABx/iAsBx 的 Bx 含 bit15——两类指令编码域不交叉）。
}
constexpr Instruction mk_iABx(Op op, int a, uint32_t bx) {
  return (Instruction)op | ((a & 0xFF) << 7) | ((bx & 0x1FFFF) << 15);  // Bx 与 A 不重叠（bit15 起）
}
constexpr Instruction mk_iAsBx(Op op, int a, int32_t sbx) {
  return mk_iABx(op, a, (uint32_t)(sbx + SBX_BIAS));
}
constexpr Instruction mk_iJ(Op op, int32_t off) {
  return (Instruction)op | (((Instruction)off << 7) & 0xFFFFFF80u);
}
const char* op_name(Op op);

// ---- §4 堆对象模型 ----
enum TypeTag : uint8_t {
  T_STR, T_LIST, T_DICT, T_TUPLE, T_INT64, T_RANGE, T_SLICE,
  T_PROTO, T_FUNCTION, T_NATIVE, T_BOUND, T_WRAPPER, T_UPVAL,
  T_TYPE, T_INSTANCE, T_MODULE, T_COROUTINE, T_ITER, T_SUPER,
  T_SET, T_FILE, T_REGEX, T_REMATCH, T_DICTVIEW,
  T_BIGINT,  // 任意精度整数（尾部追加；.plc 不序列化 TypeTag 本身）
  T_BYTES, T_BYTEARRAY,
  T_CHANNEL, T_THREAD,
  T_WEAKREF,
  T_PLUGIN,   // 二进制扩展库对象：句柄式
  T_DECIMAL,
  T_DECCTX,   // decimal Context：mpd 上下文参数（标量直存）+ flags/traps 集合视图 + capitals + with 语句 saved 槽（trav 标记三个脚本引用）
  T_U32STR,
  T_CSVDIALECT, T_CSVREADER, T_CSVWRITER,
              // Dialect（参数标量化直存）/reader（解析状态机，自身即迭代器）/writer（writerow 拼行调 write）
  T_MAPPINGPROXY,  // 类的 __dict__ / vars(cls) 的只读视图（typing 轮 3d-2，尾部追加）
              // 包一个 Dict*，读操作全部转发、写操作报 TypeError——CPython mappingproxy 同型
  T_MEMVIEW,  // 内存视图 memoryview（本次轮，尾部追加）：零拷贝共享 bytes/bytearray 数据面；owner 以 Value 持有（trav 挂根），data 是基数据区偏移快照——bytearray 导出计数（exports>0 禁一切变长，CPython 同款 BufferError）保证块不搬移，bytes 本身不可变 → 指针恒有效
  T_NATITER,
  T_ARRAY,
  T_LRU,
  T_FRAME,    // 调试帧对象（调试体系轮，尾部追加；runtime/monitoring.cpp）
  T_MONITOR,  // sys.monitoring 状态（调试体系轮，尾部追加；懒建于 vm.mon）
  T_SHAPE,    // 对象布局 shape/hidden class（item 2，尾部追加）：不可变、可共享、GC 对象
  T_COUNT
};

// 16B 对象头：next/size/tt/marked。稳定身份号 uid 已惰性化（见 gc_obj_uid 侧表），
// 不再内联——id()/默认 hash/LRU/插件身份键在首次使用时分配，IC 键改用对象地址+搬迁代际。tt是 TypeTag。
struct GCObject { GCObject* next; uint32_t size; uint8_t tt; uint16_t marked; };

struct Str       { GCObject h; uint32_t hash; uint32_t len; char data[]; };
// 字节串：Str 同型布局（无 NUL 终止）。
struct Bytes     { GCObject h; uint32_t hash; uint32_t len; char data[]; };
struct Int64     { GCObject h; int64_t v; };
struct BigInt    { GCObject h; uint32_t len; uint8_t neg; uint32_t limbs[]; };
struct List      { GCObject h; Value* items; uint32_t size; uint32_t cap;
                   Value inline_items[4]; };  // 小列表内联存储（cap<=4 时 items 指向这里）
struct Entry     { Value k; Value v; };
// generic：1=条目块在 ecap 个条目之后再接 ecap 个 uint64 的哈希备注区（与条目按下标平行），记"备注键"入表时算好的哈希。
struct Dict      { GCObject h; Entry* entries; uint32_t ecap; uint32_t esize; uint32_t elive;
                   uint32_t head;
                   uint32_t* index; uint32_t icap; uint32_t dead; uint64_t gen; uint32_t version;
                   uint8_t generic;
                   uint64_t key_bloom; };
// 64-bit 2-bit bloom mask from 32-bit key hash (for O(1) method-IC negative lookup on Instance::attrs)
inline uint64_t dict_key_bloom_bit(uint32_t h) {
  return (1ull << (h & 63u)) | (1ull << ((h >> 6) & 63u));
}
// version：内容版本（set/del ++），内联缓存失效依据
struct Tuple     { GCObject h; uint32_t len; uint32_t hash; uint8_t hash_ok; Value items[]; };
struct Range     { GCObject h; int64_t start, stop, step; };
// slice：三槽位为脚本 Value 原样存（CPython 3.12+ 构造不收窄：None=缺省，其余任意值——
// 下标/indices 使用期才按 int 解包；GC trav 挂三槽）。
struct Slice     { GCObject h; Value start, stop, step; };
struct Upvalue   { GCObject h; Value* slot; Value closed; Upvalue* next_open; };
struct UpvalDesc { Str* name; uint8_t instack; uint8_t idx; };
// hend：handler 区间终点（RERAISE 后合并点）。
struct TryBlock  { uint32_t start, end, handler; uint8_t depth; uint32_t hend; };
// 局部变量调试信息（.plc v18）：name 为 Proto::varnames 下标；[start,end) 是指令区间。
// 同一名字可有多条（内联推导式遮蔽外层同名局部），取覆盖当前偏移的最后一条。
struct ProtoLocalVar { uint16_t name; uint8_t reg; uint32_t start, end; };

// 内联缓存槽（按指令 PC 侧表索引；技术方案 §5.3）FIELD: key1=类型指纹(instance→Type* / 原生→tt<<8)  key2=name*  ver1=dict->version GLOBAL: key1=env Dict*  key2=name*  ver1=env->version  ver2=builtins->version SLOT: key1=实例指针(低48位)|entry下标(高16位)  key2=name* ver1=type->dict->version  ver2=attrs->gen——读写共用；命中直访 entries[下标]（覆写不 bump gen → 读写交替不失效；新键/删除/rehash → gen 失效重验）
// 现行 kind：1/2 GETFIELD 方法/值、3 GETGLOBAL(builtins 值)、4 GETFIELD 槽、5 GETGLOBAL 槽、
// 6/7 SELF shape 槽/方法、8 CALL 被调者、9 SETGLOBAL 写槽、10/11 GETTABLE/SETTABLE dict[str]
// 槽（键均为 uid/稳定键：key1=dict uid、key2=key*、ver1=gen、aux=entry；addr 无消费者）。
struct ICSlot {
  uintptr_t key1, key2;
  Value val;
  uint64_t ver1, ver2;
  uint8_t kind;
  uint8_t valid;   // == vm.ic_epoch：槽已填充（回绕时清 0）
  uint16_t addr;   // == vm.ic_addr_epoch：地址键代际（对象搬迁/清扫释放后失效；见 gc_bump_move_epoch）
  uint32_t aux;    // kind4/5 的 entry 下标（uid 键化后不再挤在 key1 高 16 位）
};

struct Proto {
  // ---- 热字段（解释器每指令/每调用读取）：压缩进前 2 条 64B cache line ----
  GCObject h;
  Instruction* code; uint32_t ncode; uint32_t nk;
  Value* k;
  ICSlot* ics;               // 紧凑 IC 侧表（懒建；只为 IC 指令分配槽，长度 ic_n）
  uint16_t* ic_map;          // pc → 紧凑槽号（0xFFFF=无槽；懒建，与 ics 同生命周期）
  uint32_t ic_n;             // ics 槽数
  UpvalDesc* upvals; uint8_t nupvals;
  Str** param_names; uint8_t nparam_names;
  Str** kwonly_names; uint8_t nkwonly;   // 仅关键字形参名（帧内位于 **kwargs 之后）
  TryBlock* tryb; uint16_t ntry;
  Proto** protos; uint16_t nprotos;
  uint8_t numparams; uint8_t ndefaults; uint8_t is_vararg; uint8_t has_kwargs;
  uint8_t maxstack;
  uint8_t nposonly;   // param_names 开头的仅位置形参数（`/` 之前，PEP 570；.plc v12+ 尾段）。占原 maxstack后填充字节里的一个（proto 按 memset 0 建，缺省 0）
  uint8_t pad_[2];
  uint32_t flags;
  // ---- 冷字段（调试/元数据：traceback、诊断、序列化）----
  Str* name; Str* source; Str* module_name;
  uint32_t* lines;
  uint16_t* cols;   // 指令起始列（诊断；仅源码编译路径，.plc 加载恒 null）
  Str* doc;         // 函数文档串（.plc v8+ 追加段；null=无）
  Str* qualname;    // 限定名（.plc v8+；null=无，如模块 Proto）——GC trav 挂根
  uint32_t first_line;  // def/class 语句行（.plc v8+；0=未知）
  Str* annot;
  // .plc v18+：局部变量调试信息。varnames 为唯一名表（去重、保持 locals 顺序），
  // localvars 的 name 是它的下标；strip 档两段计数为 0（f_locals 退化为仅形参）。
  Str** varnames; uint16_t nvarnames;
  ProtoLocalVar* localvars; uint16_t nlocalvars;
  void* mon_data;  // 监控本地状态（runtime/monitoring.cpp；懒分配，Proto 释放时回收）
};
enum ProtoFlags : uint32_t { PF_GENERATOR = 1, PF_CLASSBODY = 2, PF_VARARGS = 4 };
// attrs：函数属性字典=__dict__（惰性建；nullptr=从未挂过属性）
struct Function { GCObject h; Proto* p; Upvalue** upvals; uint8_t nupvals; List* defaults;
                  List* kw_defaults; Dict* attrs; Dict* slots; };  // kw_defaults：仅关键字形参默认值（VAL_NONE=必填）
using NativeFn = Value (*)(VM& vm, uint32_t args_base, int nargs, Dict* kw);  // 索引式栈参数 + 关键字参数
// user：宿主绑定层桥接载荷；user_free 非空表示 user 归本对象所有（GC 回收时调用，loadlib 的 ExtFn 用）
struct Native   { GCObject h; Str* name; NativeFn fn; void* user; void (*user_free)(void*); Value owner; };
struct Bound    { GCObject h; Value self; Value func; };
enum WrapKind : uint8_t { W_PROPERTY, W_CLASSMETHOD, W_STATICMETHOD };
// property/classmethod/staticmethod 包装（真类型化轮扩槽）：property a=fget b=fset c=fdel d=doc；
// class/static a=fn（c/d 恒 None——构造点必须逐一写全，gc_alloc 不清零）
struct Wrapper  { GCObject h; uint8_t kind; Value a, b, c, d; };
// per-Type 属性查找缓存槽（直接映射，name 指针 + epoch 双校验）：
// name==nullptr=空槽；value==VAL_UNDEF 为负缓存（MRO 全未命中，免逐类 dict_get_str）。
// 失效：任何类字典写/删都会 ++vm.type_dict_epoch（type_setattr_default/type_delattr_default/
// __annotations__ 缓存点）——全局代际一到，所有槽自然作废，无需逐 Type 清理。
// 缓存值是 GC 引用：gc_trav_type 挂根；旧代际的残留值只会延迟一次回收，不会造成 UAF。
struct TypeAttrCacheEntry { Str* name; Value value; Type* owner; uint32_t epoch; uint32_t pad_; };
constexpr int TYPE_ATTR_CACHE_SLOTS = 8;
// meta：元类（vm_create 收尾统一置 type，脚本类建类时按基类推导；nullptr 只出现在 vm_create建立 type 对象之前的窗口）。
struct Type     { GCObject h; Str* name; Dict* dict; Type** mro; Type* meta; Type** bases; Str* qualname;
                  uint16_t nmro; uint8_t prim_kind; uint8_t payload_kind; uint32_t tp_flags; uint32_t vm_flags; uint32_t nbases;
                  uint32_t mro_stamp; uint32_t mro_epoch; uint32_t hook_epoch;
                  uint32_t del_epoch;  // TF_HAS_DEL 专用代际（GC 预扫零分配刷新）
                  List* subclasses_wrefs;
                  TypeAttrCacheEntry attr_cache[TYPE_ATTR_CACHE_SLOTS];
                  Shape* shape_root;  // 空布局根 shape（惰性建；属性名→槽位布局的转移起点）
};
// 构造点手清（gc_alloc 目前不保证清零；item 3 落地后仍是幂等保险）
inline void type_attr_cache_init(Type* t) {
  for (int i = 0; i < TYPE_ATTR_CACHE_SLOTS; i++) {
    t->attr_cache[i].name = nullptr;
    t->attr_cache[i].value = VAL_UNDEF;
    t->attr_cache[i].owner = nullptr;
    t->attr_cache[i].epoch = 0;
    t->attr_cache[i].pad_ = 0;
  }
  t->shape_root = nullptr;
  t->del_epoch = 0;
}
// CPython Py_TPFLAGS 位值（Include/object.h 3.15.2 逐条对抄；仅取有观察面/判定面的）
enum PyTypeFlagsC : uint32_t {
  TFC_BASETYPE     = 1UL << 10,  // 可被子类化（n_create_class 建类判定；缺位 → "type 'X' is not an acceptable base type"）
  TFC_IMMUTABLETYPE = 1UL << 8,  // 类型对象不可写删属性（type_setattr/delattr_default 拦截）
  TFC_HEAPTYPE     = 1UL << 9,   // 动态建类
};
// 引擎内部位（不进 __flags__；与 CPython 位域分离，避免位值冲突）
enum VMTypeFlags : uint32_t {
  TF_HAS_NEW        = 1,  // MRO 里有 object 之外的 __new__：实例化先调 __new__（建类时算）
  TF_CUSTOM_SETATTR = 2,  // MRO 里有 object 之外的 __setattr__（按 hook_epoch 缓存）
  TF_CUSTOM_DELATTR = 4,  // MRO 里有 object 之外的 __delattr__（按 hook_epoch 缓存）
  TF_HAS_DEL        = 8,  // MRO 里有 object 之外的 __del__（GC 终结候选快判；按 hook_epoch 缓存）
};
// 实例扩展块：内建载荷 / 宿主绑定字段。普通脚本实例不分配（惰性建，指针在 Instance::ext）。
// 独立于对象本体分配（非 GC 对象、不参与 semispace 复制）；payload/host_type 由 gc_trav_instance
// 挂根，实例回收时 inst_free_ext 释放。
struct InstanceExt { Value payload; void* host; Type* host_type; };
// slot_cap bit31 = 带 InstanceExt（低 31 位为 slot 容量）。
constexpr uint32_t INST_EXT_BIT = 0x80000000u;
struct Instance {
  GCObject h;
  Type* type;
  // ---- 对象布局 shape（item 2）----
  // 快速模式：attrs==nullptr、shape!=nullptr、值在 slots[0..shape->nslots)；
  // 字典模式：attrs!=nullptr、shape==nullptr（物化后单向不回退）。
  Dict* attrs;
  Shape* shape;
  uint32_t attrs_version;
  uint32_t slot_cap;        // 低31位容量；bit31=INST_EXT_BIT
  InstanceExt* ext;         // 重实例字段（payload/host/host_type），无则 nullptr
  Value* slots;             // cap<=4 时指向 inline_slots（复制时自相对重定位）
  Value inline_slots[4];    // 小实例内联槽：<=4 属性免外置分配
};
inline uint32_t inst_cap(const Instance* in) { return in->slot_cap & ~INST_EXT_BIT; }
inline void inst_set_cap(Instance* in, uint32_t cap) {
  in->slot_cap = (in->slot_cap & INST_EXT_BIT) | (cap & ~INST_EXT_BIT);
}
inline bool inst_has_ext(const Instance* in) { return (in->slot_cap & INST_EXT_BIT) != 0; }
inline InstanceExt* inst_ext(const Instance* in) { return inst_has_ext(in) ? in->ext : nullptr; }
inline Value inst_payload(const Instance* in) {
  InstanceExt* e = inst_ext(in);
  return e ? e->payload : VAL_UNDEF;
}
inline void* inst_host(const Instance* in) {
  InstanceExt* e = inst_ext(in);
  return e ? e->host : nullptr;
}
inline Type* inst_host_type(const Instance* in) {
  InstanceExt* e = inst_ext(in);
  return e ? e->host_type : nullptr;
}
inline bool inst_slots_inline(const Instance* in) { return in->slots == in->inline_slots; }
// ext 惰性建 / 写入（setter 内含写屏障。实现见 object.cpp）。
InstanceExt* inst_ensure_ext(VM& vm, Instance* in);
void inst_set_payload(VM& vm, Instance* in, Value v);
void inst_set_host_type(VM& vm, Instance* in, Type* t);
void inst_free_ext(VM& vm, Instance* in);
// 对象布局 shape（hidden class）：不可变、按 (parent,name) 结构共享、GC 对象。
// 实例 chain 从类根 shape 起，每次新增属性名产生一个子 shape（slot = 父 nslots）。
// shape 指针本身即布局版本：实例增删属性 ⇒ in->shape 变化 ⇒ PC 侧 IC 自然失效。
struct ShapeEdge { Str* key; Shape* child; ShapeEdge* next; };
struct Shape {
  GCObject h;
  Shape* parent;    // 空布局根为 nullptr
  Str* key;         // 本 shape 引入的键（根为 nullptr）
  uint32_t slot;    // 键的槽下标
  uint32_t nslots;  // 布局槽数（链上键数）
  ShapeEdge* edges; // 子 shape 链（转移缓存；线性扫描，上限见 shape.cpp）
};
struct Module   { GCObject h; Str* name; Dict* globals; };
struct Iter     { GCObject h; Value src; int64_t pos; uint64_t gen; };
struct NatIter  { GCObject h; uint8_t kind;   // 1=map 2=filter 3=zip 4=callable 5=enumerate 6=reversed
                  uint8_t strict;             // zip strict=（关键字实参，CPython 位置传 True 走可迭代检查报错）
                  Value fn;                   // map 变换 / filter 谓词（VAL_NONE=真值过滤）/ callable
                  Value sentinel;             // callable 形的停止值（== 比较）
                  int64_t aux;
                  int32_t n;                  // 子迭代器个数
                  Value its[]; };
inline Value* ni_its(NatIter* it) { return (Value*)((char*)it + sizeof(NatIter)); }
// super 代理：沿 obj 的 MRO 从 cls 之后查找。
struct Super    { GCObject h; Type* cls; Value obj; Value bind; };
// set / frozenset：条目复用 Dict 键空间（值恒 None）；frozen=1 → frozenset（可哈希、禁改）
struct Set      { GCObject h; Dict* items; uint8_t frozen; };
// 可变字节数组：data 由 alloc_fn 管理（gc_free_payload 释放；倍增同 list）。
struct ByteArray { GCObject h; uint8_t* data; uint32_t size; uint32_t cap; uint32_t exports; };
// array.array：tc 为型码索引（'b'..'d' 十二型，'u' 弃用不实现——见 array_mod.cpp 表）
struct Array     { GCObject h; uint8_t* data; uint32_t size; uint32_t cap; uint32_t exports; uint8_t tc; };
struct LruSlot   { Value key, val; int32_t prev, next; };
struct LruCache  { GCObject h; Value fn; int64_t maxsize; uint8_t typed;
                   uint64_t hits, misses; Dict* map; LruSlot* slots;
                   uint32_t cap, count; int32_t head, tail, free_head; };
// 文件对象（open）：fp 归属本对象
struct File     { GCObject h; FILE* fp; uint8_t writable; uint8_t closed; uint8_t binary;
                  Str* enc; Str* errs; uint8_t std; Str* name; Str* mode_s;
                  uint8_t rbuf_on; uint32_t rbuf_len; uint32_t rbuf_pos; char rbuf[8192]; };
// 正则（re 模块）：prog → C++ RegexProg（编译产物；GC 回收时 delete）pattern 为 Value
struct Regex    { GCObject h; Value pattern; uint32_t flags; void* prog; };
// 正则匹配结果：spans[2i..2i+1] = 组 i 的 [start,end)（组 0 = 整体）；subject 为 Value
struct ReMatch  { GCObject h; Value subject; Regex* re; uint32_t ngrp; int32_t pos, endpos; int32_t spans[]; };
// dict 动态视图：kind 0=keys 1=values 2=items（随源字典变动）
struct DictView { GCObject h; Dict* d; uint8_t kind; };
// 类 __dict__ 的只读视图（types.MappingProxyType 同型）：包一个 Dict*，读操作转发、写操作报TypeError。
struct MappingProxy { GCObject h; Dict* d; };
// 内存视图（memoryview，本次轮）
struct MemView {
  GCObject h; Value owner; const uint8_t* data;
  uint64_t hash;      // 缓存哈希（hash_ok=0 时无效）
  uint32_t len;       // 逻辑元素数 = Πshape
  uint32_t itemsize;  // 每元素字节数（'B'=1）
  uint8_t ndim;       // 0..64
  uint8_t fmt;        // 格式码字符（'B'…'d'）
  uint8_t at_prefix;  // format 串带 '@' 前缀（cast('@h') 保留，CPython 同）
  uint8_t readonly;   // 1=只读（基为 bytes 或 toreadonly 产物）；setitem 前置检查
  uint8_t released;
  uint8_t hash_ok;
  uint8_t contig;     // 位 1=C 连续 2=F 连续 4=标量(ndim 0)——建/切片/cast 时算好，热路径位测
};
inline int64_t* mv_shape(MemView* m) { return (int64_t*)((char*)m + sizeof(MemView)); }
inline int64_t* mv_strides(MemView* m) { return (int64_t*)((char*)m + sizeof(MemView)) + m->ndim; }
// threads 模块：句柄式 GC 对象
struct Channel { GCObject h; int32_t cid; };
struct ThreadH { GCObject h; int32_t tid; };
// weakref：referent 为弱语义——不入 trav/不参与 barrier（不保活）
struct WeakRef  { GCObject h; Value referent; Value callback; WeakRef* prev; WeakRef* next; };
// 二进制扩展库对象：句柄式——self 指向插件 malloc 的纯 C 状态。
// v5：type 为按 hooks 懒建的插件类型（type(obj)/isinstance 身份）；attrs 为宿主托管的
// 脚本属性字典（仅 hooks flags 置 PYL_OBJ_ALLOW_ATTRS 时可写，其余保持 v4 只读）；
// gc_mark_next 是 per-VM "带 mark 钩子插件" 链（分代 minor 强制重扫用）。
struct PluginObj {
  GCObject h;
  const pyl_obj_hooks* hooks;
  void* self;
  Type* type;
  Dict* attrs;
  PluginObj* gc_mark_next;
};
// ABI v8 句柄槽：v 为当前对象地址（GC 搬迁时原地更新）；gen 防陈旧句柄；next_free 串持久空闲链。
struct AbiHandle {
  Value v;
  uint32_t gen;
  uint32_t next_free;
};
// 插件类型缓存节点（malloc；per-VM 链，VM 生命周期内常驻；Type 本体随 GC 回收）
struct PluginTypeNode {
  const pyl_obj_hooks* hooks;
  Type* type;
  PluginTypeNode* next;
};
// decimal 值：immutable 值语义。
struct Decimal { GCObject h; void* d; };
// decimal Context
struct DecCtx { GCObject h; int64_t prec, emax, emin;
                Dict* flags; Dict* traps; Value saved;
                uint8_t round; uint8_t clamp; uint8_t capitals; };
// u32str：UTF-32 码点存储的不可变字符串——data[i] 即第 i 个码点（len = 码点数；len/索引 O(1)、切片 O(结果)）。
struct U32Str { GCObject h; uint32_t hash; uint32_t len; uint32_t data[]; };
// ---- _csv 三对象 ----
// Dialect：八参数标量化直存
struct CsvDialect { GCObject h; uint32_t delimiter, quotechar, escapechar;
                    Str* lineterminator;
                    uint8_t doublequote, skipinitialspace, strict; int32_t quoting; };
// reader：input_iter（pyl_getiter 一次产物）/dialect/fields（当前行字段 list，逐行重建）为脚本引用（trav 挂根）
struct CsvReader { GCObject h; Value input_iter; Value dialect; Value fields;
                   uint8_t* field; uint32_t field_cap; uint32_t field_len; uint32_t field_blen;
                   uint8_t state; uint8_t numeric_field; uint32_t line_num; uint32_t iter_seq; };
// writer：write（构造期取到的 fileobj.write 绑定方法）/dialect 脚本引用
struct CsvWriter { GCObject h; Value write; Value dialect; };

// 基础类型种类（type(x) / 方法表 / isinstance）
enum PrimKind : uint8_t {
  PK_NONE = 0, PK_BOOL, PK_INT, PK_FLOAT, PK_STR, PK_LIST, PK_DICT, PK_TUPLE,
  PK_RANGE, PK_FUNCTION, PK_NATIVEFN, PK_BOUND, PK_GENERATOR, PK_TYPE, PK_MODULE,
  PK_ITER, PK_SET, PK_FILE, PK_REGEX, PK_REMATCH, PK_DICTVIEW,
  PK_BYTES, PK_BYTEARRAY,
  PK_CHANNEL, PK_THREAD,
  PK_PLUGIN,
  PK_DECIMAL, PK_DECCTX,
  PK_U32STR,
  PK_CSVDIALECT, PK_CSVREADER, PK_CSVWRITER,
  PK_MAPPINGPROXY,  // 类 __dict__ 只读视图（typing 轮 3d-2，尾部追加；方法表 methods.cpp）
  // 字典视图的三个类型 dict_keys / dict_values / dict_items（keys 沿用 PK_DICTVIEW；typing 轮 3d-3）
  PK_DICTVALUES, PK_DICTITEMS,
  PK_PROPERTY, PK_CLASSMETHOD, PK_STATICMETHOD,  // property / classmethod / staticmethod 对象（T_WRAPPER）
  PK_SLICE, PK_SUPER, PK_WEAKREF,
  PK_METHOD,  // 脚本函数的绑定方法（T_BOUND 且 func 是 T_FUNCTION）
  PK_MEMVIEW,  // memoryview（本次轮，尾部追加；方法表 methods.cpp）
  PK_MAP, PK_FILTER, PK_ZIP, PK_CALLABLEITER,
               // 类型名 map/filter/zip/callable_iterator——CPython 同名；方法表空
  PK_ARRAY,
  PK_LRU,
  PK_FRAME,    // 帧对象（调试体系轮，尾部追加）
  PK_MAX
};

// 内建异常类别 → prelude 类缓存索引
enum ExcKind : uint8_t {
  EXC_BASE = 0, EXC_EXCEPTION, EXC_TYPE, EXC_VALUE, EXC_NAME, EXC_ATTRIBUTE,
  EXC_KEY, EXC_INDEX, EXC_ZERODIV, EXC_OVERFLOW, EXC_ARITH, EXC_STOPITER,
  EXC_RUNTIME, EXC_ASSERT, EXC_IO, EXC_IMPORT,
  EXC_LOOKUP, EXC_UNICODE_ENC, EXC_UNICODE_DEC, EXC_MEMORY,
  EXC_NOT_IMPL,  // NotImplementedError（本次轮 memoryview：多维子视图/不支持格式——CPython 同款）
  EXC_BUFFER,    // BufferError（本次轮 memoryview：bytearray 导出计数门禁）
  // OSError 细分子类：native 抛点按 errno映射选类（pyl_os_error）
  EXC_FILENOTFOUND, EXC_FILEEXISTS, EXC_PERMISSION, EXC_INTERRUPT, EXC_ISADIR,
  EXC_NOTADIR, EXC_CHILDPROCESS, EXC_PROCESSLOOKUP, EXC_BROKENPIPE, EXC_CONNRESET,
  EXC_CONNABORTED, EXC_CONNREFUSED, EXC_BLOCKINGIO, EXC_TIMEOUT,
  EXC_EOF,       // EOFError（input() 空读）
  EXC_SYSTEMEXIT, // SystemExit（sys.exit/quit/exit 抛出；顶层转退出码）
  EXC_KIND_COUNT
};

// ---- 协程与调用帧 ----
struct CallInfo {
  Value* func;             // 被调函数槽（base-1）
  Value* base;             // 帧寄存器基址
  Instruction* saved_pc;   // 帧未运行时：下一条指令地址
  CallInfo *prev, *next;
  Proto* proto;
  uint32_t frame_top;      // 本帧占用栈顶（func下标+1+maxstack）
  uint32_t entry_top;      // 压帧前 stack_top（RETURN/unwind 收缩目标——native 调用区合法位于 caller frame_top 之上，不可按 frame_top 收缩）
  uint32_t last_line;      // 监控 LINE 事件：上一条已分发指令的行号（0=未分发）
  uint32_t mon_id;         // 调试帧唯一 id（低30位；bit30 = CI_INIT_RET（T_TYPE 原地 __init__ 帧：
                            //   RETURN 以 init_self 替换返回值）；bit31 = started 标志）
  Value init_self;         // CI_INIT_RET 帧的 self（独立根：脚本可改写/绑定 *args 覆盖 base[0]）
};
// T_TYPE 构造免嵌套 pylV_execute：原地压入的 __init__ 帧标记。mon_id 位域划分：
// [0,29] 帧 id、bit30 init 帧、bit31 started。调试 id 分配处必须保留 bit30。
constexpr uint32_t CI_INIT_RET_BIT = 0x40000000u;
inline bool ci_started(const CallInfo* c) { return (c->mon_id & 0x80000000u) != 0; }
inline void ci_set_started(CallInfo* c, bool s) {
  if (s) c->mon_id |= 0x80000000u;
  else c->mon_id &= 0x7FFFFFFFu;
}
inline uint32_t ci_mon_id(const CallInfo* c) { return c->mon_id & 0x3FFFFFFFu; }
inline bool ci_init_ret(const CallInfo* c) { return (c->mon_id & CI_INIT_RET_BIT) != 0; }
inline void ci_set_init_ret(CallInfo* c) { c->mon_id |= CI_INIT_RET_BIT; }

enum CoStatus : uint8_t { CO_NEW = 0, CO_SUSPENDED, CO_RUNNING, CO_NORMAL, CO_DEAD };

struct Coroutine {
  GCObject h;
  Value* stack; uint32_t stacksize;   // Values 容量
  uint32_t stack_top;                 // 已用 Values 数（GC 根扫描边界）
  // 死区清水位（Lua ②增量清写）
  uint32_t dead_wm;
  // 精确根：native/host 的显式根槽。roots[0, roots_n) 是当前存活 HandleScope 的根；
  // Handle 是槽下标（不随扩容失效）。GC 只扫描这段与 stack[0, stack_top)。
  Value* roots; uint32_t roots_n, roots_cap;
  CallInfo base_ci; CallInfo* ci;
  Instruction* pc;                    // 挂起时恢复点
  CoStatus status;
  Value yield_value;                  // resume 的返回值 / 错误值
  Value resume_arg;                   // 传入的 send 值（RESUMEVAL 读取）
  Value pending_exc;                  // throw/close 注入：恢复点抛出
  uint8_t err_flag;                   // 1: yield_value 是异常
  Coroutine* prev;                    // 恢复者
  // 生成器懒启动
  Value gen_func; List* gen_args;
  uint8_t stack_os;   // 1 = 栈为 OS 预留虚拟地址段（永不搬移；增长=commit，不 translate）
  // P1-4：上次弱枚举扫描后是否仍可能持有幼年引用（栈/roots/gen_* 字段）。仅对
  // SUSPENDED/CO_NEW 生效：resume 置 1，minor 扫描后按扫描结果清零；运行中的协程永不跳扫。
  uint8_t may_young;
};

// ---- 调试体系：监控事件 / 帧对象 ----
constexpr int MON_TOOL_COUNT = 6;
constexpr int MON_EV_COUNT = 19;
// 事件下标与 CPython 3.15 Include/cpython/monitoring.h 一致（位值 = 1<<idx）：
// 0..10 是插桩局部事件；11..15 异常族；16/17 C 事件；18 BRANCH 是“同时开启 LEFT/RIGHT”的伪事件
enum MonEvent : uint8_t {
  MEV_PY_START = 0, MEV_PY_RESUME, MEV_PY_RETURN, MEV_PY_YIELD,
  MEV_CALL, MEV_LINE, MEV_INSTRUCTION, MEV_JUMP,
  MEV_BRANCH_LEFT, MEV_BRANCH_RIGHT, MEV_STOP_ITERATION,
  MEV_RAISE, MEV_EXCEPTION_HANDLED, MEV_PY_UNWIND, MEV_PY_THROW, MEV_RERAISE,
  MEV_C_RETURN, MEV_C_RAISE, MEV_BRANCH, MEV_COUNT
};
inline uint32_t mon_bit(MonEvent e) { return 1u << (uint8_t)e; }

// 帧对象：镜像一个 CallInfo 的可观察面。帧弹出后 dead=1（ci/co/proto 置空，只保留快照），
// 除 f_lineno/f_lasti 外访问报错——用户持有的旧 Frame 不得解引用已归还的 CallInfo。
struct FrameObj {
  GCObject h;
  Value func, code, globals, trace;   // trace=VAL_NONE 表示无跟踪函数
  CallInfo* ci; uintptr_t co; Proto* proto;  // co 为裸地址（非拥有：不保活协程；协程回收时移除帧缓存）
  uint32_t lasti, lineno;
  uint8_t dead, trace_lines, trace_opcodes;
  uint8_t pad_frame;
};

// sys.monitoring 状态（懒建 vm.mon）。全部 Value 由 GC traverse 挂根。
struct MonitorState {
  GCObject h;
  uint32_t events[MON_TOOL_COUNT];                  // 全局事件掩码
  Value cbs[MON_TOOL_COUNT][MON_EV_COUNT];          // 回调（VAL_NONE=无）
  Value names[MON_TOOL_COUNT];                      // tool 名（VAL_NONE=未用）
  Value missing, disable;                           // MISSING / DISABLE 单例
  Dict* frame_cache;                                // int(CallInfo*) -> FrameObj
  Dict* code_cache;                                 // int(Proto*) -> code 实例
  Value trace_cb, profile_cb;                       // sys.settrace/setprofile
  uint32_t in_cb_mask;                              // 回调重入屏蔽（按 tool 位）
  uint32_t active;                                  // 0=无任何事件（热路径快判）
  uint8_t profile_c_active;                         // C_RETURN/C_RAISE 活跃：native 调用须包裹
};

// Proto 侧监控本地状态（懒分配；未启用监控的 Proto 零额外开销）
struct ProtoMon {
  uint32_t local[MON_TOOL_COUNT];     // set_local_events 掩码
  uint32_t dis_code[MON_TOOL_COUNT];  // DISABLE：整 code 禁用的事件位
  uint32_t ncode;
  uint8_t* dis;                       // DISABLE 位图：tool/ev/offset 位（懒分配）
};

// ---- GC（技术方案 §4.3：三色 + 分代，分代默认） ----
enum : uint8_t {
  GC_WHITE0 = 0, GC_WHITE1 = 1, GC_GRAY = 2, GC_BLACK = 3,  // marked 低2位
  GC_AGE_MASK = 0x7 << 2,
  AGE_NEW = 0 << 2, AGE_SURVIVAL = 1 << 2, AGE_OLD = 2 << 2, AGE_TOUCHED = 3 << 2,
  GC_INTERNED = 1 << 5,   // 字符串在驻留池中（sweep 时需摘除；值不变）
  GC_SEEN = 1 << 6,       // 调试/压测用
  GC_FINALIZED = 1 << 7,  // P4 __del__：已分离入队（无复活语义——再死不二次终结）
};

// ---- 非移动 size-class 分配池（架构优化 §二.3）----
// size<=GC_POOL_MAX 的 GCObject/裸 payload 块从 64KB slab 里分配；**每 slab 自带空闲链与
// bump 游标**，块释放后 slab 一旦变空（nlive==0）立即整页归还 alloc_fn（每类留 1 个备用），
// major 收尾 gc_pool_sweep 清掉全部空 slab——峰值后内存可回落到实际用量附近，而不是等
// "整类空闲"才归还。释放时按"地址二分"定位块所属 slab（每 class 维护按 mem 升序的指针数组，
// 附最近命中缓存）。对象永不搬移 —— CallInfo/Upvalue/栈槽里的裸指针恒有效（与 moving GC 的分界）。
// 大对象仍直接走 alloc_fn；slab 本身也只经 alloc_fn 申请/释放。
constexpr uint32_t GC_POOL_MAX = 512;
constexpr uint32_t GC_POOL_ALIGN = 16;
constexpr uint32_t GC_POOL_CLASSES = GC_POOL_MAX / GC_POOL_ALIGN;  // 32（16..512，步长 16）
constexpr uint32_t GC_POOL_SLAB_BYTES = 64 * 1024;
struct GcPoolSlab {
  GcPoolSlab* next;   // 同 class 全部 slab 链（destroy/统计）
  void* mem;          // slab 内存（alloc_fn 托管）
  void* free_head;    // 本 slab 空闲块链（块首 8B 复用；块 >= 16B）
  uint8_t* bump;      // 本 slab 尚未发放的区间
  uint8_t* bump_end;
  uint32_t bytes;     // slab 字节数
  uint32_t cap;       // 槽数 = bytes / 该 class 块大小
  uint32_t nlive;     // 在用块数（0=空，cap=满）
};
struct GcPoolClass {
  GcPoolSlab* slabs;  // 全部 slab（destroy/统计）
  GcPoolSlab* current;// 快速分配游标（可能已满；满时线性找其它有空槽的 slab）
  GcPoolSlab** sorted;// 按 mem 升序：释放时二分定位块所属 slab
  uint32_t sorted_n, sorted_cap;
  GcPoolSlab* last_hit; // 释放局部性缓存（链序≈分配序）
  uint32_t empty_n;   // nlive==0 的 slab 数（保留至多 1 个备用，其余立即归还）
  uint32_t outstanding;  // 在用块数
};
// 记忆集第一轮在列标志：为 1 ⟺ 这个对象此刻在 gc.remembered[0, rem_n) 里（本轮 minor 还没扫到它）。写屏障据此不去重登记——同一个老容器在两次 minor 之间收一万个新对象，只登记一次。龄位的 TOUCHED 同时表示"在第一轮"和"在第二轮缓冲里"，分不开：2026-11-23 为了让"第二轮待消费的容器又收到新对象"能重新进第一轮，把按 TOUCHED 的去重整个撤了，代价是记忆集里全是重复项、每次 minor 把同一个容器整遍历几万遍（往列表里追加 20 万个字符串要 43 秒）。不变式由三处共同维持：登记成功才置位；minor 的第一轮循环消费时清位；major 的整程清扫给每个幸存对象清位（major 收尾会把两个缓冲整体丢弃，条目对象届时可能已释放，不能回去挨个清）。见 docs/内存管理.md §3.6
constexpr uint16_t GC_REM_T1 = (uint16_t)1 << 8;
constexpr uint16_t GC_HASH_OK = (uint16_t)1 << 9;
// str 表示位（item 5 自适应表示第一步）：全 ASCII 时字节数==码点数，len/s[i] 走 O(1)；
// 非 ASCII 保持 UTF-8 线性扫描（u32str 仍是显式 O(1) 码点通道）。
constexpr uint16_t GC_ASCII = (uint16_t)1 << 10;
// 搬迁 GC 瞬时位（仅 nursery 收集期使用；sweep/收尾必须清理）
constexpr uint16_t GC_FORWARDED = (uint16_t)1 << 11;   // from-space 对象已转发；next 存新址
constexpr uint16_t GC_COPY_PROMOTE = (uint16_t)1 << 12;  // 晋升对象的子图也晋升（避免老→幼边）
// nursery 侧表登记位（minor O(live) 收尾）：=1 ⟺ 对象在 gc.nrs_payload 表里。表项在复制时
// 随转发地址重建；晋升/死亡即出表并清位。复制保持其余位，本位置位/清位由侧表处理点显式维护。
constexpr uint16_t GC_NRS_TRACKED = (uint16_t)1 << 13;
constexpr uint16_t GC_EPOCH_MASK = (uint16_t)3 << 14;    // 标记 epoch（1..3；0=新对象/未标记）
constexpr uint8_t  GC_EPOCH_SHIFT = 14;
inline bool str_is_ascii(const Str* s) { return (s->h.marked & GC_ASCII) != 0; }
// 8 字节块快扫：任一字节高位即非 ASCII。
inline bool str_bytes_are_ascii(const char* p, uint32_t n) {
  uint32_t i = 0;
  for (; i + 8 <= n; i += 8) {
    uint64_t w;
    memcpy(&w, p + i, 8);
    if (w & 0x8080808080808080ull) return false;
  }
  for (; i < n; i++)
    if ((uint8_t)p[i] & 0x80) return false;
  return true;
}
inline bool gc_is_old(GCObject* o) { return (o->marked & GC_AGE_MASK) >= AGE_OLD; }

enum GCPhase : uint8_t { GCS_PAUSE = 0, GCS_PROPAGATE, GCS_ATOMIC, GCS_SWEEP };

// GC 配置：请求值 / 生效值。运行时安全判定优先，生效值可以落后于请求值。
enum GcResizeStatus : uint8_t {
  GCRS_IDLE = 0, GCRS_PENDING, GCRS_APPLIED, GCRS_DEFERRED, GCRS_REJECTED, GCRS_OOM
};
enum GcResizeReason : uint8_t {
  GCRR_NONE = 0, GCRR_MANUAL, GCRR_GROW, GCRR_SHRINK, GCRR_OFF, GCRR_DEFERRED, GCRR_OOM
};

struct GC {
  GCObject* objects;             // 全部对象链：幼年前缀 + 老年代后缀
  GCObject* young_last;          // 幼年前缀的最后一个对象；无幼年 = nullptr
  GCObject* old_head;            // 老年代段首；无老年代 = nullptr（幼年前缀的 next 指向它）
  uint64_t next_uid;             // 稳定身份号（id()/identity hash）：单调递增，跨搬迁不变
  // ---- 惰性 uid 侧表（id()/默认 hash/LRU/插件身份键；GCObject 头不再内联 uid）----
  // 开放寻址 (对象地址 -> uid)：搬迁时改键（gc_obj_uid_move），对象释放时删除；
  // 空槽 o=nullptr，墓碑 o=(GCObject*)1。只在首次请求身份时插入，表规模 ∝ 活身份对象数。
  struct UidEnt { GCObject* o; uint64_t uid; };
  UidEnt* uids; uint32_t uids_cap; uint32_t uids_n; uint32_t uids_tomb;
  // ---- semispace 复制式年轻代（可搬对象专用；不可搬对象仍走 young 前缀 mark-sweep）----
  uint8_t* nrs[2];               // 两片 semispace（懒分配；alloc_fn 托管）
  size_t nrs_cap;                // 每片容量（字节）
  size_t nrs_target;             // 配置目标容量（0=默认 256KiB）
  size_t nrs_used[2];            // 各片 bump 用量（含对齐填充）
  size_t nrs_hwm[2];             // 各片曾经使用高水位（APICHECK 死半区判定；交换不归零）
  size_t nrs_bytes;              // 当前 active 片内对象字节数（统计/阈值）
  uint8_t nrs_active;            // 当前分配片（0/1）
  uint8_t nrs_off;               // 1 = nursery 不可用（分配失败/显式关闭）
  uint8_t nrs_promote_all;       // 本轮 young 收集：所有可达对象直接晋升
  uint8_t copy_promote;          // 正在扫描晋升对象：子对象跟随晋升
  uint8_t copy_need_rem;         // 晋升对象仍持幼年子引用：需登记记忆集
  uint8_t young_child;           // 当前 traverse 的 holder 留下了幼年子对象（记忆集出列判据）
  uint8_t copy_allowed;          // 本次 minor 允许搬迁（exec_depth<=1 且无 native 帧）
  uint16_t exec_depth;           // pylV_execute 嵌套深度（顶层脚本=1；用户回调=2）
  uint16_t move_freeze;          // C++ 引导/宿主临界段：只收集不搬迁
  uint8_t force_move;            // full GC 显式强制搬迁（STW；调用方须遵守精确根契约）
  // ---- M3 opt-in：Immix 年轻代（PYLUA_IMMIX=1；非空即启用）----
  mm::ImmixSpace* immix;
  mm::Allocator* immix_alloc;    // Immix 持有该指针；VM 生命周期内稳定
  GCObject** immix_pinned; uint32_t immix_pinned_n, immix_pinned_cap;
  uint8_t immix_mode;            // 配置请求（env/默认）
  uint8_t immix_pin_overflow;    // 保守 pin 表 OOM：本轮禁止搬迁
  uint8_t immix_no_copy;         // 本轮原址标记（MoveFreeze/no_move）
  size_t immix_chunk_bytes;      // BlockArena 区段大小（0=默认 4 MiB；PYLUA_IMMIX_CHUNK，KiB）
  uint32_t nrs_moved;            // 累计复制到 to-space 次数
  uint32_t nrs_promoted;         // 累计晋升次数
  GCObject** gray; uint32_t gray_n, gray_cap;
  GCObject** remembered; uint32_t rem_n, rem_cap;   // TOUCHED t1（本轮新触碰）
  GCObject** remembered2; uint32_t rem2_n, rem2_cap;  // TOUCHED t2
  // 配套：OLD 容器的新 entry 须重扫至子对象晋升 OLD 为止，单轮会令 SURVIVAL 裸奔
  uint8_t current_white;         // bit0：major 周期开始翻转（白位协议）
  uint8_t mark_epoch;            // 当前 major 标记 epoch（1..3；0 保留给未标记对象）
  uint8_t in_minor;              // 分代 minor 进行中：mark 层跳过 OLD 对象
  size_t total_bytes;            // 活动字节估算
  size_t live_bytes_last_major;
  size_t young_bytes;
  // safepoint 到期阈值（gc_update_thresholds 维护；safepoint 热路径只读）：
  // minor_threshold = max(total_bytes*minor_frac_pct/100, 256KiB)；
  // nursery_trigger = nrs_cap*nursery_fill_pct/100（无 nursery 时为 0）。
  // 总字节在两个 GC 之间只会增长，故阈值滞后只会让回收略微提前（安全侧）。
  size_t minor_threshold;
  size_t nursery_trigger;
  // payload 触发线（gc_update_thresholds 维护）：外置载荷块（bytearray/array/list/dict 数据）
  // 只计入 payload_bytes，不会抬 young_bytes/total_bytes；大载荷短命容器循环若没有这条触发线，
  // 对象头远不足阈值 → 永不回收直至 OOM。取"上次回收后 payload 记账 * (1+minor_frac_pct%)"，
  // 下限 1MiB；payload 在两次 GC 间只增不减，阈值滞后只让回收略提前（安全侧）。
  size_t payload_trigger;
  // payload 记账（P0-2）：容器外置块（list items / dict entries+index / bytearray·array data /
  // instance slots / shape edges / lru slots）的活字节估算。GC 触发用 total+payload 联合判断；
  // 由分配/释放点成对维护，major_finish 用存活对象重算兜底漂移。
  size_t payload_bytes;
  size_t payload_peak;
  size_t live_payload_last_major;
  uint32_t freeze;               // >0: 冻结（编译期）
  uint8_t stress;                // 每次分配做完整回收（压测）
  uint8_t oom;                   // P1-1：防递归位
  uint8_t oom_pending;
  uint8_t guard;
  uint8_t poison;
  // 搬迁陈旧指针检查（APICHECK 专用诊断）：PYLUA_GC_MOVE_CHECK=1 开启。
  // 默认关闭——当前会暴露存量 native 裸局部/槽滞后（408/441/550 类），清零前不进默认门禁。
  uint8_t move_check;
  // 关键区禁 GC 计数：脚本 gc.disable/enable 与宿主 pyl_gc_disable/enable的嵌套层数
  uint8_t user_pause;
  uint8_t arr_flags;
  uint8_t alloc_fail_hard;       // PYLUA_ALLOC_FAIL_HARD 故障注入：置位后 default_alloc 的一切分配恒返 NULL（FAIL_NTH 命中后转持续失败；0=一次性）
  uint8_t pool_off;              // 1 = 关闭 size-class 池（自定义 alloc_fn / 故障注入 VM：保持"每次对象分配都调 alloc_fn"的旧契约）
  uint8_t no_move;               // 1 = 退回非移动 GC（旧只读 mark 插件降级；搬迁阶段生效）
  uint8_t shape_off;             // 1 = 关闭实例 shape 快速模式（PYLUA_NO_SHAPE=1：全走 attrs 字典，语义回退开关）
  long alloc_fail_nth;
  GCObject** co_roots; uint32_t co_roots_n, co_roots_cap;
  uint32_t minor_frac_pct;
  uint32_t stepmul_pct;
  Value* finals; uint32_t finals_n, finals_cap;
  Str* del_str;                   // "__del__" 预解析缓存（gc_mark_roots 显式挂根）
  // ---- nursery 侧表（minor 收 O(live)；替代 from-space 三趟全扫）----
  // 登记点只在"nursery 出生 + 首次需要"：payload=List 离开 inline_items / Dict 首次 rehash /
  // Instance 首次分配 slots / ByteArray·Array 首次分配 data（GC_NRS_TRACKED 去重）；views=
  // MemView 在 nursery 出生（gc_alloc_tmp 统一登记）；finals=类型含 __del__ 的实例在 nursery 出生。
  // 表项在复制式 minor 中按转发地址重建；晋升/死亡即出表。APICHECK 下用 from-space 全扫对拍。
  GCObject** nrs_payload; uint32_t nrs_payload_n, nrs_payload_cap;
  GCObject** nrs_views;   uint32_t nrs_views_n, nrs_views_cap;
  GCObject** nrs_finals;  uint32_t nrs_finals_n, nrs_finals_cap;
  uint32_t nrs_finals_epoch;      // vm.type_dict_epoch 快照；变化 = 类型系统可能改 __del__ → 全扫重建
  size_t old_bytes;
  // ---- 可配置 GC（请求值；运行时安全判定可让生效值落后） ----
  size_t nrs_requested;          // 请求的每侧容量（0=请求关闭）
  size_t nrs_peak;               // 历史峰值（单侧 used 最大）
  uint8_t* nrs_pending[2];       // 预分配的待切换 pair（软应用；空=无）
  size_t nrs_pending_cap;
  uint8_t nrs_pending_disable;   // 1=请求关闭，等待 nursery 清空
  uint8_t nrs_resize_status;     // GcResizeStatus
  uint8_t nrs_resize_reason;     // GcResizeReason（最近一次请求/应用原因）
  uint32_t resize_count;         // 成功安装 pending 的次数
  size_t nrs_survivor_bytes;     // 本轮复制到 to-space 的字节（不含直接晋升）
  // 本轮 minor 的 from/to 视图（to 可指向 pending）
  uint8_t* nrs_from;
  size_t nrs_from_used;
  uint8_t* nrs_to;
  size_t nrs_to_cap;
  size_t nrs_to_used;
  uint8_t nrs_to_is_pending;
  // 老年代软上限与触发比例
  size_t old_limit_bytes;        // 0=不限
  uint32_t old_limit_hits;
  uint8_t old_limit_armed;
  uint32_t nursery_fill_pct;     // 默认 90
  uint32_t major_growth_pct;     // 默认 200
  uint32_t major_min_minors;     // 默认 16
  size_t major_min_bytes;        // 默认 1 MiB
  size_t large_obj_max;          // 单对象进 nursery 上限；随尺寸重算
  uint8_t nursery_auto;          // 1=按存活率自动扩缩
  uint32_t auto_low_streak;
  uint32_t auto_last_resize_minor;
  const GCObject** guard_snap;   // 护栏周期快照
  uint32_t guard_snap_n, guard_snap_cap;  // 非平凡析构成员；回收入口重建，二分查
  uint32_t minor_count;          // 累计 GC 次数（诊断/trace 用）
  uint32_t co_scanned;           // P1-4：协程栈重扫次数
  uint32_t co_skipped;           // P1-4：挂起协程跳扫次数（上次扫描后无幼年引用且未运行）
  uint32_t minor_since_major;    // 上次 major 之后的 minor 次数（自动 major 触发阈值）
  // 增量 major
  uint8_t phase;                 // GCPhase：PAUSE=空闲
  GCObject* sweep_list;          // SWEEP 待扫链（与 g.objects 分离：清扫期新分配留主链，互不干扰）
  GCObject* sweep_cur;           // SWEEP 游标（null=完；诊断用）
  GCObject** sweep_link;         // 游标前驱链指针（保留字段，增量实现用 sweep_list 头消费）
  size_t sweep_nrs0;             // 进入 SWEEP 时的 nursery 字节（total_bytes 清零后收尾补记账）
  size_t step_debt;              // 分配债：步进预算来源（分配字节×步率）
  size_t young_seen;             // 上次 gc_check 的 young 快照（债增量）
  GcPoolClass pool[GC_POOL_CLASSES];  // size-class 分配池（calloc 零初始化=空池）
};

// ---- VM ----
// 字符串构建器（先于 VM 声明；VM 持有 traceback 缓冲）P1-2
struct StrBuf {
  char* p; uint32_t len, cap;
  StrBuf* next_active;   // 活动登记链（未登记= nullptr）
  jmp_buf* owner;        // 登记时的 vm.recover——清理只认本层
  // 不抛错扩容：nofail=1 时 need 直接走 alloc_fn，失败只置 failed、put/putc1 丢弃写入——绝不 pyl_error。
  uint8_t nofail, failed;
  void init() { p = nullptr; len = cap = 0; next_active = nullptr; owner = nullptr;
                nofail = failed = 0; }
  void need(VM& vm, uint32_t n);
  void put(VM& vm, const char* s, uint32_t n);
  void putc1(VM& vm, char c);
  void printfmt(VM& vm, const char* fmt, ...);
  Str* finish(VM& vm, bool intern = false);
  void free_buf(VM& vm);
};

struct ResumeFrame {
  jmp_buf jb; ResumeFrame* prev; uint32_t native_depth;
  Coroutine* co; Coroutine* caller;   // setjmp 语义要求：跨 longjmp 读取的局部放内存
  // 精确根水位：恢复者协程的 roots_n，在 setjmp 之前写入；longjmp 落点恢复。
  uint32_t roots_n0;
};

// 内联 resume 边界：for/FORITER 消费**已启动**的纯脚本生成器时
struct InlineResume {
  InlineResume* prev;      // 外层内联（嵌套 for 消费生成器 LIFO）
  ResumeFrame rf;          // 伪 ResumeFrame：jb 不用，仅 native_depth/co/caller/roots 语义
  Coroutine* gen;          // 被内联的生成器
  Instruction* caller_pc;  // 调用方 FORITER/FORLOOP 执行时的 pc（已指向紧随的 JMP exit）
  uint8_t reg;             // 调用方接收槽（命中写 R[reg]）
  uint32_t gen_roots_n0;   // 生成器进入内联时的 roots_n：yield/耗尽时收口
};

// 禁 GC 守卫的登记项：记"入栈时的计数"与登记时的恢复点（只用于诊断）。
struct GcPauseRec { jmp_buf* owner; uint32_t pause0; };

enum Rid : uint8_t {
  RID_EQ, RID_NE, RID_LT, RID_LE, RID_GT, RID_GE,
  RID_HASH, RID_STR, RID_REPR, RID_ITER, RID_NEXT, RID_LEN, RID_BOOL, RID_CALL,
  RID_GETITEM, RID_SETITEM, RID_DELITEM, RID_CONTAINS,
  RID_INIT, RID_NEW, RID_GETATTR, RID_CLASS, RID_DICT,
  RID_ADD, RID_SUB, RID_MUL, RID_TRUEDIV, RID_FLOORDIV, RID_MOD, RID_POW,
  RID_BAND, RID_BOR, RID_BXOR, RID_LSHIFT, RID_RSHIFT,
  RID_RADD, RID_RSUB, RID_RMUL, RID_RTRUEDIV, RID_RFLOORDIV, RID_RMOD, RID_RPOW,
  RID_RAND, RID_ROR, RID_RXOR, RID_RLSHIFT, RID_RRSHIFT,
  RID_IADD, RID_ISUB, RID_IMUL, RID_ITRUEDIV, RID_IFLOORDIV, RID_IMOD, RID_IPOW,
  RID_IAND, RID_IOR, RID_IXOR, RID_ILSHIFT, RID_IRSHIFT,
  // 少量高频"非协议"名字（追加在尾部：既有编号不变）
  RID_FORMAT, RID_TRACEBACK, RID_NAME, RID_MODULE, RID_INDEX,
  RID_COUNT
};

struct VM {
  // ================= 热区（解释器每指令/每调用/GC 快判读取）=================
  // 分配器
  void* (*alloc_fn)(void* ud, void* ptr, size_t osize, size_t nsize);
  void* alloc_ud;
  // 调试热判标志（指令/调用/返回路径高频读取）
  uint8_t mon_active;        // 任一 tool 有全局/局部事件（指令头快判）
  uint8_t mon_frames;        // 帧缓存非空（弹帧失效快判）
  uint8_t mon_any;           // mon_active || mon_frames（调用/返回点合并快判）
  // IC 代际（每次 IC 命中校验）：与 mon 标志同线，避免被 64KiB 级数组挤到远处
  uint8_t ic_epoch;              // IC 填充代际（0=空；仅 255 回绕时整体清空，搬迁不再变）
  uint16_t ic_addr_epoch;        // IC 地址键代际：对象搬迁/清扫释放后递增（旧地址键整批失效）
  uint32_t type_dict_epoch;
  GC gc;
  // 字符串驻留池
  Str** strtab; uint32_t strtab_cap, strtab_used;
  // 执行状态（co 每指令读）
  Coroutine* co;
  CallInfo* free_cis;
  Upvalue* open_upvals;
  // 错误通道
  Value err; uint8_t err_pending;
  jmp_buf* recover;              // pylD_throw 目标（execute 内）
  jmp_buf* recover_saved;        // execute 外层 recover（YIELD 弹帧时恢复用——防悬空）
  // 世界
  Dict* builtins;
  Dict* modules;
  // 高频字面名/基础类型（pyl_rstr、构造与调用分派常读）
  Str* reserved[RID_COUNT];
  Type* prim_types[PK_MAX];
  Dict* method_tables[PK_MAX];   // str/list/dict/tuple/range... 方法表
  Type* exc_types[EXC_KIND_COUNT];
  Type* frozenset_type;             // frozenset 的 Type 对象（与 set 同 PK_SET）
  Type* object_type;
  // decimal：当前 Context（T_DECCTX）+ 9 个信号异常类（脚本 decimal.pyl 经_decimal._use_exceptions 注册——值存此保 pyl_arith 隐式 context 路径零 dict 查找；根扫描各挂一行/一圈）
  Value dec_ctx;
  Value dec_exc[9];
  FILE* out, *errout;
  FILE* in;
  // weakref：per-VM 弱引用挂链（gc_clear_weakrefs 遍历；free 钩子摘除）
  WeakRef* weak_head;
  Value* weak_pending;              // 待 drain 的 (callback, referent) 对
  uint32_t weak_pending_n, weak_pending_cap;  // drain 前恒无回收窗口（gc_check/gc_full 入口先 drain）
  void* prof;
  // 协程机制（生成器切换常读）
  ResumeFrame* resume_top;
  uint32_t native_depth;         // pyl_call 嵌套深度（跨 native yield 守卫）
  InlineResume* inl_top;
  uint32_t inl_n;
  uint32_t call_depth_max;
  uint32_t cmp_depth;            // pyl_eq / pyl_cmp / pyl_hash 容器递归深度护栏
                                  // 调用尾闸门据此判定——采样以安全点为节拍，启用期不得跳过
  // ================= 温区（宿主/诊断/调试/生命周期；非指令级热路径）=================
  Coroutine main_co;             // 主协程（216B；vm.co 热指针与本体分离）
  void* aio_state;                  // 异步 socket 底座（core/aio.cpp pimpl；per-VM 懒建；vm_destroy 释放）
  uint8_t aio_loop_running;         // v6：事件循环运行标志（aio_running 槽读取）
  PluginObj* ext_self;              // v6：当前分发的插件对象（hooks 分发期设置；落点/异常恢复时清空）
  void* zip_state;
  // loadlib：当前插件调用的帧上下文（ext_trampoline 进入时保存旧值并设置、返回时恢复——嵌套"插件→pcall→脚本→插件"自然形成栈式切换；api->arg/nargs/kwarg的数据源。钩子分发（hooks->getattr）不在 trampoline 内——其中禁用这三个 api）
  uint32_t ext_args_base;
  int32_t  ext_nargs;
  Dict*    ext_kw;
  char* script_dir;                 // import 查找序根（sys.path[0] 语义；malloc；spawn 时子 VM 继承）
  char scratch[2][96];           // 类型名等临时缓冲
  uint8_t scratch_i;
  StrBuf tb;                     // traceback 收集缓冲
  StrBuf* active_sbs;         // P1-2：活动 StrBuf 登记链头（异常出口确定性清理）
  JmpCleanup* cxx_cleanups;   // H14：C++ 容器/句柄 longjmp 确定性清理链
  // 诊断回显缓存（unwind 首帧源码行；同文件反复报错免重复 IO——vm_destroy 释放）
  Str* diag_cache_path;
  char* diag_cache_buf;
  uint32_t diag_cache_len;
  // IC 侧表分配失败的哑槽：ics_at 每次取用整体清零——valid=0 恒未命中（走慢路径；慢路径回填写入哑槽无害）。
  ICSlot ic_scratch;
  // 预置 MemoryError 单例：prelude 异常类就绪后由 rt_run_prelude 建、gc_mark_roots 挂根
  Value mem_err; size_t oom_size;
  // 重入序号：进入脚本执行（pylV_execute）与各回收入口（gc_check/gc_minor/gc_full）时自增。
  uint32_t reentry_seq;
  // 精确根：keep 表已删除。分配默认不入根；跨 safepoint 的活值必须落在
  // Coroutine::stack[0, stack_top)（解释器寄存器/实参）或 Coroutine::roots[0, roots_n)
  // （native HandleScope）。GC 只在显式 safepoint 触发（见 gc_safepoint/pyl_gc_poll）。
  // 元类 __call__ 默认实现的一次性跳过标记（typing 轮 3c）
  Value meta_call_skip;        // VAL_UNDEF = 无标记
  // 禁 GC 守卫的登记栈：pauses[0, pause_n)，栈顶是最近进入的守卫。按需分配（第一次 GcPause 才分配），走 vm.alloc_fn（vm_destroy 释放）
  GcPauseRec* pauses; uint32_t pause_n, pause_cap;
  uint32_t no_gc_depth;  // NoGCGuard 嵌套深度（APICHECK 断言用；Release 不增不减）
  // NotImplemented 单例
  Value not_impl;
  // ---- per-VM 状态 ----
  uint64_t rng_state;   // random 内核状态（xorshift64*；每 VM 独立）
  void* ext_states;     // 插件私有状态链（.pil 经 api->vm_state_get/set；vm_destroy 释放）
  uint32_t recursion_limit;  // sys.get/setrecursionlimit（记录用；栈上限仍由 PYL_MAX_STACK 把守）
  Value last_exc;            // 最近一次被捕获的异常（sys.exc_info / traceback 现状快照）
  int exit_code;             // 未捕获 SystemExit 的退出码（pyl_run_function 设置）
  uint8_t exit_requested;    // 1 = 本次顶层运行因未捕获 SystemExit 结束（REPL 据此退出）
  // ---- 调试体系：监控状态（懒建；GC 对象 T_MONITOR） ----
  MonitorState* mon;
  uint8_t mon_reraise;       // 下一条 RAISE 落点按 RERAISE 事件分发（RERAISE 指令置位）
  uint32_t mon_next_id;      // 调试帧 id 分配器（帧缓存的稳定键）
  uint8_t mon_throw;         // 下一次异常落点按 PY_THROW 分发（生成器 throw/close 注入）
  // ---- ABI v5：插件对象类型身份与 GC mark ----
  PluginTypeNode* plugin_types;   // per-VM 插件类型缓存链（runtime.cpp 建；gc_mark_roots 挂根；vm_destroy 释放节点）
  PluginObj* plugin_mark_head;    // 带 mark 钩子的 T_PLUGIN 链（minor 强制重扫；free 时摘除）
  // ---- ABI v7 插件根作用域（roots_mark/push/release）----
  // 插件分发入口（ext_trampoline / pyl_ext_plugin_call / invoke_ext_cb）把 ext_roots_floor
  // 设为入口时的 roots_n；roots_release 把 mark 夹紧到该下限，防止插件越权释放宿主根。
  // 单线程 VM：根栈仅 owner 线程读写，无锁、无原子。
  uint32_t ext_roots_floor;
  // ---- ABI v8 句柄表 ----
  // 临时句柄是 native/插件入口帧内的栈：入口记 abi_temp_n，返回/长跳落点截断。
  // 持久句柄独立空闲链，跨调用存活，由插件显式 release（或对象 free 释放）。
  // 两表都是 GC 根；扫描顺序先临时后持久，搬迁就地写回 AbiHandle::v。
  AbiHandle* abi_temp; uint32_t abi_temp_n, abi_temp_cap;
  AbiHandle* abi_perm; uint32_t abi_perm_n, abi_perm_cap, abi_perm_free;
  uint32_t abi_temp_floor;   // 当前恢复边界（pyl_land_recover 把临时表截到这里）
  uint32_t abi_roots_n;      // v8 roots_* 兼容计数（句柄本身是根；此计数仅维持旧作用域语义）
  uint32_t abi_roots_floor;
  // ---- LocalPin：native/host 局部 Value 的自动搬迁根 ----
  // 单线程 VM：侵入链 + 计数水位，无锁。每个 LocalPin 把 &局部Value 挂进链；GC 根扫描
  // 对该槽执行 gc_mark_value（搬迁就地写回，局部变量随之更新）。longjmp 落点按入口计数
  // 水位批量摘除被抛弃帧的节点（pyl_localpin_land），故节点必须是栈对象且不得跨其局部
  // 变量的生命周期。LocalPin 必须声明在受保护调用之前、并在其返回后仍存活。
  // 链节点类型是 POD PinNode：LocalPin 派生自它（RAII 析构），调度循环用裸 PinNode +
  // pin_node_attach/detach（无析构——铁律；正常出口显式摘链，longjmp 由水位摘除）。
  PinNode* local_pins;
  uint32_t local_pin_n;
  // P0-3 回退开关：1 = 恢复旧口径（≤40B 一律自动驻留）；0 = 只驻留标识符形短串。
  uint8_t str_intern_all;
  // 空元组单例：`()` / `pyl_new_tuple(vm, nullptr, 0)` / OP_NEWTUPLE 0 共用同一只读对象
  // （CPython 同型）。old 出生（永不搬迁）：C 侧裸指针稳定，GC 根扫描挂根。
  Tuple* empty_tuple;
  // ================= 冷区（大数组置于尾部：避免把热字段挤出早期 cache line）=================
  Value compile_roots[256];
  uint32_t compile_roots_n;
  InlineResume inl_pool[16];
  Str* small_int_strs[8208];
  uint32_t small_int_strs_hi;  // 已用槽上界（-16..8191 缓存；GC 根扫描只扫 [0,hi)）
  U32Str* small_cp_strs[128];  // 0..127 单码点 u32str 缓存（迭代/下标免分配；GC 根扫描只扫 [0,hi)）
  uint32_t small_cp_strs_hi;
  // ASCII 单字符常驻单例（0..127）：迭代/下标/字面量共用同一对象，身份永久稳定（GC 根，永不回收）。
  // 与 small_cp_strs 同型；pyl_str_new 与 pyl_str_raw 两个创建入口都查此表，避免非规范副本。
  Str* small_char_strs[128];
  uint32_t small_char_strs_hi;
};

// ---- 核心 API（对象构造 / 值语义） ----
// native 函数/插件回调执行期禁止搬迁（长跳转跳过析构时计数泄漏只会更保守，安全）。
VM*   vm_create(void* (*alloc_fn)(void*, void*, size_t, size_t) = nullptr, void* alloc_ud = nullptr);
void  vm_destroy(VM* vm);
// NotImplemented 判定：dunder 返回值是否为 NotImplemented 单例（prelude 未跑恒假）
inline bool v_is_notimpl(VM& vm, Value v) { return v_is_ptr(vm.not_impl) && v == vm.not_impl; }
void  vm_bootstrap(VM& vm);                    // 方法表 + 标准库 + prelude（runtime.cpp）
void* gc_alloc(VM& vm, TypeTag tt, size_t size);        // 未根分配：产物必须写入栈槽/HandleScope
void* gc_alloc_tmp(VM& vm, TypeTag tt, size_t size);    // 同 gc_alloc；_tmp 仅表达“立即写回”意图
void* gc_alloc_old(VM& vm, TypeTag tt, size_t size);    // 非移动老年代出生（长期裸指针缓存对象）
// nursery 侧表登记（见 GC 字段注释）：payload 由各外置载荷分配点在 nursery 出生对象上调用
// （内部 GC_NRS_TRACKED 去重，可重复调用）；finalizer 由实例创建点在 type 赋值后调用。
void  gc_nrs_track_payload(VM& vm, GCObject* o);
void  gc_nrs_track_finalizer(VM& vm, Instance* in);
// ---- ABI v8 句柄（src/runtime/handles.cpp） ----
// 临时句柄：从 v 造一个当前 native/插件帧拥有的句柄；立即数原样返回。
pyl_value abi_handle_temp(VM& vm, Value v);
// 持久句柄：跨调用存活，需 abi_handle_release；v 为对象时分配，否则原样返回。
pyl_value abi_handle_perm(VM& vm, Value v);
pyl_value abi_handle_retain(VM& vm, pyl_value h);
// 解码：句柄校验代际/范围；立即数原样返回；陈旧句柄抛 RuntimeError。
Value     abi_handle_get(VM& vm, pyl_value h);
// 把槽里的临时句柄升级为持久句柄（不改立即数/已持久）；返回 1 表示发生升级。
int       abi_handle_retain_slot(VM& vm, pyl_value* slot);
void      abi_handle_release(VM& vm, pyl_value h);
int       abi_handle_same(VM& vm, pyl_value a, pyl_value b);
uint64_t  abi_handle_identity(VM& vm, pyl_value h);
// 入口帧：返回当前临时表水位；释放到该水位（含代际推进）。
uint32_t  abi_frame_mark(VM& vm);
void      abi_frame_release(VM& vm, uint32_t mark);
void      abi_handles_destroy(VM& vm);
void      gc_mark_abi_handles(VM& vm);
void  gc_barrier_slow(VM& vm, GCObject* holder, GCObject* child);  // 写屏障慢路径
// GCS_SWEEP 期间 pyl_str_new 从 strtab 命中垂死驻留串：原地标黑（本轮豁免清扫）。
// 清扫只按 mark_epoch 着色判死，不复活就会被本轮释放——返回给脚本的指针立即悬垂。
void  gc_revive_interned_str(VM& vm, Str* s);
// 惰性稳定身份号（id()/默认 hash/identity）：首次调用分配，单调唯一、跨搬迁不变。
// 对象释放时侧表项删除（新对象不会继承旧 uid）；无 GC 点/不重入，表扩容失败抛 MemoryError。
uint64_t gc_obj_uid(VM& vm, GCObject* o);
// 只读身份查询（不分配/不重入）：回滚析构等 unwind 路径专用。未登记返回 0。
uint64_t gc_obj_uid_peek(VM& vm, GCObject* o);
// 对象是否在 nursery（Immix 或 semispace）。
bool gc_immix_owns(VM& vm, const void* p);
// gc.stats：Immix 对象不在 objects 链/半区缓冲里，按块遍历计数。
uint32_t gc_immix_object_count(VM& vm);
inline bool gc_is_nursery_object(VM& vm, GCObject* o) {
  GC& g = vm.gc;
  uint8_t* p = (uint8_t*)o;
  if (g.immix && gc_immix_owns(vm, p)) return true;
  if (g.nrs_from) {
    if (p >= g.nrs_from && p < g.nrs_from + g.nrs_from_used) return true;
  } else if (g.nrs[0]) {
    uint8_t a = g.nrs_active;
    if (p >= g.nrs[a] && p < g.nrs[a] + g.nrs_used[a]) return true;
  }
  if (g.nrs_to) {
    if (p >= g.nrs_to && p < g.nrs_to + g.nrs_to_used) return true;
  } else if (g.nrs[0]) {
    uint8_t t = g.nrs_active ^ 1;
    if (p >= g.nrs[t] && p < g.nrs[t] + g.nrs_used[t]) return true;
  }
  return false;
}
inline void gc_barrier(VM& vm, GCObject* holder, Value v) {        // 容器写入屏障（内联快判）
  if (!v_is_ptr(v)) return;
  if (vm.gc.phase == GCS_PROPAGATE) { gc_barrier_slow(vm, holder, v_ptr(v)); return; }
  if (gc_is_old(holder)) {                 // 老年代 holder（常见）：快判不进函数
    if (gc_is_old(v_ptr(v))) return;       // 老→老边无需登记
    if (holder->marked & GC_REM_T1) return;
    gc_barrier_slow(vm, holder, v_ptr(v));
    return;
  }
  // 非老年代 holder：nursery 内的随复制/遍历一起处理，无需登记；g.objects 上的年轻非搬
  // 对象（PROPAGATE 期新建的 Type/Module/…、待扫对象）必须登记，否则下一轮 minor 不会
  // 从老 holder 反向遍历到它，它持有的年轻子对象会被误收。
  if (gc_is_nursery_object(vm, holder)) return;
  if (gc_is_old(v_ptr(v))) return;
  if (holder->marked & GC_REM_T1) return;
  gc_barrier_slow(vm, holder, v_ptr(v));
}
// payload 字节记账（P0-2）：分配/释放点成对调用；释放按已知块大小扣减，负值夹到 0（防漂移下溢）。
inline void gc_payload_add(VM& vm, size_t n) {
  GC& g = vm.gc;
  g.payload_bytes += n;
  if (g.payload_bytes > g.payload_peak) g.payload_peak = g.payload_bytes;
}
inline void gc_payload_sub(VM& vm, size_t n) {
  GC& g = vm.gc;
  g.payload_bytes = (n <= g.payload_bytes) ? g.payload_bytes - n : 0;
}
// 内部回收检查：只允许 gc_safepoint / pyl_gc_poll 调用（tools/safepoint_check.py 执法）。
void  gc_check(VM& vm);
// safepoint 到期快判（内联热路径）：阈值/触发条件由 GC 侧（gc_update_thresholds）维护。
// 只有"确实可能需要回收"时才跨 TU 调用 gc_check；冻结/关键区直接跳过（恢复后下个 safepoint 补）。
// 必须保留的条件：minor 阈值/nursery 填充（WIP 的 gc_minor_due 同源）、增量 major 周期、
// OOM 补救、finalizer/weak 待 drain、profiler 采样、pending nursery 安装/关闭、老年代软上限。
inline bool gc_due(VM& vm) {
  GC& g = vm.gc;
  if (g.freeze || g.user_pause) return false;
  if (g.young_bytes > g.minor_threshold) return true;
  if (g.nursery_trigger && g.nrs[0] &&
      g.nrs_used[g.nrs_active] >= g.nursery_trigger) return true;
  if (g.payload_bytes > g.payload_trigger) return true;
  if (g.phase != GCS_PAUSE || g.stress || g.oom_pending) return true;
  if (g.finals_n || vm.weak_pending_n || vm.prof) return true;
  // pending 安装/关闭只在空 nursery 上能完成；非空时由下一次 minor 承接，
  // 否则每个 safepoint 都会跨 TU 进 gc_check 空转。
  if ((g.nrs_pending[0] || g.nrs_pending_disable) &&
      (!g.nrs[0] || g.nrs_used[g.nrs_active] == 0))
    return true;
  if (g.old_limit_bytes && g.old_limit_armed && g.old_bytes >= g.old_limit_bytes)
    return true;
  return false;
}
// 显式 safepoint：解释器重入/分配 handler 尾部（gc_safepoint_blocked）、回边 poll、
// 旧字节码 OP_SAFEPOINT 与 native 长循环共用的唯一 GC 入口。
inline void gc_safepoint(VM& vm) { if (gc_due(vm)) gc_check(vm); }
// 阈值重算（配置变更/总字节变化后调用；只读热路径不调用）。
void  gc_update_thresholds(VM& vm);
// native/宿主长循环轮询：每 N 次迭代调用一次；语义等同 gc_safepoint。
void  pyl_gc_poll(VM& vm);
void  gc_full(VM& vm);                         // 完整 STW 回收（显式 gc.collect 仍可直接调用）
void  gc_minor(VM& vm);
// ---- GC 配置（软设置：请求值；生效值由运行时安全判定决定） ----
bool     pyl_gc_set_nursery(VM& vm, size_t bytes);   // false=硬禁用或预分配失败
size_t   pyl_gc_get_nursery(const VM& vm);
void     pyl_gc_set_nursery_fill(VM& vm, uint32_t pct);
uint32_t pyl_gc_get_nursery_fill(const VM& vm);
void     pyl_gc_set_minor_pct(VM& vm, uint32_t pct);
uint32_t pyl_gc_get_minor_pct(const VM& vm);
void     pyl_gc_set_stepmul_pct(VM& vm, uint32_t pct);
uint32_t pyl_gc_get_stepmul_pct(const VM& vm);
void     pyl_gc_set_old_limit(VM& vm, size_t bytes);
size_t   pyl_gc_get_old_limit(const VM& vm);
void     pyl_gc_set_major_policy(VM& vm, uint32_t growth_pct, uint32_t min_minors, size_t min_bytes);
void     pyl_gc_get_major_policy(const VM& vm, uint32_t* growth_pct, uint32_t* min_minors, size_t* min_bytes);
void     pyl_gc_set_nursery_auto(VM& vm, bool on);
bool     pyl_gc_get_nursery_auto(const VM& vm);
// APICHECK：值地址有效性（死 semispace / poison / tt 越界）。release 编译为空。
#ifdef PYLUA_APICHECK
void gc_apicheck_value(VM& vm, Value v, const char* where, const void* slot = nullptr);
void gc_apicheck_note_caller(const void* p);  // 诊断：记录 API 入口的调用点返回地址（abort 时回显）
const void* gc_apicheck_last_caller();
#define PYL_APICHECK_VALUE(vm_, v_, where_) gc_apicheck_value((vm_), (v_), (where_))
#else
#define PYL_APICHECK_VALUE(vm_, v_, where_) ((void)0)
#endif
void  gc_free_payload(VM& vm, GCObject* o);    // 释放子结构
void  gc_free_all(VM& vm);                     // 全清（vm_destroy；内联第三循环已并入）
void  gc_pool_destroy(VM& vm);                 // vm_destroy：归还全部 size-class slab（先 gc_free_all）
// payload 裸块分配（P1-5）：size<=GC_POOL_MAX 走 size-class 池，否则回退 alloc_fn；
// checked 版失败置 oom_pending 并抛 MemoryError。grow 在池内用"新块+拷贝+归还旧块"，
// 非池块保持 realloc 语义（自定义分配器/大块的观察面与计数不变）。
void* gc_block_alloc(VM& vm, size_t size);
void  gc_block_free(VM& vm, void* p, size_t size);
void* gc_block_grow(VM& vm, void* p, size_t oldsz, size_t newsz);
void* gc_block_alloc_checked(VM& vm, size_t size);
void* gc_block_grow_checked(VM& vm, void* p, size_t oldsz, size_t newsz);
void  gc_pool_sweep(VM& vm);                   // major 收尾：归还全部空 slab（nlive==0）
// weakref：清除/回调 drain——gc.cpp 内部供 gc_minor/major_atomic/gc_check/gc_full
void  gc_clear_weakrefs(VM& vm, bool minor);   // propagate 后 sweep 前：死 referent 清空+复活
void  gc_drain_weak_callbacks(VM& vm);         // gc_check/gc_full 入口：cb(referent)（freeze 守卫）
void  gc_track_coroutine(VM& vm, GCObject* co);
void  gc_drain_finalizers(VM& vm);
// cProfile 采样器：gc_check 安全点采样顶帧 proto 名直方图
void  prof_sample(VM& vm);                     // gc_check 入口调用（enabled 时轻量）
void  prof_destroy(VM& vm);                    // vm_destroy：释放 prof 状态
// TypeTag 注册表：traverse/free_payload 按类型注册表分派——每个TypeTag 必须显式注册（标量/无资源类型注册共享 no-op）
typedef void (*GcTraverseFn)(VM&, GCObject*);  // 遍历子引用（经 gc_mark_value 回灰）
typedef void (*GcFreeFn)(VM&, GCObject*);      // 释放裸资源（经 gc_pf_free；契约同 free_payload 碑）
void  gc_register_type(TypeTag tt, const char* name, GcTraverseFn trav, GcFreeFn fre);
int   gc_registry_missing(char* buf, int cap); // 未注册 tag 数（0=完整；buf 可 null，单测/调试用）
// 注册表进程级一次性初始化：vm_create 在首次 gc_alloc 之前调用（此后分配热路径免逐次守卫检查）。
void  gc_registry_init();

Str*  pyl_str_new(VM& vm, const char* p, uint32_t n, bool intern = false);
Str*  pyl_str_raw(VM& vm, const char* p, uint32_t n);  // 运行期临时串：不驻留
void  strtab_remove(VM& vm, Str* s);          // GC sweep 时摘除驻留串
inline Str* pyl_str_c(VM& vm, const char* s) { return pyl_str_new(vm, s, (uint32_t)strlen(s), true); }
const char* pyl_rid_name(Rid rid);  // Rid→字面名（string.cpp 名表；B1 驻留缓存用）
inline Str* pyl_rstr(VM& vm, Rid rid) {
  Str* s = vm.reserved[rid];
  if (!s) {
    s = pyl_str_c(vm, pyl_rid_name(rid));
    vm.reserved[rid] = s;
  }
  return s;
}
Str*  pyl_str_fmt(VM& vm, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
// 码点计数 / 码点下标→字节偏移。
uint32_t pyl_str_cplen(Str* s);
uint32_t pyl_str_cp_to_byte(Str* s, uint32_t cps);
// ---------------- u32str ----
// UTF-32 码点串：与 str 文本等价（同文本 == / hash 一致），str(u)·u32str(s) 互转
inline bool v_is_u32str(Value v) { return v_is_ptr(v) && v_ptr(v)->tt == T_U32STR; }
U32Str* pyl_new_u32str(VM& vm, const uint32_t* cps, uint32_t n);       // 码点数组 → u32str（n=0 时 cps 可空）
// 两段式构造（方法体"先定长分配后填充"用；两步之间不得有分配/重入点——分配即无根对象，len/hash 先清零：半建窗内任何读取见空串）。
U32Str* pyl_u32str_alloc(VM& vm, uint64_t n);                          // 分配（data 未填）
void    pyl_u32str_finalize(U32Str* u, uint32_t n);                    // 收尾：len=n + hash（UTF-8 字节 FNV）
U32Str* pyl_u32str_from_str(VM& vm, Str* s);                            // str → u32str（容错解码，同 len(s)/s[i] 口径）
Str*    pyl_u32str_to_str(VM& vm, U32Str* u);                           // u32str → str（新建非驻留 Str；hash 同值）
U32Str* pyl_u32str_char(VM& vm, uint32_t cp);                           // 单码点 u32str（0..127 走 VM 缓存）
uint32_t u32str_utf8_byte_len(U32Str* u);                               // UTF-8 字节数（现算，不缓存）
bool    pyl_codec_is_utf8(const Str* enc);                              // codec：编码名归一后是否 UTF-8
U32Str* pyl_u32str_concat(VM& vm, U32Str* a, U32Str* b);                // u + u
U32Str* pyl_u32str_concat_mix(VM& vm, Value a, Value b);                // u + s / s + u（提升）
U32Str* pyl_u32str_repeat(VM& vm, U32Str* u, int64_t n);                // u * n（n ≤ 0 → 空）
U32Str* pyl_u32str_slice(VM& vm, U32Str* u, int64_t lo, int64_t hi, int64_t st);  // u[lo:hi:st]（已钳位边界）
bool    u32str_eq_str(U32Str* u, Str* s);                               // 文本等价（零分配：str 侧流式解码）
int     u32str_cmp(U32Str* a, U32Str* b);                               // 码点序：-1/0/1
int     u32str_cmp_str(U32Str* u, Str* s);                              // 码点序：-1/0/1
bool    u32str_contains(U32Str* hay, const uint32_t* ne, uint32_t nn);  // 子串（针 = 码点数组）
bool    u32str_contains_strneedle(VM& vm, U32Str* hay, Str* ne);        // "s" in u
bool    u32str_in_str(Str* hay, U32Str* ne);                            // u in "s"（零分配）
// str → 码点数组解码（容错，同 from_str 口径；cap 为槽位数，返回写入个数，不越界）
uint32_t u32_decode_str(Str* s, uint32_t* out, uint32_t cap);
constexpr uint32_t U32_STACK_CPS = 64;  // 文本实参归一的栈缓冲容量（码点）：超长 str 实参落临时对象
Value   u32str_ctor(VM& vm, uint32_t args_base, int nargs, Dict* kw);   // u32str(...) 构造承接
void    rt_register_u32str_methods(VM& vm);                             // 方法表（runtime/u32str_methods.cpp）
void    reg_method(VM& vm, PrimKind k, const char* name, NativeFn fn);  // 方法表登记（methods.cpp）
// 建.Native 并登记进任意 Dict（builtins/模块 globals/类字典…）
Native* pyl_reg_native(VM& vm, Dict* target, const char* name, NativeFn fn, void* user = nullptr);
// 抛模块级异常类实例：类从 vm.modules[mod].globals[cls] 取，调用 cls(msg) 后 pyl_throw
[[noreturn]] void pyl_throw_module_exc(VM& vm, const char* mod, const char* cls,
                                       const char* fallback_fmt, const char* msg,
                                       const char* exc_msg = nullptr);
// str.format 核心（methods.cpp；u32str.format 经 to_str 复用同一语法）
Str*    str_format_impl(VM& vm, Str* fmt, uint32_t args_base, int nargs, Dict* kw);
// find 族 start/end 取参 + 切片钳位（n = 主单位长度）
void    find_window_args(VM& vm, uint32_t args_base, int nargs, int64_t n,
                         const char* who, int64_t* st, int64_t* en);
int64_t arg_maxsplit(VM& vm, uint32_t args_base, int nargs, int which);
// encode/decode 公共取参：encoding/errors 位置 + kw 双通道（methods.cpp；str/u32str/bytes 共用）
void    codec_args(VM& vm, uint32_t args_base, int nargs, Dict* kw,
                   Str* self_name, Str** enc, Str** errs);
inline uint32_t str_hash(const char* p, uint32_t n) {
  uint64_t h = 1469598103934665603ull;
  for (uint32_t i = 0; i < n; i++) { h ^= (uint8_t)p[i]; h *= 1099511628211ull; }
  return (uint32_t)(h ^ (h >> 32));
}
// 惰性哈希取值：flag 未置则现算并置。
inline uint32_t str_hash_lazy(Str* s) {
  if (!(s->h.marked & GC_HASH_OK)) {
    s->hash = str_hash(s->data, s->len);
    s->h.marked |= GC_HASH_OK;
  }
  return s->hash;
}
inline uint32_t bytes_hash_lazy(Bytes* b) {
  if (!(b->h.marked & GC_HASH_OK)) {
    b->hash = str_hash(b->data, b->len);
    b->h.marked |= GC_HASH_OK;
  }
  return b->hash;
}
inline bool str_eq(Str* a, Str* b) {
  if (a == b) return true;
  if (a->len != b->len) return false;
  return memcmp(a->data, b->data, a->len) == 0;
}

Value pyl_int(VM& vm, int64_t i);              // int48 快路径，溢出走堆 Int64
Value pyl_float(VM& vm, double d);
bool  v_as_int64(VM& vm, Value v, int64_t* out);   // int48 / bool / Int64对象（BigInt 恒 false）
double v_as_double(VM& vm, Value v);           // 数值统一转 double（BigInt 超界抛 OverflowError）
bool    v_as_double_chk(VM& vm, Value v, double* out);  // 受检版：非数值返回 false（不静默给 0.0）
bool  v_is_int_kind(VM& vm, Value v);          // int48/bool/Int64

// ---------------- 任意精度整数 ----
inline bool v_is_bigint(Value v) {
  return v_is_ptr(v) && ((BigInt*)v_ptr(v))->h.tt == T_BIGINT;
}
BigInt* bi_of_value(VM& vm, Value v);          // int48/Int64/BigInt → BigInt（借用指针）
BigInt* bi_from_i64(VM& vm, int64_t v);        // |v| 可超 i64 界（如 INT64_MIN 取幅度）
BigInt* bi_from_u64(VM& vm, uint64_t v);       // u64 正域（>INT64_MAX 唯一通道；new_int_u64 槽内供）
bool    bi_as_u64(BigInt* b, uint64_t* out);   // u64 正域读回（as_int_u64 槽内供；负/超域 false）
BigInt* bi_from_dec(VM& vm, const char* s, uint32_t n, bool* ok);   // 十进制（含 ± 与 _）
BigInt* bi_from_base(VM& vm, int base, const char* digits, uint32_t n);  // 2/8/10/16 无符号数字串
BigInt* bi_from_int_literal(VM& vm, const char* s, uint32_t n, int base, bool* ok);  // int(str, base) 全串校验
Str*    bi_to_str(VM& vm, BigInt* b);
double  bi_to_double(VM& vm, BigInt* b);       // |v|≥1.8e308 抛 OverflowError
Value   bi_canonical(VM& vm, BigInt* b);       // fits i64 → pyl_int；否则 BigInt 值
Value   big_arith(VM& vm, Op op, BigInt* a, BigInt* b);  // + - * / // % **（Python 语义）
Value   big_pow_i(VM& vm, int64_t base, int64_t exp);    // 整幂（exp ≥ 0）
Value   big_shift(VM& vm, BigInt* a, int64_t n, bool left);  // a<<n / a>>n（n ≥ 0）
int     bi_cmp_i64(BigInt* b, int64_t v);      // -1/0/1（精确）
Value   big_bitwise_op(VM& vm, Op op, BigInt* a, BigInt* b);
Value   big_bnot(VM& vm, BigInt* a);           // ~bigint = -x-1
Str*    bi_to_base_str(VM& vm, BigInt* b, int base);  // hex(16)/oct(8)/bin(2) 字符串（%x/%o 与内建进制函数）
// int.to_bytes / int.from_bytes 底座（bigint.cpp）
Bytes*  bi_mag_bytes(VM& vm, BigInt* b);   // |b| 的最小大端字节串（零 → 长度 0）
BigInt* bi_from_mag_bytes(VM& vm, const uint8_t* p, uint32_t n, bool little);  // 无符号幅度按字节序装 BigInt（已 trim）
bool    bi_fill_be(VM& vm, BigInt* b, uint8_t* out, uint32_t length);  // |b| 填大端 length 字节；false=放不下

// ---------------- decimal ----
// 一切触 mpd_t 的路径在本 TU
inline bool v_is_decimal(Value v) {
  return v_is_ptr(v) && ((Decimal*)v_ptr(v))->h.tt == T_DECIMAL;
}
inline bool v_is_decctx(Value v) {
  return v_is_ptr(v) && ((DecCtx*)v_ptr(v))->h.tt == T_DECCTX;
}
void   dec_free_mpd(void* p);                 // GC sweep 调（mpd_del；禁碰 VM）
void   dec_register_exc(VM& vm, int idx, Value cls);  // 脚本注册信号类（idx=信号序号 0..8）
Value  dec_exc_cls(VM& vm, int idx);          // VAL_NONE=未注册（raise 回落内建异常）
DecCtx* dec_ctx_current(VM& vm);              // vm.dec_ctx（懒建默认 preset；隐式 context 快路径）
void   dec_ctx_set_current(VM& vm, Value ctx);
Value  dec_ctx_new_value(VM& vm);             // 新 Context（默认 preset；T_DECCTX 值）
Value  dec_construct(VM& vm, Value arg, DecCtx* use_ctx);  // str/int/float(精确)/tuple/Decimal
Value  dec_from_int_exact(VM& vm, Value v);   // int48/Int64/BigInt → Decimal（不舍入）
Value  dec_arith(VM& vm, Op op, Value a, Value b);   // + - * / // % **（Decimal×{Decimal,int}）
bool   dec_eq_values(VM& vm, Value a, Value b);      // 数值相等（qNaN→False；其余走信号语义）
int    dec_cmp_values(VM& vm, Value a, Value b);     // -1/0/1；2=无序（NaN——有序比较按陷阱语义抛）
uint64_t dec_hash(VM& vm, Decimal* d);        // CPython 数值哈希（与 float/int 对齐；NaN 抛）
Str*   dec_to_str(VM& vm, Decimal* d);        // sci 形态（str；capitals 经当前 ctx）
Str*   dec_to_repr(VM& vm, Decimal* d);       // Decimal('...') 形态
bool   dec_truthy(Decimal* d);                // 仅零值 False（NaN/Inf 为 True）
Value  dec_to_int(VM& vm, Decimal* d);        // 截断（int；非整值截向零，CPython 同）
double dec_to_double(VM& vm, Decimal* d);     // float（超界抛 OverflowError）
Value  dec_unary(VM& vm, Op op, Value a);     // OP_SUB→-d / OP_ADD→+d（施 context 舍入）
Value  dec_abs(VM& vm, Value a);              // abs(d)（Context 舍入施 final）
Value  dec_divmod(VM& vm, Value a, Value b);  // divmod（(q,r) Python 符号；非 decimal 对 VAL_UNDEF）
// Context 属性拦截（object.cpp get/setattr 咽喉点）+ 构造器（prim_type_call 分发）
bool   dec_ctx_getattr(VM& vm, DecCtx* c, Str* name, Value* out);
void   dec_ctx_setattr(VM& vm, DecCtx* c, Str* name, Value v);
Value  dec_ctx_construct(VM& vm, uint32_t args_base, int nargs, Dict* kw);
Value  dec_round_builtin(VM& vm, Value d, int64_t nd, bool has_nd);

// 容器构造：全部返回【未根】对象；调用方必须立即写回栈槽/容器，或显式 Rooted/PinGuard 后再跨 safepoint。
List*   pyl_new_list(VM& vm);
List*   pyl_new_list_tmp(VM& vm);
void    list_push(VM& vm, List* l, Value v);
void    list_reserve(VM& vm, List* l, uint32_t need);    // 一次性预留容量（已知元素数的批量填充）
void    list_extend_bulk(VM& vm, List* l, Value src);   // 原位批量追加（src=T_LIST|T_TUPLE，带写屏障）
Tuple*  pyl_new_tuple(VM& vm, const Value* items, uint32_t n);
Dict*   pyl_new_dict(VM& vm);
Dict*   pyl_new_dict_tmp(VM& vm);
Dict*   pyl_new_dict_old(VM& vm);  // 直接落老年代（非移动）：宿主/引擎长期裸 Dict* 缓存
bool    dict_get(VM& vm, Dict* d, Value k, Value* out);
void    dict_reserve(VM& vm, Dict* d, uint32_t n);  // 预置容量（字面量/kwargs 已知条目数）
int32_t dict_find_index(VM& vm, Dict* d, Value k);
void    dict_set(VM& vm, Dict* d, Value k, Value v);   // 覆盖或插入（保序）
// 查找即插入：单趟探测——未命中插入并返回 true，命中返回 false 且值不动。
bool    dict_add_if_absent(VM& vm, Dict* d, Value k, Value v);
bool    dict_del(VM& vm, Dict* d, Value k);
void    dict_clear(VM& vm, Dict* d);  // 清空：释放条目块与索引表（不跑用户代码、不分配）
void    dict_del_at(VM& vm, Dict* d, uint32_t ei);  // 按条目下标删（不重入；ei 须是当前活条目）
Value   dict_or_none(VM& vm, Dict* d, Value k);
// 字符串键专用变体：键恒为 Str*
bool     dict_get_str(VM& vm, Dict* d, Str* k, Value* out);
void     dict_set_str(VM& vm, Dict* d, Str* k, Value v);
bool     dict_del_str(VM& vm, Dict* d, Str* k);
// 清扫/析构路径专用：删 int 键且不做删除后整理（不 rehash、不分配、不 OOM 长跳）。
bool     dict_del_int_no_rehash(VM& vm, Dict* d, int64_t k);
int32_t  dict_find_index_str(VM& vm, Dict* d, Str* k);
Range*  pyl_new_range(VM& vm, int64_t a, int64_t b, int64_t step);
Slice*  pyl_new_slice(VM& vm, Value start, Value stop, Value step);
Value   pyl_slice_indices(VM& vm, Slice* s, int64_t len);  // slice.indices(length)（CPython AdjustIndices 同型）
Set*    pyl_new_set(VM& vm, bool frozen);
Set*    pyl_new_set_tmp(VM& vm, bool frozen);
bool    set_add(VM& vm, Set* s, Value v);      // 已存在返回 false
bool    set_has(VM& vm, Set* s, Value v);
bool    set_has_str(VM& vm, Set* s, Str* k);   // 字符串元素专用变体（同 dict_*_str 契约）
bool    set_add_str(VM& vm, Set* s, Str* k);   // 已存在返回 false
File*   pyl_new_file(VM& vm, FILE* fp, bool writable, bool binary = false,
                    Str* enc = nullptr, Str* errs = nullptr,
                    Str* name = nullptr, Str* mode_s = nullptr);
FILE*   file_stream(VM& vm, File* f);
Str*    file_readline(VM& vm, File* f);        // 含换行；EOF 立即到达返回 nullptr
Value   file_readline_value(VM& vm, File* f);  // binary 模式产 bytes；EOF 返回 VAL_UNDEF
// ---------------- Unicode 大小写 ----
// 码点级 simple/full case mapping 与判定（表由 tools/gen_case_tables.py 生成；full 优先——CPython str.upper/lower 即 full case 语义，如 ß→SS）
uint32_t pyl_uni_upper1(uint32_t cp);          // 无映射返回 cp
uint32_t pyl_uni_lower1(uint32_t cp);
uint32_t pyl_uni_title1(uint32_t cp);          // 无 title 专属映射返回 0xFFFFFFFF（回落 upper）
const char* pyl_uni_upper_full(uint32_t cp, uint32_t* len);  // nullptr = 无
const char* pyl_uni_lower_full(uint32_t cp, uint32_t* len);
const char* pyl_uni_title_full(uint32_t cp, uint32_t* len);
bool pyl_uni_case_isupper(uint32_t cp);
bool pyl_uni_case_islower(uint32_t cp);
bool pyl_uni_case_istitle(uint32_t cp);
bool pyl_uni_case_cased(uint32_t cp);

// ---------------- bytes / bytearray ----
Bytes*     pyl_new_bytes(VM& vm, const void* p, uint32_t n);
Bytes*     pyl_bytes_concat(VM& vm, const void* a, uint32_t an,
                            const void* b, uint32_t bn);
// ---------------- 多编码转换 ----
// errors: "strict"(默认)/"ignore"/"replace"
Bytes*     pyl_codec_encode(VM& vm, Str* s, Str* enc, Str* errors);
Str*       pyl_codec_decode(VM& vm, const uint8_t* p, uint32_t n,
                            Str* enc, Str* errors);
// 内置表探针（强制走 codec_tables.inc，绕过平台 API——单测/诊断锁兜底路径）
bool       pyl_codec_tbl_dec(Str* enc, const uint8_t* p, uint32_t* uni);
bool       pyl_codec_tbl_enc(Str* enc, uint32_t uni, uint8_t out[4], int* out_len);
// ---------------- 进程边界转码 ----
// 系统边界（文件名/环境变量等）↔ pyl str(UTF-8) 唯一通道，内部处理恒 UTF-8：Windows 走宽字符 API（UTF-16 中转）
const char* pyl_preferred_encoding();  // 进程级缓存（Win=GetACP"cp%d" / POSIX=nl_langinfo）
#ifdef _WIN32
wchar_t* pyl_u8_to_wide(const char* s, uint32_t n);   // UTF-8 → NUL 结尾宽串（尽力 U+FFFD）
char*    pyl_wide_to_u8(const wchar_t* w, uint32_t wn); // 宽串 → NUL 结尾 UTF-8
char*    pyl_acp_to_u8(const char* s);                // ACP 字节 → NUL 结尾 UTF-8（CLI -c 同型）
wchar_t* pyl_acp_to_wide(const char* s);              // ACP 字节 → NUL 结尾宽串（窄路径转 fs::path 用）；失败 nullptr
#else
bool  pyl_boundary_is_utf8();  // preferred 为 UTF-8/ascii 族 → 边界字节直通零拷贝
char* pyl_boundary_to_u8(const char* s, size_t n);    // preferred → UTF-8（EILSEQ→U+FFFD 尽力）
char* pyl_boundary_from_u8(const char* s, size_t n);  // UTF-8 → preferred（EILSEQ→'?' 尽力）
#endif
// ---------------- 进程级崩溃转储（排障） ----------------
// Windows：PYLUA_CRASH_DUMP opt-in（"1"=默认名 <tag>_crash_<pid>.dmp，其它=显式路径；空/0=不装）。
// 安装未处理异常过滤器：写 minidump（dbghelp 动态载入，无链接依赖）+ 线程/异常摘要，然后转调
// 先前已装的过滤器（CLI/tests 各有自己的文本法证）。PYLUA_CRASH_DUMP_FULL=1 追加整堆内存。
// 非 Windows 空实现。须在既有 SetUnhandledExceptionFilter 之后调用（本函数保存并转调它）。
void pyl_install_crash_dump(const char* tag);
// ---------------- native 方法 doc 旁表 ----
// 静态 C 常量表（零 GC 足迹，不动 struct Native 布局/traverse）
const char* pyl_native_doc(const char* owner, const char* name);
ByteArray* pyl_new_bytearray(VM& vm, const void* p, uint32_t n);
Array*      pyl_new_array(VM& vm, char tc);
Value       arr_get_elem(VM& vm, Array* a, uint32_t i);
void        arr_set_elem(VM& vm, Array* a, uint32_t i, Value v);
uint8_t     arr_itemsize(const Array* a);
char        arr_typecode_char(const Array* a);
void        arr_reserve(VM& vm, Array* a, uint32_t need_elems);
bool        arr_eq(VM& vm, Array* a, Array* b);
bool        arr_elem_eq(VM& vm, Array* a, uint32_t i, Value v);
Str*        arr_repr(VM& vm, Array* a);
Array*      arr_concat(VM& vm, Array* a, Array* b);
Array*      arr_repeat(VM& vm, Array* a, int64_t n);
Array*      arr_slice(VM& vm, Array* a, int64_t lo, int64_t hi, int64_t st);
Value       arr_type_construct(VM& vm, uint32_t args_base, int nargs, Dict* kw);
void        rt_register_array_core(VM& vm);   // array 模块（runtime/array_mod.cpp）
Value       lru_call(VM& vm, uint32_t func_idx, int nargs, Dict* kw);
void        rt_register_lru(VM& vm);          // lru_cache 内核（runtime/lru_mod.cpp）
void    bytearray_reserve(VM& vm, ByteArray* b, uint32_t need);
void    bytearray_push(VM& vm, ByteArray* b, uint8_t c);
// 导出计数门禁（memoryview 轮）：bytearray 被视图导出期间禁止变长（CPython _canresize 同款BufferError）
void    bytearray_check_resize(VM& vm, const ByteArray* b);
inline bool v_is_byteslike(Value v) {  // bytes | bytearray（承载层等价）
  return v_is_ptr(v) && (v_ptr(v)->tt == T_BYTES || v_ptr(v)->tt == T_BYTEARRAY);
}
inline bool v_is_memview(Value v) {  // memoryview（本次轮）——单独判据，勿并入 v_is_byteslike
  return v_is_ptr(v) && v_ptr(v)->tt == T_MEMVIEW;  // （后者是 eq/cmp/slice 的"切片产同型"语义域）
}
inline bool v_is_buffer(Value v) {  // bytes | bytearray | memoryview（buffer 协议接受域）
  return v_is_ptr(v) && (v_ptr(v)->tt == T_BYTES || v_ptr(v)->tt == T_BYTEARRAY ||
                         v_ptr(v)->tt == T_MEMVIEW);
}
inline const uint8_t* v_bl_data(Value v) {  // 内容访问（两型统一）
  return v_ptr(v)->tt == T_BYTES ? (const uint8_t*)((Bytes*)v_ptr(v))->data
                                 : ((ByteArray*)v_ptr(v))->data;
}
inline uint32_t v_bl_len(Value v) {
  return v_ptr(v)->tt == T_BYTES ? ((Bytes*)v_ptr(v))->len
                                 : ((ByteArray*)v_ptr(v))->size;
}
DictView* pyl_new_dictview(VM& vm, Dict* d, uint8_t kind);  // 0 keys/1 values/2 items
MappingProxy* pyl_new_mappingproxy(VM& vm, Dict* d);         // 类 __dict__ 的只读视图
Set*    pyl_dictview_as_set(VM& vm, DictView* v);           // keys/items 物化（调用方挂根）
// ---------------- memoryview（本次轮） ----
// 1 维 'B' 视图：owner=bytes（只读）|bytearray（可写，导出计数 +1）。调用方保证 owner 已挂根
MemView* pyl_new_memview(VM& vm, Value owner);
// 供 mv_ctor / cast / slice 复用的元素解包（unpack_single）
Value mv_unpack_one(VM& vm, const uint8_t* p, uint8_t fmt, uint32_t itemsize);
// 元素写入（pack_single）：按 fmt 校验并写 *p
void mv_pack_one(VM& vm, uint8_t* p, uint8_t fmt, uint32_t itemsize, Value v);
// 原生格式码 → 元素字节数（0=非原生；cast 校验用；'Zf'/'Zd' 不收——无 complex）
uint32_t mv_itemsize_of(uint8_t fmt);
// ---- memoryview 辅助函数（object.cpp 定义） ----
void mv_check_live(VM& vm, MemView* m);          // released → ValueError（CPython CHECK_RELEASED）
const uint8_t* mv_elem1(MemView* m, int64_t k);  // 1 维第 k 元素地址（k 已在界内）
const uint8_t* mv_flat_addr(MemView* m, int64_t k);  // C 序扁平下标 → 元素地址（ND 逐维商余）
uint8_t mv_contig_of(uint8_t ndim, uint32_t itemsize, const int64_t* shape,
                     const int64_t* strides);    // CPython init_flags 同型连续位
Value mv_derive(VM& vm, MemView* m, const uint8_t* data, uint32_t len, uint8_t readonly,
                const int64_t* shape, const int64_t* strides);  // 派生视图（切片/cast/toreadonly）
// 消费端统一解包（bytes|bytearray|memoryview → 数据指针+字节数）
bool pyl_buffer_view(VM& vm, Value v, const uint8_t** data, uint32_t* len);

uint64_t pyl_hash(VM& vm, Value v);
// ============ B 轨写回：重入调用族的结果写回收进被调函数 ============
// 背景：元方法/property/__iter__ 等用户代码重入可触发 stack_grow 搬栈——调用方的缓存 base（解释器循环唯一内部指针）跨调用即陈旧。
#define PYL_NO_SLOT 0xFFFFFFFFu
#define PYL_WB(vm, dst, val) \
  do { if ((dst) != PYL_NO_SLOT) (vm).co->ci->base[dst] = (val); } while (0)
bool     pyl_eq(VM& vm, Value a, Value b);      // Python ==
bool     pyl_ne(VM& vm, Value a, Value b);      // Python !=（__ne__ 优先，回落 !pyl_eq）
bool     pyl_eq(VM& vm, Value a, Value b, uint32_t dst);          // B 轨：结果写 ci->base[dst]
bool     pyl_ne(VM& vm, Value a, Value b, uint32_t dst);
// cmpop（dst 重载的 bool 映射，Lua luaT_order 同型收编）
int      pyl_cmp(VM& vm, Value a, Value b, uint8_t cmpop = 0);
bool     pyl_set_subset(VM& vm, Value a, Value b);  // a ⊆ b（集合偏序；两侧须是 T_SET）
Value    pyl_payload(VM& vm, Value v, uint8_t kind);
int      pyl_cmp(VM& vm, Value a, Value b, uint32_t dst, uint8_t cmpop);  // B 轨
PrimKind pyl_prim_kind(VM& vm, Value v);
// 元类判定：类的 MRO 里含 type（type 自身除外——它由内建构造入口接住；object 的 MRO 不含 type）。
bool type_is_meta(VM& vm, Type* t);
Value    type_find_attr(VM& vm, Type* t, Str* name);   // mro 顺序类属性查找，未命中 VAL_UNDEF
// ---- 对象布局 shape（item 2）----
Shape*   shape_root_for(VM& vm, Type* t);              // 类空布局根（惰性建）
Shape*   shape_child(VM& vm, Shape* base, Str* key, uint32_t* slot_out);  // 转移/共享；nullptr=超限（调用方物化）
int32_t  shape_find_slot(Shape* s, Str* name);         // 沿父链查键 → 槽下标；-1=无
void     pyl_inst_materialize(VM& vm, Value obj);      // 快速模式 → 字典模式（幂等；含 barrier）
bool     pyl_inst_attr_get(VM& vm, Value obj, Str* name, Value* out);  // 实例自有属性（attrs 或 shape 槽）
// type.__getattribute__ / __setattr__ 对类对象的默认实现（typing 轮 3c-4）
Value    type_getattr_default(VM& vm, Value cls, Str* name);
void     type_setattr_default(VM& vm, Value cls, Str* name, Value v);
void     type_delattr_default(VM& vm, Value cls, Str* name);
void     pyl_delattr(VM& vm, Value obj, Str* name);           // delattr 的兜底入口：类对象（问元类）等
// 实例通用属性写/删（CPython generic setattro 同型）：object.__setattr__/__delattr__ 与
// 类型 MRO 上无自定义 __setattr__/__delattr__ 时的公共落点（property setter / __dict__ / attrs）
void     pyl_inst_setattr_generic(VM& vm, Value obj, Str* name, Value v);
void     pyl_inst_delattr_generic(VM& vm, Value obj, Str* name);
bool     pyl_type_custom_hook(VM& vm, Type* t, Str* name);    // MRO 上自定义了具名实例钩子（object 自带原生不算）
bool     pyl_type_has_custom_setattr(VM& vm, Type* t);
bool     pyl_type_has_custom_delattr(VM& vm, Type* t);
bool     pyl_type_has_finalizer(VM& vm, Type* t);  // MRO 上有 __del__（GC 终结预扫快判）
// property/classmethod/staticmethod 形态判定（真类型化轮）：T_WRAPPER 或三类型的脚本子类
// 实例（载荷 Wrapper）——类属性分派/属性写 IC 放行按此归一
bool     pyl_is_descr_obj(VM& vm, Value v);
// 三描述符构造（prim_type_call PK_PROPERTY/PK_CLASSMETHOD/PK_STATICMETHOD 承接；pk 取 PrimKind）
Value    pyl_descr_construct(VM& vm, uint32_t args_base, int nargs, Dict* kw, uint8_t pk);
int      pyl_lookup_attr(VM& vm, Value obj, Str* name, Value* raw);  // IC 消费：1=方法 2=值 3=慢路径（自身不重入）
int      pyl_pcall(VM& vm, Value f, Value* args, uint32_t nargs, Value* out);  // 0 ok / 1 err(out=exc)
// 原生保护调用：pyl_pcall 同款落点下运行 fn(vm, ud)——fn 内抛错（分配失败/脚本异常上抛）被本层接住，*out=异常值、返回 1
int      pyl_pcall_native(VM& vm, void (*fn)(VM&, void*), void* ud, Value* out);
// 落点收口：供宿主侧"带本地 setjmp、落点后继续执行"的保护帧复用 pcall 的全套恢复动作
// （GcPause 作废 / StrBuf 清理 / recover 复原 / roots_n 收口 / 弹半压帧 / 收缩栈顶）。
// 不消费 vm.err。快照在 setjmp 之前取（volatile），longjmp 到 setjmp 之后调用。
void     pyl_land_recover(VM& vm, jmp_buf* jb, jmp_buf* saved, Coroutine* entry_co,
                          CallInfo* entry_ci, uint32_t entry_top, uint32_t entry_roots_n,
                          uint32_t pause_depth0, uint32_t localpin_n0);
bool     exc_is(VM& vm, Value exc, ExcKind kind);       // 异常实例是否属于该内建类别
bool     pyl_contains(VM& vm, Value item, Value container);  // item in container
bool     pyl_contains(VM& vm, Value item, Value container, uint32_t dst);  // B 轨
bool     pyl_truthy(VM& vm, Value v);
bool     pyl_truthy(VM& vm, Value v, uint32_t dst, bool invert);  // B 轨（NOT：invert=true 写反转布尔）
uint64_t pyl_len(VM& vm, Value v);
uint64_t pyl_len(VM& vm, Value v, uint32_t dst);  // B 轨：写 pyl_int(len)
Value    pyl_len_val(VM& vm, uint64_t n);        // 长度 → 值：≤ INT64_MAX 给 int，否则升 bigint

Value pyl_getattr(VM& vm, Value obj, Str* name);          // 含方法绑定/property
Value pyl_getattr(VM& vm, Value obj, Str* name, uint32_t dst);  // B 轨
// 全吞读取（??. / getattr 三参）：命中返回 true 并写 *out
bool pyl_trygetattr(VM& vm, Value obj, Str* name, Value* out);
bool pyl_trygetitem(VM& vm, Value obj, Value key, Value* out);
bool pyl_trygetattr(VM& vm, Value obj, Str* name, Value* out, uint32_t dst);  // B 轨：ok?out:None
bool pyl_trygetitem(VM& vm, Value obj, Value key, Value* out, uint32_t dst);
void  pyl_setattr(VM& vm, Value obj, Str* name, Value v);
Value pyl_getitem(VM& vm, Value obj, Value key);
Value pyl_getitem(VM& vm, Value obj, Value key, uint32_t dst);  // B 轨
void  pyl_setitem(VM& vm, Value obj, Value key, Value v);
void  pyl_delitem(VM& vm, Value obj, Value key);

Value pyl_getiter(VM& vm, Value v);                        // 迭代器/可迭代对象
bool  pyl_iternext(VM& vm, Value iter, Value* out);        // false=耗尽；实例 __next__ 经此调用
// 惰性原生迭代器单步推进——定义在 runtime.cpp（用ScratchMem/pyl_pcall）。
bool  natiter_next(VM& vm, Value self, Value* out);
Value pyl_getiter(VM& vm, Value v, uint32_t dst);          // B 轨
bool  pyl_iternext(VM& vm, Value iter, Value* out, uint32_t dst);  // B 轨：命中写 out

Str*  pyl_repr(VM& vm, Value v);
Str*  pyl_strvalue(VM& vm, Value v);                       // str
const char* pyl_type_name(VM& vm, Value v);                // 临时缓冲，立即使用

Value pyl_call(VM& vm, Value f, Value* args, uint32_t nargs);      // 通用调用（native/脚本）
Value pyl_call_kw(VM& vm, Value f, Value* args, uint32_t nargs, Dict* kw);
Value pyl_make_module_fn(VM& vm, Proto* p, Dict* env);  // 模块顶层闭包：proto 包 0 号 upvalue=env 的零参函数（eval/exec/REPL 同型）
uint32_t pyl_utf8_get(const uint8_t* p, uint32_t avail, uint32_t* adv);  // 快解码码点（容错：截断/非法→adv=1+U+FFFD；codec.cpp）
// 码点 → UTF-8（1-4 字节，返回字节数）。
inline uint32_t pyl_utf8_enc(char* buf, uint32_t cp) {
  if (cp < 0x80) { buf[0] = (char)cp; return 1; }
  if (cp < 0x800) { buf[0] = (char)(0xC0 | (cp >> 6)); buf[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
  if (cp < 0x10000) { buf[0] = (char)(0xE0 | (cp >> 12)); buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
                      buf[2] = (char)(0x80 | (cp & 0x3F)); return 3; }
  buf[0] = (char)(0xF0 | (cp >> 18)); buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
  buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); buf[3] = (char)(0x80 | (cp & 0x3F));
  return 4;
}
// 十六进制小工具（全仓 hexval×6 份/表×5 张的唯一实身；bigint/serialize/methods/base64/lexer/regex 共用）
inline constexpr char PYL_HEX_LC[17] = "0123456789abcdef";   // 值→小写字符
inline constexpr char PYL_HEX_UC[17] = "0123456789ABCDEF";   // 值→大写字符（base64.b16 输出恒大写）
inline int pyl_hexval(int c) {  // 字符→值；非法返回 -1
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
Value pyl_type_of(VM& vm, Value v);
Value pyl_create_class_call(VM& vm, uint32_t args_base, int nargs, Dict* kw = nullptr);  // type(name, bases, dict, **kwds) 三参建类（__create_class__ 同体；可重入）
// 调用元类 = 建类：meta 是被直接调用的元类（M('C',, {})）——它的身份参与元类推导，新类的元类即它
Value pyl_create_class_as(VM& vm, Value meta, uint32_t args_base, int nargs, Dict* kw = nullptr);
[[noreturn]] void pyl_throw(VM& vm, Value exc);
[[noreturn]] void pyl_error(VM& vm, ExcKind kind, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
// 预置 MemoryError 单例直抛
[[noreturn]] void pyl_throw_oom(VM& vm, size_t size);
// 关键区禁 GC：disable 计数加一
void pyl_gc_disable(VM& vm);
void pyl_gc_enable(VM& vm);
bool pyl_gc_is_disabled(const VM& vm);
// 禁 GC 守卫的登记栈：enter——记当前计数并入栈，计数加一
uint32_t pyl_gc_pause_enter(VM& vm);
void     pyl_gc_pause_leave(VM& vm, uint32_t idx);
void     pyl_gc_pause_land(VM& vm, uint32_t depth);
// 落点所在帧的出口断言（APICHECK 档）：本层之下不该还有没出栈的守卫——有，就是某个 setjmp落点漏了 pyl_gc_pause_land，那个 VM 的自动回收会被永久停用
inline void pyl_gc_pause_exit_check(VM& vm, uint32_t depth0, const char* where) {
#ifdef PYLUA_APICHECK
  if (vm.pause_n != depth0) {
    fprintf(stderr, "[apicheck] %s: 禁 GC 守卫登记残留（%u 项，进入时 %u）——某个 setjmp 落点漏了 "
                    "pyl_gc_pause_land\n", where, vm.pause_n, depth0);
    abort();
  }
#else
  (void)vm; (void)depth0; (void)where;
#endif
}
// 装载期守护锚：线程级单槽；返回旧锚，供同线程多 VM 嵌套时保存/恢复
jmp_buf* pyl_set_fatal_anchor(jmp_buf* b);
Value pyl_make_exc(VM& vm, ExcKind kind, const char* msg);
[[noreturn]] void pyl_throw_system_exit(VM& vm, Value* args, uint32_t nargs);
// OSError 带 errno 抛出
[[noreturn]] void pyl_os_error(VM& vm, int eno, Str* filename = nullptr);
Value pyl_resume(VM& vm, Coroutine* co, Value arg, bool* errored);
Coroutine* pyl_new_coroutine(VM& vm, Value func, List* args);
Coroutine* pyl_new_coroutine_tmp(VM& vm, Value func, List* args);
void pyl_gen_close_for_gc(VM& vm, Coroutine* co);  // GC 终结：执行 finally（静默吞异常）
Value pyl_arith(VM& vm, Op op, Value a, Value b);
Value pyl_arith_inplace(VM& vm, Op op, Value a, Value b);
Value pyl_unary(VM& vm, Op op, Value a);
Value pyl_arith(VM& vm, Op op, Value a, Value b, uint32_t dst);        // B 轨：算毕写回 ci->base[dst]
Value pyl_arith_inplace(VM& vm, Op op, Value a, Value b, uint32_t dst);
Value pyl_unary(VM& vm, Op op, Value a, uint32_t dst);
int   pyl_run_function(VM& vm, Value f);          // 0 ok / 1 未捕获（已打印 traceback）

Module* pyl_import_module(VM& vm, Str* name);
Str*   pyl_resolve_import(VM& vm, Str* name);
void   pyl_set_script_dir(VM& vm, const char* dir);  // import 查找序中的脚本目录（sys.path[0]；per-VM）
void   pyl_add_path(VM& vm, const char* dir);
char*  pyl_read_file(const char* path, uint32_t* out_len);  // 整文件读入（malloc；诊断回显共用）
// 路径绝对化（模块 __file__ 用；CPython 3.9+ 同语义）：相对路径按当前目录展开，再做词法规范化
// （os.path.normpath 同型：丢弃 "." 段、".." 抵消、连续分隔符合一；分隔符种类不互换）。
// 已是绝对路径同样规范化；字节直通（不经编码转换）。返回 malloc 缓冲（调用方 free）；path 为空返回 nullptr
char*  pyl_abs_path(const char* path);
// pyl_abs_path 的 Str 形态（__file__ 注入用）；path 为空返回 nullptr
Str*   pyl_str_abs_path(VM& vm, const char* path);
// 诊断：从文件缓冲提取 1 基第 line 行（去 \r\n，截断至 outcap-1）；成功返回 true
bool   pyl_diag_extract_line(const char* buf, uint32_t len, uint32_t line,
                             char* out, uint32_t outcap);
Value   pyl_call_string(VM& vm, const char* src, uint32_t len, const char* chunkname);
int     pyl_run_source(VM& vm, const char* src, uint32_t len, const char* chunkname);
int     pyl_run_source_env(VM& vm, const char* src, uint32_t len, const char* chunkname, Dict* env);  // REPL 持久 env
int     pyl_run_proto(VM& vm, Proto* p, Dict* env);  // 执行已编译 Proto（.plc）
// 脚本文件入口（同上三者的重载）：另把 file 的绝对路径写入执行环境的 __file__（每次调用按 file 覆写）。
// 无 file 的重载不定义 __file__——-c / REPL / 宿主 run_source 语义（CPython 同）
int     pyl_run_source(VM& vm, const char* src, uint32_t len, const char* chunkname, const char* file);
int     pyl_run_source_env(VM& vm, const char* src, uint32_t len, const char* chunkname, Dict* env,
                           const char* file);
int     pyl_run_proto(VM& vm, Proto* p, Dict* env, const char* file);
void    pyl_print_exc(VM& vm, Value exc);  // 宿主 / CLI 层：按顶层未捕获异常的格式打印已捕获的异常（须在保护调用下）

// 编译 API（compiler/）
Proto* pyl_compile(VM& vm, const char* src, uint32_t len, const char* chunkname, const char* modname);
bool   pyl_check_syntax(VM& vm, const char* src, uint32_t len, const char* chunkname);  // 仅编译探测（错误输出由调用方重定向 errout 静默）
bool   pyl_repl_is_expr(VM& vm, const char* src, uint32_t len, const char* chunkname);  // REPL：顶层单表达式判定
void   pyl_dump_proto(Proto* p, FILE* f, int indent);      // 反汇编
// 字节码寄存器上界：单条指令 / 整段代码触及的最高寄存器 + 1。
int    pyl_inst_reg_hi(Instruction inst);
int    pyl_code_reg_bound(const Instruction* code, uint32_t n);

// .plc 序列化（compiler/serial.cpp）
#define PYL_PLC_VER_PLAIN 18  // v18：追加局部变量调试信息（varnames/localvars 两段）；v16/v17 仍可只读兼容
#define PYL_PLC_VER_CRYPT 19  // 同步 bump（避免旧版 VM 读取新指令/新段）
bool pyl_serialize(VM& vm, Proto* p, const char* path, bool plain = false, bool strip = false);
Proto* pyl_deserialize(VM& vm, const char* path);
Proto* pyl_deserialize_buf(VM& vm, const uint8_t* data, size_t sz, const char* origin);
// .plc 版本号（"PyL\0" 之后的 u32）
uint32_t pyl_plc_version(const uint8_t* data, size_t sz);

int    pyl_aio_socket(VM& vm);
int    pyl_aio_listen(VM& vm, int port);      // 仅环回监听（安全默认）；-1 失败
int    pyl_aio_local_port(VM& vm, int fd);
int    pyl_aio_connect(VM& vm, int fd, const char* host, int port);  // → token；-1 失败
int    pyl_aio_recv(VM& vm, int fd, int maxlen);                     // → token
int    pyl_aio_send(VM& vm, int fd, const char* data, uint32_t len); // → token
int    pyl_aio_accept(VM& vm, int lfd);                              // → token
void   pyl_aio_close(VM& vm, int fd);
size_t pyl_aio_pending(VM& vm);
void   pyl_aio_poll_take(VM& vm, int timeout_ms, List* out);  // poll+取事件（tuple 列表）
// 跨线程唤醒：warm=登记等待前置（owner 线程，保证唤醒通道就绪）
void*  pyl_aio_warm(VM& vm);
void*  pyl_aio_wake_handle(VM& vm);  // 本 VM 的唤醒句柄；未 warm 过返回 nullptr
bool   pyl_aio_wake(void* wake_handle);
void   pyl_aio_wake_ref(void* wake_handle);
void   pyl_aio_wake_unref(void* wake_handle);
void   pyl_aio_destroy(VM& vm);

// ---- v6：asyncio 事件桥 ----
int  pyl_aio_watch(VM& vm, void* owner, int fd, uint32_t mask, int64_t token, uint32_t flags);
int  pyl_aio_watch_cb(VM& vm, void* owner, int fd, uint32_t mask, int64_t token,
                      uint32_t flags, pyl_cfun_t fn, void* user, PluginObj* owner_obj = nullptr);
int  pyl_aio_unwatch(VM& vm, void* owner, int fd, uint32_t mask, int64_t token);
int  pyl_aio_post(void* wake_handle, void* owner, pyl_cfun_t fn, void* user,
                  pyl_value payload, uint32_t flags);
int  pyl_aio_drain_posts(VM& vm);              // 返回本次执行的回调数
// GC 标记期枚举 aio_post 队列的 payload（回调只准置灰/改写槽，禁分配/禁 VM api；持 w->m 锁）
void pyl_aio_mark_posts(VM& vm, void (*cb)(void* ud, Value* slot), void* ud);
void pyl_aio_release_owner(VM& vm, void* owner);  // GC 回收插件对象：摘登记 + 丢排队回调
int  pyl_aio_running(VM& vm);                  // 1 = 事件循环运行中

// 同步（阻塞）socket 底座与 async 族隔离：不经 AioState/IOCP，fd 恒阻塞
int    pyl_net_connect(const char* host, int port);           // → fd；-1 失败
int    pyl_net_send(int fd, const char* data, uint32_t len);  // → 已发字节数；-1 失败
int    pyl_net_recv(int fd, char* buf, int maxlen);           // >0 数据；0 对端关闭；-1 错误
void   pyl_net_close(int fd);
int    pyl_net_listen(const char* host, int port, int* out_port);  // → lfd；host ''=全接口
int    pyl_net_accept(int lfd);                               // → conn fd；-1 失败

// threads 模块底座：Lua 式多 universe——每线程独立 VM（vm_create 全隔离），消息传递拷贝语义（serialize 编码字节）。
int  pyl_channel_create(int cap);          // → cid（注册表登记）
void pyl_channel_unref(int cid);           // T_CHANNEL GC 回收（refs--；0 → 删除实体）
void pyl_thread_unref(int tid);            // T_THREAD GC 回收（done 且无人 join → 清理）
void pyl_threads_note_vm_destroy(VM& vm);  // vm_destroy 前：清除指向该 VM 的等待登记
void pyl_threads_shutdown(bool join_all);  // 进程退出：join 非守护线程 / detach 守护线程
void pyl_vm_state_destroy(VM& vm);         // vm_destroy：释放插件私有状态链（在 gc_free_all 之后）
void rt_register_threads(VM& vm);          // natives 注入 threads 模块（模块由 prelude 建立）
void pyl_run_threads_module(VM& vm);       // threads 懒加载（首次 import 时编译+注入；prelude.cpp）

void rt_register_core(VM& vm);
void rt_register_methods(VM& vm);
void rt_register_stdlib(VM& vm);
Value sy_breakpointhook(VM& vm, uint32_t args_base, int nargs, Dict* kw);  // breakpoint() 默认钩子

// ---- 调试体系（runtime/monitoring.cpp） ----
void rt_register_monitoring(VM& vm);          // sys.monitoring / sys._getframe 等
MonitorState* mon_state(VM& vm);              // 懒建 vm.mon
void mon_destroy(VM& vm);                     // vm_destroy：丢弃监控状态
void mon_reset_in_cb(VM& vm);                 // longjmp 落点：清回调重入屏蔽
bool mon_instruction_head(VM& vm, Proto* p, CallInfo* ci, uint32_t off);  // LINE/INSTRUCTION
void mon_py_start(VM& vm, CallInfo* ci, bool resume);                     // PY_START/PY_RESUME
bool mon_call_event(VM& vm, Proto* p, uint32_t off, Value callable, Value arg0);
bool mon_return_event(VM& vm, Proto* p, uint32_t off, Value value);
bool mon_yield_event(VM& vm, Proto* p, uint32_t off, Value value);
bool mon_branch_event(VM& vm, Proto* p, uint32_t off, uint32_t dest, bool unconditional);
void mon_raise_landing(VM& vm);               // setjmp 落点：RAISE/RERAISE
void mon_unwind_frame(VM& vm, CallInfo* ci);  // 帧被异常弹出：PY_UNWIND + 帧失效
void mon_exception_handled(VM& vm, CallInfo* ci, uint32_t off);
void mon_stop_iteration(VM& vm, Proto* p, uint32_t off, Value value);  // FORITER/FORLOOP 耗尽
bool mon_c_events_active(VM& vm);             // C_RETURN/C_RAISE 活跃（IC 让路）
Value mon_native_call(VM& vm, NativeFn fn, uint32_t args_base, int nargs, Dict* kw,
                      Value callable, Proto* p, uint32_t off);
void mon_frame_pop(VM& vm, CallInfo* ci);     // 正常弹帧：移出帧缓存并失效
void mon_frame_pop_dead(VM& vm, CallInfo* ci);  // 协程回收路径：失效缓存项但不 rehash 字典
                                                //（GC 清扫回调内禁止可 OOM longjmp 的分配）
Value mon_frame_for(VM& vm, CallInfo* ci, Coroutine* owner = nullptr);
Value mon_frame_at_depth(VM& vm, int64_t depth);
Value mon_code_for(VM& vm, Proto* p);
bool mon_frame_getattr(VM& vm, FrameObj* f, Str* name, Value* out);
bool mon_frame_setattr(VM& vm, FrameObj* f, Str* name, Value v);
Str* mon_frame_repr(VM& vm, FrameObj* f);
bool mon_frame_lines(VM& vm, FrameObj* f, uint32_t* line, uint32_t* lasti);  // dead 亦可用
// 函数 __code__ 载体（object.cpp；monitoring 的 Code 缓存复用同一构造）
Value pyl_code_from_proto(VM& vm, Proto* p);
Value pyl_ser_dumps(VM& vm, uint32_t args_base, int nargs, Dict* kw);
Value pyl_ser_loads(VM& vm, uint32_t args_base, int nargs, Dict* kw);
Value pyl_ser_register(VM& vm, uint32_t args_base, int nargs, Dict* kw);
Value pyl_ser_registry(VM& vm, uint32_t args_base, int nargs, Dict* kw);
void rt_register_re(VM& vm);        // re 模块（regex.cpp）
void*   pyl_dylib_open(const char* path, char* errbuf, int errcap);  // → LibCtx；失败 nullptr+errbuf
void*   pyl_dylib_sym(void* lib, const char* sym);                   // → 符号地址；失败 nullptr
void    rt_register_loadlib(VM& vm);  // loadlib 内建 + 插件入口包装助手（runtime/loadlib.cpp）
// import .pil 分支共用：把已解析的插件入口符号包成可调用 Native（ExtFn 盒随 Native 回收）
Value   pyl_ext_wrap_entry(VM& vm, void* fn, void* user, const char* name);
// C ABI 表实例（v5 = v1 表尾追加 v2–v5 槽；runtime/loadlib.cpp 定义；object.cpp T_PLUGIN 分发共用）
extern const pyl_ApiV1 pyl_ext_api_v1;
// ---- ABI v5：插件对象类型/属性/GC ----
// hooks->flags 是否置了 PYL_OBJ_ALLOW_ATTRS（旧 v4 表 struct_size 尚未覆盖 flags → 恒 false）
inline bool plugin_allows_attrs(const pyl_obj_hooks* hk) {
  return hk && PYL_OBJ_HAS(hk, flags) && (hk->flags & PYL_OBJ_ALLOW_ATTRS) != 0;
}
Type* pyl_plugin_type(VM& vm, const pyl_obj_hooks* hooks);   // 懒建/命中 per-VM 类型缓存（runtime.cpp）
void  pyl_plugin_types_destroy(VM& vm);                     // vm_destroy：释放缓存节点（Type 随 GC）
void  gc_barrier_value(VM& vm, Value v);                    // 插件 barrier 槽：增量 major 把新值置灰
// 插件 __call__ 钩子分发：设置/恢复 ext 帧上下文，异常经本地 setjmp 恢复后重抛（vm.cpp precall）
Value pyl_ext_plugin_call(VM& vm, PluginObj* po, uint32_t args_base, int nargs, Dict* kw);
// ABI v8 钩子桥：内部 Value ↔ 句柄转换、临时帧建立/回收、ext_self 设置/恢复。
Value pyl_ext_hook_getattr(VM& vm, PluginObj* po, Str* name, int* err);
int   pyl_ext_hook_setattr(VM& vm, PluginObj* po, Str* name, Value v);
Value pyl_ext_hook_getitem(VM& vm, PluginObj* po, Value key, int* err);
int   pyl_ext_hook_contains(VM& vm, PluginObj* po, Value item, int* err);
int   pyl_ext_hook_iter(VM& vm, PluginObj* po, Value* out);
int   pyl_ext_hook_next(VM& vm, PluginObj* po, Value* out);
int64_t pyl_ext_hook_len(VM& vm, PluginObj* po, int* err);
Value pyl_ext_hook_repr(VM& vm, PluginObj* po, int* err);
char* pyl_zip_read_entry(VM& vm, const char* zip_path, const char* entry, uint32_t* out_len);
bool  pyl_zip_locate(VM& vm, const char* zip_path, const char* entry);
char* pyl_zip_extract(VM& vm, const char* zip_path, const char* entry);  // 返回真实路径（malloc）
void  pyl_zip_destroy(VM& vm);   // vm_destroy：读者 end + 落魄写态 finalize
void  rt_register_zip(VM& vm);   // zipfile 底座 natives（__zip_* / __zipw_*；core/zip.cpp）
void  rt_register_zlib(VM& vm);  // zlib 模块（runtime/zlib_mod.cpp）
void  rt_register_decimal_core(VM& vm);  // _decimal 模块（decimal 核心原语；runtime/decimal_mod.cpp）
void  rt_register_base64_core(VM& vm);
void  rt_register_csv(VM& vm);           // _csv 模块（csv 解析/写出内核；runtime/csv_mod.cpp；前端 stdlib/csv.pyl）
// _csv 对象面（csv_mod.cpp；core/vm 经此委托，状态机不外泄）
Value csv_dialect_construct(VM& vm, uint32_t args_base, int nargs, Dict* kw);
bool  csv_dialect_getattr(VM& vm, CsvDialect* d, Str* name, Value* out);
bool  csv_reader_next(VM& vm, Value reader, Value* out);   // false=耗尽；错误经 pyl_error/csv_throw 上抛
void rt_run_prelude(VM& vm);
void pyl_load_stdlib(VM& vm);
// 懒载内嵌回退：embed 构建下LAZY 名单模块无磁盘文件也可 import；非 embed 构建恒 nullptr
Module* pyl_import_embedded(VM& vm, const char* stem);
void pyl_set_argv(VM& vm, int argc, char** argv);
Value native_register_module(VM& vm, const char* modname);   // 返回 Module，往其 globals 塞函数

// number↔string（core/strconv.cpp）
Str*  int_to_str(VM& vm, int64_t i);
Str*  dbl_repr(VM& vm, double d);
uint32_t dbl_repr_to(char* buf, double d);  // 最少 64 字节缓冲；写入最短往返 repr，返回长度（不分配）
bool  str_to_int64(const char* s, uint32_t n, int64_t* out);   // 十进制整数
bool  str_to_double(const char* s, uint32_t n, double* out);
// locale 无关的 strtod：宿主 setlocale 后 '.' 可能不再是小数点（如德/法 locale），
// 直接用 strtod 会把 "1.5" 静默解析成 1。要求整串被消费（词法字面量/PLC/float() 同口径）。
bool  str_to_double_l10n(const char* s, double* out);
bool  num_underscores_ok(const char* s, uint32_t n, int base);  // 数字串下划线位置：只能夹在两个数字之间

// format 精简规格（core/strconv.cpp）：[[fill]align][width][.prec][type]
Str*  format_value(VM& vm, Value v, Str* spec);
// printf 风格 "fmt % ..."（%s %r %d %i %f %g %e %x %X %o %c %%，含宽/精度/对齐）
Str*  str_percent_format(VM& vm, Str* fmt, Value rhs);

// 测试钩子
int pyl_run_suite(VM& vm, const char* dir, bool stress);

// ---------------- GC pin：native 内新建对象的临时根 ----------------
// native（构造器/内置函数）在 C 局部新建容器后
void stack_ensure(VM& vm, Coroutine* co, uint32_t need);
void stack_shrink_memory(VM& vm, Coroutine* co);
// 预留虚拟地址栈（item 6）：os_out=1 时栈永不搬移（grow=commit）；失败返回 nullptr 由调用方回退 alloc_fn。
Value* stack_reserve(VM& vm, uint32_t want, uint32_t* size_out, uint8_t* os_out);
void   stack_release(VM& vm, Value* p, uint32_t size, uint8_t os);
// P1-2：活动 StrBuf 登记/摘除/longjmp 出口清理（vm.cpp 实现；owner=登记时vm.recover，清理只认本层——内层 execute 吞错不误清外层半成品）
void pyl_sb_register(VM& vm, StrBuf* sb);
void pyl_sb_unregister(VM& vm, StrBuf* sb);
void pyl_sb_cleanup(VM& vm, jmp_buf* owner);
// H14：C++ 容器/OS 句柄 longjmp 确定性清理（登记项由栈上 CxxGuard 持有）
void pyl_cxx_register(VM& vm, JmpCleanup* c);
void pyl_cxx_unregister(VM& vm, JmpCleanup* c);
void pyl_cxx_cleanup(VM& vm, jmp_buf* owner);
template <typename T>
struct CxxGuard {
  VM& vm;
  T* obj;
  JmpCleanup c;
  static void destroy(void* p, VM&) { static_cast<T*>(p)->~T(); }
  CxxGuard(VM& v, T* o) : vm(v), obj(o) {
    c.fn = &destroy;
    c.p = o;
    c.owner = nullptr;
    c.next = nullptr;
    pyl_cxx_register(v, &c);
  }
  ~CxxGuard() { pyl_cxx_unregister(vm, &c); }
  CxxGuard(const CxxGuard&) = delete;
  CxxGuard& operator=(const CxxGuard&) = delete;
};
// 裸 malloc/calloc 缓冲属主（pyl_read_file / pyl_zip_read_entry / pyl_zip_extract 等的返回值）：
// 配 CxxGuard<RawBufOwner> 使用；正常出口必须先 free 再置空 p，否则清理链二次释放。
struct RawBufOwner {
  char* p = nullptr;
  ~RawBufOwner() { free(p); }
};
void* pyl_realloc_checked(VM& vm, void* p, size_t oldsz, size_t newsz);
// 栈顶收缩：[new_top, old_top) 槽清 VAL_NONE。栈收缩=槽死亡契约：不清则帧间残留死值在后续深调用把 top 推回时落入根扫描区，mark 已回收对象 → UAF 写。
inline void stack_shrink_top(Coroutine* co, uint32_t new_top) {
  uint32_t old = co->stack_top;
#ifdef PYLUA_APICHECK
  if (new_top > co->stacksize) {  // 栈协议 APICHECK（Lua -DLUA_USE_APICHECK 同型）
    fprintf(stderr, "[apicheck] shrink_top 越界: %u > stacksize %u\n", new_top, co->stacksize);
    abort();
  }
#endif
  if (new_top < old) {
    co->stack_top = new_top;
    for (uint32_t i = new_top; i < old; i++) co->stack[i] = VAL_NONE;
  } else if (new_top > old) {
    co->stack_top = new_top;  // 语义完整性：入帧 bump 仍允许（不常用）
    if (new_top > co->dead_wm) co->dead_wm = new_top;  // 只抬不降：不把未清写区误标成清水区（审计-11 M3）
  }
}
// 栈顶抬升契约：活窗 [0, stack_top) 恒为已初始化值。cleared_from = 调用方合法写入终点（调用约定实参寄存器位于 maxstack 之外、先写后抬——[old_top, cleared_from) 是实参不得清）；[max(old_top, cleared_from), new_top) 统一清 VAL_NONE 后抬升。一切抬升点必须经此入口：旧分散 bump 曾把未写槽圈进活窗 → 根扫描标记旧帧残留 → 滞后 UAF（栈协议洞族，16:500 真身）
inline void stack_raise_top(Coroutine* co, uint32_t new_top, uint32_t cleared_from) {
  if (new_top <= co->stack_top) return;
#ifdef PYLUA_APICHECK
  if (new_top > co->stacksize || cleared_from > new_top || co->dead_wm < co->stack_top) {
    fprintf(stderr, "[apicheck] raise 契约违规: %u->%u cf=%u wm=%u size=%u\n",
            co->stack_top, new_top, cleared_from, co->dead_wm, co->stacksize);
    abort();
  }
#endif
  uint32_t from = cleared_from > co->stack_top ? cleared_from : co->stack_top;
  for (uint32_t i = from; i < new_top; i++) co->stack[i] = VAL_NONE;
  co->stack_top = new_top;
  // [old_top, cleared_from) 为调用方实参区（已写=可能脏）：只抬不降水位（审计-11 M3）
  if (new_top > co->dead_wm) co->dead_wm = new_top;
}
inline uint32_t gc_pin(VM& vm, Value v) {
  Coroutine* co = vm.co;
  if (co->roots_n == co->roots_cap) {
    uint32_t nc = co->roots_cap ? co->roots_cap * 2 : 64;
    co->roots = (Value*)pyl_realloc_checked(vm, co->roots,
        (size_t)co->roots_cap * sizeof(Value), (size_t)nc * sizeof(Value));
    co->roots_cap = nc;
  }
  uint32_t slot = co->roots_n++;
  co->roots[slot] = v;
  return slot;
}
inline void gc_unpin_at(Coroutine* co, uint32_t slot) {
#ifdef PYLUA_APICHECK
  if (slot >= co->roots_n) {  // 陈旧 / 越界句柄：错 unpin 致命
    fprintf(stderr, "[apicheck] gc_unpin: 句柄越界或陈旧 slot=%u n=%u\n",
            slot, co->roots_n);
    abort();
  }
#endif
  co->roots[slot] = VAL_NONE;
  if (co->roots_n == slot + 1) co->roots_n = slot;
}
inline void gc_unpin(VM& vm, uint32_t slot) { gc_unpin_at(vm.co, slot); }

// ============ LocalPin：局部 Value 的自动搬迁根 ============
// 与 PinGuard 的区别：PinGuard 只保证槽里的值是新的，调用方忘记 .get() 仍会拿到旧拷贝；
// LocalPin 直接持有“局部变量地址”，GC 根扫描对该地址执行 gc_mark_value，局部量本身随
// 搬迁更新——调用方不需要也无法忘记重取。单线程 VM：侵入链 + 计数水位，无原子/无锁。
// 生命周期纪律：LocalPin 必须声明在受保护调用之前，并在其返回后仍存活；只用于栈局部
// Value（不得指向已出作用域的变量，不得堆分配/拷贝）。
//
// 链节点 PinNode 是 POD（平凡析构）：调度循环本体禁非平凡析构局部（longjmp 穿越），
// 用裸 PinNode + pin_node_attach/detach——正常出口显式摘链，长跳出口按水位批量摘除。
struct PinNode {
  VM* vm; Value* p; PinNode* prev; PinNode* next; bool linked;
};
inline void pin_node_attach(VM& v, PinNode& n, Value& local) {
  n.vm = &v; n.p = &local; n.prev = nullptr; n.next = v.local_pins; n.linked = true;
  if (n.next) n.next->prev = &n;
  v.local_pins = &n;
  v.local_pin_n++;
}
inline void pin_node_detach(PinNode& n) {
  if (!n.linked) return;
  if (n.prev) n.prev->next = n.next;
  else if (n.vm->local_pins == &n) n.vm->local_pins = n.next;
  if (n.next) n.next->prev = n.prev;
  n.prev = n.next = nullptr;
  n.p = nullptr;
  n.linked = false;
  if (n.vm->local_pin_n) n.vm->local_pin_n--;
}
struct LocalPin : PinNode {
  explicit LocalPin(VM& vm_, Value& local) {
    pin_node_attach(vm_, *this, local);
  }
  ~LocalPin() { unlink(); }
  LocalPin(const LocalPin&) = delete;
  LocalPin& operator=(const LocalPin&) = delete;
  void unlink() { pin_node_detach(*this); }
  [[nodiscard]] Value get() const { return p ? *p : VAL_NONE; }  // 搬迁后的真相
  operator Value() const { return get(); }
  void set(Value v) { if (p) *p = v; }
};
// longjmp 水位：入口记 count；落点把被抛弃帧里的 LocalPin/PinNode 批量摘除（不跑析构）。
inline uint32_t pyl_localpin_mark(VM& vm) { return vm.local_pin_n; }
inline void pyl_localpin_land(VM& vm, uint32_t mark) {
#ifdef PYLUA_APICHECK
  if (vm.local_pin_n < mark) {
    fprintf(stderr, "[apicheck] LocalPin 水位倒挂: n=%u < mark=%u\n",
            vm.local_pin_n, mark);
    abort();
  }
#endif
  while (vm.local_pin_n > mark && vm.local_pins) {
    PinNode* n = vm.local_pins;
    vm.local_pins = n->next;
    if (vm.local_pins) vm.local_pins->prev = nullptr;
    n->prev = n->next = nullptr;
    n->p = nullptr;
    n->linked = false;
    vm.local_pin_n--;
  }
}
// ============ 构造窗守卫============
// 纪律条文：native/宿主层持有 fresh GC 对象（新建容器/迭代器/调用产物）跨重入调用点（pyl_hash/pyl_eq/pyl_strvalue/pyl_call 族/dict_set…——可跑用户__hash__/__eq__/__str__/__next__）必须用守卫或 pin 挂根；免挂须行内注释
// `// nopin: 理由`（trav_check.py R5/R6 执法）。
// 使用域限定：仅 native 层与宿主嵌入层（含 precall/prim_type_call 等被调度循环调用的独立函数）。
struct PinGuard {
  VM& vm; Coroutine* co; uint32_t slot;
  static constexpr uint32_t kNoSlot = 0xFFFFFFFFu;
  PinGuard(VM& vm_, Value v) : vm(vm_), co(vm_.co), slot(gc_pin(vm_, v)) {}
  ~PinGuard() { if (slot != kNoSlot) gc_unpin_at(co, slot); }
  PinGuard(const PinGuard&) = delete;
  PinGuard& operator=(const PinGuard&) = delete;
  void check_co() const {
#ifdef PYLUA_APICHECK
    if (vm.co != co) {
      fprintf(stderr, "[apicheck] PinGuard: 协程切换后仍使用原槽 (co=%p cur=%p)\n",
              (void*)co, (void*)vm.co);
      abort();
    }
#endif
  }
  void rebind(Value v) { check_co(); if (slot != kNoSlot) co->roots[slot] = v; }  // 换值不换槽（元素刷新形态）
  [[nodiscard]] Value get() const { check_co(); return slot != kNoSlot ? co->roots[slot] : VAL_NONE; }  // 搬迁后的真相
  // 放弃本根：longjmp 落点已按水位把槽批量作废时，析构不得再对陈旧槽 unpin
  void dismiss() { slot = kNoSlot; }
};
// fresh 容器/对象临时根：T 为 GCObject 派生类型指针（List*/Dict*/Set*/…）
template <typename T>
struct Rooted {
  VM& vm; uint32_t slot;
 private:
  T obj;  // 缓存：仅供本类内部调试读取；唯一真相是槽（get/operator*）
 public:
  Rooted(VM& vm_, T o) : vm(vm_), slot(gc_pin(vm_, v_ptrv(o))), obj(o) {}
  ~Rooted() { gc_unpin(vm, slot); }
  Rooted(const Rooted&) = delete;
  Rooted& operator=(const Rooted&) = delete;
  // 搬迁 GC：根槽才是真相；每次解引用都从槽重取。obj 缓存已私有化。
  [[nodiscard]] T get() const { return (T)v_ptr(vm.co->roots[slot]); }
  operator T() const { return get(); }
  T operator->() const { return get(); }
  void rebind(T o2) { obj = o2; vm.co->roots[slot] = v_ptrv(o2); }  // 换持（旧值交 GC）
};
// 迭代器+当前元素双根（元素 pin 咽喉点化后保留为纵深防御）：next 命中即刷新元素槽
struct IterGuard {
  VM& vm; Value it; uint32_t pit, pelem;
  IterGuard(VM& vm_, Value src)
      : vm(vm_), it(pyl_getiter(vm_, src)),
        pit(gc_pin(vm_, it)), pelem(gc_pin(vm_, VAL_NONE)) {}
  ~IterGuard() { gc_unpin(vm, pelem); gc_unpin(vm, pit); }
  IterGuard(const IterGuard&) = delete;
  IterGuard& operator=(const IterGuard&) = delete;
  bool next(Value* out) {
    if (!pyl_iternext(vm, vm.co->roots[pit], out)) return false;  // 迭代器可能被搬迁：从根槽重取
    vm.co->roots[pelem] = *out;
    return true;
  }
  void rebind(Value v) { vm.co->roots[pelem] = v; }
};
// StrBuf 登记守卫：根治"多路径出口漏摘登记"（死栈帧滞留活动链 → 后续cleanup 对其 free_buf = SEGV）。
struct SbGuard {
  VM& vm; StrBuf* sb;
  SbGuard(VM& vm_, StrBuf& s) : vm(vm_), sb(&s) { pyl_sb_register(vm_, sb); }
  ~SbGuard() { pyl_sb_unregister(vm, sb); }
  SbGuard(const SbGuard&) = delete;
  SbGuard& operator=(const SbGuard&) = delete;
};
// HandleScope 水位：roots 数组的精确上界。批量 pin 一次性回收，LIFO 配对。
inline uint32_t gc_pin_frame(VM& vm) { return vm.co->roots_n; }
inline void gc_unpin_frame(VM& vm, uint32_t frame) { vm.co->roots_n = frame; }

// ============ 作用域根（精确根）============
// native/host 的唯一临时根机制：所有跨 safepoint 的活值必须进入 roots[0, roots_n)。
struct RootScope {
  // 可变槽句柄：只在所属作用域内有效（出作用域即失效；无代际校验——它不跨函数传递）。
  struct Slot { uint32_t idx; };
  VM& vm; Coroutine* co; uint32_t wm;
  explicit RootScope(VM& vm_) : vm(vm_), co(vm_.co), wm(co->roots_n) {}
  ~RootScope() {
#ifdef PYLUA_APICHECK
    if (vm.co != co || co->roots_n < wm) {  // 协程被切换 / 水位被压到作用域入口之下
      fprintf(stderr, "[apicheck] RootScope 析构: vm.co 变更或水位倒挂 (roots %u < %u)\n",
              co->roots_n, wm);
      abort();
    }
#endif
    co->roots_n = wm;
  }
  RootScope(const RootScope&) = delete;
  RootScope& operator=(const RootScope&) = delete;
  // 方案一（本轮）：删除返回原值的 keep。
  //   pin(v)            —— 只挂根、不返回；用于“钉住即可、后续不再取旧值”的现场。
  //   slot(v)/get(s)    —— 会换值的槽；可搬对象一律走这条。
  //   keep_nonmoving(p) —— 仅限结构性非移动类型（Type/Proto/Module/Coroutine/...），
  //                        返回原指针；可搬类型没有重载，误用即编译失败。
  void pin(Value v) { gc_pin(vm, v); }
  Slot slot(Value v) { return Slot{gc_pin(vm, v)}; }      // 可变槽（累加器 / 当前元素）
  void set(Slot s, Value v) { co->roots[s.idx] = v; }     // 换值不换槽
  [[nodiscard]] Value get(Slot s) const { return co->roots[s.idx]; }
#define PYL_KEEP_NONMOVING(T) \
  T* keep_nonmoving(T* p) { if (p) gc_pin(vm, v_ptrv(p)); return p; }
  PYL_KEEP_NONMOVING(Type)
  PYL_KEEP_NONMOVING(Proto)
  PYL_KEEP_NONMOVING(Module)
  PYL_KEEP_NONMOVING(Coroutine)
  PYL_KEEP_NONMOVING(FrameObj)
  PYL_KEEP_NONMOVING(MonitorState)
  PYL_KEEP_NONMOVING(File)
  PYL_KEEP_NONMOVING(Regex)
  PYL_KEEP_NONMOVING(ReMatch)
  PYL_KEEP_NONMOVING(Decimal)
  PYL_KEEP_NONMOVING(DecCtx)
  PYL_KEEP_NONMOVING(CsvDialect)
  PYL_KEEP_NONMOVING(CsvReader)
  PYL_KEEP_NONMOVING(CsvWriter)
  PYL_KEEP_NONMOVING(Channel)
  PYL_KEEP_NONMOVING(ThreadH)
  PYL_KEEP_NONMOVING(WeakRef)
  PYL_KEEP_NONMOVING(PluginObj)
  PYL_KEEP_NONMOVING(Shape)
  PYL_KEEP_NONMOVING(Native)
  PYL_KEEP_NONMOVING(Upvalue)
  PYL_KEEP_NONMOVING(LruCache)
#undef PYL_KEEP_NONMOVING
};

// ============ NoGCGuard / typed Root<T> / Handle<T> ============
// M2：把“解包裸指针”变成必须出示令牌的显式动作。
// Release 下 NoGCGuard 为空类；APICHECK 下维护 vm.no_gc_depth，GC/重入入口断言为 0。
struct NoGCGuard {
#ifdef PYLUA_APICHECK
  VM& vm;
  explicit NoGCGuard(VM& vm_) : vm(vm_) { ++vm.no_gc_depth; }
  ~NoGCGuard() { if (vm.no_gc_depth) --vm.no_gc_depth; }
  NoGCGuard(const NoGCGuard&) = delete;
  NoGCGuard& operator=(const NoGCGuard&) = delete;
#else
  explicit NoGCGuard(VM&) {}
  NoGCGuard(const NoGCGuard&) = delete;
  NoGCGuard& operator=(const NoGCGuard&) = delete;
#endif
};

inline void gc_assert_allowed(VM& vm, const char* site) {
#ifdef PYLUA_APICHECK
  if (vm.no_gc_depth != 0) {
    fprintf(stderr, "[apicheck] FATAL: GC/reentry at %s inside NoGCGuard (depth=%u)\n",
            site ? site : "?", vm.no_gc_depth);
    abort();
  }
#else
  (void)vm;
  (void)site;
#endif
}

template <class T>
class Handle;

// Root<T>：占一个精确根槽；析构退回。T 的首成员必须是 GCObject h（旧对象模型不继承）。
template <class T>
class Root {
 public:
  Root(VM& vm, T* obj) : vm_(&vm), idx_(gc_pin(vm, v_ptrv(obj))) {}
  explicit Root(VM& vm, Value v) : vm_(&vm), idx_(gc_pin(vm, v)) {}
  ~Root() {
    if (vm_ && idx_ != 0xFFFFFFFFu) gc_unpin_at(vm_->co, idx_);
  }
  Root(const Root&) = delete;
  Root& operator=(const Root&) = delete;

  [[nodiscard]] Handle<T> handle() const;
  [[nodiscard]] Value value() const { return vm_->co->roots[idx_]; }
  void set(Value v) { vm_->co->roots[idx_] = v; }
  void set(T* p) { set(v_ptrv(p)); }
  // 裸指针只能凭 NoGCGuard 取出；每次调用都从根槽重读最新地址。
  [[nodiscard]] T* raw(const NoGCGuard&) const {
    return reinterpret_cast<T*>(v_ptr(value()));
  }

 private:
  template <class U>
  friend class Handle;
  VM* vm_;
  uint32_t idx_;
};

// Handle<T>：Root 的只读索引视图；只能由 Root<T> 构造。
template <class T>
class Handle {
 public:
  Handle(const Root<T>& r) : vm_(r.vm_), idx_(r.idx_) {}
  Handle(const Handle&) = default;
  Handle& operator=(const Handle&) = default;

  Handle(T*) = delete;
  Handle& operator=(T*) = delete;

  [[nodiscard]] Value value() const { return vm_->co->roots[idx_]; }
  [[nodiscard]] T* raw(const NoGCGuard&) const {
    return reinterpret_cast<T*>(v_ptr(value()));
  }

 private:
  VM* vm_;
  uint32_t idx_;
};

template <class T>
Handle<T> Root<T>::handle() const {
  return Handle<T>(*this);
}
// HandleScope / RootFrame 是 RootScope 的显式命名别名（同一套 roots 水位）。
using HandleScope = RootScope;
using RootFrame = RootScope;

// ============ 禁 GC 守卫============
// 构造把禁 GC 计数加一并登记，析构出栈并把计数恢复成构造时的值。
struct GcPause {
  VM& vm; uint32_t idx;
  explicit GcPause(VM& vm_) : vm(vm_), idx(pyl_gc_pause_enter(vm_)) {}
  ~GcPause() { pyl_gc_pause_leave(vm, idx); }
  GcPause(const GcPause&) = delete;
  GcPause& operator=(const GcPause&) = delete;
};

// ============ 搬迁冻结守卫 ============
// 复杂 native 算法仍持裸对象指针/缓冲时使用：只禁止复制搬迁，GC 照常回收（存活值仍须挂根）。
// 必须与 CxxGuard 配对使用，保证 longjmp 落点经清理链撤销（单独 RAII 在 longjmp 下不会析构）：
//   MoveFreeze mf(vm); CxxGuard<MoveFreeze> gmf(vm, &mf);
struct MoveFreeze {
  VM& vm;
  explicit MoveFreeze(VM& vm_) : vm(vm_) { vm.gc.move_freeze++; }
  ~MoveFreeze() { vm.gc.move_freeze--; }
  MoveFreeze(const MoveFreeze&) = delete;
  MoveFreeze& operator=(const MoveFreeze&) = delete;
};

}  // namespace pyl

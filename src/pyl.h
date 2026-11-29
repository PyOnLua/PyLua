// pyl.h — PyLua 内部统一头：值表示(NaN-Boxing)、指令集、对象模型、GC、VM、运行时 API。
// 见 docs/技术方案.md。内核风格：无 C++ 异常/RTTI；调度循环内禁非平凡析构局部对象。
#pragma once

// 语言版本单一来源（v0.14 起，三段位）：POSIX 系统库槽 /usr/lib/pylua<PYLUA_VERSION>、
// sys.version 串共用（勿散落字面量）
#define PYLUA_VERSION "0.14.0"

#include <cstdint>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <csetjmp>
#include <cstdarg>
#include <cmath>

#include "host/pylua_ext.h"  // 插件公共 C ABI（pyl_obj_hooks/pyl_ApiV1；loadlib v0.12）——
                             // 自含 C99，无核心依赖；插件作者只包含它即可开发 .pil

namespace pyl {

class VM;

// ============================================================
// §3 值与内存表示：NaN-Boxing（技术方案 §3.1）
// ============================================================
using Value = uint64_t;
struct GCObject;

namespace box {
constexpr Value PAYLOAD = 0x0000FFFFFFFFFFFFull;
constexpr uint64_t TAG_NAN    = 0x7FF8;  // 规范化 double NaN
constexpr uint64_t TAG_PTR    = 0x7FFC;  // 堆对象指针(低48位)
constexpr uint64_t TAG_INT    = 0x7FFD;  // int48
constexpr uint64_t TAG_SINGLE = 0x7FFE;  // 单例(低16位枚举)
constexpr uint64_t TAG_MISC   = 0x7FFF;  // 预留
}

// 单例
constexpr Value VAL_NONE      = (0x7FFEull << 48) | 0;
constexpr Value VAL_TRUE      = (0x7FFEull << 48) | 1;
constexpr Value VAL_FALSE     = (0x7FFEull << 48) | 2;
constexpr Value VAL_STOPITER  = (0x7FFEull << 48) | 3;  // 迭代耗尽内部哨兵
constexpr Value VAL_UNDEF     = (0x7FFEull << 48) | 4;  // 未初始化寄存器/已删槽位
// 批次2（2026-11-28）：OP_SELF 无绑定形态的 A+1 哨兵——CALL/TAILCALL 入口 k=1 时
// 检测并消费（callee 下移一格吃掉），仅存活于 SELF→CALL 两指令窗的寄存器暂存区，
// 不入常量池/不序列化/不出现在任何用户可见位置
constexpr Value VAL_NOSELF    = (0x7FFEull << 48) | 5;

inline uint64_t vtag(Value v) { return v >> 48; }
// 0x7FF8 高位 = 规范化 double NaN（v_dblv 产物）——必须留在 double 域；
// tagged 域为 0x7FF9..0x7FFF（实际使用的指针/整数/单例 tag 均在此区间）。
// 若把 0x7FF8 算作 tagged，float('nan')/sqrt(-1) 会变成既非数也非指针的幽灵值。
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

// ============================================================
// §6.1 指令编码：op(7) A(8) k(1) B(8) C(8)，Lua 5.4 同型
// ============================================================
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
  // v0.2.2 追加（置于尾部：指令编码即 op 下标，保证既有 .plc 兼容）
  OP_NEWSET, OP_SET_INSERT,
  OP_SETKWDEF,
  OP_ISNONE,  // R[A] = (R[B] is None)（空安全操作符支撑，v0.3.4）
  OP_TRYGETFIELD, OP_TRYGETTABLE,  // ??. 全吞取值：miss → None（v0.3.5）
  OP_TAILCALL,  // v0.12 尾调用（语言级 TCO）：return f(...) 帧复用不压 CallInfo
  OP_EXTEND,    // 属性指令名字常量下标的高位（EXTENDED_ARG 同型：ext = ext<<8 | C；紧邻前置属性指令）
  // 批次5C-C5（2026-11-29，尾加；.plc 版本随之 bump）：f-string 插值转换超指令——
  // 免 GETGLOBAL str/repr + CALL 三连。TOSTR = str(x) 快路径（str 直通/int/double 直排，
  // 其余 pyl_strvalue）；TOREPR = repr(x)（int/double 直排，其余 pyl_repr）
  OP_TOSTR,
  OP_TOREPR,
  // 批次5C-C1（2026-11-29，尾加）：比较+跳转融合——skip-next 语义（比较成立则 pc+=2
  // 跳过紧随的 JMP 进循环体，否则 pc+=1 落入 JMP 出口）。iABC{A=left B=right
  // C=慢路径 dst 临时寄存器}；快路径 int48×int48 直比免布尔物化与 JMPF 分派
  OP_FCMPLT, OP_FCMPLE, OP_FCMPGT, OP_FCMPGE, OP_FCMPEQ, OP_FCMPNE,
  // 批次5C-C2（2026-11-29，尾加）：立即数算术——iAsBx 直装立即数（±65535），免 LOADI
  // + 算术两条；慢路径物化 v_int48(sBx) 作右操作数走 pyl_arith（越 int48 的常量码侧回落普通 ADD）
  OP_ADDI, OP_SUBI, OP_MULI,
  // 原位变体（k 位在 iAsBx 编码中与 Bx 位重叠不可用——**+= 形态语义（__iXxx__ 优先）
  // 需独立操作码**；数值操作数两路恒同（inplace 对非指针恒回落 pyl_arith）
  OP_IADDI, OP_ISUBI, OP_IMULI,
  // 批次5C-C3（2026-11-29，尾加）：range 循环寄存器化（Lua FORPREP/FORLOOP 同型）——
  // 每循环入口省 Range+Iter 两次 GC 分配。FORPREP iAsBx {A=源槽 sBx=空循环跳转偏移}：
  // 源=T_RANGE 则 A..A+2 落 cur/stop/step 三状态槽（数值模式）并做空循环短路；
  // 否则 pyl_getiter 物化 Iter 入 A（通用模式——range 重绑/自定义 __iter__ 照常）。
  // FORLOOP iABC {A=状态块 B=循环变量槽}：数值模式 int48 直步进（__int128 越界升箱恒稳写）；
  // 通用模式 pyl_iternext。有值 pc+=1 跳过紧随的 JMP exit 进循环体、耗尽落入该 JMP（skip-next
  // 协议同 FORITER/C1 融合比较——FORLOOP 后必须紧跟一条 JMP）；回边挂 prof_sample（cProfile
  // 采样安全点）
  OP_FORPREP, OP_FORLOOP,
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
  return (Instruction)op | ((a & 0xFF) << 7) | ((c & 0xFF) << 16) | ((b & 0xFF) << 24);
}
constexpr Instruction mk_iABCk(Op op, int a, int b, int c, int k = 1) {
  return mk_iABC(op, a, b, c) | ((Instruction)(k & 1) << 15);  // k 位（bit15）：
  // iABC 专用空闲位（iABx/iAsBx 的 Bx 含 bit15——两类指令编码域不交叉）。
  // v0.12 #2：算术指令 k=1 = 原位增强赋值语义（__iXxx__ 协议 + 内建容器原位）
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

// ============================================================
// §4 堆对象模型
// ============================================================
enum TypeTag : uint8_t {
  T_STR, T_LIST, T_DICT, T_TUPLE, T_INT64, T_RANGE, T_SLICE,
  T_PROTO, T_FUNCTION, T_NATIVE, T_BOUND, T_WRAPPER, T_UPVAL,
  T_TYPE, T_INSTANCE, T_MODULE, T_COROUTINE, T_ITER, T_SUPER,
  T_SET, T_FILE, T_REGEX, T_REMATCH, T_DICTVIEW,
  T_BIGINT,  // 任意精度整数（尾部追加；.plc 不序列化 TypeTag 本身）
  T_BYTES, T_BYTEARRAY,  // 字节串/可变字节数组（尾部追加，v0.10；b'' 常量池走 serial tag6）
  T_CHANNEL, T_THREAD,   // threads 模块（v0.10）：句柄式——实体在 native 注册表（channel.cpp）
  T_WEAKREF,  // weakref 模块（v0.12）：弱引用对象（referent 不入 trav——弱语义本体）
  T_PLUGIN,   // 二进制扩展库对象（loadlib，v0.12）：句柄式——self=插件纯 C 状态，
              // 属性分发经 pyl_obj_hooks 钩子表；trav 无子引用（self 禁持脚本值）
  T_DECIMAL,  // decimal 值（v0.15，libmpdec 底座）：d → mpd_t（void* 装载——本头不引
              // libmpdec，embed-kit 头件零依赖；GC 回收经 dec_free_mpd→mpd_del）
  T_DECCTX,   // decimal Context：mpd 上下文参数（标量直存）+ flags/traps 集合视图 +
              // capitals + with 语句 saved 槽（trav 标记三个脚本引用）
  T_U32STR,   // UTF-32 码点串 u32str（2026-11-24 u32str 轮，尾部追加）：内联 uint32 柔性
              // 数组；无子引用/无裸资源（trav/free 共享 no-op）
  T_CSVDIALECT, T_CSVREADER, T_CSVWRITER,  // _csv（2026-11-24 csv 轮，尾部追加）：
              // Dialect（参数标量化直存）/reader（解析状态机，自身即迭代器）/writer
              //（writerow 拼行调 write）——CPython _csv.c 同型三对象；方法表挂 csv_mod.cpp
  T_MAPPINGPROXY,  // 类的 __dict__ / vars(cls) 的只读视图（typing 轮 3d-2，尾部追加）：
              // 包一个 Dict*，读操作全部转发、写操作报 TypeError——CPython mappingproxy 同型
  T_MEMVIEW,  // 内存视图 memoryview（本次轮，尾部追加）：零拷贝共享 bytes/bytearray 数据面；
              // owner 以 Value 持有（trav 挂根），data 是基数据区偏移快照——bytearray 导出计数
              //（exports>0 禁一切变长，CPython 同款 BufferError）保证块不搬移，bytes 本身
              // 不可变 → 指针恒有效
  T_NATITER,  // 惰性原生迭代器（2026-11-28 迭代器语义轮，尾部追加）：map/filter/zip/
              // iter(callable, sentinel) 四型共用——kind 分派见 NatIter 结构注
  T_ARRAY,  // 类型化数组 array.array（2026-11-28 批次3b，尾部追加）：typecode 决定的
            // 连续原生存储（int8..uint64/float32/float64，非 Value 装箱）；布局同 ByteArray
            //（指针+size/cap+导出计数），data 无脚本引用（trav no-op）；方法表 array_mod.cpp
  T_LRU,    // lru_cache 原生内核（2026-11-28 批次5B-B8，尾部追加）：functools.lru_cache 的
            // 真 LRU 包装对象（命中 O(1) 重排 + 有界淘汰）；precall T_LRU 分派进 lru_call；
            // 结构/语义见 LruCache 注（lru_mod.cpp 持方法表）
  T_COUNT
};

struct GCObject { GCObject* next; uint32_t size; uint8_t tt; uint16_t marked; };

struct Str       { GCObject h; uint32_t hash; uint32_t len; char data[]; };
// 字节串（v0.10）：Str 同型布局（无 NUL 终止）。len 恒字节数；索引/切片/len/in 全按
// 字节（str 为 UTF-8 码点级——语义域分离）。hash 与同内容 str 一致（同 FNV 函数）；
// eq/cmp 跨 bytes/bytearray 按内容（CPython 一致），跨 str 恒不相等
struct Bytes     { GCObject h; uint32_t hash; uint32_t len; char data[]; };
struct Int64     { GCObject h; int64_t v; };
// 任意精度整数（v0.5，D8 bignum 落地）：base 10^9 小端肢 + 独立符号；
// 规范化（无前导零肢；零 = len 0, neg 0）。不变量：|v| 在 i64 界内的整数
// 永不以 BigInt 存在（构造统一经 bi_canonical 降级为 int48/Int64）→
// 三种整数表示的取值域互斥（eq/hash/序列化据此简化）
struct BigInt    { GCObject h; uint32_t len; uint8_t neg; uint32_t limbs[]; };
struct List      { GCObject h; Value* items; uint32_t size; uint32_t cap; };
struct Entry     { Value k; Value v; };
// generic（2026-11-25）：1=条目块在 ecap 个条目之后再接 ecap 个 uint64 的哈希备注区（与
// 条目按下标平行），记"备注键"入表时算好的哈希。只有含备注键（见 object.cpp key_needs_memo）
// 的字典才转成这个布局，普通字典零开销；占 version 之后的尾部填充，sizeof(Dict) 不变
struct Dict      { GCObject h; Entry* entries; uint32_t ecap; uint32_t esize; uint32_t elive;
                   // head：首个可能存活的条目下标（[0,head) 全死；head<esize ⇒ entries[head] 与
                   // entries[esize-1] 均存活）。set.pop 自此起扫、dict.popitem 自尾取——两头的
                   // 死槽各自不再重扫，均摊 O(1)（2026-11-28 批次5A-A2；占 elive 后的对齐填充，
                   // sizeof(Dict) 不变）。维护点：pyl_new_dict / dict_clear / dict_rehash 置 0，
                   // dict_after_delete 前移
                   uint32_t head;
                   uint32_t* index; uint32_t icap; uint32_t dead; uint64_t gen; uint32_t version;
                   uint8_t generic; };
// version：内容版本（set/del ++），内联缓存失效依据
struct Tuple     { GCObject h; uint32_t len; uint32_t hash; uint8_t hash_ok; Value items[]; };
struct Range     { GCObject h; int64_t start, stop, step; };
struct Slice     { GCObject h; uint8_t flags; int64_t lo, hi, st; };  // flags: 1 has_lo 2 has_hi 4 has_st
struct Upvalue   { GCObject h; Value* slot; Value closed; Upvalue* next_open; };
struct UpvalDesc { Str* name; uint8_t instack; uint8_t idx; };
// hend（v0.13 raise-from）：handler 区间终点（RERAISE 后合并点）。隐式 __context__
// 判据 = pc ∈ [handler, hend)——子句体仅经 unwind 落入（静态不可达跳过）→ 区间内
// ⟺ 该 try 的 except 正在处理异常。旧 .plc（v5-）读侧置 0：区间空恒不命中，退化安全
struct TryBlock  { uint32_t start, end, handler; uint8_t depth; uint32_t hend; };

// 内联缓存槽（按指令 PC 侧表索引；技术方案 §5.3）
// FIELD: key1=类型指纹(instance→Type* / 原生→tt<<8)  key2=name*  ver1=dict->version
// GLOBAL: key1=env Dict*  key2=name*  ver1=env->version  ver2=builtins->version
// SLOT(v0.6 属性 inline slots): key1=实例指针(低48位)|entry下标(高16位)  key2=name*
//   ver1=type->dict->version  ver2=attrs->gen——读写共用；命中直访 entries[下标]
//   （覆写不 bump gen → 读写交替不失效；新键/删除/rehash → gen 失效重验）
struct ICSlot {
  uintptr_t key1, key2;
  Value val;
  uint32_t ver1, ver2;
  uint8_t kind;   // 0 空 1 FIELD_METHOD(需现场 bind) 2 FIELD_VALUE 3 GLOBAL 4 FIELD_SLOT(entry-index)
                  // 5 GLOBAL_SLOT(全局名 entries 下标缓存——同键覆写不失效，gen 变才失效；2026-11-28 批次1c)
  uint8_t valid;
};

struct Proto {
  GCObject h; Str* name; Str* source; Str* module_name;
  Instruction* code; uint32_t ncode; uint32_t* lines;
  uint16_t* cols;   // 指令起始列（诊断；仅源码编译路径，.plc 加载恒 null）
  Value* k; uint32_t nk;
  Proto** protos; uint16_t nprotos;
  UpvalDesc* upvals; uint8_t nupvals;
  Str** param_names; uint8_t nparam_names;
  Str** kwonly_names; uint8_t nkwonly;   // 仅关键字形参名（帧内位于 **kwargs 之后）
  TryBlock* tryb; uint16_t ntry;
  ICSlot* ics;                    // 内联缓存侧表（懒分配，长度 ncode）
  uint8_t numparams; uint8_t ndefaults; uint8_t is_vararg; uint8_t has_kwargs;
  uint8_t maxstack;
  uint8_t nposonly;   // param_names 开头的仅位置形参数（`/` 之前，PEP 570；.plc v12+ 尾段）。占原 maxstack
                      // 后填充字节里的一个（proto 按 memset 0 建，缺省 0）
  uint8_t pad_[2];
  uint32_t flags;
  Str* doc;         // 函数文档串（.plc v8+ 追加段；null=无）
  Str* qualname;    // 限定名（.plc v8+；null=无，如模块 Proto）——GC trav 挂根
  uint32_t first_line;  // def/class 语句行（.plc v8+；0=未知）
  Str* annot;   // v0.12：注解源码串（ 分隔 name/src 对；null=无注解——GC trav 挂根）
};
enum ProtoFlags : uint32_t { PF_GENERATOR = 1, PF_CLASSBODY = 2, PF_VARARGS = 4 };
// attrs：函数属性字典=__dict__（惰性建；nullptr=从未挂过属性）——__wrapped__/任意属性
// slots：槽位属性的覆写（__name__/__qualname__/__doc__/__module__；惰性建）。CPython 里这些是
// 函数对象上的 getset 槽位、不进 __dict__，故与 attrs 分开存
struct Function { GCObject h; Proto* p; Upvalue** upvals; uint8_t nupvals; List* defaults;
                  List* kw_defaults; Dict* attrs; Dict* slots; };  // kw_defaults：仅关键字形参默认值（VAL_NONE=必填）
using NativeFn = Value (*)(VM& vm, uint32_t args_base, int nargs, Dict* kw);  // 索引式栈参数 + 关键字参数
struct Native   { GCObject h; Str* name; NativeFn fn; void* user; };  // user：宿主绑定层桥接载荷
struct Bound    { GCObject h; Value self; Value func; };
enum WrapKind : uint8_t { W_PROPERTY, W_CLASSMETHOD, W_STATICMETHOD };
struct Wrapper  { GCObject h; uint8_t kind; Value a, b; };  // property: a=fget b=fset; class/static: a=fn
// meta：元类（vm_create 收尾统一置 type，脚本类建类时按基类推导；nullptr 只出现在 vm_create
// 建立 type 对象之前的窗口）。bases/nbases：直接基类数组（内联在 mro 容量之后；零基类的
// 脚本类记注入的 object；内建类型不记、按其 MRO 推出）。qualname：限定名（CPython 3.13+ 里是
// 类对象的槽位，不在类字典；内建类型=类名）。
// tp_flags：CPython Py_TPFLAGS 对齐的公开标志位（u32；建类时算好，热路径只做位测；
// __flags__ 属性直读——位值与 CPython 3.15.2 逐位一致）。脚本类 = 22044（INLINE_VALUES|
// MANAGED_WEAKREF|MANAGED_DICT|HEAPTYPE|BASETYPE|READY|HAVE_GC——布局位仅指 __flags__
// 数值对齐，不代表本引擎内部布局）。内建类型逐类型赋 CPython 实测值（见 runtime.cpp
// vm_create 的 TF_VALUE 表）；prelude 异常类/ellipsis 在 rt_run_prelude 尾特例赋静态值。
// payload_kind：实例携带的内建载荷种类（0xFF=无）。vm_flags：引擎私有位（不进 __flags__）。
struct Type     { GCObject h; Str* name; Dict* dict; Type** mro; Type* meta; Type** bases; Str* qualname;
                  uint16_t nmro; uint8_t prim_kind; uint8_t payload_kind; uint32_t tp_flags; uint32_t vm_flags; uint32_t nbases;
                  // MRO 戳缓存（2026-11-28 批次5B-B2）：type_dict_epoch 全局纪元在类字典任一
                  // 变更点递增（type_setattr/delattr_default、create_class 尾），不符才重算
                  // O(MRO) 戳——原实现每条实例属性指令（含 IC 命中）都重算。分配点须清零
                  //（gc_alloc 不清零；mro_epoch 垃圾值碰巧等于当前纪元=用垃圾戳）
                  uint32_t mro_stamp; uint32_t mro_epoch;
                  List* subclasses_wrefs; };  // M-4：直接子类的弱引用表（type.__subclasses__ 数据源；不保活）
// CPython Py_TPFLAGS 位值（Include/object.h 3.15.2 逐条对抄；仅取有观察面/判定面的）
enum PyTypeFlagsC : uint32_t {
  TFC_BASETYPE     = 1UL << 10,  // 可被子类化（n_create_class 建类判定；缺位 → "type 'X' is not an acceptable base type"）
  TFC_IMMUTABLETYPE = 1UL << 8,  // 类型对象不可写删属性（type_setattr/delattr_default 拦截）
  TFC_HEAPTYPE     = 1UL << 9,   // 动态建类
};
// 引擎内部位（不进 __flags__；与 CPython 位域分离，避免位值冲突）
enum VMTypeFlags : uint32_t { TF_HAS_NEW = 1 };  // MRO 里有 object 之外的 __new__：实例化先调 __new__（建类时算）
// 元类 __call__ 分派不再用静态位（2026-11-28 H-4）：建类末尾才置位会漏 __init_subclass__
// 内的 cls()，元类动态增删 __call__ 后失步——precall 现场沿元类 MRO 直查（带自定义元类的
// 类极少、MRO 浅，无热点代价）
// payload：内建载荷（内建类型子类的实例携带一个普通内建值；VAL_UNDEF=无）
struct Instance { GCObject h; Type* type; Dict* attrs; uint32_t attrs_version; Value payload; };
struct Module   { GCObject h; Str* name; Dict* globals; };
struct Iter     { GCObject h; Value src; int64_t pos; uint64_t gen; };
// 惰性原生迭代器（2026-11-28 迭代器语义轮，尾部追加）：map/filter/zip/iter(callable, sentinel)
// 的共用载体——CPython 四个专有迭代器折成一个 tag + kind 分派；类型名经 PK 分流出 map /
// filter / zip / callable_iterator 四个类型对象（type(map(...)) 报 'map'，CPython 同）。
// its 尾部内联 n 个子迭代器（map n≥1 / filter 恒 1 / zip 0..N / callable 0）；fn、sentinel
// 按 kind 取用（fn/sentinel/its 全是 Value——trav 挂根）；strict 仅 zip。
// 耗尽后恒停（不复位）；函数/谓词抛 StopIteration = 耗尽信号（CPython list(map(...)) 实测
// 吞掉不传播——消费端把该 StopIteration 视作迭代结束）
struct NatIter  { GCObject h; uint8_t kind;   // 1=map 2=filter 3=zip 4=callable 5=enumerate 6=reversed
                  uint8_t strict;             // zip strict=（关键字实参，CPython 位置传 True 走可迭代检查报错）
                  Value fn;                   // map 变换 / filter 谓词（VAL_NONE=真值过滤）/ callable
                  Value sentinel;             // callable 形的停止值（== 比较）
                  // 批次5E-#7：enumerate 的下一序号 / reversed 的当前下标（-1=耗尽）
                  int64_t aux;
                  int32_t n;                  // 子迭代器个数
                  Value its[]; };
inline Value* ni_its(NatIter* it) { return (Value*)((char*)it + sizeof(NatIter)); }
// super() 代理：沿 obj 的 MRO 从 cls 之后查找。bind：取到的方法绑定到谁（VAL_UNDEF = 绑定到 obj）。
// 元类方法里需要它——super().__call__ 沿元类的 MRO 找到 type.__call__，但绑定到方法的首参 cls
//（被实例化的类；CPython: f.__self__ is cls），而 obj 是元类本身（查找范围的依据）
struct Super    { GCObject h; Type* cls; Value obj; Value bind; };
// set / frozenset：条目复用 Dict 键空间（值恒 None）；frozen=1 → frozenset（可哈希、禁改）
struct Set      { GCObject h; Dict* items; uint8_t frozen; };
// 可变字节数组（v0.10）：data 由 alloc_fn 管理（gc_free_payload 释放；倍增同 list）。
// exports（本次轮 memoryview 轮）：活动视图导出计数——>0 时一切变长操作（append/extend/
// +=/delitem/变长切片赋值）抛 BufferError（CPython bytearray _canresize 同款契约）；
// 同长度内容写不受限。视图 GC 死亡/显式 release 归还计数
struct ByteArray { GCObject h; uint8_t* data; uint32_t size; uint32_t cap; uint32_t exports; };
// array.array：tc 为型码索引（'b'..'d' 十二型，'u' 弃用不实现——见 array_mod.cpp 表）；
// size/cap 以元素计（字节数 = size * itemsize）；exports 同 ByteArray 导出门禁
struct Array     { GCObject h; uint8_t* data; uint32_t size; uint32_t cap; uint32_t exports; uint8_t tc; };
// lru_cache 原生内核（2026-11-28 批次5B-B8）：真 LRU——命中 O(1) 摘挂重排到尾、有界淘汰
// 摘头。槽位数组（LruSlot）是 vm.alloc_fn 托管的裸数组，trav 逐槽挂 key/val（Dict 条目
// 区同型）；free_list 串接空槽（free_head，-1 尽）。map：键元组 → v_int48(槽下标)。
// maxsize<0 = 无界。调用路径见 precall T_LRU → lru_call（lru_mod.cpp）
struct LruSlot   { Value key, val; int32_t prev, next; };
struct LruCache  { GCObject h; Value fn; int64_t maxsize; uint8_t typed;
                   uint64_t hits, misses; Dict* map; LruSlot* slots;
                   uint32_t cap, count; int32_t head, tail, free_head; };
// 文件对象（open()）：fp 归属本对象；GC 兜底 close（gc_free_payload）；
// binary=1（'b' 模式）→ read/readline 产 bytes、write 收 str|bytes（v0.10）
// enc/errs：v0.11 多编码文本 I/O（nullptr = utf-8 透明快路径；读经 pyl_codec_decode/写经 encode）
// std（v0.12）：1=sys.stdout 2=sys.stderr——fp 恒 nullptr，实流运行时解析 vm.out/
// vm.errout（suite 捕获重定向兼容）；禁显式 close、GC free 钩子跳过 fclose
struct File     { GCObject h; FILE* fp; uint8_t writable; uint8_t closed; uint8_t binary;
                  Str* enc; Str* errs; uint8_t std; Str* name; Str* mode_s;
                  // 二进制读软件缓冲（2026-11-28 批次5B-B4；CPython BufferedReader 同型收缩版）：
                  // 首次二进制 readline 激活（rbuf_on=1），此后 read 族先排空再 fread、seek 丢弃、
                  // tell 扣减未消费量——永不 fseek 回退（每行一次 fseek 会作废 CRT 缓冲，实测 +833%）。
                  // 文本模式不激活（CRT 的 CRLF 翻译使字节数≠字符数，tell/seek 数学失效）
                  uint8_t rbuf_on; uint32_t rbuf_len; uint32_t rbuf_pos; char rbuf[8192]; };
// 正则（re 模块）：prog → C++ RegexProg（编译产物；GC 回收时 delete）
// pattern 为 Value（str|bytes，v0.11——bytes 模式产 bytes 组；repr/属性原样）
struct Regex    { GCObject h; Value pattern; uint32_t flags; void* prog; };
// 正则匹配结果：spans[2i..2i+1] = 组 i 的 [start,end)（组 0 = 整体）；
// subject 为 Value（str|bytes，v0.11——组切片按其类型产 str|bytes）
struct ReMatch  { GCObject h; Value subject; Regex* re; uint32_t ngrp; int32_t spans[]; };
// dict 动态视图：kind 0=keys 1=values 2=items（随源字典变动）
struct DictView { GCObject h; Dict* d; uint8_t kind; };
// 类 __dict__ 的只读视图（types.MappingProxyType 同型）：包一个 Dict*，读操作转发、写操作报
// TypeError。随源字典变动（活视图）
struct MappingProxy { GCObject h; Dict* d; };
// 内存视图（memoryview，本次轮）：owner 恒指向 bytes|bytearray（建视图时唯一两类导出者；
// CPython 的 memoryview(memoryview) 共享同一托管缓冲，这里折算成对同一基对象的第二份导出）。
// data 为基数据区视图首地址快照；len=逻辑元素数（Πshape，非字节跨度）；shape/strides 尾部
// 内联（cast 可产 ND 视图，最多 64 维；suboffsets 恒无——本引擎无 PIL 导出者）。hash 缓存
// 与 CPython 同款（release 后仍可取；值=同内容 bytes 的哈希）。released 后除 repr/恒等 eq/
// 再 release 外一律 ValueError（CPython 同）
struct MemView {
  GCObject h; Value owner; const uint8_t* data;
  uint64_t hash;      // 缓存哈希（hash_ok=0 时无效）
  uint32_t len;       // 逻辑元素数 = Πshape
  uint32_t itemsize;  // 每元素字节数（'B'=1）
  uint8_t ndim;       // 0..64
  uint8_t fmt;        // 格式码字符（'B'…'d'）
  uint8_t at_prefix;  // format 串带 '@' 前缀（cast('@h') 保留，CPython 同）
  uint8_t readonly;   // 1=只读（基为 bytes 或 toreadonly() 产物）；setitem 前置检查
  uint8_t released;
  uint8_t hash_ok;
  uint8_t contig;     // 位 1=C 连续 2=F 连续 4=标量(ndim 0)——建/切片/cast 时算好，热路径位测
};
inline int64_t* mv_shape(MemView* m) { return (int64_t*)((char*)m + sizeof(MemView)); }
inline int64_t* mv_strides(MemView* m) { return (int64_t*)((char*)m + sizeof(MemView)) + m->ndim; }
// threads 模块（v0.10）：句柄式 GC 对象——实体（队列/线程）在进程级 native 注册表
//（core/channel.cpp），GC 对象只持 int id，回收时减引用。队列内容为 serialize 编码
// 字节（GC 不可见 → 零 GC 协调）；跨 VM 传递 = spawn 时按 id 注入子 VM
struct Channel { GCObject h; int32_t cid; };
struct ThreadH { GCObject h; int32_t tid; };
// weakref（v0.12）：referent 为弱语义——不入 trav/不参与 barrier（不保活）；
// callback 正常追（经弱引用可达）。清除点：gc_minor/major_atomic 的 propagate 后
// sweep 前（gc_clear_weakrefs——谓词与 sweep_one 共享 gc_is_dying）；带回调的
// referent 复活一轮（mark_obj_gray + 再 propagate），cb(referent) 延迟至
// gc_check/gc_full 入口 drain（weak_pending 队列——drain 期间 freeze 防重入）
struct WeakRef  { GCObject h; Value referent; Value callback; WeakRef* next; };
// 二进制扩展库对象（loadlib，v0.12）：句柄式——self 指向插件 malloc 的纯 C 状态。
// 契约（docs/插件开发.md）：self 禁持 pyl_value（无 mark 钩子，GC 看不见其中脚本值
// 引用——挂了即悬挂，需关联脚本值由脚本侧持有或走 int id 注册表）；hooks 为插件
// 静态常量（库永不卸载 → 指针恒有效）；free 钩子在 GC sweep 期调用——只许释放
// 自身 C 资源，禁碰 VM。方法分发：每次属性访问经 hooks->getattr 现场造函数值
//（c.add is c.add 为 False——已知 quirk，记档 docs/已知问题.md）
struct PluginObj { GCObject h; const pyl_obj_hooks* hooks; void* self; };
// decimal 值（v0.15）：immutable 值语义。d → mpd_t（mpd_new/mqd_qalloc 系分配，
// decimal.cpp 内转形）；mpd_t 为 C 结构含独立系数分配——GC 回收调 dec_free_mpd
//（= mpd_del：释放系数 + 结构本体；禁碰 VM——gc_free_regex 同纪律）
struct Decimal { GCObject h; void* d; };
// decimal Context：prec/emax/emin（mpd_ssize_t=CONFIG_64 下 int64）+ round（mpd 舍入
// 模式序数）+ clamp + capitals 直存（标量）；flags/traps = 信号类→bool 字典
//（CPython 3.12 SignalDict 语义——九键恒在，[sig]=True/False 翻值；native op 后按
// status 位 dict_set True + 查陷阱值，常态 status==0 零开销）。saved：__enter__ 暂存
// 旧当前 context（with 恢复用）
struct DecCtx { GCObject h; int64_t prec, emax, emin;
                Dict* flags; Dict* traps; Value saved;
                uint8_t round; uint8_t clamp; uint8_t capitals; };
// u32str（2026-11-24 u32str 轮）：UTF-32 码点存储的不可变字符串——data[i] 即第 i 个
// 码点（len = 码点数；len/索引 O(1)、切片 O(结果)）。与 str **文本等价**：同文本 ==
// 成立、hash 相等（hash = 同文本 UTF-8 字节的 FNV-1a，构造时按码点流出、不存 UTF-8
// → dict 键/set 元素互通）；不驻留（u32str('a') is u32str('a') 为 False）。
// "str 内部恒 UTF-8"不变式不变（语言规范 §2）——本类型是并立的独立类型
struct U32Str { GCObject h; uint32_t hash; uint32_t len; uint32_t data[]; };
// ---- _csv 三对象（2026-11-24 csv 轮；CPython _csv.c 同型）----
// Dialect：八参数标量化直存——delimiter/quotechar/escapechar 为码点（kCsvNotSet=未设），
// doublequote/skipinitialspace/strict 布尔，quoting 为 QUOTE_* 序数；lineterminator
// 为脚本 str 引用（trav 挂根）。构造点先清全部引用字段（R11 半建窗纪律）
struct CsvDialect { GCObject h; uint32_t delimiter, quotechar, escapechar;
                    Str* lineterminator;
                    uint8_t doublequote, skipinitialspace, strict; int32_t quoting; };
// reader：input_iter（pyl_getiter 一次产物）/dialect/fields（当前行字段 list，逐行
// 重建）为脚本引用（trav 挂根）；field 为 UTF-8 字段缓冲（alloc_fn 产、倍增走
// pyl_realloc_checked，gc_free_csvreader 经 gc_pf_free 释放）——field_len 计**码点**
//（field_size_limit 语义与 CPython 一致按字符计），field_blen 计字节（save 切片用），
// field_cap 为字节容量；state 为九态机（csv_mod.cpp CsvState）；line_num 源行号；
// numeric_field 为 QUOTE_NONNUMERIC 标记
struct CsvReader { GCObject h; Value input_iter; Value dialect; Value fields;
                   uint8_t* field; uint32_t field_cap; uint32_t field_len; uint32_t field_blen;
                   uint8_t state; uint8_t numeric_field; uint32_t line_num; };
// writer：write（构造期取到的 fileobj.write 绑定方法）/dialect 脚本引用；拼行缓冲
// 为 writerow 局部 StrBuf（SbGuard 登记，无跨调用裸资源——free 钩子 no-op）
struct CsvWriter { GCObject h; Value write; Value dialect; };

// 基础类型种类（type(x) / 方法表 / isinstance）
enum PrimKind : uint8_t {
  PK_NONE = 0, PK_BOOL, PK_INT, PK_FLOAT, PK_STR, PK_LIST, PK_DICT, PK_TUPLE,
  PK_RANGE, PK_FUNCTION, PK_NATIVEFN, PK_BOUND, PK_GENERATOR, PK_TYPE, PK_MODULE,
  PK_ITER, PK_SET, PK_FILE, PK_REGEX, PK_REMATCH, PK_DICTVIEW,
  PK_BYTES, PK_BYTEARRAY,  // 尾部追加（v0.10）；bytearray 独立 PK（方法表含 append/extend）
  PK_CHANNEL, PK_THREAD,   // threads 模块（v0.10，尾部追加）
  PK_PLUGIN,               // 二进制扩展对象（loadlib，v0.12，尾部追加）
  PK_DECIMAL, PK_DECCTX,   // decimal（v0.15，尾部追加；方法表挂 _decimal 模块轮注册）
  PK_U32STR,               // u32str（2026-11-24 u32str 轮，尾部追加；方法表 u32str_methods.cpp）
  PK_CSVDIALECT, PK_CSVREADER, PK_CSVWRITER,  // _csv（2026-11-24 csv 轮，尾部追加；方法表 csv_mod.cpp）
  PK_MAPPINGPROXY,  // 类 __dict__ 只读视图（typing 轮 3d-2，尾部追加；方法表 methods.cpp）
  // 字典视图的三个类型 dict_keys / dict_values / dict_items（keys 沿用 PK_DICTVIEW；typing 轮 3d-3）：
  // 此前 PK_DICTVIEW 没登记类型对象，type({}.keys()) 取到空指针即崩
  PK_DICTVALUES, PK_DICTITEMS,
  PK_PROPERTY, PK_CLASSMETHOD, PK_STATICMETHOD,  // property / classmethod / staticmethod 对象（T_WRAPPER）
  PK_SLICE, PK_SUPER, PK_WEAKREF,  // slice / super / 弱引用对象——此前 prim_kind 落 PK_NONE，type() 报 NoneType
  PK_METHOD,  // 脚本函数的绑定方法（T_BOUND 且 func 是 T_FUNCTION）；内建函数的绑定方法仍是
              // PK_BOUND（= builtin_function_or_method，与 PK_NATIVEFN 同一个类型对象）
  PK_MEMVIEW,  // memoryview（本次轮，尾部追加；方法表 methods.cpp）
  PK_MAP, PK_FILTER, PK_ZIP, PK_CALLABLEITER,  // 惰性原生迭代器四型（2026-11-28 迭代器语义轮；
               // 类型名 map/filter/zip/callable_iterator——CPython 同名；方法表空）
  PK_ARRAY,  // array.array（2026-11-28 批次3b，尾部追加；方法表 array_mod.cpp）
  PK_LRU,    // functools._lru_cache_wrapper（批次5B-B8；类型对象经 lru_mod 暴露不进 builtins；
             // 方法表 cache_info/cache_clear 在 lru_mod.cpp；调用不经方法表面经 precall T_LRU）
  PK_MAX
};

// 内建异常类别 → prelude 类缓存索引（尾插保 .plc 兼容；v0.11 尾追编码三枚）
enum ExcKind : uint8_t {
  EXC_BASE = 0, EXC_EXCEPTION, EXC_TYPE, EXC_VALUE, EXC_NAME, EXC_ATTRIBUTE,
  EXC_KEY, EXC_INDEX, EXC_ZERODIV, EXC_OVERFLOW, EXC_ARITH, EXC_STOPITER,
  EXC_RUNTIME, EXC_ASSERT, EXC_IO, EXC_IMPORT,
  EXC_LOOKUP, EXC_UNICODE_ENC, EXC_UNICODE_DEC, EXC_MEMORY,
  EXC_NOT_IMPL,  // NotImplementedError（本次轮 memoryview：多维子视图/不支持格式——CPython 同款）
  EXC_BUFFER,    // BufferError（本次轮 memoryview：bytearray 导出计数门禁）
  // OSError 细分子类（2026-11-28 OSError errno 接线轮，尾部追加）：native 抛点按 errno
  // 映射选类（pyl_os_error）；类本体在 _prelude，EXC_MAP 注册进 exc_types
  EXC_FILENOTFOUND, EXC_FILEEXISTS, EXC_PERMISSION, EXC_INTERRUPT, EXC_ISADIR,
  EXC_NOTADIR, EXC_CHILDPROCESS, EXC_PROCESSLOOKUP, EXC_BROKENPIPE, EXC_CONNRESET,
  EXC_CONNABORTED, EXC_CONNREFUSED, EXC_BLOCKINGIO, EXC_TIMEOUT,
  EXC_KIND_COUNT
};

// ============================================================
// 协程与调用帧
// ============================================================
struct CallInfo {
  Value* func;             // 被调函数槽（base-1）
  Value* base;             // 帧寄存器基址
  Instruction* saved_pc;   // 帧未运行时：下一条指令地址
  CallInfo *prev, *next;
  Proto* proto;
  uint32_t frame_top;      // 本帧占用栈顶（func下标+1+maxstack）
  uint32_t entry_top;      // 压帧前 stack_top（RETURN/unwind 收缩目标——native 调用区
                           // 合法位于 caller frame_top 之上，不可按 frame_top 收缩）
};

enum CoStatus : uint8_t { CO_NEW = 0, CO_SUSPENDED, CO_RUNNING, CO_NORMAL, CO_DEAD };

struct Coroutine {
  GCObject h;
  Value* stack; uint32_t stacksize;   // Values 容量
  uint32_t stack_top;                 // 已用 Values 数（GC 根扫描边界）
  // 死区清水位（Lua ②增量清写）：不变式 [dead_wm, stacksize) 恒 VAL_NONE。
  // 一切抬升（raise/pin/涨向 bump）把 top 触及的区间记为"可能脏"（wm=新 top），
  // gc_clear_dead_stack_slices 只清 [stack_top, dead_wm) 后置 wm=top——重复清写
  // O(增量) 而非 O(容量)。初值=stacksize（新栈/初栈内存 nil 填充保证）
  uint32_t dead_wm;
  CallInfo base_ci; CallInfo* ci;
  Instruction* pc;                    // 挂起时恢复点
  CoStatus status;
  Value yield_value;                  // resume 的返回值 / 错误值
  Value resume_arg;                   // 传入的 send 值（RESUMEVAL 读取）
  Value pending_exc;                  // throw/close 注入：恢复点抛出
  uint8_t err_flag;                   // 1: yield_value 是异常
  Coroutine* prev;                    // 恢复者
  // 生成器懒启动（kw 实参暂驻协程栈 [1+n]——栈即根，首帧 bind_args 消费；v0.11）
  Value gen_func; List* gen_args;
};

// ============================================================
// GC（技术方案 §4.3：三色 + 分代，分代默认）
// ============================================================
enum : uint8_t {
  GC_WHITE0 = 0, GC_WHITE1 = 1, GC_GRAY = 2, GC_BLACK = 3,  // marked 低2位
  // v0.12 P1 龄化（Lua 5.4 AGE 同型，marked bit2-4）：NEW(新分配)→SURVIVAL(存活
  // 一轮)→OLD(老年代)——两轮晋升取代旧单轮 OLD 位，降瞬时大对象直通老年代；
  // TOUCHED=OLD 持幼年引用（barrier 触碰，记忆集在列——取代 GC_OLD/GC_REMEMBERED 双位）
  GC_AGE_MASK = 0x7 << 2,
  AGE_NEW = 0 << 2, AGE_SURVIVAL = 1 << 2, AGE_OLD = 2 << 2, AGE_TOUCHED = 3 << 2,
  GC_INTERNED = 1 << 5,   // 字符串在驻留池中（sweep 时需摘除；值不变）
  GC_SEEN = 1 << 6,       // 调试/压测用
  GC_FINALIZED = 1 << 7,  // P4 __del__：已分离入队（无复活语义——再死不二次终结）
};
// 记忆集第一轮在列标志（2026-11-25；marked 是 uint16，bit 8 起原本空着，上面的小枚举放不下）：
// 为 1 ⟺ 这个对象此刻在 gc.remembered[0, rem_n) 里（本轮 minor 还没扫到它）。写屏障据此不去重
// 登记——同一个老容器在两次 minor 之间收一万个新对象，只登记一次。龄位的 TOUCHED 同时表示
// "在第一轮"和"在第二轮缓冲里"，分不开：2026-11-23 为了让"第二轮待消费的容器又收到新对象"
// 能重新进第一轮，把按 TOUCHED 的去重整个撤了，代价是记忆集里全是重复项、每次 minor 把同一
// 个容器整遍历几万遍（往列表里追加 20 万个字符串要 43 秒）。不变式由三处共同维持：登记成功
// 才置位；minor 的第一轮循环消费时清位；major 的整程清扫给每个幸存对象清位（major 收尾会
// 把两个缓冲整体丢弃，条目对象届时可能已释放，不能回去挨个清）。见 docs/内存管理.md §3.6
constexpr uint16_t GC_REM_T1 = (uint16_t)1 << 8;
// 惰性哈希就绪位（2026-11-28 批次5B-B3）：Str 原生串 / Bytes 的 hash 字段"已算出"标志。
// GC 对 marked 的全部写入是掩码式（位 9 幸存——GC_INTERNED 位 5 同型先例；gc_alloc 全量
// 赋值天然清 0 = 未算）。驻留串（pyl_str_new 全路径）恒急算不受此位约束
constexpr uint16_t GC_HASH_OK = (uint16_t)1 << 9;
inline bool gc_is_old(GCObject* o) { return (o->marked & GC_AGE_MASK) >= AGE_OLD; }

// 增量 major 状态机（v0.10；D7 单线程——安全点交错步进，非并发）：
// PAUSE 空闲 →（触发）PROPAGATE 分片掏灰栈 → ATOMIC 重扫根+清灰（短 STW）
// → SWEEP 带游标分片 → PAUSE。周期进行中不嵌 minor（色彩互斥；v1 交错策略）
enum GCPhase : uint8_t { GCS_PAUSE = 0, GCS_PROPAGATE, GCS_ATOMIC, GCS_SWEEP };

struct GC {
  GCObject* objects;             // 全部对象链
  GCObject** gray; uint32_t gray_n, gray_cap;
  GCObject** remembered; uint32_t rem_n, rem_cap;   // TOUCHED t1（本轮新触碰）
  GCObject** remembered2; uint32_t rem2_n, rem2_cap;  // TOUCHED t2（上轮触碰——两轮晋升
  // 配套：OLD 容器的新 entry 须重扫至子对象晋升 OLD 为止，单轮会令 SURVIVAL 裸奔）
  uint8_t current_white;         // bit0：major 周期开始翻转（白位协议）
  uint8_t in_minor;              // 分代 minor 进行中：mark 层跳过 OLD 对象
  size_t total_bytes;            // 活动字节估算
  size_t live_bytes_last_major;
  size_t young_bytes;
  uint32_t freeze;               // >0: 冻结（编译期）
  uint8_t stress;                // 每次分配做完整回收（压测）
  uint8_t oom;                   // P1-1（2026-11-22 审计）：防递归位——置位期间任何分配
                                 // 再失败直达 abort。2026-11-24 起收窄为**启动窗口专用**：
                                 // 预置 MemoryError 单例（vm.mem_err）就绪后 OOM 零分配
                                 // 直抛，不再经构造路径；单例未建时回退 pyl_error 构造
                                 //（gc_alloc↔pyl_error↔pyl_make_exc 互递归在硬 OOM 下
                                 // 无出口），pyl_make_exc 构造成功即复位
  uint8_t oom_pending;            // 2026-11-24（移除 emergency GC）：分配失败时置位，
                                 // gc_check 入口清零并补一次全量回收——OOM 后的内存补救
                                 // 推迟到下一个安全点（分配点不是 GC 点，见 gc_alloc）
  uint8_t guard;                 // v0.11：free_payload 护栏（PYLUA_GC_GUARD=1——释放前断言
                                 // 指针非 GC 托管对象，违规即 abort 指认；默认 0 零开销）
  uint8_t poison;                // v0.11 ③档：尸体投毒（PYLUA_GC_POISON=1——sweep 释放前
                                 // tt=0xFF，滞后标记/遍历必响；法证工具，默认 0 零开销）
  // 关键区禁 GC 计数（2026-11-24）：脚本 gc.disable()/enable() 与宿主 pyl_gc_disable/enable
  // 的嵌套层数；>0 时自动回收（gc_check/gc_minor）不运行，显式 gc.collect() 仍执行
  //（CPython gc.disable / Lua collectgarbage("stop") 同口径）。🔴 占 poison 之后的对齐
  // 填充：GC 嵌于 VM 头部，结构体增量会整体后移 VM 的全部热点字段。uint8 足够（嵌套层数）
  uint8_t user_pause;
  // GC 内部数组扩容失败的降级标志（2026-11-25，mid-GC 不抛不 abort）——同占 user_pause
  // 之后的对齐填充：bit0=灰栈溢出（有"灰色但不在栈上"的残留，propagate 排空后扫堆
  // 补标）；bit1=记忆集登记失败（下一次 minor 改做全量标记）
  uint8_t arr_flags;
  uint8_t alloc_fail_hard;       // PYLUA_ALLOC_FAIL_HARD 故障注入：置位后 default_alloc 的一切
                                 // 分配恒返 NULL（FAIL_NTH 命中后转持续失败；0=一次性）
  long alloc_fail_nth;           // PYLUA_ALLOC_FAIL_NTH 故障注入（2026-11-23 per-VM 化）：
                                 // -1=关 >=1=剩余次数，本 VM 第 N 次分配返 NULL 一次后关
                                 // 闭（OOM/补回收路径的钩子）；vm_create 读环境初始
                                 // 化——每 VM 独立计数，消旧进程级 static 多 VM 交错
  // v0.12 P1：协程根链（免每轮全堆捞 T_COROUTINE——数组 realloc 托管；
  // pyl_new_coroutine 挂、sweep 释放摘、resume 去龄保扫）
  GCObject** co_roots; uint32_t co_roots_n, co_roots_cap;
  // v0.12 P3 步进参数（Lua pause/stepmul 同型）：minor_frac_pct=幼年阈值占比
  // （%，默认 25 即 total/4）；stepmul_pct=步进预算倍率（%，默认 50 即 debt/2）
  uint32_t minor_frac_pct;
  uint32_t stepmul_pct;
  // v0.12 P4：__del__ 终结队列（无复活语义——sweep 分离转幸存 + FINALIZED 位，
  // gc 入口 drain 调 __del__；再死即真死。Value 队 realloc 托管）
  Value* finals; uint32_t finals_n, finals_cap;
  Str* del_str;                   // "__del__" 预解析缓存（gc_mark_roots 显式挂根）——终结预扫
                                  // （B1：sweep 前复活）须零分配，现场 pyl_str_c 会令
                                  // post-propagate 分配误入 minor 死集
  size_t old_bytes;              // v0.12 P1：老年代字节（minor 免走旧区时的总量记账）
  const GCObject** guard_snap;   // 护栏周期快照（裸数组 alloc_fn 托管——内核风格禁
  uint32_t guard_snap_n, guard_snap_cap;  // 非平凡析构成员；回收入口重建，二分查）
  uint32_t minor_count;
  // 增量 major（v0.10）
  uint8_t phase;                 // GCPhase：PAUSE=空闲
  GCObject* sweep_cur;           // SWEEP 游标（null=完）
  GCObject** sweep_link;         // 游标前驱链指针（摘链）
  size_t step_debt;              // 分配债：步进预算来源（分配字节×步率）
  size_t young_seen;             // 上次 gc_check 的 young 快照（债增量）
};

// ============================================================
// VM
// ============================================================
// 字符串构建器（先于 VM 声明；VM 持有 traceback 缓冲）
// P1-2（2026-11-22 审计）：局部 StrBuf 处于可被 longjmp 穿越的域（调度循环铁律禁
// 析构），半成品缓冲曾随异常静默泄漏（CONCAT 中 __str__ 可抛）。解法=活动登记链：
// 构造期头插 vm.active_sbs（owner=当时 vm.recover），正常路径 finish 后摘除；
// longjmp 恢复点（execute/pcall 的 setjmp 出口）按 owner 匹配 free_buf——确定性
// 清理不依赖析构语义，内层吞错不误伤外层半成品。vm.tb 常驻不登记。
struct StrBuf {
  char* p; uint32_t len, cap;
  StrBuf* next_active;   // 活动登记链（未登记= nullptr）
  jmp_buf* owner;        // 登记时的 vm.recover——清理只认本层
  // 不抛错扩容（2026-11-24 预置 OOM 单例轮）：nofail=1 时 need 直接走 alloc_fn，失败
  // 只置 failed、put/putc1 丢弃写入——绝不 pyl_error。仅 vm.tb 置位：异常展开期构建
  // Traceback 文本不得再抛（硬 OOM 下再失败=再 longjmp 回同一落地→同帧重来死循环）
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
  // 保活表层水位（2026-11-25，内存管理 §5.7）：恢复者的 keep_mark / exec_depth，在 setjmp
  // 之前写入。生成器经 YIELD 的 longjmp 退出 pylV_execute，落点处据此恢复
  uint32_t keep_mark0, exec_depth0;
};

// 内联 resume 边界（2026-11-29，批次5D）：for/FORITER 消费**已启动**的纯脚本生成器时，
// 不压 ResumeFrame + setjmp + 嵌套 pylV_execute，而在当前调度循环里原地切 vm.co/pc/ci。
// 每取一个元素省一次 setjmp/longjmp + 一次嵌套调度循环进出。
// 🔴必须放 VM 池（不能放 VM_CASE 块局部）：continue/goto 后块作用域结束，栈槽会被后续
// 指令复用——而切回点是"后来的指令"，届时读到的是垃圾。同 GcPauseRec 的池化理由
// （2026-11-25 GcPause 轮）。
// 🔴生命周期与 longjmp：池用栈式 inl_n 分配，longjmp 跳过的 pop 由调度循环落点按
// 进入时的 inl_n0 恢复（同 pause_n 处理）
struct InlineResume {
  InlineResume* prev;      // 外层内联（嵌套 for 消费生成器 LIFO）
  ResumeFrame rf;          // 伪 ResumeFrame：jb 不用，仅 native_depth/co/caller/keep 语义
  Coroutine* gen;          // 被内联的生成器
  Instruction* caller_pc;  // 调用方 FORITER/FORLOOP 执行时的 pc（已指向紧随的 JMP exit）
  uint8_t reg;             // 调用方接收槽（命中写 R[reg]）
};

// 禁 GC 守卫的登记项（2026-11-25，GcPause；内存管理 §9）：记"入栈时的计数"与登记时的恢复点
//（只用于诊断）。登记项放在 VM 自己的数组里，不放守卫对象里——落点恢复时不读已被 longjmp
// 抛弃的栈帧
struct GcPauseRec { jmp_buf* owner; uint32_t pause0; };

// 驻留名静态缓存的键（2026-11-28 批次5B-B1）：内核热路径 dunder/协议名 → vm.reserved 下标。
// 名表见 string.cpp pyl_rid_name。新增名字尾加（RID_COUNT 为哨兵）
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
  RID_COUNT
};

struct VM {
  // 分配器
  void* (*alloc_fn)(void* ud, void* ptr, size_t osize, size_t nsize);
  void* alloc_ud;
  GC gc;
  // 字符串驻留池
  Str** strtab; uint32_t strtab_cap, strtab_used;
  // 执行状态
  Coroutine main_co; Coroutine* co;
  CallInfo* free_cis;
  Upvalue* open_upvals;
  // 错误通道
  Value err; uint8_t err_pending;
  jmp_buf* recover;              // pylD_throw 目标（execute 内）
  jmp_buf* recover_saved;        // execute 外层 recover（YIELD 弹帧时恢复用——防悬空）
  // 世界
  Dict* builtins;
  Dict* modules;
  // 编译期常量挂根（2026-11-22 poison×294 族·编译期 bytes 无根成员）：NK_Bytes 产
  // 物在 finish_proto 内联进 T_PROTO 前仅存 FnState.k（C++ 向量，GC 不可见）——窗口
  // 内被收即 LOADK 读复用内存（b'' 变 str）。固定数组零分配挂根（首版 dict 去重方案
  // 实测放大触发率，弃）；溢出退化为无保护（256 个并存字面量远超现实模块形态）
  Value compile_roots[256];
  uint32_t compile_roots_n;
  Type* prim_types[PK_MAX];
  Dict* method_tables[PK_MAX];   // str/list/dict/tuple/range... 方法表
  Type* exc_types[EXC_KIND_COUNT];
  // decimal（v0.15）：当前 Context（T_DECCTX）+ 9 个信号异常类（脚本 decimal.pyl 经
  // _decimal._use_exceptions 注册——值存此保 pyl_arith 隐式 context 路径零 dict 查找；
  // 根扫描各挂一行/一圈）
  Value dec_ctx;
  Value dec_exc[9];
  Type* frozenset_type;             // frozenset 的 Type 对象（与 set 同 PK_SET）
  Type* object_type;                // object 根类（2026-11-23）：一切 Type 的公共尾——prim 类型
                                   // mro 尾接 + n_create_class 零基类注入；isinstance(x, object)
                                   // 自此对一切值成立（此前 NameError）
  FILE* out, *errout;
  FILE* in;                         // v0.12：sys.stdin 实流（null=真 stdin；file_stream 解析）
  void* aio_state;                  // 异步 socket 底座（core/aio.cpp pimpl；per-VM 懒建；vm_destroy 释放）
  void* prof;                       // cProfile 采样器状态（stdlib.cpp pimpl；v0.12；vm_destroy 释放）
  void* zip_state;                  // .plz 归档读者缓存+写态（core/zip.cpp pimpl；v0.13；vm_destroy 释放）
  // loadlib（v0.12）：当前插件调用的帧上下文（ext_trampoline 进入时保存旧值并设置、
  // 返回时恢复——嵌套"插件→pcall→脚本→插件"自然形成栈式切换；api->arg/nargs/kwarg
  // 的数据源。钩子分发（hooks->getattr）不在 trampoline 内——其中禁用这三个 api）
  uint32_t ext_args_base;
  int32_t  ext_nargs;
  Dict*    ext_kw;
  char* script_dir;                 // import 查找序根（sys.path[0] 语义；malloc；spawn 时子 VM 继承）
  // weakref（v0.12）：per-VM 弱引用挂链（gc_clear_weakrefs 遍历；free 钩子摘除）
  WeakRef* weak_head;
  Value* weak_pending;              // 待 drain 的 (callback, referent) 对（alloc_fn 管理；非 GC 根——
  uint32_t weak_pending_n, weak_pending_cap;  // drain 前恒无回收窗口（gc_check/gc_full 入口先 drain）
  // 协程机制
  ResumeFrame* resume_top;
  uint32_t native_depth;         // pyl_call 嵌套深度（跨 native yield 守卫）
  // 内联 resume（2026-11-29，批次5D）：池 + 栈式深度（见 InlineResume 注）
  InlineResume* inl_top;
  uint32_t inl_n;
  InlineResume inl_pool[16];
  uint32_t call_depth_max;
                                  // 调用尾闸门据此判定——采样以安全点为节拍，启用期不得跳过
  char scratch[2][96];           // 类型名等临时缓冲
  uint8_t scratch_i;
  Str* small_int_strs[8208];     // str(i) 整数缓存（-16..8191；gc_mark_roots 显式挂根
                                  // ——strtab 撤根后驻留串可回收，撤此根缓存即悬垂）
  // 驻留名静态缓存（2026-11-28 批次5B-B1）：内核热路径的 dunder/协议名。pyl_str_c 每次
  // = strlen+FNV+strtab 探测；此表惰性填充一次后零成本直取（int_to_str 缓存同型）。
  // gc_mark_roots 显式挂根（同上——strtab 撤根后驻留串可回收）。VM 由 calloc 构造：
  // 数组零初始化，空槽 null 跳过
  Str* reserved[RID_COUNT];
  uint32_t type_dict_epoch;      // 类字典全局纪元（批次5B-B2）：变更点递增→Type 的 MRO 戳缓存失效。
                                  // calloc 零起；回绕到缓存的 mro_epoch 时恰多一次重算，无正确性影响
  StrBuf tb;                     // traceback 收集缓冲
  StrBuf* active_sbs;            // P1-2：活动 StrBuf 登记链头（异常出口确定性清理）
  // 诊断回显缓存（unwind 首帧源码行；同文件反复报错免重复 IO——vm_destroy 释放）
  Str* diag_cache_path;
  char* diag_cache_buf;
  uint32_t diag_cache_len;
  // IC 侧表分配失败的哑槽（2026-11-24）：ics_at 每次取用整体清零——valid=0 恒未命中
  //（走慢路径；慢路径回填写入哑槽无害）。四处取槽点均"取后立刻读、重入后才回填"
  ICSlot ic_scratch;
  // ---- 2026-11-24 新增字段置于结构体末尾：保持既有热点字段偏移不变 ----
  // 预置 MemoryError 单例（2026-11-24）：prelude 异常类就绪后由 rt_run_prelude 建、
  // gc_mark_roots 挂根；分配器失败时零分配直抛（pyl_throw_oom）——硬 OOM 下不再因
  // 异常对象建不出来而 abort（CPython PyErr_NoMemory / Lua G(L)->memerr 同型）。
  // per-VM（类对象 per-VM）；跨次复用同一实例，不带 __traceback__/隐式 __context__。
  // oom_size=最近一次失败请求的字节数（诊断用，不进异常消息）
  Value mem_err; size_t oom_size;
  // 重入序号（2026-11-25「传不钉」契约）：进入脚本执行（pylV_execute）与各回收入口
  // （gc_check/gc_minor/gc_full）时自增。调用入口（pyl_call_kw / pyl_resume）在 APICHECK
  // 档取快照、实参成根后断言未变——"实参压栈之前不得有任何重入"的运行期证明（静态面
  // = trav_check R18）。只比较相等，初值无关紧要
  uint32_t reentry_seq;
  // 保活表（2026-11-25 自动挂根）：keep[0, keep_n) 是"创建即入表"的对象，回收时作根集。
  // 入表＝gc_alloc（gc_alloc_tmp 与 *_tmp 构造函数不入表）；截断＝调度循环的指令边界
  // （keep_trim / gc_check_tail）把表截回 keep_mark；keep_mark 是当前调度循环层的入口水位，由
  // pyl_call_kw / pyl_resume 在进入 pylV_execute 前后保存、恢复。数组走 vm.alloc_fn
  //（vm_destroy 释放）。机制与规则见 docs/内存管理.md §5.7
  // 两层计数界定"纯宿主层"（保活表不为宿主层服务，宿主层行为与接入前一致）：
  //   exec_depth＝活动中调度循环实例的层数；
  //   host_calls＝第 0 层经 pyl_call_kw 的 precall 直接跑 native 的调用数（native 函数指针
  //             只在调度循环之内、或经这一处被调用）。
  // 两者都是 0 就是纯宿主层：① 新进入的调度循环实例水位取 0，宿主层入表的项在进入时就地放掉
  //（它们本来就只保活到第一条会截断的指令；否则宿主"建对象 → 调脚本"的循环会让表无限增长，
  // 而且"每条指令开始与结束时表长等于本层水位"的不变式从第一条指令起就得成立）；② gc_full /
  // gc_minor / gc_check 入口先把表清空（gc_keep_host_flush）——只建对象不跑脚本的宿主同样不会
  // 积累，C 层直接调 gc_full 的白盒代码看到的回收语义也与接入前相同。
  // 放 VM 尾部：GC 嵌于 VM 头部，往里加字段会后移热点字段
  GCObject** keep; uint32_t keep_n, keep_cap;
  uint32_t keep_mark;
  uint32_t exec_depth;
  uint32_t host_calls;
  // 元类 __call__ 默认实现的一次性跳过标记（typing 轮 3c）：type.__call__(cls, ...) 以 cls 为被调者
  // 调 pyl_call_kw，precall 的类调用路径读到它后立即清空、不再分派给元类 __call__（否则
  // super().__call__ 无限递归）。只抑制"默认实现发起的那一跳"——元类 __call__ 里直接写的
  // cls(...) 不经过 n_type_call，照常分派（CPython 同）。
  // 生命周期：n_type_call 设置 → pyl_call_kw 压栈（"传不钉"契约：这段不重入、不抛错）→
  // precall 分派判断处读取并清空。无需跨层保存/恢复
  Value meta_call_skip;        // VAL_UNDEF = 无
  // 禁 GC 守卫的登记栈（2026-11-25，GcPause）：pauses[0, pause_n)，栈顶是最近进入的守卫。按需分配
  //（第一次 GcPause 才分配），走 vm.alloc_fn（vm_destroy 释放）。放 VM 尾部，理由同上
  GcPauseRec* pauses; uint32_t pause_n, pause_cap;
  // NotImplemented 单例（2026-11-26）：prelude 脚本实例（类 NotImplementedType），rt_run_prelude
  // 自 builtins 取回、gc_mark_roots 挂根。用户 dunder 返回它 = 本侧未实现——二元/比较协议
  // 据此回落对侧反射（CPython 同型；判定见 v_is_notimpl）。未跑 prelude 时为 NONE。
  // 放 VM 尾部，理由同上
  Value not_impl;
};

// ============================================================
// 核心 API（对象构造 / 值语义）
// ============================================================
VM*   vm_create(void* (*alloc_fn)(void*, void*, size_t, size_t) = nullptr, void* alloc_ud = nullptr);
void  vm_destroy(VM* vm);
// NotImplemented 判定（2026-11-26）：dunder 返回值是否为 NotImplemented 单例（prelude 未跑恒假）
inline bool v_is_notimpl(VM& vm, Value v) { return v_is_ptr(vm.not_impl) && v == vm.not_impl; }
void  vm_bootstrap(VM& vm);                    // 方法表 + 标准库 + prelude（runtime.cpp）
void* gc_alloc(VM& vm, TypeTag tt, size_t size);        // 创建即入保活表（内存管理 §5.7）
void* gc_alloc_tmp(VM& vm, TypeTag tt, size_t size);    // 不入表：产物立即写回栈 / 容器，其间没有 GC 点
void  gc_keep_push(VM& vm, GCObject* o);                // 入表（容量不足先留位，失败抛预置 MemoryError）
void  gc_barrier(VM& vm, GCObject* holder, Value v);      // 容器写入屏障
void  gc_check(VM& vm);                        // 分配点后触发（压测/分代/步进）
void  gc_check_tail(VM& vm);                   // 调度循环指令尾专用：先把保活表截到当前层水位，再 gc_check
void  gc_full(VM& vm);                         // 完整 STW 回收
void  gc_minor(VM& vm);
void  gc_free_payload(VM& vm, GCObject* o);    // 释放子结构
void  gc_free_all(VM& vm);                     // 全清（vm_destroy；内联第三循环已并入）
// weakref（v0.12）：清除/回调 drain——gc.cpp 内部供 gc_minor/major_atomic/gc_check/gc_full
void  gc_clear_weakrefs(VM& vm, bool minor);   // propagate 后 sweep 前：死 referent 清空+复活
void  gc_drain_weak_callbacks(VM& vm);         // gc_check/gc_full 入口：cb(referent)（freeze 守卫）
// v0.12 P1/P4：协程根链登记（pyl_new_coroutine）/__del__ 终结 drain（gc_check/
// gc_full 入口，weak drain 之后）。【2026-11-22 结构化退役】resume/yield 去龄触碰
// 对（gc_resume_touch/gc_suspend_touch）整体删除——协程栈改为永续重扫结构规则
//（gc_mark_roots 每轮直接遍历全部协程栈，与龄/色解耦；Lua 5.4 grayagain 同型）
void  gc_track_coroutine(VM& vm, GCObject* co);
void  gc_drain_finalizers(VM& vm);
// cProfile 采样器（v0.12，stdlib.cpp 实现）：gc_check 安全点采样顶帧 proto 名直方图
void  prof_sample(VM& vm);                     // gc_check 入口调用（enabled 时轻量）
void  prof_destroy(VM& vm);                    // vm_destroy：释放 prof 状态
// TypeTag 注册表（v0.11 ③档）：traverse/free_payload 按类型注册表分派——每个
// TypeTag 必须显式注册（标量/无资源类型注册共享 no-op）；分派点遇未注册 tag 或
// tt 越界即 abort 指认（新增类型漏注册从 default 静默吞漏变即时红灯）。表为
// 进程级（函数指针无状态，多 universe 共享安全）；gc_alloc 入口惰性初始化。
// 宿主/属主 TU 可经 gc_register_type 覆盖或追加（须先于该类型首次分配）。
typedef void (*GcTraverseFn)(VM&, GCObject*);  // 遍历子引用（经 gc_mark_value 回灰）
typedef void (*GcFreeFn)(VM&, GCObject*);      // 释放裸资源（经 gc_pf_free；契约同 free_payload 碑）
void  gc_register_type(TypeTag tt, const char* name, GcTraverseFn trav, GcFreeFn fre);
int   gc_registry_missing(char* buf, int cap); // 未注册 tag 数（0=完整；buf 可 null，单测/调试用）

Str*  pyl_str_new(VM& vm, const char* p, uint32_t n, bool intern = false);
Str*  pyl_str_raw(VM& vm, const char* p, uint32_t n);  // 运行期临时串：不驻留
void  strtab_remove(VM& vm, Str* s);          // GC sweep 时摘除驻留串
inline Str* pyl_str_c(VM& vm, const char* s) { return pyl_str_new(vm, s, (uint32_t)strlen(s), true); }
const char* pyl_rid_name(Rid rid);  // Rid→字面名（string.cpp 名表；B1 驻留缓存用）
// 驻留名直取（2026-11-28 批次5B-B1）：惰性填充——首次未命中时走一次 pyl_str_c（分配语境
// 与调用方原先直接写 pyl_str_c 完全相同，无新增约束）；此后零成本直取
inline Str* pyl_rstr(VM& vm, Rid rid) {
  Str* s = vm.reserved[rid];
  if (!s) {
    s = pyl_str_c(vm, pyl_rid_name(rid));
    vm.reserved[rid] = s;
  }
  return s;
}
Str*  pyl_str_fmt(VM& vm, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
// 码点计数 / 码点下标→字节偏移（2026-11-24 u32str 轮 Part A：str 填充/strip/格式化由
// 字节单位改码点单位的公共底座；string.cpp）。cplen 带 ASCII 快路径（无高位字节=
// 零解码成本）；cp_to_byte 的 cps 须已钳位 ≤ 码点数（越界钳到串尾，防御）
uint32_t pyl_str_cplen(Str* s);
uint32_t pyl_str_cp_to_byte(Str* s, uint32_t cps);
// ---------------- u32str（core/u32str.cpp；2026-11-24 u32str 轮）----------------
// UTF-32 码点串：与 str 文本等价（同文本 == / hash 一致），str(u)·u32str(s) 互转；
// 任一侧为 u32str 的 + 提升为 u32str。所有构造产物为定长 GC 分配（零裸 malloc）；
// fresh 产物跨后续分配点须挂根（pyl.h 构造窗纪律——调用方责任）
inline bool v_is_u32str(Value v) { return v_is_ptr(v) && v_ptr(v)->tt == T_U32STR; }
U32Str* pyl_new_u32str(VM& vm, const uint32_t* cps, uint32_t n);       // 码点数组 → u32str（n=0 时 cps 可空）
// 两段式构造（方法体"先定长分配后填充"用；两步之间不得有分配/重入点——分配即无根对象，
// len/hash 先清零：半建窗内任何读取见空串）。总量门：n > 2^28 → OverflowError
U32Str* pyl_u32str_alloc(VM& vm, uint64_t n);                          // 分配（data 未填）
void    pyl_u32str_finalize(U32Str* u, uint32_t n);                    // 收尾：len=n + hash（UTF-8 字节 FNV）
U32Str* pyl_u32str_from_str(VM& vm, Str* s);                            // str → u32str（容错解码，同 len(s)/s[i] 口径）
Str*    pyl_u32str_to_str(VM& vm, U32Str* u);                           // u32str → str（新建非驻留 Str；hash 同值）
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
// 建.Native 并登记进任意 Dict（builtins/模块 globals/类字典…）——native 登记唯一实身
//（reg_method/reg_native/mod_fn 族与散点块的公共底座；返回已由 target 生根的 Native）
Native* pyl_reg_native(VM& vm, Dict* target, const char* name, NativeFn fn, void* user = nullptr);
// 抛模块级异常类实例：类从 vm.modules[mod].globals[cls] 取，调用 cls(msg) 后 pyl_throw；
// 模块未加载/缺类时回落 ValueError(fallback_fmt, msg)。exc_msg 缺省同 msg（re 路径
// 回落消息不带 pattern 上下文时显式分传）。zthrow/csv_throw/throw_re_error 的公共实身
[[noreturn]] void pyl_throw_module_exc(VM& vm, const char* mod, const char* cls,
                                       const char* fallback_fmt, const char* msg,
                                       const char* exc_msg = nullptr);
// str.format 核心（methods.cpp；u32str.format 经 to_str 复用同一语法）
Str*    str_format_impl(VM& vm, Str* fmt, uint32_t args_base, int nargs, Dict* kw);
// find 族 start/end 取参 + 切片钳位（n = 主单位长度）；maxsplit 取参（methods.cpp；str/u32str 共用）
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
// 惰性哈希取值（批次5B-B3）：flag 未置则现算并置。纯内存写、非 GC 点、无用户代码——任何
// 语境可调。驻留串的 hash 恒已算（构造即算），此函数对其是直通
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

// ---------------- 任意精度整数（core/bigint.cpp，v0.5）----------------
inline bool v_is_bigint(Value v) {
  return v_is_ptr(v) && ((BigInt*)v_ptr(v))->h.tt == T_BIGINT;
}
BigInt* bi_of_value(VM& vm, Value v);          // int48/Int64/BigInt → BigInt（借用指针）
BigInt* bi_from_i64(VM& vm, int64_t v);        // |v| 可超 i64 界（如 INT64_MIN 取幅度）
BigInt* bi_from_u64(VM& vm, uint64_t v);       // u64 正域（>INT64_MAX 唯一通道；new_int_u64 槽内供）
bool    bi_as_u64(BigInt* b, uint64_t* out);   // u64 正域读回（as_int_u64 槽内供；负/超域 false）
BigInt* bi_from_dec(VM& vm, const char* s, uint32_t n, bool* ok);   // 十进制（含 ± 与 _）
BigInt* bi_from_base(VM& vm, int base, const char* digits, uint32_t n);  // 2/8/10/16 无符号数字串
Str*    bi_to_str(VM& vm, BigInt* b);
double  bi_to_double(VM& vm, BigInt* b);       // |v|≥1.8e308 抛 OverflowError
Value   bi_canonical(VM& vm, BigInt* b);       // fits i64 → pyl_int；否则 BigInt 值
Value   big_arith(VM& vm, Op op, BigInt* a, BigInt* b);  // + - * / // % **（Python 语义）
Value   big_pow_i(VM& vm, int64_t base, int64_t exp);    // 整幂（exp ≥ 0）
Value   big_shift(VM& vm, BigInt* a, int64_t n, bool left);  // a<<n / a>>n（n ≥ 0）
int     bi_cmp_i64(BigInt* b, int64_t v);      // -1/0/1（精确）
Value   big_bitwise_op(VM& vm, Op op, BigInt* a, BigInt* b);  // & | ^（Python 无限补码，v0.7）
Value   big_bnot(VM& vm, BigInt* a);           // ~bigint = -x-1
Str*    bi_to_base_str(VM& vm, BigInt* b, int base);  // hex(16)/oct(8)/bin(2) 字符串（%x/%o 与内建进制函数）

// ---------------- decimal（core/decimal.cpp，v0.15，libmpdec 2.5.1 底座）----------------
// 一切触 mpd_t 的路径在本 TU；异常类由脚本 decimal.pyl 注册（dec_register_exc），
// 未注册时 native raise 回落内建异常。语义对齐 CPython 3.12（_decimal 同为 libmpdec 2.5.1）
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
Str*   dec_to_str(VM& vm, Decimal* d);        // sci 形态（str()；capitals 经当前 ctx）
Str*   dec_to_repr(VM& vm, Decimal* d);       // Decimal('...') 形态
bool   dec_truthy(Decimal* d);                // 仅零值 False（NaN/Inf 为 True）
Value  dec_to_int(VM& vm, Decimal* d);        // 截断（int()；非整值截向零，CPython 同）
double dec_to_double(VM& vm, Decimal* d);     // float()（超界抛 OverflowError）
Value  dec_unary(VM& vm, Op op, Value a);     // OP_SUB→-d / OP_ADD→+d（施 context 舍入）
Value  dec_abs(VM& vm, Value a);              // abs(d)（Context 舍入施 final）
Value  dec_divmod(VM& vm, Value a, Value b);  // divmod（(q,r) Python 符号；非 decimal 对 VAL_UNDEF）
// Context 属性拦截（object.cpp get/setattr 咽喉点）+ 构造器（prim_type_call 分发）
bool   dec_ctx_getattr(VM& vm, DecCtx* c, Str* name, Value* out);
void   dec_ctx_setattr(VM& vm, DecCtx* c, Str* name, Value v);
Value  dec_ctx_construct(VM& vm, uint32_t args_base, int nargs, Dict* kw);
Value  dec_round_builtin(VM& vm, Value d, int64_t nd, bool has_nd);  // round(d[,n])——HALF_EVEN

// _tmp 构造函数（2026-11-25）：同名函数创建即入保活表，_tmp 版本不入表。_tmp 只用在
// "产物立即写回栈槽 / 容器、其间没有 GC 点"的位置（调度循环的指令体与直调 helper）——
// R5 / R9 只对 _tmp 产物检查构造窗（trav_check）
List*   pyl_new_list(VM& vm);
List*   pyl_new_list_tmp(VM& vm);
void    list_push(VM& vm, List* l, Value v);
void    list_reserve(VM& vm, List* l, uint32_t need);    // 一次性预留容量（已知元素数的批量填充）
void    list_extend_bulk(VM& vm, List* l, Value src);   // 原位批量追加（src=T_LIST|T_TUPLE，带写屏障）
Tuple*  pyl_new_tuple(VM& vm, const Value* items, uint32_t n);
Dict*   pyl_new_dict(VM& vm);
Dict*   pyl_new_dict_tmp(VM& vm);
bool    dict_get(VM& vm, Dict* d, Value k, Value* out);
int32_t dict_find_index(VM& vm, Dict* d, Value k);  // entries 下标；-1 未命中（v0.6；gen 不变期间有效）
void    dict_set(VM& vm, Dict* d, Value k, Value v);   // 覆盖或插入（保序）
// 查找即插入（2026-11-29 批次5F）：单趟探测——未命中插入并返回 true，命中返回 false 且值不动。
// set.add 原走 dict_get + dict_set，对同一键算两遍哈希、探两遍表
bool    dict_add_if_absent(VM& vm, Dict* d, Value k, Value v);
bool    dict_del(VM& vm, Dict* d, Value k);
void    dict_clear(VM& vm, Dict* d);  // 清空：释放条目块与索引表（不跑用户代码、不分配）
void    dict_del_at(VM& vm, Dict* d, uint32_t ei);  // 按条目下标删（不重入；ei 须是当前活条目）
Value   dict_or_none(VM& vm, Dict* d, Value k);
// 字符串键专用变体（2026-11-25）：键恒为 Str*，整函数不跑用户代码——不调 pyl_hash/pyl_eq
//（条目键只认 str 与 u32str 的文本等价，实例键的 __eq__ 不参与；脚本层 d["x"] 仍走通用
// 函数，语义不变），rehash 按哈希备注重建。native 里键恒为字符串的字典操作一律用它们
bool     dict_get_str(VM& vm, Dict* d, Str* k, Value* out);
void     dict_set_str(VM& vm, Dict* d, Str* k, Value v);
bool     dict_del_str(VM& vm, Dict* d, Str* k);
int32_t  dict_find_index_str(VM& vm, Dict* d, Str* k);
Range*  pyl_new_range(VM& vm, int64_t a, int64_t b, int64_t step);
Slice*  pyl_new_slice(VM& vm, uint8_t flags, int64_t lo, int64_t hi, int64_t st);
Set*    pyl_new_set(VM& vm, bool frozen);
Set*    pyl_new_set_tmp(VM& vm, bool frozen);
bool    set_add(VM& vm, Set* s, Value v);      // 已存在返回 false
bool    set_has(VM& vm, Set* s, Value v);
bool    set_has_str(VM& vm, Set* s, Str* k);   // 字符串元素专用变体（同 dict_*_str 契约）
bool    set_add_str(VM& vm, Set* s, Str* k);   // 已存在返回 false
File*   pyl_new_file(VM& vm, FILE* fp, bool writable, bool binary = false,
                    Str* enc = nullptr, Str* errs = nullptr,
                    Str* name = nullptr, Str* mode_s = nullptr);  // v0.12：name/mode 属性（GC 引用，trav 挂根）
// v0.12：std 流解析——f->std 为 1/2 时返回 vm.out/vm.errout（实流随重定向变），
// 其余返回 f->fp；stdout/stderr 专用（read/seek 等语义外的写入面）
FILE*   file_stream(VM& vm, File* f);
Str*    file_readline(VM& vm, File* f);        // 含换行；EOF 立即到达返回 nullptr
Value   file_readline_value(VM& vm, File* f);  // binary 模式产 bytes；EOF 返回 VAL_UNDEF
// ---------------- Unicode 大小写（core/unicase.cpp，v0.12 #5）----------------
// 码点级 simple/full case mapping 与判定（表由 tools/gen_case_tables.py 生成；
// full 优先——CPython str.upper/lower 即 full case 语义，如 ß→SS）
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

// ---------------- bytes / bytearray（v0.10）----------------
Bytes*     pyl_new_bytes(VM& vm, const void* p, uint32_t n);
Bytes*     pyl_bytes_concat(VM& vm, const void* a, uint32_t an,
                            const void* b, uint32_t bn);
// ---------------- 多编码转换（v0.11 codec.cpp）----------------
// errors: "strict"(默认)/"ignore"/"replace"；未知编码 LookupError；
// 非法序列 strict → UnicodeEncodeError/UnicodeDecodeError（UnicodeError(ValueError) 系）
Bytes*     pyl_codec_encode(VM& vm, Str* s, Str* enc, Str* errors);
Str*       pyl_codec_decode(VM& vm, const uint8_t* p, uint32_t n,
                            Str* enc, Str* errors);
// 内置表探针（强制走 codec_tables.inc，绕过平台 API——单测/诊断锁兜底路径）
bool       pyl_codec_tbl_dec(Str* enc, const uint8_t* p, uint32_t* uni);
bool       pyl_codec_tbl_enc(Str* enc, uint32_t uni, uint8_t out[4], int* out_len);
// ---------------- 进程边界转码（v0.13 台账③④；codec.cpp）----------------
// 系统边界（文件名/环境变量等）↔ pyl str(UTF-8) 唯一通道，内部处理恒 UTF-8：
//   Windows 走宽字符 API（UTF-16 中转）；POSIX 按 preferred 编码字节级转码。
// 纯 C 缓冲签名（无 VM/GC 依赖）：结果 malloc、调用方 free
const char* pyl_preferred_encoding();  // 进程级缓存（Win=GetACP"cp%d" / POSIX=nl_langinfo）
#ifdef _WIN32
wchar_t* pyl_u8_to_wide(const char* s, uint32_t n);   // UTF-8 → NUL 结尾宽串（尽力 U+FFFD）
char*    pyl_wide_to_u8(const wchar_t* w, uint32_t wn); // 宽串 → NUL 结尾 UTF-8
char*    pyl_acp_to_u8(const char* s);                // ACP 字节 → NUL 结尾 UTF-8（CLI -c 同型）
#else
bool  pyl_boundary_is_utf8();  // preferred 为 UTF-8/ascii 族 → 边界字节直通零拷贝
char* pyl_boundary_to_u8(const char* s, size_t n);    // preferred → UTF-8（EILSEQ→U+FFFD 尽力）
char* pyl_boundary_from_u8(const char* s, size_t n);  // UTF-8 → preferred（EILSEQ→'?' 尽力）
#endif
// ---------------- native 方法 doc 旁表（v0.13 台账轮；object.cpp）----------------
// 静态 C 常量表（零 GC 足迹，不动 struct Native 布局/traverse）；键 "主.名" 带主
// 消歧（如 str.count/list.count/bytes.count），裸名回退。T_BOUND 经 self 判主。
const char* pyl_native_doc(const char* owner, const char* name);
ByteArray* pyl_new_bytearray(VM& vm, const void* p, uint32_t n);
// array（2026-11-28 批次3b）：型码字符 → 对象；元素读写/等值/型码表见 array_mod.cpp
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
Value       lru_call(VM& vm, uint32_t func_idx, int nargs, Dict* kw);  // precall T_LRU 分派（runtime/lru_mod.cpp；批次5B-B8）
void        rt_register_lru(VM& vm);          // lru_cache 内核（runtime/lru_mod.cpp）
void    bytearray_reserve(VM& vm, ByteArray* b, uint32_t need);
void    bytearray_push(VM& vm, ByteArray* b, uint8_t c);
// 导出计数门禁（memoryview 轮）：bytearray 被视图导出期间禁止变长（CPython _canresize 同款
// BufferError）；同长度内容写不受限。调用方只在确要改变 size 时调用
void    bytearray_check_resize(VM& vm, const ByteArray* b);
inline bool v_is_byteslike(Value v) {  // bytes | bytearray（承载层等价）
  return v_is_ptr(v) && (v_ptr(v)->tt == T_BYTES || v_ptr(v)->tt == T_BYTEARRAY);
}
inline bool v_is_memview(Value v) {  // memoryview（本次轮）——单独判据，勿并入 v_is_byteslike
  return v_is_ptr(v) && v_ptr(v)->tt == T_MEMVIEW;  //（后者是 eq/cmp/slice 的"切片产同型"语义域）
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
// ---------------- memoryview（本次轮）----------------
// 1 维 'B' 视图：owner=bytes（只读）|bytearray（可写，导出计数 +1）。调用方保证 owner 已挂根
MemView* pyl_new_memview(VM& vm, Value owner);
// 供 mv_ctor / cast / slice 复用的元素解包（unpack_single）：按 fmt 读一个元素产脚本值
//（整型族→int、'c'→单字节 bytes、'?'→bool、'f d e'→float；x/s/p 与 'Zf'/'Zd'（无
//  complex）→ NotImplementedError，CPython 同款文案）
Value mv_unpack_one(VM& vm, const uint8_t* p, uint8_t fmt, uint32_t itemsize);
// 元素写入（pack_single）：按 fmt 校验并写 *p；错误文案同 CPython（invalid type/value for format）
void mv_pack_one(VM& vm, uint8_t* p, uint8_t fmt, uint32_t itemsize, Value v);
// 原生格式码 → 元素字节数（0=非原生；cast 校验用；'Zf'/'Zd' 不收——无 complex）
uint32_t mv_itemsize_of(uint8_t fmt);
// —— 咽喉点/方法族共用（object.cpp 定义；memview 轮）——
void mv_check_live(VM& vm, MemView* m);          // released → ValueError（CPython CHECK_RELEASED）
const uint8_t* mv_elem1(MemView* m, int64_t k);  // 1 维第 k 元素地址（k 已在界内）
const uint8_t* mv_flat_addr(MemView* m, int64_t k);  // C 序扁平下标 → 元素地址（ND 逐维商余）
uint8_t mv_contig_of(uint8_t ndim, uint32_t itemsize, const int64_t* shape,
                     const int64_t* strides);    // CPython init_flags 同型连续位
Value mv_derive(VM& vm, MemView* m, const uint8_t* data, uint32_t len, uint8_t readonly,
                const int64_t* shape, const int64_t* strides);  // 派生视图（切片/cast/toreadonly）
// 消费端统一解包（bytes|bytearray|memoryview → 数据指针+字节数）：视图要求 C 连续
//（非连续 BufferError，CPython PyBUF_SIMPLE 同判）、released → ValueError；
// 返回 false = 非 buffer 对象（调用方自行报 TypeError）
bool pyl_buffer_view(VM& vm, Value v, const uint8_t** data, uint32_t* len);

uint64_t pyl_hash(VM& vm, Value v);
// ============ B 轨写回（2026-11-23）：重入调用族的结果写回收进被调函数 ============
// 背景：元方法/property/__iter__ 等用户代码重入可触发 stack_grow 搬栈——调用方的
// 缓存 base（解释器循环唯一内部指针）跨调用即陈旧。此前靠 32 处散装 REBASE()
// 重取。B 轨改造：**同名 dst 尾参重载**（不加新函数名），算毕在重载内经恒稳
// ci 的 base 写回（CallInfo 节点 malloc 独立恒稳，其 base 字段由 stack_translate
// 平移维护——Lua luaT_callTMres savestack/restorestack 同型；重载体单点写回=
// 天然覆盖函数内一切重入窗口，核心体零改动）。OP 体退化为无指针一行式；新增
// 重入型 OP 的被调函数必须提供 dst 重载。非 VM 调用方用原签名零改动。
#define PYL_NO_SLOT 0xFFFFFFFFu
#define PYL_WB(vm, dst, val) \
  do { if ((dst) != PYL_NO_SLOT) (vm).co->ci->base[dst] = (val); } while (0)
bool     pyl_eq(VM& vm, Value a, Value b);      // Python ==
bool     pyl_ne(VM& vm, Value a, Value b);      // Python !=（__ne__ 优先，回落 !pyl_eq）
bool     pyl_eq(VM& vm, Value a, Value b, uint32_t dst);          // B 轨：结果写 ci->base[dst]
bool     pyl_ne(VM& vm, Value a, Value b, uint32_t dst);
// cmpop（dst 重载的 bool 映射，Lua luaT_order 同型收编）：0=ISLT(c<0) 1=ISLE
//（c<=0&&c!=2）2=ISGT（c>0&&c!=2）3=ISGE（c>=0&&c!=2）；c==2=NaN 无序一律 False
int      pyl_cmp(VM& vm, Value a, Value b, uint8_t cmpop = 0);     // -1/0/1，不可比较时 throw；
                                            // cmpop（0='<',1='<=',2='>',3='>='）只用于实例无
                                            // 排序钩子时的 TypeError 文案（2026-11-28 enum 轮）
bool     pyl_set_subset(VM& vm, Value a, Value b);  // a ⊆ b（集合偏序；两侧须是 T_SET）
Value    pyl_payload(VM& vm, Value v, uint8_t kind);  // kind 种内建载荷的子类实例 → 载荷；0xFF = 任意（typing 轮阶段 4）
int      pyl_cmp(VM& vm, Value a, Value b, uint32_t dst, uint8_t cmpop);  // B 轨
PrimKind pyl_prim_kind(VM& vm, Value v);
// 元类判定：类的 MRO 里含 type（type 自身除外——它由内建构造入口接住；object 的 MRO 不含 type）。
// 调用元类 = 建类。不依赖 prim_kind：type 在 VM 里仍带内建类型标记，只是脚本可以继承它
bool type_is_meta(VM& vm, Type* t);
Value    type_find_attr(VM& vm, Type* t, Str* name);   // mro 顺序类属性查找，未命中 VAL_UNDEF
// type.__getattribute__ / __setattr__ 对类对象的默认实现（typing 轮 3c-4）——不分派给元类：
// 供原生 type.__getattribute__/__setattr__（元类方法里 super() 的落点）与属性路径共用
Value    type_getattr_default(VM& vm, Value cls, Str* name);
void     type_setattr_default(VM& vm, Value cls, Str* name, Value v);
void     type_delattr_default(VM& vm, Value cls, Str* name);  // 同上（__delattr__）：删类字典条目
void     pyl_delattr(VM& vm, Value obj, Str* name);           // delattr 的兜底入口：类对象（问元类）等
int      pyl_lookup_attr(VM& vm, Value obj, Str* name, Value* raw);  // IC 消费：1=方法 2=值 3=慢路径（自身不重入）
int      pyl_pcall(VM& vm, Value f, Value* args, uint32_t nargs, Value* out);  // 0 ok / 1 err(out=exc)
// 原生保护调用（2026-11-25）：pyl_pcall 同款落点下运行 fn(vm, ud)——fn 内抛错（分配
// 失败/脚本异常上抛）被本层接住，*out=异常值、返回 1；走完返回 0。用于"没有脚本可调
// 对象、但整段都可能抛"的原生序列（threads worker 子 VM 引导）
int      pyl_pcall_native(VM& vm, void (*fn)(VM&, void*), void* ud, Value* out);
// 落点收口（2026-11-26）：供宿主侧"带本地 setjmp、落点后继续执行"的保护帧复用 pcall 的
// 全套恢复动作（GcPause 作废 / StrBuf 清理 / recover·host_calls 复原 / 弹半压帧 / 收缩栈顶）。
// 不消费 vm.err。快照在 setjmp 之前取（volatile），longjmp 到 setjmp 之后调用
void     pyl_land_recover(VM& vm, jmp_buf* jb, jmp_buf* saved, Coroutine* entry_co,
                          CallInfo* entry_ci, uint32_t entry_top, uint32_t host_calls0,
                          uint32_t pause_depth0);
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
// 全吞读取（??. / getattr 三参）：命中返回 true 并写 *out；
// "缺失"（AttributeError / KeyError / IndexError / 不可下标）返回 false；
// __getattr__/__getitem__/property 内抛的**其他**异常照常上抛（窗口只在查找步）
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
// 惰性原生迭代器（T_NATITER，2026-11-28 迭代器语义轮）单步推进——定义在 runtime.cpp（用
// ScratchMem/pyl_pcall）。self 由调用方 PinGuard 钉住（fn/谓词/子迭代器 __next__ 跨重入）
bool  natiter_next(VM& vm, Value self, Value* out);
Value pyl_getiter(VM& vm, Value v, uint32_t dst);          // B 轨
bool  pyl_iternext(VM& vm, Value iter, Value* out, uint32_t dst);  // B 轨：命中写 out

Str*  pyl_repr(VM& vm, Value v);
Str*  pyl_strvalue(VM& vm, Value v);                       // str()
const char* pyl_type_name(VM& vm, Value v);                // 临时缓冲，立即使用

Value pyl_call(VM& vm, Value f, Value* args, uint32_t nargs);      // 通用调用（native/脚本）
Value pyl_call_kw(VM& vm, Value f, Value* args, uint32_t nargs, Dict* kw);
Value pyl_make_module_fn(VM& vm, Proto* p, Dict* env);  // 模块顶层闭包：proto 包 0 号 upvalue=env 的零参函数（eval/exec/REPL 同型）
uint32_t pyl_utf8_get(const uint8_t* p, uint32_t avail, uint32_t* adv);  // 快解码码点（容错：截断/非法→adv=1+U+FFFD；codec.cpp）
// 码点 → UTF-8（1-4 字节，返回字节数）。仅接受合法码点（≤0x10FFFF、非代理）——
// 上限校验/错误处理归调用方；全仓编码副本（methods/codec/u32str/csv/lexer/strconv/runtime）唯一实身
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
Value pyl_type_of(VM& vm, Value v);        // type(x) 单参逻辑（prim_type_call PK_TYPE 复用；2026-11-23 type 改类对象暴露）
Value pyl_create_class_call(VM& vm, uint32_t args_base, int nargs, Dict* kw = nullptr);  // type(name, bases, dict, **kwds) 三参建类（__create_class__ 同体；可重入）
// 调用元类 = 建类：meta 是被直接调用的元类（M('C', (), {})）——它的身份参与元类推导，新类的元类即它
Value pyl_create_class_as(VM& vm, Value meta, uint32_t args_base, int nargs, Dict* kw = nullptr);
[[noreturn]] void pyl_throw(VM& vm, Value exc);
[[noreturn]] void pyl_error(VM& vm, ExcKind kind, const char* fmt, ...) __attribute__((format(printf, 3, 4)));
// 预置 MemoryError 单例直抛（零分配，2026-11-24）：分配器失败点统一入口——vm.err=
// vm.mem_err 后走 pyl_throw（单例跳过隐式 __context__ 挂接）。单例未就绪的启动窗口
//（prelude 前）回退 pyl_error 构造路径，gc.oom 位防递归。size=失败请求字节数
[[noreturn]] void pyl_throw_oom(VM& vm, size_t size);
// 关键区禁 GC（2026-11-24）：disable 计数加一；enable 大于零则减一（嵌套安全：
// 内层 enable 不结束外层的禁用区）；is_disabled=计数非零。不抛、零分配
void pyl_gc_disable(VM& vm);
void pyl_gc_enable(VM& vm);
bool pyl_gc_is_disabled(const VM& vm);
// 禁 GC 守卫的登记栈（2026-11-25，GcPause；实现在 gc.cpp，紧邻 pyl_gc_disable）：
//   enter——记当前计数并入栈，计数加一；返回登记下标。数组扩容失败走 pyl_throw_oom，此时还没有
//           登记，不留半截状态
//   leave——出栈，计数恢复到入栈时记的值（守卫的析构调）
//   land ——longjmp 落点调：弹掉 [depth, pause_n)（depth＝落点所在帧进入时记下的栈深），计数恢复
//           到被弹的最外层那项入栈前的值。本层之下被 longjmp 抛弃的帧里来不及析构的守卫由此作废
// 三者都不重入、不跑用户代码
uint32_t pyl_gc_pause_enter(VM& vm);
void     pyl_gc_pause_leave(VM& vm, uint32_t idx);
void     pyl_gc_pause_land(VM& vm, uint32_t depth);
// 落点所在帧的出口断言（APICHECK 档）：本层之下不该还有没出栈的守卫——有，就是某个 setjmp
// 落点漏了 pyl_gc_pause_land，那个 VM 的自动回收会被永久停用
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
// 装载期守护锚（2026-11-23 NTH 收口轮，vm.cpp）：CLI 在 main 入口设置——bootstrap/
// 首编译等无 execute 帧窗口的致命上抛（OOM MemoryError 为主）落锚转干净致命错
// exit(1)（CPython 启动期 OOM 同型），替代 "pylua internal" 行话 abort。仅锚属主
// 线程生效（worker VM 由 pcall 包裹理论不可达，跨线程 longjmp=UB）；库形态不设
// 维持原 fail-fast。b 须为存活期覆盖装载+首执行的静态/堆帧缓冲
void pyl_set_fatal_anchor(jmp_buf* b);
Value pyl_make_exc(VM& vm, ExcKind kind, const char* msg);
// OSError 带 errno 抛出（2026-11-28 OSError errno 接线轮）：按 errno 映射 CPython 子类
//（FileNotFoundError/PermissionError/…，errnomap 同表；无映射落 OSError），实例带
// errno/strerror 属性 + args=(errno, strerror)，filename 非 NULL 时再带 filename 属性。
// 消息文本 = strerror(eno)（与 CPython 的 os.strerror 同源文案）
[[noreturn]] void pyl_os_error(VM& vm, int eno, Str* filename = nullptr);
Value pyl_resume(VM& vm, Coroutine* co, Value arg, bool* errored);
Coroutine* pyl_new_coroutine(VM& vm, Value func, List* args);
Coroutine* pyl_new_coroutine_tmp(VM& vm, Value func, List* args);
Value pyl_arith(VM& vm, Op op, Value a, Value b);
Value pyl_arith_inplace(VM& vm, Op op, Value a, Value b);  // v0.12 #2：k=1 原位（内建容器原位 + __iXxx__ 优先，miss 回落 pyl_arith）
Value pyl_unary(VM& vm, Op op, Value a);
Value pyl_arith(VM& vm, Op op, Value a, Value b, uint32_t dst);        // B 轨：算毕写回 ci->base[dst]
Value pyl_arith_inplace(VM& vm, Op op, Value a, Value b, uint32_t dst);
Value pyl_unary(VM& vm, Op op, Value a, uint32_t dst);
int   pyl_run_function(VM& vm, Value f);          // 0 ok / 1 未捕获（已打印 traceback）

Module* pyl_import_module(VM& vm, Str* name);
Str*   pyl_resolve_import(VM& vm, Str* name);  // 相对导入名解析（'.' 开头按当前模块定基；v0.7）
void   pyl_set_script_dir(VM& vm, const char* dir);  // import 查找序中的脚本目录（sys.path[0]；per-VM）
void   pyl_add_path(VM& vm, const char* dir);  // 宿主注入库路径：追加 sys.path 尾（查重；v0.14——iOS/Android 随包资源位主入口）
char*  pyl_read_file(const char* path, uint32_t* out_len);  // 整文件读入（malloc；诊断回显共用）
// 诊断：从文件缓冲提取 1 基第 line 行（去 \r\n，截断至 outcap-1）；成功返回 true
bool   pyl_diag_extract_line(const char* buf, uint32_t len, uint32_t line,
                             char* out, uint32_t outcap);
Value   pyl_call_string(VM& vm, const char* src, uint32_t len, const char* chunkname);
int     pyl_run_source(VM& vm, const char* src, uint32_t len, const char* chunkname);
int     pyl_run_source_env(VM& vm, const char* src, uint32_t len, const char* chunkname, Dict* env);  // REPL 持久 env
int     pyl_run_proto(VM& vm, Proto* p, Dict* env);  // 执行已编译 Proto（.plc）
void    pyl_print_exc(VM& vm, Value exc);  // 宿主 / CLI 层：按顶层未捕获异常的格式打印已捕获的异常（须在保护调用下）

// 编译 API（compiler/）
Proto* pyl_compile(VM& vm, const char* src, uint32_t len, const char* chunkname, const char* modname);
bool   pyl_check_syntax(VM& vm, const char* src, uint32_t len, const char* chunkname);  // 仅编译探测（错误输出由调用方重定向 errout 静默）
bool   pyl_repl_is_expr(VM& vm, const char* src, uint32_t len, const char* chunkname);  // REPL：顶层单表达式判定
void   pyl_dump_proto(Proto* p, FILE* f, int indent);      // 反汇编
// 字节码寄存器上界（codegen.cpp；Crit-5 / 门禁 R24）：单条指令 / 整段代码触及的最高寄存器 + 1。
// finish_proto 据此兜底 maxstack，.plc 反序列化据此校验 maxstack
int    pyl_inst_reg_hi(Instruction inst);
int    pyl_code_reg_bound(const Instruction* code, uint32_t n);

// .plc 序列化（compiler/serial.cpp）；plain=true 输出明文（调试），默认 M6 加密；
// strip=true 脱敏（source/module_name 泛化——防诊断信息泄露，推荐搭配加密）。
// 版本：明文 12 / 加密 13（v8 起 .plc 追加 doc、qualname、first_line；v10 起注解改为 thunk 子 proto +
// __annotate__ 惰性求值——typing 轮阶段 5；v12 起 Proto 尾段追加 nposonly——阶段 6 仅位置参数）。
// 低于当前版本的缓存一律拒收（旧语义，视同陈旧重编译）
#define PYL_PLC_VER_PLAIN 16  // 覆盖 5C-C1/C2/C3 新增 14 条指令与 MOVE/DICT_INSERT k=1 扩展
#define PYL_PLC_VER_CRYPT 17  // 同步 bump（避免旧版 VM 读取新指令）
bool pyl_serialize(VM& vm, Proto* p, const char* path, bool plain = false, bool strip = false);
Proto* pyl_deserialize(VM& vm, const char* path);
// v0.13：内存源变体（.plz 内 .plc 导入共用；data 归调用方，origin 仅诊断用）
Proto* pyl_deserialize_buf(VM& vm, const uint8_t* data, size_t sz, const char* origin);
// .plc 版本号（"PyL\0" 之后的 u32）；非 .plc 头或尺寸不足返回 0。邻位缓存据此判新旧：
// 低于 PYL_PLC_VER_PLAIN 的缓存缺 doc/qualname/first_line，视同陈旧
uint32_t pyl_plc_version(const uint8_t* data, size_t sz);

// 运行时内置注册（runtime/）
// 异步 socket 底座（core/aio.cpp，v0.9；v0.10 per-VM 化）：平台最优后端（Win=IOCP /
// Linux,Android=epoll / macOS,iOS,BSD=kqueue / 其余 POSIX=select）；状态 per-VM
// （多 VM 各自独立句柄与事件队列，零锁）；完成事件统一 {token,status,payload}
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
// 跨线程唤醒（threads 模块，v0.10）：warm=登记等待前置（owner 线程，保证唤醒通道
// 就绪），返回唤醒句柄——登记过唤醒的 VM 销毁时状态永久保留，句柄不随之失效（登记方
// 只能存句柄，不得存 VM*）；wake=任意线程按句柄唤醒目标 VM 阻塞中的 poll（Win=PQCS
// 哨兵 / POSIX=self-pipe）；destroy=vm_destroy 释放（登记过唤醒的 VM 保留句柄防在途竞态）
void*  pyl_aio_warm(VM& vm);
void*  pyl_aio_wake_handle(VM& vm);  // 本 VM 的唤醒句柄；未 warm 过返回 nullptr
bool   pyl_aio_wake(void* wake_handle);
void   pyl_aio_destroy(VM& vm);

// 同步（阻塞）socket 底座（core/aio.cpp，v0.12：prelude "socket" 脚本模块专用）
// 与 async 族隔离：不经 AioState/IOCP，fd 恒阻塞；WSAStartup 进程级一次性 ensure。
// fd 口径同 async 族（int；负值失败哨兵）；仅 IPv4 + SOCK_STREAM
int    pyl_net_connect(const char* host, int port);           // → fd；-1 失败
int    pyl_net_send(int fd, const char* data, uint32_t len);  // → 已发字节数；-1 失败
int    pyl_net_recv(int fd, char* buf, int maxlen);           // >0 数据；0 对端关闭；-1 错误
void   pyl_net_close(int fd);
int    pyl_net_listen(const char* host, int port, int* out_port);  // → lfd；host ''=全接口
int    pyl_net_accept(int lfd);                               // → conn fd；-1 失败

// threads 模块底座（core/channel.cpp，v0.10）：Lua 式多 universe——每线程独立 VM
//（vm_create 全隔离），消息传递拷贝语义（serialize 编码字节）。注册表进程级（mutex
// 合法域）；VM/GC 单线程纪律不变
int  pyl_channel_create(int cap);          // → cid（注册表登记）
void pyl_channel_unref(int cid);           // T_CHANNEL GC 回收（refs--；0 → 删除实体）
void pyl_thread_unref(int tid);            // T_THREAD GC 回收（done 且无人 join → 清理）
void pyl_threads_note_vm_destroy(VM& vm);  // vm_destroy 前：清除指向该 VM 的等待登记
void pyl_threads_shutdown(bool join_all);  // 进程退出：join 非守护线程 / detach 守护线程
void rt_register_threads(VM& vm);          // natives 注入 threads 模块（模块由 prelude 建立）
void pyl_run_threads_module(VM& vm);       // threads 懒加载（首次 import 时编译+注入；prelude.cpp）

void rt_register_core(VM& vm);
void rt_register_methods(VM& vm);
void rt_register_stdlib(VM& vm);
// v0.11 serialize native 底座（serialize.cpp；stdlib.cpp 经 new_module/mod_fn 挂 "serialize" 模块）
Value pyl_ser_dumps(VM& vm, uint32_t args_base, int nargs, Dict* kw);
Value pyl_ser_loads(VM& vm, uint32_t args_base, int nargs, Dict* kw);
// v0.11 VM 级全局注册表：register(*cls) 按类名入表；registry() 只读取表；
// loads 缺省查全局表（显式 classes 参数优先——白名单/覆盖，{} = 空白名单）
Value pyl_ser_register(VM& vm, uint32_t args_base, int nargs, Dict* kw);
Value pyl_ser_registry(VM& vm, uint32_t args_base, int nargs, Dict* kw);
void rt_register_re(VM& vm);        // re 模块（regex.cpp）
// v0.12 二进制扩展库（.pil，语义仿 Lua 5.4 package.loadlib）：
//   f = loadlib(path, "pyl_module_x") → 可调用（调用执行入口，通常返回模块对象）
//   loadlib(path, "*")                → 仅加载链接，返回 True
// 底座 core/dylib.cpp（进程级注册表：路径去重 refcount、永不 unload——函数指针
// 生命周期=进程；锁纪律同 channel.cpp：持锁禁 pyl_error/分配）
void*   pyl_dylib_open(const char* path, char* errbuf, int errcap);  // → LibCtx；失败 nullptr+errbuf
void*   pyl_dylib_sym(void* lib, const char* sym);                   // → 符号地址；失败 nullptr
void    rt_register_loadlib(VM& vm);  // loadlib 内建 + 插件入口包装助手（runtime/loadlib.cpp）
// import .pil 分支共用：把已解析的插件入口符号包成可调用 Native（ExtFn 盒 immortal）
Value   pyl_ext_wrap_entry(VM& vm, void* fn, void* user, const char* name);
// C ABI 表实例（v2 = v1 表尾追加 2 槽；runtime/loadlib.cpp 定义；object.cpp T_PLUGIN 分发共用）
extern const pyl_ApiV1 pyl_ext_api_v1;
// v0.13 .plz（zip 归档）import 通道 + zlib/gzip/zipfile 模块（miniz 3.1.2 底座）：
//   读者 per-VM 缓存（mtime+size 失效）；import 侧错误走 EXC_IMPORT（sys.path 上的
//   坏 .plz 显式可诊断）；.pil-in-.plz 经 pyl_zip_extract 解包到缓存目录
//  （PYLUAPLZCACHE / %TEMP%/pylua_plz）再走既有 dylib 路径
char* pyl_zip_read_entry(VM& vm, const char* zip_path, const char* entry, uint32_t* out_len);
bool  pyl_zip_locate(VM& vm, const char* zip_path, const char* entry);
char* pyl_zip_extract(VM& vm, const char* zip_path, const char* entry);  // 返回真实路径（malloc）
void  pyl_zip_destroy(VM& vm);   // vm_destroy：读者 end + 落魄写态 finalize
void  rt_register_zip(VM& vm);   // zipfile 底座 natives（__zip_* / __zipw_*；core/zip.cpp）
void  rt_register_zlib(VM& vm);  // zlib 模块（runtime/zlib_mod.cpp）
void  rt_register_decimal_core(VM& vm);  // _decimal 模块（decimal 核心原语；runtime/decimal_mod.cpp）
void  rt_register_base64_core(VM& vm);   // _base64 模块（base64 编解码内核；runtime/base64_mod.cpp；前端 stdlib/base64.pyl）
void  rt_register_csv(VM& vm);           // _csv 模块（csv 解析/写出内核；runtime/csv_mod.cpp；前端 stdlib/csv.pyl）
// _csv 对象面（csv_mod.cpp；core/vm 经此委托，状态机不外泄）：
//   Dialect 构造（vm.cpp prim_type_call PK_CSVDIALECT 分发）+ 只读属性拦截
//   （object.cpp pyl_getattr 咽喉点，dec_ctx_getattr 同型）+ reader 前进
//   （object.cpp pyl_iternext 分支委托——调用方 PinGuard 钉 reader 后进入）
Value csv_dialect_construct(VM& vm, uint32_t args_base, int nargs, Dict* kw);
bool  csv_dialect_getattr(VM& vm, CsvDialect* d, Str* name, Value* out);
bool  csv_reader_next(VM& vm, Value reader, Value* out);   // false=耗尽；错误经 pyl_error/csv_throw 上抛
void rt_run_prelude(VM& vm);
// v0.15 宿主补装载：vm_create 期 bootstrap 找不到 stdlib（移动端随包资源位/自定义
// Lib 布局）时——pyl_add_path 注入路径后调用补齐 _prelude + 脚本标准库。幂等可重入
void pyl_load_stdlib(VM& vm);
// 懒载内嵌回退（import.cpp 磁盘探测落空后调；2026-11-23 ctypes 轮）：embed 构建下
// LAZY 名单模块无磁盘文件也可 import；非 embed 构建恒 nullptr
Module* pyl_import_embedded(VM& vm, const char* stem);
// v0.12：CLI 填充 sys.argv（改写 sys 模块 argv list；argv[0]=脚本路径或 '-c'）
void pyl_set_argv(VM& vm, int argc, char** argv);
Value native_register_module(VM& vm, const char* modname);   // 返回 Module，往其 globals 塞函数

// number↔string（core/strconv.cpp）
Str*  int_to_str(VM& vm, int64_t i);
Str*  dbl_repr(VM& vm, double d);
bool  str_to_int64(const char* s, uint32_t n, int64_t* out);   // 十进制整数
bool  str_to_double(const char* s, uint32_t n, double* out);
bool  num_underscores_ok(const char* s, uint32_t n, int base);  // 数字串下划线位置：只能夹在两个数字之间

// format 精简规格（core/strconv.cpp）：[[fill]align][width][.prec][type]
Str*  format_value(VM& vm, Value v, Str* spec);
// printf 风格 "fmt % ..."（%s %r %d %i %f %g %e %x %X %o %c %%，含宽/精度/对齐）
Str*  str_percent_format(VM& vm, Str* fmt, Value rhs);

// 测试钩子
int pyl_run_suite(VM& vm, const char* dir, bool stress);

// ---------------- GC pin：native 内新建对象的临时根 ----------------
// native（构造器/内置函数）在 C 局部新建容器后，若随后跨脚本执行点
// （pyl_call / 生成器 resume / 实例 __eq__ 等），该对象不在任何根集内，
// 安全点 GC 会回收它（GC stress 必现，常规阈值下偶发）。
// 约定：把对象挂到 stack_top 顶端槽位（嵌套调用自 top 起帧，互不冲突），
// 用毕 unpin。异常 longjmp 穿越 pin 区时槽位残留仅致一帧多保留，自愈。
// 判据（2026-11-25 收敛为一句话）：**GC 只在安全点发生**（2026-11-24 移除 emergency
// 回收，用户裁定）——分配点不是 GC 点。跨"会跑用户代码的调用"（pyl_call/pyl_pcall/
// 生成器 resume，以及 pyl_eq/pyl_cmp/pyl_strvalue/pyl_hash/dict_set 等可执行脚本钩子
// 的入口）仍持有的 Value/子对象指针 → 一律 pin（canonical 形态=构造窗三 pin 族：
// 目标容器/fresh 迭代器/当前元素各一槽，逐迭代刷新）。纯分配序列（构造→list_push/
// dict_set 扩容→再构造）之间不会有回收，仅为此设的 pin 是冗余的——存量 200 余处已于
// 2026-11-25 清理；tools/reentry_map.py --pins 出报告，trav_check R14 执法。
// 是否可能重入由 tools/reentry_map.py 按调用图判定（闭包=可达脚本执行入口）；
// 键恒为字符串的字典操作一律用 dict_*_str 变体（整函数不重入）。
// 传不钉（2026-11-25 去句柄化轮）：pyl_call / pyl_pcall / pyl_resume 入口先把被调函数
// 与全部实参压栈成根、之后才有 GC 点（pyl_call_kw / pyl_resume 前序受 trav_check R18
// 与 APICHECK 的 reentry_seq 断言守护）——**只作为实参传出、调用返回后不再解引用的值
// 不需要 pin**；围着调用保护实参的 pin 是冗余的（trav_check R17 执法）。范围只限这
// 几个调用入口：dict_set / pyl_hash / pyl_strvalue 等内核原语不承诺替调用方保活实参
// （它们在自己的重入之间持有实参），跨这些原语仍持有的值照旧要根。
void stack_ensure(VM& vm, Coroutine* co, uint32_t need);
void stack_shrink_memory(VM& vm, Coroutine* co);
// P1-2：活动 StrBuf 登记/摘除/longjmp 出口清理（vm.cpp 实现；owner=登记时
// vm.recover，清理只认本层——内层 execute 吞错不误清外层半成品）
void pyl_sb_register(VM& vm, StrBuf* sb);
void pyl_sb_unregister(VM& vm, StrBuf* sb);
void pyl_sb_cleanup(VM& vm, jmp_buf* owner);
void* pyl_realloc_checked(VM& vm, void* p, size_t oldsz, size_t newsz);  // 检查型 realloc：失败抛预置 MemoryError 单例（旧块完好）；2026-11-24 起不再 emergency 回收重试  // Lua ⑤ luaD_shrinkstack：GC 收尾按帧水位缩栈（>3× 用量→2×）
// 栈顶收缩：[new_top, old_top) 槽清 VAL_NONE。
// 栈收缩=槽死亡契约：不清则帧间残留死值在后续深调用把 top 推回时落入根扫描区，
// mark 已回收对象 → UAF 写（stress 必现、常规阈值下偶发——v0.9 T_LIST 悬挂真因）。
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
    co->dead_wm = new_top;    // 未清写抬升：触及区间转"可能脏"（清水位记账）
  }
}
// 栈顶抬升契约（v0.12 P0，Lua luaD 同型纪律）：活窗 [0, stack_top) 恒为已初始化
// 值。cleared_from = 调用方合法写入终点（调用约定实参寄存器位于 maxstack 之外、
// 先写后抬——[old_top, cleared_from) 是实参不得清）；[max(old_top, cleared_from),
// new_top) 统一清 VAL_NONE 后抬升。一切抬升点必须经此入口：旧分散 bump 曾把
// 未写槽圈进活窗 → 根扫描标记旧帧残留 → 滞后 UAF（栈协议洞族，16:500 真身）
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
  co->dead_wm = new_top;  // [old_top, cleared_from) 为调用方实参区（已写=可能脏）
}
inline uint32_t gc_pin(VM& vm, Value v) {
  Coroutine* co = vm.co;
  // 快路径（2026-11-23 A/B 实测）：容量足时免跨 TU 调 stack_ensure——
  // 钩子咽喉点（cmp/eq/bool 族）每调用双 pin，函数调用开销在排序负载可测
  if (co->stack_top >= co->stacksize) stack_ensure(vm, co, co->stack_top + 1);
  uint32_t slot = co->stack_top++;
  co->stack[slot] = v;
  co->dead_wm = co->stack_top;  // pin 槽已写=可能脏（清水位记账）
  return slot;
}
inline void gc_unpin(VM& vm, uint32_t slot) {
  Coroutine* co = vm.co;
#ifdef PYLUA_APICHECK
  if (slot >= co->stack_top || slot >= co->stacksize) {  // 陈旧 / 越界句柄：错 unpin 致命
    fprintf(stderr, "[apicheck] gc_unpin: 句柄越界或陈旧 slot=%u top=%u size=%u\n",
            slot, co->stack_top, co->stacksize);
    abort();
  }
#endif
  co->stack[slot] = VAL_NONE;
  if (co->stack_top == slot + 1) co->stack_top = slot;
}

// ============ 构造窗守卫（2026-11-23 防再发计划 L1）============
// 纪律条文：native/宿主层持有 fresh GC 对象（新建容器/迭代器/调用产物）跨
// 重入调用点（pyl_hash/pyl_eq/pyl_strvalue/pyl_call 族/dict_set…——可跑用户
// __hash__/__eq__/__str__/__next__）必须用守卫或 pin 挂根；免挂须行内注释
// `// nopin: 理由`（trav_check.py R5/R6 执法）。
//
// 使用域限定：仅 native 层与宿主嵌入层（含 precall/prim_type_call 等被调度
// 循环调用的独立函数）。🔴调度循环（pylV_execute OP 体）内禁用——铁律
// （本文件头注）：longjmp 路径上存在本应析构的自动对象=标准级 UB（函数级），
// 且循环在同函数内捕获异常续跑=半状态被继续执行；OP 体维持 B 轨 dst 重载 +
// 手工 pin 纪律。
//
// 异常路径语义（刻意利用既有契约，非 RAII 全语义）：longjmp 跳过析构 →
// pin 槽残留自愈（上注 gc_pin 契约：仅一帧多保留，保守安全；pyl_call_kw
// 边界 stack_shrink_top 清窗）；SbGuard 残留由恢复点 pyl_sb_cleanup 按
// owner（登记时 vm.recover）定向消费。守卫只许持有"可残留资源"（pin 槽/
// 登记项）——裸 malloc 数组等不可残留资源仍走手工配对纪律。
//
// 错配防护：全部禁拷贝——拷贝=两个析构对同一 slot unpin（陈旧槽位复用类
// 错配）。漏 unpin 方向（含 longjmp 残留）=良性自愈；错 unpin 方向被
// "slot 句柄不出作用域"从结构上排除。
struct PinGuard {
  VM& vm; uint32_t slot;
  PinGuard(VM& vm_, Value v) : vm(vm_), slot(gc_pin(vm_, v)) {}
  ~PinGuard() { gc_unpin(vm, slot); }
  PinGuard(const PinGuard&) = delete;
  PinGuard& operator=(const PinGuard&) = delete;
  void rebind(Value v) { vm.co->stack[slot] = v; }  // 换值不换槽（元素刷新形态）
};
// fresh 容器/对象临时根：T 为 GCObject 派生类型指针（List*/Dict*/Set*/…）
template <typename T>
struct Rooted {
  VM& vm; T obj; uint32_t slot;
  Rooted(VM& vm_, T o) : vm(vm_), obj(o), slot(gc_pin(vm_, v_ptrv(o))) {}
  ~Rooted() { gc_unpin(vm, slot); }
  Rooted(const Rooted&) = delete;
  Rooted& operator=(const Rooted&) = delete;
  operator T() const { return obj; }
  T operator->() const { return obj; }
  void rebind(T o2) { obj = o2; vm.co->stack[slot] = v_ptrv(o2); }  // 换持（旧值交 GC）
};
// 迭代器+当前元素双根（元素 pin 咽喉点化后保留为纵深防御）：next() 命中即
// 刷新元素槽；rebind() 供 strvalue 等产物顶替元素（产物跨 put 扩容窗）
struct IterGuard {
  VM& vm; Value it; uint32_t pit, pelem;
  IterGuard(VM& vm_, Value src)
      : vm(vm_), it(pyl_getiter(vm_, src)),
        pit(gc_pin(vm_, it)), pelem(gc_pin(vm_, VAL_NONE)) {}
  ~IterGuard() { gc_unpin(vm, pelem); gc_unpin(vm, pit); }
  IterGuard(const IterGuard&) = delete;
  IterGuard& operator=(const IterGuard&) = delete;
  bool next(Value* out) {
    if (!pyl_iternext(vm, it, out)) return false;
    vm.co->stack[pelem] = *out;
    return true;
  }
  void rebind(Value v) { vm.co->stack[pelem] = v; }
};
// StrBuf 登记守卫：根治"多路径出口漏摘登记"（死栈帧滞留活动链 → 后续
// cleanup 对其 free_buf = SEGV）。早退/bytes 分支 return 前无需手工摘除。
struct SbGuard {
  VM& vm; StrBuf* sb;
  SbGuard(VM& vm_, StrBuf& s) : vm(vm_), sb(&s) { pyl_sb_register(vm_, sb); }
  ~SbGuard() { pyl_sb_unregister(vm, sb); }
  SbGuard(const SbGuard&) = delete;
  SbGuard& operator=(const SbGuard&) = delete;
};
// pin 帧水位（零新机制——pin 即栈槽，水位即 stack_top）：批量 pin 一次性
// 回收，LIFO 配对；gc_pin_frame 之后的一切 pin（含不留句柄式/守卫）由
// unpin_frame 清 [frame, top) 统一回收。异常路径残留同自愈契约。
inline uint32_t gc_pin_frame(VM& vm) { return vm.co->stack_top; }
inline void gc_unpin_frame(VM& vm, uint32_t frame) { stack_shrink_top(vm.co, frame); }

// ============ 作用域根（2026-11-25 去句柄化轮）============
// 两句话模型：①传出去的不归你管（见上"传不钉"）；②要留的放进作用域。RootScope 构造
// 记当前协程栈水位，析构清 [wm, top)——作用域内的一切 pin（含不留句柄的 keep）统一
// 回收：没有逐个 unpin，也就没有错摘 / 早摘 / 漏摘 / 句柄 0 哨兵这一类问题。
// 零新机制：就是 gc_pin_frame / gc_unpin_frame 的 RAII 外壳（pin 即栈槽，水位即 stack_top）。
// 使用域同守卫：native 与宿主层；禁入调度循环 pylV_execute 与"带本地 setjmp 且落点后
// 继续执行"的函数——那两处维持手工水位。异常路径同守卫契约：longjmp 跳过析构时槽位
// 由调用边界收缩点清掉（pyl_call_kw 返回 / pcall_land / unwind），只多保活一阵。
// 选型：单值→PinGuard / Rooted<T>，迭代→IterGuard，多个 / 变长 / 累加器 / 多出口→RootScope。
struct RootScope {
  // 可变槽句柄：只在所属作用域内有效（出作用域即失效；无代际校验——它不跨函数传递）。
  // 专用类型：`Value x = scope.slot(..)` 这类"把槽下标当值用"的误写直接编译失败
  struct Slot { uint32_t idx; };
  VM& vm; Coroutine* co; uint32_t wm;
  explicit RootScope(VM& vm_) : vm(vm_), co(vm_.co), wm(co->stack_top) {}
  ~RootScope() {
#ifdef PYLUA_APICHECK
    if (vm.co != co || co->stack_top < wm) {  // 协程被切换 / 水位被压到作用域入口之下
      fprintf(stderr, "[apicheck] RootScope 析构: vm.co 变更或水位倒挂 (top %u < wm %u)\n",
              co->stack_top, wm);
      abort();
    }
#endif
    stack_shrink_top(co, wm);
  }
  RootScope(const RootScope&) = delete;
  RootScope& operator=(const RootScope&) = delete;
  // 两个入口的分工：keep＝钉住不再变，返回原值（可内联取指针）；slot＝开一个会换值的槽，
  // 返回槽句柄（配 set/get）
  Value keep(Value v) { gc_pin(vm, v); return v; }
  Slot slot(Value v) { return Slot{gc_pin(vm, v)}; }      // 可变槽（累加器 / 当前元素）
  void set(Slot s, Value v) { co->stack[s.idx] = v; }     // 换值不换槽
  Value get(Slot s) const { return co->stack[s.idx]; }
};

// ============ 保活表释放点（2026-11-25）============
// 机制（2026-11-25 接入，字段见 VM::keep 注释）：对象分配即进 VM 级的保活表（gc_alloc）；
// 调度循环在每条指令结束前把表截回本层入口水位（gc_check_tail / keep_mark）——脚本自己的
// 垃圾照常回收，卡在 native 手里、还没写回栈或容器的对象保活到所在指令结束；脚本返回给 native 的
// 值自动入表（pyl_call_kw / pyl_resume 的返回值收养）。所以 native 里新建的对象、迭代取出
// 的元素、调用返回值跨重入不必再钉。
// 存量守卫（Rooted / PinGuard / IterGuard / RootScope）原样保留：它们与保活表并行，重复挂根
// 是安全冗余。
// 代价：长循环 native 的浮动垃圾会保活到它返回，释放点就是给这种循环用的——循环体里每轮
// 一个 KeepRelease，轮末放掉本轮入表的项。
//
// 为什么独立成类型、不并进 RootScope 的析构：RootScope 在函数顶层也用，它的析构一旦截表，
// "辅助函数把新对象返回给 native 调用方"的地方全要调用方显式挂根——等于回到旧纪律，自动
// 挂根白做。KeepRelease 是作者在循环体里明确写出来的，只有那里截。裸的两个函数留给不能用
// RAII 的地方（本地 setjmp 且落点后继续执行的函数）。
//
// 用法（跨轮还要用的值放外层 RootScope；本轮产出的不用管）：
//   RootScope s(vm);  s.keep(it);  s.keep(v_ptrv(out));
//   while (pyl_iternext(vm, it, &v)) {
//     KeepRelease kr(vm);        // 构造记水位；本轮入表的项在 } 处放掉
//     Value r = pyl_call(vm, pred, &v, 1);   // v / r 是本轮产出：轮内有根，轮末放掉
//     if (pyl_truthy(vm, r)) list_push(vm, out, v);
//   }
// 三条规则：
//   ① 只放循环体里，不放函数顶层（理由见上）。
//   ② 出了作用域还要用的值，先 keep 进外层 RootScope；每轮换值的用 slot + set，不要拿
//      C++ 局部去接（Value best; … best = v; ——根在 } 处放掉，下一轮重入时悬挂）。
//   ③ 忘了放是良性的（多保活一阵），放过头才致命：水位必须在本轮开头取，不能在循环外取
//      一次、循环内反复放。APICHECK 档断言水位不越过当前调度循环层。
// 异常路径同守卫契约：longjmp 跳过析构 = 少放一次，外层循环下一个安全点会截断，良性。
// 详见 docs/内存管理.md §5.7。
inline uint32_t gc_keep_mark(VM& vm) { return vm.keep_n; }
inline void gc_keep_release(VM& vm, uint32_t km) {
#ifdef PYLUA_APICHECK
  if (km < vm.keep_mark) {  // 越过外层：会放掉别的调用上下文的根
    fprintf(stderr, "[apicheck] gc_keep_release: 水位 %u 越过当前层水位 %u\n", km, vm.keep_mark);
    abort();
  }
#endif
  if (vm.keep_n > km) vm.keep_n = km;
}
inline void keep_trim(VM& vm) {
  if (vm.keep_n != vm.keep_mark) vm.keep_n = vm.keep_mark;
}
// 指令尾安全点：调度循环 15 处指令体尾部专用（NEWLIST / NEWTUPLE / NEWDICT / NEWSET /
// CLOSURE、CALL ×5、CALL_LIST、TAILCALL ×3、CONCAT）——先把保活表截到当前层水位，再 gc_check。
// 🔴只能用在"指令体产物已写回栈槽、循环不再持裸值"的位置：precall 里那两处 gc_check 可能
// 处在 native 调用窗内（native 经 pyl_call_kw 进来），在那里截断会放掉 native 还在用的根。
// 调用它的指令体自己的创建一律走 _tmp（产物立即写回，入表只是开销）
inline void gc_check_tail(VM& vm) {
  keep_trim(vm);  // 本指令的垃圾立刻可收
  gc_check(vm);
  keep_trim(vm);  // 回收回调（__del__ / weakref）可能又往表里放了东西——指令边界上恢复不变式
}
// 指令尾截断（不回收）：调度循环里"会重入或会分配"的指令体（算术 / 比较 / 属性 / 下标 /
// 迭代 / 真值 / 长度 / 成员……）在写回寄存器之后、VM_BREAK 之前调用——把保活表截回当前层水位。
// 🔴不能只靠 gc_check_tail：脚本循环的循环体里未必有安全点指令（CALL / NEW* / CONCAT）。
// `for x in gen: acc = acc + x`、`for x in gen: last = x` 这种写法，每轮经 pyl_call / pyl_resume
// 收养进表的值没人放，表随迭代线性增长，每次回收都要遍历整张表（2026-11-25 性能比对抓到：
// 实例 __add__ 循环慢 146%，5 万次循环后表里 5 万项）。
// 不放在调度循环顶部：那会给每条指令添两次读存，而只有这类指令需要（trav_check R20 执法：
// 每个指令体要么有截断，要么在"不重入也不分配"的例外清单里）。
// 纯宿主层清表（gc_full / gc_minor / gc_check 入口调用，判据见 VM::keep 注释）：没有调度
// 循环、也没有 native 调用在跑时，表里只可能是宿主层自己建的对象——宿主层不享受保活
inline void gc_keep_host_flush(VM& vm) {
  if (vm.exec_depth == 0 && vm.host_calls == 0) vm.keep_n = 0;
}
struct KeepRelease {
  VM& vm; uint32_t km;
  explicit KeepRelease(VM& vm_) : vm(vm_), km(gc_keep_mark(vm_)) {}
  ~KeepRelease() { gc_keep_release(vm, km); }
  KeepRelease(const KeepRelease&) = delete;
  KeepRelease& operator=(const KeepRelease&) = delete;
};

// ============ 禁 GC 守卫（2026-11-25；内存管理 §9）============
// 构造把禁 GC 计数加一并登记，析构出栈并把计数恢复成构造时的值。窗口内自动回收不运行
//（gc_check / gc_minor 直接返回）；显式 gc.collect() 照常生效；__del__ 与 weakref 回调推迟到窗口
// 结束后的第一个安全点；脚本在窗口内看到的 gc.isenabled() 是 False。窗口内脚本自己调的
// gc.disable() / gc.enable() 不保留——出栈恢复的是构造时的值。
//
// 用在哪：结果留存、窗口有界的批量构造（list / dict / set / tuple / sorted 的物化）。不要包
// “消费型”循环——join / sum / max 这类会把中间产物全留到窗口结束；也不要包无界的东西。
//
// 🔴为什么不能是普通的“构造加一、析构减一”：守卫漏析构在这里不是良性的——禁 GC 计数多留一层，
// 这个 VM 的自动回收就永久停用。而 native 的错误走 longjmp，恰好跳过析构。所以配了落点恢复：
// 登记项放在 VM 自己的数组里；每个 setjmp 落点调 pyl_gc_pause_land(vm, 该帧进入时记下的栈深)，
// 把本层之下被抛弃的帧里来不及析构的守卫一并作废（trav_check R21 查每个落点都调了）。落点
// 恢复不读死栈帧。APICHECK 档在调度循环与 pcall 的出口断言本层没有登记残留。
//
// 使用域：native 与宿主层。带本地 setjmp 的函数照常可用——它的落点有自己的 land 调用。
// 嵌套上限 255 层（计数是 uint8，到顶后不再增加，仍在禁用区）。禁拷贝；不要构造在堆上
//（析构按栈序出栈，APICHECK 档断言自己就是栈顶）。
//
//   Value batch_build(VM& vm, ...) {
//     GcPause pause(vm);                 // 自动回收停到这里为止
//     for (...) { ...建对象、填进 out... }   // 窗口有界：循环次数由实参决定
//     return v_ptrv(out);                // 析构：计数恢复，回收从下一个安全点继续
//   }
struct GcPause {
  VM& vm; uint32_t idx;
  explicit GcPause(VM& vm_) : vm(vm_), idx(pyl_gc_pause_enter(vm_)) {}
  ~GcPause() { pyl_gc_pause_leave(vm, idx); }
  GcPause(const GcPause&) = delete;
  GcPause& operator=(const GcPause&) = delete;
};

}  // namespace pyl

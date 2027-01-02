// pyl.h — PyLua 内部统一头：值表示(NaN-Boxing)、指令集、对象模型、GC、VM、运行时 API。
#pragma once

// 语言版本单一来源：POSIX 系统库槽 /usr/lib/pylua<PYLUA_VERSION>、sys.version 串共用（勿散落字面量）
#define PYLUA_VERSION "0.14.0"

#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// 内核彻底零非局部跳转：错误统一走 C++ 异常展开，确定性清理全部由标准 RAII 析构完成。

#include "host/pylua_ext.h"
#include "mm/gc.h"    // mm::Heap：唯一 GC 内核（三色 + 增量 major）
#include "mm/value.h" // 值层单一来源（与 src/mm 共用一份定义）
#include "simd/simd.h"
#include "vm/fiber_ctx.h"

namespace pyl {

struct VM;
namespace mm {
class ImmixSpace;
struct Allocator;
} // namespace mm

// C++ 异常控制流载体：异常对象只存 VM::err；PylThrown 无载荷。
using mm::PylThrown;

// ---- §3 值与内存表示：NaN-Boxing（技术方案 §3.1） ----
// 单一来源：src/mm/value.h（引擎与 src/mm 共用 Value/box/单例/取值器/GCObject 头）。
using mm::GCObject;
using mm::Value;
namespace box = mm::box;
using mm::i_fits48;
using mm::v_dbl;
using mm::v_dblv;
using mm::v_int;
using mm::v_int48;
using mm::v_is_bool;
using mm::v_is_double;
using mm::v_is_int;
using mm::v_is_none;
using mm::v_is_ptr;
using mm::v_is_tagged;
using mm::v_ptr;
using mm::v_ptrv;
using mm::v_truthy_raw;
using mm::VAL_FALSE;
using mm::VAL_NONE;
using mm::VAL_NOSELF;
using mm::VAL_TRUE;
using mm::VAL_UNDEF;
using mm::vtag;

struct Type;
struct Shape;
struct AddrRootNode;
struct FiberMailbox;
struct PluginObj;
struct VMEventDispatcher;
template <class T> class Handle;
template <class T> class Root;

// ---- §6.1 指令编码：op(7) A(8) k(1) B(8) C(8)，Lua 5.4 同型 ----
using Instruction = uint32_t;

enum Op : uint8_t {
    OP_MOVE,
    OP_LOADK,
    OP_LOADI,
    OP_LOADNIL,
    OP_LOADTRUE, // k=0 True / k=1 False（原 OP_LOADFALSE 合并）
    OP_GETGLOBAL,
    OP_SETGLOBAL,
    OP_GETUPVAL,
    OP_SETUPVAL,
    OP_GETFIELD,
    OP_SETFIELD,
    OP_GETTABLE,
    OP_SETTABLE,
    OP_SELF,
    OP_NEWLIST,
    OP_LIST_APPEND, // k=0 常规追加 / k=1 允许 VAL_UNDEF（延迟默认值占位）
    OP_NEWTUPLE,
    OP_NEWDICT,
    OP_DICT_INSERT,
    OP_SETDEF, // k=0 位置默认表 / k=1 仅关键字默认表（原 OP_SETKWDEF 合并）
    OP_CLOSURE,
    OP_CALL,
    OP_CALL_LIST,
    OP_RETURN,
    OP_ADD,
    OP_SUB,
    OP_MUL,
    OP_DIV,
    OP_IDIV,
    OP_MOD,
    OP_POW,
    OP_NEG,
    OP_BAND,
    OP_BOR,
    OP_BXOR,
    OP_SHL,
    OP_SHR,
    OP_BNOT,
    OP_NOT,
    OP_LEN,
    OP_CONCAT,
    OP_IN,
    OP_ISEQ,
    OP_ISNE,
    OP_ISLT,
    OP_ISLE,
    OP_ISGT,
    OP_ISGE,
    OP_ISID,
    OP_JMP,
    OP_JMPF,
    OP_JMPT,
    OP_GETITER,
    OP_FORITER,
    OP_ISNONE, // k=0 判 None / k=1 判 VAL_UNDEF（延迟默认值检查）
    OP_TRYGETFIELD, // k=0 属性名（C 为名字常量低位，受 EXTEND 高位累积）/ k=1 表键（C 为键寄存器）
    OP_TAILCALL,
    OP_EXTEND, // 属性指令名字常量下标的高位（EXTENDED_ARG 同型：ext = ext<<8 | C；紧邻前置属性指令）
    OP_TOSTR,  // k=0 str / k=1 repr（原 OP_TOREPR 合并）
    OP_FCMPLT,
    OP_FCMPLE,
    OP_FCMPGT,
    OP_FCMPGE,
    OP_FCMPEQ,
    OP_FCMPNE,
    OP_ADDI,
    OP_SUBI,
    OP_MULI,
    // 原位变体（iAsBx 无 k 位，需独立操作码）
    OP_IADDI,
    OP_ISUBI,
    OP_IMULI,
    OP_FORPREP,
    OP_FORLOOP,
    // 解包专用指令（编译器发射）：A=目标连续寄存器基址，B=源寄存器；
    // k=0 顺序解包：C=元素数；k=1 星号解包：C=before | (after<<4)（各 4 位，超界回退 __unpack_ex）。
    OP_UNPACK_SEQUENCE,
    // 冷指令二级分派：C=子操作码（MiscSub，0..6），A/B/k 按子操作码解释。
    // 收编原 NEWSET/SET_INSERT/RAISE/RERAISE/YIELD/RESUMEVAL/CLOSE（编译器正常指令，参与 .plc）。
    OP_MISC,
    // 自适应特化变体（运行时 quickening 产物，编译器不发射、.plc 不序列化；编码与泛型同型）。
    // 仅保留循环类特化（真正内联 out-of-line 的 FORITER/FORLOOP 步进）；算术/比较/下标/LEN 的
    // 泛型 handler 已内联同样的快路径，不再另设特化操作码。见 docs/字节码规范.md §4.3。
    OP_FORLOOP_II,
    OP_FORLOOP_LIST,
    OP_FORLOOP_TUPLE,
    OP_FORITER_LIST,
    OP_FORITER_TUPLE,
    OP_FORITER_BYTES,
    OP_FORITER_STR,
    OP_FORITER_BYTEARRAY,
    OP_SLICE_GET, // 编译器发射：obj[a:b:c] 一步切片（A=结果及 A+1..A+3 起止步、B=obj）
    // 编译器发射：纯关键字调用（无 * / **）。A=callee 基址；B=callee 后总槽数（C+2*nkw）；C=前缀槽数
    // （位置实参 + k=1 时的 self 槽）；k=1 表示 SELF 方法布局（A+1=self/哨兵）；kw 对为 (name,value)。
    OP_CALL_KW,
    // 运行时 quickening 产物（不序列化）：字典视图/枚举/zip/reversed/range 的 FORITER 特化。
    OP_FORITER_DICT,
    OP_FORITER_DICT_KEYS,
    OP_FORITER_DICT_VALUES,
    OP_FORITER_DICT_ITEMS,
    OP_FORITER_RANGE,
    // 运行时 quickening 产物（不序列化）：enumerate/zip/reversed 的 FORITER 特化，
    // C=子类型（0=ENUM, 1=ZIP, 2=REVERSED；k=1 时为 FORLOOP 特化，deopt 回 FORLOOP）。
    OP_FORITER_SPEC,
    // 编译器窥孔优化产物（参与 .plc 序列化；编码与泛型同型）。
    // 常量运算变体：A=dst，B=左操作数寄存器，C|(k<<8)=常量池下标（0..511）。
    OP_ADDK,
    OP_SUBK,
    OP_MULK,
    OP_DIVK,
    OP_IDIVK,
    OP_MODK,
    OP_BANDK,
    OP_BORK,
    OP_BXORK,
    OP_SHLK,
    OP_SHRK,
    OP_ISEQK,
    OP_ISNEK,
    OP_ISLTK,
    OP_ISLEK,
    OP_ISGTK,
    OP_ISGEK,
    // GETGLOBAL + CALL 融合：A=callee 基址，B=实参数+1，C|(k<<8)=全局名常量池下标（0..511）
    OP_CALL_GLOBAL,
    // 运行时 quickening 产物（不序列化）：单态调用点特化。编码同 OP_CALL，C=调用点 IC 槽下标+1。
    OP_CALL_PY_EXACT,    // 单态 Python 函数精确参数快路径（跳过类型分发/参数形态检查）
    OP_CALL_NATIVE_FAST, // 单态 Native 快路径
    OP_COUNT
};

// OP_MISC 的 C 字段二级子操作码（0..6）；A/B/k 语义见各子操作码。
enum MiscSub : uint8_t {
    MISC_NEWSET = 0,    // A=dst, B=元素数预留提示（原 C，移入 B 以腾出 C）
    MISC_SET_INSERT = 1, // A=set, B=元素
    MISC_RAISE = 2,     // A=异常对象/类, k=1 时 B=__cause__
    MISC_RERAISE = 3,   // A=异常对象（k=1 为裸 raise，运行期取当前活跃异常）
    MISC_YIELD = 4,     // A=产出值
    MISC_RESUMEVAL = 5, // A=dst = co.resume_arg
    MISC_CLOSE = 6,     // A=起始寄存器（关闭 base+A 起 open upvalue）
    // yield from 单步：A=it 基址寄存器（it, A+1=sendv, A+2=result, A+3=alive 标志连续 4 槽）
    MISC_YIELD_FROM = 7,
};

inline uint8_t i_op(Instruction i) { return i & 0x7F; }
inline uint8_t i_a(Instruction i) { return (i >> 7) & 0xFF; }
inline uint8_t i_k(Instruction i) { return (i >> 15) & 1; }
inline uint8_t i_c(Instruction i) { return (i >> 16) & 0xFF; }
inline uint8_t i_b(Instruction i) { return (i >> 24) & 0xFF; }
inline uint32_t i_bx(Instruction i) { return (i >> 15) & 0x1FFFF; }
inline int32_t i_sbx(Instruction i) { return (int32_t)i_bx(i) - 0xFFFF; }
inline int32_t i_sj(Instruction i) { return ((int32_t)i) >> 7; }
constexpr int SBX_BIAS = 0xFFFF;

constexpr Instruction mk_iABC(Op op, int a, int b, int c) {
    // 移位前先转无符号：`(b & 0xFF) << 24` 在 int 上是 0xFF000000 溢出（有符号左移 UB；审计-11 L1）
    return (Instruction)op | ((Instruction)((uint32_t)a & 0xFFu) << 7) | ((Instruction)((uint32_t)c & 0xFFu) << 16) |
           ((Instruction)((uint32_t)b & 0xFFu) << 24);
}
constexpr Instruction mk_iABCk(Op op, int a, int b, int c, int k = 1) {
    return mk_iABC(op, a, b, c) | ((Instruction)(k & 1) << 15); // k 位（bit15）
    // iABC 专用空闲位（iABx/iAsBx 的 Bx 含 bit15——两类指令编码域不交叉）。
}
constexpr Instruction mk_misc(MiscSub sub, int a, int b = 0, int k = 0) {
    return mk_iABCk(OP_MISC, a, b, (int)sub, k);
}
constexpr Instruction mk_iABx(Op op, int a, uint32_t bx) {
    return (Instruction)op | ((a & 0xFF) << 7) | ((bx & 0x1FFFF) << 15); // Bx 与 A 不重叠（bit15 起）
}
constexpr Instruction mk_iAsBx(Op op, int a, int32_t sbx) { return mk_iABx(op, a, (uint32_t)(sbx + SBX_BIAS)); }
constexpr Instruction mk_iJ(Op op, int32_t off) { return (Instruction)op | (((Instruction)off << 7) & 0xFFFFFF80u); }
const char *op_name(Op op);


} // namespace pyl

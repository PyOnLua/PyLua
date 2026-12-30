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
    OP_LIST_APPEND,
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
    OP_ISNONE,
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

// ---- §4 堆对象模型 ----
enum TypeTag : uint8_t {
    T_STR,
    T_LIST,
    T_DICT,
    T_TUPLE,
    T_INT64,
    T_RANGE,
    T_SLICE,
    T_PROTO,
    T_FUNCTION,
    T_NATIVE,
    T_BOUND,
    T_WRAPPER,
    T_UPVAL,
    T_TYPE,
    T_INSTANCE,
    T_MODULE,
    T_COROUTINE,
    T_ITER,
    T_SUPER,
    T_SET,
    T_FILE,
    T_REGEX,
    T_REMATCH,
    T_DICTVIEW,
    T_BIGINT, // 任意精度整数（尾部追加；.plc 不序列化 TypeTag 本身）
    T_BYTES,
    T_BYTEARRAY,
    T_CHANNEL,
    T_THREAD,
    T_WEAKREF,
    T_PLUGIN, // 二进制扩展库对象：句柄式
    T_DECIMAL,
    T_DECCTX, // decimal Context：mpd 上下文参数（标量直存）+ flags/traps 集合视图 + capitals + with 语句 saved 槽（trav
              // 标记三个脚本引用）
    T_MAPPINGPROXY, // 类的 __dict__ / vars(cls) 的只读视图（typing 轮 3d-2，尾部追加）
                    // 包一个 Dict*，读操作全部转发、写操作报 TypeError——CPython mappingproxy 同型
    T_MEMVIEW, // 内存视图 memoryview（尾部追加）：零拷贝共享 bytes/bytearray 数据面；owner 以 Value 持有（trav
               // 挂根），data 是基数据区偏移快照——bytearray 导出计数（exports>0 禁一切变长，CPython 同款
               // BufferError）保证块不搬移，bytes 本身不可变 → 指针恒有效
    T_NATITER,
    T_ARRAY,
    T_LRU,
    T_FRAME,   // 调试帧对象（调试体系轮，尾部追加；runtime/monitoring.cpp）
    T_MONITOR, // sys.monitoring 状态（调试体系轮，尾部追加；懒建于 vm.mon）
    T_SHAPE,   // 对象布局 shape/hidden class（item 2，尾部追加）：不可变、可共享、GC 对象
    T_SHARED,  // 线程共享区句柄（thread_shared 轮，尾部追加）：只持 region 引用，数据在 GC 堆外；非移动、无 traverse
    T_PARTIAL,     // functools.partial 原生可调用对象（尾部追加；functools_native.cpp）
    T_DEQUE,       // collections.deque 原生环形缓冲（尾部追加；collections_native.cpp）
    T_DEFAULTDICT, // collections.defaultdict 原生字典（尾部追加；collections_native.cpp）
    T_TIMEDELTA,   // datetime.timedelta 原生值对象（尾部追加；datetime_core.cpp）
    T_DATETIME,    // datetime.datetime 原生值对象（尾部追加；datetime_core.cpp）
    T_STRINGIO,    // io.StringIO 原生文本缓冲（尾部追加；io_native.cpp）
    T_BYTESIO,     // io.BytesIO 原生字节缓冲（尾部追加；io_native.cpp）
    T_COUNT
};
static_assert(sizeof(TypeTag) == 1, "TypeTag 必须是单字节（与 GCObject::tt 一致）");

// 统一类型哈希特性表（单一权威来源，避免 key_needs_memo / dict_key_plain / hash_plain 漂移）
enum TypeHashFlags : uint8_t {
    THF_NONE = 0,
    THF_NEEDS_MEMO = 1u << 0, // dict/set rehash 需保留备注哈希（防重入或跨表示漂移）
    THF_NON_PLAIN = 1u << 1,  // 禁止进入 NoGCGuard 下的 dict_*_plain 快路径
};
struct TypeHashTable {
    uint8_t f[T_COUNT]{};
};
inline constexpr TypeHashTable kTypeHashTable = []() constexpr {
    TypeHashTable t{};
    constexpr uint8_t kBoth = THF_NEEDS_MEMO | THF_NON_PLAIN;
    t.f[T_INSTANCE] = kBoth;
    t.f[T_TUPLE] = kBoth;
    t.f[T_SET] = kBoth;
    t.f[T_DECIMAL] = kBoth;
    t.f[T_SLICE] = kBoth;
    t.f[T_DATETIME] = kBoth;
    t.f[T_TIMEDELTA] = kBoth;
    t.f[T_PLUGIN] = kBoth;
    return t;
}();
static_assert(sizeof(kTypeHashTable.f) == T_COUNT, "kTypeHashTable 必须覆盖全部 TypeTag");
// 指针类型 tag（v11，定义与读写辅助函数在 src/mm/object.h）：tt == T_FORWARD 的 8 字节不是对象头，
// 而是转发条目——tt 之后的 56 位是 Next 指针（年轻代搬迁后的旧副本指向新副本）。
// 它不属于 [0, T_COUNT)，不进类型表；读对象头之前必须先排除它（GC 入口已全部按此顺序排好）。
constexpr TypeTag T_FORWARD = static_cast<TypeTag>(mm::T_FORWARD);

// 8B 对象头定义在 src/mm/value.h（GCObject：tt/flags/marked/size，单一来源；对象 16 字节对齐，
// 负载从偏移 8 起）。稳定身份号 uid 已惰性化（见 gc_obj_uid 侧表），不再内联——id()/默认 hash/LRU/
// 插件身份键在首次使用时分配，IC 键改用对象地址+搬迁代际。tt 是 TypeTag。

struct Str {
    GCObject h;
    uint32_t hash;
    uint32_t len;
    char data[];
};
// Str 码点长度槽：非 ASCII 串在 NUL 之后带 4 字节 uint32（data[len+1..len+4]，地址可能未对齐，
// 一律经 memcpy 读写），值 0 = 尚未计算；首次取码点数时算好写回（I6：计算与写槽之间不得有
// 分配/安全点）。ASCII 串不带槽（码点数 == len）。
// 是否带槽在分配时就定死（pyl_str_alloc_size 的 may_non_ascii），不设存在标志位：
//   · 非 ASCII 串必须分配槽；拿不准就分配（结果若是 ASCII，槽空着不用，至多多占 4 字节）。
//   · T_STR 的分配只允许出现在 src/core/string.cpp 与 CONCAT 链快路径（vm_exec.cpp），
//     大小一律经 pyl_str_alloc_size 计算。
inline constexpr uint32_t kStrCpSlotBytes = 4;
inline size_t pyl_str_alloc_size(uint32_t n, bool may_non_ascii) {
    return sizeof(Str) + (size_t)n + 1 + (may_non_ascii ? kStrCpSlotBytes : 0);
}
// 槽读写的范围保证：非 ASCII 且对象实际大小容得下槽（h.size 是对齐后的分配大小）。后半项只是
// 防御——即使某分配点漏了槽，也只会读到本对象内的对齐填充并退回慢路径，不会越界读到相邻对象。
inline bool pyl_str_has_cp_slot(const Str *s) {
    return !(s->h.marked & mm::OBJ_ASCII) && (size_t)s->h.size >= pyl_str_alloc_size(s->len, true);
}
inline uint32_t pyl_str_cp_slot_get(const Str *s) {
    uint32_t v;
    memcpy(&v, s->data + s->len + 1, sizeof(v));
    return v;
}
inline void pyl_str_cp_slot_set(Str *s, uint32_t v) {
    memcpy(s->data + s->len + 1, &v, sizeof(v));
}
// 建串后顺手填码点数（调用方已知结果码点数时省掉首次 len() 的全串解码）；ASCII 串/无槽则忽略。
inline void pyl_str_cp_hint(Str *s, uint32_t cplen) {
    if (cplen && pyl_str_has_cp_slot(s))
        pyl_str_cp_slot_set(s, cplen);
}
#ifdef PYLUA_APICHECK
// 仅 APICHECK：两段式建串按 may_non_ascii=false（无槽）分配的调试标记，finalize 时结果若非 ASCII
// 即违约中止（占 flags 空闲高位，只在两步之间的无根半建对象上出现，release 构建不存在）。
inline constexpr uint8_t STR_DBG_NO_CP_SLOT = 0x80u;
#endif
// str 码点位置侧表条目（_enable_side_table 显式启用；per-VM 开放寻址表，非 GC 根）
struct StrPosEnt {
    Str *s;          // 键：建表时 pin_forever 固定地址（可搬 Str 不再默认稳定）
    uint64_t uid;    // 建表时的 gc_obj_uid；APICHECK/地址复用防御
    uint32_t cplen;  // 码点数 == len(s)
    uint32_t stride; // 1=全量偏移（_enable_side_table）；32=自动惰性步进检查点索引
    uint32_t *offs;  // stride==1 时 cplen+1 个；stride>1 时 ceil(cplen/stride)+1 个字节偏移
};
// 字节串：Str 同型布局（无 NUL 终止）。
struct Bytes {
    GCObject h;
    uint32_t hash;
    uint32_t len;
    char data[];
};
struct Int64 {
    GCObject h;
    int64_t v;
};
struct BigInt {
    GCObject h;
    uint32_t len;
    uint8_t neg;
    uint32_t limbs[];
};
struct List {
    GCObject h;
    Value *items;
    uint32_t size;
    uint32_t cap;
    Value inline_items[4]; // 声明的最小尾区；实际尾区延伸到对象分配末尾（见 list_inline_cap）
}; // 小列表内联存储（items 指向这里）
// 内联尾区容量由对象实际分配大小推出：h.size 是分配器按 16 字节对齐后的字节数（默认构造的
// List 56 B → 64 B），尾区从 inline_items 起、到 h.size 止，能放几个 Value 就是几个（默认 5）。
// 已知元素数的构造走 pyl_new_list_n：总大小不超过 kListInlineMax 的列表整个放在对象里
// （单次分配，容量 ≥ n），超过则默认对象 + 外置块。访问尾区一律经 items 指针，不按下标写死 4。
inline constexpr uint32_t kListInlineMin = 4;    // 声明的最小尾区（sizeof(List) 口径）
inline constexpr uint32_t kListInlineMax = 1024; // 内联时对象总大小上限
inline uint32_t list_inline_cap(const List *l) {
    return (uint32_t)((l->h.size - offsetof(List, inline_items)) / sizeof(Value));
}
enum ListStrat : uint8_t {
    LIST_STRAT_GENERIC = 0, // 默认（0 初始化）：总是参与 GC 扫描，无同质假设
    LIST_STRAT_INT48 = 1,   // items[0..size-1] 全为 int48
    LIST_STRAT_DOUBLE = 2,  // items[0..size-1] 全为 double
    LIST_STRAT_EMPTY = 3,   // 空列表；首次写入时晋升为 INT48 / DOUBLE / GENERIC
};
inline ListStrat list_strat(const List *l) {
    return (ListStrat)((l->h.flags & mm::OBJ_FLAG_LIST_STRAT_MASK) >> mm::OBJ_FLAG_LIST_STRAT_SHIFT);
}
inline void list_set_strat(List *l, ListStrat s) {
    l->h.flags = (uint8_t)((l->h.flags & ~mm::OBJ_FLAG_LIST_STRAT_MASK) | ((uint8_t)s << mm::OBJ_FLAG_LIST_STRAT_SHIFT));
}
inline void list_observe_val(List *l, Value v) {
    ListStrat s = list_strat(l);
    if (PYL_MM_LIKELY(s == LIST_STRAT_INT48)) {
        if (PYL_MM_UNLIKELY(!v_is_int(v)))
            list_set_strat(l, LIST_STRAT_GENERIC);
        return;
    }
    if (s == LIST_STRAT_DOUBLE) {
        if (PYL_MM_UNLIKELY(!v_is_double(v)))
            list_set_strat(l, LIST_STRAT_GENERIC);
        return;
    }
    if (s == LIST_STRAT_EMPTY) {
        if (l->size == 0) {
            list_set_strat(l, v_is_int(v) ? LIST_STRAT_INT48 : (v_is_double(v) ? LIST_STRAT_DOUBLE : LIST_STRAT_GENERIC));
        } else {
            list_set_strat(l, LIST_STRAT_GENERIC);
        }
    }
}
struct Entry {
    Value k;
    Value v;
};
// 小型字典内联初始缓冲：首次 rehash 的 ecap<=4 时直接指向对象内尾区（随年轻代 bump/搬迁,
// 死亡无需 free_payload）；扩容/变 generic 时外置到堆块。指针在 gc_relocate_fixup 中重定位。
inline constexpr uint32_t DICT_INLINE_ECAP = 4;
inline constexpr uint32_t DICT_INLINE_ICAP = 8;
// generic：1=条目块在 ecap 个条目之后再接 ecap 个 uint64 的哈希备注区（与条目按下标平行），记"备注键"入表时算好的哈希。
struct Dict {
    GCObject h;
    Entry *entries;
    uint32_t ecap;
    uint32_t esize;
    uint32_t elive;
    uint32_t head;
    uint32_t *index;
    uint32_t icap;
    uint32_t dead;
    uint64_t gen;
    uint32_t version;
    uint8_t generic;
    uint64_t key_bloom;
    Entry inline_entries[DICT_INLINE_ECAP];
    uint32_t inline_index[DICT_INLINE_ICAP];
};
// 64-bit 2-bit bloom mask from 32-bit key hash (for O(1) method-IC negative lookup on Instance::attrs)
inline uint64_t dict_key_bloom_bit(uint32_t h) { return (1ull << (h & 63u)) | (1ull << ((h >> 6) & 63u)); }
// SwissTable 16-byte SIMD control group helpers (attached to external d->index when icap >= 16)
inline constexpr uint8_t DICT_CTRL_EMPTY = 0x80u;
inline constexpr uint8_t DICT_CTRL_DELETED = 0xFEu;
inline size_t dict_index_bytes(uint32_t icap) {
    return (icap >= 16) ? ((size_t)icap * sizeof(uint32_t) + icap + 16) : ((size_t)icap * sizeof(uint32_t));
}
inline uint8_t *dict_ctrl(const Dict *d) {
    return (d->index && d->index != d->inline_index && d->icap >= 16)
               ? reinterpret_cast<uint8_t *>(d->index + d->icap)
               : nullptr;
}
inline uint8_t dict_h2(uint32_t h) { return (uint8_t)((h >> 25) & 0x7Fu); }
inline void dict_ctrl_set(uint8_t *ctrl, uint32_t icap, uint32_t j, uint8_t tag) {
    if (!ctrl)
        return;
    ctrl[j] = tag;
    if (j < 16)
        ctrl[icap + j] = tag;
}
// version：内容版本（set/del ++），内联缓存失效依据
struct Tuple {
    GCObject h;
    uint32_t len;
    uint32_t hash;
    uint8_t hash_ok;
    Value items[];
};
struct Range {
    GCObject h;
    int64_t start, stop, step;
};
// slice：三槽位为脚本 Value 原样存（CPython 3.12+ 构造不收窄：None=缺省，其余任意值——
// 下标/indices 使用期才按 int 解包；GC trav 挂三槽）。
struct Slice {
    GCObject h;
    Value start, stop, step;
};
struct Upvalue {
    GCObject h;
    Value *slot;
    Value closed;
    Upvalue *next_open;
};
struct UpvalDesc {
    Str *name;
    uint8_t instack;
    uint8_t idx;
};
// hend：handler 区间终点（RERAISE 后合并点）。
struct TryBlock {
    uint32_t start, end, handler;
    uint8_t depth;
    uint32_t hend;
};
// 局部变量调试信息（.plc v18）：name 为 Proto::varnames 下标；[start,end) 是指令区间。
// 同一名字可有多条（内联推导式遮蔽外层同名局部），取覆盖当前偏移的最后一条。
struct ProtoLocalVar {
    uint16_t name;
    uint8_t reg;
    uint32_t start, end;
};

// 内联缓存槽（按指令 PC 侧表索引；紧凑 40B/槽）。
// 现行 kind：1/2 GETFIELD 方法/值、3 GETGLOBAL(builtins 值)、4 GETFIELD 槽、5 GETGLOBAL 槽、
// 6/7 SELF|GETFIELD shape 槽/方法、8 CALL 被调者、9 SETGLOBAL 写槽、
// 10/11 GETTABLE/SETTABLE dict[str] 槽、12/13 描述符 get/set 直调、
// 14 大 env 的 GETGLOBAL 值缓存（原 kind3 aux=1；aux 位改为独立 kind）。
// 紧凑布局：kind6/4/5/9/10/11 用 aux（与 val 共用 union，不持 GC 引用）；
// ver2 压缩为 32 位（实例 attrs 版本指纹用 ic_attr_ver 混合 attrs_version+attrs->gen）。
struct ICSlot {
    uintptr_t key1, key2;
    union {
        Value val;    // 1/2/3/7/14：GC 引用或哨兵；6：槽下标（兼容旧读法）
        uint32_t aux; // 4/5/6/9/10/11：entry/slot 下标（<=0xFFFF）
    };
    uint64_t ver1;
    uint32_t ver2;
    uint16_t addr; // == vm.ic_addr_epoch 或 0x8000|ic_young_epoch
    uint8_t valid; // == vm.ic_epoch：槽已填充（回绕时清 0）
    uint8_t kind;  // 1..14
};
static_assert(sizeof(ICSlot) == 40, "ICSlot 保持 40 字节（每槽省 8B）");

struct Proto {
    // ---- 热字段（解释器每指令/每调用读取）：压缩进前 2 条 64B cache line ----
    GCObject h;
    Instruction *code;
    uint32_t ncode;
    uint32_t nk;
    Value *k;
    ICSlot *ics;      // 紧凑 IC 侧表（懒建；只为 IC 指令分配槽，长度 ic_n）
    uint16_t *ic_map; // pc → 紧凑槽号（0xFFFF=无槽；懒建，与 ics 同生命周期）
    uint32_t ic_n;    // ics 槽数
    UpvalDesc *upvals;
    uint8_t nupvals;
    Str **param_names;
    uint8_t nparam_names;
    Str **kwonly_names;
    uint8_t nkwonly; // 仅关键字形参名（帧内位于 **kwargs 之后）
    TryBlock *tryb;
    uint16_t ntry;
    Proto **protos;
    uint16_t nprotos;
    uint8_t numparams;
    uint8_t ndefaults;
    uint8_t is_vararg;
    uint8_t has_kwargs;
    uint8_t maxstack;
    uint8_t nposonly; // param_names 开头的仅位置形参数（`/` 之前，PEP 570；.plc v12+ 尾段）。占原
                      // maxstack后填充字节里的一个（proto 按 memset 0 建，缺省 0）
    uint32_t flags;
    // ---- 冷字段（调试/元数据：traceback、诊断、序列化）----
    Str *name;
    Str *source;
    Str *module_name;
    uint32_t *lines;
    uint16_t *cols;      // 指令起始列（诊断；仅源码编译路径，.plc 加载恒 null）
    Str *doc;            // 函数文档串（.plc v8+ 追加段；null=无）
    Str *qualname;       // 限定名（.plc v8+；null=无，如模块 Proto）——GC trav 挂根
    uint32_t first_line; // def/class 语句行（.plc v8+；0=未知）
    Str *annot;
    // .plc v18+：局部变量调试信息。varnames 为唯一名表（去重、保持 locals 顺序），
    // localvars 的 name 是它的下标；strip 档两段计数为 0（f_locals 退化为仅形参）。
    Str **varnames;
    uint16_t nvarnames;
    ProtoLocalVar *localvars;
    uint16_t nlocalvars;
    void *mon_data; // 监控本地状态（runtime/monitoring.cpp；懒分配，Proto 释放时回收）
    void *arrays;   // .plc 反序列化合并数组块基址（null=codegen 逐段分配路径；单次 alloc/free）
    // 自适应特化计数/饱和侧表（懒建；1B/指令；运行时状态不进 .plc）
    uint8_t *quick_state;
    uint32_t quick_cap;
    // 轻量模板 JIT（运行时状态不进 .plc；懒编译单循环，Proto 释放时回收）
    void *jit_data;
    uint32_t jit_hot; // 回边热度计数；bit31=永久放弃编译
};
enum ProtoFlags : uint32_t { PF_GENERATOR = 1, PF_CLASSBODY = 2, PF_VARARGS = 4, PF_ASYNC = 8, PF_ASYNCGEN = 16 };
// attrs：函数属性字典=__dict__（惰性建；nullptr=从未挂过属性）
struct Function {
    GCObject h;
    Proto *p;
    Upvalue **upvals;
    uint8_t nupvals;
    List *defaults;
    List *kw_defaults;
    Dict *attrs;
    Dict *slots;
}; // kw_defaults：仅关键字形参默认值（VAL_NONE=必填）
using NativeFn = Value (*)(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw); // 索引式栈参数 + 关键字参数
// Blocking Native：仅在 Worker Thread 执行；只接收/返回立即数 Value（不得触碰 VM/GC 对象）
using BlockingNativeFn = int (*)(const Value *args, uint32_t nargs, Value *out);
// user：宿主绑定层桥接载荷；user_free 非空表示 user 归本对象所有（GC 回收时调用，loadlib 的 ExtFn 用）
enum NativeFastId : uint8_t {
    NAT_FAST_NONE = 0,
    NAT_FAST_LEN,
    NAT_FAST_ISINSTANCE,
    NAT_FAST_ABS,
    NAT_FAST_ORD,
    NAT_FAST_ID,
    NAT_FAST_STR_STARTSWITH,
    NAT_FAST_STR_STRIP,
    NAT_FAST_STR_ENCODE,
    NAT_FAST_BYTES_DECODE,
    NAT_FAST_DICT_GET,
    NAT_FAST_DICT_SETDEFAULT,
    NAT_FAST_DICT_POP,
    NAT_FAST_LIST_APPEND,
    NAT_FAST_SET_ADD,
    NAT_FAST_SET_DISCARD,
    NAT_FAST_STR_ZFILL,
    NAT_FAST_STR_CENTER,
    NAT_FAST_FORMAT,
    NAT_FAST_DELITEM,
    NAT_FAST_DICT_KEYS,
    NAT_FAST_DICT_VALUES,
    NAT_FAST_DICT_ITEMS,
    NAT_FAST_DEQUE_APPEND,
    NAT_FAST_DEQUE_POPLEFT,
};
struct Native {
    GCObject h;
    Str *name;
    NativeFn fn;
    void *user;
    void (*user_free)(void *);
    Value owner;
    uint32_t flags;       // NativeFlags
    uint8_t mode;         // NativeMode（SYNC/COOPERATIVE/BLOCKING）
    uint8_t fast_id;      // NativeFastId（热路径内建零帧分派）
    BlockingNativeFn block_fn; // NATIVE_BLOCKING 专用 Worker 函数
};
struct Bound {
    GCObject h;
    Value self;
    Value func;
};
enum WrapKind : uint8_t { W_PROPERTY, W_CLASSMETHOD, W_STATICMETHOD };
// property/classmethod/staticmethod 包装（真类型化轮扩槽）：property a=fget b=fset c=fdel d=doc；
// class/static a=fn（c/d 恒 None——构造点必须逐一写全，gc_alloc 不清零）
struct Wrapper {
    GCObject h;
    uint8_t kind;
    Value a, b, c, d;
};
// per-Type 属性查找缓存槽（直接映射，name 指针 + epoch 双校验）：
// name==nullptr=空槽；value==VAL_UNDEF 为负缓存（MRO 全未命中，免逐类 dict_get_str）。
// 失效：任何类字典写/删都会 ++vm.type_dict_epoch（type_setattr_default/type_delattr_default/
// __annotations__ 缓存点）——全局代际一到，所有槽自然作废，无需逐 Type 清理。
// 缓存值是 GC 引用：gc_trav_type 挂根；旧代际的残留值只会延迟一次回收，不会造成 UAF。
struct TypeAttrCacheEntry {
    Str *name;
    Value value;
    Type *owner;
    uint32_t epoch;
};
constexpr int TYPE_ATTR_CACHE_SLOTS = 16;
// per-Type 描述符目标缓存（按 name 直接映射）：ORM 热路径经 IC 命中后直取
// descr/get_fn（写路径另有 set_fn/del_fn），避免重复 MRO 查找。失效同 attr_cache：
// vm.type_dict_epoch 一变全部作废；GC 只遍历当前代际的 Value（陈旧项可能是搬迁前地址，
// 遍历会 UAF）。Type 非移动，条目本身不搬迁。
struct DescrCacheEntry {
    Str *name;      // 空槽 nullptr
    Value descr;    // 描述符对象（T_INSTANCE）
    Value get_fn;   // __get__ 目标（VAL_UNDEF=无）
    Value set_fn;   // __set__ 目标（VAL_UNDEF=无）
    Value del_fn;   // __delete__ 目标（VAL_UNDEF=无）
    uint32_t epoch; // 填表时的 vm.type_dict_epoch
    uint32_t kind;  // TF_HAS_GET/SET/DELETE 位（0=空槽）
};
constexpr int TYPE_DESCR_CACHE_SLOTS = 32; // 32 槽直接映射（原 8 槽在 ORM 多属性低 3 位碰撞时退化）
// meta：元类（vm_create 收尾统一置 type，脚本类建类时按基类推导；nullptr 只出现在 vm_create建立 type 对象之前的窗口）。
struct Type {
    GCObject h;
    Str *name;
    Dict *dict;
    Type **mro;
    Type *meta;
    Type **bases;
    Str *qualname;
    uint16_t nmro;
    uint8_t prim_kind;
    uint8_t payload_kind;
    uint32_t tp_flags;
    uint32_t vm_flags;
    uint32_t nbases;
    uint32_t mro_stamp;
    uint32_t mro_epoch;
    uint32_t hook_epoch;
    uint32_t del_epoch;   // TF_HAS_DEL 专用代际（GC 预扫零分配刷新）
    uint32_t descr_epoch; // TF_HAS_GET/SET/DELETE/SET_NAME 专用代际（属性协议惰性刷新）
    List *subclasses_wrefs;
    TypeAttrCacheEntry attr_cache[TYPE_ATTR_CACHE_SLOTS];
    DescrCacheEntry descr_cache[TYPE_DESCR_CACHE_SLOTS];
    Shape *shape_root; // 空布局根 shape（惰性建；属性名→槽位布局的转移起点）
    uint16_t shape_mat_count; // 实例物化计数：达到阈值才升级 TF_MODEL_LIKE
    // 高频魔术方法直达缓存（免 attr_cache 哈希碰撞；随 vm.type_dict_epoch 整体失效，gc_trav_type 追踪）
    uint32_t dunder_epoch;
    uint16_t dunder_mask;
    Value d_init;
    Value d_next;
    Value d_iter;
    Value d_len;
    Value d_add;
    Value d_eq;
    Value d_lt;
    Value d_str;
    Value d_repr;
    Value d_contains;
};
// 构造点手清（gc_alloc 目前不保证清零；item 3 落地后仍是幂等保险）
inline void type_attr_cache_init(Type *t) {
    for (int i = 0; i < TYPE_ATTR_CACHE_SLOTS; i++) {
        t->attr_cache[i].name = nullptr;
        t->attr_cache[i].value = VAL_UNDEF;
        t->attr_cache[i].owner = nullptr;
        t->attr_cache[i].epoch = 0;
    }
    t->shape_root = nullptr;
    t->shape_mat_count = 0;
    t->del_epoch = 0;
    t->descr_epoch = 0;
    t->dunder_epoch = 0;
    t->dunder_mask = 0;
    t->d_init = VAL_UNDEF;
    t->d_next = VAL_UNDEF;
    t->d_iter = VAL_UNDEF;
    t->d_len = VAL_UNDEF;
    t->d_add = VAL_UNDEF;
    t->d_eq = VAL_UNDEF;
    t->d_lt = VAL_UNDEF;
    t->d_str = VAL_UNDEF;
    t->d_repr = VAL_UNDEF;
    t->d_contains = VAL_UNDEF;
    for (int i = 0; i < TYPE_DESCR_CACHE_SLOTS; i++) {
        t->descr_cache[i].name = nullptr;
        t->descr_cache[i].descr = VAL_UNDEF;
        t->descr_cache[i].get_fn = VAL_UNDEF;
        t->descr_cache[i].set_fn = VAL_UNDEF;
        t->descr_cache[i].del_fn = VAL_UNDEF;
        t->descr_cache[i].epoch = 0;
        t->descr_cache[i].kind = 0;
    }
}
// CPython Py_TPFLAGS 位值（Include/object.h 3.15.2 逐条对抄；仅取有观察面/判定面的）
enum PyTypeFlagsC : uint32_t {
    TFC_BASETYPE = 1UL << 10, // 可被子类化（n_create_class 建类判定；缺位 → "type 'X' is not an acceptable base type"）
    TFC_IMMUTABLETYPE = 1UL << 8, // 类型对象不可写删属性（type_setattr/delattr_default 拦截）
    TFC_HEAPTYPE = 1UL << 9,      // 动态建类
};
// 引擎内部位（不进 __flags__；与 CPython 位域分离，避免位值冲突）
enum VMTypeFlags : uint32_t {
    TF_HAS_NEW = 1,        // MRO 里有 object 之外的 __new__：实例化先调 __new__（建类时算）
    TF_CUSTOM_SETATTR = 2, // MRO 里有 object 之外的 __setattr__（按 hook_epoch 缓存）
    TF_CUSTOM_DELATTR = 4, // MRO 里有 object 之外的 __delattr__（按 hook_epoch 缓存）
    TF_HAS_DEL = 8,        // MRO 里有 object 之外的 __del__（GC 终结候选快判；按 hook_epoch 缓存）
    // 描述符能力（值对象类型侧：该类型的实例可否作为描述符）：按 descr_epoch 随类字典变更惰性重算。
    TF_HAS_GET = 1u << 4,      // MRO 里有 __get__
    TF_HAS_SET = 1u << 5,      // MRO 里有 __set__（数据描述符）
    TF_HAS_DELETE = 1u << 6,   // MRO 里有 __delete__（数据描述符）
    TF_HAS_SET_NAME = 1u << 7, // MRO 里有 __set_name__
    // 声明式模型类（§5.2）：实例直接字典模式（不建 shape）。建类判定：基类带位、本类字典有
    // 数据描述符值、或定义了 __getattr__；运行期 __dict__ 物化也会升级该位（只影响后续实例）。
    TF_MODEL_LIKE = 1u << 8,
    // 实例级 __getattribute__ 覆写：置位后属性读走用户钩子（IC 不缓存；按 hook_epoch 刷新）。
    TF_CUSTOM_GETATTRIBUTE = 1u << 9,
};
// 实例扩展块：内建载荷 / 宿主绑定字段。普通脚本实例不分配（惰性建，指针在 Instance::ext）。
// 独立于对象本体分配（非 GC 对象）；payload/host_type 由 gc_trav_instance
// 挂根，实例回收时 inst_free_ext 释放。
// 延迟 traceback 帧记录：unwind_find 只记 (Proto*, fault)，读取 __traceback__/顶层打印时才格式化。
// handler=1 表示捕获点帧（只出帧行、不回显源码行/caret；与原 unwind_find 助记一致）。
struct TbFrame {
    Proto *proto;
    uint32_t fault;
    uint8_t handler;
};
struct InstanceExt {
    Value payload;
    void *host;
    void (*host_free)(void *);
    Type *host_type;
    TbFrame *tb_frames;
    uint32_t tb_n;
    uint8_t tb_lazy;
    Value tb_prefix; // 重抛前已物化的 __traceback__ 文本（惰性帧追加在其后）
    TbFrame tb_inline[4]; // 常见单帧/短 traceback 内联存储（tb_frames==tb_inline 时免块分配/免释放）
};
// slot_cap bit31 = 带 InstanceExt（低 31 位为 slot 容量）。
constexpr uint32_t INST_EXT_BIT = 0x80000000u;
struct Instance {
    GCObject h;
    Type *type;
    // ---- 对象布局 shape（item 2）----
    // 快速模式：attrs==nullptr、shape!=nullptr、值在 slots[0..shape->nslots)；
    // 字典模式：attrs!=nullptr、shape==nullptr（物化后单向不回退）。
    Dict *attrs;
    Shape *shape;
    uint32_t attrs_version;
    uint32_t slot_cap;     // 低31位容量；bit31=INST_EXT_BIT
    InstanceExt *ext;      // 重实例字段（payload/host/host_type），无则 nullptr
    Value *slots;          // 指向 inline_slots 时为内联（复制时自相对重定位）；容量见 inst_inline_cap
    Value inline_slots[4]; // 声明的最小内联尾区；实际尾区延伸到对象分配末尾
};
inline uint32_t inst_cap(const Instance *in) { return in->slot_cap & ~INST_EXT_BIT; }
inline void inst_set_cap(Instance *in, uint32_t cap) {
    in->slot_cap = (in->slot_cap & INST_EXT_BIT) | (cap & ~INST_EXT_BIT);
}
// 内联槽数由对象实际分配大小推出（默认构造的 Instance 88 B → 96 B → 5 槽）
inline uint32_t inst_inline_cap(const Instance *in) {
    return (uint32_t)((in->h.size - offsetof(Instance, inline_slots)) / sizeof(Value));
}
inline bool inst_has_ext(const Instance *in) { return (in->slot_cap & INST_EXT_BIT) != 0; }
inline InstanceExt *inst_ext(const Instance *in) { return inst_has_ext(in) ? in->ext : nullptr; }
inline Value inst_payload(const Instance *in) {
    InstanceExt *e = inst_ext(in);
    return e ? e->payload : VAL_UNDEF;
}
inline void *inst_host(const Instance *in) {
    InstanceExt *e = inst_ext(in);
    return e ? e->host : nullptr;
}
inline Type *inst_host_type(const Instance *in) {
    InstanceExt *e = inst_ext(in);
    return e ? e->host_type : nullptr;
}
inline bool inst_slots_inline(const Instance *in) { return in->slots == in->inline_slots; }
// ext 惰性建 / 写入（setter 内含写屏障。实现见 object.cpp）。
InstanceExt *inst_ensure_ext(VM &vm, Instance *in);
void inst_set_payload(VM &vm, Instance *in, Value v);
void inst_set_host_type(VM &vm, Instance *in, Type *t);
void inst_free_ext(VM &vm, Instance *in);
// 延迟 traceback：异常实例惰性帧列表的物化/丢弃/查询（实现见 vm.cpp/object.cpp）。
bool pyl_has_lazy_traceback(const Instance *in);
void pyl_discard_lazy_traceback(VM &vm, Instance *in);
void pyl_materialize_lazy_traceback(VM &vm, Value exc);
// 对象布局 shape（hidden class）：不可变、按 (parent,name) 结构共享、GC 对象。
// 实例 chain 从类根 shape 起，每次新增属性名产生一个子 shape（slot = 父 nslots）。
// shape 指针本身即布局版本：实例增删属性 ⇒ in->shape 变化 ⇒ PC 侧 IC 自然失效。
struct ShapeEdge {
    Str *key;
    Shape *child;
    ShapeEdge *next;
};
struct Shape {
    GCObject h;
    Shape *parent;    // 空布局根为 nullptr
    Str *key;         // 本 shape 引入的键（根为 nullptr）
    uint32_t slot;    // 键的槽下标
    uint32_t nslots;  // 布局槽数（链上键数）
    ShapeEdge *edges; // 子 shape 链（转移缓存；线性扫描，上限见 shape.cpp）
};
struct Module {
    GCObject h;
    Str *name;
    Dict *globals;
};
struct Iter {
    GCObject h;
    Value src;
    int64_t pos;
    uint64_t gen;
};
struct NatIter {
    GCObject h;
    uint8_t kind;   // 1=map 2=filter 3=zip 4=callable 5=enumerate 6=reversed；8+ = _itertools 内核
    uint8_t strict; // zip strict / 各内核的相位标志
    Value fn;       // map 变换 / filter 谓词（VAL_NONE=真值过滤）/ callable / count 当前值 / accumulate 函数
    Value sentinel; // callable 形的停止值（== 比较）/ count 步长
    int64_t aux;
    int64_t aux2;
    int64_t aux3;
    int64_t aux4;
    Value extra;    // 各内核的额外脚本值（accumulate total / chain 当前迭代器 / product 等）
    void *state;    // 各内核的 C++ 状态（malloc；GC 回收时 free，不含 GC 引用）
    int32_t n; // 子迭代器/池个数
    Value its[];
};
inline Value *ni_its(NatIter *it) { return (Value *)((char *)it + sizeof(NatIter)); }
// super 代理：沿 obj 的 MRO 从 cls 之后查找。
struct Super {
    GCObject h;
    Type *cls;
    Value obj;
    Value bind;
};
// set / frozenset：条目复用 Dict 键空间（值恒 None）；frozen=1 → frozenset（可哈希、禁改）
struct Set {
    GCObject h;
    Dict *items;
    uint8_t frozen;
};
// 可变字节数组：data 由 alloc_fn 管理（gc_free_payload 释放；倍增同 list）。
inline constexpr uint32_t BYTEARRAY_INLINE_CAP = 32;
struct ByteArray {
    GCObject h;
    uint8_t *data;
    uint32_t size;
    uint32_t cap;
    uint32_t exports;
    uint8_t inline_data[BYTEARRAY_INLINE_CAP];
}; // 初始小缓冲内联随对象分配
// 内联容量同样由对象实际分配大小推出（默认构造 64 B → 36 字节）；按长度构造（pyl_new_bytearray）
// 在总大小 ≤ kByteArrayInlineMax 时把数据整个放进对象。
inline constexpr uint32_t kByteArrayInlineMax = 1024;
inline uint32_t bytearray_inline_cap(const ByteArray *b) {
    return b->h.size - (uint32_t)offsetof(ByteArray, inline_data);
}
// array.array：tc 为型码索引（'b'..'d' 十二型，'u' 弃用不实现——见 array_mod.cpp 表）
struct Array {
    GCObject h;
    uint8_t *data;
    uint32_t size;
    uint32_t cap;
    uint32_t exports;
    uint8_t tc;
};
struct LruSlot {
    Value key, val;
    int32_t prev, next;
};
struct LruCache {
    GCObject h;
    Value fn;
    int64_t maxsize;
    uint8_t typed;
    uint8_t busy;
    uint64_t hits, misses;
    Dict *map;
    LruSlot *slots;
    uint32_t cap, count;
    int32_t head, tail, free_head;
};
// functools.partial 原生可调用对象：fn + 已绑定位置参数元组 + 关键字字典（VAL_NONE=无）
struct Partial {
    GCObject h;
    Value fn;
    Value args;
    Value kw;
};
// collections.deque 原生环形缓冲：items 为 gc_block 分配的 2 的幂容量槽数组；maxlen<0 表示 None
struct Deque {
    GCObject h;
    Value *items;
    uint32_t cap;
    uint32_t head;
    uint32_t size;
    int64_t maxlen;
};
// collections.defaultdict 原生字典：底层 dict + default_factory（VAL_NONE 表示 None）
struct DefaultDict {
    GCObject h;
    Dict *d;
    Value default_factory;
};
// datetime.timedelta 原生值对象：总微秒（__int128，覆盖 ±999999999 天；非移动标量）
struct TimeDelta {
    GCObject h;
    __int128 us;
};
// datetime.datetime 原生值对象：墙钟字段内联 + tzinfo（None 或 tzinfo 实例）
struct DateTime {
    GCObject h;
    int32_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    uint8_t fold;
    uint32_t microsecond;
    Value tzinfo;
};
// io.StringIO/BytesIO 原生缓冲：码点/字节连续区 + 读写位置；底层内存由 io_native.cpp 管理。
struct StringIo {
    GCObject h;
    uint32_t *cp;
    uint32_t len, cap, pos;
    uint8_t closed;
    uint8_t ascii;
};
struct BytesIo {
    GCObject h;
    uint8_t *data;
    uint32_t len, cap, pos;
    uint8_t closed;
};
// 文件对象（open）：fp 归属本对象
struct File {
    GCObject h;
    FILE *fp;
    uint8_t writable;
    uint8_t closed;
    uint8_t binary;
    Str *enc;
    Str *errs;
    uint8_t std;
    Str *name;
    Str *mode_s;
    uint8_t rbuf_on;
    uint32_t rbuf_len;
    uint32_t rbuf_pos;
    char rbuf[8192];
};
// 正则（re 模块）：prog → C++ RegexProg（编译产物；GC 回收时 delete）pattern 为 Value
struct Regex {
    GCObject h;
    Value pattern;
    uint32_t flags;
    void *prog;
};
// 正则匹配结果：spans[2i..2i+1] = 组 i 的 [start,end)（组 0 = 整体）；subject 为 Value
struct ReMatch {
    GCObject h;
    Value subject;
    Regex *re;
    uint32_t ngrp;
    int32_t pos, endpos;
    int32_t spans[];
};
// dict 动态视图：kind 0=keys 1=values 2=items（随源字典变动）
struct DictView {
    GCObject h;
    Dict *d;
    uint8_t kind;
};
// 类 __dict__ 的只读视图（types.MappingProxyType 同型）：包一个 Dict*，读操作转发、写操作报TypeError。
struct MappingProxy {
    GCObject h;
    Dict *d;
};
// 内存视图（memoryview）
struct MemView {
    GCObject h;
    Value owner;
    const uint8_t *data;
    uint64_t hash;     // 缓存哈希（hash_ok=0 时无效）
    uint32_t len;      // 逻辑元素数 = Πshape
    uint32_t itemsize; // 每元素字节数（'B'=1）
    uint8_t ndim;      // 0..64
    uint8_t fmt;       // 格式码字符（'B'…'d'）
    uint8_t at_prefix; // format 串带 '@' 前缀（cast('@h') 保留，CPython 同）
    uint8_t readonly;  // 1=只读（基为 bytes 或 toreadonly 产物）；setitem 前置检查
    uint8_t released;
    uint8_t hash_ok;
    uint8_t contig; // 位 1=C 连续 2=F 连续 4=标量(ndim 0)——建/切片/cast 时算好，热路径位测
};
inline int64_t *mv_shape(MemView *m) { return (int64_t *)((char *)m + sizeof(MemView)); }
inline int64_t *mv_strides(MemView *m) { return (int64_t *)((char *)m + sizeof(MemView)) + m->ndim; }
// H-37：共享队列槽视图的派生视图沿 owner 链指向父视图；父视图 release 后整条链失效。
inline bool mv_is_released(MemView *m) {
    while (m) {
        if (m->released)
            return true;
        if (v_is_ptr(m->owner) && v_ptr(m->owner)->tt == T_MEMVIEW)
            m = (MemView *)v_ptr(m->owner);
        else
            return false;
    }
    return false;
}
// threads 模块：句柄式 GC 对象
struct Channel {
    GCObject h;
    int32_t cid;
};
struct ThreadH {
    GCObject h;
    int32_t tid;
};
// thread_shared：进程内共享区句柄（GC 对象；数据在 region malloc 内存，GC 只持引用计数）
enum : uint32_t {
    SHARED_KIND_BUFFER = 0,
    SHARED_KIND_ARRAY = 1,
    SHARED_KIND_QUEUE = 2,
    SHARED_KIND_MAP = 3,
    SHARED_KIND_MUTEX = 4,
    SHARED_KIND_RWLOCK = 5,
    SHARED_KIND_RECURSIVE_MUTEX = 6,
    SHARED_KIND_SPINLOCK = 7,
    SHARED_KIND_SEMAPHORE = 8,
    SHARED_KIND_EVENT_MANUAL = 9,
    SHARED_KIND_EVENT_AUTO = 10,
    SHARED_KIND_CONDITION = 11,
    SHARED_KIND_BARRIER = 12,
    SHARED_KIND_LATCH = 13,
    SHARED_KIND_COUNTER = 14
};
inline bool pyl_shared_kind_is_sync(uint32_t kind) {
    return kind >= SHARED_KIND_MUTEX && kind <= SHARED_KIND_COUNTER;
}
struct SharedObj {
    GCObject h;
    void *region;  // ThreadSharedRegion*（释放钩子递减引用计数）
    uint8_t *data; // 数据区基址（Buffer/Array 元素区；Queue=QueueCtrl 起点；region 定长，地址恒稳定）
    uint64_t off;  // data 相对 region 基址的字节偏移
    uint32_t len;  // Buffer=字节数；Array=元素数；Queue=容量
    uint32_t kind; // SHARED_KIND_*
    uint8_t tc;    // Array 型码字符（Buffer/Queue 恒 'B'）
    uint8_t flags; // 保留
    uint16_t pad;
};
// weakref：referent 为弱语义——不入 trav/不参与 barrier（不保活）
struct WeakRef {
    GCObject h;
    Value referent;
    Value callback;
};
// 二进制扩展库对象：句柄式——self 指向插件 malloc 的纯 C 状态。
// v5：type 为按 hooks 懒建的插件类型（type(obj)/isinstance 身份）；attrs 为宿主托管的
// 脚本属性字典（仅 hooks flags 置 PYL_OBJ_ALLOW_ATTRS 时可写，其余保持 v4 只读）。
struct PluginObj {
    GCObject h;
    const pyl_obj_hooks *hooks;
    void *self;
    Type *type;
    Dict *attrs;
};
// ABI v9 句柄槽：v 为当前对象地址（GC 搬迁时原地更新）；gen 防陈旧句柄；
// refs 为持久句柄所有权计数（临时槽恒 0）；next_free 串持久空闲链。
struct AbiHandle {
    Value v;
    uint32_t gen;
    uint32_t next_free;
    uint32_t refs;
};
// 插件类型缓存节点（malloc；per-VM 链，VM 生命周期内常驻；Type 本体随 GC 回收）
struct PluginTypeNode {
    const pyl_obj_hooks *hooks;
    Type *type;
    PluginTypeNode *next;
};
// decimal 值：immutable 值语义。
struct Decimal {
    GCObject h;
    void *d;
};
// decimal Context
struct DecCtx {
    GCObject h;
    int64_t prec, emax, emin;
    Dict *flags;
    Dict *traps;
    Value saved;
    uint8_t round;
    uint8_t clamp;
    uint8_t capitals;
};
// 基础类型种类（type(x) / 方法表 / isinstance）
enum PrimKind : uint8_t {
    PK_NONE = 0,
    PK_BOOL,
    PK_INT,
    PK_FLOAT,
    PK_STR,
    PK_LIST,
    PK_DICT,
    PK_TUPLE,
    PK_RANGE,
    PK_FUNCTION,
    PK_NATIVEFN,
    PK_BOUND,
    PK_GENERATOR,
    PK_TYPE,
    PK_MODULE,
    PK_ITER,
    PK_SET,
    PK_FILE,
    PK_REGEX,
    PK_REMATCH,
    PK_DICTVIEW,
    PK_BYTES,
    PK_BYTEARRAY,
    PK_CHANNEL,
    PK_THREAD,
    PK_PLUGIN,
    PK_DECIMAL,
    PK_DECCTX,
    PK_MAPPINGPROXY, // 类 __dict__ 只读视图（typing 轮 3d-2，尾部追加；方法表 methods.cpp）
    // 字典视图的三个类型 dict_keys / dict_values / dict_items（keys 沿用 PK_DICTVIEW；typing 轮 3d-3）
    PK_DICTVALUES,
    PK_DICTITEMS,
    PK_PROPERTY,
    PK_CLASSMETHOD,
    PK_STATICMETHOD, // property / classmethod / staticmethod 对象（T_WRAPPER）
    PK_SLICE,
    PK_SUPER,
    PK_WEAKREF,
    PK_METHOD,  // 脚本函数的绑定方法（T_BOUND 且 func 是 T_FUNCTION）
    PK_MEMVIEW, // memoryview（尾部追加；方法表 methods.cpp）
    PK_MAP,
    PK_FILTER,
    PK_ZIP,
    PK_CALLABLEITER,
    // 类型名 map/filter/zip/callable_iterator——CPython 同名；方法表空
    PK_ARRAY,
    PK_LRU,
    PK_FRAME,  // 帧对象（调试体系轮，尾部追加）
    PK_SHARED, // thread_shared.Block（thread_shared 轮，尾部追加；方法表 thread_shared.cpp）
    PK_PARTIAL,     // functools.partial 原生类型（尾部追加）
    PK_DEQUE,       // collections.deque 原生类型（尾部追加）
    PK_DEFAULTDICT, // collections.defaultdict 原生类型（尾部追加）
    PK_TIMEDELTA,   // datetime.timedelta 原生值类型（尾部追加）
    PK_DATETIME,    // datetime.datetime 原生值类型（尾部追加）
    PK_STRINGIO,    // io.StringIO 原生文本缓冲（尾部追加）
    PK_BYTESIO,     // io.BytesIO 原生字节缓冲（尾部追加）
    PK_MAX
};

// 内建异常类别 → prelude 类缓存索引
enum ExcKind : uint8_t {
    EXC_BASE = 0,
    EXC_EXCEPTION,
    EXC_TYPE,
    EXC_VALUE,
    EXC_NAME,
    EXC_ATTRIBUTE,
    EXC_KEY,
    EXC_INDEX,
    EXC_ZERODIV,
    EXC_OVERFLOW,
    EXC_ARITH,
    EXC_STOPITER,
    EXC_RUNTIME,
    EXC_ASSERT,
    EXC_IO,
    EXC_IMPORT,
    EXC_LOOKUP,
    EXC_UNICODE_ENC,
    EXC_UNICODE_DEC,
    EXC_MEMORY,
    EXC_NOT_IMPL, // NotImplementedError（memoryview：多维子视图/不支持格式——CPython 同款）
    EXC_BUFFER,   // BufferError（memoryview：bytearray 导出计数门禁）
    // OSError 细分子类：native 抛点按 errno映射选类（pyl_os_error）
    EXC_FILENOTFOUND,
    EXC_FILEEXISTS,
    EXC_PERMISSION,
    EXC_INTERRUPT,
    EXC_ISADIR,
    EXC_NOTADIR,
    EXC_CHILDPROCESS,
    EXC_PROCESSLOOKUP,
    EXC_BROKENPIPE,
    EXC_CONNRESET,
    EXC_CONNABORTED,
    EXC_CONNREFUSED,
    EXC_BLOCKINGIO,
    EXC_TIMEOUT,
    EXC_EOF,         // EOFError（input() 空读）
    EXC_SYSTEMEXIT,  // SystemExit（sys.exit/quit/exit 抛出；顶层转退出码）
    EXC_RECURSION,   // RecursionError（P0 调用/重入深度与 C 栈预算守卫）
    EXC_KEYBOARDINT, // KeyboardInterrupt（SIGINT 安全点/catch；勿与 OSError 族 InterruptedError 混用）
    EXC_KIND_COUNT
};

// ---- 协程与调用帧 ----
struct Frame {
    Value *func;           // 被调函数槽（base-1）
    Value *base;           // 帧寄存器基址
    Instruction *saved_pc; // 帧未运行时：下一条指令地址
    Frame *prev, *next;
    Proto *proto;
    uint32_t frame_top; // 本帧占用栈顶（func下标+1+maxstack）
    uint32_t entry_top; // 压帧前 stack_top（RETURN/unwind 收缩目标——native 调用区合法位于 caller frame_top 之上，不可按
                        // frame_top 收缩）
    uint32_t last_line; // 监控 LINE 事件：上一条已分发指令的行号（0=未分发）
    uint32_t mon_id;    // 调试帧唯一 id（低30位；bit30 = CI_INIT_RET（T_TYPE 原地 __init__ 帧：
                        //   RETURN 以 init_self 替换返回值）；bit31 = started 标志）
    Value init_self;    // CI_INIT_RET 帧的 self（独立根：脚本可改写/绑定 *args 覆盖 base[0]）
    uint32_t func_slot; // 新 Fiber 架构槽位视图（与 func/base 同步；供 FiberCore 层使用）
    uint32_t base_slot;
    uint32_t ret_slot;  // 2026-12-26 内联 continuation：RETURN 结果写回调用方槽（绝对下标）
    uint8_t flags;      // bit0 init-return, bit1 started（FiberCore 层标记）
    uint8_t ret_active; // 1 = RETURN 写回 ret_slot（不覆盖 *func）；普通帧恒 0
};
// T_TYPE 构造免嵌套 pylV_execute：原地压入的 __init__ 帧标记。mon_id 位域划分：
// [0,29] 帧 id、bit30 init 帧、bit31 started。调试 id 分配处必须保留 bit30。
constexpr uint32_t CI_INIT_RET_BIT = 0x40000000u;
constexpr uint8_t CI_FLAG_FORITER_NEXT = 0x04u;
inline bool ci_foriter_next(const Frame *c) { return (c->flags & CI_FLAG_FORITER_NEXT) != 0; }
inline void ci_set_foriter_next(Frame *c) { c->flags |= CI_FLAG_FORITER_NEXT; }
inline bool ci_started(const Frame *c) { return (c->mon_id & 0x80000000u) != 0; }
inline void ci_set_started(Frame *c, bool s) {
    if (s)
        c->mon_id |= 0x80000000u;
    else
        c->mon_id &= 0x7FFFFFFFu;
}
inline uint32_t ci_mon_id(const Frame *c) { return c->mon_id & 0x3FFFFFFFu; }
inline bool ci_init_ret(const Frame *c) { return (c->mon_id & CI_INIT_RET_BIT) != 0; }
inline void ci_set_init_ret(Frame *c) { c->mon_id |= CI_INIT_RET_BIT; }
constexpr uint32_t FRAME_PAGE_CAP = 24;
struct FramePage {
    FramePage *prev;
    uint32_t used;
    Frame frames[FRAME_PAGE_CAP];
};
// 每 Fiber 独立帧栈（真正替换 Frame free-list）：base 内联于协程对象，溢出帧按稳定分页分配，
// 已分配 Frame 地址永不搬迁（entry_ci/monitor 缓存/GC 链可直接持有指针）。
struct FrameStack {
    Frame base;
    FramePage *top = nullptr;
    FramePage *spare = nullptr; // 保留一个空闲页避免浅帧反复分配（OOM 窗口预热依赖）
    Frame *cur = nullptr;
    uint32_t top_count = 0; // 活跃帧数（不含 base 哨兵）
};
inline Frame *frame_stack_base(FrameStack &fs) { return &fs.base; }
inline const Frame *frame_stack_base(const FrameStack &fs) { return &fs.base; }
inline void frame_stack_init(FrameStack &fs) {
    fs.base = Frame{};
    fs.top = nullptr;
    fs.spare = nullptr;
    fs.cur = &fs.base;
    fs.top_count = 0;
}
Frame *frame_stack_push(VM &vm, FrameStack &fs);
void frame_stack_pop(VM &vm, FrameStack &fs, Frame *f);
void frame_stack_free_pages(VM &vm, FrameStack &fs);

struct ValueStack {
    Value *slots = nullptr;
    uint32_t size = 0;
    uint32_t top = 0;
    uint32_t dead_wm = 0;
    uint8_t os_reserved = 0;
};

// ---- Fiber 执行核心统一布局（Coroutine 并入 FiberCore；ValueStack/FrameStack 已接管）----
enum FiberStatus : uint8_t {
    FB_NEW = 0,
    FB_READY,
    FB_RUNNING,
    FB_SUSPENDED,
    FB_WAITING,
    FB_CLOSING,
    FB_COMPLETED,
    FB_FAILED,
    FB_CANCELLED,
    FB_DEAD
};
using CoStatus = FiberStatus;
inline constexpr FiberStatus CO_NEW = FB_NEW;
inline constexpr FiberStatus CO_SUSPENDED = FB_SUSPENDED;
inline constexpr FiberStatus CO_RUNNING = FB_RUNNING;
inline constexpr FiberStatus CO_NORMAL = FB_WAITING;
inline constexpr FiberStatus CO_DEAD = FB_DEAD;

enum FiberKind : uint8_t {
    FK_MAIN = 0,
    FK_GENERATOR,
    FK_ASYNCGEN,
    FK_FIBER,
    FK_GREEN
};

struct FiberScheduling {
    uint8_t priority = 0;
    uint32_t quantum = 1000;
    uint32_t quantum_left = 1000;
    uint64_t ready_since = 0;
    uint64_t run_count = 0;
    uint64_t preempt_count = 0;
};

struct FiberExecState {
    uint32_t native_depth = 0;
    uint32_t call_depth = 0;
    uint32_t reentry_depth = 0;
    uint32_t no_switch_depth = 0;
    uint32_t cmp_depth = 0;
    uint32_t weak_drain_depth = 0;
    uint32_t ext_args_base = 0;
    int32_t ext_nargs = 0;
    Dict *ext_kw = nullptr;
    PluginObj *ext_self = nullptr;
    uint16_t exec_depth = 0;
    uintptr_t c_stack_low = 0;
    uintptr_t c_stack_high = 0;
    uint8_t closing = 0;
    uint8_t exception_unwinding = 0;
    uint8_t gc_critical = 0;
    uint8_t may_young = 0;
    uint8_t no_gc_depth = 0;
    uint64_t config_version_seen = 0;
    uint32_t pending_flags = 0;
    uint32_t interrupt_flags = 0;
};

struct FiberCore {
    GCObject h;
    ValueStack vs; // 独立 ValueStack（新 Fiber 核心接管）
    // 精确根：native/host 的显式根槽。roots[0, roots_n) 是当前存活 RootScope 的根；
    // Handle 是槽下标（不随扩容失效）。GC 只扫描这段与 stack[0, stack_top)。
    Value *roots;
    uint32_t roots_n, roots_cap;
    AddrRootNode *addr_roots;
    uint32_t addr_root_n;
    FrameStack fs; // 独立 FrameStack（base + 稳定分页溢出帧）
    Frame *ci;
    uint32_t active_frames; // 缓存 ci 链活跃帧数（push/pop 维护；M6）
    Instruction *pc;        // 挂起时恢复点
    FiberStatus status;
    Value yield_value; // resume 的返回值 / 错误值
    Value resume_arg;  // 传入的 send 值（RESUMEVAL 读取）
    Value pending_exc; // throw/close 注入：恢复点抛出
    Value saved_last_exc; // 跨协程/Fiber 切换保存的 vm.last_exc
    uint8_t err_flag;  // 1: yield_value 是异常
    FiberCore *prev;   // 恢复者
    // 生成器懒启动
    Value gen_func;
    List *gen_args;
    // P1-4：挂起协程栈是否需要重扫（minor 期）。仅对 SUSPENDED/CO_NEW 生效：
    // resume 置 1，minor 栈扫描后按扫描结果清零；gen_*/roots 等小字段每轮照扫，不作判据。
    uint8_t may_young;
    uint8_t asyncgen;      // 1 = async generator（PF_ASYNCGEN）：协程对象提供 __aiter__/__anext__/asend/athrow/aclose
    uint8_t stackless;     // 1 = 普通生成器/async 协程：无 FiberContext C 栈开关，pyl_resume 直接在调用方栈驱动
    uint8_t finalizer_registered = 0; // 1 = 已登记到 old_finalizable，避免每次 yield 重复登记
    uint8_t inline_foriter = 0;       // 1 = 由 pylV_execute FORITER/FORLOOP 内联驱动，OP_YIELD/RETURN 直接切回 caller
    uint16_t gen_nargs = 0;           // 内联存于 vs.slots[1..gen_nargs] 的初始位置实参数（免分配 gen_args List）
    uint16_t saved_call_depth = 0;
    uint16_t saved_reentry_depth = 0;
    uint16_t saved_exec_depth = 0;
    uint32_t inline_ret_slot = 0;     // inline_foriter=1 时写回 caller 的绝对槽位下标
    uint32_t co_roots_idx; // 在 vm.gc.co_roots 中的下标（O(1) 摘除；UINT32_MAX = 未登记）
    Upvalue *open_upvals;  // 本协程栈上的开放 upvalue 降序链（per-Coroutine）
    FiberContext *fiber_ctx = nullptr; // 平台 C 栈上下文（阶段3接入；lazy 创建）
    // 阶段11：GreenThread 协作式安全点抢占（仅 green_mode=1 的 Fiber 生效）
    uint8_t green_mode;
    uint8_t green_due;
    uint8_t green_priority = 0;       // P1：0 最高；同级 FIFO；不做 Aging
    uint8_t green_preempted = 0;      // 本次 resume 是否由安全点抢占导致挂起
    uint8_t green_expired = 0;        // 0=none 1=deadline 2=instruction budget
    uint8_t green_cancelled = 0;      // 取消请求（等待/安全点检查）
    uint8_t green_deadline_set = 0;
    uint32_t green_quantum;
    uint32_t green_ticks;
    uint32_t green_ticks_used = 0;    // 已消耗执行 tick（观测）
    uint32_t green_budget_left = 0;   // 剩余预算（0 且 green_budget_on=1 则已耗尽）
    uint8_t green_budget_on = 0;
    uint64_t green_deadline_ns = 0;   // steady-clock 绝对 deadline（0=不限制）
    uint64_t green_ready_since = 0;      // 进入 ready 队列时的调度 epoch（Aging 用）
    uint64_t green_run_count = 0;        // 累计被调度次数（观测）
    uint64_t green_preempt_count = 0;    // 累计被抢占次数（观测）
    uint32_t no_switch_depth; // NoSwitchGuard 嵌套深度（独立于 NoGCGuard）
    uint32_t held_lock_count;
    Dict *fiber_locals; // 每 Fiber 原生键值存储（fiber_local；GC 根）
    // GreenThread 原生调度状态（green_mode=1 时由 GC 扫描结果/唤醒字段）
    Value green_result;
    Value green_error;
    Value green_wake;
    Value green_context;      // contextvars.Context 绑定（跨 GreenThread 恢复切换）
    List *fiber_cleanup;      // Cleanup Registry：Fiber 结束/关闭时逆序执行的回调列表
    uint8_t green_state;      // 0=running/ready 1=completed 2=failed 3=waiting
    uint8_t green_wake_kind;  // 0=value 1=error
    uint64_t fiber_id;
    uint32_t fiber_generation;
    uint64_t owner_token; // thread_shared 同步原语执行上下文 owner token（创建时分配；不复用）
    uint64_t green_wait_token;
    uint32_t pending_event_flags;
    FiberMailbox *event_mailbox;
    uint8_t fiber_counted; // 纳入 vm.fiber_live_count（max_fibers）；DEAD/回收时释放
    // ---- FiberCore 统一布局扩展字段（原独立 FiberCore 并入）----
    FiberKind kind;
    FiberCore *caller;
    FiberCore *sched_next;
    Value entry;
    Value args;
    Value kw;
    Value result;
    uint8_t closing;
    FiberExecState ex;
    FiberScheduling sched;
    FiberThreadState thread_state;
    void (*host_entry)(FiberCore *);
    void *host_entry_arg;
};
using Coroutine = FiberCore;

struct FiberLimits {
    uint32_t max_fibers = 10000;
    uint32_t max_ready = 5000;
    uint32_t max_mailbox = 0;       // 0 = 默认 256
    uint32_t max_pending_events = 0; // 0 = 不限制外部队列
    uint32_t max_value_stack = 0;   // 0 = 不限制（仍受 PYL_MAX_STACK）
    uint32_t max_frame_stack = 0;   // 0 = 不限制（仍受 PYL_MAX_FRAME_DEPTH）
    uint32_t max_c_stack = 0;       // 0 = 默认平台栈大小
    uint32_t max_group_concurrency = 0;
    uint32_t max_native_queue = 0;  // 0 = Worker 默认队列容量
};

enum VMShutdownState : uint8_t {
    VMS_RUNNING = 0,
    VMS_STOPPING,
    VMS_CANCELLING,
    VMS_DRAINING,
    VMS_DESTROYING,
    VMS_STOPPED
};

// ---- 调试体系：监控事件 / 帧对象 ----
constexpr int MON_TOOL_COUNT = 6;
constexpr int MON_EV_COUNT = 19;
// 事件下标与 CPython 3.15 Include/cpython/monitoring.h 一致（位值 = 1<<idx）：
// 0..10 是插桩局部事件；11..15 异常族；16/17 C 事件；18 BRANCH 是“同时开启 LEFT/RIGHT”的伪事件
enum MonEvent : uint8_t {
    MEV_PY_START = 0,
    MEV_PY_RESUME,
    MEV_PY_RETURN,
    MEV_PY_YIELD,
    MEV_CALL,
    MEV_LINE,
    MEV_INSTRUCTION,
    MEV_JUMP,
    MEV_BRANCH_LEFT,
    MEV_BRANCH_RIGHT,
    MEV_STOP_ITERATION,
    MEV_RAISE,
    MEV_EXCEPTION_HANDLED,
    MEV_PY_UNWIND,
    MEV_PY_THROW,
    MEV_RERAISE,
    MEV_C_RETURN,
    MEV_C_RAISE,
    MEV_BRANCH,
    MEV_COUNT
};
inline uint32_t mon_bit(MonEvent e) { return 1u << (uint8_t)e; }

// 帧对象：镜像一个 Frame 的可观察面。帧弹出后 dead=1（ci/co/proto 置空，只保留快照），
// 除 f_lineno/f_lasti 外访问报错——用户持有的旧 Frame 不得解引用已归还的 Frame。
struct FrameObj {
    GCObject h;
    Value func, code, globals, trace; // trace=VAL_NONE 表示无跟踪函数
    Frame *ci;
    uintptr_t co;
    Proto *proto; // co 为裸地址（非拥有：不保活协程；协程回收时移除帧缓存）
    uint32_t lasti, lineno;
    uint8_t dead, trace_lines, trace_opcodes;
};

// sys.monitoring 状态（懒建 vm.mon）。全部 Value 由 GC traverse 挂根。
struct MonitorState {
    GCObject h;
    uint32_t events[MON_TOOL_COUNT];         // 全局事件掩码
    Value cbs[MON_TOOL_COUNT][MON_EV_COUNT]; // 回调（VAL_NONE=无）
    Value names[MON_TOOL_COUNT];             // tool 名（VAL_NONE=未用）
    Value missing, disable;                  // MISSING / DISABLE 单例
    Dict *frame_cache;                       // int(Frame*) -> FrameObj
    Dict *code_cache;                        // int(Proto*) -> code 实例
    Value trace_cb, profile_cb;              // sys.settrace/setprofile
    uint32_t in_cb_mask;                     // 回调重入屏蔽（按 tool 位）
    uint32_t active;                         // 0=无任何事件（热路径快判）
    uint8_t profile_c_active;                // C_RETURN/C_RAISE 活跃：native 调用须包裹
};

// Proto 侧监控本地状态（懒分配；未启用监控的 Proto 零额外开销）
struct ProtoMon {
    uint32_t local[MON_TOOL_COUNT];    // set_local_events 掩码
    uint32_t dis_code[MON_TOOL_COUNT]; // DISABLE：整 code 禁用的事件位
    uint32_t ncode;
    uint8_t *dis; // DISABLE 位图：tool/ev/offset 位（懒分配）
};

// ---- GC：三色 + 分代；marked 位唯一权威布局在 src/mm/value.h（OBJ_*） ----
// 引擎沿用的 GC_* 名字是 OBJ_* 的别名。位义：
//   0-1 color（WHITE0/WHITE1/GRAY/BLACK）  2-3 age  4 OLD  5 INTERNED
//   6 FINALIZABLE  7 FINALIZED  8 REMEMBERED  9 HASH_OK  10 ASCII
//   11 FORWARDED  12 STR_SIDE（str 侧表，持久）  13 PINNED  14-15 EPOCH
constexpr uint16_t GC_COLOR_MASK = mm::OBJ_COLOR_MASK;
constexpr uint16_t GC_WHITE0 = mm::OBJ_WHITE0;
constexpr uint16_t GC_WHITE1 = mm::OBJ_WHITE1;
constexpr uint16_t GC_GRAY = mm::OBJ_GRAY;
constexpr uint16_t GC_BLACK = mm::OBJ_BLACK;
constexpr uint16_t GC_AGE_MASK = mm::OBJ_AGE_MASK;
constexpr uint16_t AGE_NEW = mm::OBJ_AGE_NEW;
constexpr uint16_t AGE_SURVIVAL = mm::OBJ_AGE_SURVIVAL;
constexpr uint16_t AGE_OLD = mm::OBJ_AGE_OLD;
constexpr uint16_t AGE_TOUCHED = mm::OBJ_AGE_TOUCHED;
constexpr uint16_t GC_INTERNED = mm::OBJ_INTERNED;
constexpr uint16_t GC_FINALIZABLE = mm::OBJ_FINALIZABLE;
constexpr uint16_t GC_FINALIZED = mm::OBJ_FINALIZED;
constexpr uint16_t GC_REMEMBERED = mm::OBJ_REMEMBERED;
constexpr uint16_t GC_HASH_OK = mm::OBJ_HASH_OK;
constexpr uint16_t GC_ASCII = mm::OBJ_ASCII;
constexpr uint16_t GC_STR_SIDE = mm::OBJ_STR_SIDE;
constexpr uint16_t GC_PINNED = mm::OBJ_PINNED;
constexpr uint16_t GC_EPOCH_SHIFT = mm::OBJ_EPOCH_SHIFT;
constexpr uint16_t GC_EPOCH_MASK = mm::OBJ_EPOCH_MASK;
constexpr uint16_t GC_OLD = mm::OBJ_OLD;
// 8 字节块快扫（<16 B 内联标量；>=16 B 走 SIMD 向量检测）：任一字节高位即非 ASCII。
inline bool str_bytes_are_ascii(const char *p, uint32_t n) {
    if (n >= 16)
        return ::pyl::simd::is_ascii(p, n);
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        if (w & 0x8080808080808080ull)
            return false;
    }
    for (; i < n; i++)
        if ((uint8_t)p[i] & 0x80)
            return false;
    return true;
}
inline bool gc_is_old(GCObject *o) { return (o->marked & GC_OLD) != 0; }

// ---- payload 原始块池（架构优化 §二.3）----
// size<=GC_POOL_MAX 的裸 payload 块（list/dict 条目数组、bytearray 数据、实例槽……）走
// mm::OldSpace 的原始块页：与老年代对象共用尺寸分箱（16 B 步长）、arena 与页表，不另设分配器。
// 页内的块地址恒稳（Frame/Upvalue/栈槽里的裸指针恒有效）；页空即进 OldSpace 的通用空页链，
// major 收尾随 arena 回收——峰值后内存回落到实际用量附近。块是否在池内按地址查页表判定。
// 更大的块直接走 alloc_fn。
inline constexpr uint32_t GC_POOL_MAX = mm::OldSpace::kRawMaxBytes; // 512
enum GCPhase : uint8_t { GCS_PAUSE = 0, GCS_PROPAGATE, GCS_ATOMIC, GCS_SWEEP };

// GC 配置：请求值 / 生效值。运行时安全判定优先，生效值可以落后于请求值。
enum GcResizeStatus : uint8_t { GCRS_IDLE = 0, GCRS_APPLIED, GCRS_REJECTED, GCRS_OOM };
enum GcResizeReason : uint8_t { GCRR_NONE = 0, GCRR_MANUAL, GCRR_GROW, GCRR_SHRINK, GCRR_OFF, GCRR_OOM };

struct GC {
    // ================= mm::Heap 内核与稳定身份 =================
    mm::Heap *heap; // mm::Heap 唯一收集器（vm_create 构造；GC 只做 facade）
    struct UidEnt {
        GCObject *o;
        uint64_t uid;
    };
    UidEnt *uids;
    uint32_t uids_cap;
    uint32_t uids_n;
    uint32_t uids_tomb;
    uint64_t next_uid; // 稳定身份号（id()/identity hash）：单调递增，跨搬迁不变
    // ================= 策略 / 统计（单一事实源：字节/次数/阶段直读 mm::Heap；facade 只留策略） =================
    size_t payload_bytes; // 容器外置块活字节估算
    size_t payload_peak;
    size_t payload_trigger; // payload 触发线
    size_t live_payload_last_major;
    size_t minor_threshold; // minor 触发线（Heap young_used 比较）
    size_t young_trigger;   // Immix 填充触发线
    size_t young_fast_limit; // 回边快路径上界 = min(minor_threshold, young_trigger)
    size_t backedge_young_limit; // 单字回边检查：yu >= 此值才可能到期（SIZE_MAX=无界）
    uint8_t eval_breaker; // 事件置位：其余到期条件（old/payload/major/finalizer/...）可能成立
    size_t young_target;    // 配置目标预算
    size_t live_bytes_last_major;
    size_t old_limit_bytes; // 0=自动（max(8MiB, 2*live_old)）
    uint32_t old_limit_hits;
    uint8_t old_limit_armed;
    uint32_t young_fill_pct;    // 默认 90
    uint32_t major_growth_pct;  // 默认 200
    uint32_t major_min_minors;  // 默认 16
    size_t major_min_bytes;     // 默认 1 MiB
    uint32_t stepmul_pct;       // 增量 major 步进预算倍率
    uint32_t minor_frac_pct;    // minor 触发线 = total_bytes * pct%（下限 256KiB）
    uint32_t minor_since_major; // 上次 major 之后的 minor 次数
    uint8_t major_catch_up;     // 本轮 major 由"总量超过存活 2 倍/软上限"触发：清扫按 >=300% 分配债追赶
    uint32_t co_scanned;        // 协程栈扫描次数（诊断）
    uint32_t co_skipped;        // 挂起且无幼年引用的协程跳扫次数（诊断）
    // young 配置面（mm::Heap 固定 Immix 容量，运行时只能限制增长上限；
    // requested/effective 分开暴露，auto 已退役但保留占位字段）
    uint8_t young_auto;    // 占位：自动调参已退役（写入后原样读回）
    uint8_t resize_status; // GcResizeStatus
    uint8_t resize_reason; // GcResizeReason
    uint32_t resize_count; // 手动配置生效次数
    // ================= 开关 / 错误 / 根 =================
    uint64_t freeze;         // >0：编译期/临界段禁 GC（64 位，嵌套计数不回绕）
    uint8_t user_pause;      // gc.disable 嵌套计数
    uint8_t stress;          // 每次安全点做完整回收（压测）
    uint8_t oom_pending;     // OOM 补救标记
    uint8_t oom;             // OOM 异常构造递归守卫
    uint8_t alloc_fail_hard; // PYLUA_ALLOC_FAIL_HARD 故障注入
    uint8_t pool_off;        // 关闭 payload size-class 池
    uint8_t move_check;      // APICHECK 陈旧指针检查开关
    uint8_t shape_off;       // 1 = 关闭实例 shape 快速模式（PYLUA_NO_SHAPE）
    long alloc_fail_nth;     // PYLUA_ALLOC_FAIL_NTH
    size_t oom_size;
    uint16_t exec_depth;       // pylV_execute 嵌套深度（>1 禁搬）
    uint16_t move_freeze;      // MoveFreeze：本轮 minor 只回收不搬迁
    uint32_t weak_drain_depth; // 弱引用回调 drain 嵌套深度（防重入打穿 C 栈）
    uint32_t major_poll_tick;  // 增量 major 无分配空转时的降频计数
    GCObject **memviews;       // 活跃非移动 T_MEMVIEW 列表（O(k) before_sweep）
    uint32_t memviews_n, memviews_cap;
    size_t major_trigger_bytes; // 预计算的 major 增长触发总字节（cur >= major_trigger_bytes）
    GCObject **co_roots;
    uint32_t co_roots_n;
    uint32_t co_roots_cap;
    Str *del_str;                      // "__del__" 预解析缓存（根扫描挂根）
};

// ---- VM ----
// 字符串构建器（先于 VM 声明；VM 持有 traceback 缓冲）P1-2
// 缓冲走 payload 块分配器（gc_block_*）：小块按 OldSpace 的尺寸类整块申请（首块取容得下需求且
// ≥64 B 的类、之后按 max(2 倍, 需求) 取整到类），cap 即块大小；>512 B 回落 alloc_fn。
// 不要绕过 need/free_buf 直接管理 p。
struct StrBuf {
    char *p;
    uint32_t len, cap;
    // 不抛错扩容：nofail=1 时 need 直接走 alloc_fn，失败只置 failed、put/putc1 丢弃写入——绝不 pyl_error。
    uint8_t nofail, failed;
    void init() {
        p = nullptr;
        len = cap = 0;
        nofail = failed = 0;
    }
    void need(VM &vm, uint32_t n);
    void put(VM &vm, const char *s, uint32_t n);
    void putc1(VM &vm, char c);
    void printfmt(VM &vm, const char *fmt, ...);
    Str *finish(VM &vm, bool intern = false);
    void free_buf(VM &vm);
};

struct ResumeFrame {
    ResumeFrame *prev;
    uint32_t native_depth;
    Coroutine *co;
    Coroutine *caller; // 恢复者上下文：死亡/异常出口读取
    // 精确根水位：恢复者协程的 roots_n，进入受保护调用前写入；落点恢复。
    uint32_t roots_n0;
};

// 内联 resume 边界：for/FORITER 与 CALL 边界的 send()/next()/await/throw/close 消费纯脚本生成器时
enum PyResumeKind : uint8_t {
    PY_RESUME_NONE = 0,
    PY_RESUME_SEND,
    PY_RESUME_NEXT,
    PY_RESUME_THROW,
    PY_RESUME_CLOSE,
};
NativeFn pyl_gen_send_fn();
NativeFn pyl_gen_close_fn();
NativeFn pyl_gen_throw_fn();
PyResumeKind pyl_resume_native_kind(NativeFn fn);
Value pyl_genexit_new(VM &vm);
bool pyl_exc_is_genexit(VM &vm, Value exc);

// 禁 GC 守卫：RAII 自身保存进入时的计数并在析构恢复（嵌套按栈序），VM 只保留活动深度计数。

enum Rid : uint8_t {
    RID_EQ,
    RID_NE,
    RID_LT,
    RID_LE,
    RID_GT,
    RID_GE,
    RID_HASH,
    RID_STR,
    RID_REPR,
    RID_ITER,
    RID_NEXT,
    RID_LEN,
    RID_BOOL,
    RID_CALL,
    RID_GETITEM,
    RID_SETITEM,
    RID_DELITEM,
    RID_CONTAINS,
    RID_INIT,
    RID_NEW,
    RID_GETATTR,
    RID_CLASS,
    RID_DICT,
    RID_ADD,
    RID_SUB,
    RID_MUL,
    RID_TRUEDIV,
    RID_FLOORDIV,
    RID_MOD,
    RID_POW,
    RID_BAND,
    RID_BOR,
    RID_BXOR,
    RID_LSHIFT,
    RID_RSHIFT,
    RID_RADD,
    RID_RSUB,
    RID_RMUL,
    RID_RTRUEDIV,
    RID_RFLOORDIV,
    RID_RMOD,
    RID_RPOW,
    RID_RAND,
    RID_ROR,
    RID_RXOR,
    RID_RLSHIFT,
    RID_RRSHIFT,
    RID_IADD,
    RID_ISUB,
    RID_IMUL,
    RID_ITRUEDIV,
    RID_IFLOORDIV,
    RID_IMOD,
    RID_IPOW,
    RID_IAND,
    RID_IOR,
    RID_IXOR,
    RID_ILSHIFT,
    RID_IRSHIFT,
    // 少量高频"非协议"名字（追加在尾部：既有编号不变）
    RID_FORMAT,
    RID_TRACEBACK,
    RID_NAME,
    RID_MODULE,
    RID_INDEX,
    RID_CS_MISS,
    RID_CONTEXT,
    RID_CAUSE,
    RID_SUPPRESS_CONTEXT,
    RID_ARGS,
    RID_COUNT
};

struct VM {
    // ================= 热区（解释器每指令/每调用/GC 快判读取）=================
    // 分配器
    mm::AllocFn alloc_fn;
    void *alloc_ud;
    // 调试热判标志（指令/调用/返回路径高频读取）
    uint8_t mon_active; // 任一 tool 有全局/局部事件（指令头快判）
    uint8_t mon_frames; // 帧缓存非空（弹帧失效快判）
    uint8_t mon_any;    // mon_active || mon_frames（调用/返回点合并快判）
    // IC 代际（每次 IC 命中校验）：与 mon 标志同线，避免被 64KiB 级数组挤到远处
    uint8_t ic_epoch;        // IC 填充代际（0=空；代际空间耗尽回绕时整体清空）
    uint16_t ic_addr_epoch;  // 老年代地址键代际（1..0x7FFF；major 清扫释放后递增）
    uint16_t ic_young_epoch; // 年轻代地址键代际（1..0x7FFF；minor 搬迁/回收后递增）
    uint32_t ic_check_old;   // (ic_epoch<<16)|ic_addr_epoch：合并校验用预计算戳
    uint32_t ic_check_young; // (ic_epoch<<16)|0x8000|ic_young_epoch
    uint32_t type_dict_epoch;
    uint32_t builtins_epoch;
    uint32_t jit_epoch;
    GC gc;
    // 字符串驻留池
    Str **strtab;
    uint32_t strtab_cap, strtab_used;
    // 执行状态（co 每指令读）
    Coroutine *co;
    // 错误通道
    Value err;
    uint8_t err_pending;
    // 世界
    Dict *builtins;
    Dict *modules;
    // 高频字面名/基础类型（pyl_rstr、构造与调用分派常读）
    Str *reserved[RID_COUNT];
    Type *prim_types[PK_MAX];
    Dict *method_tables[PK_MAX]; // str/list/dict/tuple/range... 方法表
    Type *exc_types[EXC_KIND_COUNT];
    Value exc_default_init; // BaseException.__init__（prelude 就绪后缓存；内置异常构造快路判据）
    Type *frozenset_type; // frozenset 的 Type 对象（与 set 同 PK_SET）
    Type *object_type;
    Type *dt_tzinfo_type; // datetime.tzinfo 脚本类（原生 datetime 构造/时区校验用；脚本绑定）
    Type *dt_date_type;   // datetime.date 脚本类（原生 datetime 的 MRO 基类；脚本绑定）
    Type *dt_timezone_type; // datetime.timezone 脚本类（fromisoformat 偏移构造用；脚本绑定）
    // decimal：当前 Context（T_DECCTX）+ 9 个信号异常类（脚本 decimal.pyl 经_decimal._use_exceptions 注册——值存此保
    // pyl_arith 隐式 context 路径零 dict 查找；根扫描各挂一行/一圈）
    Value dec_ctx;
    Value dec_exc[9];
    FILE *out, *errout;
    FILE *in;
    Value *weak_pending;                       // 待 drain 的 (callback, referent) 对
    uint32_t weak_pending_n, weak_pending_cap; // drain 前恒无回收窗口（gc_check/gc_full 入口先 drain）
    void *prof;
    // 协程机制（生成器切换常读）
    ResumeFrame *resume_top;
    uint32_t native_depth; // pyl_call 嵌套深度（跨 native yield 守卫）
    uint32_t cmp_depth; // pyl_eq / pyl_cmp / pyl_hash 容器递归深度护栏
                        // 调用尾闸门据此判定——采样以安全点为节拍，启用期不得跳过
    // ================= 温区（宿主/诊断/调试/生命周期；非指令级热路径）=================
    Coroutine main_co;        // 主协程（216B；vm.co 热指针与本体分离）
    void *aio_state;          // 异步 socket 底座（core/aio.cpp pimpl；per-VM 懒建；vm_destroy 释放）
    uint8_t aio_loop_running; // v6：事件循环运行标志（aio_running 槽读取）
    PluginObj *ext_self;      // v6：当前分发的插件对象（hooks 分发期设置；落点/异常恢复时清空）
    void *zip_state;
    // loadlib：当前插件调用的帧上下文（ext_trampoline
    // 进入时保存旧值并设置、返回时恢复——嵌套"插件→pcall→脚本→插件"自然形成栈式切换；api->arg/nargs/kwarg的数据源。钩子分发（hooks->getattr）不在
    // trampoline 内——其中禁用这三个 api）
    uint32_t ext_args_base;
    int32_t ext_nargs;
    Dict *ext_kw;
    char *script_dir;    // import 查找序根（sys.path[0] 语义；malloc；spawn 时子 VM 继承）
    char scratch[2][96]; // 类型名等临时缓冲
    uint8_t scratch_i;
    StrBuf tb; // traceback 收集缓冲
    // 延迟 traceback 待定帧（unwind 期只追加记录，不格式化/不读盘；捕获挂到异常实例或顶层打印才物化）
    TbFrame *tb_frames;
    uint32_t tb_frames_n, tb_frames_cap, tb_est;
    // 诊断回显缓存（unwind 首帧源码行；同文件反复报错免重复 IO——vm_destroy 释放）
    Str *diag_cache_path;
    char *diag_cache_buf;
    uint32_t diag_cache_len;
    // IC 侧表分配失败的哑槽：ics_at 每次取用整体清零——valid=0 恒未命中（走慢路径；慢路径回填写入哑槽无害）。
    ICSlot ic_scratch;
    // 预置 MemoryError 单例：prelude 异常类就绪后由 rt_run_prelude 建、gc_mark_roots 挂根
    Value mem_err;
    size_t oom_size;
    // 重入序号：进入脚本执行（pylV_execute）与各回收入口（gc_check/gc_minor/gc_full）时自增。
    uint32_t reentry_seq;
    // 精确根：分配默认不入根；跨 safepoint 的活值必须落在
    // Coroutine::stack[0, stack_top)（解释器寄存器/实参）或 Coroutine::roots[0, roots_n)
    // （native Root<Value>/RootScope 根槽）。GC 只在显式 safepoint 触发（见 gc_safepoint/pyl_gc_poll）。
    // 元类 __call__ 默认实现的一次性跳过标记（typing 轮 3c）
    Value meta_call_skip; // VAL_UNDEF = 无标记
    // 活动 GcPause 守卫嵌套深度（诊断/APICHECK 出口断言；计数由 RAII 守卫自身维护）
    uint32_t pause_n;
    uint32_t no_gc_depth; // NoGCGuard 嵌套深度（APICHECK 断言用；Release 不增不减）
    // NotImplemented 单例
    Value not_impl;
    // ---- per-VM 状态 ----
    uint64_t rng_state;       // random 内核状态（xorshift64*；每 VM 独立）
    uint64_t throw_count;     // 诊断计数：pyl_throw 调用次数（W2b 回归：API 边界不重复抛）
    void *ext_states;         // 插件私有状态链（.pil 经 api->vm_state_get/set；vm_destroy 释放）
    void *green_rt;           // 原生 GreenThread 调度器状态（fiber_mod.cpp；vm_destroy 释放）
    VMEventDispatcher *event_disp; // 事件运行时（ExternalEventQueue/Mailbox/等待节点注册表）
    void *blocking_rt;        // Blocking Native Worker 池/任务表（blocking_mod.cpp）
    void *fiber_exec_rt;      // Fiber 任务执行器（executor_mod.cpp）
    FiberLimits fiber_limits; // C++ VM 全链路资源限制
    uint32_t fiber_live_count; // 活跃非 main Coroutine 数（max_fibers 计量）
    // 执行/IC/quickening 观测计数（非原子：单线程 VM；性能敏感路径只做自增）
    uint64_t ic_lookups;
    uint64_t ic_hits;
    uint64_t ic_fills;
    uint64_t ic_alloc_failures;
    uint64_t ic_epoch_resets;
    uint64_t quicken_specializations;
    uint64_t quicken_deopts;
    uint64_t quicken_saturations;
    uint8_t shutdown_state;   // VMShutdownState（生命周期分阶段关闭）
    uint32_t recursion_limit; // sys.get/setrecursionlimit（API 记录值；安全上限由 PYL_MAX_FRAME_DEPTH/入口守卫把守）
    uint32_t call_depth;      // P0：CallDepthGuard 当前嵌套深度（C++ 调用入口/回调桥）
    uint32_t reentry_depth;   // P0：ReentryGuard 当前重入嵌套深度
    uintptr_t c_stack_base;   // P0：vm_create 记录的 C 栈锚点（C 栈余量检查）
    Value last_exc;           // 最近一次被捕获的异常（sys.exc_info / traceback 现状快照）
    int exit_code;            // 未捕获 SystemExit 的退出码（pyl_run_function 设置）
    uint8_t exit_requested;   // 1 = 本次顶层运行因未捕获 SystemExit 结束（REPL 据此退出）
    // ---- 调试体系：监控状态（懒建；GC 对象 T_MONITOR） ----
    MonitorState *mon;
    uint8_t mon_reraise;  // 下一条 RAISE 落点按 RERAISE 事件分发（RERAISE 指令置位）
    uint32_t mon_next_id; // 调试帧 id 分配器（帧缓存的稳定键）
    uint8_t mon_throw;    // 下一次异常落点按 PY_THROW 分发（生成器 throw/close 注入）
    // ---- ABI v5：插件对象类型身份与 GC mark ----
    PluginTypeNode *plugin_types; // per-VM 插件类型缓存链（runtime.cpp 建；gc_mark_roots 挂根；vm_destroy 释放节点）
    // ---- ABI v8 句柄表 ----
    // 临时句柄是 native/插件入口帧内的栈：入口记水位，返回/落点截断。
    // 持久句柄独立空闲链，跨调用存活，由插件显式 release（或对象 free 释放）。
    // 两表都是 GC 根；扫描顺序先临时后持久，搬迁就地写回 AbiHandle::v。
    AbiHandle *abi_temp;
    uint32_t abi_temp_n, abi_temp_cap;
    AbiHandle *abi_perm;
    uint32_t abi_perm_n, abi_perm_cap, abi_perm_free;
    uint32_t abi_temp_floor; // 当前恢复边界（pyl_land_recover 把临时表截到这里）
    // P0-3 回退开关：1 = 恢复旧口径（≤40B 一律自动驻留）；0 = 只驻留标识符形短串。
    uint8_t str_intern_all;
    // 空元组单例：`()` / `pyl_new_tuple(vm, nullptr, 0)` / OP_NEWTUPLE 0 共用同一只读对象
    // （CPython 同型）。old 出生（永不搬迁）：C 侧裸指针稳定，GC 根扫描挂根。
    Tuple *empty_tuple;
    // ================= 冷区（大数组置于尾部：避免把热字段挤出早期 cache line）=================
    Value compile_roots[256];
    uint32_t compile_roots_n;
    Str *small_int_strs[8208];
    uint32_t small_int_strs_hi; // 已用槽上界（-16..8191 缓存；GC 根扫描只扫 [0,hi)）
    // ASCII 单字符常驻单例（0..127）：迭代/下标/字面量共用同一对象，身份永久稳定（GC 根，永不回收）。
    // 与 small_int_strs 同型；pyl_str_new 与 pyl_str_raw 两个创建入口都查此表，避免非规范副本。
    Str *small_char_strs[128];
    uint32_t small_char_strs_hi;
    // str 码点位置侧表（_enable_side_table 显式启用；表本身与 offs 均经 alloc_fn）。
    // 非 GC 根：条目在 Str 死亡时由 gc_note_dead 删除；vm_destroy 整体清空。
    StrPosEnt *str_pos;    // 开放寻址表；nullptr=未分配
    uint32_t str_pos_cap;  // 2 的幂；0=空
    uint32_t str_pos_n;    // 活条目数
    uint32_t str_pos_tomb; // 墓碑数
    size_t str_pos_bytes;  // 所有活条目 offs 数组字节数（payload 记账/统计）
    // 侧表直映缓存（4 槽）：命中免每步哈希探测；str_pos_gen 在插入/删除/清空时递增作废。
    uint32_t str_pos_gen;
    uint32_t str_pos_cache_tag[4];
    Str *str_pos_cache_s[4];
    const uint32_t *str_pos_cache_offs[4];
};

// IC 地址键校验：addr 最高位=键对象位于年轻代（比较 ic_young_epoch，minor 失效）；
// 否则为老年代/非指针键（比较 ic_addr_epoch，仅 major 清扫复用地址时失效）。
inline bool ic_addr_ok(const VM &vm, const ICSlot &ic) {
    const uint16_t a = ic.addr;
    return (a & 0x8000u) ? ((a & 0x7FFFu) == vm.ic_young_epoch) : (a == vm.ic_addr_epoch);
}
// 预计算校验戳：任何 epoch 变更点调用（rt_lifecycle 初始化 / gc_bump_addr/young_epoch）。
inline void ic_sync_check_stamps(VM &vm) noexcept {
    vm.ic_check_old = ((uint32_t)vm.ic_epoch << 16) | (uint32_t)vm.ic_addr_epoch;
    vm.ic_check_young = ((uint32_t)vm.ic_epoch << 16) | 0x8000u | (uint32_t)vm.ic_young_epoch;
}
// 校验合并：valid(代际) 与 addr(地址代际/年轻代标志) 合成一个 24 位戳，命中任一预计算戳即有效。
inline bool ic_slot_live(const VM &vm, const ICSlot &ic) noexcept {
    const uint32_t s = ((uint32_t)ic.valid << 16) | (uint32_t)ic.addr;
    return s == vm.ic_check_old || s == vm.ic_check_young;
}

// ---- 核心 API（对象构造 / 值语义） ----
// native 函数/插件回调执行期禁止搬迁（计数泄漏只会更保守，安全）。
VM *vm_create(mm::AllocFn alloc_fn = nullptr, void *alloc_ud = nullptr);
void vm_destroy(VM *vm);
// NotImplemented 判定：dunder 返回值是否为 NotImplemented 单例（prelude 未跑恒假）
inline bool v_is_notimpl(VM &vm, Value v) { return v_is_ptr(vm.not_impl) && v == vm.not_impl; }
void vm_bootstrap(VM &vm);                           // 方法表 + 标准库 + prelude（runtime.cpp）
void *gc_alloc_slow(VM &vm, TypeTag tt, size_t size); // 冷路径：memoryview 登记
[[noreturn]] void gc_alloc_oom_slow(VM &vm, size_t size); // 冷路径：分配失败置 OOM 并抛 MemoryError
// 未根分配：产物必须写入栈槽/RootScope。常见路径内联展开 Heap::try_allocate（其内再内联 Immix 快路径）。
inline void *gc_alloc(VM &vm, TypeTag tt, size_t size) {
    if (!vm.gc.heap)
        return nullptr;
    if (PYL_MM_LIKELY(tt != T_MEMVIEW)) {
        GCObject *o = vm.gc.heap->try_allocate((mm::TypeTag)tt, size);
        if (PYL_MM_LIKELY(o != nullptr))
            return o;
        gc_alloc_oom_slow(vm, size);
    }
    return gc_alloc_slow(vm, tt, size);
}
void *gc_alloc_tmp(VM &vm, TypeTag tt, size_t size); // 同 gc_alloc；_tmp 仅表达“立即写回”意图
void *gc_alloc_old(VM &vm, TypeTag tt, size_t size); // 非移动老年代出生（长期裸指针缓存对象）
inline void *gc_alloc_nozero(VM &vm, TypeTag tt, size_t size) {
    if (!vm.gc.heap)
        return nullptr;
    if (PYL_MM_LIKELY(tt != T_MEMVIEW)) {
        GCObject *o = vm.gc.heap->try_allocate_nozero((mm::TypeTag)tt, size);
        if (PYL_MM_LIKELY(o != nullptr))
            return o;
        gc_alloc_oom_slow(vm, size);
    }
    return gc_alloc_slow(vm, tt, size);
}
// Heap 生命周期（vm_create/vm_destroy 调用）。
void gc_heap_create(VM &vm, size_t immix_chunk_bytes);
void gc_heap_destroy(VM &vm);
// ---- ABI v8 句柄（src/runtime/handles.cpp） ----
// 临时句柄：从 v 造一个当前 native/插件帧拥有的句柄；立即数原样返回。
pyl_value abi_handle_temp(VM &vm, Value v);
// 持久句柄：跨调用存活，需 abi_handle_release；v 为对象时分配，否则原样返回。
pyl_value abi_handle_perm(VM &vm, Value v);
pyl_value abi_handle_retain(VM &vm, pyl_value h);
// 解码：句柄校验代际/范围；立即数原样返回；陈旧句柄抛 RuntimeError。
Value abi_handle_get(VM &vm, pyl_value h);
// 把槽里的临时句柄升级为持久句柄（立即数原样返回；已持久句柄校验后 refs++，返回 0）；
// 返回 1 表示发生升级。两种情形都要为该槽配对一次 abi_handle_release。
int abi_handle_retain_slot(VM &vm, pyl_value *slot);
void abi_handle_release(VM &vm, pyl_value h);
int abi_handle_same(VM &vm, pyl_value a, pyl_value b);
uint64_t abi_handle_identity(VM &vm, pyl_value h);
// 入口帧：返回当前临时表水位；释放到该水位（含代际推进）。
uint32_t abi_frame_mark(VM &vm);
void abi_frame_release(VM &vm, uint32_t mark);
void abi_handles_destroy(VM &vm);
void gc_mark_abi_handles(VM &vm);
void gc_barrier_slow(VM &vm, GCObject *holder, GCObject *child); // 写屏障慢路径
void gc_barrier_value(VM &vm, Value v);                          // v5 插件 barrier：值写入 self 后调用
// 实例构造点：类 MRO 含 __del__ 时置 FINALIZABLE（Heap 终结器扫描用）。
void gc_note_instance_finalizable(VM &vm, GCObject *o);
// GCS_SWEEP 期间 pyl_str_new 从 strtab 命中垂死驻留串：原地标黑（本轮豁免清扫）。
// 清扫只按 mark_epoch 着色判死，不复活就会被本轮释放——返回给脚本的指针立即悬垂。
void gc_revive_interned_str(VM &vm, Str *s);
// 惰性稳定身份号（id()/默认 hash/identity）：首次调用分配，单调唯一、跨搬迁不变。
// 对象释放时侧表项删除（新对象不会继承旧 uid）；无 GC 点/不重入，表扩容失败抛 MemoryError。
uint64_t gc_obj_uid(VM &vm, GCObject *o);
// 只读身份查询（不分配/不重入）：回滚析构等 unwind 路径专用。未登记返回 0。
uint64_t gc_obj_uid_peek(VM &vm, GCObject *o);
// 对象是否在 young（Immix）。
bool gc_immix_owns(VM &vm, const void *p);
inline bool gc_is_young_object(VM &vm, GCObject *o) { return vm.gc.heap && vm.gc.heap->is_young(o); }
// 批量填充后补写屏障的统一判定：非 young 或增量 major 标记期都需要屏障（标记期已发布的
// 年轻容器可能已标黑，跳过屏障会让白色子对象漏标被回收）。禁止裸用 !gc_is_young_object 跳过屏障。
inline bool gc_fill_barrier_needed(VM &vm, GCObject *o) {
    return !gc_is_young_object(vm, o) || (vm.gc.heap && vm.gc.heap->major_marking());
}
inline void gc_barrier(VM &vm, GCObject *holder, Value v) { // 容器写入屏障（内联快判）
    if (!v_is_ptr(v) || !holder || !vm.gc.heap)
        return;
    GCObject *child = v_ptr(v);
    if (!child)
        return;
    const bool marking = vm.gc.heap->major_marking();
    if (!marking && (!(holder->marked & mm::OBJ_OLD) || (child->marked & mm::OBJ_OLD)))
        return;
    if (!marking && (holder->marked & mm::OBJ_REMEMBERED) && !(holder->flags & mm::OBJ_FLAG_DIRTY_TRACKED))
        return;
    vm.gc.heap->write_barrier_value(holder, v);
}
inline void gc_barrier_chunk(VM &vm, GCObject *holder, uint32_t chunk, Value v) {
    if (!v_is_ptr(v) || !holder || !vm.gc.heap)
        return;
    GCObject *child = v_ptr(v);
    if (!child)
        return;
    const bool marking = vm.gc.heap->major_marking();
    if (!marking && (!(holder->marked & mm::OBJ_OLD) || (child->marked & mm::OBJ_OLD)))
        return;
    if (!marking && (holder->marked & mm::OBJ_REMEMBERED) && !(holder->flags & mm::OBJ_FLAG_DIRTY_TRACKED))
        return;
    vm.gc.heap->write_barrier_dirty_chunk(holder, chunk, v);
}
// 整容器结构变更（重排/移位/批量复制）后调用：大容器全块标脏并记入记忆集。
inline void gc_barrier_holder(VM &vm, GCObject *holder) {
    if (!holder || !vm.gc.heap)
        return;
    if (!(holder->marked & mm::OBJ_OLD) && !vm.gc.heap->major_marking())
        return;
    vm.gc.heap->write_barrier_holder(holder);
}
// payload 字节记账（P0-2）：分配/释放点成对调用；释放按已知块大小扣减，负值夹到 0（防漂移下溢）。
inline void gc_payload_add(VM &vm, size_t n) {
    GC &g = vm.gc;
    g.payload_bytes += n;
    g.eval_breaker = 1; // payload 变化可能触发回边到期条件（慢路径会重新评估并清除）
    if (g.payload_bytes > g.payload_peak)
        g.payload_peak = g.payload_bytes;
    if (g.heap)
        g.heap->note_allocation(n);
}
inline void gc_payload_sub(VM &vm, size_t n) {
    GC &g = vm.gc;
    g.payload_bytes = (n <= g.payload_bytes) ? g.payload_bytes - n : 0;
}
// 内部回收检查：只允许 gc_safepoint / pyl_gc_poll 调用（tools/safepoint_check.py 执法）。
void gc_check(VM &vm);
// 回边单字检查维护：重算水位与 eval_breaker（事件置位后由慢路径/GC 收尾收口）。
void gc_refresh_breaker(VM &vm);
void gc_backedge_clear(VM &vm);
// major 增长基线尚未建档（首次回收前）且总量已达 major_min_bytes：需要进 gc_check 建档。
// 此前只有首次 minor 收尾才建档，只分配大对象（直接进老年代）、几乎不分配小对象的程序
// 永远等不到 minor，增长判据与"累计 N 次 minor"判据恒不成立，老年代垃圾无界增长。
inline bool gc_baseline_due(const GC &g, size_t total_real) {
    return g.live_bytes_last_major == 0 && g.live_payload_last_major == 0 && total_real >= g.major_min_bytes;
}
// safepoint 到期快判（内联热路径）：与回边共享单字 eval_breaker + 年轻代水位。
// 只有"确实可能需要回收"时才跨 TU 调用 gc_due_slow/gc_check；冻结/关键区直接跳过。
bool gc_due_slow(VM &vm);
inline bool gc_due(VM &vm) {
    GC &g = vm.gc;
    // Ctrl+C 必须能打断紧循环/GC 冻结区：中断标志优先于 freeze/user_pause 门控。
    if (__builtin_expect(g.heap ? g.heap->peek_interrupt() : mm::InterruptSource::peek(), 0))
        return true;
    if (__builtin_expect(g.freeze || g.user_pause || !g.heap, 0))
        return false;
    if (__builtin_expect(g.eval_breaker != 0, 0))
        return gc_due_slow(vm);
    if (__builtin_expect(g.heap->minor_used() >= g.backedge_young_limit, 0))
        return gc_due_slow(vm);
    return false;
}
// 显式 safepoint：解释器重入/分配 handler 尾部（gc_safepoint_blocked）、回边 poll、
// 解释器重入/分配 handler 尾部与 native 长循环共用的唯一 GC 入口。
inline void gc_safepoint(VM &vm) {
    if (gc_due(vm))
        gc_check(vm);
}
// 阈值重算（配置变更/总字节变化后调用；只读热路径不调用）。
void gc_update_thresholds(VM &vm);
// native/宿主长循环轮询：每 N 次迭代调用一次；语义等同 gc_safepoint。
void pyl_gc_poll(VM &vm);
// P1：GreenThread 原生安全点 tick（pyl_gc_poll / 原生调用预算检查；只置 due，不直接切断 C 栈）
void pyl_green_safepoint_tick(VM &vm);
bool pyl_green_backedge_tick(VM &vm);
// 取消一个正在等待/调度的 GreenThread（VM 主线程；幂等）
void pyl_green_cancel_fiber(VM &vm, Coroutine *co, const char *reason);
void gc_full(VM &vm); // 完整 STW 回收（显式 gc.collect 仍可直接调用）
void gc_minor(VM &vm);
// ---- GC 配置（软设置：请求值；生效值由运行时安全判定决定） ----
bool pyl_gc_set_young(VM &vm, size_t bytes); // false=硬禁用或预分配失败
size_t pyl_gc_get_young(const VM &vm);
void pyl_gc_set_young_fill(VM &vm, uint32_t pct);
void pyl_gc_set_minor_pct(VM &vm, uint32_t pct);
void pyl_gc_set_stepmul_pct(VM &vm, uint32_t pct);
void pyl_gc_set_old_limit(VM &vm, size_t bytes);
void pyl_gc_set_major_policy(VM &vm, uint32_t growth_pct, uint32_t min_minors, size_t min_bytes);
void pyl_gc_get_major_policy(const VM &vm, uint32_t *growth_pct, uint32_t *min_minors, size_t *min_bytes);
void pyl_gc_set_young_auto(VM &vm, bool on);
// APICHECK：值地址有效性（死 Immix 地址 / poison / tt 越界）。release 编译为空。
#ifdef PYLUA_APICHECK
void gc_apicheck_value(VM &vm, Value v, const char *where, const void *slot = nullptr);
void gc_apicheck_note_caller(const void *p); // 诊断：记录 API 入口的调用点返回地址（abort 时回显）
#define PYL_APICHECK_VALUE(vm_, v_, where_) gc_apicheck_value((vm_), (v_), (where_))
#else
#define PYL_APICHECK_VALUE(vm_, v_, where_) ((void)0)
#endif
void gc_free_payload(VM &vm, GCObject *o); // 释放子结构
void gc_free_all(VM &vm);                  // 全清（vm_destroy；内联第三循环已并入）
// payload 裸块分配（P1-5）：size<=GC_POOL_MAX 走 OldSpace 原始块页，否则回退 alloc_fn；
// checked 版失败置 oom_pending 并抛 MemoryError。grow 在池内用"新块+拷贝+归还旧块"，
// 非池块保持 realloc 语义（自定义分配器/大块的观察面与计数不变）。
void *gc_block_alloc(VM &vm, size_t size);
void gc_block_free(VM &vm, void *p, size_t size); // size==0：尺寸未知，按页记录的槽位大小归还池块
void *gc_block_grow(VM &vm, void *p, size_t oldsz, size_t newsz);
void *gc_block_alloc_checked(VM &vm, size_t size);
void *gc_block_grow_checked(VM &vm, void *p, size_t oldsz, size_t newsz);
// 请求 size 的裸块实际占用的槽位字节数（池内按尺寸类取整；池外即请求值）。
inline uint32_t gc_block_usable_size(const VM &vm, size_t size) {
    uint32_t u = mm::Heap::block_usable_bytes(size);
    return (u && !vm.gc.pool_off) ? u : (uint32_t)size;
}
// weakref：弱槽清除与回调 drain——弱槽由 Heap process_weak_slots 统一清空，
// 回调队列由 gc.cpp gc_drain_weak_callbacks 在安全点/收尾排出。
void gc_drain_weak_callbacks(VM &vm); // gc_check/gc_full 入口：cb(referent)（freeze 守卫）
void gc_track_coroutine(VM &vm, GCObject *co);
// cProfile 采样器：gc_check 安全点采样顶帧 proto 名直方图
void prof_sample(VM &vm);  // gc_check 入口调用（enabled 时轻量）
void prof_destroy(VM &vm); // vm_destroy：释放 prof 状态
// TypeTag 注册表：traverse/free_payload 按类型注册表分派——每个TypeTag 必须显式注册（标量/无资源类型注册共享 no-op）
typedef void (*GcTraverseFn)(mm::Heap &, GCObject *, mm::SlotVisitor &); // 遍历子引用（槽经 visitor 暴露/搬迁写回）
typedef void (*GcFreeFn)(VM &, GCObject *); // 释放裸资源（经 gc_pf_free；契约同 free_payload 碑）
void gc_register_type(TypeTag tt, const char *name, GcTraverseFn trav, GcFreeFn fre);
// 注册表进程级一次性初始化：vm_create 在首次 gc_alloc 之前调用（此后分配热路径免逐次守卫检查）。
void gc_registry_init();

Str *pyl_str_new(VM &vm, const char *p, uint32_t n, bool intern = false);
Str *pyl_str_raw(VM &vm, const char *p, uint32_t n); // 运行期临时串：不驻留
Str *pyl_str_new_ascii(VM &vm, const char *p, uint32_t n); // 已知纯 ASCII 快建（跳过 ASCII 扫描）
Str *pyl_str_new_ascii_raw(VM &vm, const char *p, uint32_t n); // 已知纯 ASCII 且不驻留（解码产物）
// 异常实例 args 属性挂接（shape 内联槽优先，超限回落 dict）；不做用户代码/GC
void pyl_exc_set_args(VM &vm, Value instv, Value args_tuple);
// 已知含非 ASCII 字节的分段快建（split 等扫描产物）：跳过标识符形/ASCII 判定；str_intern_all 时回落通用驻留路径
Str *pyl_str_new_nonascii_seg(VM &vm, const char *p, uint32_t n);
// 单码点快建：ASCII 单字节命中常驻单例；非 ASCII 已知是 1 个合法 UTF-8 码点时跳过通用建串检查/扫描。
Str *pyl_str_new_single(VM &vm, const char *p, uint32_t n);
// 定长直建（两段式）：alloc 按最终字节数分配未填内容的 Str；调用方紧接着写满 data[0..n) 再调
// finalize 收尾（返回值才是结果：单字节 ASCII 回落常驻单例）。两步之间不得有分配/重入点。
// may_non_ascii：结果是否可能含非 ASCII 字节（= 要不要尾部码点长度槽）。只有在输入能证明结果
// 是 ASCII 时才传 false（全部操作数带 GC_ASCII，或映射表本身只产 ASCII）；拿不准传 true。
Str *pyl_str_alloc(VM &vm, uint32_t n, bool may_non_ascii);
// cplen_hint：调用方已知结果的码点数（拼接/repeat/join/步长切片）时传入，直接写进槽；
// 0 = 未知，首次 len() 再算。ascii 为 false 时分配时 may_non_ascii 必须为 true。
Str *pyl_str_finalize(VM &vm, Str *s, uint32_t n, bool ascii, uint32_t cplen_hint = 0);
void strtab_remove(VM &vm, Str *s);                  // GC sweep 时摘除驻留串
inline Str *pyl_str_c(VM &vm, const char *s) { return pyl_str_new(vm, s, (uint32_t)strlen(s), true); }
const char *pyl_rid_name(Rid rid); // Rid→字面名（string.cpp 名表；B1 驻留缓存用）
inline Str *pyl_rstr(VM &vm, Rid rid) {
    Str *s = vm.reserved[rid];
    if (!s) {
        s = pyl_str_c(vm, pyl_rid_name(rid));
        vm.reserved[rid] = s;
    }
    return s;
}
Str *pyl_str_fmt(VM &vm, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
// 码点下标→字节偏移（无侧表回退路径；码点计数统一走 pyl_str_cplen_vm）。
uint32_t pyl_str_cp_to_byte(Str *s, uint32_t cps);
// str 码点位置侧表（_enable_side_table 显式 opt-in；非 ASCII 且 len >= 64 才建表）
constexpr uint32_t STR_POS_MIN_BYTES = 64;
constexpr uint32_t STR_POS_AUTO_STRIDE = 32;
constexpr uint32_t STR_POS_AUTO_MIN_BYTES = 128;
bool pyl_str_pos_enable(VM &vm, Str *s);                      // 幂等；失败抛 MemoryError 不置位
void pyl_str_pos_erase(VM &vm, Str *s);                       // 死亡删除；不分配、不抛错
void pyl_str_pos_clear(VM &vm);                               // vm_destroy 整体清空
const uint32_t *pyl_str_pos_offsets(VM &vm, Str *s);          // 仅返回 stride==1 全量偏移表；未启用/未找到返回 nullptr
// 无异常 str 整数下标快路（越界返回 false，由调用方走通用错误路径）；命中为单码点缓存/快建。
bool pyl_str_try_getitem(VM &vm, Str *s, int64_t idx, Value *out);
uint32_t pyl_str_cplen_vm(VM &vm, Str *s);                    // 热路径码点计数：ASCII=len，否则尾部码点槽（0 则慢路径算好写回）
uint32_t pyl_str_cp_to_byte_vm(VM &vm, Str *s, uint32_t cps); // 码点→字节偏移：全量表 O(1) / 自动步进检查点 O(1)+局部扫
uint32_t pyl_str_byte_to_cp_vm(VM &vm, Str *s, uint32_t byte_off); // 字节偏移→码点下标：二分检查点+局部扫
void pyl_str_pos_check(VM &vm);                               // APICHECK 不变式校验（release 空操作）
Native *reg_method(VM &vm, PrimKind k, const char *name, NativeFn fn); // 方法表登记（methods.cpp）
// 建.Native 并登记进任意 Dict（builtins/模块 globals/类字典…）
Native *pyl_reg_native(VM &vm, Handle<Dict> target, const char *name, NativeFn fn, void *user = nullptr);
// 抛模块级异常类实例：类从 vm.modules[mod].globals[cls] 取，调用 cls(msg) 后 pyl_throw
[[noreturn]] void pyl_throw_module_exc(VM &vm, const char *mod, const char *cls, const char *fallback_fmt,
                                       const char *msg, const char *exc_msg = nullptr);
// str.format 核心（methods.cpp）
Str *str_format_impl(VM &vm, Str *fmt, uint32_t args_base, int nargs, Handle<Dict> kw);
// find 族 start/end 取参 + 切片钳位（n = 主单位长度）
void find_window_args(VM &vm, uint32_t args_base, int nargs, int64_t n, const char *who, int64_t *st, int64_t *en);
int64_t arg_maxsplit(VM &vm, uint32_t args_base, int nargs, int which);
// encode/decode 公共取参：encoding/errors 位置 + kw 双通道（methods.cpp；str/bytes 共用）
void codec_args(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, Str *self_name, Value *enc, Value *errs);
inline uint32_t str_hash(const char *p, uint32_t n) {
    if (n >= 32)
        return ::pyl::simd::hash_bytes(p, n);
    uint64_t h = 1469598103934665603ull;
    for (uint32_t i = 0; i < n; i++) {
        h ^= (uint8_t)p[i];
        h *= 1099511628211ull;
    }
    return (uint32_t)(h ^ (h >> 32));
}
// 惰性哈希取值：flag 未置则现算并置。
inline uint32_t str_hash_lazy(Str *s) {
    if (!(s->h.marked & GC_HASH_OK)) {
        s->hash = str_hash(s->data, s->len);
        s->h.marked |= GC_HASH_OK;
    }
    return s->hash;
}
inline uint32_t bytes_hash_lazy(Bytes *b) {
    if (!(b->h.marked & GC_HASH_OK)) {
        b->hash = str_hash(b->data, b->len);
        b->h.marked |= GC_HASH_OK;
    }
    return b->hash;
}
// 等长字节比较：短中串（<128 B）先比首尾再 memcmp，避开 SIMD 分派开销；长串走 SIMD 块比较
// （SSE2/AVX2/AVX-512/NEON）。阈值实测：100 B 左右 memcmp 快于 SIMD 分派，30 KB CJK 串相反。
inline bool pyl_bytes_equal(const char *a, const char *b, size_t n) {
    if (n <= 1)
        return n == 0 || a[0] == b[0];
    if (n < 128) {
        if (n < 32) {
            if (a[0] != b[0] || a[n - 1] != b[n - 1])
                return false;
            return memcmp(a + 1, b + 1, n - 2) == 0;
        }
        return memcmp(a, b, n) == 0;
    }
    return ::pyl::simd::bytes_equal(a, b, n);
}
inline bool pyl_bytes_prefix_equal(const char *a, const char *b, size_t n) {
    if (n == 0)
        return true;
    if (a[0] != b[0])
        return false;
    if (n == 1)
        return true;
    if (n <= 16) {
        for (size_t i = 1; i < n; i++)
            if (a[i] != b[i])
                return false;
        return true;
    }
    return pyl_bytes_equal(a, b, n);
}
inline bool str_eq(Str *a, Str *b) {
    if (a == b)
        return true;
    if (a->len != b->len)
        return false;
    return pyl_bytes_equal(a->data, b->data, a->len);
}

Value pyl_int(VM &vm, int64_t i); // int48 快路径，溢出走堆 Int64
Value pyl_float(VM &vm, double d);
bool v_as_int64(VM &vm, Value v, int64_t *out);     // int48 / bool / Int64对象（BigInt 恒 false）
double v_as_double(VM &vm, Value v);                // 数值统一转 double（BigInt 超界抛 OverflowError）
bool v_as_double_chk(VM &vm, Value v, double *out); // 受检版：非数值返回 false（不静默给 0.0）
bool v_is_int_kind(VM &vm, Value v);                // int48/bool/Int64

// ---------------- 任意精度整数 ----
inline bool v_is_bigint(Value v) { return v_is_ptr(v) && ((BigInt *)v_ptr(v))->h.tt == T_BIGINT; }
BigInt *bi_of_value(VM &vm, Value v);                             // int48/Int64/BigInt → BigInt（借用指针）
BigInt *bi_from_i64(VM &vm, int64_t v);                           // |v| 可超 i64 界（如 INT64_MIN 取幅度）
BigInt *bi_from_u64(VM &vm, uint64_t v);                          // u64 正域（>INT64_MAX 唯一通道；new_int_u64 槽内供）
bool bi_as_u64(BigInt *b, uint64_t *out);                         // u64 正域读回（as_int_u64 槽内供；负/超域 false）
BigInt *bi_from_dec(VM &vm, const char *s, uint32_t n, bool *ok); // 十进制（含 ± 与 _）
BigInt *bi_from_base(VM &vm, int base, const char *digits, uint32_t n);             // 2/8/10/16 无符号数字串
BigInt *bi_from_int_literal(VM &vm, const char *s, uint32_t n, int base, bool *ok); // int(str, base) 全串校验
Str *bi_to_str(VM &vm, BigInt *b);
double bi_to_double(VM &vm, BigInt *b);                   // |v|≥1.8e308 抛 OverflowError
Value bi_canonical(VM &vm, BigInt *b);                    // fits i64 → pyl_int；否则 BigInt 值
Value big_arith(VM &vm, Op op, BigInt *a, BigInt *b);     // + - * / // % **（Python 语义）
Value big_pow_i(VM &vm, int64_t base, int64_t exp);       // 整幂（exp ≥ 0）
Value big_shift(VM &vm, BigInt *a, int64_t n, bool left); // a<<n / a>>n（n ≥ 0）
int bi_cmp_i64(BigInt *b, int64_t v);                     // -1/0/1（精确）
Value big_bitwise_op(VM &vm, Op op, BigInt *a, BigInt *b);
Value big_bnot(VM &vm, BigInt *a);                // ~bigint = -x-1
Str *bi_to_base_str(VM &vm, BigInt *b, int base); // hex(16)/oct(8)/bin(2) 字符串（%x/%o 与内建进制函数）
// int.to_bytes / int.from_bytes 底座（bigint.cpp）
Bytes *bi_mag_bytes(VM &vm, BigInt *b);                                       // |b| 的最小大端字节串（零 → 长度 0）
BigInt *bi_from_mag_bytes(VM &vm, const uint8_t *p, uint32_t n, bool little); // 无符号幅度按字节序装 BigInt（已 trim）
bool bi_fill_be(VM &vm, BigInt *b, uint8_t *out, uint32_t length);            // |b| 填大端 length 字节；false=放不下

// ---------------- decimal ----
// 一切触 mpd_t 的路径在本 TU
inline bool v_is_decimal(Value v) { return v_is_ptr(v) && ((Decimal *)v_ptr(v))->h.tt == T_DECIMAL; }
inline bool v_is_decctx(Value v) { return v_is_ptr(v) && ((DecCtx *)v_ptr(v))->h.tt == T_DECCTX; }
void dec_free_mpd(void *p);                        // GC sweep 调（mpd_del；禁碰 VM）
void dec_register_exc(VM &vm, int idx, Value cls); // 脚本注册信号类（idx=信号序号 0..8）
Value dec_exc_cls(VM &vm, int idx);                // VAL_NONE=未注册（raise 回落内建异常）
DecCtx *dec_ctx_current(VM &vm);                   // vm.dec_ctx（懒建默认 preset；隐式 context 快路径）
void dec_ctx_set_current(VM &vm, Value ctx);
Value dec_ctx_new_value(VM &vm);                         // 新 Context（默认 preset；T_DECCTX 值）
Value dec_construct(VM &vm, Value arg, DecCtx *use_ctx); // str/int/float(精确)/tuple/Decimal
Value dec_from_int_exact(VM &vm, Value v);               // int48/Int64/BigInt → Decimal（不舍入）
Value dec_arith(VM &vm, Op op, Value a, Value b);        // + - * / // % **（Decimal×{Decimal,int}）
bool dec_eq_values(VM &vm, Value a, Value b);            // 数值相等（qNaN→False；其余走信号语义）
int dec_cmp_values(VM &vm, Value a, Value b);            // -1/0/1；2=无序（NaN——有序比较按陷阱语义抛）
uint64_t dec_hash(VM &vm, Decimal *d);                   // CPython 数值哈希（与 float/int 对齐；NaN 抛）
Str *dec_to_str(VM &vm, Decimal *d);                     // sci 形态（str；capitals 经当前 ctx）
Str *dec_to_repr(VM &vm, Decimal *d);                    // Decimal('...') 形态
bool dec_truthy(Decimal *d);                             // 仅零值 False（NaN/Inf 为 True）
Value dec_to_int(VM &vm, Decimal *d);                    // 截断（int；非整值截向零，CPython 同）
double dec_to_double(VM &vm, Decimal *d);                // float（超界抛 OverflowError）
Value dec_unary(VM &vm, Op op, Value a);                 // OP_SUB→-d / OP_ADD→+d（施 context 舍入）
Value dec_abs(VM &vm, Value a);                          // abs(d)（Context 舍入施 final）
Value dec_divmod(VM &vm, Value a, Value b);              // divmod（(q,r) Python 符号；非 decimal 对 VAL_UNDEF）
// Context 属性拦截（object.cpp get/setattr 咽喉点）+ 构造器（prim_type_call 分发）
bool dec_ctx_getattr(VM &vm, DecCtx *c, Str *name, Value *out);
void dec_ctx_setattr(VM &vm, DecCtx *c, Str *name, Value v);
Value dec_ctx_construct(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value dec_round_builtin(VM &vm, Value d, int64_t nd, bool has_nd);

// 容器构造：全部返回【未根】对象；调用方必须立即写回栈槽/容器，或显式 Root<...> 后再跨 safepoint。
List *pyl_new_list(VM &vm);
// 已知元素数：总大小 ≤ kListInlineMax 时整个列表内联在对象里（容量由分配大小推出，≥ n），
// 否则默认对象 + 外置块。同样返回未根对象。
List *pyl_new_list_n(VM &vm, uint32_t n);
List *pyl_new_list_tmp(VM &vm);
void list_push_slow(VM &vm, List *l, Value v);
// 热路径：容量未满时直接写入并走内联屏障；扩容/溢出/报错回落冷路径。
inline void list_push(VM &vm, List *l, Value v) {
    if (PYL_MM_LIKELY(l->size < l->cap)) {
        list_observe_val(l, v);
        l->items[l->size++] = v;
        gc_barrier_chunk(vm, (GCObject *)l, (l->size - 1u) >> 6, v);
        return;
    }
    list_push_slow(vm, l, v);
}
void list_reserve(VM &vm, List *l, uint32_t need); // 一次性预留容量（已知元素数的批量填充）
void list_extend_bulk(VM &vm, List *l, Value src); // 原位批量追加（src=T_LIST|T_TUPLE，带写屏障）
Tuple *pyl_new_tuple(VM &vm, const Value *items, uint32_t n);
Tuple *pyl_new_tuple_n(VM &vm, uint32_t n); // 半建元组：len=0 分配，调用方填 items[0..n) 后置 len=n
Dict *pyl_new_dict(VM &vm);
Dict *pyl_new_dict_tmp(VM &vm);
Dict *pyl_new_dict_old(VM &vm); // 直接落老年代（非移动）：宿主/引擎长期裸 Dict* 缓存
bool dict_get(VM &vm, Handle<Dict> d, Value k, Value *out);
void dict_reserve(VM &vm, Handle<Dict> d, uint32_t n); // 预置容量（字面量/kwargs 已知条目数）
int32_t dict_find_index(VM &vm, Handle<Dict> d, Value k);
void dict_set(VM &vm, Handle<Dict> d, Value k, Value v); // 覆盖或插入（保序）
// 查找即插入：单趟探测——未命中插入并返回 true，命中返回 false 且值不动。
bool dict_add_if_absent(VM &vm, Handle<Dict> d, Value k, Value v);
bool dict_del(VM &vm, Handle<Dict> d, Value k);
void dict_clear(VM &vm, Handle<Dict> d);               // 清空：释放条目块与索引表（不跑用户代码、不分配）
void dict_del_at(VM &vm, Handle<Dict> d, uint32_t ei); // 按条目下标删（不重入；ei 须是当前活条目）
// 字符串键专用变体：键恒为 Str*
bool dict_get_str(VM &vm, Handle<Dict> d, Str *k, Value *out);
// VM 内部元数据专用：generic 表也按 str 键直接探测，不执行用户 __hash__/__eq__。
bool dict_get_str_internal(VM &vm, Handle<Dict> d, Str *k, Value *out);
void dict_set_str_internal(VM &vm, Handle<Dict> d, Str *k, Value v);
bool dict_get_str_join_view(VM &vm, Handle<Dict> d, const char *a, uint32_t an, char sep, const char *b, uint32_t bn,
                            Value *out);                                               // 无临时 Str 查找 a<sep>b
bool dict_get_str_view(VM &vm, Handle<Dict> d, const char *p, uint32_t n, Value *out); // 无临时 Str 查找 p
void dict_set_str(VM &vm, Handle<Dict> d, Str *k, Value v);
bool dict_del_str(VM &vm, Handle<Dict> d, Str *k);
// 批量快路径：仅收非 generic 且键全为可无重入复制的 plain 类型（int/float/bool/None/str/bytes/...）；
// 不满足返回 false 且目标未改动（调用方回退逐项 dict_set）。dst 须为空 / 可追加。
bool dict_clone_plain(VM &vm, Value dst, Value src);
bool dict_merge_plain(VM &vm, Value dst, Value src);
// 无分配语义快路径（int48/str 键、非 generic 表；调用方保证无 GC 点/重入）：
// 返回 0=未处理（回退慢路径）、1=命中覆盖、2=新插入；dict_try_get_fast 命中返回 true。
int dict_try_set_fast(VM &vm, Dict *d, Value k, Value v, uint32_t *ei_out = nullptr);
bool dict_try_setdefault_fast(VM &vm, Dict *d, Value k, Value v, Value *out);
bool dict_try_get_fast(Dict *d, Value k, Value *out, uint32_t *ei_out = nullptr);
// 集合/成员快路径：has 返回 true=已判定（*found），false=回落；del 同；键限 int48/str 且表非 generic。
bool dict_try_has_fast(Dict *d, Value k, bool *found);
bool dict_try_del_fast(VM &vm, Dict *d, Value k, bool *found);
// 全部活键是否同型快速键（1=int48, 2=str, 0=空表）；非 generic 且无重入/异型键返回 true。
bool dict_keys_homogeneous_fast(const Dict *d, int *kind);
bool dict_setdefault_plain_fast(VM &vm, Handle<Dict> d, Value k, Value v, Value *out);
bool dict_pop_fast(VM &vm, Handle<Dict> d, Value k, Value *out, bool *applied);
bool dict_fill_keys_plain(VM &vm, Value dst, Value src, Value fill);
// 清扫/析构路径专用：删 int 键且不做删除后整理（不 rehash、不分配、不抛错）。
bool dict_del_int_no_rehash(VM &vm, Handle<Dict> d, int64_t k);
int32_t dict_find_index_str(VM &vm, Handle<Dict> d, Str *k);
Range *pyl_new_range(VM &vm, int64_t a, int64_t b, int64_t step);
uint64_t range_count(Range *r);
Slice *pyl_new_slice(VM &vm, Value start, Value stop, Value step);
Value pyl_slice_indices(VM &vm, Handle<Slice> s, int64_t len); // slice.indices(length)（CPython AdjustIndices 同型）
// SLICE_GET 快路：精确 str/bytes/bytearray + None/精确 int 分量时直接切片（不建 Slice 对象）；
// 非法分量/step=0/越界错误情形返回 false，由调用方走通用 Slice + pyl_getitem 路径。
bool pyl_slice_get_fast(VM &vm, Value obj, Value start, Value stop, Value step, Value *out);
Set *pyl_new_set(VM &vm, bool frozen);
Set *pyl_new_set_tmp(VM &vm, bool frozen);
bool set_add(VM &vm, Handle<Set> s, Value v); // 已存在返回 false
bool set_has(VM &vm, Handle<Set> s, Value v);
bool set_add_str(VM &vm, Handle<Set> s, Str *k); // 已存在返回 false
File *pyl_new_file(VM &vm, FILE *fp, bool writable, bool binary = false, Str *enc = nullptr, Str *errs = nullptr,
                   Str *name = nullptr, Str *mode_s = nullptr);
FILE *file_stream(VM &vm, File *f);
// 文本编码解析：显式 f->enc 优先；标准流在 Win 控制台下取当前控制台代码页对应 "cp<N>"（新分配 Str，
// 调用方须保证跨 safepoint 存活）；否则 nullptr（文本默认 UTF-8 / binary）。
Str *file_text_encoding(VM &vm, File *f, FILE *stream);
Value file_readline_value(VM &vm, File *f); // binary 模式产 bytes；EOF 返回 VAL_UNDEF
// ---------------- Unicode 大小写 ----
// 码点级 simple/full case mapping 与判定（表由 tools/gen_case_tables.py 生成；full 优先——CPython str.upper/lower 即
// full case 语义，如 ß→SS）
uint32_t pyl_uni_upper1(uint32_t cp); // 无映射返回 cp
uint32_t pyl_uni_lower1(uint32_t cp);
bool pyl_uni_upper_mapped(uint32_t cp); // 该码点是否存在 upper 映射（full/simple 任一）
bool pyl_uni_lower_mapped(uint32_t cp); // 该码点是否存在 lower 映射（full/simple 任一）
uint32_t pyl_uni_title1(uint32_t cp);                       // 无 title 专属映射返回 0xFFFFFFFF（回落 upper）
const char *pyl_uni_upper_full(uint32_t cp, uint32_t *len); // nullptr = 无
const char *pyl_uni_lower_full(uint32_t cp, uint32_t *len);
const char *pyl_uni_title_full(uint32_t cp, uint32_t *len);
bool pyl_uni_case_isupper(uint32_t cp);
bool pyl_uni_case_islower(uint32_t cp);
bool pyl_uni_case_istitle(uint32_t cp);
bool pyl_uni_case_cased(uint32_t cp);
bool pyl_uni_id_start(uint32_t cp);    // XID_Start（非 ASCII；str.isidentifier 首字符）
bool pyl_uni_id_continue(uint32_t cp); // XID_Continue（非 ASCII；后续字符）

// ---------------- bytes / bytearray ----
// 高频构造点内联：调用方直接展开 gc_alloc（其内再内联 Heap 小对象快路径）
inline Bytes *pyl_new_bytes(VM &vm, const void *p, uint32_t n) {
    Bytes *b = (Bytes *)gc_alloc_nozero(vm, T_BYTES, sizeof(Bytes) + n);
    b->hash = 0;
    b->len = n;
    if (n)
        memcpy(b->data, p, n);
    return b;
}
Bytes *pyl_bytes_concat(VM &vm, const void *a, uint32_t an, const void *b, uint32_t bn);
// ---------------- 多编码转换 ----
// errors: "strict"(默认)/"ignore"/"replace"
Bytes *pyl_codec_encode(VM &vm, Str *s, Str *enc, Str *errors);
Str *pyl_codec_decode(VM &vm, const uint8_t *p, uint32_t n, Str *enc, Str *errors);
bool pyl_enc_is_utf8(Str *enc);  // 编码别名解析后是否 UTF-8（file 直写/直读快路）
bool pyl_enc_is_ascii(Str *enc); // 编码别名解析后是否 ascii
// 内置表探针（强制走 codec_tables.inc，绕过平台 API——单测/诊断锁兜底路径）
// ---------------- 进程边界转码 ----
// 系统边界（文件名/环境变量等）↔ pyl str(UTF-8) 唯一通道，内部处理恒 UTF-8：Windows 走宽字符 API（UTF-16 中转）
const char *pyl_preferred_encoding(); // 进程级缓存（Win=GetACP"cp%d" / POSIX=nl_langinfo）
// 标准流控制台编码（Win 控制台且 CP≠65001 时 "cp<N>"；重定向/POSIX 返回 nullptr=UTF-8）
const char *pyl_console_stream_encoding(FILE *fp);
// 原始文本写标准流：Win 控制台按 CP 转码（不可映射退化为 '?'，无 GC/无异常）；其余直写
void pyl_console_fwrite(FILE *fp, const char *s, size_t n);
#ifdef _WIN32
wchar_t *pyl_u8_to_wide(const char *s, uint32_t n);  // UTF-8 → NUL 结尾宽串（尽力 U+FFFD）
char *pyl_wide_to_u8(const wchar_t *w, uint32_t wn); // 宽串 → NUL 结尾 UTF-8
char *pyl_acp_to_u8(const char *s);                  // ACP 字节 → NUL 结尾 UTF-8（CLI -c 同型）
wchar_t *pyl_acp_to_wide(const char *s);             // ACP 字节 → NUL 结尾宽串（窄路径转 fs::path 用）；失败 nullptr
#else
bool pyl_boundary_is_utf8();                         // preferred 为 UTF-8/ascii 族 → 边界字节直通零拷贝
char *pyl_boundary_to_u8(const char *s, size_t n);   // preferred → UTF-8（EILSEQ→U+FFFD 尽力）
char *pyl_boundary_from_u8(const char *s, size_t n); // UTF-8 → preferred（EILSEQ→'?' 尽力）
#endif
// ---------------- 进程级崩溃转储（排障） ----------------
// Windows：PYLUA_CRASH_DUMP opt-in（"1"=默认名 <tag>_crash_<pid>.dmp，其它=显式路径；空/0=不装）。
// 安装未处理异常过滤器：写 minidump（dbghelp 动态载入，无链接依赖）+ 线程/异常摘要，然后转调
// 先前已装的过滤器（CLI/tests 各有自己的文本法证）。PYLUA_CRASH_DUMP_FULL=1 追加整堆内存。
// 非 Windows 空实现。须在既有 SetUnhandledExceptionFilter 之后调用（本函数保存并转调它）。
void pyl_install_crash_dump(const char *tag);
// ---------------- native 方法 doc 旁表 ----
// 静态 C 常量表（零 GC 足迹，不动 struct Native 布局/traverse）
const char *pyl_native_doc(const char *owner, const char *name);
ByteArray *pyl_new_bytearray(VM &vm, const void *p, uint32_t n);
Array *pyl_new_array(VM &vm, char tc);
Value arr_get_elem(VM &vm, Array *a, uint32_t i);
void arr_encode_elem(VM &vm, uint8_t tc, uint8_t *p, Value v);
void arr_set_elem(VM &vm, Array *a, uint32_t i, Value v);
uint8_t arr_itemsize(const Array *a);
char arr_typecode_char(const Array *a);
void arr_reserve(VM &vm, Array *a, uint32_t need_elems);
bool arr_eq(VM &vm, Handle<Array> a, Handle<Array> b);
bool arr_elem_eq(VM &vm, Handle<Array> a, uint32_t i, Value v);
Str *arr_repr(VM &vm, Handle<Array> a);
Array *arr_concat(VM &vm, Array *a, Array *b);
Array *arr_repeat(VM &vm, Array *a, int64_t n);
Array *arr_slice(VM &vm, Array *a, int64_t lo, int64_t hi, int64_t st);
Value arr_type_construct(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
void rt_register_array_core(VM &vm); // array 模块（runtime/array_mod.cpp）
Value lru_call(VM &vm, uint32_t func_idx, int nargs, Handle<Dict> kw);
void rt_register_lru(VM &vm); // lru_cache 内核（runtime/lru_mod.cpp）
void bytearray_reserve(VM &vm, ByteArray *b, uint32_t need);
void bytearray_push(VM &vm, ByteArray *b, uint8_t c);
// 导出计数门禁（memoryview 轮）：bytearray 被视图导出期间禁止变长（CPython _canresize 同款BufferError）
void bytearray_check_resize(VM &vm, const ByteArray *b);
inline bool v_is_byteslike(Value v) { // bytes | bytearray（承载层等价）
    return v_is_ptr(v) && (v_ptr(v)->tt == T_BYTES || v_ptr(v)->tt == T_BYTEARRAY);
}
inline bool v_is_memview(Value v) {                  // memoryview——单独判据，勿并入 v_is_byteslike
    return v_is_ptr(v) && v_ptr(v)->tt == T_MEMVIEW; // （后者是 eq/cmp/slice 的"切片产同型"语义域）
}
inline const uint8_t *v_bl_data(Value v) { // 内容访问（两型统一）
    return v_ptr(v)->tt == T_BYTES ? (const uint8_t *)((Bytes *)v_ptr(v))->data : ((ByteArray *)v_ptr(v))->data;
}
inline uint32_t v_bl_len(Value v) {
    return v_ptr(v)->tt == T_BYTES ? ((Bytes *)v_ptr(v))->len : ((ByteArray *)v_ptr(v))->size;
}
DictView *pyl_new_dictview(VM &vm, Dict *d, uint8_t kind); // 0 keys/1 values/2 items
MappingProxy *pyl_new_mappingproxy(VM &vm, Dict *d);       // 类 __dict__ 的只读视图
Set *pyl_dictview_as_set(VM &vm, Handle<DictView> v);      // keys/items 物化（调用方挂根）
// ---------------- memoryview ----
// 1 维 'B' 视图：owner=bytes（只读）|bytearray（可写，导出计数 +1）。调用方保证 owner 已挂根
MemView *pyl_new_memview(VM &vm, Value owner);
// 供 mv_ctor / cast / slice 复用的元素解包（unpack_single）
Value mv_unpack_one(VM &vm, const uint8_t *p, uint8_t fmt, uint32_t itemsize);
// 元素写入（pack_single）：按 fmt 校验并写 *p
void mv_pack_one(VM &vm, uint8_t *p, uint8_t fmt, uint32_t itemsize, Value v);
// 原生格式码 → 元素字节数（0=非原生；cast 校验用；'Zf'/'Zd' 不收——无 complex）
uint32_t mv_itemsize_of(uint8_t fmt);
// ---- memoryview 辅助函数（object.cpp 定义） ----
void mv_check_live(VM &vm, MemView *m);             // released → ValueError（CPython CHECK_RELEASED）
const uint8_t *mv_elem1(MemView *m, int64_t k);     // 1 维第 k 元素地址（k 已在界内）
const uint8_t *mv_flat_addr(MemView *m, int64_t k); // C 序扁平下标 → 元素地址（ND 逐维商余）
uint8_t mv_contig_of(uint8_t ndim, uint32_t itemsize, const int64_t *shape,
                     const int64_t *strides); // CPython init_flags 同型连续位
Value mv_derive(VM &vm, MemView *m, const uint8_t *data, uint32_t len, uint8_t readonly, const int64_t *shape,
                const int64_t *strides); // 派生视图（切片/cast/toreadonly）
// 消费端统一解包（bytes|bytearray|memoryview → 数据指针+字节数）
bool pyl_buffer_view(VM &vm, Value v, const uint8_t **data, uint32_t *len);

// ---------------- thread_shared（进程内共享区 + memoryview 零拷贝视图） ----------------
// 共享区句柄视图构造（object.cpp 实现）：offset/count 以元素为单位（Buffer itemsize=1；
// Array 按型码），step 为元素步长；Queue 拒绝（只能经 reserve/acquire 取槽视图）。
Value pyl_new_shared_view(VM &vm, Value block, uint32_t offset, uint32_t count, int64_t step, uint8_t readonly);
// 字节偏移视图（Queue 槽视图用；相对 block->data 的字节偏移，itemsize=1/'B'）
Value pyl_new_shared_byte_view(VM &vm, Value block, uint64_t byte_off, uint32_t count, uint8_t readonly);
void pyl_thread_shared_region_release(void *region); // 句柄回收：refs--，归零释放 region
void pyl_thread_shared_shutdown(void);               // 进程退出：置关闭标志，唤醒等待者
void rt_register_thread_shared(VM &vm);              // 注册 _thread_shared 原生模块
void rt_register_thread_shared_methods(VM &vm);      // PK_SHARED 方法表登记
void pyl_thread_shared_clear_shutdown(void);         // 全部线程 join 后清除关闭标志（新 VM 周期）
uint64_t pyl_thread_shared_new_owner_token(void);    // 分配进程内唯一 64 位执行上下文 owner token（不复用）
uint64_t pyl_thread_shared_owner_token(VM &vm);      // 取当前执行上下文 owner token（缺失时惰性补发）
bool pyl_thread_shared_getattr(VM &vm, SharedObj *s, Str *name, Value *out); // capacity/kind 等
// SharedMap（thread_shared 轮 SharedMap 扩展）：键/值为 bytes（str 按 UTF-8 自动转换），
// 所有操作在 region 内单自旋锁下完成；数值辅助在锁内解包/回写。
uint64_t pyl_thread_shared_map_count(SharedObj *s); // entry_count（加锁快照）
Value pyl_thread_shared_map_get(VM &vm, Value block, Value key, Value def, bool has_def);
void pyl_thread_shared_map_set(VM &vm, Value block, Value key, Value value);
bool pyl_thread_shared_map_del(VM &vm, Value block, Value key);
bool pyl_thread_shared_map_contains(VM &vm, Value block, Value key);

uint64_t pyl_hash(VM &vm, Value v);
// object.__hash__ 的身份哈希：指针对象取稳定身份号，立即数走纯值哈希；不经过 __hash__ 分派。
uint64_t pyl_identity_hash(VM &vm, Value v);
// ============ B 轨写回：重入调用族的结果写回收进被调函数 ============
// 背景：元方法/property/__iter__ 等用户代码重入可触发 stack_grow 搬栈——调用方的缓存
// base（解释器循环唯一内部指针）跨调用即陈旧。
#define PYL_NO_SLOT 0xFFFFFFFFu
#define PYL_WB(vm, dst, val)                                                                                           \
    do {                                                                                                               \
        if ((dst) != PYL_NO_SLOT)                                                                                      \
            (vm).co->ci->base[dst] = (val);                                                                            \
    } while (0)
bool pyl_eq(VM &vm, Value a, Value b);               // Python ==
bool pyl_ne(VM &vm, Value a, Value b);               // Python !=（__ne__ 优先，回落 !pyl_eq）
bool pyl_eq(VM &vm, Value a, Value b, uint32_t dst); // B 轨：结果写 ci->base[dst]
bool pyl_ne(VM &vm, Value a, Value b, uint32_t dst);
// cmpop（dst 重载的 bool 映射，Lua luaT_order 同型收编）
int pyl_cmp(VM &vm, Value a, Value b, uint8_t cmpop = 0);
bool pyl_set_subset(VM &vm, Value a, Value b); // a ⊆ b（集合偏序；两侧须是 T_SET）
Value pyl_payload(VM &vm, Value v, uint8_t kind);
int pyl_cmp(VM &vm, Value a, Value b, uint32_t dst, uint8_t cmpop); // B 轨
PrimKind pyl_prim_kind(VM &vm, Value v);
// 元类判定：类的 MRO 里含 type（type 自身除外——它由内建构造入口接住；object 的 MRO 不含 type）。
bool type_is_meta(VM &vm, Type *t);
Value type_find_attr(VM &vm, Type *t, Str *name); // mro 顺序类属性查找，未命中 VAL_UNDEF
// ---- 对象布局 shape（item 2）----
Shape *shape_root_for(VM &vm, Type *t);                                    // 类空布局根（惰性建）
Shape *shape_child(VM &vm, Shape *base, Str *key, uint32_t *slot_out);     // 转移/共享；nullptr=超限（调用方物化）
int32_t shape_find_slot(Shape *s, Str *name);                              // 沿父链查键 → 槽下标；-1=无
void pyl_inst_materialize(VM &vm, Value obj);                              // 快速模式 → 字典模式（幂等；含 barrier）
bool pyl_inst_attr_get(VM &vm, Value obj, Str *name, Value *out);          // 实例自有属性（attrs 或 shape 槽）
bool pyl_inst_attr_get_internal(VM &vm, Value obj, Str *name, Value *out); // 元数据读：不跑用户键回调
// type.__getattribute__ / __setattr__ 对类对象的默认实现（typing 轮 3c-4）
Value type_getattr_default(VM &vm, Value cls, Str *name);
void type_setattr_default(VM &vm, Value cls, Str *name, Value v);
void type_delattr_default(VM &vm, Value cls, Str *name);
void pyl_delattr(VM &vm, Value obj, Str *name); // delattr 的兜底入口：类对象（问元类）等
// 实例通用属性写/删（CPython generic setattro 同型）：object.__setattr__/__delattr__ 与
// 类型 MRO 上无自定义 __setattr__/__delattr__ 时的公共落点（property setter / __dict__ / attrs）
void pyl_inst_setattr_generic(VM &vm, Value obj, Str *name, Value v);
void pyl_inst_delattr_generic(VM &vm, Value obj, Str *name);
bool pyl_type_custom_hook(VM &vm, Type *t, Str *name); // MRO 上自定义了具名实例钩子（object 自带原生不算）
bool pyl_type_has_custom_setattr(VM &vm, Type *t);
bool pyl_type_has_custom_delattr(VM &vm, Type *t);
bool pyl_type_has_custom_getattribute(VM &vm, Type *t); // MRO 上有 object 之外的 __getattribute__
bool pyl_type_has_finalizer(VM &vm, Type *t);           // MRO 上有 __del__（GC 终结预扫快判）
// 通用描述符能力位（TF_HAS_GET/SET/DELETE）：T_WRAPPER 原生三件套 + 脚本类实例（含 property/
// classmethod/staticmethod 子类）按其类型标志；非描述符返回 0。属性读/写/删路径共用（P4 统一）。
uint32_t pyl_descr_kind(VM &vm, Value v);
// 取/填 (owner type, name) 的描述符目标缓存：描述符返回 true 并给出 descr/get_fn/kind 位；
// 非描述符返回 false。缓存按 vm.type_dict_epoch 失效。
bool pyl_descr_cache_get(VM &vm, Type *t, Str *name, Value *descr, Value *get_fn, Value *set_fn, Value *del_fn,
                         uint32_t *kind);
// 已取得 __set__ 目标的数据描述符写（SETFIELD kind13 热路径；异常原样上抛）
void pyl_descr_set_call_fn(VM &vm, Value descr, Value fn, Value obj, Value v);
// CPython _PyObject_LookupSpecial 同型：沿 type(self) 的 MRO 查 name（不看实例字典），
// 结果按描述符/普通函数绑定到 self；未命中返回 VAL_UNDEF。用于 __set_name__ 等类创建钩子。
Value pyl_lookup_special(VM &vm, Value self, Str *name);
// 三描述符构造（prim_type_call PK_PROPERTY/PK_CLASSMETHOD/PK_STATICMETHOD 承接；pk 取 PrimKind）
Value pyl_descr_construct(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, uint8_t pk);
int pyl_lookup_attr(VM &vm, Value obj, Str *name, Value *raw); // IC 消费：1=方法 2=值 3=慢路径（自身不重入）
// super 代理的“未绑定方法”快查：只处理 obj 常规实例且 MRO 命中原始脚本/native 函数；
// 描述符/可重入路径返回 false 由调用方回落完整 super_getattr。
bool pyl_super_method_lookup(VM &vm, Super *sp, Str *name, Value *fn_out, Value *self_out);
void pyl_prepare_throw(VM &vm, Value exc);                     // 登记 pending + 隐式 __context__，不抛
void exc_link(VM &vm, Value exc, const char *key, Value val); // 挂接 __cause__ / __context__ / __suppress_context__
[[noreturn]] void pyl_throw(VM &vm, Value exc);
int pyl_pcall(VM &vm, Value f, Value *args, uint32_t nargs, Value *out); // 0 ok / 1 err(out=exc)
// 原生保护调用：pyl_pcall 同款落点下运行 fn(vm, ud)——fn 内抛错（分配失败/脚本异常上抛）被本层接住，*out=异常值、返回 1
int pyl_pcall_native(VM &vm, void (*fn)(VM &, void *), void *ud, Value *out);
// 落点收口：供宿主侧"自带保护帧、落点后继续执行"的调用复用 pcall 的状态恢复动作
// （roots_n 收口 / 弹半压帧 / 收缩栈顶；RAII 资源已由 C++ 展开析构）。
// 不消费 vm.err。快照在受保护调用之前取，落点之后调用。
void pyl_land_recover(VM &vm, Coroutine *entry_co, Frame *entry_ci, uint32_t entry_top, uint32_t entry_roots_n,
                      uint32_t pause_depth0, uint32_t addr_root_n0);
bool exc_is(VM &vm, Value exc, ExcKind kind);                         // 异常实例是否属于该内建类别
bool pyl_contains(VM &vm, Value item, Value container);               // item in container
bool pyl_contains(VM &vm, Value item, Value container, uint32_t dst); // B 轨
bool pyl_truthy(VM &vm, Value v);
bool pyl_truthy(VM &vm, Value v, uint32_t dst, bool invert); // B 轨（NOT：invert=true 写反转布尔）
uint64_t pyl_len(VM &vm, Value v);
uint64_t pyl_len(VM &vm, Value v, uint32_t dst); // B 轨：写 pyl_int(len)
Value pyl_len_val(VM &vm, uint64_t n);           // 长度 → 值：≤ INT64_MAX 给 int，否则升 bigint

Value pyl_getattr(VM &vm, Value obj, Str *name);               // 含方法绑定/property
Value pyl_getattr(VM &vm, Value obj, Str *name, uint32_t dst); // B 轨
// object.__getattribute__(obj, name) 默认语义：完整描述符协议，但不回落 __getattr__
Value pyl_getattr_default(VM &vm, Value obj, Str *name);
// 全吞读取（??. / getattr 三参）：命中返回 true 并写 *out
bool pyl_trygetattr(VM &vm, Value obj, Str *name, Value *out);
bool pyl_trygetitem(VM &vm, Value obj, Value key, Value *out);
bool pyl_trygetattr(VM &vm, Value obj, Str *name, Value *out, uint32_t dst); // B 轨：ok?out:None
bool pyl_trygetitem(VM &vm, Value obj, Value key, Value *out, uint32_t dst);
void pyl_setattr(VM &vm, Value obj, Str *name, Value v);
Value pyl_getitem(VM &vm, Value obj, Value key);
Value pyl_getitem(VM &vm, Value obj, Value key, uint32_t dst); // B 轨
void pyl_setitem(VM &vm, Value obj, Value key, Value v);
void pyl_delitem(VM &vm, Value obj, Value key);

Value pyl_getiter(VM &vm, Value v);                // 迭代器/可迭代对象
bool pyl_iternext(VM &vm, Value iter, Value *out); // false=耗尽；实例 __next__ 经此调用
// 内建容器迭代器快路（T_ITER 源为 list/tuple/str/bytes/bytearray/range）：
// 判定可快路 / 单步推进（1=产出，0=耗尽；不执行用户代码、不触发 GC）。
bool pyl_iter_fast_builtin(Value iter);
int pyl_iter_fast_step(VM &vm, Value iter, Value *out);
bool pyl_is_builtin_ord(Value v); // v 是内建 ord 原生函数（map(ord, str) 特化用）
// yield from 单步委托：返回 1=产出（*out 为产出值），0=子耗尽（*out 为子 return 值/NONE）；
// 子异常以 pyl_throw 抛出（由外层 try handler 处理）。it 来自脚本寄存器根。
int pyl_yield_from_step(VM &vm, Value it, Value sendv, Value *out);
// 惰性原生迭代器单步推进——定义在 runtime.cpp（用ScratchMem/pyl_pcall）。
bool natiter_next(VM &vm, Value self, Value *out);
// 原生迭代器构造（NatIter；_itertools 内核共用）与 kind>=8 的步进分派。
Value pyl_natiter_new(VM &vm, uint8_t kind, uint8_t strict, Value fn, Value sentinel, int32_t n, const Value *its,
                      int64_t aux = 0);
bool itertools_natiter_next(VM &vm, Value self, Value *out);
Value pyl_getiter(VM &vm, Value v, uint32_t dst);                // B 轨
bool pyl_iternext(VM &vm, Value iter, Value *out, uint32_t dst); // B 轨：命中写 out

Str *pyl_repr(VM &vm, Value v);
Str *pyl_strvalue(VM &vm, Value v);         // str
const char *pyl_type_name(VM &vm, Value v); // 临时缓冲，立即使用

Value pyl_call(VM &vm, Value f, Value *args, uint32_t nargs); // 通用调用（native/脚本）
Value pyl_call_kw(VM &vm, Value f, Value *args, uint32_t nargs, Handle<Dict> kw);
int pyl_call_status(VM &vm, Value f, Value *args, uint32_t nargs, Handle<Dict> kw, Value *out);
Value pyl_make_module_fn(VM &vm, Proto *p,
                         Handle<Dict> env); // 模块顶层闭包：proto 包 0 号 upvalue=env 的零参函数（eval/exec/REPL 同型）
// 容错 UTF-8 解码唯一实现（object.cpp 的 str 码点口径与 codec.cpp 的 pyl_utf8_get 共用）：
// 非法/截断/坏续字节/孤立续字节/0xF5+ 前导 → U+FFFD 且 adv=1；
// 超长编码（含 0xC0/0xC1 前导）/代理项/>U+10FFFF → U+FFFD 且 adv=need（按整序列前进）。
inline uint32_t pyl_utf8_decode_tolerant(const char *p, const char *end, uint32_t *adv) {
    const unsigned char c = (unsigned char)p[0];
    if (c < 0x80) {
        *adv = 1;
        return c;
    }
    if (c >= 0xF5) {
        *adv = 1;
        return 0xFFFD;
    }
    const uint32_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
    const size_t avail = end > p ? (size_t)(end - p) : 0;
    if (need == 1 || avail < need) {
        *adv = 1;
        return 0xFFFD;
    }
    uint32_t cp = c & (0xFFu >> (need + 1));
    for (uint32_t i = 1; i < need; i++) {
        const unsigned char cc = (unsigned char)p[i];
        if ((cc & 0xC0) != 0x80) {
            *adv = 1;
            return 0xFFFD;
        }
        cp = (cp << 6) | (cc & 0x3F);
    }
    static const uint32_t kMin[5] = {0, 0, 0x80u, 0x800u, 0x10000u};
    if (cp < kMin[need] || (cp >= 0xD800u && cp <= 0xDFFFu) || cp > 0x10FFFFu) {
        *adv = need;
        return 0xFFFD;
    }
    *adv = need;
    return cp;
}
uint32_t pyl_utf8_get(const uint8_t *p, uint32_t avail,
                      uint32_t *adv); // 容错解码包装（codec.cpp；底层同 pyl_utf8_decode_tolerant）
// 码点 → UTF-8（1-4 字节，返回字节数）。
inline uint32_t pyl_utf8_enc(char *buf, uint32_t cp) {
    if (cp < 0x80) {
        buf[0] = (char)cp;
        return 1;
    }
    if (cp < 0x800) {
        buf[0] = (char)(0xC0 | (cp >> 6));
        buf[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if (cp < 0x10000) {
        buf[0] = (char)(0xE0 | (cp >> 12));
        buf[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        buf[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    buf[0] = (char)(0xF0 | (cp >> 18));
    buf[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    buf[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
    buf[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}
// 十六进制小工具（全仓 hexval×6 份/表×5 张的唯一实身；bigint/serialize/methods/base64/lexer/regex 共用）
inline constexpr char PYL_HEX_LC[17] = "0123456789abcdef"; // 值→小写字符
inline constexpr char PYL_HEX_UC[17] = "0123456789ABCDEF"; // 值→大写字符（base64.b16 输出恒大写）
inline int pyl_hexval(int c) {                             // 字符→值；非法返回 -1
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}
Value pyl_type_of(VM &vm, Value v);
Value pyl_create_class_call(
    VM &vm, uint32_t args_base, int nargs,
    Handle<Dict> kw); // type(name, bases, dict, **kwds) 三参建类（__create_class__ 同体；可重入）
// 调用元类 = 建类：meta 是被直接调用的元类（M('C',, {})）——它的身份参与元类推导，新类的元类即它
Value pyl_create_class_as(VM &vm, Value meta, uint32_t args_base, int nargs, Handle<Dict> kw);
[[noreturn]] void pyl_throw(VM &vm, Value exc);
void pyl_set_pending_error(VM &vm, Value exc); // 非抛出投递（C 插件边界用）
[[noreturn]] void pyl_error(VM &vm, ExcKind kind, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
// 非抛出错误：登记 err/err_pending 后返回 VAL_UNDEF；调用方须立即向上返回错误状态，
// VM 调用点在 native/precall 返回后检查 vm.err_pending 统一落点。
Value pyl_error_soft(VM &vm, ExcKind kind, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
// 预置 MemoryError 单例直抛
[[noreturn]] void pyl_throw_oom(VM &vm, size_t size);
// 关键区禁 GC：disable 计数加一
void pyl_gc_disable(VM &vm);
void pyl_gc_enable(VM &vm);
bool pyl_gc_is_disabled(const VM &vm);
// 落点所在帧的出口断言（APICHECK 档）：本层之下不该还有没析构的 GcPause 守卫。
inline void pyl_gc_pause_exit_check(VM &vm, uint32_t depth0, const char *where) {
#ifdef PYLUA_APICHECK
    if (vm.pause_n != depth0) {
        fprintf(stderr, "[apicheck] %s: 禁 GC 守卫析构残留（%u 项，进入时 %u）\n", where, vm.pause_n, depth0);
        abort();
    }
#else
    (void)vm;
    (void)depth0;
    (void)where;
#endif
}
Value pyl_make_exc(VM &vm, ExcKind kind, const char *msg);
[[noreturn]] void pyl_throw_system_exit(VM &vm, Value *args, uint32_t nargs);
// OSError 带 errno 抛出
[[noreturn]] void pyl_os_error(VM &vm, int eno, Str *filename = nullptr);
Value pyl_resume(VM &vm, Coroutine *co, Value arg, bool *errored);
Coroutine *pyl_new_coroutine_tmp(VM &vm, Value func, Handle<List> args);
bool pyl_fiber_ctx_init_main(VM &vm);
void pyl_fiber_ctx_destroy_main(VM &vm);
void rt_fiber_green_destroy(VM &vm);
void pyl_fiber_count_release(VM &vm, Coroutine *co);
void pyl_event_register(VM &vm, Coroutine *co);
void pyl_event_unregister(VM &vm, Coroutine *co);
void pyl_event_destroy(VM &vm);
bool pyl_event_has_pending(VM &vm);
int pyl_event_dispatch(VM &vm);
bool pyl_event_post_raw(VM &vm, uint64_t target_id, uint32_t target_gen, uint8_t type, uint64_t a,
                        uint64_t b, uint64_t wait_token);
Native *pyl_reg_blocking_native(VM &vm, Handle<Dict> target, const char *name, BlockingNativeFn fn,
                                uint32_t flags = 0x08u);
Value pyl_native_invoke(VM &vm, Native *n, uint32_t args_base, int nargs, Handle<Dict> kw);
int pyl_blocking_poll(VM &vm, uint64_t task_id, uint64_t *out, int *err);
int pyl_blocking_run_sync(VM &vm, int (*fn)(void *), void *ud, int *err);
void pyl_blocking_destroy(VM &vm);
// Fiber 协作等待（内部 / 插件 ABI slot）：返回值与错误码见 host/pylua_ext.h 的 PYL_FIBER_WAIT_ERR_*。
// >0=就绪位（1 可读 / 2 可写），0=超时，-1=失败（*err 置错误码）。
// *err==ABORTED 时表示被取消/异常唤醒且 vm 已置 pending 异常，调用方应立即返回待宿主重抛。
int pyl_fiber_event_wait(VM &vm, intptr_t fd, uint32_t mask, double timeout_s, int *err);
int pyl_fiber_external_wait(VM &vm, double timeout_s, int *err);
void pyl_fiber_executor_destroy(VM &vm); // Fiber 执行器：停止/join workers，释放队列与唤醒引用
void rt_register_fiber_executor(VM &vm);
void pyl_blocking_set_queue_limit(VM &vm, uint64_t limit);
void pyl_gen_close_for_gc(VM &vm, Coroutine *co); // GC 终结：执行 finally（静默吞异常）
void co_finalize_dead(VM &vm, Coroutine *co);
Value pyl_arith(VM &vm, Op op, Value a, Value b);
Value pyl_arith_inplace(VM &vm, Op op, Value a, Value b);
Value pyl_unary(VM &vm, Op op, Value a);
Value pyl_arith(VM &vm, Op op, Value a, Value b, uint32_t dst); // B 轨：算毕写回 ci->base[dst]
Value pyl_arith_inplace(VM &vm, Op op, Value a, Value b, uint32_t dst);
Value pyl_unary(VM &vm, Op op, Value a, uint32_t dst);
int pyl_run_function(VM &vm, Value f); // 0 ok / 1 未捕获（已打印 traceback）

Module *pyl_import_module(VM &vm, Str *name);
bool rt_lazy_register_native_module(VM &vm, Str *name); // 惰性原生模块注册（import.cpp 未命中缓存时调用）
Str *pyl_resolve_import(VM &vm, Str *name);
void pyl_set_script_dir(VM &vm, const char *dir); // import 查找序中的脚本目录（sys.path[0]；per-VM）
void pyl_add_path(VM &vm, const char *dir);
char *pyl_read_file(VM *vm, const char *path, uint32_t *out_len); // 整文件读入（vm 非空：块分配器，调用方 gc_block_free(vm,p,0)；vm 空：malloc，调用方 free；诊断回显共用）
// 路径绝对化（模块 __file__ 用；CPython 3.9+ 同语义）：相对路径按当前目录展开，再做词法规范化
// （os.path.normpath 同型：丢弃 "." 段、".." 抵消、连续分隔符合一；分隔符种类不互换）。
// 已是绝对路径同样规范化；字节直通（不经编码转换）。返回 malloc 缓冲（调用方 free）；path 为空返回 nullptr
char *pyl_abs_path(const char *path);
// pyl_abs_path 的 Str 形态（__file__ 注入用）；path 为空返回 nullptr
Str *pyl_str_abs_path(VM &vm, const char *path);
// 诊断：从文件缓冲提取 1 基第 line 行（去 \r\n，截断至 outcap-1）；成功返回 true
bool pyl_diag_extract_line(const char *buf, uint32_t len, uint32_t line, char *out, uint32_t outcap);
int pyl_run_source(VM &vm, const char *src, uint32_t len, const char *chunkname);
int pyl_run_source_env(VM &vm, const char *src, uint32_t len, const char *chunkname, Handle<Dict> env); // REPL 持久 env
int pyl_run_proto(VM &vm, Proto *p, Handle<Dict> env); // 执行已编译 Proto（.plc）
// 脚本文件入口（同上三者的重载）：另把 file 的绝对路径写入执行环境的 __file__（每次调用按 file 覆写）。
// 无 file 的重载不定义 __file__——-c / REPL / 宿主 run_source 语义（CPython 同）
int pyl_run_source(VM &vm, const char *src, uint32_t len, const char *chunkname, const char *file);
int pyl_run_source_env(VM &vm, const char *src, uint32_t len, const char *chunkname, Handle<Dict> env,
                       const char *file);
int pyl_run_proto(VM &vm, Proto *p, Handle<Dict> env, const char *file);
void pyl_print_exc(VM &vm, Value exc); // 宿主 / CLI 层：按顶层未捕获异常的格式打印已捕获的异常（须在保护调用下）

// 编译 API（compiler/）
Proto *pyl_compile(VM &vm, const char *src, uint32_t len, const char *chunkname, const char *modname,
                   bool allow_top_return = false, bool strip = false);
bool pyl_repl_is_expr(VM &vm, const char *src, uint32_t len, const char *chunkname); // REPL：顶层单表达式判定
void pyl_dump_proto(Proto *p, FILE *f, int indent);                                  // 反汇编
// 字节码寄存器上界：单条指令 / 整段代码触及的最高寄存器 + 1。
int pyl_inst_reg_hi(Instruction inst);
int pyl_code_reg_bound(const Instruction *code, uint32_t n);

// .plc 序列化（compiler/serial.cpp）
#define PYL_PLC_VER_PLAIN                                                                                              \
    28 // v28：新增 MISC_YIELD_FROM（yield from 单步 opcode）；只接受当前版本（明文 v28 / 加密 v29）
#define PYL_PLC_VER_CRYPT 29 // 同步 bump（避免旧版 VM 读取新布局常量）
bool pyl_serialize(VM &vm, Proto *p, const char *path, bool plain = false, bool strip = false);
Proto *pyl_deserialize(VM &vm, const char *path);
Proto *pyl_deserialize_buf(VM &vm, const uint8_t *data, size_t sz, const char *origin);
// .plc 版本号（"PyL\0" 之后的 u32）
uint32_t pyl_plc_version(const uint8_t *data, size_t sz);

int pyl_aio_socket(VM &vm);
int pyl_aio_listen(VM &vm, int port); // 仅环回监听（安全默认）；-1 失败
int pyl_aio_local_port(VM &vm, int fd);
int pyl_aio_connect(VM &vm, int fd, const char *host, int port);  // → token；-1 失败
int pyl_aio_recv(VM &vm, int fd, int maxlen);                     // → token
int pyl_aio_send(VM &vm, int fd, const char *data, uint32_t len); // → token
int pyl_aio_accept(VM &vm, int lfd);                              // → token
void pyl_aio_close(VM &vm, int fd);
size_t pyl_aio_pending(VM &vm);
void pyl_aio_poll_take(VM &vm, int timeout_ms, Handle<List> out); // poll+取事件（tuple 列表）
// Fiber I/O 桥：poll + 执行就绪回调；cb 返回非 0 消费事件、0 保留（留给 asyncio/插件）。
typedef int (*PylAioEventFn)(void *ud, int64_t token, int status, const char *data, uint32_t len);
size_t pyl_aio_poll_events(VM &vm, int timeout_ms, PylAioEventFn cb, void *ud);
// 跨线程唤醒：warm=登记等待前置（owner 线程，保证唤醒通道就绪）
void *pyl_aio_warm(VM &vm);
void *pyl_aio_wake_handle(VM &vm); // 本 VM 的唤醒句柄；未 warm 过返回 nullptr
bool pyl_aio_wake(void *wake_handle);
void pyl_aio_wake_ref(void *wake_handle);
void pyl_aio_wake_unref(void *wake_handle);
void pyl_aio_destroy(VM &vm);

// ---- v6：asyncio 事件桥 ----
int pyl_aio_watch(VM &vm, void *owner, intptr_t fd, uint32_t mask, int64_t token, uint32_t flags);
int pyl_aio_watch_cb(VM &vm, void *owner, intptr_t fd, uint32_t mask, int64_t token, uint32_t flags, pyl_cfun_t fn,
                     void *user, PluginObj *owner_obj = nullptr);
int pyl_aio_unwatch(VM &vm, void *owner, intptr_t fd, uint32_t mask, int64_t token);
int pyl_aio_post(void *wake_handle, void *owner, pyl_cfun_t fn, void *user, pyl_value payload, uint32_t flags);
int pyl_aio_drain_posts(VM &vm); // 返回本次执行的回调数
// GC 标记期枚举 aio_post 队列的 payload（回调只准置灰/改写槽，禁分配/禁 VM api；持 w->m 锁）
void pyl_aio_mark_posts(VM &vm, void (*cb)(void *ud, Value *slot), void *ud);
void pyl_aio_release_owner(VM &vm, void *owner); // GC 回收插件对象：摘登记 + 丢排队回调
int pyl_aio_running(VM &vm);                     // 1 = 事件循环运行中

// 同步（阻塞）socket 底座与 async 族隔离：不经 AioState/IOCP，fd 恒阻塞
int pyl_net_connect(const char *host, int port);          // → fd；-1 失败
int pyl_net_send(int fd, const char *data, uint32_t len); // → 已发字节数；-1 失败
int pyl_net_recv(int fd, char *buf, int maxlen);          // >0 数据；0 对端关闭；-1 错误
void pyl_net_close(int fd);
int pyl_net_listen(const char *host, int port, int *out_port); // → lfd；host ''=全接口
int pyl_net_accept(int lfd);                                   // → conn fd；-1 失败

// threads 模块底座：Lua 式多 universe——每线程独立 VM（vm_create 全隔离），消息传递拷贝语义（serialize 编码字节）。
void pyl_channel_unref(int cid);          // T_CHANNEL GC 回收（refs--；0 → 删除实体）
void pyl_thread_unref(int tid);           // T_THREAD GC 回收（done 且无人 join → 清理）
void pyl_threads_note_vm_destroy(VM &vm); // vm_destroy 前：清除指向该 VM 的等待登记
void pyl_threads_shutdown(bool join_all); // 进程退出：join 非守护线程 / detach 守护线程
void pyl_vm_state_destroy(VM &vm);        // vm_destroy：释放插件私有状态链（在 gc_free_all 之后）
void rt_register_threads(VM &vm);         // natives 注入 threads 模块（模块由 prelude 建立）
void pyl_run_threads_module(VM &vm);      // threads 懒加载（首次 import 时编译+注入；prelude.cpp）

void rt_register_core(VM &vm);
void rt_register_methods(VM &vm);
void rt_register_stdlib(VM &vm);
Value sy_breakpointhook(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw); // breakpoint() 默认钩子

// ---- 调试体系（runtime/monitoring.cpp） ----
void rt_register_monitoring(VM &vm);                                     // sys.monitoring / sys._getframe 等
MonitorState *mon_state(VM &vm);                                         // 懒建 vm.mon
void mon_destroy(VM &vm);                                                // vm_destroy：丢弃监控状态
void mon_proto_free(VM &vm, Proto *p);                                   // gc_free_proto：释放 ProtoMon/dis 位图（块分配器）
// 轻量模板 JIT（src/vm/vm_jit.cpp）：编译/运行/释放。失败/不支持时返回 false，由解释器继续执行。
bool pyl_jit_try_compile(VM &vm, Proto *p, uint32_t entry_pc, uint32_t backedge_pc);
uint32_t pyl_jit_run(VM &vm, Frame *ci, Proto *p);
bool pyl_jit_try_run(VM &vm, Frame *ci, Proto *p, uint32_t entry_pc, uint32_t backedge_pc, uint32_t *next_pc);
void pyl_jit_free_proto(VM &vm, Proto *p);
bool mon_instruction_head(VM &vm, Proto *p, Frame *ci, uint32_t off); // LINE/INSTRUCTION
void mon_py_start(VM &vm, Frame *ci, bool resume);                    // PY_START/PY_RESUME
bool mon_call_event(VM &vm, Proto *p, uint32_t off, Value callable, Value arg0);
bool mon_return_event(VM &vm, Proto *p, uint32_t off, Value value);
bool mon_yield_event(VM &vm, Proto *p, uint32_t off, Value value);
bool mon_branch_event(VM &vm, Proto *p, uint32_t off, uint32_t dest, bool unconditional);
void mon_raise_landing(VM &vm);              // 落点：RAISE/RERAISE
void mon_unwind_frame(VM &vm, Frame *ci); // 帧被异常弹出：PY_UNWIND + 帧失效
void mon_exception_handled(VM &vm, Frame *ci, uint32_t off);
void mon_stop_iteration(VM &vm, Proto *p, uint32_t off, Value value); // FORITER/FORLOOP 耗尽
bool mon_c_events_active(VM &vm);                                     // C_RETURN/C_RAISE 活跃（IC 让路）
Value mon_native_call(VM &vm, Native *native, uint32_t args_base, int nargs, Handle<Dict> kw, Value callable,
                      Proto *p, uint32_t off);
void mon_frame_pop(VM &vm, Frame *ci);      // 正常弹帧：移出帧缓存并失效
void mon_frame_pop_dead(VM &vm, Frame *ci); // 协程回收路径：失效缓存项但不 rehash 字典
                                               // （GC 清扫回调内禁止可抛错的分配）
Value mon_frame_for(VM &vm, Frame *ci, Coroutine *owner = nullptr);
Value mon_frame_at_depth(VM &vm, int64_t depth);
Value mon_code_for(VM &vm, Proto *p);
bool mon_frame_getattr(VM &vm, FrameObj *f, Str *name, Value *out);
bool mon_frame_setattr(VM &vm, FrameObj *f, Str *name, Value v);
Str *mon_frame_repr(VM &vm, FrameObj *f);
// 函数 __code__ 载体（object.cpp；monitoring 的 Code 缓存复用同一构造）
Value pyl_code_from_proto(VM &vm, Proto *p);
Value pyl_ser_dumps(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_ser_loads(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_ser_register(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_ser_registry(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);

// collections / functools 原生类型（collections_native.cpp / functools_native.cpp）
DefaultDict *pyl_new_defaultdict(VM &vm);
Value pyl_dd_construct(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
void pyl_defaultdict_init_args(VM &vm, Value self, uint32_t args_base, int nargs, Handle<Dict> kw);
void pyl_defaultdict_set_factory(VM &vm, Value self, Value factory);
Value pyl_defaultdict_getitem(VM &vm, Value self, Value key);
Value pyl_defaultdict_missing(VM &vm, Value self, Value key);
Str *pyl_defaultdict_repr(VM &vm, Value v);
Value pyl_deque_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_deque_getitem(VM &vm, Value self, Value key);
void pyl_deque_setitem(VM &vm, Value self, Value key, Value val);
void pyl_deque_delitem(VM &vm, Value self, Value key);
Str *pyl_deque_repr(VM &vm, Value v);
Value pyl_partial_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_cmp_to_key_native(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Str *pyl_partial_repr(VM &vm, Value v);

// datetime / timedelta 原生值对象（datetime_core.cpp）
Value pyl_timedelta_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_datetime_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_timedelta_from_us(VM &vm, __int128 us);
Value pyl_datetime_from_fields(VM &vm, int64_t y, int64_t mo, int64_t d, int64_t h, int64_t mi, int64_t s,
                               int64_t us, Value tz, int64_t fold);
Value pyl_datetime_arith(VM &vm, Op op, Value a, Value b);
bool pyl_datetime_eq(VM &vm, Value a, Value b);
int pyl_datetime_cmp(VM &vm, Value a, Value b);
uint64_t pyl_datetime_hash(VM &vm, Value v);
bool pyl_datetime_truthy(VM &vm, Value v);
Str *pyl_datetime_repr(VM &vm, Value v);
Str *pyl_datetime_str(VM &vm, Value v);
Str *pyl_timedelta_repr(VM &vm, Value v);
Str *pyl_timedelta_str(VM &vm, Value v);
bool pyl_dt_getattr(VM &vm, Value obj, Str *name, Value *out);
bool pyl_dt_mk_t(VM &vm, Value obj, Value *out);
void rt_register_datetime_native(VM &vm);
// io.StringIO / io.BytesIO 原生缓冲（io_native.cpp）
Value pyl_stringio_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
Value pyl_bytesio_new(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw);
bool pyl_io_getattr(VM &vm, Value obj, Str *name, Value *out);
bool pyl_io_next_line(VM &vm, Value obj, Value *line);
void rt_register_io_native(VM &vm);
Value pyl_timedelta_abs(VM &vm, Value v);
Value pyl_timedelta_neg(VM &vm, Value v);
// 内部字节入口（不进脚本 API）：编码缓冲所有权交调用方（malloc/free）；loads 直接解析外部字节。
bool pyl_ser_dumps_buf(VM &vm, Value v, char **p, uint32_t *n);
Value pyl_ser_loads_buf(VM &vm, const char *p, uint32_t n, Handle<Dict> classes);
void rt_register_re(VM &vm);                                      // re 模块（regex.cpp）
void *pyl_dylib_open(const char *path, char *errbuf, int errcap); // → LibCtx；失败 nullptr+errbuf
void *pyl_dylib_sym(void *lib, const char *sym);                  // → 符号地址；失败 nullptr
void rt_register_loadlib(VM &vm); // loadlib 内建 + 插件入口包装助手（runtime/loadlib.cpp）
// import .pil 分支共用：把已解析的插件入口符号包成可调用 Native（ExtFn 盒随 Native 回收）
Value pyl_ext_wrap_entry(VM &vm, void *fn, void *user, const char *name);
// C ABI 表实例（v5 = v1 表尾追加 v2–v5 槽；runtime/loadlib.cpp 定义；object.cpp T_PLUGIN 分发共用）
extern const pyl_ApiV1 pyl_ext_api_v1;
// ---- ABI v5：插件对象类型/属性/GC ----
// hooks->flags 是否置了 PYL_OBJ_ALLOW_ATTRS（旧 v4 表 struct_size 尚未覆盖 flags → 恒 false）
inline bool plugin_allows_attrs(const pyl_obj_hooks *hk) {
    return hk && PYL_OBJ_HAS(hk, flags) && (hk->flags & PYL_OBJ_ALLOW_ATTRS) != 0;
}
Type *pyl_plugin_type(VM &vm, const pyl_obj_hooks *hooks); // 懒建/命中 per-VM 类型缓存（runtime.cpp）
void pyl_plugin_types_destroy(VM &vm);                     // vm_destroy：释放缓存节点（Type 随 GC）
void gc_barrier_value(VM &vm, Value v);                    // 插件 barrier 槽：增量 major 把新值置灰
// 插件 __call__ 钩子分发：设置/恢复 ext 帧上下文，异常在本地保护帧恢复后重抛（vm.cpp precall）
Value pyl_ext_plugin_call(VM &vm, PluginObj *po, uint32_t args_base, int nargs, Handle<Dict> kw);
// ABI v8 钩子桥：内部 Value ↔ 句柄转换、临时帧建立/回收、ext_self 设置/恢复。
Value pyl_ext_hook_getattr(VM &vm, PluginObj *po, Str *name, int *err);
int pyl_ext_hook_setattr(VM &vm, PluginObj *po, Str *name, Value v);
Value pyl_ext_hook_getitem(VM &vm, PluginObj *po, Value key, int *err);
int pyl_ext_hook_contains(VM &vm, PluginObj *po, Value item, int *err);
int pyl_ext_hook_iter(VM &vm, PluginObj *po, Value *out);
int pyl_ext_hook_next(VM &vm, PluginObj *po, Value *out);
int64_t pyl_ext_hook_len(VM &vm, PluginObj *po, int *err);
Value pyl_ext_hook_repr(VM &vm, PluginObj *po, int *err);
int pyl_ext_hook_setitem(VM &vm, PluginObj *po, Value key, Value val);
int pyl_ext_hook_delitem(VM &vm, PluginObj *po, Value key);
int pyl_ext_hook_delattr(VM &vm, PluginObj *po, Str *name);
Value pyl_ext_hook_str(VM &vm, PluginObj *po, int *err);
int pyl_ext_hook_bool(VM &vm, PluginObj *po, int *err);
int pyl_ext_hook_equal(VM &vm, PluginObj *po, Value other, int *err);
uint64_t pyl_ext_hook_hash(VM &vm, PluginObj *po, int *err);
int pyl_ext_hook_buffer(VM &vm, PluginObj *po, pyl_buffer_info *out);
Value pyl_ext_make_ctx_method(VM &vm, PluginObj *po, bool is_exit);
char *pyl_zip_read_entry(VM &vm, const char *zip_path, const char *entry, uint32_t *out_len);
bool pyl_zip_locate(VM &vm, const char *zip_path, const char *entry);
char *pyl_zip_extract(VM &vm, const char *zip_path, const char *entry); // 返回真实路径（malloc）
void pyl_zip_destroy(VM &vm);                                           // vm_destroy：读者 end + 落魄写态 finalize
void rt_register_zip(VM &vm);          // zipfile 底座 natives（__zip_* / __zipw_*；core/zip.cpp）
void rt_register_zlib(VM &vm);         // zlib 模块（runtime/zlib_mod.cpp）
void rt_register_decimal_core(VM &vm); // _decimal 模块（decimal 核心原语；runtime/decimal_mod.cpp）
void rt_run_prelude(VM &vm);
void pyl_load_stdlib(VM &vm);
// 懒载内嵌回退：embed 构建下LAZY 名单模块无磁盘文件也可 import；非 embed 构建恒 nullptr
Module *pyl_import_embedded(VM &vm, const char *stem);
void pyl_set_argv(VM &vm, int argc, char **argv);
Value native_register_module(VM &vm, const char *modname); // 返回 Module，往其 globals 塞函数

// number↔string（core/strconv.cpp）
Str *int_to_str(VM &vm, int64_t i);
Str *dbl_repr(VM &vm, double d);
uint32_t dbl_repr_to(char *buf, double d);                  // 最少 64 字节缓冲；写入最短往返 repr，返回长度（不分配）
uint32_t pyl_i64_to_dec_buf(char *out, int64_t i);          // 最少 24 字节缓冲；快速十进制整数（含负号），返回长度
bool str_to_int64(const char *s, uint32_t n, int64_t *out); // 十进制整数
bool str_to_double(VM &vm, const char *s, uint32_t n, double *out); // 长输入的去下划线缓冲走块分配器
// locale 无关的 strtod：宿主 setlocale 后 '.' 可能不再是小数点（如德/法 locale），
// 直接用 strtod 会把 "1.5" 静默解析成 1。要求整串被消费（词法字面量/PLC/float() 同口径）。
bool str_to_double_l10n(const char *s, double *out);
bool num_underscores_ok(const char *s, uint32_t n, int base); // 数字串下划线位置：只能夹在两个数字之间

// format 精简规格（core/strconv.cpp）：[[fill]align][width][.prec][type]
Str *format_value(VM &vm, Value v, Str *spec);
// printf 风格 "fmt % ..."（%s %r %d %i %f %g %e %x %X %o %c %%，含宽/精度/对齐）
Str *str_percent_format(VM &vm, Str *fmt, Value rhs);

// ---------------- GC pin：native 内新建对象的临时根 ----------------
// native（构造器/内置函数）在 C 局部新建容器后
void stack_ensure(VM &vm, Coroutine *co, uint32_t need);
void stack_shrink_memory(VM &vm, Coroutine *co);
// 预留虚拟地址栈（item 6）：os_out=1 时栈永不搬移（grow=commit）；失败返回 nullptr 由调用方回退 alloc_fn。
Value *stack_reserve(VM &vm, uint32_t want, uint32_t *size_out, uint8_t *os_out);
void stack_release(VM &vm, Value *p, uint32_t size, uint8_t os);
// 裸缓冲属主（pyl_read_file / pyl_zip_read_entry / pyl_zip_extract 等的返回值）：
// 依赖标准 C++ RAII（~RawBufOwner()）在异常展开/作用域退出时确定性释放；正常出口必须先释放再置空 p。
// vm 非空：缓冲来自块分配器（gc_block_free(vm, p, 0)）；vm 空：malloc 缓冲（free(p)）。
struct RawBufOwner {
    char *p = nullptr;
    VM *vm = nullptr;
    ~RawBufOwner() {
        if (vm)
            gc_block_free(*vm, p, 0);
        else
            free(p);
    }
};
void *pyl_realloc_checked(VM &vm, void *p, size_t oldsz, size_t newsz);
// 栈顶收缩：[new_top, old_top) 槽清 VAL_NONE。栈收缩=槽死亡契约：不清则帧间残留死值在后续深调用把 top
// 推回时落入根扫描区，mark 已回收对象 → UAF 写。
inline void stack_shrink_top(Coroutine *co, uint32_t new_top) {
    uint32_t old = co->vs.top;
#ifdef PYLUA_APICHECK
    if (new_top > co->vs.size) { // 栈协议 APICHECK（Lua -DLUA_USE_APICHECK 同型）
        fprintf(stderr, "[apicheck] shrink_top 越界: %u > stacksize %u\n", new_top, co->vs.size);
        abort();
    }
#endif
    if (new_top < old) {
        co->vs.top = new_top;
        for (uint32_t i = new_top; i < old; i++)
            co->vs.slots[i] = VAL_NONE;
    } else if (new_top > old) {
        co->vs.top = new_top; // 语义完整性：入帧 bump 仍允许（不常用）
        if (new_top > co->vs.dead_wm)
            co->vs.dead_wm = new_top; // 只抬不降：不把未清写区误标成清水区（审计-11 M3）
    }
}
// 栈顶抬升契约：活窗 [0, stack_top) 恒为已初始化值。cleared_from = 调用方合法写入终点（调用约定实参寄存器位于 maxstack
// 之外、先写后抬——[old_top, cleared_from) 是实参不得清）；[max(old_top, cleared_from), new_top) 统一清 VAL_NONE
// 后抬升。一切抬升点必须经此入口：旧分散 bump 曾把未写槽圈进活窗 → 根扫描标记旧帧残留 → 滞后 UAF（栈协议洞族，16:500
// 真身）
inline void stack_raise_top(Coroutine *co, uint32_t new_top, uint32_t cleared_from) {
    if (new_top <= co->vs.top)
        return;
#ifdef PYLUA_APICHECK
    if (new_top > co->vs.size || cleared_from > new_top || co->vs.dead_wm < co->vs.top) {
        fprintf(stderr, "[apicheck] raise 契约违规: %u->%u cf=%u wm=%u size=%u\n", co->vs.top, new_top, cleared_from,
                co->vs.dead_wm, co->vs.size);
        abort();
    }
#endif
    uint32_t from = cleared_from > co->vs.top ? cleared_from : co->vs.top;
    for (uint32_t i = from; i < new_top; i++)
        co->vs.slots[i] = VAL_NONE;
    co->vs.top = new_top;
    // [old_top, cleared_from) 为调用方实参区（已写=可能脏）：只抬不降水位（审计-11 M3）
    if (new_top > co->vs.dead_wm)
        co->vs.dead_wm = new_top;
}
inline uint32_t gc_pin(VM &vm, Value v) {
    Coroutine *co = vm.co;
    if (co->roots_n == co->roots_cap) {
        if (co->roots_cap >= 0x40000000u)
            pyl_throw_oom(vm, (size_t)co->roots_cap * sizeof(Value));
        uint32_t nc = co->roots_cap ? co->roots_cap * 2 : 64;
        co->roots = (Value *)gc_block_grow_checked(vm, co->roots, (size_t)co->roots_cap * sizeof(Value),
                                                   (size_t)nc * sizeof(Value));
        co->roots_cap = nc;
    }
    uint32_t slot = co->roots_n++;
    co->roots[slot] = v;
    return slot;
}
inline void gc_unpin_at(Coroutine *co, uint32_t slot) {
#ifdef PYLUA_APICHECK
    if (slot >= co->roots_n) { // 陈旧 / 越界句柄：错 unpin 致命
        fprintf(stderr, "[apicheck] gc_unpin: 句柄越界或陈旧 slot=%u n=%u\n", slot, co->roots_n);
        abort();
    }
#endif
    co->roots[slot] = VAL_NONE;
    if (co->roots_n == slot + 1)
        co->roots_n = slot;
}
inline void gc_unpin(VM &vm, uint32_t slot) { gc_unpin_at(vm.co, slot); }

// ============ 地址锚根（Root<Value> 地址锚态底层）============
// Root<Value>(RootLocalTag, vm, local) 直接持有“局部变量地址”，GC 根扫描对该地址执行
// gc_mark_value，局部量本身随搬迁更新。单线程 VM：侵入链 + 计数水位，无原子/无锁。
// 链节点 AddrRootNode 是 POD；调度循环用裸 AddrRootNode + addr_root_attach/detach——
// 正常出口显式摘链，展开出口按水位批量摘除。
// 挂在当前 Coroutine 上（per-Coroutine 隔离，避免 stackful Fiber 挂起/切换/回收时水位错乱或悬垂）。
struct AddrRootNode {
    Coroutine *co;
    Value *p;
    AddrRootNode *prev;
    AddrRootNode *next;
    bool linked;
};
inline Coroutine *pyl_addr_root_co(VM &vm) { return vm.co ? vm.co : &vm.main_co; }
inline uint32_t pyl_addr_root_depth(const VM &vm) {
    const Coroutine *co = vm.co ? vm.co : &vm.main_co;
    return co->addr_root_n;
}
inline void addr_root_attach(VM &v, AddrRootNode &n, Value &local) {
    Coroutine *co = pyl_addr_root_co(v);
    n.co = co;
    n.p = &local;
    n.prev = nullptr;
    n.next = co->addr_roots;
    n.linked = true;
    if (n.next)
        n.next->prev = &n;
    co->addr_roots = &n;
    co->addr_root_n++;
}
inline void addr_root_detach(AddrRootNode &n) {
    if (!n.linked)
        return;
    Coroutine *co = n.co;
    if (n.prev)
        n.prev->next = n.next;
    else if (co->addr_roots == &n)
        co->addr_roots = n.next;
    if (n.next)
        n.next->prev = n.prev;
    n.prev = n.next = nullptr;
    n.p = nullptr;
    n.linked = false;
    if (co->addr_root_n)
        co->addr_root_n--;
}
// 落点水位：入口记 count；落点把被抛弃帧里的地址锚根批量摘除（不跑析构）。
inline void pyl_addr_root_land_co(Coroutine *co, uint32_t mark) {
    if (!co)
        return;
#ifdef PYLUA_APICHECK
    if (co->addr_root_n < mark) {
        fprintf(stderr, "[apicheck] Root<Value> 地址锚水位倒挂: n=%u < mark=%u\n", co->addr_root_n, mark);
        abort();
    }
#endif
    while (co->addr_root_n > mark && co->addr_roots) {
        AddrRootNode *n = co->addr_roots;
        co->addr_roots = n->next;
        if (co->addr_roots)
            co->addr_roots->prev = nullptr;
        n->prev = n->next = nullptr;
        n->p = nullptr;
        n->linked = false;
        co->addr_root_n--;
    }
}
inline void pyl_addr_root_land(VM &vm, uint32_t mark) {
    pyl_addr_root_land_co(pyl_addr_root_co(vm), mark);
}
// StrBuf 的 RAII 守卫：析构确定性释放缓冲（finish() 已清 p，free_buf 幂等），
// 正常出口与异常展开都无需手工清理链。
struct SbGuard {
    VM &vm;
    StrBuf *sb;
    SbGuard(VM &vm_, StrBuf &s) : vm(vm_), sb(&s) {}
    ~SbGuard() { sb->free_buf(vm); }
    SbGuard(const SbGuard &) = delete;
    SbGuard &operator=(const SbGuard &) = delete;
};
// RootScope 水位：roots 数组的精确上界。批量 pin 一次性回收，LIFO 配对。
inline uint32_t gc_pin_frame(VM &vm) { return vm.co->roots_n; }
inline void gc_unpin_frame(VM &vm, uint32_t frame) {
    Coroutine *co = vm.co;
    // 水位只能回收、不能回抬；截断时清空 [frame, roots_n) 防陈旧 Value 留槽。
    if (frame >= co->roots_n)
        return;
    for (uint32_t i = frame; i < co->roots_n; i++)
        co->roots[i] = VAL_NONE;
    co->roots_n = frame;
}

// ============ 作用域根（精确根）============
// native/host 的唯一临时根机制：所有跨 safepoint 的活值必须进入 roots[0, roots_n)。
struct RootScope {
    // 可变槽句柄：只在所属作用域内有效（出作用域即失效；无代际校验——它不跨函数传递）。
    struct Slot {
        uint32_t idx;
    };
    VM &vm;
    Coroutine *co;
    uint32_t wm;
    explicit RootScope(VM &vm_) : vm(vm_), co(vm_.co), wm(co->roots_n) {}
    ~RootScope() {
#ifdef PYLUA_APICHECK
        if (vm.co != co || co->roots_n < wm) { // 协程被切换 / 水位被压到作用域入口之下
            fprintf(stderr, "[apicheck] RootScope 析构: vm.co 变更或水位倒挂 (roots %u < %u)\n", co->roots_n, wm);
            abort();
        }
#endif
        uint32_t n = co->roots_n;
        if (n > wm) {
            for (uint32_t i = wm; i < n; i++)
                co->roots[i] = VAL_NONE;
            co->roots_n = wm;
        }
    }
    RootScope(const RootScope &) = delete;
    RootScope &operator=(const RootScope &) = delete;
    // 不提供返回原值的 keep。
    //   pin(v)            —— 只挂根、不返回；用于“钉住即可、后续不再取旧值”的现场。
    //   slot(v)/get(s)    —— 会换值的槽；可搬对象一律走这条。
    //   keep_nonmoving(p) —— 仅限结构性非移动类型（Type/Proto/Module/Coroutine/...），
    //                        返回原指针；可搬类型没有重载，误用即编译失败。
    void pin(Value v) { gc_pin(vm, v); }
    Slot slot(Value v) { return Slot{gc_pin(vm, v)}; }  // 可变槽（累加器 / 当前元素）
    void set(Slot s, Value v) { co->roots[s.idx] = v; } // 换值不换槽
    [[nodiscard]] Value get(Slot s) const { return co->roots[s.idx]; }
#define PYL_KEEP_NONMOVING(T)                                                                                          \
    T *keep_nonmoving(T *p) {                                                                                          \
        if (p)                                                                                                         \
            gc_pin(vm, v_ptrv(p));                                                                                     \
        return p;                                                                                                      \
    }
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
    PYL_KEEP_NONMOVING(Channel)
    PYL_KEEP_NONMOVING(ThreadH)
    PYL_KEEP_NONMOVING(WeakRef)
    PYL_KEEP_NONMOVING(PluginObj)
    PYL_KEEP_NONMOVING(Shape)
    PYL_KEEP_NONMOVING(Native)
    PYL_KEEP_NONMOVING(Upvalue)
    PYL_KEEP_NONMOVING(LruCache)
    PYL_KEEP_NONMOVING(SharedObj)
#undef PYL_KEEP_NONMOVING
};

// ============ NoGCGuard / typed Root<T> / Handle<T> ============
// 把“解包裸指针”变成必须出示令牌的显式动作。
// Release 下 NoGCGuard 为空类；APICHECK 下维护 vm.no_gc_depth，GC/重入入口断言为 0。
struct NoGCGuard {
#ifdef PYLUA_APICHECK
    VM &vm;
    explicit NoGCGuard(VM &vm_) : vm(vm_) {
        ++vm.no_gc_depth;
        if (vm.gc.heap)
            vm.gc.heap->enter_no_gc();
    }
    ~NoGCGuard() {
        if (vm.no_gc_depth)
            --vm.no_gc_depth;
        if (vm.gc.heap)
            vm.gc.heap->leave_no_gc();
    }
    NoGCGuard(const NoGCGuard &) = delete;
    NoGCGuard &operator=(const NoGCGuard &) = delete;
#else
    explicit NoGCGuard(VM &) {}
    NoGCGuard(const NoGCGuard &) = delete;
    NoGCGuard &operator=(const NoGCGuard &) = delete;
#endif
};

inline void gc_assert_allowed(VM &vm, const char *site) {
#ifdef PYLUA_APICHECK
    if (vm.no_gc_depth != 0) {
        fprintf(stderr, "[apicheck] FATAL: GC/reentry at %s inside NoGCGuard (depth=%u)\n", site ? site : "?",
                vm.no_gc_depth);
        abort();
    }
#else
    (void)vm;
    (void)site;
#endif
}

// ============ P0：重入/调用深度守卫（RAII）============
// 两层硬上限相互独立：
//   CallDepthGuard —— C++ 调用入口嵌套（pyl_call_kw/pyl_resume/插件桥）；异常展开自动递减。
//   ReentryGuard   —— native/脚本重入深度别名（描述符/魔术/插件回调越界）；同样 RAII。
// 另附独立 C 栈余量检查：Python 帧递归走 VM 栈（push_pyframe 按 PYL_MAX_FRAME_DEPTH），
// 但任何经 C++ 调用链展开的重入都必须先过 C 栈余量守卫，避免在 OS 栈上先撞墙。
constexpr uint32_t PYL_MAX_CALL_DEPTH = 512;
constexpr uint32_t PYL_MAX_REENTRY_DEPTH = 512;
constexpr uint32_t PYL_MAX_FRAME_DEPTH = 10000;        // 纯 Python 帧硬上限（VM 栈另由 PYL_MAX_STACK 把守）
constexpr uintptr_t PYL_C_STACK_MARGIN = 256u * 1024u; // 距当前线程栈底至少保留的 C 栈字节数
constexpr uintptr_t PYL_C_STACK_BUDGET = 512u * 1024u; // 平台无线程栈边界查询时的锚点回退预算
bool pyl_c_stack_over_budget(const VM &vm);

struct CallDepthGuard {
    VM &vm;
    CallDepthGuard(VM &vm_, const char *site) : vm(vm_) {
        if (vm.call_depth >= PYL_MAX_CALL_DEPTH || pyl_c_stack_over_budget(vm))
            pyl_error(vm, EXC_RECURSION, "maximum recursion depth exceeded (%s)", site);
        vm.call_depth++;
    }
    ~CallDepthGuard() {
        if (vm.call_depth)
            vm.call_depth--;
    }
    CallDepthGuard(const CallDepthGuard &) = delete;
    CallDepthGuard &operator=(const CallDepthGuard &) = delete;
};

struct ReentryGuard {
    VM &vm;
    ReentryGuard(VM &vm_, const char *site, bool check_c_stack = true) : vm(vm_) {
        if (vm.reentry_depth >= PYL_MAX_REENTRY_DEPTH || (check_c_stack && pyl_c_stack_over_budget(vm)))
            pyl_error(vm, EXC_RECURSION, "maximum recursion depth exceeded in reentry (%s)", site);
        vm.reentry_depth++;
    }
    ~ReentryGuard() {
        if (vm.reentry_depth)
            vm.reentry_depth--;
    }
    ReentryGuard(const ReentryGuard &) = delete;
    ReentryGuard &operator=(const ReentryGuard &) = delete;
};

// ---- 阶段10：Native 能力标记 / 禁止切换守卫 ----
enum NativeFlags : uint32_t {
    NF_MAY_GC = 1u << 0,
    NF_MAY_YIELD = 1u << 1,
    NF_MAY_REENTER = 1u << 2,
    NF_BLOCKING = 1u << 3,
    NF_NO_SWITCH = 1u << 4,
    NF_THREAD_SAFE = 1u << 5,
};
enum NativeMode : uint8_t {
    NATIVE_SYNC = 0,
    NATIVE_COOPERATIVE = 1,
    NATIVE_BLOCKING = 2,
};
// NoSwitchGuard 独立于 NoGCGuard：只禁止 Fiber 切换/抢占，不隐含禁止 GC。
// 必须作用于当前 Coroutine（每 Fiber 独立深度）；跨越 Fiber 切换的守卫会随该 Fiber 挂起保留。
struct NoSwitchGuard {
    VM &vm;
    Coroutine *co;
    bool armed;
    explicit NoSwitchGuard(VM &vm_) : vm(vm_), co(vm_.co), armed(false) {
        if (co) {
            co->no_switch_depth++;
            armed = true;
        }
    }
    ~NoSwitchGuard() {
        if (armed && co && co->no_switch_depth)
            co->no_switch_depth--;
    }
    NoSwitchGuard(const NoSwitchGuard &) = delete;
    NoSwitchGuard &operator=(const NoSwitchGuard &) = delete;
};
inline bool fiber_can_switch(const VM &vm) {
    const Coroutine *co = vm.co;
    if (!co)
        return false;
    return co->no_switch_depth == 0 && co->status != CO_DEAD;
}

template <class T> class Handle;

// Root<T>：占一个精确根槽；析构退回。T 的首成员必须是 GCObject h（旧对象模型不继承）。
template <class T> class Root {
  public:
    Root(VM &vm, T *obj) : vm_(&vm), co_(vm.co), idx_(obj ? gc_pin(vm, v_ptrv(obj)) : 0xFFFFFFFFu) {}
    explicit Root(VM &vm, Value v)
        : vm_(&vm), co_(vm.co), idx_(v_is_ptr(v) || v != VAL_NONE ? gc_pin(vm, v) : 0xFFFFFFFFu) {}
    ~Root() {
        if (co_ && idx_ != 0xFFFFFFFFu)
            gc_unpin_at(co_, idx_);
    }
    Root(const Root &) = delete;
    Root &operator=(const Root &) = delete;

    [[nodiscard]] Handle<T> handle() const;
    [[nodiscard]] Value value() const { return (co_ && idx_ != 0xFFFFFFFFu) ? co_->roots[idx_] : VAL_NONE; }
    // 空根（VAL_NONE）首次写入非 None 值时懒分配槽：调用点可无开销地声明可空 kw 根。
    void set(Value v) {
        if (idx_ == 0xFFFFFFFFu) {
            if (v == VAL_NONE)
                return;
            if (vm_) {
                co_ = vm_->co;
                idx_ = gc_pin(*vm_, v);
            }
        } else {
            co_->roots[idx_] = v;
        }
    }
    void set(T *p) { set(p ? v_ptrv(p) : VAL_NONE); }
    // 裸指针只能凭 NoGCGuard 取出；每次调用都从根槽重读最新地址。
    [[nodiscard]] T *raw(const NoGCGuard &) const {
        Value v = value();
        return (v_is_ptr(v) && v_ptr(v)) ? reinterpret_cast<T *>(v_ptr(v)) : nullptr;
    }
    T *raw(NoGCGuard &&) const = delete;
    // 收紧的成员访问代理：operator-> 不暴露可落盘的裸 T*，仅允许单次完整表达式内即时成员访问；
    // 每次 -> 从根槽重取最新地址。需要保存裸指针时一律走 raw(NoGCGuard)。
    struct Arrow {
        T *p;
        [[nodiscard]] T *operator->() const noexcept { return p; }
    };
    [[nodiscard]] Arrow operator->() const {
        Value v = value();
        return Arrow{(v_is_ptr(v) && v_ptr(v)) ? reinterpret_cast<T *>(v_ptr(v)) : nullptr};
    }
    explicit operator bool() const { return v_is_ptr(value()); }
    void rebind(T *o) { set(o); }

  private:
    template <class U> friend class Handle;
    VM *vm_;
    mutable Coroutine *co_;
    mutable uint32_t idx_;
};

struct RootLocalTag {};
// Root<Value>：统一未定型 Value 根。
//   根槽态：Root(VM&, Value) —— 槽内真相，get() 返回当前值；
//   地址锚态：Root(VM&, RootLocalTag, Value& local) —— GC 直接写回局部变量。
template <> class Root<Value> {
  public:
    Root(VM &vm, Value v) : vm_(&vm), co_(vm.co), idx_(gc_pin(vm, v)), anchored_(false) {}
    Root(RootLocalTag, VM &vm, Value &local) : vm_(&vm), co_(nullptr), idx_(0xFFFFFFFFu), anchored_(true) {
        addr_root_attach(vm, node_, local);
    }
    ~Root() {
        if (anchored_)
            addr_root_detach(node_);
        else if (co_ && idx_ != 0xFFFFFFFFu)
            gc_unpin_at(co_, idx_);
    }
    Root(const Root &) = delete;
    Root &operator=(const Root &) = delete;
    void check_co() const {
#ifdef PYLUA_APICHECK
        if (!anchored_ && vm_ && co_ && vm_->co != co_) {
            fprintf(stderr, "[apicheck] Root<Value>: 协程切换后仍使用原槽 (co=%p cur=%p)\n", (void *)co_,
                    (void *)vm_->co);
            abort();
        }
#endif
    }
    [[nodiscard]] Value get() const {
        if (anchored_)
            return node_.p ? *node_.p : VAL_NONE;
        check_co();
        return (co_ && idx_ != 0xFFFFFFFFu) ? co_->roots[idx_] : VAL_NONE;
    }
    operator Value() const { return get(); }
    [[nodiscard]] Value value() const { return get(); }
    void set(Value v) {
        if (anchored_) {
            if (node_.p)
                *node_.p = v;
            return;
        }
        check_co();
        if (idx_ == 0xFFFFFFFFu) {
            if (v == VAL_NONE)
                return;
            if (vm_) {
                co_ = vm_->co;
                idx_ = gc_pin(*vm_, v);
            }
        } else {
            co_->roots[idx_] = v;
        }
    }
    void rebind(Value v) { set(v); }
    // 放弃本根：落点已按水位把槽批量作废时，析构不得再对陈旧槽 unpin。
    void dismiss() {
        if (anchored_) {
            addr_root_detach(node_);
            anchored_ = false;
        } else {
            idx_ = 0xFFFFFFFFu;
        }
    }

  private:
    VM *vm_;
    Coroutine *co_;
    uint32_t idx_;
    bool anchored_;
    AddrRootNode node_;
};

// 根槽 → Value 的统一无裸转换；内部调用点 `v_ptrv(root)` 一律取根槽真相。
template <class T> inline Value v_ptrv(const Root<T> &r) { return r.value(); }
inline Value v_ptrv(const Root<Value> &r) { return r.value(); }
// Root<List> 直传 list_push/list_reserve：扩容不产生 GC 点，NoGCGuard 窗口内取槽现地址。
inline void list_push(VM &vm, const Root<List> &l, Value v) {
    NoGCGuard ng(vm);
    list_push(vm, l.raw(ng), v);
}
inline void list_reserve(VM &vm, const Root<List> &l, uint32_t need) {
    NoGCGuard ng(vm);
    list_reserve(vm, l.raw(ng), need);
}

// Handle<T>：Root 的只读索引视图；只能由 Root<T> 构造（绑定创建时协程槽）。
// 支持空句柄（co_=nullptr，value()=VAL_NONE）用于可选参数（如 native 的 kw）：
// operator bool 以“槽内是否为对象指针”判定；raw 对空/非指针返回 nullptr。
// 收紧：不提供 operator->()；取裸指针一律 raw(NoGCGuard)（APICHECK 校验协程归属）。
// 归属校验字段严格包在 PYLUA_APICHECK 下，Release 保持 co_+idx_ 轻量视图。
template <class T> class Handle {
  public:
    Handle()
        : co_(nullptr), idx_(0xFFFFFFFFu)
#ifdef PYLUA_APICHECK
          ,
          vm_(nullptr)
#endif
    {
    }
    Handle(const Root<T> &r)
        : co_(r.co_), idx_(r.idx_)
#ifdef PYLUA_APICHECK
          ,
          vm_(r.vm_)
#endif
    {
    }
    Handle(const Handle &) = default;
    Handle &operator=(const Handle &) = default;

    Handle(T *) = delete;
    Handle &operator=(T *) = delete;

    void check_co() const {
#ifdef PYLUA_APICHECK
        if (vm_ && co_ && vm_->co != co_) {
            fprintf(stderr, "[apicheck] Handle: 协程切换后仍使用原槽 (co=%p cur=%p)\n", (void *)co_, (void *)vm_->co);
            abort();
        }
#endif
    }
    [[nodiscard]] Value value() const {
        check_co();
        return (co_ && idx_ != 0xFFFFFFFFu) ? co_->roots[idx_] : VAL_NONE;
    }
    [[nodiscard]] explicit operator bool() const {
        Value v = value();
        return v_is_ptr(v) && v_ptr(v) != nullptr;
    }
    [[nodiscard]] bool is_none() const { return !static_cast<bool>(*this); }
    [[nodiscard]] T *raw(const NoGCGuard &) const {
        Value v = value();
        return (v_is_ptr(v) && v_ptr(v)) ? reinterpret_cast<T *>(v_ptr(v)) : nullptr;
    }
    T *raw(NoGCGuard &&) const = delete;
    // 收紧的成员访问代理：operator-> 不再返回可直接落盘的裸 T*（裸指针只能走 raw(NoGCGuard)），
    // 仅允许单次完整表达式内的即时成员访问；每次 -> 仍从根槽重取最新地址并校验协程归属。
    struct Arrow {
        T *p;
        [[nodiscard]] T *operator->() const noexcept { return p; }
    };
    [[nodiscard]] Arrow operator->() const {
        check_co();
        Value v = (co_ && idx_ != 0xFFFFFFFFu) ? co_->roots[idx_] : VAL_NONE;
        return Arrow{(v_is_ptr(v) && v_ptr(v)) ? reinterpret_cast<T *>(v_ptr(v)) : nullptr};
    }

  private:
    Coroutine *co_;
    uint32_t idx_;
#ifdef PYLUA_APICHECK
    VM *vm_;
#endif
};

template <class T> Handle<T> Root<T>::handle() const {
    if (idx_ == 0xFFFFFFFFu && vm_) {
        co_ = vm_->co;
        idx_ = gc_pin(*vm_, VAL_NONE);
    }
    return Handle<T>(*this);
}
// 显式根桥：把裸可移动指针/已有 Handle 接入 Handle<T> 参数（裸指针返回临时 Root<T>，
// 生命周期覆盖整条调用表达式；Handle 原样透传不额外占槽）。直接传裸指针到 Handle 仍编译报错。
template <class T> inline Root<T> root_arg(VM &vm, T *p) { return Root<T>(vm, p); }
template <class T> inline Root<T> root_arg(VM &vm, std::nullptr_t) { return Root<T>(vm, static_cast<T *>(nullptr)); }
template <class T> inline Handle<T> root_arg(VM &, Handle<T> h) { return h; }
template <class T> inline Handle<T> root_arg(VM &, const Root<T> &r) { return r.handle(); }
// 迭代器+当前元素双根（元素 pin 咽喉点化后保留为纵深防御）：next 命中即刷新元素槽。
struct IterGuard {
    VM &vm;
    Root<Value> pit, pelem;
    IterGuard(VM &vm_, Value src) : vm(vm_), pit(vm_, pyl_getiter(vm_, src)), pelem(vm_, VAL_NONE) {}
    IterGuard(const IterGuard &) = delete;
    IterGuard &operator=(const IterGuard &) = delete;
    bool next(Value *out) {
        Value iv = pit.get(); // 迭代器可能被搬迁：从根槽重取（创建期协程）
        if (!pyl_iternext(vm, iv, out))
            return false;
        pelem.rebind(*out); // 当前元素刷新到创建期协程根槽
        return true;
    }
    void rebind(Value v) { pelem.rebind(v); }
};
// ============ 禁 GC 守卫 ============
// 构造把禁 GC 计数加一；析构把计数恢复成构造时的值（覆盖窗口内脚本不配对的
// gc.disable()/enable()）。纯 RAII，异常展开自动恢复。
struct GcPause {
    VM &vm;
    uint8_t pause0;
    uint32_t depth0;
    explicit GcPause(VM &vm_) : vm(vm_), pause0(vm_.gc.user_pause), depth0(vm_.pause_n) {
        if (vm.gc.user_pause != 0xFF)
            vm.gc.user_pause++;
        vm.pause_n++;
    }
    ~GcPause() {
        vm.gc.user_pause = pause0;
        vm.pause_n = depth0;
    }
    GcPause(const GcPause &) = delete;
    GcPause &operator=(const GcPause &) = delete;
};

// ============ 搬迁冻结守卫 ============
// 复杂 native 算法仍持裸对象指针/缓冲时使用：只禁止复制搬迁，GC 照常回收（存活值仍须挂根）。
// 作用域结束自动解除；须覆盖整个持裸指针区间（异常展开同样走析构）。
struct MoveFreeze {
    VM &vm;
    explicit MoveFreeze(VM &vm_) : vm(vm_) { vm.gc.move_freeze++; }
    ~MoveFreeze() { vm.gc.move_freeze--; }
    MoveFreeze(const MoveFreeze &) = delete;
    MoveFreeze &operator=(const MoveFreeze &) = delete;
};

} // namespace pyl

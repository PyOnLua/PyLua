// pyl_objects.h — PyLua 堆对象模型与类型布局
#pragma once
#include "pyl_opcode.h"

namespace pyl {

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
// name==nullptr=空槽；value==VAL_UNDEF 为负缓存（MRO 全未命中，免逐类 dict_get_str_internal）。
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


} // namespace pyl

#pragma once
// jit_ir.h — 轻量线性 SSA IR（Phase 1A/1B：Loop Peeling + GVN/LICM + intbounds + 线性扫描）

#include "../pyl.h"
#include <cstdint>
#include <vector>

namespace pyl {
namespace jit {

using IRRef = uint32_t;
constexpr IRRef IR_NONE = 0xFFFFFFFFu;

enum IRType : uint8_t {
    IRT_NONE = 0,
    IRT_INT = 1, // 拆箱 64 位有符号整数（值域 int48）
    IRT_DBL = 2, // 拆箱 IEEE 754 double
    IRT_VAL = 3,    // 装箱 NaN-Box Value
    IRT_PTR = 4,    // 裸指针（List*/Tuple*/Instance*/Value*）
    IRT_VTUPLE = 5, // 虚拟元组（逃逸分析未逃逸时零堆分配，Bailout 时物化）
};

enum IRCond : uint8_t {
    IC_EQ = 0,
    IC_NE = 1,
    IC_LT = 2,
    IC_LE = 3,
    IC_GT = 4,
    IC_GE = 5,
};

enum IROp : uint16_t {
    IR_NOP = 0,
    // 常量
    IR_KINT,
    IR_KDBL,
    IR_KVAL,
    IR_KPTR,
    // 字节码寄存器槽读写
    IR_SLOAD_INT, // aux = bc_reg
    IR_SLOAD_DBL, // aux = bc_reg
    IR_SLOAD_VAL, // aux = bc_reg
    // 整型算术/位运算
    IR_IADD,
    IR_ISUB,
    IR_IMUL,
    IR_IDIV,
    IR_IMOD,
    IR_INEG,
    IR_IBNOT,
    IR_IBAND,
    IR_IBOR,
    IR_IBXOR,
    IR_ISHL,
    IR_ISHR,
    IR_IABS,
    IR_IMIN,
    IR_IMAX,
    IR_FITS48, // op1 = IRT_INT，越界则 bail
    // 浮点算术
    IR_DADD,
    IR_DSUB,
    IR_DMUL,
    IR_DDIV,
    IR_DNEG,
    IR_DABS,
    IR_DMIN,
    IR_DMAX,
    IR_I2D,
    // Guard（失败时按 snap_id 恢复字节码寄存器并退回解释器）
    IR_GUARD_ICMP,   // op1, op2 (IRT_INT), aux = IRCond
    IR_GUARD_DCMP,   // op1, op2 (IRT_DBL), aux = IRCond
    IR_GUARD_TRUE,   // op1 (IRT_INT or IRT_DBL or IRT_VAL)
    IR_GUARD_FALSE,  // op1
    IR_GUARD_PTR_TT, // op1 (IRT_VAL), aux = expected TT -> IRT_PTR
    IR_GUARD_SHAPE,  // op1 (Instance* IRT_PTR), imm64 = (uint64_t)(uintptr_t)Shape*, aux = min_slot_cap -> IRT_INT(1)
    IR_GUARD_RANGE,  // op1 = idx (IRT_INT), op2 = len (IRT_INT), aux bit0=nonneg_proven -> normalized IRT_INT
    IR_GUARD_NZ,         // op1 (IRT_INT or IRT_DBL)
    IR_GUARD_VAL_EQ,     // op1 (IRT_VAL), imm64 = expected Value
    IR_GUARD_LIST_STRAT, // op1 = List* (IRT_PTR), aux = expected ListStrat
    // 容器 / 实例槽 / 全局访问
    IR_LIST_LEN,    // op1 = List* -> IRT_INT
    IR_LIST_ITEMS,  // op1 = List* -> IRT_PTR (Value*)
    IR_TUPLE_LEN,   // op1 = Tuple* -> IRT_INT
    IR_TUPLE_ITEMS, // op1 = Tuple* -> IRT_PTR (Value*)
    IR_ARRAY_LOAD,  // op1 = Value*, op2 = norm_idx (IRT_INT) -> IRT_VAL
    IR_ARRAY_STORE, // op1 = Value*, op2 = norm_idx (IRT_INT), aux = val (IRRef), imm64 = holder_list (IRRef)
    IR_INST_SLOTS,  // op1 = Instance* -> IRT_PTR (Value*)
    IR_SLOT_LOAD,   // op1 = Value*, aux = slot_idx -> IRT_VAL
    IR_SLOT_STORE,  // op1 = Value*, op2 = val (IRT_VAL), aux = slot_idx, imm64 = holder_inst (IRRef)
    IR_GLOBAL_LOAD, // aux = pc, imm64 = ic_slot_idx -> IRT_VAL
    IR_UPVAL_LOAD,  // aux = upval_idx, snap_id = bail_snap -> IRT_VAL
    IR_LEN_VAL,     // op1 = IRT_VAL -> IRT_INT
    // 盒化/拆箱转换
    IR_UNBOX_INT, // op1 = IRT_VAL -> IRT_INT (bail if not int48)
    IR_UNBOX_DBL, // op1 = IRT_VAL -> IRT_DBL (bail if not double)
    IR_BOX_INT,   // op1 = IRT_INT -> IRT_VAL
    IR_BOX_DBL,   // op1 = IRT_DBL -> IRT_VAL
    IR_VTUPLE,    // aux = vtuple_id -> IRT_VTUPLE
    IR_ALLOC_TUPLE, // aux = vtuple_id -> IRT_VAL（逃逸虚拟元组快路径分配）
    // 循环结构
    IR_LOOP,
    IR_PHI,  // op1 = init/preamble ref, op2 = backedge/body ref, aux = bc_reg
    IR_POLL, // aux = entry_pc, snap_id = header snapshot
};

enum IRFlags : uint8_t {
    IRF_DEAD = 1u << 0,
    IRF_NONNEG_PROVEN = 1u << 1,
    IRF_BRIDGE_GUARD = 1u << 2,
    IRF_NO_CHECK = 1u << 3, // IR_UNBOX_INT / IR_UNBOX_DBL 已由容器同质策略证明，省略 tag 检查
    IRF_UPPER_PROVEN = 1u << 4, // IR_GUARD_RANGE 已证明 idx < len，省略上界 cmp/jae
};

struct IRInst {
    IROp op = IR_NOP;
    IRType type = IRT_NONE;
    uint8_t flags = 0; // bit0=dead, bit1=nonneg_proven, bit2=bridge_guard, bit3=no_check
    uint32_t aux = 0;
    IRRef op1 = IR_NONE;
    IRRef op2 = IR_NONE;
    uint32_t snap_id = 0xFFFFFFFFu;
    uint64_t imm64 = 0;
    int64_t min_val = INT64_MIN;
    int64_t max_val = INT64_MAX;
};

inline bool ir_has_deopt_snap(const IRInst &ins) {
    return (ins.op == IR_GUARD_TRUE || ins.op == IR_GUARD_FALSE) && (ins.flags & 8u) != 0;
}

struct IRSnapEntry {
    uint8_t bc_reg = 0;
    IRRef ref = IR_NONE;
};

struct IRSnapshot {
    uint32_t pc = 0;
    std::vector<IRSnapEntry> entries;
};

struct IRVTuple {
    std::vector<IRRef> elems;
};

struct IROptStats {
    uint32_t peeled_guards = 0;
    uint32_t elided_fits48 = 0;
    uint32_t elided_bounds = 0;
    uint32_t elided_unbox = 0;
    uint32_t elided_allocs = 0;
    uint32_t dead_ops = 0;
};

struct IRFunc {
    Proto *proto = nullptr;
    uint32_t entry_pc = 0;
    uint32_t backedge_pc = 0;
    uint32_t exit_pc = 0;
    uint32_t loop_pos = 0; // IR_LOOP 指令下标；0 表示未剥离，>0 表示 Preamble/Body 分界
    bool uses_type_epoch = false;
    bool uses_builtins_epoch = false;
    bool uses_young_ic = false;
    bool uses_old_ic = false;
    bool peeled = false;
    bool is_bridge = false;
    uint32_t bridge_exit_snap = 0xFFFFFFFFu;
    std::vector<IRInst> insns;
    std::vector<IRSnapshot> snaps;
    std::vector<IRVTuple> vtuples;
    IROptStats stats;

    IRRef emit(IROp op, IRType t, IRRef o1 = IR_NONE, IRRef o2 = IR_NONE, uint32_t aux = 0, uint64_t imm = 0,
               uint32_t snap = 0xFFFFFFFFu) {
        IRInst ins;
        ins.op = op;
        ins.type = t;
        ins.aux = aux;
        ins.op1 = o1;
        ins.op2 = o2;
        ins.snap_id = snap;
        ins.imm64 = imm;
        IRRef id = (IRRef)insns.size();
        insns.push_back(ins);
        return id;
    }
};

struct RegLoc {
    bool is_xmm = false;
    bool is_spill = false;
    int8_t reg = -1;       // 物理 GPR/XMM 编号（未溢出时）
    int32_t spill_off = 0; // [RSP + spill_off]（溢出时）
};

struct RegAllocResult {
    std::vector<RegLoc> locs; // 与 IRFunc::insns 等长
    int32_t num_spills = 0;
};

using JitPublishFn = uint8_t *(*)(void *ud, const uint8_t *src, size_t sz, void **out_slab);

struct JitCtx {
    VM *vm = nullptr;
    Frame *ci = nullptr;
    Value *base = nullptr;
    Value *k = nullptr;
    Proto *proto = nullptr;
    uint8_t *breaker = nullptr; // &vm->gc.eval_breaker
    Dict *env = nullptr;
    int32_t exit_id = -1;
};

struct GuardExitInfo {
    uint32_t bail_pc = 0;
};

struct JitCompiledOut {
    uint8_t *code = nullptr;
    size_t code_size = 0;
    void *slab = nullptr;
    bool uses_type_epoch = false;
    bool uses_builtins_epoch = false;
    bool uses_young_ic = false;
    bool uses_old_ic = false;
    std::vector<GuardExitInfo> guard_exits;
};

bool jit_ir_build_loop(VM &vm, Proto *p, Value *sample_base, uint32_t H, uint32_t B, IRFunc *out);
bool jit_ir_build_bridge(VM &vm, Proto *p, Value *sample_base, uint32_t start_pc, uint32_t H, uint32_t B, IRFunc *out);
void jit_ir_optimize(IRFunc &fn);
void jit_ir_regalloc(const IRFunc &fn, RegAllocResult *out);
bool jit_ir_emit_x64(VM &vm, const IRFunc &fn, const RegAllocResult &ra, JitPublishFn publish, void *pub_ud,
                     JitCompiledOut *out);
bool jit_ir_emit_arm64(VM &vm, const IRFunc &fn, const RegAllocResult &ra, JitPublishFn publish, void *pub_ud,
                       JitCompiledOut *out);
bool jit_ir_compile_loop(VM &vm, Proto *p, Value *sample_base, uint32_t H, uint32_t B, JitPublishFn publish,
                         void *pub_ud, JitCompiledOut *out);
bool jit_ir_compile_bridge(VM &vm, Proto *p, Value *sample_base, uint32_t start_pc, uint32_t H, uint32_t B,
                           JitPublishFn publish, void *pub_ud, JitCompiledOut *out);

} // namespace jit
} // namespace pyl

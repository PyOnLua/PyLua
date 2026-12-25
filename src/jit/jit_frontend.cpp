// jit_frontend.cpp — 从热循环字节码 [H, B] 构建线性 SSA IR（Phase 1A）

#include "jit_ir.h"
#include <algorithm>
#include <cstring>

namespace pyl {
namespace jit {

namespace {

static inline bool k_int(Proto *p, uint32_t idx, int64_t *out) {
    if (idx >= p->nk)
        return false;
    Value v = p->k[idx];
    if (!v_is_int(v))
        return false;
    *out = v_int(v);
    return true;
}

static inline bool k_dbl(Proto *p, uint32_t idx, Value *out_bits) {
    if (idx >= p->nk)
        return false;
    Value v = p->k[idx];
    if (!v_is_double(v))
        return false;
    *out_bits = v;
    return true;
}

static inline bool is_kop(Op op) {
    switch (op) {
    case OP_ADDK:
    case OP_SUBK:
    case OP_MULK:
    case OP_DIVK:
    case OP_IDIVK:
    case OP_MODK:
    case OP_BANDK:
    case OP_BORK:
    case OP_BXORK:
    case OP_SHLK:
    case OP_SHRK:
        return true;
    default:
        return false;
    }
}

static inline bool is_fcmp(Op op) {
    return op == OP_FCMPLT || op == OP_FCMPLE || op == OP_FCMPGT || op == OP_FCMPGE || op == OP_FCMPEQ ||
           op == OP_FCMPNE;
}

static inline bool is_num_binop(Op op) {
    switch (op) {
    case OP_ADD:
    case OP_SUB:
    case OP_MUL:
    case OP_DIV:
    case OP_IDIV:
    case OP_MOD:
    case OP_BAND:
    case OP_BOR:
    case OP_BXOR:
    case OP_SHL:
    case OP_SHR:
    case OP_ADDK:
    case OP_SUBK:
    case OP_MULK:
    case OP_DIVK:
    case OP_IDIVK:
    case OP_MODK:
    case OP_BANDK:
    case OP_BORK:
    case OP_BXORK:
    case OP_SHLK:
    case OP_SHRK:
        return true;
    default:
        return false;
    }
}

static inline IRCond fcmp_to_cond(Op op) {
    switch (op) {
    case OP_FCMPLT:
        return IC_LT;
    case OP_FCMPLE:
        return IC_LE;
    case OP_FCMPGT:
        return IC_GT;
    case OP_FCMPGE:
        return IC_GE;
    case OP_FCMPEQ:
        return IC_EQ;
    default:
        return IC_NE;
    }
}

struct IRBuilder {
    VM &vm;
    Proto *p = nullptr;
    Value *sample_base = nullptr;
    uint32_t H = 0, B = 0, exit_pc = 0;
    IRFunc *fn = nullptr;

    IRType reg_type[256] = {};
    bool reg_live[256] = {};
    bool reg_written[256] = {};
    IRRef reg_val[256] = {};
    IRRef phi_refs[256] = {};

    uint32_t make_snap(uint32_t pc) {
        IRSnapshot s;
        s.pc = pc;
        for (int r = 0; r < 256; r++) {
            if (reg_live[r] && reg_val[r] != IR_NONE) {
                s.entries.push_back({(uint8_t)r, reg_val[r]});
            }
        }
        uint32_t id = (uint32_t)fn->snaps.size();
        fn->snaps.push_back(std::move(s));
        return id;
    }

    IRRef as_int(IRRef r, uint32_t snap_pc) {
        IRType t = fn->insns[r].type;
        if (t == IRT_INT)
            return r;
        if (t == IRT_VAL) {
            uint32_t snap = make_snap(snap_pc);
            return fn->emit(IR_UNBOX_INT, IRT_INT, r, IR_NONE, 0, 0, snap);
        }
        return IR_NONE;
    }

    IRRef as_dbl(IRRef r, uint32_t snap_pc) {
        IRType t = fn->insns[r].type;
        if (t == IRT_DBL)
            return r;
        if (t == IRT_INT)
            return fn->emit(IR_I2D, IRT_DBL, r);
        if (t == IRT_VAL) {
            uint32_t snap = make_snap(snap_pc);
            return fn->emit(IR_UNBOX_DBL, IRT_DBL, r, IR_NONE, 0, 0, snap);
        }
        return IR_NONE;
    }

    IRRef as_val(IRRef r) {
        IRType t = fn->insns[r].type;
        if (t == IRT_VAL)
            return r;
        if (t == IRT_INT)
            return fn->emit(IR_BOX_INT, IRT_VAL, r);
        if (t == IRT_DBL)
            return fn->emit(IR_BOX_DBL, IRT_VAL, r);
        return IR_NONE;
    }

    IRRef emit_fits48(IRRef r, uint32_t snap_pc) {
        uint32_t snap = make_snap(snap_pc);
        fn->emit(IR_FITS48, IRT_NONE, r, IR_NONE, 0, 0, snap);
        return r;
    }

    bool build() {
        if (!p || H >= B || B >= p->ncode)
            return false;
        Instruction bi = p->code[B];
        if ((Op)i_op(bi) != OP_JMP || (int64_t)B + 1 + i_sj(bi) != (int64_t)H)
            return false;

        Instruction hi = p->code[H];
        Op hop = (Op)i_op(hi);
        bool head_for = (hop == OP_FORLOOP_II);
        bool head_fcmp = is_fcmp(hop);
        uint32_t body_start = H;
        exit_pc = B + 1;

        if (head_for) {
            if (H + 2 > B)
                return false;
            Instruction h1 = p->code[H + 1];
            if ((Op)i_op(h1) != OP_JMP)
                return false;
            int64_t t = (int64_t)H + 2 + i_sj(h1);
            if (t < 0 || t >= (int64_t)p->ncode || (t >= (int64_t)H && t <= (int64_t)B))
                return false;
            exit_pc = (uint32_t)t;
            body_start = H + 2;
        } else if (head_fcmp) {
            if (H + 2 > B)
                return false;
            Instruction h1 = p->code[H + 1];
            if ((Op)i_op(h1) != OP_JMPF || i_a(h1) != i_c(hi))
                return false;
            int64_t t = (int64_t)H + 2 + i_sbx(h1);
            if (t < 0 || t >= (int64_t)p->ncode || (t >= (int64_t)H && t <= (int64_t)B))
                return false;
            exit_pc = (uint32_t)t;
            body_start = H + 2;
        }

        // 1. 校验直线 body [body_start, B) 并收集活跃寄存器与类型倾向
        for (int r = 0; r < 256; r++) {
            reg_type[r] = IRT_NONE;
            reg_live[r] = false;
            reg_written[r] = false;
            reg_val[r] = IR_NONE;
            phi_refs[r] = IR_NONE;
        }

        auto mark_r = [&](int r, IRType hint, bool written) {
            if (r < 0 || r >= 256)
                return false;
            reg_live[r] = true;
            if (written)
                reg_written[r] = true;
            if (hint == IRT_VAL) {
                reg_type[r] = IRT_VAL;
            } else if (hint == IRT_DBL && reg_type[r] != IRT_VAL) {
                reg_type[r] = IRT_DBL;
            } else if (hint == IRT_INT && reg_type[r] == IRT_NONE) {
                reg_type[r] = IRT_INT;
            }
            return true;
        };

        if (head_for) {
            int fA = i_a(hi), fB = i_b(hi);
            if (fA + 2 >= 256)
                return false;
            mark_r(fA, IRT_INT, true);
            mark_r(fA + 1, IRT_INT, false);
            mark_r(fA + 2, IRT_INT, false);
            mark_r(fB, IRT_INT, true);
        } else if (head_fcmp) {
            mark_r(i_a(hi), IRT_INT, false);
            mark_r(i_b(hi), IRT_INT, false);
        }

        for (uint32_t pc = body_start; pc < B; pc++) {
            Instruction inst = p->code[pc];
            Op op = (Op)i_op(inst);
            int A = i_a(inst), Bv = i_b(inst), C = i_c(inst);
            switch (op) {
            case OP_LOADI:
                mark_r(A, IRT_INT, true);
                break;
            case OP_LOADK: {
                int64_t kv = 0;
                Value dv = 0;
                if (k_int(p, i_bx(inst), &kv))
                    mark_r(A, IRT_INT, true);
                else if (k_dbl(p, i_bx(inst), &dv))
                    mark_r(A, IRT_DBL, true);
                else
                    return false;
                break;
            }
            case OP_MOVE:
                mark_r(Bv, IRT_NONE, false);
                mark_r(A, IRT_NONE, true);
                break;
            case OP_ADDI:
            case OP_SUBI:
            case OP_MULI:
            case OP_IADDI:
            case OP_ISUBI:
            case OP_IMULI:
                mark_r(A, IRT_INT, true);
                break;
            case OP_NEG:
                mark_r(Bv, IRT_NONE, false);
                mark_r(A, IRT_NONE, true);
                break;
            case OP_BNOT:
                mark_r(Bv, IRT_INT, false);
                mark_r(A, IRT_INT, true);
                break;
            case OP_ADD:
            case OP_SUB:
            case OP_MUL:
            case OP_DIV:
            case OP_IDIV:
            case OP_MOD:
            case OP_BAND:
            case OP_BOR:
            case OP_BXOR:
            case OP_SHL:
            case OP_SHR:
            case OP_ADDK:
            case OP_SUBK:
            case OP_MULK:
            case OP_DIVK:
            case OP_IDIVK:
            case OP_MODK:
            case OP_BANDK:
            case OP_BORK:
            case OP_BXORK:
            case OP_SHLK:
            case OP_SHRK: {
                bool isk = is_kop(op);
                bool dbl_k = false;
                if (isk) {
                    uint32_t kx = (uint32_t)C | ((uint32_t)i_k(inst) << 8);
                    int64_t kv = 0;
                    Value dv = 0;
                    if (k_dbl(p, kx, &dv)) {
                        if (op != OP_ADDK && op != OP_SUBK && op != OP_MULK && op != OP_DIVK)
                            return false;
                        dbl_k = true;
                    } else if (k_int(p, kx, &kv)) {
                        if ((op == OP_SHLK || op == OP_SHRK) && (kv < 0 || kv >= 48))
                            return false;
                        if ((op == OP_IDIVK || op == OP_MODK) && kv == 0)
                            return false;
                    } else {
                        return false;
                    }
                }
                bool is_div = (op == OP_DIV || op == OP_DIVK);
                mark_r(Bv, IRT_INT, false);
                if (!isk)
                    mark_r(C, IRT_INT, false);
                mark_r(A, (is_div || dbl_k) ? IRT_DBL : IRT_INT, true);
                break;
            }
            case OP_GETTABLE:
                mark_r(Bv, IRT_VAL, false);
                mark_r(C, IRT_INT, false);
                mark_r(A, IRT_VAL, true);
                break;
            case OP_SETTABLE:
                mark_r(A, IRT_VAL, false);
                mark_r(Bv, IRT_INT, false);
                mark_r(C, IRT_VAL, false);
                break;
            case OP_GETFIELD:
                if (pc > H && (Op)i_op(p->code[pc - 1]) == OP_EXTEND)
                    return false;
                if (!p->ic_map || !p->ics || p->ic_map[pc] == 0xFFFFu)
                    return false;
                mark_r(Bv, IRT_VAL, false);
                mark_r(A, IRT_VAL, true);
                break;
            case OP_SETFIELD:
                if (pc > H && (Op)i_op(p->code[pc - 1]) == OP_EXTEND)
                    return false;
                if (!p->ic_map || !p->ics || p->ic_map[pc] == 0xFFFFu)
                    return false;
                mark_r(Bv, IRT_VAL, false);
                mark_r(A, IRT_VAL, false);
                break;
            case OP_GETGLOBAL:
                if (!p->ic_map || !p->ics || p->ic_map[pc] == 0xFFFFu)
                    return false;
                if (i_bx(inst) >= p->nk || !v_is_ptr(p->k[i_bx(inst)]))
                    return false;
                mark_r(A, IRT_VAL, true);
                break;
            case OP_LEN:
                mark_r(Bv, IRT_VAL, false);
                mark_r(A, IRT_INT, true);
                break;
            default:
                return false;
            }
        }

        // 用 sample_base 与数据流传播修正 double / val 类型
        for (int r = 0; r < 256; r++) {
            if (!reg_live[r])
                continue;
            if (sample_base && (uint32_t)r < p->maxstack) {
                Value sv = sample_base[r];
                if (v_is_double(sv) && reg_type[r] != IRT_VAL)
                    reg_type[r] = IRT_DBL;
                else if (v_is_ptr(sv) || !v_is_int(sv))
                    reg_type[r] = IRT_VAL;
            }
            if (reg_type[r] == IRT_NONE)
                reg_type[r] = IRT_INT;
        }
        for (int pass = 0; pass < 4; pass++) {
            for (uint32_t pc = body_start; pc < B; pc++) {
                Instruction inst = p->code[pc];
                Op op = (Op)i_op(inst);
                int A = i_a(inst), Bv = i_b(inst), C = i_c(inst);
                if (op == OP_MOVE) {
                    if (reg_type[Bv] == IRT_VAL)
                        reg_type[A] = IRT_VAL;
                    else if (reg_type[Bv] == IRT_DBL && reg_type[A] != IRT_VAL)
                        reg_type[A] = IRT_DBL;
                } else if (op == OP_ADD || op == OP_SUB || op == OP_MUL) {
                    if ((reg_type[Bv] == IRT_DBL || reg_type[C] == IRT_DBL) && reg_type[A] != IRT_VAL)
                        reg_type[A] = IRT_DBL;
                } else if (op == OP_ADDK || op == OP_SUBK || op == OP_MULK) {
                    if (reg_type[Bv] == IRT_DBL && reg_type[A] != IRT_VAL)
                        reg_type[A] = IRT_DBL;
                } else if (op == OP_NEG) {
                    if (reg_type[Bv] == IRT_DBL && reg_type[A] != IRT_VAL)
                        reg_type[A] = IRT_DBL;
                }
            }
        }

        // 2. 初始化 IRFunc：在 IR_LOOP 前发射 SLOAD
        fn->proto = p;
        fn->entry_pc = H;
        fn->backedge_pc = B;
        fn->exit_pc = exit_pc;

        IRRef init_vals[256] = {};
        for (int r = 0; r < 256; r++) {
            if (!reg_live[r])
                continue;
            IROp sop = (reg_type[r] == IRT_DBL) ? IR_SLOAD_DBL : (reg_type[r] == IRT_VAL ? IR_SLOAD_VAL : IR_SLOAD_INT);
            uint32_t snap = fn->snaps.size();
            {
                IRSnapshot s;
                s.pc = H;
                fn->snaps.push_back(std::move(s));
            }
            init_vals[r] = fn->emit(sop, reg_type[r], IR_NONE, IR_NONE, (uint32_t)r, 0, snap);
        }

        fn->loop_pos = (uint32_t)fn->insns.size();
        fn->emit(IR_LOOP, IRT_NONE);

        for (int r = 0; r < 256; r++) {
            if (!reg_live[r])
                continue;
            if (reg_written[r]) {
                IRRef phi = fn->emit(IR_PHI, reg_type[r], init_vals[r], init_vals[r], (uint32_t)r);
                phi_refs[r] = phi;
                reg_val[r] = phi;
            } else {
                reg_val[r] = init_vals[r];
            }
        }

        uint32_t poll_snap = make_snap(H);
        fn->emit(IR_POLL, IRT_NONE, IR_NONE, IR_NONE, H, 0, poll_snap);

        // 3. 发射循环头
        if (head_for) {
            int fA = i_a(hi), fB = i_b(hi);
            IRRef cur = as_int(reg_val[fA], H);
            IRRef stop = as_int(reg_val[fA + 1], H);
            IRRef step = as_int(reg_val[fA + 2], H);
            if (cur == IR_NONE || stop == IR_NONE || step == IR_NONE)
                return false;
            int64_t step_sample = 1;
            if (sample_base && (uint32_t)(fA + 2) < p->maxstack && v_is_int(sample_base[fA + 2]))
                step_sample = v_int(sample_base[fA + 2]);
            IRRef kzero = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, 0);
            uint32_t step_snap = make_snap(H);
            if (step_sample > 0) {
                fn->emit(IR_GUARD_ICMP, IRT_NONE, step, kzero, IC_GT, 0, step_snap);
                uint32_t exit_snap = make_snap(exit_pc);
                fn->emit(IR_GUARD_ICMP, IRT_NONE, cur, stop, IC_LT, 0, exit_snap);
            } else {
                fn->emit(IR_GUARD_ICMP, IRT_NONE, step, kzero, IC_LT, 0, step_snap);
                uint32_t exit_snap = make_snap(exit_pc);
                fn->emit(IR_GUARD_ICMP, IRT_NONE, cur, stop, IC_GT, 0, exit_snap);
            }
            IRRef niv = fn->emit(IR_IADD, IRT_INT, cur, step);
            emit_fits48(niv, H);
            reg_val[fB] = (reg_type[fB] == IRT_VAL) ? as_val(cur) : cur;
            reg_val[fA] = (reg_type[fA] == IRT_VAL) ? as_val(niv) : niv;
        } else if (head_fcmp) {
            int fA = i_a(hi), fB = i_b(hi);
            IRCond cc = fcmp_to_cond(hop);
            if (reg_type[fA] == IRT_DBL || reg_type[fB] == IRT_DBL) {
                IRRef a = as_dbl(reg_val[fA], H);
                IRRef b = as_dbl(reg_val[fB], H);
                if (a == IR_NONE || b == IR_NONE)
                    return false;
                uint32_t exit_snap = make_snap(exit_pc);
                fn->emit(IR_GUARD_DCMP, IRT_NONE, a, b, cc, 0, exit_snap);
            } else {
                IRRef a = as_int(reg_val[fA], H);
                IRRef b = as_int(reg_val[fB], H);
                if (a == IR_NONE || b == IR_NONE)
                    return false;
                uint32_t exit_snap = make_snap(exit_pc);
                fn->emit(IR_GUARD_ICMP, IRT_NONE, a, b, cc, 0, exit_snap);
            }
        }

        // 4. 发射循环体
        for (uint32_t pc = body_start; pc < B; pc++) {
            Instruction inst = p->code[pc];
            Op op = (Op)i_op(inst);
            int A = i_a(inst), Bv = i_b(inst), C = i_c(inst);
            switch (op) {
            case OP_LOADI: {
                IRRef kv = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, (uint64_t)(int64_t)i_sbx(inst));
                reg_val[A] = (reg_type[A] == IRT_VAL) ? as_val(kv) : kv;
                break;
            }
            case OP_LOADK: {
                int64_t kv = 0;
                Value dv = 0;
                if (k_int(p, i_bx(inst), &kv)) {
                    IRRef r = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, (uint64_t)kv);
                    reg_val[A] = (reg_type[A] == IRT_VAL) ? as_val(r) : r;
                } else if (k_dbl(p, i_bx(inst), &dv)) {
                    IRRef r = fn->emit(IR_KDBL, IRT_DBL, IR_NONE, IR_NONE, 0, (uint64_t)dv);
                    reg_val[A] = (reg_type[A] == IRT_VAL) ? as_val(r) : r;
                } else {
                    return false;
                }
                break;
            }
            case OP_MOVE: {
                IRRef src = reg_val[Bv];
                if (reg_type[A] == IRT_INT)
                    reg_val[A] = as_int(src, pc);
                else if (reg_type[A] == IRT_DBL)
                    reg_val[A] = as_dbl(src, pc);
                else
                    reg_val[A] = as_val(src);
                if (reg_val[A] == IR_NONE)
                    return false;
                break;
            }
            case OP_ADDI:
            case OP_SUBI:
            case OP_MULI:
            case OP_IADDI:
            case OP_ISUBI:
            case OP_IMULI: {
                IRRef a = as_int(reg_val[A], pc);
                if (a == IR_NONE)
                    return false;
                IRRef imm = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, (uint64_t)(int64_t)i_sbx(inst));
                IROp iop = (op == OP_ADDI || op == OP_IADDI) ? IR_IADD
                           : (op == OP_SUBI || op == OP_ISUBI) ? IR_ISUB
                                                               : IR_IMUL;
                IRRef res = fn->emit(iop, IRT_INT, a, imm);
                emit_fits48(res, pc);
                reg_val[A] = (reg_type[A] == IRT_VAL) ? as_val(res) : res;
                break;
            }
            case OP_NEG: {
                if (reg_type[A] == IRT_DBL || reg_type[Bv] == IRT_DBL) {
                    IRRef b = as_dbl(reg_val[Bv], pc);
                    if (b == IR_NONE)
                        return false;
                    IRRef res = i_k(inst) ? b : fn->emit(IR_DNEG, IRT_DBL, b);
                    reg_val[A] = (reg_type[A] == IRT_VAL) ? as_val(res) : res;
                } else {
                    IRRef b = as_int(reg_val[Bv], pc);
                    if (b == IR_NONE)
                        return false;
                    IRRef res = i_k(inst) ? b : fn->emit(IR_INEG, IRT_INT, b);
                    if (!i_k(inst))
                        emit_fits48(res, pc);
                    reg_val[A] = (reg_type[A] == IRT_VAL) ? as_val(res) : res;
                }
                break;
            }
            case OP_BNOT: {
                IRRef b = as_int(reg_val[Bv], pc);
                if (b == IR_NONE)
                    return false;
                IRRef res = fn->emit(IR_IBNOT, IRT_INT, b);
                reg_val[A] = (reg_type[A] == IRT_VAL) ? as_val(res) : res;
                break;
            }
            case OP_ADD:
            case OP_SUB:
            case OP_MUL:
            case OP_DIV:
            case OP_IDIV:
            case OP_MOD:
            case OP_BAND:
            case OP_BOR:
            case OP_BXOR:
            case OP_SHL:
            case OP_SHR:
            case OP_ADDK:
            case OP_SUBK:
            case OP_MULK:
            case OP_DIVK:
            case OP_IDIVK:
            case OP_MODK:
            case OP_BANDK:
            case OP_BORK:
            case OP_BXORK:
            case OP_SHLK:
            case OP_SHRK: {
                bool isk = is_kop(op);
                int64_t kv = 0;
                Value dv = 0;
                bool k_dbl_flag = false;
                if (isk) {
                    uint32_t kx = (uint32_t)C | ((uint32_t)i_k(inst) << 8);
                    if (!k_int(p, kx, &kv))
                        k_dbl_flag = k_dbl(p, kx, &dv);
                }
                bool is_div = (op == OP_DIV || op == OP_DIVK);
                bool use_dbl = is_div || k_dbl_flag || reg_type[Bv] == IRT_DBL || (!isk && reg_type[C] == IRT_DBL);
                if (use_dbl) {
                    IRRef b = as_dbl(reg_val[Bv], pc);
                    IRRef c = isk ? (k_dbl_flag
                                         ? fn->emit(IR_KDBL, IRT_DBL, IR_NONE, IR_NONE, 0, (uint64_t)dv)
                                         : fn->emit(IR_I2D, IRT_DBL,
                                                    fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, (uint64_t)kv)))
                                  : as_dbl(reg_val[C], pc);
                    if (b == IR_NONE || c == IR_NONE)
                        return false;
                    if (is_div) {
                        uint32_t nz_snap = make_snap(pc);
                        fn->emit(IR_GUARD_NZ, IRT_NONE, c, IR_NONE, 0, 0, nz_snap);
                    }
                    IROp dop = (op == OP_ADD || op == OP_ADDK)   ? IR_DADD
                               : (op == OP_SUB || op == OP_SUBK) ? IR_DSUB
                               : (op == OP_MUL || op == OP_MULK) ? IR_DMUL
                                                                 : IR_DDIV;
                    IRRef res = fn->emit(dop, IRT_DBL, b, c);
                    reg_val[A] = (reg_type[A] == IRT_VAL) ? as_val(res) : res;
                } else {
                    IRRef b = as_int(reg_val[Bv], pc);
                    IRRef c = isk ? fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, (uint64_t)kv)
                                  : as_int(reg_val[C], pc);
                    if (b == IR_NONE || c == IR_NONE)
                        return false;
                    IROp iop = IR_IADD;
                    bool need_fits = false;
                    bool need_nz = false;
                    switch (op) {
                    case OP_ADD:
                    case OP_ADDK:
                        iop = IR_IADD;
                        need_fits = true;
                        break;
                    case OP_SUB:
                    case OP_SUBK:
                        iop = IR_ISUB;
                        need_fits = true;
                        break;
                    case OP_MUL:
                    case OP_MULK:
                        iop = IR_IMUL;
                        need_fits = true;
                        break;
                    case OP_IDIV:
                    case OP_IDIVK:
                        iop = IR_IDIV;
                        need_fits = true;
                        need_nz = true;
                        break;
                    case OP_MOD:
                    case OP_MODK:
                        iop = IR_IMOD;
                        need_nz = true;
                        break;
                    case OP_BAND:
                    case OP_BANDK:
                        iop = IR_IBAND;
                        break;
                    case OP_BOR:
                    case OP_BORK:
                        iop = IR_IBOR;
                        break;
                    case OP_BXOR:
                    case OP_BXORK:
                        iop = IR_IBXOR;
                        break;
                    case OP_SHL:
                    case OP_SHLK:
                        iop = IR_ISHL;
                        need_fits = true;
                        break;
                    case OP_SHR:
                    case OP_SHRK:
                        iop = IR_ISHR;
                        break;
                    default:
                        return false;
                    }
                    if (need_nz && !isk) {
                        uint32_t nz_snap = make_snap(pc);
                        fn->emit(IR_GUARD_NZ, IRT_NONE, c, IR_NONE, 0, 0, nz_snap);
                    }
                    if (iop == IR_ISHL || iop == IR_ISHR) {
                        if (!isk) {
                            IRRef k0 = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, 0);
                            IRRef k48 = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, 48);
                            uint32_t sh_snap = make_snap(pc);
                            fn->emit(IR_GUARD_ICMP, IRT_NONE, c, k0, IC_GE, 0, sh_snap);
                            fn->emit(IR_GUARD_ICMP, IRT_NONE, c, k48, IC_LT, 0, sh_snap);
                        }
                    }
                    IRRef res = fn->emit(iop, IRT_INT, b, c);
                    if (need_fits)
                        emit_fits48(res, pc);
                    reg_val[A] = (reg_type[A] == IRT_VAL) ? as_val(res) : res;
                }
                break;
            }
            case OP_GETTABLE: {
                IRRef obj = as_val(reg_val[Bv]);
                IRRef idx = as_int(reg_val[C], pc);
                if (obj == IR_NONE || idx == IR_NONE)
                    return false;
                uint8_t exp_tt = T_LIST;
                if (sample_base && (uint32_t)Bv < p->maxstack && v_is_ptr(sample_base[Bv]) &&
                    v_ptr(sample_base[Bv])->tt == T_TUPLE)
                    exp_tt = T_TUPLE;
                uint32_t snap = make_snap(pc);
                IRRef ptr = fn->emit(IR_GUARD_PTR_TT, IRT_PTR, obj, IR_NONE, exp_tt, 0, snap);
                IRRef len = fn->emit(exp_tt == T_LIST ? IR_LIST_LEN : IR_TUPLE_LEN, IRT_INT, ptr);
                IRRef items = fn->emit(exp_tt == T_LIST ? IR_LIST_ITEMS : IR_TUPLE_ITEMS, IRT_PTR, ptr);
                IRRef nidx = fn->emit(IR_GUARD_RANGE, IRT_INT, idx, len, 0, 0, snap);
                IRRef loaded = fn->emit(IR_ARRAY_LOAD, IRT_VAL, items, nidx);
                if (reg_type[A] == IRT_INT)
                    reg_val[A] = as_int(loaded, pc);
                else if (reg_type[A] == IRT_DBL)
                    reg_val[A] = as_dbl(loaded, pc);
                else
                    reg_val[A] = loaded;
                break;
            }
            case OP_SETTABLE: {
                IRRef obj = as_val(reg_val[A]);
                IRRef idx = as_int(reg_val[Bv], pc);
                IRRef val = as_val(reg_val[C]);
                if (obj == IR_NONE || idx == IR_NONE || val == IR_NONE)
                    return false;
                uint32_t snap = make_snap(pc);
                IRRef ptr = fn->emit(IR_GUARD_PTR_TT, IRT_PTR, obj, IR_NONE, T_LIST, 0, snap);
                IRRef len = fn->emit(IR_LIST_LEN, IRT_INT, ptr);
                IRRef items = fn->emit(IR_LIST_ITEMS, IRT_PTR, ptr);
                IRRef nidx = fn->emit(IR_GUARD_RANGE, IRT_INT, idx, len, 0, 0, snap);
                fn->emit(IR_ARRAY_STORE, IRT_NONE, items, nidx, val, (uint64_t)ptr);
                break;
            }
            case OP_GETFIELD:
            case OP_SETFIELD: {
                uint16_t ic_idx = p->ic_map[pc];
                ICSlot *ic = &p->ics[ic_idx];
                if (!ic_slot_live(vm, *ic) || ic->kind != 6)
                    return false;
                Shape *shp = (Shape *)(uintptr_t)(ic->key1 & 0x0000FFFFFFFFFFFFull);
                if (!shp)
                    return false;
                IRRef obj = as_val(reg_val[Bv]);
                if (obj == IR_NONE)
                    return false;
                uint32_t snap = make_snap(pc);
                IRRef ptr = fn->emit(IR_GUARD_PTR_TT, IRT_PTR, obj, IR_NONE, T_INSTANCE, 0, snap);
                fn->emit(IR_GUARD_SHAPE, IRT_NONE, ptr, IR_NONE, ic->aux, (uint64_t)(uintptr_t)shp, snap);
                fn->uses_type_epoch = true;
                IRRef slots = fn->emit(IR_INST_SLOTS, IRT_PTR, ptr);
                if (op == OP_GETFIELD) {
                    IRRef loaded = fn->emit(IR_SLOT_LOAD, IRT_VAL, slots, IR_NONE, ic->aux, 0, snap);
                    if (reg_type[A] == IRT_INT)
                        reg_val[A] = as_int(loaded, pc);
                    else if (reg_type[A] == IRT_DBL)
                        reg_val[A] = as_dbl(loaded, pc);
                    else
                        reg_val[A] = loaded;
                } else {
                    IRRef val = as_val(reg_val[A]);
                    if (val == IR_NONE)
                        return false;
                    fn->emit(IR_SLOT_STORE, IRT_NONE, slots, val, ic->aux, (uint64_t)ptr);
                }
                break;
            }
            case OP_GETGLOBAL: {
                uint16_t ic_idx = p->ic_map[pc];
                uint32_t snap = make_snap(pc);
                IRRef loaded = fn->emit(IR_GLOBAL_LOAD, IRT_VAL, IR_NONE, IR_NONE, pc, (uint64_t)ic_idx, snap);
                if (reg_type[A] == IRT_INT)
                    reg_val[A] = as_int(loaded, pc);
                else if (reg_type[A] == IRT_DBL)
                    reg_val[A] = as_dbl(loaded, pc);
                else
                    reg_val[A] = loaded;
                break;
            }
            case OP_LEN: {
                IRRef obj = as_val(reg_val[Bv]);
                if (obj == IR_NONE)
                    return false;
                uint32_t snap = make_snap(pc);
                IRRef len = fn->emit(IR_LEN_VAL, IRT_INT, obj, IR_NONE, 0, 0, snap);
                reg_val[A] = (reg_type[A] == IRT_VAL) ? as_val(len) : len;
                break;
            }
            default:
                return false;
            }
        }

        // 5. 更新回边 PHI 的 op2
        for (int r = 0; r < 256; r++) {
            if (phi_refs[r] != IR_NONE) {
                fn->insns[phi_refs[r]].op2 = reg_val[r];
            }
        }
        return true;
    }
};

} // namespace

bool jit_ir_build_loop(VM &vm, Proto *p, Value *sample_base, uint32_t H, uint32_t B, IRFunc *out) {
    if (!out)
        return false;
    *out = IRFunc{};
    IRBuilder b{vm, p, sample_base, H, B, 0, out};
    return b.build();
}

} // namespace jit
} // namespace pyl

// jit_frontend.cpp — 从热循环字节码 [H, B] 构建线性 SSA IR（Phase 1A + Phase 2A Trace-time 内联）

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

static bool ic_live(VM &vm, const ICSlot &ic) {
    if (ic.valid != vm.ic_epoch)
        return false;
    return (ic.addr & 0x8000u) ? (ic.addr == (uint16_t)(0x8000u | vm.ic_young_epoch))
                                : (ic.addr == vm.ic_addr_epoch);
}

enum BuiltinId : uint8_t {
    BI_NONE = 0,
    BI_LEN = 1,
    BI_ABS = 2,
    BI_MIN = 3,
    BI_MAX = 4,
};

static BuiltinId match_builtin_native(Native *nat, uint32_t eff_nargs) {
    if (!nat || !nat->name)
        return BI_NONE;
    const char *s = nat->name->data;
    if (eff_nargs == 1 && strcmp(s, "len") == 0)
        return BI_LEN;
    if (eff_nargs == 1 && strcmp(s, "abs") == 0)
        return BI_ABS;
    if (eff_nargs == 2 && strcmp(s, "min") == 0)
        return BI_MIN;
    if (eff_nargs == 2 && strcmp(s, "max") == 0)
        return BI_MAX;
    return BI_NONE;
}

struct PendingSelf {
    bool valid = false;
    int recv_reg = -1;
    Shape *shp = nullptr;
    Function *fn = nullptr;
    uint64_t stamp = 0;
};

struct CallTarget {
    bool is_builtin = false;
    BuiltinId bi = BI_NONE;
    Native *nat = nullptr;
    Function *py_fn = nullptr;
    bool is_self_method = false;
    int self_recv_reg = -1;
    Shape *self_shp = nullptr;
    uint64_t self_stamp = 0;
    uint16_t global_ic_idx = 0xFFFFu;
};

static bool can_inline_proto_body(Proto *cp) {
    if (!cp || cp->ncode == 0 || cp->ncode > 48)
        return false;
    if (cp->flags & (PF_GENERATOR | PF_VARARGS | PF_ASYNC | PF_ASYNCGEN))
        return false;
    if (cp->nkwonly != 0 || cp->ndefaults != 0 || cp->is_vararg || cp->has_kwargs)
        return false;
    Instruction last = cp->code[cp->ncode - 1];
    if ((Op)i_op(last) != OP_RETURN)
        return false;
    // 确保函数体内无分支且无副作用写（确保内联体任意 guard bail 到外层 call_pc 无副作用重放）
    for (uint32_t pc = 0; pc + 1 < cp->ncode; pc++) {
        Op op = (Op)i_op(cp->code[pc]);
        switch (op) {
        case OP_LOADI:
        case OP_LOADK:
        case OP_MOVE:
        case OP_ADDI:
        case OP_SUBI:
        case OP_MULI:
        case OP_IADDI:
        case OP_ISUBI:
        case OP_IMULI:
        case OP_NEG:
        case OP_BNOT:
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
        case OP_GETTABLE:
        case OP_GETFIELD:
        case OP_GETGLOBAL:
        case OP_GETUPVAL:
        case OP_LEN:
        case OP_NEWTUPLE:
            break;
        case OP_UNPACK_SEQUENCE:
            if (i_k(cp->code[pc]) != 0)
                return false;
            break;
        default:
            return false;
        }
    }
    return true;
}

static inline bool jit_val_is_young_movable(Value v) {
    if (!v_is_ptr(v))
        return false;
    GCObject *o = v_ptr(v);
    return !(o->marked & mm::OBJ_OLD);
}

static bool resolve_call_target(VM &vm, Proto *cur_p, uint32_t pc, Instruction inst, PendingSelf *ps,
                                uint32_t eff_nargs, int depth, CallTarget *out) {
    *out = CallTarget{};
    Op op = (Op)i_op(inst);
    if (op == OP_CALL_GLOBAL) {
        if (!cur_p->ic_map || !cur_p->ics)
            return false;
        uint16_t ic_idx = cur_p->ic_map[pc];
        if (ic_idx == 0xFFFFu || ic_idx >= cur_p->ic_n)
            return false;
        const ICSlot &ic = cur_p->ics[ic_idx];
        if (!ic_live(vm, ic))
            return false;
        Value cv = VAL_UNDEF;
        if (ic.kind == 3)
            cv = ic.val;
        else if (ic.kind == 5 && ic.key1) {
            Dict *env = (Dict *)(uintptr_t)(ic.key1 & 0x0000FFFFFFFFFFFFull);
            if (!env || !env->entries || ic.aux >= env->esize)
                return false;
            cv = env->entries[ic.aux].v;
        } else
            return false;
        if (!v_is_ptr(cv))
            return false;
        GCObject *co = v_ptr(cv);
        if (co->tt == T_NATIVE) {
            BuiltinId bi = match_builtin_native((Native *)co, eff_nargs);
            if (bi == BI_NONE)
                return false;
            out->is_builtin = true;
            out->bi = bi;
            out->nat = (Native *)co;
            out->global_ic_idx = ic_idx;
            return true;
        }
        if (co->tt == T_FUNCTION && depth < 3) {
            Function *cfn = (Function *)co;
            if (!cfn->p || cfn->p->numparams != eff_nargs || !can_inline_proto_body(cfn->p))
                return false;
            out->py_fn = cfn;
            out->global_ic_idx = ic_idx;
            return true;
        }
        return false;
    }

    if (i_k(inst) == 1 && ps && ps->valid) {
        if (depth >= 3 || !ps->fn || !ps->fn->p)
            return false;
        if (ps->fn->p->numparams != eff_nargs || !can_inline_proto_body(ps->fn->p))
            return false;
        out->py_fn = ps->fn;
        out->is_self_method = true;
        out->self_recv_reg = ps->recv_reg;
        out->self_shp = ps->shp;
        out->self_stamp = ps->stamp;
        return true;
    }

    // OP_CALL / OP_CALL_PY_EXACT / OP_CALL_NATIVE_FAST (k == 0)
    if (i_k(inst) != 0)
        return false;
    ICSlot *ic = nullptr;
    uint8_t cf = (uint8_t)i_c(inst);
    if (cf != 0 && cf != 0xFE && cf != 0xFF && cur_p->ics && (uint32_t)(cf - 1) < cur_p->ic_n) {
        ic = &cur_p->ics[cf - 1];
    } else if (cur_p->ic_map && cur_p->ics) {
        uint16_t ic_idx = cur_p->ic_map[pc];
        if (ic_idx != 0xFFFFu && ic_idx < cur_p->ic_n)
            ic = &cur_p->ics[ic_idx];
    }
    if (!ic || !ic_live(vm, *ic) || ic->kind != 8 || !ic->key1)
        return false;
    uint8_t sub = (uint8_t)(ic->ver2 & 3u);
    GCObject *co = (GCObject *)(uintptr_t)(ic->key1 & 0x0000FFFFFFFFFFFFull);
    if (!co)
        return false;
    if (sub == 2 && co->tt == T_NATIVE) {
        BuiltinId bi = match_builtin_native((Native *)co, eff_nargs);
        if (bi == BI_NONE)
            return false;
        out->is_builtin = true;
        out->bi = bi;
        out->nat = (Native *)co;
        return true;
    }
    if (sub == 1 && co->tt == T_FUNCTION && depth < 3) {
        Function *cfn = (Function *)co;
        if (!cfn->p || cfn->p->numparams != eff_nargs || !can_inline_proto_body(cfn->p))
            return false;
        out->py_fn = cfn;
        return true;
    }
    return false;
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
        if (r == IR_NONE)
            return IR_NONE;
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
        if (r == IR_NONE)
            return IR_NONE;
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

    IRRef as_val(IRRef r, uint32_t snap_pc = 0xFFFFFFFFu) {
        if (r == IR_NONE)
            return IR_NONE;
        IRType t = fn->insns[r].type;
        if (t == IRT_VAL)
            return r;
        if (t == IRT_INT)
            return fn->emit(IR_BOX_INT, IRT_VAL, r);
        if (t == IRT_DBL)
            return fn->emit(IR_BOX_DBL, IRT_VAL, r);
        if (t == IRT_VTUPLE) {
            uint32_t snap = (snap_pc != 0xFFFFFFFFu) ? make_snap(snap_pc) : 0xFFFFFFFFu;
            return fn->emit(IR_ALLOC_TUPLE, IRT_VAL, IR_NONE, IR_NONE, fn->insns[r].aux, 0, snap);
        }
        return IR_NONE;
    }

    IRRef emit_fits48(IRRef r, uint32_t snap_pc) {
        uint32_t snap = make_snap(snap_pc);
        fn->emit(IR_FITS48, IRT_NONE, r, IR_NONE, 0, 0, snap);
        return r;
    }

    bool scan_straight(Proto *cur_p, uint32_t start_pc, uint32_t end_pc, IRType *cur_types, bool *cur_live,
                       bool *cur_written, int depth) {
        PendingSelf pself[256] = {};
        auto mark_r = [&](int r, IRType hint, bool written) {
            if (r < 0 || r >= 256)
                return false;
            if (cur_live)
                cur_live[r] = true;
            if (written && cur_written)
                cur_written[r] = true;
            if (hint == IRT_VAL)
                cur_types[r] = IRT_VAL;
            else if (hint == IRT_DBL && cur_types[r] != IRT_VAL)
                cur_types[r] = IRT_DBL;
            else if (hint == IRT_INT && cur_types[r] == IRT_NONE)
                cur_types[r] = IRT_INT;
            return true;
        };

        for (uint32_t pc = start_pc; pc < end_pc; pc++) {
            Instruction inst = cur_p->code[pc];
            Op op = (Op)i_op(inst);
            int A = i_a(inst), Bv = i_b(inst), C = i_c(inst);
            switch (op) {
            case OP_LOADI:
                mark_r(A, IRT_INT, true);
                break;
            case OP_LOADK: {
                int64_t kv = 0;
                Value dv = 0;
                if (k_int(cur_p, i_bx(inst), &kv)) {
                    if (!mark_r(A, IRT_INT, true))
                        return false;
                } else if (k_dbl(cur_p, i_bx(inst), &dv)) {
                    if (!mark_r(A, IRT_DBL, true))
                        return false;
                } else
                    return false;
                break;
            }
            case OP_MOVE:
                if (!mark_r(Bv, IRT_NONE, false) || !mark_r(A, IRT_NONE, true))
                    return false;
                break;
            case OP_ADDI:
            case OP_SUBI:
            case OP_MULI:
            case OP_IADDI:
            case OP_ISUBI:
            case OP_IMULI:
                if (!mark_r(A, IRT_INT, true))
                    return false;
                break;
            case OP_NEG:
                if (!mark_r(Bv, IRT_NONE, false) || !mark_r(A, IRT_NONE, true))
                    return false;
                break;
            case OP_BNOT:
                if (!mark_r(Bv, IRT_INT, false) || !mark_r(A, IRT_INT, true))
                    return false;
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
                    if (k_dbl(cur_p, kx, &dv)) {
                        if (op != OP_ADDK && op != OP_SUBK && op != OP_MULK && op != OP_DIVK)
                            return false;
                        dbl_k = true;
                    } else if (k_int(cur_p, kx, &kv)) {
                        if ((op == OP_SHLK || op == OP_SHRK) && (kv < 0 || kv >= 48))
                            return false;
                        if ((op == OP_IDIVK || op == OP_MODK) && kv == 0)
                            return false;
                    } else {
                        return false;
                    }
                }
                bool is_div = (op == OP_DIV || op == OP_DIVK);
                if (!mark_r(Bv, IRT_INT, false))
                    return false;
                if (!isk && !mark_r(C, IRT_INT, false))
                    return false;
                if (!mark_r(A, (is_div || dbl_k) ? IRT_DBL : IRT_INT, true))
                    return false;
                break;
            }
            case OP_GETTABLE:
                if (!mark_r(Bv, IRT_VAL, false) || !mark_r(C, IRT_INT, false) || !mark_r(A, IRT_VAL, true))
                    return false;
                break;
            case OP_SETTABLE:
                if (!mark_r(A, IRT_VAL, false) || !mark_r(Bv, IRT_INT, false) || !mark_r(C, IRT_VAL, false))
                    return false;
                break;
            case OP_GETFIELD:
                if (pc > start_pc && (Op)i_op(cur_p->code[pc - 1]) == OP_EXTEND)
                    return false;
                if (!cur_p->ic_map || !cur_p->ics || cur_p->ic_map[pc] == 0xFFFFu)
                    return false;
                if (!mark_r(Bv, IRT_VAL, false) || !mark_r(A, IRT_VAL, true))
                    return false;
                break;
            case OP_SETFIELD:
                if (pc > start_pc && (Op)i_op(cur_p->code[pc - 1]) == OP_EXTEND)
                    return false;
                if (!cur_p->ic_map || !cur_p->ics || cur_p->ic_map[pc] == 0xFFFFu)
                    return false;
                if (!mark_r(Bv, IRT_VAL, false) || !mark_r(A, IRT_VAL, false))
                    return false;
                break;
            case OP_GETGLOBAL:
                if (!cur_p->ic_map || !cur_p->ics || cur_p->ic_map[pc] == 0xFFFFu)
                    return false;
                if (i_bx(inst) >= cur_p->nk || !v_is_ptr(cur_p->k[i_bx(inst)]))
                    return false;
                if (!mark_r(A, IRT_VAL, true))
                    return false;
                break;
            case OP_GETUPVAL:
                if (depth > 0 || Bv >= cur_p->nupvals)
                    return false;
                if (!mark_r(A, IRT_VAL, true))
                    return false;
                break;
            case OP_LEN:
                if (!mark_r(Bv, IRT_VAL, false) || !mark_r(A, IRT_INT, true))
                    return false;
                break;
            case OP_NEWTUPLE: {
                if (Bv < 1 || Bv > 8)
                    return false;
                for (int k = 0; k < Bv; k++) {
                    if (!mark_r(A + 1 + k, IRT_NONE, false))
                        return false;
                }
                if (!mark_r(A, IRT_VAL, true))
                    return false;
                break;
            }
            case OP_UNPACK_SEQUENCE: {
                if (i_k(inst) != 0 || C == 0 || C > 8)
                    return false;
                if (!mark_r(Bv, IRT_VAL, false))
                    return false;
                for (int k = 0; k < C; k++) {
                    if (!mark_r(A + k, IRT_NONE, true))
                        return false;
                }
                break;
            }
            case OP_FCMPLT:
            case OP_FCMPLE:
            case OP_FCMPGT:
            case OP_FCMPGE:
            case OP_FCMPEQ:
            case OP_FCMPNE: {
                if (depth != 0 || pc + 1 >= end_pc)
                    return false;
                Instruction h1 = cur_p->code[pc + 1];
                if ((Op)i_op(h1) != OP_JMPF || i_a(h1) != C)
                    return false;
                int64_t tgt = (int64_t)pc + 2 + i_sbx(h1);
                if (tgt <= (int64_t)pc + 1 || tgt > (int64_t)end_pc)
                    return false;
                if (!mark_r(A, IRT_INT, false) || !mark_r(Bv, IRT_INT, false))
                    return false;
                pc++; // 跳过紧随其后的 JMPF
                break;
            }
            case OP_JMPF:
            case OP_JMPT: {
                if (depth != 0)
                    return false;
                int64_t tgt = (int64_t)pc + 1 + i_sbx(inst);
                if (tgt <= (int64_t)pc || tgt > (int64_t)end_pc)
                    return false;
                if (!mark_r(A, IRT_INT, false))
                    return false;
                break;
            }
            case OP_JMP: {
                if (depth != 0)
                    return false;
                int64_t tgt = (int64_t)pc + 1 + i_sj(inst);
                if (fn->is_bridge && (tgt == (int64_t)H || tgt > (int64_t)end_pc)) {
                    return true;
                }
                if (tgt <= (int64_t)pc || tgt > (int64_t)end_pc)
                    return false;
                pc = (uint32_t)tgt - 1;
                break;
            }
            case OP_SELF: {
                if (pc > start_pc && (Op)i_op(cur_p->code[pc - 1]) == OP_EXTEND)
                    return false;
                if (!cur_p->ic_map || !cur_p->ics || cur_p->ic_map[pc] == 0xFFFFu)
                    return false;
                const ICSlot &ic = cur_p->ics[cur_p->ic_map[pc]];
                if (!ic_live(vm, ic) || ic.kind != 7 || (ic.ver2 & 1u) == 0 || !v_is_ptr(ic.val) ||
                    v_ptr(ic.val)->tt != T_FUNCTION)
                    return false;
                Shape *shp = (Shape *)(uintptr_t)(ic.key1 & 0x0000FFFFFFFFFFFFull);
                if (!shp)
                    return false;
                if (!mark_r(Bv, IRT_VAL, false) || !mark_r(A, IRT_VAL, true) || !mark_r(A + 1, IRT_VAL, true))
                    return false;
                pself[A] = {true, Bv, shp, (Function *)v_ptr(ic.val), ic.ver1};
                break;
            }
            case OP_CALL_GLOBAL:
            case OP_CALL:
            case OP_CALL_PY_EXACT:
            case OP_CALL_NATIVE_FAST: {
                if (Bv < 1)
                    return false;
                uint32_t eff_nargs = (uint32_t)Bv - 1;
                CallTarget ct;
                if (!resolve_call_target(vm, cur_p, pc, inst, (op == OP_CALL_GLOBAL) ? nullptr : &pself[A],
                                         eff_nargs, depth, &ct))
                    return false;
                if (op != OP_CALL_GLOBAL && !ct.is_self_method) {
                    if (!mark_r(A, IRT_VAL, false))
                        return false;
                }
                for (uint32_t k = 0; k < eff_nargs; k++) {
                    if (!mark_r(A + 1 + (int)k, IRT_NONE, false))
                        return false;
                }
                if (ct.is_builtin) {
                    if (!mark_r(A, (ct.bi == BI_LEN) ? IRT_INT : IRT_NONE, true))
                        return false;
                } else {
                    if (!mark_r(A, IRT_VAL, true))
                        return false;
                }
                pself[A].valid = false;
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }

    bool emit_body(Proto *cur_p, uint32_t start_pc, uint32_t end_pc, IRRef *cur_regs, IRType *cur_types,
                   int depth, uint32_t bail_pc_override) {
        PendingSelf pself[256] = {};
        for (uint32_t pc = start_pc; pc < end_pc; pc++) {
            uint32_t bail_pc = (bail_pc_override != 0xFFFFFFFFu) ? bail_pc_override : pc;
            Instruction inst = cur_p->code[pc];
            Op op = (Op)i_op(inst);
            int A = i_a(inst), Bv = i_b(inst), C = i_c(inst);
            switch (op) {
            case OP_LOADI: {
                if (cur_types[A] == IRT_DBL)
                    return false;
                IRRef kv = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, (uint64_t)(int64_t)i_sbx(inst));
                cur_regs[A] = (cur_types[A] == IRT_VAL) ? as_val(kv) : kv;
                break;
            }
            case OP_LOADK: {
                int64_t kv = 0;
                Value dv = 0;
                if (k_int(cur_p, i_bx(inst), &kv)) {
                    if (cur_types[A] == IRT_DBL)
                        return false;
                    IRRef r = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, (uint64_t)kv);
                    cur_regs[A] = (cur_types[A] == IRT_VAL) ? as_val(r) : r;
                } else if (k_dbl(cur_p, i_bx(inst), &dv)) {
                    IRRef r = fn->emit(IR_KDBL, IRT_DBL, IR_NONE, IR_NONE, 0, (uint64_t)dv);
                    cur_regs[A] = (cur_types[A] == IRT_VAL) ? as_val(r) : r;
                } else {
                    return false;
                }
                break;
            }
            case OP_MOVE: {
                IRRef src = cur_regs[Bv];
                if (src != IR_NONE && fn->insns[src].op == IR_VTUPLE) {
                    cur_regs[A] = src;
                    break;
                }
                if (cur_types[A] == IRT_INT)
                    cur_regs[A] = as_int(src, bail_pc);
                else if (cur_types[A] == IRT_DBL)
                    cur_regs[A] = as_dbl(src, bail_pc);
                else
                    cur_regs[A] = as_val(src, bail_pc);
                if (cur_regs[A] == IR_NONE)
                    return false;
                break;
            }
            case OP_ADDI:
            case OP_SUBI:
            case OP_MULI:
            case OP_IADDI:
            case OP_ISUBI:
            case OP_IMULI: {
                if (cur_types[A] == IRT_DBL)
                    return false;
                IRRef a = as_int(cur_regs[A], bail_pc);
                if (a == IR_NONE)
                    return false;
                IRRef imm = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, (uint64_t)(int64_t)i_sbx(inst));
                IROp iop = (op == OP_ADDI || op == OP_IADDI) ? IR_IADD
                           : (op == OP_SUBI || op == OP_ISUBI) ? IR_ISUB
                                                               : IR_IMUL;
                IRRef res = fn->emit(iop, IRT_INT, a, imm);
                emit_fits48(res, bail_pc);
                cur_regs[A] = (cur_types[A] == IRT_VAL) ? as_val(res) : res;
                break;
            }
            case OP_NEG: {
                if (cur_types[A] == IRT_DBL || cur_types[Bv] == IRT_DBL) {
                    IRRef b = as_dbl(cur_regs[Bv], bail_pc);
                    if (b == IR_NONE)
                        return false;
                    IRRef res = i_k(inst) ? b : fn->emit(IR_DNEG, IRT_DBL, b);
                    cur_regs[A] = (cur_types[A] == IRT_VAL) ? as_val(res) : res;
                } else {
                    if (cur_types[A] == IRT_DBL)
                        return false;
                    IRRef b = as_int(cur_regs[Bv], bail_pc);
                    if (b == IR_NONE)
                        return false;
                    IRRef res = i_k(inst) ? b : fn->emit(IR_INEG, IRT_INT, b);
                    if (!i_k(inst))
                        emit_fits48(res, bail_pc);
                    cur_regs[A] = (cur_types[A] == IRT_VAL) ? as_val(res) : res;
                }
                break;
            }
            case OP_BNOT: {
                if (cur_types[A] == IRT_DBL)
                    return false;
                IRRef b = as_int(cur_regs[Bv], bail_pc);
                if (b == IR_NONE)
                    return false;
                IRRef res = fn->emit(IR_IBNOT, IRT_INT, b);
                cur_regs[A] = (cur_types[A] == IRT_VAL) ? as_val(res) : res;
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
                    if (!k_int(cur_p, kx, &kv))
                        k_dbl_flag = k_dbl(cur_p, kx, &dv);
                }
                bool is_div = (op == OP_DIV || op == OP_DIVK);
                bool use_dbl = is_div || k_dbl_flag || cur_types[Bv] == IRT_DBL || (!isk && cur_types[C] == IRT_DBL);
                if (use_dbl) {
                    if (op != OP_ADD && op != OP_ADDK && op != OP_SUB && op != OP_SUBK &&
                        op != OP_MUL && op != OP_MULK && op != OP_DIV && op != OP_DIVK)
                        return false;
                    IRRef b = as_dbl(cur_regs[Bv], bail_pc);
                    IRRef c = isk ? (k_dbl_flag
                                         ? fn->emit(IR_KDBL, IRT_DBL, IR_NONE, IR_NONE, 0, (uint64_t)dv)
                                         : fn->emit(IR_I2D, IRT_DBL,
                                                    fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, (uint64_t)kv)))
                                  : as_dbl(cur_regs[C], bail_pc);
                    if (b == IR_NONE || c == IR_NONE)
                        return false;
                    if (is_div) {
                        uint32_t nz_snap = make_snap(bail_pc);
                        fn->emit(IR_GUARD_NZ, IRT_NONE, c, IR_NONE, 0, 0, nz_snap);
                    }
                    IROp dop = (op == OP_ADD || op == OP_ADDK)   ? IR_DADD
                               : (op == OP_SUB || op == OP_SUBK) ? IR_DSUB
                               : (op == OP_MUL || op == OP_MULK) ? IR_DMUL
                                                                 : IR_DDIV;
                    IRRef res = fn->emit(dop, IRT_DBL, b, c);
                    cur_regs[A] = (cur_types[A] == IRT_VAL) ? as_val(res) : res;
                } else {
                    if (cur_types[A] == IRT_DBL)
                        return false;
                    IRRef b = as_int(cur_regs[Bv], bail_pc);
                    IRRef c = isk ? fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, (uint64_t)kv)
                                  : as_int(cur_regs[C], bail_pc);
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
                        uint32_t nz_snap = make_snap(bail_pc);
                        fn->emit(IR_GUARD_NZ, IRT_NONE, c, IR_NONE, 0, 0, nz_snap);
                    }
                    if ((iop == IR_ISHL || iop == IR_ISHR) && isk && (kv < 0 || kv >= 48))
                        return false;
                    if ((iop == IR_ISHL || iop == IR_ISHR) && !isk) {
                        IRRef k0 = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, 0);
                        IRRef k48 = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, 48);
                        uint32_t sh_snap = make_snap(bail_pc);
                        fn->emit(IR_GUARD_ICMP, IRT_NONE, c, k0, IC_GE, 0, sh_snap);
                        fn->emit(IR_GUARD_ICMP, IRT_NONE, c, k48, IC_LT, 0, sh_snap);
                    }
                    uint32_t op_snap = (iop == IR_IMUL || iop == IR_ISHL) ? make_snap(bail_pc) : 0xFFFFFFFFu;
                    IRRef res = fn->emit(iop, IRT_INT, b, c, 0, 0, op_snap);
                    if (need_fits)
                        emit_fits48(res, bail_pc);
                    cur_regs[A] = (cur_types[A] == IRT_VAL) ? as_val(res) : res;
                }
                break;
            }
            case OP_GETTABLE: {
                IRRef raw_obj = cur_regs[Bv];
                if (raw_obj != IR_NONE && fn->insns[raw_obj].op == IR_VTUPLE) {
                    IRRef idx = as_int(cur_regs[C], bail_pc);
                    if (idx == IR_NONE || fn->insns[idx].op != IR_KINT)
                        return false;
                    const IRVTuple &vt = fn->vtuples[fn->insns[raw_obj].aux];
                    int64_t iv = (int64_t)fn->insns[idx].imm64;
                    int64_t vlen = (int64_t)vt.elems.size();
                    if (iv < 0)
                        iv += vlen;
                    if (iv < 0 || iv >= vlen)
                        return false;
                    IRRef elem = vt.elems[(size_t)iv];
                    if (cur_types[A] == IRT_INT)
                        cur_regs[A] = as_int(elem, bail_pc);
                    else if (cur_types[A] == IRT_DBL)
                        cur_regs[A] = as_dbl(elem, bail_pc);
                    else
                        cur_regs[A] = as_val(elem, bail_pc);
                    if (cur_regs[A] == IR_NONE)
                        return false;
                    break;
                }
                IRRef obj = as_val(raw_obj, bail_pc);
                IRRef idx = as_int(cur_regs[C], bail_pc);
                if (obj == IR_NONE || idx == IR_NONE)
                    return false;
                uint8_t exp_tt = T_LIST;
                ListStrat exp_strat = LIST_STRAT_GENERIC;
                if (depth == 0 && sample_base && (uint32_t)Bv < p->maxstack && v_is_ptr(sample_base[Bv])) {
                    GCObject *so = v_ptr(sample_base[Bv]);
                    if (so->tt == T_TUPLE) {
                        exp_tt = T_TUPLE;
                    } else if (so->tt == T_LIST) {
                        ListStrat st = list_strat((const List *)so);
                        if (st == LIST_STRAT_INT48 || st == LIST_STRAT_DOUBLE)
                            exp_strat = st;
                    }
                }
                uint32_t snap = make_snap(bail_pc);
                IRRef ptr = fn->emit(IR_GUARD_PTR_TT, IRT_PTR, obj, IR_NONE, exp_tt, 0, snap);
                if (exp_tt == T_LIST && exp_strat != LIST_STRAT_GENERIC)
                    fn->emit(IR_GUARD_LIST_STRAT, IRT_NONE, ptr, IR_NONE, (uint32_t)exp_strat, 0, snap);
                IRRef len = fn->emit(exp_tt == T_LIST ? IR_LIST_LEN : IR_TUPLE_LEN, IRT_INT, ptr);
                IRRef items = fn->emit(exp_tt == T_LIST ? IR_LIST_ITEMS : IR_TUPLE_ITEMS, IRT_PTR, ptr);
                IRRef nidx = fn->emit(IR_GUARD_RANGE, IRT_INT, idx, len, 0, 0, snap);
                IRRef loaded = fn->emit(IR_ARRAY_LOAD, IRT_VAL, items, nidx);
                if (cur_types[A] == IRT_INT)
                    cur_regs[A] = as_int(loaded, bail_pc);
                else if (cur_types[A] == IRT_DBL)
                    cur_regs[A] = as_dbl(loaded, bail_pc);
                else
                    cur_regs[A] = loaded;
                break;
            }
            case OP_SETTABLE: {
                IRRef obj = as_val(cur_regs[A], bail_pc);
                IRRef idx = as_int(cur_regs[Bv], bail_pc);
                IRRef val = as_val(cur_regs[C], bail_pc);
                if (obj == IR_NONE || idx == IR_NONE || val == IR_NONE)
                    return false;
                uint32_t snap = make_snap(bail_pc);
                IRRef ptr = fn->emit(IR_GUARD_PTR_TT, IRT_PTR, obj, IR_NONE, T_LIST, 0, snap);
                IRRef len = fn->emit(IR_LIST_LEN, IRT_INT, ptr);
                IRRef items = fn->emit(IR_LIST_ITEMS, IRT_PTR, ptr);
                IRRef nidx = fn->emit(IR_GUARD_RANGE, IRT_INT, idx, len, 0, 0, snap);
                fn->emit(IR_ARRAY_STORE, IRT_NONE, items, nidx, val, (uint64_t)ptr);
                break;
            }
            case OP_GETFIELD:
            case OP_SETFIELD: {
                uint16_t ic_idx = cur_p->ic_map[pc];
                ICSlot *ic = &cur_p->ics[ic_idx];
                if (!ic_live(vm, *ic) || ic->kind != 6)
                    return false;
                Shape *shp = (Shape *)(uintptr_t)(ic->key1 & 0x0000FFFFFFFFFFFFull);
                if (!shp)
                    return false;
                IRRef obj = as_val(cur_regs[Bv], bail_pc);
                if (obj == IR_NONE)
                    return false;
                uint32_t snap = make_snap(bail_pc);
                IRRef ptr = fn->emit(IR_GUARD_PTR_TT, IRT_PTR, obj, IR_NONE, T_INSTANCE, 0, snap);
                IRRef kstamp = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, ic->ver1);
                fn->emit(IR_GUARD_SHAPE, IRT_NONE, ptr, kstamp, ic->aux, (uint64_t)(uintptr_t)shp, snap);
                fn->uses_type_epoch = true;
                if (jit_val_is_young_movable(v_ptrv(shp)))
                    fn->uses_young_ic = true;
                else
                    fn->uses_old_ic = true;
                IRRef slots = fn->emit(IR_INST_SLOTS, IRT_PTR, ptr);
                if (op == OP_GETFIELD) {
                    IRRef loaded = fn->emit(IR_SLOT_LOAD, IRT_VAL, slots, IR_NONE, ic->aux, 0, snap);
                    if (cur_types[A] == IRT_INT)
                        cur_regs[A] = as_int(loaded, bail_pc);
                    else if (cur_types[A] == IRT_DBL)
                        cur_regs[A] = as_dbl(loaded, bail_pc);
                    else
                        cur_regs[A] = loaded;
                } else {
                    IRRef val = as_val(cur_regs[A], bail_pc);
                    if (val == IR_NONE)
                        return false;
                    fn->emit(IR_SLOT_STORE, IRT_NONE, slots, val, ic->aux, (uint64_t)ptr);
                }
                break;
            }
            case OP_GETGLOBAL: {
                uint16_t ic_idx = cur_p->ic_map[pc];
                if (depth > 0)
                    return false; // 内联函数内模块 globals 可能被遮蔽，不烘焙无 env->gen 校验的常量
                uint32_t snap = make_snap(bail_pc);
                IRRef loaded = fn->emit(IR_GLOBAL_LOAD, IRT_VAL, IR_NONE, IR_NONE, pc, (uint64_t)ic_idx, snap);
                if (cur_types[A] == IRT_INT)
                    cur_regs[A] = as_int(loaded, bail_pc);
                else if (cur_types[A] == IRT_DBL)
                    cur_regs[A] = as_dbl(loaded, bail_pc);
                else
                    cur_regs[A] = loaded;
                break;
            }
            case OP_GETUPVAL: {
                if (depth > 0 || Bv >= cur_p->nupvals)
                    return false;
                uint32_t snap = make_snap(bail_pc);
                IRRef loaded = fn->emit(IR_UPVAL_LOAD, IRT_VAL, IR_NONE, IR_NONE, Bv, 0, snap);
                if (cur_types[A] == IRT_INT)
                    cur_regs[A] = as_int(loaded, bail_pc);
                else if (cur_types[A] == IRT_DBL)
                    cur_regs[A] = as_dbl(loaded, bail_pc);
                else
                    cur_regs[A] = loaded;
                break;
            }
            case OP_LEN: {
                if (cur_types[A] == IRT_DBL)
                    return false;
                IRRef raw_obj = cur_regs[Bv];
                if (raw_obj != IR_NONE && fn->insns[raw_obj].op == IR_VTUPLE) {
                    uint64_t vlen = (uint64_t)fn->vtuples[fn->insns[raw_obj].aux].elems.size();
                    IRRef kref = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, vlen);
                    cur_regs[A] = (cur_types[A] == IRT_VAL) ? as_val(kref) : kref;
                    break;
                }
                IRRef obj = as_val(raw_obj);
                if (obj == IR_NONE)
                    return false;
                uint32_t snap = make_snap(bail_pc);
                IRRef len = fn->emit(IR_LEN_VAL, IRT_INT, obj, IR_NONE, 0, 0, snap);
                cur_regs[A] = (cur_types[A] == IRT_VAL) ? as_val(len) : len;
                break;
            }
            case OP_NEWTUPLE: {
                if (Bv < 1 || Bv > 8)
                    return false;
                IRVTuple vt;
                vt.elems.reserve((size_t)Bv);
                for (int k = 0; k < Bv; k++) {
                    IRRef er = cur_regs[A + 1 + k];
                    if (er == IR_NONE || fn->insns[er].type == IRT_VTUPLE)
                        return false;
                    vt.elems.push_back(er);
                }
                uint32_t vt_id = (uint32_t)fn->vtuples.size();
                fn->vtuples.push_back(std::move(vt));
                fn->stats.elided_allocs++;
                cur_regs[A] = fn->emit(IR_VTUPLE, IRT_VTUPLE, IR_NONE, IR_NONE, vt_id);
                break;
            }
            case OP_UNPACK_SEQUENCE: {
                if (i_k(inst) != 0 || C == 0 || C > 8)
                    return false;
                IRRef src = cur_regs[Bv];
                if (src == IR_NONE || fn->insns[src].op != IR_VTUPLE)
                    return false;
                const IRVTuple &vt = fn->vtuples[fn->insns[src].aux];
                if (vt.elems.size() != (size_t)C)
                    return false;
                for (int k = 0; k < C; k++) {
                    IRRef er = vt.elems[(size_t)k];
                    if (cur_types[A + k] == IRT_INT)
                        cur_regs[A + k] = as_int(er, bail_pc);
                    else if (cur_types[A + k] == IRT_DBL)
                        cur_regs[A + k] = as_dbl(er, bail_pc);
                    else
                        cur_regs[A + k] = as_val(er, bail_pc);
                    if (cur_regs[A + k] == IR_NONE)
                        return false;
                }
                break;
            }
            case OP_SELF: {
                uint16_t ic_idx = cur_p->ic_map[pc];
                const ICSlot &ic = cur_p->ics[ic_idx];
                if (!ic_live(vm, ic) || ic.kind != 7)
                    return false;
                Shape *shp = (Shape *)(uintptr_t)(ic.key1 & 0x0000FFFFFFFFFFFFull);
                if (!shp)
                    return false;
                IRRef recv = as_val(cur_regs[Bv], bail_pc);
                if (recv == IR_NONE)
                    return false;
                uint32_t snap = make_snap(bail_pc);
                IRRef rptr = fn->emit(IR_GUARD_PTR_TT, IRT_PTR, recv, IR_NONE, T_INSTANCE, 0, snap);
                IRRef kstamp = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, ic.ver1);
                fn->emit(IR_GUARD_SHAPE, IRT_NONE, rptr, kstamp, 0xFFFFFFFFu, (uint64_t)(uintptr_t)shp, snap);
                fn->uses_type_epoch = true;
                if (jit_val_is_young_movable(v_ptrv(shp)))
                    fn->uses_young_ic = true;
                else
                    fn->uses_old_ic = true;
                pself[A] = {true, A + 1, shp, (Function *)v_ptr(ic.val), ic.ver1};
                cur_regs[A + 1] = cur_regs[Bv];
                cur_regs[A] = fn->emit(IR_KVAL, IRT_VAL, IR_NONE, IR_NONE, 0, (uint64_t)ic.val);
                if (jit_val_is_young_movable(ic.val))
                    fn->uses_young_ic = true;
                else if (v_is_ptr(ic.val))
                    fn->uses_old_ic = true;
                break;
            }
            case OP_CALL_GLOBAL:
            case OP_CALL:
            case OP_CALL_PY_EXACT:
            case OP_CALL_NATIVE_FAST: {
                uint32_t eff_nargs = (uint32_t)Bv - 1;
                CallTarget ct;
                if (!resolve_call_target(vm, cur_p, pc, inst, (op == OP_CALL_GLOBAL) ? nullptr : &pself[A],
                                         eff_nargs, depth, &ct))
                    return false;
                uint32_t snap = make_snap(bail_pc);
                if (ct.is_builtin) {
                    if (op == OP_CALL_GLOBAL && depth > 0)
                        return false;
                    IRRef cval = (op == OP_CALL_GLOBAL)
                                     ? fn->emit(IR_GLOBAL_LOAD, IRT_VAL, IR_NONE, IR_NONE, pc, ct.global_ic_idx, snap)
                                     : as_val(cur_regs[A], bail_pc);
                    if (cval == IR_NONE)
                        return false;
                    fn->emit(IR_GUARD_VAL_EQ, IRT_NONE, cval, IR_NONE, 0, v_ptrv(ct.nat), snap);
                    if (jit_val_is_young_movable(v_ptrv(ct.nat)))
                        fn->uses_young_ic = true;
                    else
                        fn->uses_old_ic = true;
                    fn->uses_builtins_epoch = true;
                    IRRef res = IR_NONE;
                    if (ct.bi == BI_LEN) {
                        IRRef a0 = as_val(cur_regs[A + 1], bail_pc);
                        if (a0 == IR_NONE)
                            return false;
                        res = fn->emit(IR_LEN_VAL, IRT_INT, a0, IR_NONE, 0, 0, snap);
                    } else if (ct.bi == BI_ABS) {
                        IRRef a0 = cur_regs[A + 1];
                        if (a0 == IR_NONE)
                            return false;
                        if (fn->insns[a0].type == IRT_DBL) {
                            res = fn->emit(IR_DABS, IRT_DBL, a0);
                        } else {
                            IRRef ia = as_int(a0, bail_pc);
                            if (ia == IR_NONE)
                                return false;
                            res = fn->emit(IR_IABS, IRT_INT, ia);
                            emit_fits48(res, bail_pc);
                        }
                    } else {
                        IRRef a0 = cur_regs[A + 1];
                        IRRef a1 = cur_regs[A + 2];
                        if (a0 == IR_NONE || a1 == IR_NONE)
                            return false;
                        IRType t0 = fn->insns[a0].type;
                        IRType t1 = fn->insns[a1].type;
                        if (t0 == IRT_DBL && t1 == IRT_DBL) {
                            res = fn->emit(ct.bi == BI_MIN ? IR_DMIN : IR_DMAX, IRT_DBL, a0, a1);
                        } else if (t0 == IRT_INT && t1 == IRT_INT) {
                            res = fn->emit(ct.bi == BI_MIN ? IR_IMIN : IR_IMAX, IRT_INT, a0, a1);
                        } else {
                            return false;
                        }
                    }
                    if (cur_types[A] == IRT_INT)
                        cur_regs[A] = as_int(res, bail_pc);
                    else if (cur_types[A] == IRT_DBL)
                        cur_regs[A] = as_dbl(res, bail_pc);
                    else
                        cur_regs[A] = as_val(res, bail_pc);
                    if (cur_regs[A] == IR_NONE)
                        return false;
                    pself[A].valid = false;
                    break;
                }

                // 内联 Python 函数或实例方法
                Proto *cp = ct.py_fn->p;
                if (ct.is_self_method) {
                    IRRef recv = as_val(cur_regs[ct.self_recv_reg], bail_pc);
                    if (recv == IR_NONE)
                        return false;
                    IRRef rptr = fn->emit(IR_GUARD_PTR_TT, IRT_PTR, recv, IR_NONE, T_INSTANCE, 0, snap);
                    IRRef kstamp = fn->emit(IR_KINT, IRT_INT, IR_NONE, IR_NONE, 0, ct.self_stamp);
                    fn->emit(IR_GUARD_SHAPE, IRT_NONE, rptr, kstamp, 0xFFFFFFFFu, (uint64_t)(uintptr_t)ct.self_shp, snap);
                    fn->uses_type_epoch = true;
                    if (jit_val_is_young_movable(v_ptrv(ct.self_shp)))
                        fn->uses_young_ic = true;
                    else
                        fn->uses_old_ic = true;
                } else if (op == OP_CALL_GLOBAL) {
                    if (depth > 0)
                        return false;
                    IRRef gfn = fn->emit(IR_GLOBAL_LOAD, IRT_VAL, IR_NONE, IR_NONE, pc, ct.global_ic_idx, snap);
                    fn->emit(IR_GUARD_VAL_EQ, IRT_NONE, gfn, IR_NONE, 0, v_ptrv(ct.py_fn), snap);
                    if (jit_val_is_young_movable(v_ptrv(ct.py_fn)))
                        fn->uses_young_ic = true;
                    else
                        fn->uses_old_ic = true;
                } else {
                    IRRef cval = as_val(cur_regs[A], bail_pc);
                    if (cval == IR_NONE)
                        return false;
                    fn->emit(IR_GUARD_VAL_EQ, IRT_NONE, cval, IR_NONE, 0, v_ptrv(ct.py_fn), snap);
                    if (jit_val_is_young_movable(v_ptrv(ct.py_fn)))
                        fn->uses_young_ic = true;
                    else
                        fn->uses_old_ic = true;
                }

                IRType child_types[256] = {};
                IRRef child_regs[256] = {};
                for (int r = 0; r < 256; r++) {
                    child_types[r] = IRT_NONE;
                    child_regs[r] = IR_NONE;
                }
                for (uint32_t k = 0; k < eff_nargs; k++) {
                    IRRef ar = cur_regs[A + 1 + (int)k];
                    if (ar == IR_NONE)
                        return false;
                    child_regs[k] = ar;
                    child_types[k] = fn->insns[ar].type;
                }
                if (!scan_straight(cp, 0, cp->ncode - 1, child_types, nullptr, nullptr, depth + 1))
                    return false;
                for (int r = 0; r < 256; r++) {
                    if (child_types[r] == IRT_NONE)
                        child_types[r] = IRT_INT;
                }
                // 保持入参类型与传参一致（必要时转换）
                for (uint32_t k = 0; k < eff_nargs; k++) {
                    if (child_types[k] == IRT_INT)
                        child_regs[k] = as_int(child_regs[k], bail_pc);
                    else if (child_types[k] == IRT_DBL)
                        child_regs[k] = as_dbl(child_regs[k], bail_pc);
                    else
                        child_regs[k] = as_val(child_regs[k], bail_pc);
                    if (child_regs[k] == IR_NONE)
                        return false;
                }
                if (!emit_body(cp, 0, cp->ncode - 1, child_regs, child_types, depth + 1, bail_pc))
                    return false;
                Instruction ret_inst = cp->code[cp->ncode - 1];
                IRRef ret_ref = child_regs[i_a(ret_inst)];
                if (ret_ref == IR_NONE)
                    return false;
                if (fn->insns[ret_ref].op == IR_VTUPLE) {
                    cur_regs[A] = ret_ref;
                } else if (cur_types[A] == IRT_INT)
                    cur_regs[A] = as_int(ret_ref, bail_pc);
                else if (cur_types[A] == IRT_DBL)
                    cur_regs[A] = as_dbl(ret_ref, bail_pc);
                else
                    cur_regs[A] = as_val(ret_ref, bail_pc);
                if (cur_regs[A] == IR_NONE)
                    return false;
                pself[A].valid = false;
                break;
            }
            case OP_FCMPLT:
            case OP_FCMPLE:
            case OP_FCMPGT:
            case OP_FCMPGE:
            case OP_FCMPEQ:
            case OP_FCMPNE: {
                Instruction h1 = cur_p->code[pc + 1];
                uint32_t tgt = (uint32_t)((int64_t)pc + 2 + i_sbx(h1));
                IRCond cc = fcmp_to_cond(op);
                uint32_t snap = make_snap(tgt);
                if (cur_types[A] == IRT_DBL || cur_types[Bv] == IRT_DBL) {
                    IRRef a = as_dbl(cur_regs[A], bail_pc);
                    IRRef b = as_dbl(cur_regs[Bv], bail_pc);
                    if (a == IR_NONE || b == IR_NONE)
                        return false;
                    IRRef g = fn->emit(IR_GUARD_DCMP, IRT_NONE, a, b, cc, 0, snap);
                    fn->insns[g].flags |= 4u;
                } else {
                    IRRef a = as_int(cur_regs[A], bail_pc);
                    IRRef b = as_int(cur_regs[Bv], bail_pc);
                    if (a == IR_NONE || b == IR_NONE)
                        return false;
                    IRRef g = fn->emit(IR_GUARD_ICMP, IRT_NONE, a, b, cc, 0, snap);
                    fn->insns[g].flags |= 4u;
                }
                pc++; // 跳过紧随其后的 JMPF
                break;
            }
            case OP_JMPF:
            case OP_JMPT: {
                uint32_t tgt = (uint32_t)((int64_t)pc + 1 + i_sbx(inst));
                uint32_t snap = make_snap(tgt);
                IRRef cond = cur_regs[A];
                if (cond == IR_NONE)
                    return false;
                uint32_t deopt_snap = 0;
                uint8_t extra_flags = 4u;
                if (fn->insns[cond].type == IRT_VAL) {
                    deopt_snap = make_snap(bail_pc);
                    extra_flags |= 8u;
                }
                IRRef g = fn->emit(op == OP_JMPF ? IR_GUARD_TRUE : IR_GUARD_FALSE, IRT_NONE, cond, IR_NONE,
                                   deopt_snap, 0, snap);
                fn->insns[g].flags |= extra_flags;
                break;
            }
            case OP_JMP: {
                int64_t tgt = (int64_t)pc + 1 + i_sj(inst);
                if (fn->is_bridge && (tgt == (int64_t)H || tgt > (int64_t)end_pc)) {
                    fn->exit_pc = (uint32_t)tgt;
                    return true;
                }
                pc = (uint32_t)tgt - 1;
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }

    void propagate_reg_types(Proto *p, uint32_t from_pc, uint32_t to_pc, IRType *reg_type) {
        for (int pass = 0; pass < 4; pass++) {
            for (uint32_t pc = from_pc; pc < to_pc; pc++) {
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
                    else if (reg_type[A] == IRT_DBL)
                        reg_type[A] = IRT_VAL;
                } else if (op == OP_LOADI || op == OP_ADDI || op == OP_SUBI || op == OP_MULI ||
                           op == OP_IADDI || op == OP_ISUBI || op == OP_IMULI || op == OP_BNOT ||
                           op == OP_IDIV || op == OP_IDIVK || op == OP_MOD || op == OP_MODK ||
                           op == OP_BAND || op == OP_BANDK || op == OP_BOR || op == OP_BORK ||
                           op == OP_BXOR || op == OP_BXORK || op == OP_SHL || op == OP_SHLK ||
                           op == OP_SHR || op == OP_SHRK || op == OP_LEN) {
                    if (reg_type[A] == IRT_DBL)
                        reg_type[A] = IRT_VAL;
                } else if (op == OP_LOADK) {
                    int64_t kv_tmp = 0;
                    if (k_int(p, i_bx(inst), &kv_tmp) && reg_type[A] == IRT_DBL)
                        reg_type[A] = IRT_VAL;
                } else if (op == OP_FORLOOP_II) {
                    if (reg_type[A] == IRT_DBL)
                        reg_type[A] = IRT_VAL;
                    if (Bv < 256 && reg_type[Bv] == IRT_DBL)
                        reg_type[Bv] = IRT_VAL;
                }
            }
        }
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

        for (int r = 0; r < 256; r++) {
            reg_type[r] = IRT_NONE;
            reg_live[r] = false;
            reg_written[r] = false;
            reg_val[r] = IR_NONE;
            phi_refs[r] = IR_NONE;
        }

        auto mark_h = [&](int r, IRType hint, bool written) {
            if (r < 0 || r >= 256)
                return false;
            reg_live[r] = true;
            if (written)
                reg_written[r] = true;
            if (hint == IRT_VAL)
                reg_type[r] = IRT_VAL;
            else if (hint == IRT_DBL && reg_type[r] != IRT_VAL)
                reg_type[r] = IRT_DBL;
            else if (hint == IRT_INT && reg_type[r] == IRT_NONE)
                reg_type[r] = IRT_INT;
            return true;
        };

        if (head_for) {
            int fA = i_a(hi), fB = i_b(hi);
            if (fA + 2 >= 256)
                return false;
            mark_h(fA, IRT_INT, true);
            mark_h(fA + 1, IRT_INT, false);
            mark_h(fA + 2, IRT_INT, false);
            mark_h(fB, IRT_INT, true);
        } else if (head_fcmp) {
            mark_h(i_a(hi), IRT_INT, false);
            mark_h(i_b(hi), IRT_INT, false);
        }

        if (!scan_straight(p, body_start, B, reg_type, reg_live, reg_written, 0))
            return false;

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
        propagate_reg_types(p, body_start, B, reg_type);

        fn->proto = p;
        fn->entry_pc = H;
        fn->backedge_pc = B;
        fn->exit_pc = exit_pc;

        IRRef init_vals[256] = {};
        for (int r = 0; r < 256; r++) {
            if (!reg_live[r])
                continue;
            IROp sop = (reg_type[r] == IRT_DBL) ? IR_SLOAD_DBL : (reg_type[r] == IRT_VAL ? IR_SLOAD_VAL : IR_SLOAD_INT);
            uint32_t snap = (uint32_t)fn->snaps.size();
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

        if (!emit_body(p, body_start, B, reg_val, reg_type, 0, 0xFFFFFFFFu))
            return false;

        for (int r = 0; r < 256; r++) {
            if (phi_refs[r] != IR_NONE) {
                if (reg_val[r] == IR_NONE || fn->insns[reg_val[r]].type == IRT_VTUPLE ||
                    fn->insns[reg_val[r]].type != fn->insns[phi_refs[r]].type)
                    return false;
                fn->insns[phi_refs[r]].op2 = reg_val[r];
            }
        }
        return true;
    }

    bool build_bridge(uint32_t start_pc) {
        if (!p || start_pc >= B || B >= p->ncode)
            return false;
        fn->proto = p;
        fn->entry_pc = H;
        fn->backedge_pc = B;
        fn->exit_pc = H;
        fn->is_bridge = true;
        fn->loop_pos = 0;

        for (int r = 0; r < 256; r++) {
            reg_type[r] = IRT_NONE;
            reg_live[r] = false;
            reg_written[r] = false;
            reg_val[r] = IR_NONE;
            phi_refs[r] = IR_NONE;
        }
        if (!scan_straight(p, start_pc, B, reg_type, reg_live, reg_written, 0))
            return false;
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
        propagate_reg_types(p, start_pc, B, reg_type);
        for (int r = 0; r < 256; r++) {
            if (!reg_live[r])
                continue;
            IROp sop = (reg_type[r] == IRT_DBL) ? IR_SLOAD_DBL : (reg_type[r] == IRT_VAL ? IR_SLOAD_VAL : IR_SLOAD_INT);
            uint32_t snap = (uint32_t)fn->snaps.size();
            IRSnapshot s;
            s.pc = start_pc;
            fn->snaps.push_back(std::move(s));
            reg_val[r] = fn->emit(sop, reg_type[r], IR_NONE, IR_NONE, (uint32_t)r, 0, snap);
        }
        if (!emit_body(p, start_pc, B, reg_val, reg_type, 0, 0xFFFFFFFFu))
            return false;
        fn->bridge_exit_snap = make_snap(fn->exit_pc);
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

bool jit_ir_build_bridge(VM &vm, Proto *p, Value *sample_base, uint32_t start_pc, uint32_t H, uint32_t B, IRFunc *out) {
    if (!out)
        return false;
    *out = IRFunc{};
    IRBuilder b{vm, p, sample_base, H, B, 0, out};
    return b.build_bridge(start_pc);
}

} // namespace jit
} // namespace pyl

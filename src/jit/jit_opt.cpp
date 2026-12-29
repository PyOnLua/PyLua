// jit_opt.cpp — Phase 1B 线性 SSA IR 优化 Pass：
//   1. Loop Peeling（首轮剥离：Preamble + IR_LOOP + Body）
//   2. GVN / CSE + 冗余 Guard 消除 + LICM
//   3. intbounds 范围分析（消除安全的 IR_FITS48 与 IR_GUARD_RANGE 负索引/越界检查）
//   4. DCE（死代码消除）

#include "jit_ir.h"
#include <algorithm>
#include <climits>
#include <cstdint>
#include <vector>

namespace pyl {
namespace jit {

namespace {

static constexpr int64_t INT48_MIN_VAL = -(1LL << 47);
static constexpr int64_t INT48_MAX_VAL = (1LL << 47) - 1;

static int64_t clamp_i64(__int128 v) {
    if (v < (__int128)(INT64_MIN / 2))
        return INT64_MIN / 2;
    if (v > (__int128)(INT64_MAX / 2))
        return INT64_MAX / 2;
    return (int64_t)v;
}

static uint32_t clone_snap(IRFunc &fn, uint32_t orig_snap, const std::vector<IRRef> &remap) {
    if (orig_snap >= fn.snaps.size())
        return 0xFFFFFFFFu;
    IRSnapshot ns;
    ns.pc = fn.snaps[orig_snap].pc;
    ns.entries.reserve(fn.snaps[orig_snap].entries.size());
    for (const IRSnapEntry &e : fn.snaps[orig_snap].entries) {
        IRRef r = (e.ref < remap.size()) ? remap[e.ref] : e.ref;
        ns.entries.push_back({e.bc_reg, r});
    }
    uint32_t id = (uint32_t)fn.snaps.size();
    fn.snaps.push_back(std::move(ns));
    return id;
}

// Pass 1: Loop Peeling
static void pass_loop_peeling(IRFunc &fn) {
    if (fn.is_bridge || fn.peeled || fn.loop_pos >= fn.insns.size())
        return;
    const uint32_t n = (uint32_t)fn.insns.size();
    const uint32_t lp = fn.loop_pos;
    if (fn.insns[lp].op != IR_LOOP)
        return;

    std::vector<IRInst> new_insns;
    new_insns.reserve(n * 2);

    // 1. 保留 [0, lp) 的 SLOADs
    std::vector<IRRef> remap(n, IR_NONE);
    for (uint32_t i = 0; i < lp; i++) {
        remap[i] = (IRRef)new_insns.size();
        new_insns.push_back(fn.insns[i]);
    }

    // 2. 确定 PHI 区间 [lp+1, body_start)
    uint32_t body_start = lp + 1;
    while (body_start < n && fn.insns[body_start].op == IR_PHI) {
        IRRef init_ref = fn.insns[body_start].op1;
        remap[body_start] = (init_ref < remap.size()) ? remap[init_ref] : init_ref;
        body_start++;
    }

    auto map_ref = [&](IRRef r) -> IRRef {
        if (r == IR_NONE || r >= remap.size())
            return r;
        return remap[r];
    };

    // 3. 克隆 [body_start, n) 作为 Preamble（跳过 IR_POLL）
    for (uint32_t i = body_start; i < n; i++) {
        const IRInst &orig = fn.insns[i];
        if (orig.op == IR_POLL || orig.op == IR_NOP)
            continue;
        IRInst pre = orig;
        pre.op1 = map_ref(orig.op1);
        pre.op2 = map_ref(orig.op2);
        if (orig.op == IR_ARRAY_STORE) {
            pre.aux = map_ref(orig.aux);
            pre.imm64 = (uint64_t)map_ref((IRRef)orig.imm64);
        } else if (orig.op == IR_SLOT_STORE) {
            pre.imm64 = (uint64_t)map_ref((IRRef)orig.imm64);
        } else if ((orig.op == IR_VTUPLE || orig.op == IR_ALLOC_TUPLE) && orig.aux < fn.vtuples.size()) {
            IRVTuple nvt;
            nvt.elems.reserve(fn.vtuples[orig.aux].elems.size());
            for (IRRef er : fn.vtuples[orig.aux].elems)
                nvt.elems.push_back(map_ref(er));
            pre.aux = (uint32_t)fn.vtuples.size();
            fn.vtuples.push_back(std::move(nvt));
        }
        pre.snap_id = clone_snap(fn, orig.snap_id, remap);
        if (ir_has_deopt_snap(orig))
            pre.aux = clone_snap(fn, orig.aux, remap);
        IRRef dst_id = (IRRef)new_insns.size();
        new_insns.push_back(pre);
        remap[i] = dst_id;
    }

    // 4. 插入 IR_LOOP 并更新 PHI
    uint32_t new_lp = (uint32_t)new_insns.size();
    new_insns.push_back(fn.insns[lp]);

    std::vector<IRRef> body_remap(n, IR_NONE);
    for (uint32_t i = 0; i < lp; i++)
        body_remap[i] = i; // SLOAD 位置不变

    for (uint32_t i = lp + 1; i < body_start; i++) {
        IRInst phi = fn.insns[i];
        phi.op1 = map_ref(phi.op2); // Preamble 末尾值作为循环体初始值
        IRRef phi_id = (IRRef)new_insns.size();
        new_insns.push_back(phi);
        body_remap[i] = phi_id;
    }

    // 5. 克隆 [body_start, n) 作为 Loop Body
    for (uint32_t i = body_start; i < n; i++) {
        const IRInst &orig = fn.insns[i];
        if (orig.op == IR_NOP)
            continue;
        IRInst b = orig;
        auto bmap = [&](IRRef r) -> IRRef {
            if (r == IR_NONE || r >= body_remap.size())
                return r;
            return body_remap[r];
        };
        b.op1 = bmap(orig.op1);
        b.op2 = bmap(orig.op2);
        if (orig.op == IR_ARRAY_STORE) {
            b.aux = bmap(orig.aux);
            b.imm64 = (uint64_t)bmap((IRRef)orig.imm64);
        } else if (orig.op == IR_SLOT_STORE) {
            b.imm64 = (uint64_t)bmap((IRRef)orig.imm64);
        } else if ((orig.op == IR_VTUPLE || orig.op == IR_ALLOC_TUPLE) && orig.aux < fn.vtuples.size()) {
            IRVTuple nvt;
            nvt.elems.reserve(fn.vtuples[orig.aux].elems.size());
            for (IRRef er : fn.vtuples[orig.aux].elems)
                nvt.elems.push_back(bmap(er));
            b.aux = (uint32_t)fn.vtuples.size();
            fn.vtuples.push_back(std::move(nvt));
        }
        b.snap_id = clone_snap(fn, orig.snap_id, body_remap);
        if (ir_has_deopt_snap(orig))
            b.aux = clone_snap(fn, orig.aux, body_remap);
        IRRef dst_id = (IRRef)new_insns.size();
        new_insns.push_back(b);
        body_remap[i] = dst_id;
    }

    // 回填 Loop Body PHI 的 op2
    for (uint32_t i = lp + 1; i < body_start; i++) {
        IRRef new_phi_id = body_remap[i];
        IRRef orig_back = fn.insns[i].op2;
        if (orig_back < body_remap.size() && body_remap[orig_back] != IR_NONE)
            new_insns[new_phi_id].op2 = body_remap[orig_back];
    }

    fn.insns = std::move(new_insns);
    fn.loop_pos = new_lp;
    fn.peeled = true;
}

static bool is_cse_eligible(IROp op) {
    switch (op) {
    case IR_KINT:
    case IR_KDBL:
    case IR_KVAL:
    case IR_KPTR:
    case IR_I2D:
    case IR_UNBOX_INT:
    case IR_UNBOX_DBL:
    case IR_BOX_INT:
    case IR_BOX_DBL:
    case IR_GUARD_PTR_TT:
    case IR_GUARD_SHAPE:
    case IR_GUARD_VAL_EQ:
    case IR_GUARD_LIST_STRAT:
    case IR_LIST_LEN:
    case IR_LIST_ITEMS:
    case IR_TUPLE_LEN:
    case IR_TUPLE_ITEMS:
    case IR_INST_SLOTS:
    case IR_GLOBAL_LOAD:
    case IR_UPVAL_LOAD:
        return true;
    default:
        return false;
    }
}

static bool is_guard_op(IROp op) {
    return op == IR_GUARD_ICMP || op == IR_GUARD_DCMP || op == IR_GUARD_TRUE || op == IR_GUARD_FALSE ||
           op == IR_GUARD_PTR_TT || op == IR_GUARD_SHAPE || op == IR_GUARD_RANGE || op == IR_GUARD_NZ ||
           op == IR_GUARD_VAL_EQ || op == IR_GUARD_LIST_STRAT;
}

// Pass 2: GVN / CSE + 冗余 Guard 消除 + LICM
static void pass_gvn_licm(IRFunc &fn) {
    const uint32_t n = (uint32_t)fn.insns.size();
    std::vector<IRRef> subst(n, IR_NONE);
    std::vector<uint32_t> store_epoch(n, 0);
    for (uint32_t i = 0; i < n; i++)
        subst[i] = i;

    auto norm = [&](IRRef r) -> IRRef {
        if (r == IR_NONE || r >= n)
            return r;
        return subst[r];
    };

    uint32_t cur_store_epoch = 0;
    for (uint32_t i = 0; i < n; i++) {
        IRInst &ins = fn.insns[i];
        if (ins.flags & 1u)
            continue;
        if (ins.op == IR_ARRAY_STORE)
            cur_store_epoch++;
        store_epoch[i] = cur_store_epoch;
        ins.op1 = norm(ins.op1);
        ins.op2 = norm(ins.op2);
        if (ins.op == IR_ARRAY_STORE) {
            ins.aux = norm(ins.aux);
            ins.imm64 = (uint64_t)norm((IRRef)ins.imm64);
        } else if (ins.op == IR_SLOT_STORE) {
            ins.imm64 = (uint64_t)norm((IRRef)ins.imm64);
        } else if ((ins.op == IR_VTUPLE || ins.op == IR_ALLOC_TUPLE) && ins.aux < fn.vtuples.size()) {
            for (IRRef &er : fn.vtuples[ins.aux].elems)
                er = norm(er);
        }
        if (ins.snap_id < fn.snaps.size()) {
            for (IRSnapEntry &e : fn.snaps[ins.snap_id].entries)
                e.ref = norm(e.ref);
        }
        if (ir_has_deopt_snap(ins) && ins.aux < fn.snaps.size()) {
            for (IRSnapEntry &e : fn.snaps[ins.aux].entries)
                e.ref = norm(e.ref);
        }

        if (!is_cse_eligible(ins.op))
            continue;

        // 在支配区域 [0, i) 中查找等价指令（Preamble 支配 Loop Body）
        for (uint32_t j = 0; j < i; j++) {
            const IRInst &prev = fn.insns[j];
            if ((prev.flags & 1u) || prev.op == IR_NOP)
                continue;
            if (ins.op == IR_GUARD_LIST_STRAT && store_epoch[j] != cur_store_epoch)
                continue;
            if (prev.op == ins.op && prev.type == ins.type && prev.aux == ins.aux && prev.op1 == ins.op1 &&
                prev.op2 == ins.op2 && prev.imm64 == ins.imm64) {
                subst[i] = j;
                ins.op = IR_NOP;
                ins.flags |= 1u;
                if (is_guard_op(prev.op))
                    fn.stats.peeled_guards++;
                else
                    fn.stats.dead_ops++;
                break;
            }
        }
    }
    for (uint32_t i = 0; i < n; i++) {
        IRInst &ins = fn.insns[i];
        if (!(ins.flags & 1u) && ins.op == IR_PHI) {
            ins.op1 = norm(ins.op1);
            ins.op2 = norm(ins.op2);
        }
    }
    if (fn.is_bridge && fn.bridge_exit_snap < fn.snaps.size()) {
        for (IRSnapEntry &e : fn.snaps[fn.bridge_exit_snap].entries)
            e.ref = norm(e.ref);
    }
}

// Pass 3: intbounds 整数范围分析
static void pass_intbounds(IRFunc &fn) {
    const uint32_t n = (uint32_t)fn.insns.size();
    for (uint32_t i = 0; i < n; i++) {
        IRInst &ins = fn.insns[i];
        ins.min_val = INT64_MIN / 2;
        ins.max_val = INT64_MAX / 2;
    }

    // 迭代传播范围（最多 4 轮，覆盖 PHI 回边收敛）
    for (int iter = 0; iter < 4; iter++) {
        for (uint32_t i = 0; i < n; i++) {
            IRInst &ins = fn.insns[i];
            if ((ins.flags & 1u) || ins.op == IR_NOP)
                continue;
            switch (ins.op) {
            case IR_KINT:
                ins.min_val = (int64_t)ins.imm64;
                ins.max_val = (int64_t)ins.imm64;
                break;
            case IR_SLOAD_INT:
            case IR_UNBOX_INT:
                ins.min_val = INT48_MIN_VAL;
                ins.max_val = INT48_MAX_VAL;
                break;
            case IR_LIST_LEN:
            case IR_TUPLE_LEN:
            case IR_LEN_VAL:
                ins.min_val = 0;
                ins.max_val = INT32_MAX;
                break;
            case IR_GUARD_RANGE: {
                int64_t lmax = fn.insns[ins.op2].max_val;
                ins.min_val = 0;
                ins.max_val = (lmax > 0) ? (lmax - 1) : 0;
                break;
            }
            case IR_PHI: {
                int64_t mn = INT48_MIN_VAL, mx = INT48_MAX_VAL;
                if (ins.op1 < n && ins.op2 < n) {
                    int64_t a1 = fn.insns[ins.op1].min_val, a2 = fn.insns[ins.op1].max_val;
                    int64_t b1 = fn.insns[ins.op2].min_val, b2 = fn.insns[ins.op2].max_val;
                    mn = std::max(INT48_MIN_VAL, std::min(a1, b1));
                    mx = std::min(INT48_MAX_VAL, std::max(a2, b2));
                }
                ins.min_val = mn;
                ins.max_val = mx;
                break;
            }
            case IR_IADD:
                ins.min_val = clamp_i64((__int128)fn.insns[ins.op1].min_val + fn.insns[ins.op2].min_val);
                ins.max_val = clamp_i64((__int128)fn.insns[ins.op1].max_val + fn.insns[ins.op2].max_val);
                break;
            case IR_ISUB:
                ins.min_val = clamp_i64((__int128)fn.insns[ins.op1].min_val - fn.insns[ins.op2].max_val);
                ins.max_val = clamp_i64((__int128)fn.insns[ins.op1].max_val - fn.insns[ins.op2].min_val);
                break;
            case IR_IMUL: {
                __int128 a1 = fn.insns[ins.op1].min_val, a2 = fn.insns[ins.op1].max_val;
                __int128 b1 = fn.insns[ins.op2].min_val, b2 = fn.insns[ins.op2].max_val;
                __int128 p1 = a1 * b1, p2 = a1 * b2, p3 = a2 * b1, p4 = a2 * b2;
                ins.min_val = clamp_i64(std::min(std::min(p1, p2), std::min(p3, p4)));
                ins.max_val = clamp_i64(std::max(std::max(p1, p2), std::max(p3, p4)));
                break;
            }
            case IR_IBAND: {
                int64_t b1 = fn.insns[ins.op2].min_val, b2 = fn.insns[ins.op2].max_val;
                int64_t a1 = fn.insns[ins.op1].min_val, a2 = fn.insns[ins.op1].max_val;
                if (b1 == b2 && b1 >= 0) {
                    ins.min_val = 0;
                    ins.max_val = b1;
                } else if (a1 == a2 && a1 >= 0) {
                    ins.min_val = 0;
                    ins.max_val = a1;
                } else {
                    ins.min_val = INT48_MIN_VAL;
                    ins.max_val = INT48_MAX_VAL;
                }
                break;
            }
            case IR_ISHR: {
                int64_t s1 = fn.insns[ins.op2].min_val, s2 = fn.insns[ins.op2].max_val;
                if (s1 == s2 && s1 >= 0 && s1 < 48) {
                    ins.min_val = fn.insns[ins.op1].min_val >> s1;
                    ins.max_val = fn.insns[ins.op1].max_val >> s1;
                }
                break;
            }
            case IR_INEG:
                ins.min_val = clamp_i64(-(__int128)fn.insns[ins.op1].max_val);
                ins.max_val = clamp_i64(-(__int128)fn.insns[ins.op1].min_val);
                break;
            case IR_IABS: {
                int64_t a1 = fn.insns[ins.op1].min_val, a2 = fn.insns[ins.op1].max_val;
                if (a1 >= 0) {
                    ins.min_val = a1;
                    ins.max_val = a2;
                } else if (a2 <= 0) {
                    ins.min_val = clamp_i64(-(__int128)a2);
                    ins.max_val = clamp_i64(-(__int128)a1);
                } else {
                    ins.min_val = 0;
                    ins.max_val = std::max(clamp_i64(-(__int128)a1), a2);
                }
                break;
            }
            case IR_IMIN:
                ins.min_val = std::min(fn.insns[ins.op1].min_val, fn.insns[ins.op2].min_val);
                ins.max_val = std::min(fn.insns[ins.op1].max_val, fn.insns[ins.op2].max_val);
                break;
            case IR_IMAX:
                ins.min_val = std::max(fn.insns[ins.op1].min_val, fn.insns[ins.op2].min_val);
                ins.max_val = std::max(fn.insns[ins.op1].max_val, fn.insns[ins.op2].max_val);
                break;
            default:
                break;
            }
        }
    }

    // 路径敏感前向收紧并消除可证明不溢出的 IR_FITS48 / 收紧 IR_GUARD_RANGE
    std::vector<int64_t> cur_min(n), cur_max(n);
    for (uint32_t i = 0; i < n; i++) {
        cur_min[i] = fn.insns[i].min_val;
        cur_max[i] = fn.insns[i].max_val;
    }
    for (uint32_t i = 0; i < n; i++) {
        IRInst &ins = fn.insns[i];
        if ((ins.flags & 1u) || ins.op == IR_NOP)
            continue;
        if (ins.op == IR_GUARD_ICMP) {
            IRRef lhs = ins.op1, rhs = ins.op2;
            if (lhs < n && rhs < n) {
                if (ins.aux == IC_LT && cur_max[rhs] < INT48_MAX_VAL) {
                    if (cur_max[lhs] >= cur_max[rhs])
                        cur_max[lhs] = cur_max[rhs] - 1;
                } else if (ins.aux == IC_LE && cur_max[rhs] < INT48_MAX_VAL) {
                    if (cur_max[lhs] > cur_max[rhs])
                        cur_max[lhs] = cur_max[rhs];
                } else if (ins.aux == IC_GT && cur_min[rhs] > INT48_MIN_VAL) {
                    if (cur_min[lhs] <= cur_min[rhs])
                        cur_min[lhs] = cur_min[rhs] + 1;
                } else if (ins.aux == IC_GE && cur_min[rhs] > INT48_MIN_VAL) {
                    if (cur_min[lhs] < cur_min[rhs])
                        cur_min[lhs] = cur_min[rhs];
                }
            }
        } else if (ins.op == IR_FITS48 && ins.op1 < n) {
            if (cur_min[ins.op1] >= INT48_MIN_VAL && cur_max[ins.op1] <= INT48_MAX_VAL) {
                ins.op = IR_NOP;
                ins.flags |= 1u;
                fn.stats.elided_fits48++;
            }
        } else if (ins.op == IR_GUARD_RANGE && ins.op1 < n && ins.op2 < n) {
            if (cur_min[ins.op1] >= 0) {
                ins.flags |= IRF_NONNEG_PROVEN; // nonneg_proven：跳过负索引修正
                if (cur_max[ins.op1] < cur_min[ins.op2]) {
                    ins.flags |= IRF_UPPER_PROVEN;
                    fn.stats.elided_bounds++;
                }
            }
        }
    }
}

// Pass 4: DCE（死代码消除）
static void pass_dce(IRFunc &fn) {
    const uint32_t n = (uint32_t)fn.insns.size();
    std::vector<uint8_t> live(n, 0);

    auto mark = [&](auto &self, IRRef r) -> void {
        if (r >= n || live[r] || (fn.insns[r].flags & 1u) || fn.insns[r].op == IR_NOP)
            return;
        live[r] = 1;
        const IRInst &ins = fn.insns[r];
        self(self, ins.op1);
        self(self, ins.op2);
        if (ins.op == IR_ARRAY_STORE) {
            self(self, ins.aux);
            self(self, (IRRef)ins.imm64);
        } else if (ins.op == IR_SLOT_STORE) {
            self(self, (IRRef)ins.imm64);
        } else if ((ins.op == IR_VTUPLE || ins.op == IR_ALLOC_TUPLE) && ins.aux < fn.vtuples.size()) {
            for (IRRef er : fn.vtuples[ins.aux].elems)
                self(self, er);
        }
        if (ins.snap_id < fn.snaps.size()) {
            for (const IRSnapEntry &e : fn.snaps[ins.snap_id].entries)
                self(self, e.ref);
        }
        if (ir_has_deopt_snap(ins) && ins.aux < fn.snaps.size()) {
            for (const IRSnapEntry &e : fn.snaps[ins.aux].entries)
                self(self, e.ref);
        }
    };

    for (uint32_t i = 0; i < n; i++) {
        const IRInst &ins = fn.insns[i];
        if ((ins.flags & 1u) || ins.op == IR_NOP)
            continue;
        if (is_guard_op(ins.op) || ins.snap_id != 0xFFFFFFFFu || ins.op == IR_ARRAY_STORE ||
            ins.op == IR_SLOT_STORE || ins.op == IR_POLL || ins.op == IR_LOOP || ins.op == IR_FITS48) {
            mark(mark, i);
        }
    }
    if (fn.is_bridge && fn.bridge_exit_snap < fn.snaps.size()) {
        for (const IRSnapEntry &e : fn.snaps[fn.bridge_exit_snap].entries)
            mark(mark, e.ref);
    }

    for (uint32_t i = 0; i < n; i++) {
        if (!live[i] && !(fn.insns[i].flags & 1u) && fn.insns[i].op != IR_NOP) {
            fn.insns[i].flags |= 1u;
            fn.insns[i].op = IR_NOP;
            fn.stats.dead_ops++;
        }
    }
}

// Pass 3.5: List 同质策略消除拆箱检查（IR_GUARD_LIST_STRAT 支配下的 IR_ARRAY_LOAD -> IR_UNBOX_*）
static void pass_list_strat_elision(IRFunc &fn) {
    const uint32_t n = (uint32_t)fn.insns.size();
    std::vector<uint8_t> known_strat(n, (uint8_t)LIST_STRAT_GENERIC);
    for (uint32_t i = 0; i < n; i++) {
        IRInst &ins = fn.insns[i];
        if ((ins.flags & 1u) || ins.op == IR_NOP)
            continue;
        if (ins.op == IR_GUARD_LIST_STRAT && ins.op1 < n) {
            known_strat[ins.op1] = (uint8_t)ins.aux;
        } else if (ins.op == IR_ARRAY_STORE) {
            std::fill(known_strat.begin(), known_strat.end(), (uint8_t)LIST_STRAT_GENERIC);
        } else if ((ins.op == IR_UNBOX_INT || ins.op == IR_UNBOX_DBL) && ins.op1 < n) {
            const IRInst &ld = fn.insns[ins.op1];
            if (ld.op == IR_ARRAY_LOAD && ld.op1 < n) {
                const IRInst &items = fn.insns[ld.op1];
                if (items.op == IR_LIST_ITEMS && items.op1 < n) {
                    uint8_t st = known_strat[items.op1];
                    if ((ins.op == IR_UNBOX_INT && st == LIST_STRAT_INT48) ||
                        (ins.op == IR_UNBOX_DBL && st == LIST_STRAT_DOUBLE)) {
                        ins.flags |= IRF_NO_CHECK;
                        fn.stats.elided_unbox++;
                    }
                }
            }
        }
    }
}

} // namespace

void jit_ir_optimize(IRFunc &fn) {
    pass_loop_peeling(fn);
    pass_gvn_licm(fn);
    pass_list_strat_elision(fn);
    pass_intbounds(fn);
    pass_dce(fn);
}

} // namespace jit
} // namespace pyl

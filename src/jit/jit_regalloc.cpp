// jit_regalloc.cpp — 线性扫描寄存器分配器（支持 GPR/XMM 与溢出槽）

#include "jit_ir.h"
#include <algorithm>

namespace pyl {
namespace jit {

void jit_ir_regalloc(const IRFunc &fn, RegAllocResult *out) {
    const uint32_t n = (uint32_t)fn.insns.size();
    out->locs.assign(n, RegLoc{});
    out->num_spills = 0;
    if (n == 0)
        return;

    std::vector<uint32_t> end_use(n, 0);
    for (uint32_t i = 0; i < n; i++)
        end_use[i] = i;

    auto mark_use = [&](IRRef r, uint32_t at) {
        if (r < n && at > end_use[r])
            end_use[r] = at;
    };

    for (uint32_t i = 0; i < n; i++) {
        const IRInst &ins = fn.insns[i];
        if (ins.flags & 1u)
            continue;
        if (ins.op == IR_PHI) {
            if (fn.loop_pos > 0)
                mark_use(ins.op1, fn.loop_pos - 1);
            else
                mark_use(ins.op1, i);
        } else {
            mark_use(ins.op1, i);
        }
        mark_use(ins.op2, i);
        if (ins.op == IR_ARRAY_STORE) {
            mark_use(ins.aux, i);
            mark_use((IRRef)ins.imm64, i);
        } else if (ins.op == IR_SLOT_STORE) {
            mark_use((IRRef)ins.imm64, i);
        } else if (ins.op == IR_ALLOC_TUPLE && ins.aux < fn.vtuples.size()) {
            for (IRRef er : fn.vtuples[ins.aux].elems)
                mark_use(er, i);
        }
        if (ins.op == IR_PHI && ins.op2 < n) {
            // 回边值必须存活到循环末尾（并行赋值处）
            mark_use(ins.op2, n - 1);
        }
        if (ins.snap_id < fn.snaps.size()) {
            for (const IRSnapEntry &e : fn.snaps[ins.snap_id].entries) {
                mark_use(e.ref, i);
                if (e.ref < n && fn.insns[e.ref].op == IR_VTUPLE && fn.insns[e.ref].aux < fn.vtuples.size()) {
                    for (IRRef er : fn.vtuples[fn.insns[e.ref].aux].elems)
                        mark_use(er, i);
                }
            }
        }
        if (ir_has_deopt_snap(ins) && ins.aux < fn.snaps.size()) {
            for (const IRSnapEntry &e : fn.snaps[ins.aux].entries) {
                mark_use(e.ref, i);
                if (e.ref < n && fn.insns[e.ref].op == IR_VTUPLE && fn.insns[e.ref].aux < fn.vtuples.size()) {
                    for (IRRef er : fn.vtuples[fn.insns[e.ref].aux].elems)
                        mark_use(er, i);
                }
            }
        }
    }
    if (fn.is_bridge && fn.bridge_exit_snap < fn.snaps.size()) {
        for (const IRSnapEntry &e : fn.snaps[fn.bridge_exit_snap].entries) {
            mark_use(e.ref, n - 1);
            if (e.ref < n && fn.insns[e.ref].op == IR_VTUPLE && fn.insns[e.ref].aux < fn.vtuples.size()) {
                for (IRRef er : fn.vtuples[fn.insns[e.ref].aux].elems)
                    mark_use(er, n - 1);
            }
        }
    }

    // 在 IR_LOOP 之前定义且在循环内使用的 SSA 值，需在整个循环期间保持存活
    for (uint32_t i = 0; i < fn.loop_pos && i < n; i++) {
        if (!(fn.insns[i].flags & 1u) && end_use[i] >= fn.loop_pos)
            end_use[i] = n - 1;
    }

    static constexpr int8_t kGprPool[8] = {3 /*RBX*/, 5 /*RBP*/, 7 /*RDI*/, 11 /*R11*/,
                                           12 /*R12*/, 13 /*R13*/, 14 /*R14*/, 15 /*R15*/};
    static constexpr int8_t kXmmPool[4] = {2 /*XMM2*/, 3 /*XMM3*/, 4 /*XMM4*/, 5 /*XMM5*/};

    bool gpr_busy[8] = {};
    bool xmm_busy[4] = {};
    std::vector<uint32_t> active_gpr;
    std::vector<uint32_t> active_xmm;
    std::vector<std::pair<int32_t, uint32_t>> active_spills; // (slot_idx, end_use)
    std::vector<int32_t> free_spills;

    auto expire = [&](uint32_t pos) {
        for (size_t k = 0; k < active_gpr.size();) {
            uint32_t r = active_gpr[k];
            if (end_use[r] < pos) {
                for (int g = 0; g < 8; g++) {
                    if (kGprPool[g] == out->locs[r].reg) {
                        gpr_busy[g] = false;
                        break;
                    }
                }
                active_gpr[k] = active_gpr.back();
                active_gpr.pop_back();
            } else {
                k++;
            }
        }
        for (size_t k = 0; k < active_xmm.size();) {
            uint32_t r = active_xmm[k];
            if (end_use[r] < pos) {
                for (int x = 0; x < 4; x++) {
                    if (kXmmPool[x] == out->locs[r].reg) {
                        xmm_busy[x] = false;
                        break;
                    }
                }
                active_xmm[k] = active_xmm.back();
                active_xmm.pop_back();
            } else {
                k++;
            }
        }
        for (size_t k = 0; k < active_spills.size();) {
            if (active_spills[k].second < pos) {
                free_spills.push_back(active_spills[k].first);
                active_spills[k] = active_spills.back();
                active_spills.pop_back();
            } else {
                k++;
            }
        }
    };

    for (uint32_t i = 0; i < n; i++) {
        expire(i);
        const IRInst &ins = fn.insns[i];
        if ((ins.flags & 1u) || ins.type == IRT_NONE || ins.type == IRT_VTUPLE)
            continue;
        RegLoc &loc = out->locs[i];
        if (ins.type == IRT_DBL) {
            loc.is_xmm = true;
            int found = -1;
            for (int x = 0; x < 4; x++) {
                if (!xmm_busy[x]) {
                    found = x;
                    break;
                }
            }
            if (found >= 0) {
                xmm_busy[found] = true;
                loc.reg = kXmmPool[found];
                active_xmm.push_back(i);
            } else {
                int32_t slot = -1;
                if (!free_spills.empty()) {
                    slot = free_spills.back();
                    free_spills.pop_back();
                } else {
                    slot = out->num_spills++;
                }
                loc.is_spill = true;
                loc.spill_off = slot;
                active_spills.push_back({slot, end_use[i]});
            }
        } else {
            loc.is_xmm = false;
            int found = -1;
            for (int g = 0; g < 8; g++) {
                if (!gpr_busy[g]) {
                    found = g;
                    break;
                }
            }
            if (found >= 0) {
                gpr_busy[found] = true;
                loc.reg = kGprPool[found];
                active_gpr.push_back(i);
            } else {
                int32_t slot = -1;
                if (!free_spills.empty()) {
                    slot = free_spills.back();
                    free_spills.pop_back();
                } else {
                    slot = out->num_spills++;
                }
                loc.is_spill = true;
                loc.spill_off = slot;
                active_spills.push_back({slot, end_use[i]});
            }
        }
    }
}

} // namespace jit
} // namespace pyl

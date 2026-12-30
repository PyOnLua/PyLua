// jit_x64.cpp — 线性 SSA IR 的 x86-64 后端（含寄存器/溢出槽访问、并行 PHI 移动、写屏障与快照 Bailout）

#include "jit_ir.h"
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <vector>

namespace pyl {
extern "C" int pyl_jit_backedge_due(VM *vm);
extern "C" void pyl_jit_write_barrier_chunk(VM *vm, GCObject *holder, uint32_t chunk, Value v);
extern "C" Value pyl_jit_materialize_tuple(VM *vm, const Value *elems, uint32_t len);
extern "C" Value pyl_jit_alloc_tuple_fast(VM *vm, const Value *elems, uint32_t len);
} // namespace pyl

namespace pyl {
namespace jit {

#if defined(__x86_64__) || defined(_M_X64)
namespace {

enum Reg : int { RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7, R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15 };
enum Xmm : int { XMM0 = 0, XMM1 = 1, XMM2 = 2, XMM3 = 3, XMM4 = 4, XMM5 = 5 };

#ifdef _WIN32
constexpr int ARG0_REG = RCX;
#else
constexpr int ARG0_REG = RDI;
#endif

enum Cond : int { CC_O = 0, CC_NO = 1, CC_B = 2, CC_AE = 3, CC_E = 4, CC_NE = 5, CC_BE = 6, CC_A = 7, CC_S = 8, CC_NS = 9, CC_P = 10, CC_NP = 11, CC_L = 12, CC_GE = 13, CC_LE = 14, CC_G = 15 };

constexpr uint64_t TAG_INT48 = 0x7FFD000000000000ull;
constexpr uint64_t TAG_SINGLE = 0x7FFE000000000000ull;
constexpr uint64_t V_UNDEF = TAG_SINGLE | 4;

struct RelPatch {
    size_t pos;
    int label;
};

struct X64 {
    std::vector<uint8_t> c;
    std::vector<RelPatch> rels;
    std::vector<int> labels;

    void u8(uint8_t v) { c.push_back(v); }
    void u32(uint32_t v) {
        for (int i = 0; i < 4; i++)
            c.push_back((uint8_t)(v >> (8 * i)));
    }
    void u64(uint64_t v) {
        for (int i = 0; i < 8; i++)
            c.push_back((uint8_t)(v >> (8 * i)));
    }
    void rex(int w, int r, int x, int b) {
        uint8_t v = (uint8_t)(0x40 | (w ? 8 : 0) | (r ? 4 : 0) | (x ? 2 : 0) | (b ? 1 : 0));
        if (v != 0x40)
            c.push_back(v);
    }
    void modrm(int mod, int reg, int rm) { c.push_back((uint8_t)((mod << 6) | ((reg & 7) << 3) | (rm & 7))); }
    void alu_rr(uint8_t op, int dst, int src) {
        rex(1, src >> 3, 0, dst >> 3);
        u8(op);
        modrm(3, src, dst);
    }
    void mov_rr(int dst, int src) {
        if (dst != src)
            alu_rr(0x89, dst, src);
    }
    void mov_ri64(int dst, uint64_t imm) {
        rex(1, 0, 0, dst >> 3);
        u8((uint8_t)(0xB8 + (dst & 7)));
        u64(imm);
    }
    void mov_ri32(int dst, uint32_t imm) {
        rex(0, 0, 0, dst >> 3);
        u8((uint8_t)(0xB8 + (dst & 7)));
        u32(imm);
    }
    void mov_ri32_sext(int reg, int32_t imm) {
        rex(1, 0, 0, reg >> 3);
        u8(0xC7);
        modrm(3, 0, reg);
        u32((uint32_t)imm);
    }
    void mov_ri64_opt(int dst, uint64_t imm) {
        if (imm == 0) {
            rex(0, dst >> 3, 0, dst >> 3);
            u8(0x31);
            modrm(3, dst, dst);
        } else if (imm <= 0xFFFFFFFFull) {
            mov_ri32(dst, (uint32_t)imm);
        } else if ((int64_t)imm >= INT32_MIN && (int64_t)imm <= INT32_MAX) {
            mov_ri32_sext(dst, (int32_t)(int64_t)imm);
        } else {
            mov_ri64(dst, imm);
        }
    }
    void emit_mem_disp(int reg, int base, int32_t disp) {
        bool need_sib = (base & 7) == 4;
        if (disp == 0 && (base & 7) != 5) {
            modrm(0, reg, base);
            if (need_sib)
                u8(0x24);
        } else if (disp >= -128 && disp <= 127) {
            modrm(1, reg, base);
            if (need_sib)
                u8(0x24);
            u8((uint8_t)(int8_t)disp);
        } else {
            modrm(2, reg, base);
            if (need_sib)
                u8(0x24);
            u32((uint32_t)disp);
        }
    }
    void load64(int dst, int base, int32_t disp) {
        rex(1, dst >> 3, 0, base >> 3);
        u8(0x8B);
        emit_mem_disp(dst, base, disp);
    }
    void store64(int base, int32_t disp, int src) {
        rex(1, src >> 3, 0, base >> 3);
        u8(0x89);
        emit_mem_disp(src, base, disp);
    }
    void load32(int dst, int base, int32_t disp) {
        rex(0, dst >> 3, 0, base >> 3);
        u8(0x8B);
        emit_mem_disp(dst, base, disp);
    }
    void store32(int base, int32_t disp, int src) {
        rex(0, src >> 3, 0, base >> 3);
        u8(0x89);
        emit_mem_disp(src, base, disp);
    }
    void load16z(int dst, int base, int32_t disp) {
        rex(0, dst >> 3, 0, base >> 3);
        u8(0x0F);
        u8(0xB7);
        emit_mem_disp(dst, base, disp);
    }
    void load8z(int dst, int base, int32_t disp) {
        rex(0, dst >> 3, 0, base >> 3);
        u8(0x0F);
        u8(0xB6);
        emit_mem_disp(dst, base, disp);
    }
    void store8(int base, int32_t disp, int src) {
        if ((src & 7) >= 4 || (src >> 3) || (base >> 3))
            u8(0x40 | ((src >> 3) << 2) | (base >> 3));
        u8(0x88);
        emit_mem_disp(src, base, disp);
    }
    void lea_ri(int dst, int base, int32_t disp) {
        rex(1, dst >> 3, 0, base >> 3);
        u8(0x8D);
        emit_mem_disp(dst, base, disp);
    }
    void load64_idx(int dst, int base, int idx) {
        int mod = ((base & 7) == 5) ? 1 : 0;
        rex(1, dst >> 3, idx >> 3, base >> 3);
        u8(0x8B);
        modrm(mod, dst, 4);
        u8((uint8_t)((3 << 6) | ((idx & 7) << 3) | (base & 7)));
        if (mod == 1)
            u8(0);
    }
    void store64_idx(int base, int idx, int src) {
        int mod = ((base & 7) == 5) ? 1 : 0;
        rex(1, src >> 3, idx >> 3, base >> 3);
        u8(0x89);
        modrm(mod, src, 4);
        u8((uint8_t)((3 << 6) | ((idx & 7) << 3) | (base & 7)));
        if (mod == 1)
            u8(0);
    }
    void neg_r(int reg) {
        rex(1, 0, 0, reg >> 3);
        u8(0xF7);
        modrm(3, 3, reg);
    }
    void not_r(int reg) {
        rex(1, 0, 0, reg >> 3);
        u8(0xF7);
        modrm(3, 2, reg);
    }
    void inc_r(int reg) {
        rex(1, 0, 0, reg >> 3);
        u8(0xFF);
        modrm(3, 0, reg);
    }
    void dec_r(int reg) {
        rex(1, 0, 0, reg >> 3);
        u8(0xFF);
        modrm(3, 1, reg);
    }
    void cqo() {
        u8(0x48);
        u8(0x99);
    }
    void idiv_r(int reg) {
        rex(1, 0, 0, reg >> 3);
        u8(0xF7);
        modrm(3, 7, reg);
    }
    void imul_rr(int dst, int src) {
        rex(1, dst >> 3, 0, src >> 3);
        u8(0x0F);
        u8(0xAF);
        modrm(3, dst, src);
    }
    void test_rr(int a, int b) {
        rex(1, b >> 3, 0, a >> 3);
        u8(0x85);
        modrm(3, b, a);
    }
    void cmp_ri32(int reg, int32_t imm) {
        rex(1, 0, 0, reg >> 3);
        if (imm >= -128 && imm <= 127) {
            u8(0x83);
            modrm(3, 7, reg);
            u8((uint8_t)(int8_t)imm);
        } else {
            u8(0x81);
            modrm(3, 7, reg);
            u32((uint32_t)imm);
        }
    }
    void alu_ri32(int ext, int reg, int32_t imm) {
        rex(1, 0, 0, reg >> 3);
        if (imm >= -128 && imm <= 127) {
            u8(0x83);
            modrm(3, ext, reg);
            u8((uint8_t)(int8_t)imm);
        } else {
            u8(0x81);
            modrm(3, ext, reg);
            u32((uint32_t)imm);
        }
    }
    void shl_ri8(int reg, uint8_t imm) {
        rex(1, 0, 0, reg >> 3);
        u8(0xC1);
        modrm(3, 4, reg);
        u8(imm);
    }
    void shr_ri8(int reg, uint8_t imm) {
        rex(1, 0, 0, reg >> 3);
        u8(0xC1);
        modrm(3, 5, reg);
        u8(imm);
    }
    void sar_ri8(int reg, uint8_t imm) {
        rex(1, 0, 0, reg >> 3);
        u8(0xC1);
        modrm(3, 7, reg);
        u8(imm);
    }
    void shl_cl(int reg) {
        rex(1, 0, 0, reg >> 3);
        u8(0xD3);
        modrm(3, 4, reg);
    }
    void sar_cl(int reg) {
        rex(1, 0, 0, reg >> 3);
        u8(0xD3);
        modrm(3, 7, reg);
    }
    void cmp_m8_imm(int base, int32_t disp, uint8_t imm) {
        rex(0, 0, 0, base >> 3);
        u8(0x80);
        emit_mem_disp(7, base, disp);
        u8(imm);
    }
    void push(int reg) {
        if (reg >= 8)
            u8(0x41);
        u8((uint8_t)(0x50 + (reg & 7)));
    }
    void pop(int reg) {
        if (reg >= 8)
            u8(0x41);
        u8((uint8_t)(0x58 + (reg & 7)));
    }
    void sub_rsp(int32_t imm) {
        u8(0x48);
        u8(0x81);
        u8(0xEC);
        u32((uint32_t)imm);
    }
    void add_rsp(int32_t imm) {
        u8(0x48);
        u8(0x81);
        u8(0xC4);
        u32((uint32_t)imm);
    }
    void call_rax() {
        u8(0xFF);
        u8(0xD0);
    }
    void ret() { u8(0xC3); }
    // SSE2
    void movq_xmm_r64(int xmm, int r) {
        u8(0x66);
        rex(1, xmm >> 3, 0, r >> 3);
        u8(0x0F);
        u8(0x6E);
        modrm(3, xmm, r);
    }
    void movq_r64_xmm(int r, int xmm) {
        u8(0x66);
        rex(1, xmm >> 3, 0, r >> 3);
        u8(0x0F);
        u8(0x7E);
        modrm(3, xmm, r);
    }
    void movsd_xx(int dst, int src) {
        if (dst == src)
            return;
        u8(0xF2);
        rex(0, dst >> 3, 0, src >> 3);
        u8(0x0F);
        u8(0x10);
        modrm(3, dst, src);
    }
    void movsd_load(int xmm, int base, int32_t disp) {
        u8(0xF2);
        rex(0, xmm >> 3, 0, base >> 3);
        u8(0x0F);
        u8(0x10);
        emit_mem_disp(xmm, base, disp);
    }
    void movsd_store(int base, int32_t disp, int xmm) {
        u8(0xF2);
        rex(0, xmm >> 3, 0, base >> 3);
        u8(0x0F);
        u8(0x11);
        emit_mem_disp(xmm, base, disp);
    }
    void cvtsi2sd(int xmm, int r) {
        u8(0xF2);
        rex(1, xmm >> 3, 0, r >> 3);
        u8(0x0F);
        u8(0x2A);
        modrm(3, xmm, r);
    }
    void addsd(int dst, int src) {
        u8(0xF2);
        rex(0, dst >> 3, 0, src >> 3);
        u8(0x0F);
        u8(0x58);
        modrm(3, dst, src);
    }
    void subsd(int dst, int src) {
        u8(0xF2);
        rex(0, dst >> 3, 0, src >> 3);
        u8(0x0F);
        u8(0x5C);
        modrm(3, dst, src);
    }
    void mulsd(int dst, int src) {
        u8(0xF2);
        rex(0, dst >> 3, 0, src >> 3);
        u8(0x0F);
        u8(0x59);
        modrm(3, dst, src);
    }
    void divsd(int dst, int src) {
        u8(0xF2);
        rex(0, dst >> 3, 0, src >> 3);
        u8(0x0F);
        u8(0x5E);
        modrm(3, dst, src);
    }
    void ucomisd(int a, int b) {
        u8(0x66);
        rex(0, a >> 3, 0, b >> 3);
        u8(0x0F);
        u8(0x2E);
        modrm(3, a, b);
    }
    void xorpd(int a, int b) {
        u8(0x66);
        rex(0, a >> 3, 0, b >> 3);
        u8(0x0F);
        u8(0x57);
        modrm(3, a, b);
    }
    int new_label() {
        int id = (int)labels.size();
        labels.push_back(-1);
        return id;
    }
    void bind_label(int id) { labels[(size_t)id] = (int)c.size(); }
    void jmp_label(int id) {
        u8(0xE9);
        rels.push_back({c.size(), id});
        u32(0);
    }
    void jcc_label(int cc, int id) {
        u8(0x0F);
        u8((uint8_t)(0x80 + cc));
        rels.push_back({c.size(), id});
        u32(0);
    }
    bool resolve() {
        for (const RelPatch &rp : rels) {
            int tgt = labels[(size_t)rp.label];
            if (tgt < 0)
                return false;
            int64_t diff = (int64_t)tgt - (int64_t)(rp.pos + 4);
            if (diff < INT32_MIN || diff > INT32_MAX)
                return false;
            uint32_t v = (uint32_t)(int32_t)diff;
            memcpy(&c[rp.pos], &v, 4);
        }
        return true;
    }
};

struct X64Emitter {
    X64 a;
    const IRFunc &fn;
    const RegAllocResult &ra;
    int epilogue = -1;
    int l_oom_exit = -1;

    struct BailStub {
        int label = -1;
        uint32_t snap_id = 0xFFFFFFFFu;
        int32_t exit_id = -1;
    };
    std::vector<BailStub> stubs;
    std::vector<GuardExitInfo> guard_exits;

    int32_t spill_base() const { return fn.vtuples.empty() ? 136 : 200; }
    int32_t spill_disp(const RegLoc &l) const { return spill_base() + l.spill_off * 8; }

    void load_gpr(int dst, IRRef ref) {
        const RegLoc &l = ra.locs[ref];
        if (l.is_spill)
            a.load64(dst, RSP, spill_disp(l));
        else
            a.mov_rr(dst, l.reg);
    }

    void store_gpr(IRRef ref, int src) {
        const RegLoc &l = ra.locs[ref];
        if (l.is_spill)
            a.store64(RSP, spill_disp(l), src);
        else
            a.mov_rr(l.reg, src);
    }

    void load_xmm(int dst, IRRef ref) {
        const RegLoc &l = ra.locs[ref];
        if (l.is_spill)
            a.movsd_load(dst, RSP, spill_disp(l));
        else
            a.movsd_xx(dst, l.reg);
    }

    void store_xmm(IRRef ref, int src) {
        const RegLoc &l = ra.locs[ref];
        if (l.is_spill)
            a.movsd_store(RSP, spill_disp(l), src);
        else
            a.movsd_xx(l.reg, src);
    }

    void canon_xmm(int xmm) {
        a.ucomisd(xmm, xmm);
        int l_ok = a.new_label();
        a.jcc_label(CC_NP, l_ok);
        a.mov_ri64(R10, 0x7FF8000000000000ull);
        a.movq_xmm_r64(xmm, R10);
        a.bind_label(l_ok);
    }

    int add_bail(uint32_t snap_id, bool bridgeable = false) {
        int lbl = a.new_label();
        int32_t eid = -1;
        if (bridgeable && !fn.is_bridge && guard_exits.size() < 16 && snap_id < fn.snaps.size()) {
            eid = (int32_t)guard_exits.size();
            guard_exits.push_back({fn.snaps[snap_id].pc});
        }
        stubs.push_back({lbl, snap_id, eid});
        return lbl;
    }

    void bail_if(int cc, uint32_t snap_id, bool bridgeable = false) { a.jcc_label(cc, add_bail(snap_id, bridgeable)); }

    void save_caller_regs() {
        a.store64(RSP, 64, R11);
#ifndef _WIN32
        a.store64(RSP, 72, RSI);
        a.store64(RSP, 80, RDI);
#endif
        a.movsd_store(RSP, 88, XMM2);
        a.movsd_store(RSP, 96, XMM3);
        a.movsd_store(RSP, 104, XMM4);
        a.movsd_store(RSP, 112, XMM5);
    }

    void restore_caller_regs() {
        a.movsd_load(XMM5, RSP, 112);
        a.movsd_load(XMM4, RSP, 104);
        a.movsd_load(XMM3, RSP, 96);
        a.movsd_load(XMM2, RSP, 88);
#ifndef _WIN32
        a.load64(RDI, RSP, 80);
        a.load64(RSI, RSP, 72);
#endif
        a.load64(R11, RSP, 64);
    }

    // 并行移动 PHI（使用 RAX / XMM0 破环）
    void emit_phi_moves(bool is_backedge) {
        struct Move {
            RegLoc dst;
            RegLoc src;
            bool is_xmm;
        };
        std::vector<Move> moves;
        for (uint32_t i = 0; i < fn.insns.size(); i++) {
            const IRInst &ins = fn.insns[i];
            if ((ins.flags & 1u) || ins.op != IR_PHI)
                continue;
            IRRef sref = is_backedge ? ins.op2 : ins.op1;
            if (sref == IR_NONE)
                continue;
            const RegLoc &dl = ra.locs[i];
            const RegLoc &sl = ra.locs[sref];
            if (dl.is_xmm == sl.is_xmm && dl.is_spill == sl.is_spill &&
                (dl.is_spill ? dl.spill_off == sl.spill_off : dl.reg == sl.reg))
                continue;
            moves.push_back({dl, sl, dl.is_xmm});
        }
        auto same_loc = [](const RegLoc &a, const RegLoc &b) {
            if (a.is_spill || b.is_spill)
                return a.is_spill && b.is_spill && a.spill_off == b.spill_off;
            return a.is_xmm == b.is_xmm && a.reg == b.reg;
        };
        auto emit_mv = [&](const RegLoc &d, const RegLoc &s) {
            if (d.is_xmm) {
                if (s.is_spill) {
                    a.movsd_load(XMM1, RSP, spill_disp(s));
                    if (d.is_spill)
                        a.movsd_store(RSP, spill_disp(d), XMM1);
                    else
                        a.movsd_xx(d.reg, XMM1);
                } else if (!s.is_xmm) {
                    if (d.is_spill)
                        a.store64(RSP, spill_disp(d), s.reg);
                    else
                        a.movq_xmm_r64(d.reg, s.reg);
                } else if (d.is_spill) {
                    a.movsd_store(RSP, spill_disp(d), s.reg);
                } else {
                    a.movsd_xx(d.reg, s.reg);
                }
            } else {
                if (s.is_spill) {
                    a.load64(R10, RSP, spill_disp(s));
                    if (d.is_spill)
                        a.store64(RSP, spill_disp(d), R10);
                    else
                        a.mov_rr(d.reg, R10);
                } else if (s.is_xmm) {
                    if (d.is_spill)
                        a.movsd_store(RSP, spill_disp(d), s.reg);
                    else
                        a.movq_r64_xmm(d.reg, s.reg);
                } else if (d.is_spill) {
                    a.store64(RSP, spill_disp(d), s.reg);
                } else {
                    a.mov_rr(d.reg, s.reg);
                }
            }
        };
        while (!moves.empty()) {
            bool progress = false;
            for (size_t i = 0; i < moves.size(); i++) {
                bool dst_used_as_src = false;
                for (size_t j = 0; j < moves.size(); j++) {
                    if (i != j && same_loc(moves[i].dst, moves[j].src)) {
                        dst_used_as_src = true;
                        break;
                    }
                }
                if (!dst_used_as_src) {
                    emit_mv(moves[i].dst, moves[i].src);
                    moves.erase(moves.begin() + (ptrdiff_t)i);
                    progress = true;
                    break;
                }
            }
            if (!progress) {
                // 破环：把 moves[0].src 暂存到 RAX/XMM0
                Move m = moves[0];
                RegLoc tmp;
                tmp.is_xmm = m.is_xmm;
                tmp.reg = m.is_xmm ? (int8_t)XMM0 : (int8_t)RAX;
                emit_mv(tmp, m.dst);
                RegLoc hole = m.dst;
                for (size_t j = 0; j < moves.size(); j++) {
                    if (same_loc(moves[j].src, hole)) {
                        moves[j].src = tmp;
                    }
                }
                // 现在 m.dst 不再被任何源引用
            }
        }
    }

    void emit_wb_call(int holder_reg, int chunk_reg, int val_reg, int l_skip) {
        a.mov_rr(R10, val_reg);
        a.shr_ri8(R10, 48);
        a.cmp_ri32(R10, 0x7FFC);
        a.jcc_label(CC_NE, l_skip);
        a.load16z(R10, holder_reg, (int32_t)offsetof(GCObject, marked));
        a.alu_ri32(4, R10, (int32_t)(mm::OBJ_OLD | 2u));
        a.jcc_label(CC_E, l_skip);
        a.shr_ri8(chunk_reg, 6);
        save_caller_regs();
        // 注意：参数可能在 RAX/RCX/RDX/R8/R9/R10，先安全搬运到 R8/R9/R10 再入 ABI 槽
#ifdef _WIN32
        a.mov_rr(R10, holder_reg);
        a.mov_rr(R8, chunk_reg);
        a.mov_rr(R9, val_reg);
        a.mov_rr(RDX, R10);
        a.load64(RCX, RSP, 32);
#else
        a.mov_rr(R10, holder_reg);
        a.mov_rr(R8, chunk_reg);
        a.mov_rr(RCX, val_reg);
        a.mov_rr(RDX, R8);
        a.mov_rr(RSI, R10);
        a.load64(RDI, RSP, 32);
#endif
        a.mov_ri64(RAX, (uint64_t)(uintptr_t)&pyl_jit_write_barrier_chunk);
        a.call_rax();
        restore_caller_regs();
        a.bind_label(l_skip);
    }

    bool emit() {
        int32_t spills = ra.num_spills;
        if (spills & 1)
            spills++;
        int32_t frame_bytes = spill_base() + spills * 8;

        epilogue = a.new_label();
        l_oom_exit = a.new_label();
        int loop_label = a.new_label();

        a.push(RBX);
        a.push(RBP);
        a.push(RSI);
        a.push(RDI);
        a.push(R12);
        a.push(R13);
        a.push(R14);
        a.push(R15);
        a.sub_rsp(frame_bytes);

        a.mov_rr(RDX, ARG0_REG);
        a.store64(RSP, 120, RDX); // JitCtx*
        a.load64(RAX, RDX, (int32_t)offsetof(JitCtx, vm));
        a.store64(RSP, 32, RAX);
        a.load64(RAX, RDX, (int32_t)offsetof(JitCtx, breaker));
        a.store64(RSP, 40, RAX);
        a.load64(RAX, RDX, (int32_t)offsetof(JitCtx, env));
        a.store64(RSP, 48, RAX);
        a.load64(RSI, RDX, (int32_t)offsetof(JitCtx, base));
        a.mov_ri32(RAX, 64);
        a.store64(RSP, 56, RAX);

        for (uint32_t i = 0; i < (uint32_t)fn.insns.size(); i++) {
            const IRInst &ins = fn.insns[i];
            if (ins.flags & 1u)
                continue;
            switch (ins.op) {
            case IR_NOP:
                break;
            case IR_KINT:
                a.mov_ri64_opt(RAX, ins.imm64);
                store_gpr(i, RAX);
                break;
            case IR_KDBL:
                a.mov_ri64_opt(RAX, ins.imm64);
                a.movq_xmm_r64(XMM0, RAX);
                store_xmm(i, XMM0);
                break;
            case IR_KVAL:
            case IR_KPTR:
                a.mov_ri64_opt(RAX, ins.imm64);
                store_gpr(i, RAX);
                break;
            case IR_SLOAD_INT:
                a.load64(RAX, RSI, (int32_t)ins.aux * 8);
                a.mov_rr(R10, RAX);
                a.shr_ri8(R10, 48);
                a.cmp_ri32(R10, 0x7FFD);
                bail_if(CC_NE, ins.snap_id);
                a.shl_ri8(RAX, 16);
                a.sar_ri8(RAX, 16);
                store_gpr(i, RAX);
                break;
            case IR_SLOAD_DBL: {
                a.load64(RAX, RSI, (int32_t)ins.aux * 8);
                a.mov_rr(R10, RAX);
                a.shr_ri8(R10, 48);
                int l_ok = a.new_label();
                a.cmp_ri32(R10, 0x7FF9);
                a.jcc_label(CC_B, l_ok);
                a.cmp_ri32(R10, 0x8000);
                a.jcc_label(CC_AE, l_ok);
                a.jmp_label(add_bail(ins.snap_id));
                a.bind_label(l_ok);
                a.movq_xmm_r64(XMM0, RAX);
                store_xmm(i, XMM0);
                break;
            }
            case IR_SLOAD_VAL:
                a.load64(RAX, RSI, (int32_t)ins.aux * 8);
                a.mov_ri64(R10, V_UNDEF);
                a.alu_rr(0x39, RAX, R10);
                bail_if(CC_E, ins.snap_id);
                store_gpr(i, RAX);
                break;
            case IR_UNBOX_INT:
                load_gpr(RAX, ins.op1);
                if (!(ins.flags & IRF_NO_CHECK)) {
                    a.mov_rr(R10, RAX);
                    a.shr_ri8(R10, 48);
                    a.cmp_ri32(R10, 0x7FFD);
                    bail_if(CC_NE, ins.snap_id);
                }
                a.shl_ri8(RAX, 16);
                a.sar_ri8(RAX, 16);
                store_gpr(i, RAX);
                break;
            case IR_UNBOX_DBL: {
                load_gpr(RAX, ins.op1);
                if (ins.flags & IRF_NO_CHECK) {
                    a.movq_xmm_r64(XMM0, RAX);
                    store_xmm(i, XMM0);
                    break;
                }
                a.mov_rr(R10, RAX);
                a.shr_ri8(R10, 48);
                int l_ok = a.new_label(), l_done = a.new_label();
                a.cmp_ri32(R10, 0x7FFD);
                int l_not_int = a.new_label();
                a.jcc_label(CC_NE, l_not_int);
                a.shl_ri8(RAX, 16);
                a.sar_ri8(RAX, 16);
                a.cvtsi2sd(XMM0, RAX);
                a.jmp_label(l_done);
                a.bind_label(l_not_int);
                a.cmp_ri32(R10, 0x7FF9);
                a.jcc_label(CC_B, l_ok);
                a.cmp_ri32(R10, 0x8000);
                a.jcc_label(CC_AE, l_ok);
                a.jmp_label(add_bail(ins.snap_id));
                a.bind_label(l_ok);
                a.movq_xmm_r64(XMM0, RAX);
                a.bind_label(l_done);
                store_xmm(i, XMM0);
                break;
            }
            case IR_BOX_INT:
                load_gpr(RAX, ins.op1);
                a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
                a.alu_rr(0x21, RAX, R10);
                a.mov_ri64(R10, TAG_INT48);
                a.alu_rr(0x09, RAX, R10);
                store_gpr(i, RAX);
                break;
            case IR_BOX_DBL:
                load_xmm(XMM0, ins.op1);
                canon_xmm(XMM0);
                a.movq_r64_xmm(RAX, XMM0);
                store_gpr(i, RAX);
                break;
            case IR_ALLOC_TUPLE: {
                if (ins.aux < fn.vtuples.size()) {
                    const IRVTuple &vt = fn.vtuples[ins.aux];
                    for (size_t k = 0; k < vt.elems.size(); k++) {
                        IRRef er = vt.elems[k];
                        IRType et = fn.insns[er].type;
                        if (et == IRT_INT) {
                            load_gpr(RAX, er);
                            a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
                            a.alu_rr(0x21, RAX, R10);
                            a.mov_ri64(R10, TAG_INT48);
                            a.alu_rr(0x09, RAX, R10);
                        } else if (et == IRT_DBL) {
                            load_xmm(XMM0, er);
                            canon_xmm(XMM0);
                            a.movq_r64_xmm(RAX, XMM0);
                        } else {
                            load_gpr(RAX, er);
                        }
                        a.store64(RSP, 136 + (int32_t)k * 8, RAX);
                    }
                    save_caller_regs();
#ifdef _WIN32
                    a.load64(RCX, RSP, 32);
                    a.lea_ri(RDX, RSP, 136);
                    a.mov_ri32(R8, (uint32_t)vt.elems.size());
#else
                    a.load64(RDI, RSP, 32);
                    a.lea_ri(RSI, RSP, 136);
                    a.mov_ri32(RDX, (uint32_t)vt.elems.size());
#endif
                    a.mov_ri64(RAX, (uint64_t)(uintptr_t)&pyl_jit_alloc_tuple_fast);
                    a.call_rax();
                    restore_caller_regs();
                    a.mov_ri64(R10, V_UNDEF);
                    a.alu_rr(0x39, RAX, R10);
                    if (ins.snap_id != 0xFFFFFFFFu)
                        bail_if(CC_E, ins.snap_id);
                    else
                        a.jcc_label(CC_E, l_oom_exit);
                    store_gpr(i, RAX);
                }
                break;
            }
            case IR_I2D:
                load_gpr(RAX, ins.op1);
                a.cvtsi2sd(XMM0, RAX);
                store_xmm(i, XMM0);
                break;
            case IR_IADD:
                load_gpr(RAX, ins.op1);
                load_gpr(RCX, ins.op2);
                a.alu_rr(0x01, RAX, RCX);
                store_gpr(i, RAX);
                break;
            case IR_ISUB:
                load_gpr(RAX, ins.op1);
                load_gpr(RCX, ins.op2);
                a.alu_rr(0x29, RAX, RCX);
                store_gpr(i, RAX);
                break;
            case IR_IMUL:
                load_gpr(RAX, ins.op1);
                load_gpr(RCX, ins.op2);
                a.imul_rr(RAX, RCX);
                if (ins.snap_id != 0xFFFFFFFFu)
                    bail_if(CC_O, ins.snap_id);
                store_gpr(i, RAX);
                break;
            case IR_IDIV:
            case IR_IMOD: {
                load_gpr(RAX, ins.op1);
                load_gpr(RCX, ins.op2);
                a.mov_rr(R8, RAX);
                a.cqo();
                a.idiv_r(RCX);
                int l_skip = a.new_label();
                if (ins.op == IR_IDIV) {
                    a.test_rr(RDX, RDX);
                    a.jcc_label(CC_E, l_skip);
                    a.alu_rr(0x31, R8, RCX);
                    a.jcc_label(CC_NS, l_skip);
                    a.dec_r(RAX);
                    a.bind_label(l_skip);
                } else {
                    a.test_rr(RDX, RDX);
                    a.jcc_label(CC_E, l_skip);
                    a.alu_rr(0x31, R8, RCX);
                    a.jcc_label(CC_NS, l_skip);
                    a.alu_rr(0x01, RDX, RCX);
                    a.bind_label(l_skip);
                    a.mov_rr(RAX, RDX);
                }
                store_gpr(i, RAX);
                break;
            }
            case IR_INEG:
                load_gpr(RAX, ins.op1);
                a.neg_r(RAX);
                store_gpr(i, RAX);
                break;
            case IR_IBNOT:
                load_gpr(RAX, ins.op1);
                a.not_r(RAX);
                store_gpr(i, RAX);
                break;
            case IR_IBAND:
                load_gpr(RAX, ins.op1);
                load_gpr(RCX, ins.op2);
                a.alu_rr(0x21, RAX, RCX);
                store_gpr(i, RAX);
                break;
            case IR_IBOR:
                load_gpr(RAX, ins.op1);
                load_gpr(RCX, ins.op2);
                a.alu_rr(0x09, RAX, RCX);
                store_gpr(i, RAX);
                break;
            case IR_IBXOR:
                load_gpr(RAX, ins.op1);
                load_gpr(RCX, ins.op2);
                a.alu_rr(0x31, RAX, RCX);
                store_gpr(i, RAX);
                break;
            case IR_ISHL:
                load_gpr(RAX, ins.op1);
                load_gpr(RCX, ins.op2);
                if (ins.snap_id != 0xFFFFFFFFu) {
                    a.cmp_ri32(RCX, 0);
                    bail_if(CC_L, ins.snap_id);
                    a.cmp_ri32(RCX, 48);
                    bail_if(CC_GE, ins.snap_id);
                    a.mov_rr(R10, RAX);
                    a.shl_cl(RAX);
                    a.mov_rr(R8, RAX);
                    a.sar_cl(R8);
                    a.alu_rr(0x39, R8, R10);
                    bail_if(CC_NE, ins.snap_id);
                } else {
                    a.shl_cl(RAX);
                }
                store_gpr(i, RAX);
                break;
            case IR_ISHR:
                load_gpr(RAX, ins.op1);
                load_gpr(RCX, ins.op2);
                a.sar_cl(RAX);
                store_gpr(i, RAX);
                break;
            case IR_IABS: {
                load_gpr(RAX, ins.op1);
                a.test_rr(RAX, RAX);
                int l_ok = a.new_label();
                a.jcc_label(CC_GE, l_ok);
                a.neg_r(RAX);
                a.bind_label(l_ok);
                store_gpr(i, RAX);
                break;
            }
            case IR_IMIN:
            case IR_IMAX: {
                load_gpr(RAX, ins.op1);
                load_gpr(RCX, ins.op2);
                a.alu_rr(0x39, RAX, RCX);
                int l_keep = a.new_label();
                a.jcc_label(ins.op == IR_IMIN ? CC_LE : CC_GE, l_keep);
                a.mov_rr(RAX, RCX);
                a.bind_label(l_keep);
                store_gpr(i, RAX);
                break;
            }
            case IR_FITS48:
                load_gpr(RAX, ins.op1);
                a.sar_ri8(RAX, 47);
                a.inc_r(RAX);
                a.cmp_ri32(RAX, 1);
                bail_if(CC_A, ins.snap_id);
                break;
            case IR_DADD:
                load_xmm(XMM0, ins.op1);
                load_xmm(XMM1, ins.op2);
                a.addsd(XMM0, XMM1);
                store_xmm(i, XMM0);
                break;
            case IR_DSUB:
                load_xmm(XMM0, ins.op1);
                load_xmm(XMM1, ins.op2);
                a.subsd(XMM0, XMM1);
                store_xmm(i, XMM0);
                break;
            case IR_DMUL:
                load_xmm(XMM0, ins.op1);
                load_xmm(XMM1, ins.op2);
                a.mulsd(XMM0, XMM1);
                store_xmm(i, XMM0);
                break;
            case IR_DDIV:
                load_xmm(XMM0, ins.op1);
                load_xmm(XMM1, ins.op2);
                a.divsd(XMM0, XMM1);
                store_xmm(i, XMM0);
                break;
            case IR_DNEG:
                load_xmm(XMM0, ins.op1);
                a.movq_r64_xmm(RAX, XMM0);
                a.mov_ri64(RCX, 0x8000000000000000ull);
                a.alu_rr(0x31, RAX, RCX);
                a.movq_xmm_r64(XMM0, RAX);
                store_xmm(i, XMM0);
                break;
            case IR_DABS:
                load_xmm(XMM0, ins.op1);
                a.movq_r64_xmm(RAX, XMM0);
                a.mov_ri64(RCX, 0x7FFFFFFFFFFFFFFFull);
                a.alu_rr(0x21, RAX, RCX);
                a.movq_xmm_r64(XMM0, RAX);
                store_xmm(i, XMM0);
                break;
            case IR_DMIN:
            case IR_DMAX: {
                load_xmm(XMM0, ins.op1);
                load_xmm(XMM1, ins.op2);
                a.ucomisd(XMM1, XMM0);
                int l_keep = a.new_label();
                a.jcc_label(CC_P, l_keep);
                a.jcc_label(ins.op == IR_DMIN ? CC_AE : CC_BE, l_keep);
                a.movsd_xx(XMM0, XMM1);
                a.bind_label(l_keep);
                store_xmm(i, XMM0);
                break;
            }
            case IR_GUARD_VAL_EQ:
                load_gpr(RAX, ins.op1);
                a.mov_ri64_opt(R10, ins.imm64);
                a.alu_rr(0x39, RAX, R10);
                bail_if(CC_NE, ins.snap_id);
                break;
            case IR_GUARD_NZ:
                if (fn.insns[ins.op1].type == IRT_DBL) {
                    load_xmm(XMM0, ins.op1);
                    a.xorpd(XMM1, XMM1);
                    a.ucomisd(XMM0, XMM1);
                    int l_nz = a.new_label();
                    a.jcc_label(CC_P, l_nz);
                    bail_if(CC_E, ins.snap_id);
                    a.bind_label(l_nz);
                } else {
                    load_gpr(RAX, ins.op1);
                    a.test_rr(RAX, RAX);
                    bail_if(CC_E, ins.snap_id);
                }
                break;
            case IR_GUARD_ICMP: {
                load_gpr(RAX, ins.op1);
                load_gpr(RCX, ins.op2);
                a.alu_rr(0x39, RAX, RCX);
                int cc = (ins.aux == IC_EQ) ? CC_E
                         : (ins.aux == IC_NE) ? CC_NE
                         : (ins.aux == IC_LT) ? CC_L
                         : (ins.aux == IC_LE) ? CC_LE
                         : (ins.aux == IC_GT) ? CC_G
                                              : CC_GE;
                bail_if(cc ^ 1, ins.snap_id, (ins.flags & 4u) != 0);
                break;
            }
            case IR_GUARD_DCMP: {
                load_xmm(XMM0, ins.op1);
                load_xmm(XMM1, ins.op2);
                a.ucomisd(XMM0, XMM1);
                int bail = add_bail(ins.snap_id, (ins.flags & 4u) != 0);
                if (ins.aux == IC_NE) {
                    int l_ok = a.new_label();
                    a.jcc_label(CC_P, l_ok);
                    a.jcc_label(CC_E, bail);
                    a.bind_label(l_ok);
                } else {
                    a.jcc_label(CC_P, bail);
                    int ucc = (ins.aux == IC_EQ) ? CC_E
                              : (ins.aux == IC_LT) ? CC_B
                              : (ins.aux == IC_LE) ? CC_BE
                              : (ins.aux == IC_GT) ? CC_A
                                                   : CC_AE;
                    a.jcc_label(ucc ^ 1, bail);
                }
                break;
            }
            case IR_GUARD_TRUE:
            case IR_GUARD_FALSE: {
                bool want_true = (ins.op == IR_GUARD_TRUE);
                bool br = (ins.flags & 4u) != 0;
                IRType ct = fn.insns[ins.op1].type;
                if (ct == IRT_INT) {
                    load_gpr(RAX, ins.op1);
                    a.test_rr(RAX, RAX);
                    bail_if(want_true ? CC_E : CC_NE, ins.snap_id, br);
                } else if (ct == IRT_DBL) {
                    load_xmm(XMM0, ins.op1);
                    a.xorpd(XMM1, XMM1);
                    a.ucomisd(XMM0, XMM1);
                    int bail = add_bail(ins.snap_id, br);
                    if (want_true) {
                        int l_ok = a.new_label();
                        a.jcc_label(CC_P, l_ok);
                        a.jcc_label(CC_E, bail);
                        a.bind_label(l_ok);
                    } else {
                        a.jcc_label(CC_P, bail);
                        a.jcc_label(CC_NE, bail);
                    }
                } else {
                    uint32_t deopt_snap = (ins.flags & 8u) ? ins.aux : ins.snap_id;
                    bool deopt_br = (ins.flags & 8u) ? false : br;
                    load_gpr(RAX, ins.op1);
                    a.mov_rr(R10, RAX);
                    a.shr_ri8(R10, 48);
                    a.cmp_ri32(R10, 0x7FFD);
                    int l_not_int = a.new_label(), l_done = a.new_label();
                    a.jcc_label(CC_NE, l_not_int);
                    a.shl_ri8(RAX, 16);
                    a.sar_ri8(RAX, 16);
                    a.test_rr(RAX, RAX);
                    bail_if(want_true ? CC_E : CC_NE, ins.snap_id, br);
                    a.jmp_label(l_done);
                    a.bind_label(l_not_int);
                    a.mov_ri64(R10, TAG_SINGLE | 1);
                    a.alu_rr(0x39, RAX, R10);
                    int l_chk_f = a.new_label();
                    a.jcc_label(CC_NE, l_chk_f);
                    if (!want_true)
                        a.jmp_label(add_bail(ins.snap_id, br));
                    a.jmp_label(l_done);
                    a.bind_label(l_chk_f);
                    a.mov_ri64(R10, TAG_SINGLE | 2);
                    a.alu_rr(0x39, RAX, R10);
                    int l_chk_n = a.new_label();
                    a.jcc_label(CC_NE, l_chk_n);
                    if (want_true)
                        a.jmp_label(add_bail(ins.snap_id, br));
                    a.jmp_label(l_done);
                    a.bind_label(l_chk_n);
                    a.mov_ri64(R10, TAG_SINGLE);
                    a.alu_rr(0x39, RAX, R10);
                    if (want_true) {
                        int l_deopt = a.new_label();
                        a.jcc_label(CC_NE, l_deopt);
                        a.jmp_label(add_bail(ins.snap_id, br));
                        a.bind_label(l_deopt);
                        a.jmp_label(add_bail(deopt_snap, deopt_br));
                    } else {
                        a.jcc_label(CC_NE, add_bail(deopt_snap, deopt_br));
                    }
                    a.bind_label(l_done);
                }
                break;
            }
            case IR_GUARD_PTR_TT:
                load_gpr(RAX, ins.op1);
                a.mov_rr(R10, RAX);
                a.shr_ri8(R10, 48);
                a.cmp_ri32(R10, 0x7FFC);
                bail_if(CC_NE, ins.snap_id);
                a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
                a.alu_rr(0x21, RAX, R10);
                a.load8z(R10, RAX, (int32_t)offsetof(GCObject, tt));
                a.cmp_ri32(R10, (int32_t)ins.aux);
                bail_if(CC_NE, ins.snap_id);
                store_gpr(i, RAX);
                break;
            case IR_GUARD_LIST_STRAT:
                load_gpr(RAX, ins.op1);
                a.load8z(R10, RAX, (int32_t)offsetof(GCObject, flags));
                a.alu_ri32(4, R10, (int32_t)mm::OBJ_FLAG_LIST_STRAT_MASK);
                a.cmp_ri32(R10, (int32_t)(ins.aux << mm::OBJ_FLAG_LIST_STRAT_SHIFT));
                bail_if(CC_NE, ins.snap_id);
                break;
            case IR_GUARD_SHAPE:
                load_gpr(RCX, ins.op1);
                a.load64(R10, RCX, (int32_t)offsetof(Instance, attrs));
                a.test_rr(R10, R10);
                bail_if(CC_NE, ins.snap_id);
                a.load64(RAX, RCX, (int32_t)offsetof(Instance, shape));
                a.mov_ri64(R10, ins.imm64);
                a.alu_rr(0x39, RAX, R10);
                bail_if(CC_NE, ins.snap_id);
                if (ins.op2 != IR_NONE) {
                    a.load64(R9, RCX, (int32_t)offsetof(Instance, type));
                    a.load32(RAX, R9, (int32_t)offsetof(Type, mro_epoch));
                    a.load64(R8, RSP, 32); // VM*
                    a.load32(R10, R8, (int32_t)offsetof(VM, type_dict_epoch));
                    a.alu_rr(0x39, RAX, R10);
                    bail_if(CC_NE, ins.snap_id);
                    a.load32(RAX, R9, (int32_t)offsetof(Type, mro_stamp));
                    load_gpr(R10, ins.op2);
                    a.alu_rr(0x39, RAX, R10);
                    bail_if(CC_NE, ins.snap_id);
                }
                if (ins.aux != 0xFFFFFFFFu) {
                    a.mov_ri32(RAX, ins.aux);
                    a.load32(R10, RCX, (int32_t)offsetof(Instance, slot_cap));
                    a.alu_ri32(4, R10, 0x7FFFFFFF);
                    a.alu_rr(0x39, RAX, R10);
                    bail_if(CC_AE, ins.snap_id);
                }
                break;
            case IR_GUARD_RANGE:
                load_gpr(RCX, ins.op1);
                load_gpr(R8, ins.op2);
                if (!(ins.flags & IRF_NONNEG_PROVEN)) {
                    int l_nonneg = a.new_label();
                    a.test_rr(RCX, RCX);
                    a.jcc_label(CC_NS, l_nonneg);
                    a.alu_rr(0x01, RCX, R8);
                    a.bind_label(l_nonneg);
                }
                if (!((ins.flags & IRF_NONNEG_PROVEN) && (ins.flags & IRF_UPPER_PROVEN))) {
                    a.alu_rr(0x39, RCX, R8);
                    bail_if(CC_AE, ins.snap_id);
                }
                store_gpr(i, RCX);
                break;
            case IR_LIST_LEN:
                load_gpr(RAX, ins.op1);
                a.load32(RAX, RAX, (int32_t)offsetof(List, size));
                store_gpr(i, RAX);
                break;
            case IR_LIST_ITEMS:
                load_gpr(RAX, ins.op1);
                a.load64(RAX, RAX, (int32_t)offsetof(List, items));
                store_gpr(i, RAX);
                break;
            case IR_TUPLE_LEN:
                load_gpr(RAX, ins.op1);
                a.load32(RAX, RAX, (int32_t)offsetof(Tuple, len));
                store_gpr(i, RAX);
                break;
            case IR_TUPLE_ITEMS:
                load_gpr(RAX, ins.op1);
                a.lea_ri(RAX, RAX, (int32_t)offsetof(Tuple, items));
                store_gpr(i, RAX);
                break;
            case IR_ARRAY_LOAD:
                load_gpr(R9, ins.op1);
                load_gpr(RCX, ins.op2);
                a.load64_idx(RAX, R9, RCX);
                store_gpr(i, RAX);
                break;
            case IR_ARRAY_STORE: {
                load_gpr(R9, ins.op1);
                load_gpr(RCX, ins.op2);
                load_gpr(RDX, ins.aux);
                a.store64_idx(R9, RCX, RDX);
                load_gpr(RAX, (IRRef)ins.imm64);
                a.load8z(R10, RAX, (int32_t)offsetof(GCObject, flags));
                a.alu_ri32(4, R10, ~(int32_t)mm::OBJ_FLAG_LIST_STRAT_MASK);
                a.store8(RAX, (int32_t)offsetof(GCObject, flags), R10);
                int l_skip = a.new_label();
                emit_wb_call(RAX, RCX, RDX, l_skip);
                break;
            }
            case IR_INST_SLOTS:
                load_gpr(RAX, ins.op1);
                a.load64(RAX, RAX, (int32_t)offsetof(Instance, slots));
                store_gpr(i, RAX);
                break;
            case IR_SLOT_LOAD:
                load_gpr(R9, ins.op1);
                a.load64(RAX, R9, (int32_t)ins.aux * 8);
                a.mov_ri64(R10, V_UNDEF);
                a.alu_rr(0x39, RAX, R10);
                bail_if(CC_E, ins.snap_id);
                store_gpr(i, RAX);
                break;
            case IR_SLOT_STORE: {
                load_gpr(R9, ins.op1);
                load_gpr(RDX, ins.op2);
                a.store64(R9, (int32_t)ins.aux * 8, RDX);
                load_gpr(RCX, (IRRef)ins.imm64);
                a.load32(RAX, RCX, (int32_t)offsetof(Instance, attrs_version));
                a.inc_r(RAX);
                a.store32(RCX, (int32_t)offsetof(Instance, attrs_version), RAX);
                a.mov_ri32(RAX, ins.aux);
                int l_skip = a.new_label();
                emit_wb_call(RCX, RAX, RDX, l_skip);
                break;
            }
            case IR_UPVAL_LOAD: {
                a.load64(RAX, RSP, 32); // VM*
                a.load64(RAX, RAX, (int32_t)offsetof(VM, co));
                a.load64(RAX, RAX, (int32_t)offsetof(Coroutine, ci));
                a.load64(RAX, RAX, (int32_t)offsetof(Frame, func));
                a.load64(RAX, RAX, 0); // *ci->func (Value)
                a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
                a.alu_rr(0x21, RAX, R10); // Function*
                a.load64(RAX, RAX, (int32_t)offsetof(Function, upvals));
                a.load64(RAX, RAX, (int32_t)(ins.aux * 8)); // Upvalue*
                a.load64(RAX, RAX, (int32_t)offsetof(Upvalue, slot));
                a.load64(RAX, RAX, 0); // *uv->slot
                a.mov_ri64(R10, V_UNDEF);
                a.alu_rr(0x39, RAX, R10);
                bail_if(CC_E, ins.snap_id);
                store_gpr(i, RAX);
                break;
            }
            case IR_GLOBAL_LOAD: {
                uint16_t slot_idx = (uint16_t)ins.imm64;
                uint32_t gpc = ins.aux;
                Instruction gi = fn.proto->code[gpc];
                uint32_t bx = ((Op)i_op(gi) == OP_CALL_GLOBAL) ? (uint32_t)(i_c(gi) | (i_k(gi) << 8)) : i_bx(gi);
                a.mov_ri64(R8, (uint64_t)(uintptr_t)&fn.proto->ics[slot_idx]);
                a.load64(RCX, RSP, 32); // VM*
                a.load16z(RAX, R8, (int32_t)offsetof(ICSlot, addr));
                a.load8z(R10, R8, (int32_t)offsetof(ICSlot, valid));
                a.shl_ri8(R10, 16);
                a.alu_rr(0x09, RAX, R10);
                int l_ic_ok = a.new_label();
                a.load32(R10, RCX, (int32_t)offsetof(VM, ic_check_old));
                a.alu_rr(0x39, RAX, R10);
                a.jcc_label(CC_E, l_ic_ok);
                a.load32(R10, RCX, (int32_t)offsetof(VM, ic_check_young));
                a.alu_rr(0x39, RAX, R10);
                bail_if(CC_NE, ins.snap_id);
                a.bind_label(l_ic_ok);
                a.load64(RDX, RSP, 48); // env
                a.test_rr(RDX, RDX);
                bail_if(CC_E, ins.snap_id);
                // key1 == (env | IC_PTR_BIT)
                a.mov_ri64(R10, (uint64_t)((uintptr_t)1 << 63));
                a.mov_rr(RAX, RDX);
                a.alu_rr(0x09, RAX, R10);
                a.load64(R10, R8, (int32_t)offsetof(ICSlot, key1));
                a.alu_rr(0x39, RAX, R10);
                bail_if(CC_NE, ins.snap_id);
                // Load kval = fn.proto->k[bx] dynamically and verify key2 == v_ptr(kval)
                a.mov_ri64(R9, (uint64_t)(uintptr_t)fn.proto);
                a.load64(R9, R9, (int32_t)offsetof(Proto, k));
                a.load64(R9, R9, (int32_t)(bx * 8));
                a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
                a.mov_rr(RAX, R9);
                a.alu_rr(0x21, RAX, R10);
                a.load64(R10, R8, (int32_t)offsetof(ICSlot, key2));
                a.alu_rr(0x39, RAX, R10);
                bail_if(CC_NE, ins.snap_id);
                // 64-bit env->gen == ic->ver1
                a.load64(RAX, RDX, (int32_t)offsetof(Dict, gen));
                a.load64(R10, R8, (int32_t)offsetof(ICSlot, ver1));
                a.alu_rr(0x39, RAX, R10);
                bail_if(CC_NE, ins.snap_id);
                a.load8z(R10, R8, (int32_t)offsetof(ICSlot, kind));
                int l_kind3 = a.new_label(), l_done = a.new_label();
                a.cmp_ri32(R10, 5);
                a.jcc_label(CC_NE, l_kind3);
                a.load32(RAX, R8, (int32_t)offsetof(ICSlot, aux));
                a.load32(R10, RDX, (int32_t)offsetof(Dict, esize));
                a.alu_rr(0x39, RAX, R10);
                bail_if(CC_AE, ins.snap_id);
                a.load64(RDX, RDX, (int32_t)offsetof(Dict, entries));
                a.test_rr(RDX, RDX);
                bail_if(CC_E, ins.snap_id);
                a.shl_ri8(RAX, 4);
                a.alu_rr(0x01, RDX, RAX);
                a.load64(RAX, RDX, (int32_t)offsetof(Entry, k));
                a.alu_rr(0x39, RAX, R9);
                bail_if(CC_NE, ins.snap_id);
                a.load64(RAX, RDX, (int32_t)offsetof(Entry, v));
                a.mov_ri64(R10, V_UNDEF);
                a.alu_rr(0x39, RAX, R10);
                bail_if(CC_E, ins.snap_id);
                a.jmp_label(l_done);
                a.bind_label(l_kind3);
                a.cmp_ri32(R10, 3);
                bail_if(CC_NE, ins.snap_id);
                a.load64(RDX, RCX, (int32_t)offsetof(VM, builtins));
                a.test_rr(RDX, RDX);
                bail_if(CC_E, ins.snap_id);
                a.load32(RAX, RDX, (int32_t)offsetof(Dict, version));
                a.load32(R10, R8, (int32_t)offsetof(ICSlot, ver2));
                a.alu_rr(0x39, RAX, R10);
                bail_if(CC_NE, ins.snap_id);
                a.load64(RAX, R8, (int32_t)offsetof(ICSlot, val));
                a.mov_ri64(R10, V_UNDEF);
                a.alu_rr(0x39, RAX, R10);
                bail_if(CC_E, ins.snap_id);
                a.bind_label(l_done);
                store_gpr(i, RAX);
                break;
            }
            case IR_LEN_VAL: {
                load_gpr(RAX, ins.op1);
                a.mov_rr(R10, RAX);
                a.shr_ri8(R10, 48);
                a.cmp_ri32(R10, 0x7FFC);
                bail_if(CC_NE, ins.snap_id);
                a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
                a.alu_rr(0x21, RAX, R10);
                a.load8z(R10, RAX, (int32_t)offsetof(GCObject, tt));
                int l_tup = a.new_label(), l_dict = a.new_label(), l_bytes = a.new_label(), l_ba = a.new_label(),
                    l_str = a.new_label(), l_store = a.new_label();
                a.cmp_ri32(R10, T_LIST);
                a.jcc_label(CC_NE, l_tup);
                a.load32(RAX, RAX, (int32_t)offsetof(List, size));
                a.jmp_label(l_store);
                a.bind_label(l_tup);
                a.cmp_ri32(R10, T_TUPLE);
                a.jcc_label(CC_NE, l_dict);
                a.load32(RAX, RAX, (int32_t)offsetof(Tuple, len));
                a.jmp_label(l_store);
                a.bind_label(l_dict);
                a.cmp_ri32(R10, T_DICT);
                a.jcc_label(CC_NE, l_bytes);
                a.load32(RAX, RAX, (int32_t)offsetof(Dict, elive));
                a.jmp_label(l_store);
                a.bind_label(l_bytes);
                a.cmp_ri32(R10, T_BYTES);
                a.jcc_label(CC_NE, l_ba);
                a.load32(RAX, RAX, (int32_t)offsetof(Bytes, len));
                a.jmp_label(l_store);
                a.bind_label(l_ba);
                a.cmp_ri32(R10, T_BYTEARRAY);
                a.jcc_label(CC_NE, l_str);
                a.load32(RAX, RAX, (int32_t)offsetof(ByteArray, size));
                a.jmp_label(l_store);
                a.bind_label(l_str);
                a.cmp_ri32(R10, T_STR);
                bail_if(CC_NE, ins.snap_id);
                a.load16z(R10, RAX, (int32_t)offsetof(GCObject, marked));
                a.alu_ri32(4, R10, (int32_t)GC_ASCII);
                bail_if(CC_E, ins.snap_id);
                a.load32(RAX, RAX, (int32_t)offsetof(Str, len));
                a.bind_label(l_store);
                store_gpr(i, RAX);
                break;
            }
            case IR_LOOP:
                emit_phi_moves(false);
                a.bind_label(loop_label);
                break;
            case IR_PHI:
                break;
            case IR_POLL: {
                a.load64(RAX, RSP, 56);
                a.dec_r(RAX);
                a.store64(RSP, 56, RAX);
                int l_ok = a.new_label();
                a.jcc_label(CC_NE, l_ok);
                a.mov_ri32(RAX, 64);
                a.store64(RSP, 56, RAX);
                a.load64(R9, RSP, 40);
                a.cmp_m8_imm(R9, 0, 0);
                bail_if(CC_NE, ins.snap_id);
                save_caller_regs();
                a.load64(ARG0_REG, RSP, 32);
                a.mov_ri64(RAX, (uint64_t)(uintptr_t)&pyl_jit_backedge_due);
                a.call_rax();
                restore_caller_regs();
                a.test_rr(RAX, RAX);
                bail_if(CC_NE, ins.snap_id);
                a.bind_label(l_ok);
                break;
            }
            case IR_VTUPLE:
                break;
            default:
                return false;
            }
        }

        auto emit_flush_snap = [&](uint32_t snap_id) {
            if (snap_id >= fn.snaps.size())
                return;
            const IRSnapshot &snap = fn.snaps[snap_id];
            // Pass 1: 先将所有非虚拟元组寄存器刷回 base[]，避免虚拟元组物化 OOM 留下半刷新栈帧
            for (const IRSnapEntry &e : snap.entries) {
                IRType t = fn.insns[e.ref].type;
                if (t == IRT_INT) {
                    load_gpr(RAX, e.ref);
                    a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
                    a.alu_rr(0x21, RAX, R10);
                    a.mov_ri64(R10, TAG_INT48);
                    a.alu_rr(0x09, RAX, R10);
                    a.store64(RSI, (int32_t)e.bc_reg * 8, RAX);
                } else if (t == IRT_DBL) {
                    load_xmm(XMM0, e.ref);
                    canon_xmm(XMM0);
                    a.movsd_store(RSI, (int32_t)e.bc_reg * 8, XMM0);
                } else if (t == IRT_VAL) {
                    load_gpr(RAX, e.ref);
                    a.store64(RSI, (int32_t)e.bc_reg * 8, RAX);
                }
            }
            // Pass 2: 物化虚拟元组并写回 base[]
            for (const IRSnapEntry &e : snap.entries) {
                IRType t = fn.insns[e.ref].type;
                if (t == IRT_VTUPLE && fn.insns[e.ref].aux < fn.vtuples.size()) {
                    const IRVTuple &vt = fn.vtuples[fn.insns[e.ref].aux];
                    for (size_t k = 0; k < vt.elems.size(); k++) {
                        IRRef er = vt.elems[k];
                        IRType et = fn.insns[er].type;
                        if (et == IRT_INT) {
                            load_gpr(RAX, er);
                            a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
                            a.alu_rr(0x21, RAX, R10);
                            a.mov_ri64(R10, TAG_INT48);
                            a.alu_rr(0x09, RAX, R10);
                        } else if (et == IRT_DBL) {
                            load_xmm(XMM0, er);
                            canon_xmm(XMM0);
                            a.movq_r64_xmm(RAX, XMM0);
                        } else {
                            load_gpr(RAX, er);
                        }
                        a.store64(RSP, 136 + (int32_t)k * 8, RAX);
                    }
                    save_caller_regs();
#ifdef _WIN32
                    a.load64(RCX, RSP, 32);
                    a.lea_ri(RDX, RSP, 136);
                    a.mov_ri32(R8, (uint32_t)vt.elems.size());
#else
                    a.load64(RDI, RSP, 32);
                    a.lea_ri(RSI, RSP, 136);
                    a.mov_ri32(RDX, (uint32_t)vt.elems.size());
#endif
                    a.mov_ri64(RAX, (uint64_t)(uintptr_t)&pyl_jit_materialize_tuple);
                    a.call_rax();
                    restore_caller_regs();
                    a.mov_ri64(R10, V_UNDEF);
                    a.alu_rr(0x39, RAX, R10);
                    a.jcc_label(CC_E, l_oom_exit);
                    a.store64(RSI, (int32_t)e.bc_reg * 8, RAX);
                }
            }
        };

        if (fn.is_bridge) {
            emit_flush_snap(fn.bridge_exit_snap);
            a.load64(RCX, RSP, 120);
            a.mov_ri32(RAX, (uint32_t)-1);
            a.store32(RCX, (int32_t)offsetof(JitCtx, exit_id), RAX);
            a.mov_ri32(RAX, fn.exit_pc);
            a.jmp_label(epilogue);
        } else {
            // 回边 PHI 并行移动 + 跳回循环头
            emit_phi_moves(true);
            a.jmp_label(loop_label);
        }

        // 冷路径 BailStub 写回快照
        for (const BailStub &st : stubs) {
            a.bind_label(st.label);
            emit_flush_snap(st.snap_id);
            a.load64(RCX, RSP, 120);
            a.mov_ri32(RAX, (uint32_t)st.exit_id);
            a.store32(RCX, (int32_t)offsetof(JitCtx, exit_id), RAX);
            if (st.snap_id < fn.snaps.size())
                a.mov_ri32(RAX, fn.snaps[st.snap_id].pc);
            else
                a.mov_ri32(RAX, fn.entry_pc);
            a.jmp_label(epilogue);
        }

        a.bind_label(l_oom_exit);
        a.load64(RCX, RSP, 120);
        a.mov_ri32(RAX, (uint32_t)-1);
        a.store32(RCX, (int32_t)offsetof(JitCtx, exit_id), RAX);
        a.mov_ri32(RAX, 0xFFFFFFFEu);

        a.bind_label(epilogue);
        a.add_rsp(frame_bytes);
        a.pop(R15);
        a.pop(R14);
        a.pop(R13);
        a.pop(R12);
        a.pop(RDI);
        a.pop(RSI);
        a.pop(RBP);
        a.pop(RBX);
        a.ret();
        return a.resolve();
    }
};

} // namespace

bool jit_ir_emit_x64(VM &vm, const IRFunc &fn, const RegAllocResult &ra, JitPublishFn publish, void *pub_ud,
                     JitCompiledOut *out) {
    (void)vm;
    if (!publish || !out)
        return false;
    X64Emitter em{{}, fn, ra, -1, -1, {}, {}};
    if (!em.emit())
        return false;
    void *slab = nullptr;
    uint8_t *mem = publish(pub_ud, em.a.c.data(), em.a.c.size(), &slab);
    if (!mem)
        return false;
    out->code = mem;
    out->code_size = em.a.c.size();
    out->slab = slab;
    out->uses_type_epoch = fn.uses_type_epoch;
    out->uses_builtins_epoch = fn.uses_builtins_epoch;
    out->uses_young_ic = fn.uses_young_ic;
    out->uses_old_ic = fn.uses_old_ic;
    out->guard_exits = std::move(em.guard_exits);
    return true;
}

#else

bool jit_ir_emit_x64(VM &, const IRFunc &, const RegAllocResult &, JitPublishFn, void *, JitCompiledOut *) {
    return false;
}

#endif

bool jit_ir_compile_loop(VM &vm, Proto *p, Value *sample_base, uint32_t H, uint32_t B, JitPublishFn publish,
                         void *pub_ud, JitCompiledOut *out) {
    IRFunc fn;
    if (!jit_ir_build_loop(vm, p, sample_base, H, B, &fn))
        return false;
    jit_ir_optimize(fn);
    RegAllocResult ra;
    jit_ir_regalloc(fn, &ra);
#if defined(__aarch64__) || defined(_M_ARM64)
    return jit_ir_emit_arm64(vm, fn, ra, publish, pub_ud, out);
#elif defined(__x86_64__) || defined(_M_X64)
    return jit_ir_emit_x64(vm, fn, ra, publish, pub_ud, out);
#else
    (void)vm;
    (void)publish;
    (void)pub_ud;
    (void)out;
    return false;
#endif
}

bool jit_ir_compile_bridge(VM &vm, Proto *p, Value *sample_base, uint32_t start_pc, uint32_t H, uint32_t B,
                           JitPublishFn publish, void *pub_ud, JitCompiledOut *out) {
    IRFunc fn;
    if (!jit_ir_build_bridge(vm, p, sample_base, start_pc, H, B, &fn))
        return false;
    jit_ir_optimize(fn);
    RegAllocResult ra;
    jit_ir_regalloc(fn, &ra);
#if defined(__aarch64__) || defined(_M_ARM64)
    return jit_ir_emit_arm64(vm, fn, ra, publish, pub_ud, out);
#elif defined(__x86_64__) || defined(_M_X64)
    return jit_ir_emit_x64(vm, fn, ra, publish, pub_ud, out);
#else
    (void)vm;
    (void)publish;
    (void)pub_ud;
    (void)out;
    return false;
#endif
}

} // namespace jit
} // namespace pyl

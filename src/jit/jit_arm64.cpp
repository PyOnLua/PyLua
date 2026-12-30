// jit_arm64.cpp — Phase 3C AArch64 (ARM64) 机器码后端
// 独立于宿主平台编译（x86-64 上也可进行编码与发射自测），在 AArch64 目标上通过 jit_ir_compile_* 分发。

#include "jit_ir.h"
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace pyl {
extern "C" int pyl_jit_backedge_due(VM *vm);
extern "C" void pyl_jit_write_barrier_chunk(VM *vm, GCObject *holder, uint32_t chunk, Value v);
extern "C" Value pyl_jit_materialize_tuple(VM *vm, const Value *elems, uint32_t len);
extern "C" Value pyl_jit_alloc_tuple_fast(VM *vm, const Value *elems, uint32_t len);

namespace jit {
namespace {

constexpr uint64_t TAG_INT48 = 0x7FFD000000000000ull;
constexpr uint64_t TAG_SINGLE = 0x7FFE000000000000ull;
constexpr uint64_t V_UNDEF = TAG_SINGLE | 4;

enum ArmReg : int {
    X0 = 0, X1 = 1, X2 = 2, X3 = 3, X4 = 4, X5 = 5, X6 = 6, X7 = 7,
    X8 = 8, X9 = 9, X10 = 10, X11 = 11, X12 = 12, X13 = 13, X14 = 14, X15 = 15,
    X16 = 16, X17 = 17, X19 = 19, X20 = 20, X21 = 21, X22 = 22, X23 = 23,
    X24 = 24, X25 = 25, X26 = 26, X27 = 27, X28 = 28, X29 = 29, X30 = 30, XZR = 31
};

enum ArmFpr : int {
    D0 = 0, D1 = 1, D2 = 2, D3 = 3,
    D8 = 8, D9 = 9, D10 = 10, D11 = 11, D12 = 12, D13 = 13, D14 = 14, D15 = 15
};

// AArch64 条件码（与 B.cond 编码一致）
enum ArmCond : uint32_t {
    AC_EQ = 0x0, AC_NE = 0x1, AC_CS = 0x2, AC_CC = 0x3,
    AC_MI = 0x4, AC_PL = 0x5, AC_VS = 0x6, AC_VC = 0x7,
    AC_HI = 0x8, AC_LS = 0x9, AC_GE = 0xA, AC_LT = 0xB,
    AC_GT = 0xC, AC_LE = 0xD, AC_AL = 0xE
};

static int map_x86_gpr(int x86_r) {
    switch (x86_r) {
    case 3: return X22;
    case 5: return X23;
    case 7: return X24;
    case 11: return X25;
    case 12: return X26;
    case 13: return X27;
    case 14: return X28;
    case 15: return X19; // 注意：X19..X28 为被调用者保存；如用 X19 则由序言统一保存
    default: return X22;
    }
}

static int map_x86_fpr(int xmm_r) {
    switch (xmm_r) {
    case 2: return D8;
    case 3: return D9;
    case 4: return D10;
    case 5: return D11;
    default: return D8;
    }
}

struct Arm64Patch {
    size_t word_idx;
    int label;
    uint8_t kind; // 0 = B (imm26), 1 = B.cond (imm19), 2 = CBZ/CBNZ (imm19)
};

struct Arm64Asm {
    std::vector<uint32_t> words;
    std::vector<int> labels;
    std::vector<Arm64Patch> patches;

    void emit32(uint32_t insn) { words.push_back(insn); }

    int new_label() {
        int id = (int)labels.size();
        labels.push_back(-1);
        return id;
    }
    void bind_label(int id) { labels[id] = (int)words.size(); }

    void b_label(int lbl) {
        patches.push_back({words.size(), lbl, 0});
        emit32(0x14000000u);
    }
    void bcond_label(uint32_t cond, int lbl) {
        patches.push_back({words.size(), lbl, 1});
        emit32(0x54000000u | (cond & 0xFu));
    }
    void cbz(int rt, int lbl, bool nz = false) {
        patches.push_back({words.size(), lbl, 2});
        emit32((nz ? 0xB5000000u : 0xB4000000u) | (uint32_t)(rt & 31));
    }

    // MOVZ / MOVK 装载任意 64 位立即数
    void mov_i64(int rd, uint64_t imm) {
        emit32(0xD2800000u | (((uint32_t)(imm & 0xFFFFu)) << 5) | (uint32_t)(rd & 31));
        for (int s = 1; s < 4; s++) {
            uint16_t part = (uint16_t)((imm >> (16 * s)) & 0xFFFFu);
            if (part != 0)
                emit32(0xF2800000u | ((uint32_t)s << 21) | ((uint32_t)part << 5) | (uint32_t)(rd & 31));
        }
    }
    void mov_rr(int rd, int rn) {
        // ORR Xd, XZR, Xn（注意：rn==31 为 XZR=0，读 SP 请用 mov_from_sp）
        emit32(0xAA0003E0u | ((uint32_t)(rn & 31) << 16) | (uint32_t)(rd & 31));
    }
    void mov_from_sp(int rd) {
        // ADD Xd, SP, #0（AArch64 唯一合法的 SP→GPR 传送）
        add_ri12(rd, 31, 0);
    }

    // 算术/逻辑（64 位）
    void add_rrr(int rd, int rn, int rm) { emit32(0x8B000000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
    void sub_rrr(int rd, int rn, int rm) { emit32(0xCB000000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
    void mul_rrr(int rd, int rn, int rm) { emit32(0x9B007C00u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
    void smulh_rrr(int rd, int rn, int rm) { emit32(0x9B407C00u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
    void sdiv_rrr(int rd, int rn, int rm) { emit32(0x9AC00C00u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
    void neg_rr(int rd, int rm) { sub_rrr(rd, XZR, rm); }
    void and_rrr(int rd, int rn, int rm) { emit32(0x8A000000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
    void orr_rrr(int rd, int rn, int rm) { emit32(0xAA000000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
    void eor_rrr(int rd, int rn, int rm) { emit32(0xCA000000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
    void mvn_rr(int rd, int rm) { emit32(0xAA2003E0u | ((uint32_t)(rm & 31) << 16) | (uint32_t)(rd & 31)); }
    void lslv_rrr(int rd, int rn, int rm) { emit32(0x9AC02000u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
    void asrv_rrr(int rd, int rn, int rm) { emit32(0x9AC02800u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
    void cmp_rr(int rn, int rm) { emit32(0xEB00001Fu | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5)); }
    void tst_rr(int rn, int rm) { emit32(0xEA00001Fu | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5)); }
    void add_ri12(int rd, int rn, uint32_t imm12) { emit32(0x91000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
    void sub_ri12(int rd, int rn, uint32_t imm12) { emit32(0xD1000000u | ((imm12 & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
    void lsr_ri(int rd, int rn, uint32_t sh) { emit32(0xD340FC00u | ((sh & 63u) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }
    void lsl_ri(int rd, int rn, uint32_t sh) {
        uint32_t immr = (64u - (sh & 63u)) & 63u;
        uint32_t imms = 63u - (sh & 63u);
        emit32(0xD3400000u | (immr << 16) | (imms << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31));
    }
    void asr_ri(int rd, int rn, uint32_t sh) { emit32(0x9340FC00u | ((sh & 63u) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rd & 31)); }

    // 内存读写（无符号偏移，按元素宽度缩放；超界则经 X17 计算偏移）
    void ldr64(int rt, int rn, int32_t disp) {
        if (disp >= 0 && (disp % 8) == 0 && (disp / 8) < 4096) {
            emit32(0xF9400000u | (((uint32_t)(disp / 8) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
        } else {
            mov_i64(X17, (uint64_t)(int64_t)disp);
            add_rrr(X17, rn, X17);
            emit32(0xF9400000u | ((uint32_t)X17 << 5) | (uint32_t)(rt & 31));
        }
    }
    void str64(int rt, int rn, int32_t disp) {
        if (disp >= 0 && (disp % 8) == 0 && (disp / 8) < 4096) {
            emit32(0xF9000000u | (((uint32_t)(disp / 8) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
        } else {
            mov_i64(X17, (uint64_t)(int64_t)disp);
            add_rrr(X17, rn, X17);
            emit32(0xF9000000u | ((uint32_t)X17 << 5) | (uint32_t)(rt & 31));
        }
    }
    void ldr32(int rt, int rn, int32_t disp) {
        if (disp >= 0 && (disp % 4) == 0 && (disp / 4) < 4096) {
            emit32(0xB9400000u | (((uint32_t)(disp / 4) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
        } else {
            mov_i64(X17, (uint64_t)(int64_t)disp);
            add_rrr(X17, rn, X17);
            emit32(0xB9400000u | ((uint32_t)X17 << 5) | (uint32_t)(rt & 31));
        }
    }
    void str32(int rt, int rn, int32_t disp) {
        if (disp >= 0 && (disp % 4) == 0 && (disp / 4) < 4096) {
            emit32(0xB9000000u | (((uint32_t)(disp / 4) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
        } else {
            mov_i64(X17, (uint64_t)(int64_t)disp);
            add_rrr(X17, rn, X17);
            emit32(0xB9000000u | ((uint32_t)X17 << 5) | (uint32_t)(rt & 31));
        }
    }
    void ldr8z(int rt, int rn, int32_t disp) {
        if (disp >= 0 && disp < 4096) {
            emit32(0x39400000u | (((uint32_t)disp & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
        } else {
            mov_i64(X17, (uint64_t)(int64_t)disp);
            add_rrr(X17, rn, X17);
            emit32(0x39400000u | ((uint32_t)X17 << 5) | (uint32_t)(rt & 31));
        }
    }
    void ldr16z(int rt, int rn, int32_t disp) {
        if (disp >= 0 && (disp % 2) == 0 && (disp / 2) < 4096) {
            emit32(0x79400000u | (((uint32_t)(disp / 2) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) |
                   (uint32_t)(rt & 31));
        } else {
            mov_i64(X17, (uint64_t)(int64_t)disp);
            add_rrr(X17, rn, X17);
            emit32(0x79400000u | ((uint32_t)X17 << 5) | (uint32_t)(rt & 31));
        }
    }
    void str8(int rt, int rn, int32_t disp) {
        if (disp >= 0 && disp < 4096) {
            emit32(0x39000000u | (((uint32_t)disp & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
        } else {
            mov_i64(X17, (uint64_t)(int64_t)disp);
            add_rrr(X17, rn, X17);
            emit32(0x39000000u | ((uint32_t)X17 << 5) | (uint32_t)(rt & 31));
        }
    }
    void ldr64_idx(int rt, int rn, int rm) { emit32(0xF8607800u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31)); }
    void str64_idx(int rt, int rn, int rm) { emit32(0xF8207800u | ((uint32_t)(rm & 31) << 16) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31)); }

    // 浮点（双精度 D0..D31）
    void fadd(int dd, int dn, int dm) { emit32(0x1E602800u | ((uint32_t)(dm & 31) << 16) | ((uint32_t)(dn & 31) << 5) | (uint32_t)(dd & 31)); }
    void fsub(int dd, int dn, int dm) { emit32(0x1E603800u | ((uint32_t)(dm & 31) << 16) | ((uint32_t)(dn & 31) << 5) | (uint32_t)(dd & 31)); }
    void fmul(int dd, int dn, int dm) { emit32(0x1E600800u | ((uint32_t)(dm & 31) << 16) | ((uint32_t)(dn & 31) << 5) | (uint32_t)(dd & 31)); }
    void fdiv(int dd, int dn, int dm) { emit32(0x1E601800u | ((uint32_t)(dm & 31) << 16) | ((uint32_t)(dn & 31) << 5) | (uint32_t)(dd & 31)); }
    void fneg(int dd, int dn) { emit32(0x1E614000u | ((uint32_t)(dn & 31) << 5) | (uint32_t)(dd & 31)); }
    void fabs(int dd, int dn) { emit32(0x1E60C000u | ((uint32_t)(dn & 31) << 5) | (uint32_t)(dd & 31)); }
    void fmov_dd(int dd, int dn) { emit32(0x1E604000u | ((uint32_t)(dn & 31) << 5) | (uint32_t)(dd & 31)); }
    void fmov_dx(int dd, int xn) { emit32(0x9E670000u | ((uint32_t)(xn & 31) << 5) | (uint32_t)(dd & 31)); }
    void fmov_xd(int xd, int dn) { emit32(0x9E660000u | ((uint32_t)(dn & 31) << 5) | (uint32_t)(xd & 31)); }
    void scvtf(int dd, int xn) { emit32(0x9E620000u | ((uint32_t)(xn & 31) << 5) | (uint32_t)(dd & 31)); }
    void fcmp(int dn, int dm) { emit32(0x1E602000u | ((uint32_t)(dm & 31) << 16) | ((uint32_t)(dn & 31) << 5)); }
    void ldr_d(int dt, int rn, int32_t disp) {
        if (disp >= 0 && (disp % 8) == 0 && (disp / 8) < 4096) {
            emit32(0xFD400000u | (((uint32_t)(disp / 8) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(dt & 31));
        } else {
            mov_i64(X17, (uint64_t)(int64_t)disp);
            add_rrr(X17, rn, X17);
            emit32(0xFD400000u | ((uint32_t)X17 << 5) | (uint32_t)(dt & 31));
        }
    }
    void str_d(int dt, int rn, int32_t disp) {
        if (disp >= 0 && (disp % 8) == 0 && (disp / 8) < 4096) {
            emit32(0xFD000000u | (((uint32_t)(disp / 8) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(dt & 31));
        } else {
            mov_i64(X17, (uint64_t)(int64_t)disp);
            add_rrr(X17, rn, X17);
            emit32(0xFD000000u | ((uint32_t)X17 << 5) | (uint32_t)(dt & 31));
        }
    }

    // 栈帧/调用
    void stp_pre(int rt1, int rt2, int imm7_pairs) {
        emit32(0xA9800000u | (((uint32_t)imm7_pairs & 0x7Fu) << 15) | ((uint32_t)(rt2 & 31) << 10) | (31u << 5) | (uint32_t)(rt1 & 31));
    }
    void ldp_post(int rt1, int rt2, int imm7_pairs) {
        emit32(0xA8C00000u | (((uint32_t)imm7_pairs & 0x7Fu) << 15) | ((uint32_t)(rt2 & 31) << 10) | (31u << 5) | (uint32_t)(rt1 & 31));
    }
    void stp_off(int rt1, int rt2, int32_t byte_off) {
        int32_t imm7 = byte_off / 8;
        emit32(0xA9000000u | (((uint32_t)imm7 & 0x7Fu) << 15) | ((uint32_t)(rt2 & 31) << 10) | (31u << 5) | (uint32_t)(rt1 & 31));
    }
    void ldp_off(int rt1, int rt2, int32_t byte_off) {
        int32_t imm7 = byte_off / 8;
        emit32(0xA9400000u | (((uint32_t)imm7 & 0x7Fu) << 15) | ((uint32_t)(rt2 & 31) << 10) | (31u << 5) | (uint32_t)(rt1 & 31));
    }
    void blr(int rn) { emit32(0xD63F0000u | ((uint32_t)(rn & 31) << 5)); }
    void ret() { emit32(0xD65F03C0u); }

    bool resolve() {
        for (const Arm64Patch &p : patches) {
            if (p.label < 0 || p.label >= (int)labels.size() || labels[p.label] < 0)
                return false;
            int64_t diff = (int64_t)labels[p.label] - (int64_t)p.word_idx;
            if (p.kind == 0) {
                if (diff < -(1LL << 25) || diff >= (1LL << 25))
                    return false;
                words[p.word_idx] |= ((uint32_t)diff & 0x03FFFFFFu);
            } else {
                if (diff < -(1LL << 18) || diff >= (1LL << 18))
                    return false;
                words[p.word_idx] |= (((uint32_t)diff & 0x7FFFFu) << 5);
            }
        }
        return true;
    }
};

struct Arm64Emitter {
    Arm64Asm a;
    const IRFunc &fn;
    const RegAllocResult &ra;
    int loop_lbl = -1;
    std::vector<GuardExitInfo> guard_exits;

    struct BailStub {
        int lbl;
        uint32_t snap_id;
        int32_t exit_id;
    };
    std::vector<BailStub> bails;

    // 栈帧布局（SP + off，16B 对齐）：
    // [0..63]    vtuple 刮擦区（8 个 Value）
    // [64..95]   saved ctx: [64]=JitCtx*, [72]=VM*, [80]=env, [88]=poll_cnt
    // [96..]     spill slots
    int32_t spill_disp(const RegLoc &loc) const { return 96 + loc.spill_off * 8; }

    void canon_fpr(int dreg) {
        a.fcmp(dreg, dreg);
        int l_ok = a.new_label();
        a.bcond_label(AC_VC, l_ok);
        a.mov_i64(X16, 0x7FF8000000000000ull);
        a.fmov_dx(dreg, X16);
        a.bind_label(l_ok);
    }

    void load_gpr(int dst, IRRef r) {
        const RegLoc &loc = ra.locs[r];
        if (loc.is_spill)
            a.ldr64(dst, 31, spill_disp(loc));
        else
            a.mov_rr(dst, map_x86_gpr(loc.reg));
    }
    void store_gpr(IRRef r, int src) {
        const RegLoc &loc = ra.locs[r];
        if (loc.is_spill)
            a.str64(src, 31, spill_disp(loc));
        else
            a.mov_rr(map_x86_gpr(loc.reg), src);
    }
    void load_fpr(int dst, IRRef r) {
        const RegLoc &loc = ra.locs[r];
        if (loc.is_spill)
            a.ldr_d(dst, 31, spill_disp(loc));
        else
            a.fmov_dd(dst, map_x86_fpr(loc.reg));
    }
    void store_fpr(IRRef r, int src) {
        const RegLoc &loc = ra.locs[r];
        if (loc.is_spill)
            a.str_d(src, 31, spill_disp(loc));
        else
            a.fmov_dd(map_x86_fpr(loc.reg), src);
    }

    int add_bail(uint32_t snap_id, bool record_exit = false) {
        int l = a.new_label();
        int32_t eid = -1;
        if (record_exit && snap_id < fn.snaps.size()) {
            eid = (int32_t)guard_exits.size();
            guard_exits.push_back({fn.snaps[snap_id].pc});
        }
        bails.push_back({l, snap_id, eid});
        return l;
    }
    void bail_if(uint32_t cond, uint32_t snap_id, bool record_exit = false) {
        a.bcond_label(cond, add_bail(snap_id, record_exit));
    }

    void emit_wb_call(int holder_reg, int chunk_reg, int val_reg, int l_skip) {
        a.lsr_ri(X9, val_reg, 48);
        a.mov_i64(X13, 0x7FFCu);
        a.cmp_rr(X9, X13);
        a.bcond_label(AC_NE, l_skip);
        a.ldr16z(X9, holder_reg, (int32_t)offsetof(GCObject, marked));
        a.mov_i64(X13, (uint64_t)(mm::OBJ_OLD | 2u));
        a.tst_rr(X9, X13);
        a.bcond_label(AC_EQ, l_skip);
        a.lsr_ri(X2, chunk_reg, 6);
        a.mov_rr(X1, holder_reg);
        a.mov_rr(X3, val_reg);
        a.ldr64(X0, 31, 72); // VM*
        a.mov_i64(X9, (uint64_t)(uintptr_t)&pyl_jit_write_barrier_chunk);
        a.blr(X9);
    }

    bool emit() {
        // 序言：保存 X29, X30 与被调用者保存寄存器 X19..X28, D8..D11
        a.stp_pre(X29, X30, -2); // -16
        a.mov_from_sp(X29);
        int32_t save_bytes = 96; // 10 GPR (80B) + 2*8B = 96B; 再加 D8..D11 (32B) = 128B
        a.sub_ri12(31, 31, 128);
        a.stp_off(X19, X20, 0);
        a.stp_off(X21, X22, 16);
        a.stp_off(X23, X24, 32);
        a.stp_off(X25, X26, 48);
        a.stp_off(X27, X28, 64);
        a.str_d(D8, 31, 80);
        a.str_d(D9, 31, 88);
        a.str_d(D10, 31, 96);
        a.str_d(D11, 31, 104);
        (void)save_bytes;

        int32_t frame_bytes = 96 + ((ra.num_spills * 8 + 15) & ~15);
        if (frame_bytes > 4095)
            return false;
        a.sub_ri12(31, 31, (uint32_t)frame_bytes);

        // X0 = JitCtx*
        a.str64(X0, 31, 64);
        a.ldr64(X9, X0, (int32_t)offsetof(JitCtx, vm));
        a.str64(X9, 31, 72);
        a.ldr64(X9, X0, (int32_t)offsetof(JitCtx, env));
        a.str64(X9, 31, 80);
        a.mov_i64(X9, 64);
        a.str64(X9, 31, 88); // poll_cnt = 64
        a.ldr64(X20, X0, (int32_t)offsetof(JitCtx, base));
        a.ldr64(X21, X0, (int32_t)offsetof(JitCtx, breaker));

        int epilogue = a.new_label();
        int l_oom_exit = a.new_label();
        loop_lbl = a.new_label();
        uint32_t loop_pos = fn.loop_pos;

        auto emit_phi_moves = [&](bool is_backedge) {
            if (fn.is_bridge)
                return;
            struct Move {
                RegLoc dst;
                RegLoc src;
                bool is_dbl;
            };
            std::vector<Move> moves;
            for (uint32_t i = loop_pos + 1; i < (uint32_t)fn.insns.size(); i++) {
                const IRInst &phi = fn.insns[i];
                if (phi.op != IR_PHI)
                    break;
                if (phi.flags & 1u)
                    continue;
                IRRef sref = is_backedge ? phi.op2 : phi.op1;
                if (sref >= fn.insns.size())
                    continue;
                RegLoc dl = ra.locs[i];
                RegLoc sl = ra.locs[sref];
                if (dl.is_spill == sl.is_spill &&
                    (dl.is_spill ? (dl.spill_off == sl.spill_off) : (dl.is_xmm == sl.is_xmm && dl.reg == sl.reg)))
                    continue;
                moves.push_back({dl, sl, phi.type == IRT_DBL});
            }
            auto loc_eq = [](const RegLoc &a1, const RegLoc &a2) {
                if (a1.is_spill || a2.is_spill)
                    return a1.is_spill && a2.is_spill && a1.spill_off == a2.spill_off;
                return a1.is_xmm == a2.is_xmm && a1.reg == a2.reg;
            };
            auto do_copy = [&](const RegLoc &dl, const RegLoc &sl, bool is_dbl) {
                if (is_dbl) {
                    if (sl.reg == -1 && !sl.is_spill) {
                        if (sl.is_xmm)
                            a.fmov_dd(D0, D3);
                        else
                            a.fmov_dx(D0, X15);
                    } else if (sl.is_spill)
                        a.ldr_d(D0, 31, spill_disp(sl));
                    else
                        a.fmov_dd(D0, map_x86_fpr(sl.reg));
                    if (dl.is_spill)
                        a.str_d(D0, 31, spill_disp(dl));
                    else
                        a.fmov_dd(map_x86_fpr(dl.reg), D0);
                } else {
                    if (sl.reg == -1 && !sl.is_spill) {
                        if (sl.is_xmm)
                            a.fmov_xd(X9, D3);
                        else
                            a.mov_rr(X9, X15);
                    } else if (sl.is_spill)
                        a.ldr64(X9, 31, spill_disp(sl));
                    else
                        a.mov_rr(X9, map_x86_gpr(sl.reg));
                    if (dl.is_spill)
                        a.str64(X9, 31, spill_disp(dl));
                    else
                        a.mov_rr(map_x86_gpr(dl.reg), X9);
                }
            };
            while (!moves.empty()) {
                int ready = -1;
                for (int k = 0; k < (int)moves.size(); k++) {
                    bool blocked = false;
                    for (int m = 0; m < (int)moves.size(); m++) {
                        if (k != m && loc_eq(moves[k].dst, moves[m].src)) {
                            blocked = true;
                            break;
                        }
                    }
                    if (!blocked) {
                        ready = k;
                        break;
                    }
                }
                if (ready >= 0) {
                    do_copy(moves[ready].dst, moves[ready].src, moves[ready].is_dbl);
                    moves.erase(moves.begin() + ready);
                } else {
                    Move cyc = moves.back();
                    RegLoc tmp_loc{cyc.is_dbl, false, -1, 0};
                    if (cyc.is_dbl) {
                        if (cyc.dst.is_spill)
                            a.ldr_d(D3, 31, spill_disp(cyc.dst));
                        else
                            a.fmov_dd(D3, map_x86_fpr(cyc.dst.reg));
                    } else {
                        if (cyc.dst.is_spill)
                            a.ldr64(X15, 31, spill_disp(cyc.dst));
                        else
                            a.mov_rr(X15, map_x86_gpr(cyc.dst.reg));
                    }
                    do_copy(cyc.dst, cyc.src, cyc.is_dbl);
                    moves.pop_back();
                    for (auto &m : moves) {
                        if (loc_eq(m.src, cyc.dst))
                            m.src = tmp_loc;
                    }
                }
            }
        };

        for (uint32_t i = 0; i < (uint32_t)fn.insns.size(); i++) {
            const IRInst &ins = fn.insns[i];
            if ((ins.flags & 1u) || ins.op == IR_NOP)
                continue;

            switch (ins.op) {
            case IR_KINT:
            case IR_KVAL:
            case IR_KPTR:
                a.mov_i64(X9, ins.imm64);
                store_gpr(i, X9);
                break;
            case IR_KDBL:
                a.mov_i64(X9, ins.imm64);
                a.fmov_dx(D0, X9);
                store_fpr(i, D0);
                break;
            case IR_SLOAD_INT:
                a.ldr64(X9, X20, (int32_t)ins.aux * 8);
                a.lsr_ri(X10, X9, 48);
                a.mov_i64(X11, 0x7FFDu);
                a.cmp_rr(X10, X11);
                bail_if(AC_NE, ins.snap_id);
                a.lsl_ri(X9, X9, 16);
                a.asr_ri(X9, X9, 16);
                store_gpr(i, X9);
                break;
            case IR_SLOAD_DBL: {
                a.ldr64(X9, X20, (int32_t)ins.aux * 8);
                a.lsr_ri(X10, X9, 48);
                int l_ok = a.new_label();
                a.mov_i64(X11, 0x7FF9u);
                a.cmp_rr(X10, X11);
                a.bcond_label(AC_CC, l_ok);
                a.mov_i64(X11, 0x8000u);
                a.cmp_rr(X10, X11);
                a.bcond_label(AC_CS, l_ok);
                a.b_label(add_bail(ins.snap_id));
                a.bind_label(l_ok);
                a.fmov_dx(D0, X9);
                store_fpr(i, D0);
                break;
            }
            case IR_SLOAD_VAL:
                a.ldr64(X9, X20, (int32_t)ins.aux * 8);
                a.mov_i64(X10, V_UNDEF);
                a.cmp_rr(X9, X10);
                bail_if(AC_EQ, ins.snap_id);
                store_gpr(i, X9);
                break;
            case IR_UNBOX_INT:
                load_gpr(X9, ins.op1);
                if (!(ins.flags & IRF_NO_CHECK)) {
                    a.lsr_ri(X10, X9, 48);
                    a.mov_i64(X11, 0x7FFDu);
                    a.cmp_rr(X10, X11);
                    bail_if(AC_NE, ins.snap_id);
                }
                a.lsl_ri(X9, X9, 16);
                a.asr_ri(X9, X9, 16);
                store_gpr(i, X9);
                break;
            case IR_UNBOX_DBL: {
                load_gpr(X9, ins.op1);
                if (ins.flags & IRF_NO_CHECK) {
                    a.fmov_dx(D0, X9);
                    store_fpr(i, D0);
                    break;
                }
                a.lsr_ri(X10, X9, 48);
                int l_ok = a.new_label(), l_done = a.new_label(), l_not_int = a.new_label();
                a.mov_i64(X11, 0x7FFDu);
                a.cmp_rr(X10, X11);
                a.bcond_label(AC_NE, l_not_int);
                a.lsl_ri(X9, X9, 16);
                a.asr_ri(X9, X9, 16);
                a.scvtf(D0, X9);
                a.b_label(l_done);
                a.bind_label(l_not_int);
                a.mov_i64(X11, 0x7FF9u);
                a.cmp_rr(X10, X11);
                a.bcond_label(AC_CC, l_ok);
                a.mov_i64(X11, 0x8000u);
                a.cmp_rr(X10, X11);
                a.bcond_label(AC_CS, l_ok);
                a.b_label(add_bail(ins.snap_id));
                a.bind_label(l_ok);
                a.fmov_dx(D0, X9);
                a.bind_label(l_done);
                store_fpr(i, D0);
                break;
            }
            case IR_BOX_INT:
                load_gpr(X9, ins.op1);
                a.mov_i64(X10, 0x0000FFFFFFFFFFFFull);
                a.and_rrr(X9, X9, X10);
                a.mov_i64(X10, TAG_INT48);
                a.orr_rrr(X9, X9, X10);
                store_gpr(i, X9);
                break;
            case IR_BOX_DBL:
                load_fpr(D0, ins.op1);
                canon_fpr(D0);
                a.fmov_xd(X9, D0);
                store_gpr(i, X9);
                break;
            case IR_I2D:
                load_gpr(X9, ins.op1);
                a.scvtf(D0, X9);
                store_fpr(i, D0);
                break;
            case IR_IADD:
                load_gpr(X9, ins.op1);
                load_gpr(X10, ins.op2);
                a.add_rrr(X9, X9, X10);
                store_gpr(i, X9);
                break;
            case IR_ISUB:
                load_gpr(X9, ins.op1);
                load_gpr(X10, ins.op2);
                a.sub_rrr(X9, X9, X10);
                store_gpr(i, X9);
                break;
            case IR_IMUL:
                load_gpr(X9, ins.op1);
                load_gpr(X10, ins.op2);
                if (ins.snap_id != 0xFFFFFFFFu) {
                    a.mul_rrr(X11, X9, X10);
                    a.smulh_rrr(X12, X9, X10);
                    a.asr_ri(X13, X11, 63);
                    a.cmp_rr(X12, X13);
                    bail_if(AC_NE, ins.snap_id);
                    store_gpr(i, X11);
                } else {
                    a.mul_rrr(X9, X9, X10);
                    store_gpr(i, X9);
                }
                break;
            case IR_IDIV:
            case IR_IMOD: {
                load_gpr(X9, ins.op1);
                load_gpr(X10, ins.op2);
                a.cbz(X10, add_bail(ins.snap_id), false);
                a.sdiv_rrr(X11, X9, X10); // q
                a.mul_rrr(X12, X11, X10);
                a.sub_rrr(X12, X9, X12);  // r = a - q*b
                int l_done = a.new_label();
                a.cbz(X12, l_done, false);
                a.eor_rrr(X13, X9, X10);
                a.cmp_rr(X13, XZR);
                a.bcond_label(AC_GE, l_done);
                if (ins.op == IR_IDIV) {
                    a.sub_ri12(X11, X11, 1);
                } else {
                    a.add_rrr(X12, X12, X10);
                }
                a.bind_label(l_done);
                store_gpr(i, ins.op == IR_IDIV ? X11 : X12);
                break;
            }
            case IR_INEG:
                load_gpr(X9, ins.op1);
                a.neg_rr(X9, X9);
                store_gpr(i, X9);
                break;
            case IR_IBNOT:
                load_gpr(X9, ins.op1);
                a.mvn_rr(X9, X9);
                store_gpr(i, X9);
                break;
            case IR_IBAND:
                load_gpr(X9, ins.op1);
                load_gpr(X10, ins.op2);
                a.and_rrr(X9, X9, X10);
                store_gpr(i, X9);
                break;
            case IR_IBOR:
                load_gpr(X9, ins.op1);
                load_gpr(X10, ins.op2);
                a.orr_rrr(X9, X9, X10);
                store_gpr(i, X9);
                break;
            case IR_IBXOR:
                load_gpr(X9, ins.op1);
                load_gpr(X10, ins.op2);
                a.eor_rrr(X9, X9, X10);
                store_gpr(i, X9);
                break;
            case IR_ISHL:
                load_gpr(X9, ins.op1);
                load_gpr(X10, ins.op2);
                if (ins.snap_id != 0xFFFFFFFFu) {
                    a.mov_i64(X11, 48);
                    a.cmp_rr(X10, X11);
                    bail_if(AC_CS, ins.snap_id);
                    a.lslv_rrr(X11, X9, X10);
                    a.asrv_rrr(X12, X11, X10);
                    a.cmp_rr(X12, X9);
                    bail_if(AC_NE, ins.snap_id);
                    store_gpr(i, X11);
                } else {
                    a.lslv_rrr(X9, X9, X10);
                    store_gpr(i, X9);
                }
                break;
            case IR_ISHR:
                load_gpr(X9, ins.op1);
                load_gpr(X10, ins.op2);
                a.asrv_rrr(X9, X9, X10);
                store_gpr(i, X9);
                break;
            case IR_IABS: {
                load_gpr(X9, ins.op1);
                a.cmp_rr(X9, XZR);
                int l_ok = a.new_label();
                a.bcond_label(AC_GE, l_ok);
                a.neg_rr(X9, X9);
                a.bind_label(l_ok);
                store_gpr(i, X9);
                break;
            }
            case IR_IMIN:
            case IR_IMAX: {
                load_gpr(X9, ins.op1);
                load_gpr(X10, ins.op2);
                a.cmp_rr(X9, X10);
                int l_keep = a.new_label();
                a.bcond_label(ins.op == IR_IMIN ? AC_LE : AC_GE, l_keep);
                a.mov_rr(X9, X10);
                a.bind_label(l_keep);
                store_gpr(i, X9);
                break;
            }
            case IR_FITS48:
                load_gpr(X9, ins.op1);
                a.lsl_ri(X10, X9, 16);
                a.asr_ri(X10, X10, 16);
                a.cmp_rr(X9, X10);
                bail_if(AC_NE, ins.snap_id);
                break;
            case IR_DADD:
                load_fpr(D0, ins.op1);
                load_fpr(D1, ins.op2);
                a.fadd(D0, D0, D1);
                store_fpr(i, D0);
                break;
            case IR_DSUB:
                load_fpr(D0, ins.op1);
                load_fpr(D1, ins.op2);
                a.fsub(D0, D0, D1);
                store_fpr(i, D0);
                break;
            case IR_DMUL:
                load_fpr(D0, ins.op1);
                load_fpr(D1, ins.op2);
                a.fmul(D0, D0, D1);
                store_fpr(i, D0);
                break;
            case IR_DDIV:
                load_fpr(D0, ins.op1);
                load_fpr(D1, ins.op2);
                a.fdiv(D0, D0, D1);
                store_fpr(i, D0);
                break;
            case IR_DNEG:
                load_fpr(D0, ins.op1);
                a.fneg(D0, D0);
                store_fpr(i, D0);
                break;
            case IR_DABS:
                load_fpr(D0, ins.op1);
                a.fabs(D0, D0);
                store_fpr(i, D0);
                break;
            case IR_DMIN:
            case IR_DMAX: {
                load_fpr(D0, ins.op1);
                load_fpr(D1, ins.op2);
                a.fcmp(D0, D1);
                int l_keep = a.new_label();
                a.bcond_label(AC_VS, l_keep);
                a.bcond_label(ins.op == IR_DMIN ? AC_LE : AC_GE, l_keep);
                a.fmov_dd(D0, D1);
                a.bind_label(l_keep);
                store_fpr(i, D0);
                break;
            }
            case IR_GUARD_VAL_EQ:
                load_gpr(X9, ins.op1);
                a.mov_i64(X10, ins.imm64);
                a.cmp_rr(X9, X10);
                bail_if(AC_NE, ins.snap_id);
                break;
            case IR_GUARD_NZ:
                if (fn.insns[ins.op1].type == IRT_DBL) {
                    load_fpr(D0, ins.op1);
                    a.fmov_dx(D1, XZR);
                    a.fcmp(D0, D1);
                    int l_ok = a.new_label();
                    a.bcond_label(AC_VS, l_ok);
                    bail_if(AC_EQ, ins.snap_id);
                    a.bind_label(l_ok);
                } else {
                    load_gpr(X9, ins.op1);
                    a.cbz(X9, add_bail(ins.snap_id), false);
                }
                break;
            case IR_GUARD_ICMP: {
                load_gpr(X9, ins.op1);
                load_gpr(X10, ins.op2);
                a.cmp_rr(X9, X10);
                uint32_t inv = (ins.aux == IC_EQ) ? AC_NE
                               : (ins.aux == IC_NE) ? AC_EQ
                               : (ins.aux == IC_LT) ? AC_GE
                               : (ins.aux == IC_LE) ? AC_GT
                               : (ins.aux == IC_GT) ? AC_LE
                                                    : AC_LT;
                bail_if(inv, ins.snap_id, (ins.flags & 4u) != 0);
                break;
            }
            case IR_GUARD_DCMP: {
                load_fpr(D0, ins.op1);
                load_fpr(D1, ins.op2);
                a.fcmp(D0, D1);
                int bail = add_bail(ins.snap_id, (ins.flags & 4u) != 0);
                if (ins.aux == IC_NE) {
                    int l_ok = a.new_label();
                    a.bcond_label(AC_VS, l_ok); // NaN != anything is true
                    a.bcond_label(AC_EQ, bail);
                    a.bind_label(l_ok);
                } else {
                    a.bcond_label(AC_VS, bail); // NaN fails ordered comparisons
                    uint32_t inv = (ins.aux == IC_EQ) ? AC_NE
                                   : (ins.aux == IC_LT) ? AC_GE
                                   : (ins.aux == IC_LE) ? AC_GT
                                   : (ins.aux == IC_GT) ? AC_LE
                                                        : AC_LT;
                    a.bcond_label(inv, bail);
                }
                break;
            }
            case IR_GUARD_TRUE:
            case IR_GUARD_FALSE: {
                bool want_true = (ins.op == IR_GUARD_TRUE);
                bool br = (ins.flags & 4u) != 0;
                IRType ct = fn.insns[ins.op1].type;
                if (ct == IRT_INT) {
                    load_gpr(X9, ins.op1);
                    a.cbz(X9, add_bail(ins.snap_id, br), !want_true);
                } else if (ct == IRT_DBL) {
                    load_fpr(D0, ins.op1);
                    a.fmov_dx(D1, XZR);
                    a.fcmp(D0, D1);
                    int bail = add_bail(ins.snap_id, br);
                    if (want_true) {
                        int l_ok = a.new_label();
                        a.bcond_label(AC_VS, l_ok); // NaN is truthy
                        a.bcond_label(AC_EQ, bail);
                        a.bind_label(l_ok);
                    } else {
                        a.bcond_label(AC_VS, bail); // NaN is not falsy
                        a.bcond_label(AC_NE, bail);
                    }
                } else {
                    uint32_t deopt_snap = (ins.flags & 8u) ? ins.aux : ins.snap_id;
                    bool deopt_br = (ins.flags & 8u) ? false : br;
                    load_gpr(X9, ins.op1);
                    a.lsr_ri(X10, X9, 48);
                    a.mov_i64(X11, 0x7FFDu);
                    a.cmp_rr(X10, X11);
                    int l_not_int = a.new_label(), l_done = a.new_label();
                    a.bcond_label(AC_NE, l_not_int);
                    a.lsl_ri(X9, X9, 16);
                    a.asr_ri(X9, X9, 16);
                    a.cbz(X9, add_bail(ins.snap_id, br), !want_true);
                    a.b_label(l_done);
                    a.bind_label(l_not_int);
                    int bail = add_bail(ins.snap_id, br);
                    int deopt_bail = add_bail(deopt_snap, deopt_br);
                    a.mov_i64(X10, (uint64_t)VAL_FALSE);
                    a.cmp_rr(X9, X10);
                    if (want_true) {
                        a.bcond_label(AC_EQ, bail);
                        a.mov_i64(X10, (uint64_t)VAL_NONE);
                        a.cmp_rr(X9, X10);
                        a.bcond_label(AC_EQ, bail);
                        a.mov_i64(X10, (uint64_t)VAL_TRUE);
                        a.cmp_rr(X9, X10);
                        a.bcond_label(AC_NE, deopt_bail);
                    } else {
                        a.bcond_label(AC_EQ, l_done);
                        a.mov_i64(X10, (uint64_t)VAL_NONE);
                        a.cmp_rr(X9, X10);
                        a.bcond_label(AC_EQ, l_done);
                        a.mov_i64(X10, (uint64_t)VAL_TRUE);
                        a.cmp_rr(X9, X10);
                        a.bcond_label(AC_EQ, bail);
                        a.b_label(deopt_bail);
                    }
                    a.bind_label(l_done);
                }
                break;
            }
            case IR_GUARD_PTR_TT:
                load_gpr(X9, ins.op1);
                a.lsr_ri(X10, X9, 48);
                a.mov_i64(X11, 0x7FFCu);
                a.cmp_rr(X10, X11);
                bail_if(AC_NE, ins.snap_id);
                a.mov_i64(X10, 0x0000FFFFFFFFFFFFull);
                a.and_rrr(X9, X9, X10);
                a.ldr8z(X10, X9, (int32_t)offsetof(GCObject, tt));
                a.mov_i64(X11, ins.aux);
                a.cmp_rr(X10, X11);
                bail_if(AC_NE, ins.snap_id);
                store_gpr(i, X9);
                break;
            case IR_GUARD_LIST_STRAT:
                load_gpr(X9, ins.op1);
                a.ldr8z(X10, X9, (int32_t)offsetof(GCObject, flags));
                a.mov_i64(X11, mm::OBJ_FLAG_LIST_STRAT_MASK);
                a.and_rrr(X10, X10, X11);
                a.mov_i64(X11, (uint64_t)ins.aux << mm::OBJ_FLAG_LIST_STRAT_SHIFT);
                a.cmp_rr(X10, X11);
                bail_if(AC_NE, ins.snap_id);
                break;
            case IR_GUARD_SHAPE:
                load_gpr(X9, ins.op1);
                a.ldr64(X10, X9, (int32_t)offsetof(Instance, attrs));
                a.cbz(X10, add_bail(ins.snap_id), true);
                a.ldr64(X10, X9, (int32_t)offsetof(Instance, shape));
                a.mov_i64(X11, ins.imm64);
                a.cmp_rr(X10, X11);
                bail_if(AC_NE, ins.snap_id);
                if (ins.op2 != IR_NONE) {
                    a.ldr64(X12, X9, (int32_t)offsetof(Instance, type));
                    a.ldr32(X10, X12, (int32_t)offsetof(Type, mro_epoch));
                    a.ldr64(X13, 31, 72); // VM*
                    a.ldr32(X11, X13, (int32_t)offsetof(VM, type_dict_epoch));
                    a.cmp_rr(X10, X11);
                    bail_if(AC_NE, ins.snap_id);
                    a.ldr32(X10, X12, (int32_t)offsetof(Type, mro_stamp));
                    load_gpr(X11, ins.op2);
                    a.cmp_rr(X10, X11);
                    bail_if(AC_NE, ins.snap_id);
                }
                if (ins.aux != 0xFFFFFFFFu) {
                    a.mov_i64(X10, (uint64_t)ins.aux);
                    a.ldr32(X11, X9, (int32_t)offsetof(Instance, slot_cap));
                    a.mov_i64(X12, 0x7FFFFFFFull);
                    a.and_rrr(X11, X11, X12);
                    a.cmp_rr(X10, X11);
                    bail_if(AC_CS, ins.snap_id);
                }
                break;
            case IR_GUARD_RANGE: {
                load_gpr(X9, ins.op1);
                load_gpr(X10, ins.op2);
                if (!(ins.flags & IRF_NONNEG_PROVEN)) {
                    a.cmp_rr(X9, XZR);
                    int l_ok = a.new_label();
                    a.bcond_label(AC_GE, l_ok);
                    a.add_rrr(X9, X9, X10);
                    a.cmp_rr(X9, XZR);
                    bail_if(AC_LT, ins.snap_id);
                    a.bind_label(l_ok);
                }
                if (!((ins.flags & IRF_NONNEG_PROVEN) && (ins.flags & IRF_UPPER_PROVEN))) {
                    a.cmp_rr(X9, X10);
                    bail_if(AC_CS, ins.snap_id);
                }
                store_gpr(i, X9);
                break;
            }
            case IR_LIST_LEN:
                load_gpr(X9, ins.op1);
                a.ldr32(X9, X9, (int32_t)offsetof(List, size));
                store_gpr(i, X9);
                break;
            case IR_LIST_ITEMS:
                load_gpr(X9, ins.op1);
                a.ldr64(X9, X9, (int32_t)offsetof(List, items));
                store_gpr(i, X9);
                break;
            case IR_TUPLE_LEN:
                load_gpr(X9, ins.op1);
                a.ldr32(X9, X9, (int32_t)offsetof(Tuple, len));
                store_gpr(i, X9);
                break;
            case IR_TUPLE_ITEMS:
                load_gpr(X9, ins.op1);
                a.add_ri12(X9, X9, (uint32_t)offsetof(Tuple, items));
                store_gpr(i, X9);
                break;
            case IR_ARRAY_LOAD:
                load_gpr(X9, ins.op1);
                load_gpr(X10, ins.op2);
                a.ldr64_idx(X9, X9, X10);
                store_gpr(i, X9);
                break;
            case IR_ARRAY_STORE: {
                load_gpr(X9, ins.op1);
                load_gpr(X10, ins.op2);
                load_gpr(X11, ins.aux);
                a.str64_idx(X11, X9, X10);
                load_gpr(X12, (IRRef)ins.imm64);
                a.ldr8z(X13, X12, (int32_t)offsetof(GCObject, flags));
                a.mov_i64(X14, ~((uint64_t)mm::OBJ_FLAG_LIST_STRAT_MASK));
                a.and_rrr(X13, X13, X14);
                a.str8(X13, X12, (int32_t)offsetof(GCObject, flags));
                int l_skip = a.new_label();
                emit_wb_call(X12, X10, X11, l_skip);
                a.bind_label(l_skip);
                break;
            }
            case IR_INST_SLOTS:
                load_gpr(X9, ins.op1);
                a.ldr64(X9, X9, (int32_t)offsetof(Instance, slots));
                store_gpr(i, X9);
                break;
            case IR_SLOT_LOAD:
                load_gpr(X9, ins.op1);
                a.ldr64(X9, X9, (int32_t)ins.aux * 8);
                a.mov_i64(X10, V_UNDEF);
                a.cmp_rr(X9, X10);
                bail_if(AC_EQ, ins.snap_id);
                store_gpr(i, X9);
                break;
            case IR_SLOT_STORE: {
                load_gpr(X9, ins.op1);
                load_gpr(X11, ins.op2);
                a.str64(X11, X9, (int32_t)ins.aux * 8);
                load_gpr(X12, (IRRef)ins.imm64);
                a.ldr32(X10, X12, (int32_t)offsetof(Instance, attrs_version));
                a.add_ri12(X10, X10, 1);
                a.str32(X10, X12, (int32_t)offsetof(Instance, attrs_version));
                a.mov_i64(X10, ins.aux);
                int l_skip = a.new_label();
                emit_wb_call(X12, X10, X11, l_skip);
                a.bind_label(l_skip);
                break;
            }
            case IR_UPVAL_LOAD: {
                a.ldr64(X9, 31, 72); // VM*
                a.ldr64(X9, X9, (int32_t)offsetof(VM, co));
                a.ldr64(X9, X9, (int32_t)offsetof(Coroutine, ci));
                a.ldr64(X9, X9, (int32_t)offsetof(Frame, func));
                a.ldr64(X9, X9, 0); // *ci->func (Value)
                a.mov_i64(X10, 0x0000FFFFFFFFFFFFull);
                a.and_rrr(X9, X9, X10); // Function*
                a.ldr64(X9, X9, (int32_t)offsetof(Function, upvals));
                a.ldr64(X9, X9, (int32_t)(ins.aux * 8)); // Upvalue*
                a.ldr64(X9, X9, (int32_t)offsetof(Upvalue, slot));
                a.ldr64(X9, X9, 0); // *uv->slot
                a.mov_i64(X10, V_UNDEF);
                a.cmp_rr(X9, X10);
                bail_if(AC_EQ, ins.snap_id);
                store_gpr(i, X9);
                break;
            }
            case IR_ALLOC_TUPLE:
                if (ins.aux < fn.vtuples.size()) {
                    const IRVTuple &vt = fn.vtuples[ins.aux];
                    for (size_t k = 0; k < vt.elems.size() && k < 8; k++) {
                        IRRef er = vt.elems[k];
                        IRType et = fn.insns[er].type;
                        if (et == IRT_INT) {
                            load_gpr(X9, er);
                            a.mov_i64(X10, 0x0000FFFFFFFFFFFFull);
                            a.and_rrr(X9, X9, X10);
                            a.mov_i64(X10, TAG_INT48);
                            a.orr_rrr(X9, X9, X10);
                        } else if (et == IRT_DBL) {
                            load_fpr(D0, er);
                            canon_fpr(D0);
                            a.fmov_xd(X9, D0);
                        } else {
                            load_gpr(X9, er);
                        }
                        a.str64(X9, 31, (int32_t)k * 8);
                    }
                    a.ldr64(X0, 31, 72); // VM*
                    a.mov_from_sp(X1);   // elems buffer at SP+0
                    a.mov_i64(X2, (uint64_t)vt.elems.size());
                    a.mov_i64(X9, (uint64_t)(uintptr_t)&pyl_jit_alloc_tuple_fast);
                    a.blr(X9);
                    a.mov_i64(X10, V_UNDEF);
                    a.cmp_rr(X0, X10);
                    if (ins.snap_id != 0xFFFFFFFFu)
                        bail_if(AC_EQ, ins.snap_id);
                    else
                        a.bcond_label(AC_EQ, l_oom_exit);
                    store_gpr(i, X0);
                }
                break;
            case IR_GLOBAL_LOAD: {
                uint16_t slot_idx = (uint16_t)ins.imm64;
                uint32_t gpc = ins.aux;
                Instruction gi = fn.proto->code[gpc];
                uint32_t bx = ((Op)i_op(gi) == OP_CALL_GLOBAL) ? (uint32_t)(i_c(gi) | (i_k(gi) << 8)) : i_bx(gi);
                a.mov_i64(X12, (uint64_t)(uintptr_t)&fn.proto->ics[slot_idx]);
                a.ldr64(X13, 31, 72); // VM*
                a.ldr16z(X9, X12, (int32_t)offsetof(ICSlot, addr));
                a.ldr8z(X10, X12, (int32_t)offsetof(ICSlot, valid));
                a.lsl_ri(X10, X10, 16);
                a.orr_rrr(X9, X9, X10);
                int l_ic_ok = a.new_label();
                a.ldr32(X10, X13, (int32_t)offsetof(VM, ic_check_old));
                a.cmp_rr(X9, X10);
                a.bcond_label(AC_EQ, l_ic_ok);
                a.ldr32(X10, X13, (int32_t)offsetof(VM, ic_check_young));
                a.cmp_rr(X9, X10);
                bail_if(AC_NE, ins.snap_id);
                a.bind_label(l_ic_ok);
                a.ldr64(X14, 31, 80); // env
                a.cbz(X14, add_bail(ins.snap_id), false);
                a.mov_i64(X10, (uint64_t)((uintptr_t)1 << 63));
                a.orr_rrr(X9, X14, X10);
                a.ldr64(X10, X12, (int32_t)offsetof(ICSlot, key1));
                a.cmp_rr(X9, X10);
                bail_if(AC_NE, ins.snap_id);
                a.mov_i64(X15, (uint64_t)(uintptr_t)fn.proto);
                a.ldr64(X15, X15, (int32_t)offsetof(Proto, k));
                a.ldr64(X15, X15, (int32_t)(bx * 8));
                a.mov_i64(X10, 0x0000FFFFFFFFFFFFull);
                a.and_rrr(X9, X15, X10);
                a.ldr64(X10, X12, (int32_t)offsetof(ICSlot, key2));
                a.cmp_rr(X9, X10);
                bail_if(AC_NE, ins.snap_id);
                a.ldr64(X9, X14, (int32_t)offsetof(Dict, gen));
                a.ldr64(X10, X12, (int32_t)offsetof(ICSlot, ver1));
                a.cmp_rr(X9, X10);
                bail_if(AC_NE, ins.snap_id);
                a.ldr8z(X10, X12, (int32_t)offsetof(ICSlot, kind));
                int l_kind3 = a.new_label(), l_done = a.new_label();
                a.mov_i64(X11, 5);
                a.cmp_rr(X10, X11);
                a.bcond_label(AC_NE, l_kind3);
                a.ldr32(X9, X12, (int32_t)offsetof(ICSlot, aux));
                a.ldr32(X10, X14, (int32_t)offsetof(Dict, esize));
                a.cmp_rr(X9, X10);
                bail_if(AC_CS, ins.snap_id);
                a.ldr64(X14, X14, (int32_t)offsetof(Dict, entries));
                a.cbz(X14, add_bail(ins.snap_id), false);
                a.lsl_ri(X9, X9, 4);
                a.add_rrr(X14, X14, X9);
                a.ldr64(X9, X14, (int32_t)offsetof(Entry, k));
                a.cmp_rr(X9, X15);
                bail_if(AC_NE, ins.snap_id);
                a.ldr64(X9, X14, (int32_t)offsetof(Entry, v));
                a.mov_i64(X10, V_UNDEF);
                a.cmp_rr(X9, X10);
                bail_if(AC_EQ, ins.snap_id);
                a.b_label(l_done);
                a.bind_label(l_kind3);
                a.mov_i64(X11, 3);
                a.cmp_rr(X10, X11);
                bail_if(AC_NE, ins.snap_id);
                a.ldr64(X14, X13, (int32_t)offsetof(VM, builtins));
                a.cbz(X14, add_bail(ins.snap_id), false);
                a.ldr32(X9, X14, (int32_t)offsetof(Dict, version));
                a.ldr32(X10, X12, (int32_t)offsetof(ICSlot, ver2));
                a.cmp_rr(X9, X10);
                bail_if(AC_NE, ins.snap_id);
                a.ldr64(X9, X12, (int32_t)offsetof(ICSlot, val));
                a.mov_i64(X10, V_UNDEF);
                a.cmp_rr(X9, X10);
                bail_if(AC_EQ, ins.snap_id);
                a.bind_label(l_done);
                store_gpr(i, X9);
                break;
            }
            case IR_LEN_VAL: {
                load_gpr(X9, ins.op1);
                a.lsr_ri(X10, X9, 48);
                a.mov_i64(X11, 0x7FFCu);
                a.cmp_rr(X10, X11);
                bail_if(AC_NE, ins.snap_id);
                a.mov_i64(X10, 0x0000FFFFFFFFFFFFull);
                a.and_rrr(X9, X9, X10);
                a.ldr8z(X10, X9, (int32_t)offsetof(GCObject, tt));
                int l_tup = a.new_label(), l_dict = a.new_label(), l_bytes = a.new_label(), l_ba = a.new_label(),
                    l_str = a.new_label(), l_store = a.new_label();
                a.mov_i64(X11, T_LIST);
                a.cmp_rr(X10, X11);
                a.bcond_label(AC_NE, l_tup);
                a.ldr32(X9, X9, (int32_t)offsetof(List, size));
                a.b_label(l_store);
                a.bind_label(l_tup);
                a.mov_i64(X11, T_TUPLE);
                a.cmp_rr(X10, X11);
                a.bcond_label(AC_NE, l_dict);
                a.ldr32(X9, X9, (int32_t)offsetof(Tuple, len));
                a.b_label(l_store);
                a.bind_label(l_dict);
                a.mov_i64(X11, T_DICT);
                a.cmp_rr(X10, X11);
                a.bcond_label(AC_NE, l_bytes);
                a.ldr32(X9, X9, (int32_t)offsetof(Dict, elive));
                a.b_label(l_store);
                a.bind_label(l_bytes);
                a.mov_i64(X11, T_BYTES);
                a.cmp_rr(X10, X11);
                a.bcond_label(AC_NE, l_ba);
                a.ldr32(X9, X9, (int32_t)offsetof(Bytes, len));
                a.b_label(l_store);
                a.bind_label(l_ba);
                a.mov_i64(X11, T_BYTEARRAY);
                a.cmp_rr(X10, X11);
                a.bcond_label(AC_NE, l_str);
                a.ldr32(X9, X9, (int32_t)offsetof(ByteArray, size));
                a.b_label(l_store);
                a.bind_label(l_str);
                a.mov_i64(X11, T_STR);
                a.cmp_rr(X10, X11);
                bail_if(AC_NE, ins.snap_id);
                a.ldr16z(X10, X9, (int32_t)offsetof(GCObject, marked));
                a.mov_i64(X11, (uint64_t)GC_ASCII);
                a.tst_rr(X10, X11);
                bail_if(AC_EQ, ins.snap_id);
                a.ldr32(X9, X9, (int32_t)offsetof(Str, len));
                a.bind_label(l_store);
                store_gpr(i, X9);
                break;
            }
            case IR_VTUPLE:
                break;
            case IR_LOOP:
                emit_phi_moves(false);
                a.bind_label(loop_lbl);
                break;
            case IR_PHI:
                break;
            case IR_POLL: {
                a.ldr64(X9, 31, 88);
                a.sub_ri12(X9, X9, 1);
                a.str64(X9, 31, 88);
                int l_ok = a.new_label();
                a.cbz(X9, l_ok, true); // poll_cnt != 0 → 跳过轮询
                a.mov_i64(X9, 64);
                a.str64(X9, 31, 88);
                a.ldr8z(X9, X21, 0);
                a.cbz(X9, add_bail(ins.snap_id), true); // *breaker != 0 → 退出
                a.ldr64(X0, 31, 72);
                a.mov_i64(X9, (uint64_t)(uintptr_t)&pyl_jit_backedge_due);
                a.blr(X9);
                a.cbz(X0, l_ok, false);
                a.b_label(add_bail(ins.snap_id));
                a.bind_label(l_ok);
                break;
            }
            default:
                return false;
            }
        }

        auto emit_flush_snap = [&](uint32_t snap_id) {
            if (snap_id >= fn.snaps.size())
                return;
            const IRSnapshot &snap = fn.snaps[snap_id];
            for (const IRSnapEntry &e : snap.entries) {
                if (e.ref >= fn.insns.size())
                    continue;
                IRType t = fn.insns[e.ref].type;
                if (t == IRT_INT) {
                    load_gpr(X9, e.ref);
                    a.mov_i64(X10, 0x0000FFFFFFFFFFFFull);
                    a.and_rrr(X9, X9, X10);
                    a.mov_i64(X10, TAG_INT48);
                    a.orr_rrr(X9, X9, X10);
                    a.str64(X9, X20, (int32_t)e.bc_reg * 8);
                } else if (t == IRT_DBL) {
                    load_fpr(D0, e.ref);
                    canon_fpr(D0);
                    a.str_d(D0, X20, (int32_t)e.bc_reg * 8);
                } else if (t == IRT_VAL) {
                    load_gpr(X9, e.ref);
                    a.str64(X9, X20, (int32_t)e.bc_reg * 8);
                }
            }
            for (const IRSnapEntry &e : snap.entries) {
                if (e.ref >= fn.insns.size())
                    continue;
                IRType t = fn.insns[e.ref].type;
                if (t == IRT_VTUPLE && fn.insns[e.ref].aux < fn.vtuples.size()) {
                    const IRVTuple &vt = fn.vtuples[fn.insns[e.ref].aux];
                    for (size_t k = 0; k < vt.elems.size() && k < 8; k++) {
                        IRRef er = vt.elems[k];
                        IRType et = fn.insns[er].type;
                        if (et == IRT_INT) {
                            load_gpr(X9, er);
                            a.mov_i64(X10, 0x0000FFFFFFFFFFFFull);
                            a.and_rrr(X9, X9, X10);
                            a.mov_i64(X10, TAG_INT48);
                            a.orr_rrr(X9, X9, X10);
                        } else if (et == IRT_DBL) {
                            load_fpr(D0, er);
                            canon_fpr(D0);
                            a.fmov_xd(X9, D0);
                        } else {
                            load_gpr(X9, er);
                        }
                        a.str64(X9, 31, (int32_t)k * 8);
                    }
                    a.ldr64(X0, 31, 72); // VM*
                    a.mov_from_sp(X1);   // elems buffer at SP+0
                    a.mov_i64(X2, (uint64_t)vt.elems.size());
                    a.mov_i64(X9, (uint64_t)(uintptr_t)&pyl_jit_materialize_tuple);
                    a.blr(X9);
                    a.mov_i64(X10, V_UNDEF);
                    a.cmp_rr(X0, X10);
                    a.bcond_label(AC_EQ, l_oom_exit);
                    a.str64(X0, X20, (int32_t)e.bc_reg * 8);
                }
            }
        };

        if (fn.is_bridge) {
            emit_flush_snap(fn.bridge_exit_snap);
            a.ldr64(X9, 31, 64);
            a.mov_i64(X10, (uint64_t)-1);
            a.str32(X10, X9, (int32_t)offsetof(JitCtx, exit_id));
            a.mov_i64(X0, fn.exit_pc);
            a.b_label(epilogue);
        } else {
            emit_phi_moves(true);
            a.b_label(loop_lbl);
        }

        for (const BailStub &st : bails) {
            a.bind_label(st.lbl);
            emit_flush_snap(st.snap_id);
            a.ldr64(X9, 31, 64);
            a.mov_i64(X10, (uint64_t)(int64_t)st.exit_id);
            a.str32(X10, X9, (int32_t)offsetof(JitCtx, exit_id));
            uint32_t bpc = (st.snap_id < fn.snaps.size()) ? fn.snaps[st.snap_id].pc : fn.entry_pc;
            a.mov_i64(X0, bpc);
            a.b_label(epilogue);
        }

        a.bind_label(l_oom_exit);
        a.ldr64(X9, 31, 64);
        a.mov_i64(X10, (uint64_t)-1);
        a.str32(X10, X9, (int32_t)offsetof(JitCtx, exit_id));
        a.mov_i64(X0, 0xFFFFFFFEu);

        a.bind_label(epilogue);
        a.add_ri12(31, 31, (uint32_t)frame_bytes);
        a.ldr_d(D8, 31, 80);
        a.ldr_d(D9, 31, 88);
        a.ldr_d(D10, 31, 96);
        a.ldr_d(D11, 31, 104);
        a.ldp_off(X19, X20, 0);
        a.ldp_off(X21, X22, 16);
        a.ldp_off(X23, X24, 32);
        a.ldp_off(X25, X26, 48);
        a.ldp_off(X27, X28, 64);
        a.add_ri12(31, 31, 128);
        a.ldp_post(X29, X30, 2);
        a.ret();
        return a.resolve();
    }
};

} // namespace

bool jit_ir_emit_arm64(VM &vm, const IRFunc &fn, const RegAllocResult &ra, JitPublishFn publish, void *pub_ud,
                       JitCompiledOut *out) {
    (void)vm;
    if (!publish || !out)
        return false;
    Arm64Emitter em{{}, fn, ra, -1, {}, {}};
    if (!em.emit())
        return false;
    const size_t bytes = em.a.words.size() * sizeof(uint32_t);
    void *slab = nullptr;
    uint8_t *mem = publish(pub_ud, reinterpret_cast<const uint8_t *>(em.a.words.data()), bytes, &slab);
    if (!mem)
        return false;
    out->code = mem;
    out->code_size = bytes;
    out->slab = slab;
    out->uses_type_epoch = fn.uses_type_epoch;
    out->uses_builtins_epoch = fn.uses_builtins_epoch;
    out->uses_young_ic = fn.uses_young_ic;
    out->uses_old_ic = fn.uses_old_ic;
    out->guard_exits = std::move(em.guard_exits);
    return true;
}

} // namespace jit
} // namespace pyl

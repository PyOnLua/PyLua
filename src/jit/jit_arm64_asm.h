// jit_arm64_asm.h — AArch64 寄存器/条件码与 Arm64Asm 编码器
#pragma once
#include <cstdint>
#include <vector>

namespace pyl {
namespace jit_arm64 {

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

    void emit_add_disp(int rn, int32_t disp) {
        mov_i64(X17, (uint64_t)(int64_t)disp);
        if (rn == 31) {
            mov_from_sp(X16);
            add_rrr(X17, X16, X17);
        } else {
            add_rrr(X17, rn, X17);
        }
    }
    // 内存读写（无符号偏移，按元素宽度缩放；超界则经 X17 计算偏移）
    void ldr64(int rt, int rn, int32_t disp) {
        if (disp >= 0 && (disp % 8) == 0 && (disp / 8) < 4096) {
            emit32(0xF9400000u | (((uint32_t)(disp / 8) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
        } else {
            emit_add_disp(rn, disp);
            emit32(0xF9400000u | ((uint32_t)X17 << 5) | (uint32_t)(rt & 31));
        }
    }
    void str64(int rt, int rn, int32_t disp) {
        if (disp >= 0 && (disp % 8) == 0 && (disp / 8) < 4096) {
            emit32(0xF9000000u | (((uint32_t)(disp / 8) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
        } else {
            emit_add_disp(rn, disp);
            emit32(0xF9000000u | ((uint32_t)X17 << 5) | (uint32_t)(rt & 31));
        }
    }
    void ldr32(int rt, int rn, int32_t disp) {
        if (disp >= 0 && (disp % 4) == 0 && (disp / 4) < 4096) {
            emit32(0xB9400000u | (((uint32_t)(disp / 4) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
        } else {
            emit_add_disp(rn, disp);
            emit32(0xB9400000u | ((uint32_t)X17 << 5) | (uint32_t)(rt & 31));
        }
    }
    void str32(int rt, int rn, int32_t disp) {
        if (disp >= 0 && (disp % 4) == 0 && (disp / 4) < 4096) {
            emit32(0xB9000000u | (((uint32_t)(disp / 4) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
        } else {
            emit_add_disp(rn, disp);
            emit32(0xB9000000u | ((uint32_t)X17 << 5) | (uint32_t)(rt & 31));
        }
    }
    void ldr8z(int rt, int rn, int32_t disp) {
        if (disp >= 0 && disp < 4096) {
            emit32(0x39400000u | (((uint32_t)disp & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
        } else {
            emit_add_disp(rn, disp);
            emit32(0x39400000u | ((uint32_t)X17 << 5) | (uint32_t)(rt & 31));
        }
    }
    void ldr16z(int rt, int rn, int32_t disp) {
        if (disp >= 0 && (disp % 2) == 0 && (disp / 2) < 4096) {
            emit32(0x79400000u | (((uint32_t)(disp / 2) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) |
                   (uint32_t)(rt & 31));
        } else {
            emit_add_disp(rn, disp);
            emit32(0x79400000u | ((uint32_t)X17 << 5) | (uint32_t)(rt & 31));
        }
    }
    void str8(int rt, int rn, int32_t disp) {
        if (disp >= 0 && disp < 4096) {
            emit32(0x39000000u | (((uint32_t)disp & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(rt & 31));
        } else {
            emit_add_disp(rn, disp);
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
            emit_add_disp(rn, disp);
            emit32(0xFD400000u | ((uint32_t)X17 << 5) | (uint32_t)(dt & 31));
        }
    }
    void str_d(int dt, int rn, int32_t disp) {
        if (disp >= 0 && (disp % 8) == 0 && (disp / 8) < 4096) {
            emit32(0xFD000000u | (((uint32_t)(disp / 8) & 0xFFFu) << 10) | ((uint32_t)(rn & 31) << 5) | (uint32_t)(dt & 31));
        } else {
            emit_add_disp(rn, disp);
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


} // namespace jit_arm64
} // namespace pyl

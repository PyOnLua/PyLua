// jit_x64_asm.h — 共享 x86-64 寄存器/条件码与 X64 机器码汇编器（jit_x64 与 vm_jit 共用）
#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

namespace pyl {
namespace jit_x64 {

enum Reg : int { RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7, R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15 };
enum Xmm : int { XMM0 = 0, XMM1 = 1, XMM2 = 2, XMM3 = 3, XMM4 = 4, XMM5 = 5, XMM6 = 6, XMM7 = 7, XMM8 = 8, XMM9 = 9, XMM10 = 10, XMM11 = 11, XMM12 = 12, XMM13 = 13, XMM14 = 14, XMM15 = 15 };

#ifdef _WIN32
constexpr int ARG0_REG = RCX;
#else
constexpr int ARG0_REG = RDI;
#endif

// 条件码（与 x86 0x0F 8x / 0F 9x 一致）
enum Cond : int { CC_O = 0, CC_NO = 1, CC_B = 2, CC_AE = 3, CC_E = 4, CC_NE = 5, CC_BE = 6, CC_A = 7, CC_S = 8, CC_NS = 9, CC_P = 10, CC_NP = 11, CC_L = 12, CC_GE = 13, CC_LE = 14, CC_G = 15 };

constexpr uint64_t TAG_INT48 = 0x7FFD000000000000ull;
constexpr uint64_t TAG_SINGLE = 0x7FFE000000000000ull;
constexpr uint64_t V_NONE = TAG_SINGLE | 0;
constexpr uint64_t V_TRUE = TAG_SINGLE | 1;
constexpr uint64_t V_FALSE = TAG_SINGLE | 2;
constexpr uint64_t V_UNDEF = TAG_SINGLE | 4;

using jit::JitCtx;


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
    // op: 0x01 add, 0x29 sub, 0x21 and, 0x09 or, 0x31 xor, 0x39 cmp, 0x89 mov（r/m64, r64）
    void alu_rr(uint8_t op, int dst, int src) {
        rex(1, src >> 3, 0, dst >> 3);
        u8(op);
        modrm(3, src, dst);
    }
    void mov_rr(int dst, int src) { alu_rr(0x89, dst, src); }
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
    void lea_ri(int dst, int base, int32_t disp) {
        rex(1, dst >> 3, 0, base >> 3);
        u8(0x8D);
        emit_mem_disp(dst, base, disp);
    }
    void lea_rr(int dst, int base, int idx) {
        if ((base & 7) == 5 && (idx & 7) != 5) {
            int tmp = base;
            base = idx;
            idx = tmp;
        }
        int mod = ((base & 7) == 5) ? 1 : 0;
        rex(1, dst >> 3, idx >> 3, base >> 3);
        u8(0x8D);
        modrm(mod, dst, 4);
        u8((uint8_t)(((idx & 7) << 3) | (base & 7)));
        if (mod == 1)
            u8(0);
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
    void load8z(int dst, int base, int32_t disp) {
        rex(0, dst >> 3, 0, base >> 3);
        u8(0x0F);
        u8(0xB6);
        emit_mem_disp(dst, base, disp);
    }
    void store8(int base, int32_t disp, int src) {
        if ((src >> 3) || (base >> 3) || (src & 7) >= 4)
            u8(0x40 | ((src >> 3) << 2) | (base >> 3));
        u8(0x88);
        emit_mem_disp(src, base, disp);
    }
    void load16z(int dst, int base, int32_t disp) {
        rex(0, dst >> 3, 0, base >> 3);
        u8(0x0F);
        u8(0xB7);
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
    void load8z_idx(int dst, int base, int idx) {
        int mod = ((base & 7) == 5) ? 1 : 0;
        rex(0, dst >> 3, idx >> 3, base >> 3);
        u8(0x0F);
        u8(0xB6);
        modrm(mod, dst, 4);
        u8((uint8_t)((0 << 6) | ((idx & 7) << 3) | (base & 7)));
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
    // [rsp + disp]（SIB 0x24）
    void load64_rsp(int dst, int32_t disp) {
        rex(1, dst >> 3, 0, 0);
        u8(0x8B);
        modrm(2, dst, 4);
        u8(0x24);
        u32((uint32_t)disp);
    }
    void store64_rsp(int32_t disp, int src) {
        rex(1, src >> 3, 0, 0);
        u8(0x89);
        modrm(2, src, 4);
        u8(0x24);
        u32((uint32_t)disp);
    }
    void dec_m64_rsp(int32_t disp) {
        rex(1, 0, 0, 0);
        u8(0xFF);
        modrm(2, 1, 4);
        u8(0x24);
        u32((uint32_t)disp);
    }
    void and_ri32(int reg, int32_t imm) {
        rex(0, 0, 0, reg >> 3);
        u8(0x81);
        modrm(3, 4, reg);
        u32((uint32_t)imm);
    }
    void mov_m64_rsp_imm32(int32_t disp, int32_t imm) {
        rex(1, 0, 0, 0);
        u8(0xC7);
        modrm(2, 0, 4);
        u8(0x24);
        u32((uint32_t)disp);
        u32((uint32_t)imm);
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
    // 0x81/0x83 扩展组：0=add, 1=or, 4=and, 5=sub, 6=xor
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
    void mov_ri32_sext(int reg, int32_t imm) {
        rex(1, 0, 0, reg >> 3);
        u8(0xC7);
        modrm(3, 0, reg);
        u32((uint32_t)imm);
    }
    void imul_ri32(int dst, int src, int32_t imm) {
        rex(1, dst >> 3, 0, src >> 3);
        u8(0x69);
        modrm(3, dst, src);
        u32((uint32_t)imm);
    }
    void inc_r(int reg) {
        rex(1, 0, 0, reg >> 3);
        u8(0xFF);
        modrm(3, 0, reg);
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
    void test_rr(int a, int b) {
        rex(1, b >> 3, 0, a >> 3);
        u8(0x85);
        modrm(3, b, a);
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
    void shr_cl(int reg) {
        rex(1, 0, 0, reg >> 3);
        u8(0xD3);
        modrm(3, 5, reg);
    }
    void sar_cl(int reg) {
        rex(1, 0, 0, reg >> 3);
        u8(0xD3);
        modrm(3, 7, reg);
    }
    void imul_rr(int dst, int src) {
        rex(1, dst >> 3, 0, src >> 3);
        u8(0x0F);
        u8(0xAF);
        modrm(3, dst, src);
    }
    void setcc_al(int cc) {
        u8(0x0F);
        u8((uint8_t)(0x90 + cc));
        u8(0xC0);
    }
    void movzx_eax_al() {
        u8(0x0F);
        u8(0xB6);
        u8(0xC0);
    }
    void test_al_al() {
        u8(0x84);
        u8(0xC0);
    }
    void mov_al_imm(uint8_t imm) {
        u8(0xB0);
        u8(imm);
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
    void sub_rsp(int imm) {
        u8(0x48);
        u8(0x83);
        u8(0xEC);
        u8((uint8_t)imm);
    }
    void add_rsp(int imm) {
        u8(0x48);
        u8(0x83);
        u8(0xC4);
        u8((uint8_t)imm);
    }
    void dec_r(int reg) {
        rex(1, 0, 0, reg >> 3);
        u8(0xFF);
        modrm(3, 1, reg);
    }
    void call_rax() {
        u8(0xFF);
        u8(0xD0);
    }
    void ret() { u8(0xC3); }
    void sse_rr(uint8_t prefix, uint8_t op, int dst, int src) {
        if (prefix)
            u8(prefix);
        rex(0, dst >> 3, 0, src >> 3);
        u8(0x0F);
        u8(op);
        modrm(3, dst, src);
    }
    void movq_xmm_r64(int xmm, int r64) {
        u8(0x66);
        rex(1, xmm >> 3, 0, r64 >> 3);
        u8(0x0F);
        u8(0x6E);
        modrm(3, xmm, r64);
    }
    void movq_r64_xmm(int r64, int xmm) {
        u8(0x66);
        rex(1, xmm >> 3, 0, r64 >> 3);
        u8(0x0F);
        u8(0x7E);
        modrm(3, xmm, r64);
    }
    void movsd_xx(int dst, int src) { sse_rr(0xF2, 0x10, dst, src); }
    void addsd(int dst, int src) { sse_rr(0xF2, 0x58, dst, src); }
    void subsd(int dst, int src) { sse_rr(0xF2, 0x5C, dst, src); }
    void mulsd(int dst, int src) { sse_rr(0xF2, 0x59, dst, src); }
    void divsd(int dst, int src) { sse_rr(0xF2, 0x5E, dst, src); }
    void ucomisd(int a, int b) { sse_rr(0x66, 0x2E, a, b); }
    void xorpd(int dst, int src) { sse_rr(0x66, 0x57, dst, src); }
    void cvtsi2sd(int dst_xmm, int src_r64) {
        u8(0xF2);
        rex(1, dst_xmm >> 3, 0, src_r64 >> 3);
        u8(0x0F);
        u8(0x2A);
        modrm(3, dst_xmm, src_r64);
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

    int new_label() {
        labels.push_back(-1);
        return (int)labels.size() - 1;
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
        for (const RelPatch &r : rels) {
            int off = labels[(size_t)r.label];
            if (off < 0)
                return false;
            int32_t rel = (int32_t)off - (int32_t)(r.pos + 4);
            memcpy(&c[r.pos], &rel, 4);
        }
        return true;
    }
};


} // namespace jit_x64
} // namespace pyl

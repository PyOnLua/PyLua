// vm_jit.cpp — 轻量模板 JIT（单循环热区，x86-64 手写模板 + 常量修补）
//
// 设计口径：
//   - 只编译回边 JMP 触发、头指令可安全特化的单循环（[H, B]，B 为回边 JMP -> H）；
//     遇到不支持的指令即截断为前缀区域（执行到该指令前退回解释器，下一次回边重新进入）。
//   - 只覆盖纯寄存器 int48 快路径（LOADI/LOADK int/MOVE/ADDI/SUBI/MULI/ADD/SUB/MUL/BAND/BOR/BXOR/
//     SHL/SHR/比较/FCMP/JMPF/JMPT/JMP/FORLOOP_II/LOADNIL/LOADTRUE/FALSE）。任何非 int48 操作数、
//     48 位溢出、未知类型、__bool__ 慢路径等都在写回前 bail 回解释器，由解释器按原指令重执行。
//   - JIT 不分配、不调用用户代码、不抛异常；循环头每 64 次迭代调用一次只读判定
//     pyl_jit_backedge_due()（不跑 GC、不抛异常），到期/抢占/事件置位即退回解释器循环头。
//   - 精确 GC：所有值仍在 Frame 的 base[] 寄存器槽中，JIT 不产生额外堆对象。
//   - 监控/剖析/green 模式/APICHECK（默认）不进入 JIT；PYLUA_JIT=0/1 可覆盖开关。

#include "../jit/jit_ir.h"
#include "vm_internal.h"
#include <algorithm>
#include <atomic>
#include <bit>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <new>
#include <vector>

namespace pyl {
extern "C" int pyl_jit_backedge_due(VM *vm);
extern "C" void pyl_jit_write_barrier_chunk(VM *vm, GCObject *holder, uint32_t chunk, Value v) {
    gc_barrier_chunk(*vm, holder, chunk, v);
}
static Value jit_try_alloc_tuple(VM &vm, const Value *elems, uint32_t len) {
    if (len == 0 && vm.empty_tuple)
        return v_ptrv(vm.empty_tuple);
    if (!vm.gc.heap)
        return VAL_UNDEF;
    const size_t sz = sizeof(Tuple) + (size_t)len * sizeof(Value);
    GCObject *o = vm.gc.heap->try_allocate_nozero((mm::TypeTag)T_TUPLE, sz);
    if (!o) {
        // 年轻代 bump line 满属于正常状态而非 OOM：回落非移动老年代并提示 safepoint 触发 GC。
        o = vm.gc.heap->try_allocate_old((mm::TypeTag)T_TUPLE, sz);
        if (!o)
            return VAL_UNDEF;
        vm.gc.eval_breaker = 1;
    }
    Tuple *t = (Tuple *)o;
    t->len = len;
    t->hash_ok = 0;
    t->hash = 0;
    if (len) {
        memcpy(t->items, elems, len * sizeof(Value));
        if (gc_fill_barrier_needed(vm, (GCObject *)t))
            for (uint32_t i = 0; i < len; i++)
                gc_barrier(vm, (GCObject *)t, t->items[i]);
    }
    return v_ptrv(t);
}
extern "C" Value pyl_jit_materialize_tuple(VM *vm, const Value *elems, uint32_t len) {
    return jit_try_alloc_tuple(*vm, elems, len);
}
extern "C" Value pyl_jit_alloc_tuple_fast(VM *vm, const Value *elems, uint32_t len) {
    return jit_try_alloc_tuple(*vm, elems, len);
}

#if defined(__x86_64__) || defined(_M_X64)
namespace {

// ---- 寄存器编号（Windows x64 / System V 通用编码） ----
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

struct JitSlab {
    uint8_t *base = nullptr;
    size_t cap = 0;
    size_t used = 0;
    std::atomic<uint32_t> live{0};
};

struct GuardExit {
    uint32_t bail_pc = 0;
    uint32_t fail_count = 0;
    uint8_t *code = nullptr;
    size_t code_size = 0;
    JitSlab *slab = nullptr;
    bool dead = false;
};

struct ProtoJit {
    uint32_t entry_pc = 0;
    uint32_t end_pc = 0;      // 区域右端（exclusive）
    uint32_t backedge_pc = 0; // 完整循环的回边 JMP 下标；前缀模式为 0xFFFFFFFF
    bool full_loop = false;
    uint8_t *code = nullptr;
    size_t code_size = 0;
    JitSlab *slab = nullptr;
    uint32_t dep_type_epoch = 0;
    uint32_t dep_builtins_epoch = 0;
    uint32_t dep_young_epoch = 0;
    uint16_t dep_addr_epoch = 0;
    bool uses_type_epoch = false;
    bool uses_builtins_epoch = false;
    bool uses_young_ic = false;
    bool uses_old_ic = false;
    GuardExit *exits = nullptr;
    uint32_t num_exits = 0;
};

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

bool jit_enabled() {
    static const bool v = []() {
        const char *e = getenv("PYLUA_JIT");
#if defined(PYLUA_APICHECK) || defined(PYLUA_DEBUG)
        return (e && e[0] == '1');
#else
        return !(e && e[0] == '0');
#endif
    }();
    return v;
}
bool jit_debug() {
    static const bool v = []() {
        const char *e = getenv("PYLUA_JIT_DEBUG");
        return (e && e[0] == '1');
    }();
    return v;
}

static constexpr size_t kMaxJitExecBytes = 64u * 1024u * 1024u;
static std::atomic<size_t> g_jit_exec_bytes{0};

uint8_t *alloc_exec_rw(size_t sz) {
    size_t cur = g_jit_exec_bytes.load(std::memory_order_relaxed);
    while (true) {
        if (sz > kMaxJitExecBytes || cur > kMaxJitExecBytes - sz)
            return nullptr;
        if (g_jit_exec_bytes.compare_exchange_weak(cur, cur + sz, std::memory_order_relaxed))
            break;
    }
#ifdef _WIN32
    void *p = VirtualAlloc(nullptr, sz, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    void *p = mmap(nullptr, sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED)
        p = nullptr;
#endif
    if (!p) {
        g_jit_exec_bytes.fetch_sub(sz, std::memory_order_relaxed);
        return nullptr;
    }
    return (uint8_t *)p;
}
bool finalize_exec_rx(uint8_t *p, size_t sz) {
    if (!p)
        return false;
#ifdef _WIN32
    DWORD old = 0;
    if (!VirtualProtect(p, sz, PAGE_EXECUTE_READ, &old))
        return false;
    FlushInstructionCache(GetCurrentProcess(), p, sz);
    return true;
#else
    if (mprotect(p, sz, PROT_READ | PROT_EXEC) != 0)
        return false;
#if defined(__aarch64__) || defined(_M_ARM64)
    __builtin___clear_cache(reinterpret_cast<char *>(p), reinterpret_cast<char *>(p) + sz);
#endif
    return true;
#endif
}
void free_exec(uint8_t *p, size_t sz) {
    if (!p)
        return;
    g_jit_exec_bytes.fetch_sub(sz, std::memory_order_relaxed);
#ifdef _WIN32
    (void)sz;
    VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, sz);
#endif
}

bool set_exec_rw(uint8_t *p, size_t sz) {
    if (!p)
        return false;
#ifdef _WIN32
    DWORD old = 0;
    return VirtualProtect(p, sz, PAGE_READWRITE, &old) != 0;
#else
    return mprotect(p, sz, PROT_READ | PROT_WRITE) == 0;
#endif
}

void free_slab(JitSlab *s) {
    if (!s)
        return;
    if (s->base) {
        free_exec(s->base, s->cap);
        s->base = nullptr;
    }
    delete s;
}

void arena_release(JitSlab *s) {
    if (!s)
        return;
    if (s->live.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        free_slab(s);
    }
}

struct TlJitSlab {
    JitSlab *cur = nullptr;
    ~TlJitSlab() {
        if (cur) {
            arena_release(cur);
            cur = nullptr;
        }
    }
};

thread_local TlJitSlab tl_jit_slab;

static size_t os_page_size() {
    static size_t cached = []() -> size_t {
#ifdef _WIN32
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        return si.dwPageSize ? (size_t)si.dwPageSize : size_t(4096);
#else
        long sz = sysconf(_SC_PAGESIZE);
        return sz > 0 ? (size_t)sz : size_t(4096);
#endif
    }();
    return cached;
}

uint8_t *arena_publish(const uint8_t *src, size_t sz, JitSlab **out_slab) {
    if (sz == 0 || sz > kMaxJitExecBytes)
        return nullptr;
    const size_t pg = os_page_size();
    const size_t pg_mask = pg - 1;
    const size_t kSlabSize = (size_t(64 * 1024) + pg_mask) & ~pg_mask;
    size_t aligned = (sz + 15) & ~size_t(15);
    if (aligned > kSlabSize / 2) {
        size_t cap = (aligned + pg_mask) & ~pg_mask;
        uint8_t *mem = alloc_exec_rw(cap);
        if (!mem)
            return nullptr;
        memcpy(mem, src, sz);
        if (!finalize_exec_rx(mem, cap)) {
            free_exec(mem, cap);
            mem = nullptr;
            return nullptr;
        }
        JitSlab *s = new (std::nothrow) JitSlab();
        if (!s) {
            free_exec(mem, cap);
            mem = nullptr;
            return nullptr;
        }
        s->base = mem;
        s->cap = cap;
        s->used = aligned;
        s->live.store(1, std::memory_order_relaxed);
        *out_slab = s;
        return mem;
    }
    // 单线程 VM 亲和性约束：tl_jit_slab 仅由本线程编译与执行；若未来支持跨线程迁移执行 Proto，
    // 需在 s->live > 1 时分配新 slab 或仅对未用页切换 W^X，避免剥夺其他线程的 EXEC 权限。
    JitSlab *s = tl_jit_slab.cur;
    if (s && s->live.load(std::memory_order_acquire) == 1 && s->used > 0) {
        s->used = 0;
    }
    bool is_new_slab = false;
    if (s && s->live.load(std::memory_order_acquire) > 1) {
        size_t next_pg = (s->used + pg_mask) & ~pg_mask;
        if (next_pg + aligned <= s->cap) {
            s->used = next_pg;
        } else {
            arena_release(s);
            tl_jit_slab.cur = nullptr;
            s = nullptr;
        }
    }
    if (!s || s->used + aligned > s->cap) {
        if (s) {
            arena_release(s);
            tl_jit_slab.cur = nullptr;
            s = nullptr;
        }
        uint8_t *mem = alloc_exec_rw(kSlabSize);
        if (!mem)
            return nullptr;
        s = new (std::nothrow) JitSlab();
        if (!s) {
            free_exec(mem, kSlabSize);
            mem = nullptr;
            return nullptr;
        }
        s->base = mem;
        s->cap = kSlabSize;
        s->used = 0;
        s->live.store(1, std::memory_order_relaxed);
        tl_jit_slab.cur = s;
        is_new_slab = true;
    }
    size_t rx_off = 0, rx_len = s->cap;
    if (!is_new_slab) {
        rx_off = s->used & ~pg_mask;
        rx_len = ((s->used + aligned + pg_mask) & ~pg_mask) - rx_off;
        if (!set_exec_rw(s->base + rx_off, rx_len))
            return nullptr;
    }
    uint8_t *dst = s->base + s->used;
    memcpy(dst, src, sz);
    if (!finalize_exec_rx(s->base + rx_off, rx_len)) {
        (void)finalize_exec_rx(s->base + rx_off, rx_len);
        arena_release(s);
        tl_jit_slab.cur = nullptr;
        return nullptr;
    }
    s->used += aligned;
    s->live.fetch_add(1, std::memory_order_relaxed);
    *out_slab = s;
    return dst;
}

static uint8_t *jit_arena_publish_cb(void *, const uint8_t *src, size_t sz, void **out_slab) {
    JitSlab *s = nullptr;
    uint8_t *mem = arena_publish(src, sz, &s);
    *out_slab = s;
    return mem;
}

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

struct JitCompiler {
    X64 a;
    Proto *p = nullptr;
    Value *sample_base = nullptr;
    uint32_t H = 0, B = 0, end_pc = 0;
    bool full = false;
    int epilogue = -1;
    std::vector<int> pc_label;
    // 缓存寄存器模式（直线/前向分支数值循环：值常驻机器寄存器，bail/退出时统一写回 base[]）
    bool cached_mode = false;
    uint64_t cur_valid = 0;
    int cache_n = 0;
    int cache_regs[12] = {0};
    int cache_mregs[12] = {0};
    uint8_t cache_kind[12] = {0}; // 0=int64(GPR), 1=double(XMM)
    int cache_idx[256];
    struct BailStub {
        int label;
        uint32_t pc;
        uint64_t mask;
        int store_reg;    // >=0：先写一个单例值到 base[store_reg]
        uint64_t store_val;
    };
    std::vector<BailStub> bail_stubs;

    void emit_flush_mask(uint64_t mask) {
        if (!mask)
            return;
        bool has_int = false;
        for (int i = 0; i < cache_n; i++) {
            if (((mask >> i) & 1u) && cache_kind[i] == 0) {
                has_int = true;
                break;
            }
        }
        if (has_int) {
            a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
            a.mov_ri64(R9, TAG_INT48);
            for (int i = 0; i < cache_n; i++) {
                if (!((mask >> i) & 1u) || cache_kind[i] != 0)
                    continue;
                a.mov_rr(RAX, cache_mregs[i]);
                a.alu_rr(0x21, RAX, R10); // and mask48
                a.alu_rr(0x09, RAX, R9);  // or TAG_INT48
                a.store64(RSI, cache_regs[i] * 8, RAX);
            }
        }
        for (int i = 0; i < cache_n; i++) {
            if (!((mask >> i) & 1u) || cache_kind[i] != 1)
                continue;
            emit_canon_xmm(cache_mregs[i]);
            a.movsd_store(RSI, cache_regs[i] * 8, cache_mregs[i]);
        }
    }
    int add_bail_stub(uint32_t pc, uint64_t mask, int store_reg = -1, uint64_t store_val = 0) {
        int lbl = a.new_label();
        bail_stubs.push_back({lbl, pc, mask, store_reg, store_val});
        return lbl;
    }
    void emit_return_pc(uint32_t pc) {
        if (cached_mode) {
            a.jmp_label(add_bail_stub(pc, cur_valid));
            return;
        }
        a.mov_ri32(RAX, pc);
        a.jmp_label(epilogue);
    }
    void emit_return_pc_raw(uint32_t pc) {
        a.mov_ri32(RAX, pc);
        a.jmp_label(epilogue);
    }
    // if cc 成立：返回解释器 pc（不继续 JIT）
    void emit_return_if(int cc, uint32_t pc) {
        if (cached_mode) {
            a.jcc_label(cc, add_bail_stub(pc, cur_valid));
            return;
        }
        int skip = a.new_label();
        a.jcc_label(cc ^ 1, skip);
        emit_return_pc(pc);
        a.bind_label(skip);
    }
    void emit_jmp_pc(uint32_t target) {
        if (target >= H && target < end_pc) {
            a.jmp_label(pc_label[target - H]);
        } else {
            emit_return_pc(target);
        }
    }
    void emit_jcc_pc(int cc, uint32_t target) {
        if (target >= H && target < end_pc) {
            a.jcc_label(cc, pc_label[target - H]);
        } else {
            int skip = a.new_label();
            a.jcc_label(cc ^ 1, skip);
            emit_return_pc(target);
            a.bind_label(skip);
        }
    }
    // 载入 int48 寄存器到 reg（解码为 64 位有符号）；非 int 则退回 pc
    void emit_load_int(int reg, int idx, uint32_t bail_pc) {
        a.load64(reg, RSI, idx * 8);
        a.mov_rr(R10, reg);
        a.shr_ri8(R10, 48);
        a.cmp_ri32(R10, 0x7FFD);
        emit_return_if(CC_NE, bail_pc);
        a.shl_ri8(reg, 16);
        a.sar_ri8(reg, 16);
    }
    void emit_canon_xmm(int xmm) {
        a.ucomisd(xmm, xmm);
        int l_ok = a.new_label();
        a.jcc_label(CC_NP, l_ok);
        a.mov_ri64(R10, 0x7FF8000000000000ull);
        a.movq_xmm_r64(xmm, R10);
        a.bind_label(l_ok);
    }
    void emit_store_dbl(int idx, int xmm) {
        emit_canon_xmm(xmm);
        a.movsd_store(RSI, idx * 8, xmm);
    }
    // 载入数值寄存器：int48 -> gpr + 跳 l_int；double -> xmm + 跳 l_dbl；其余退回 bail_pc
    void emit_load_num(int gpr, int xmm, int idx, int l_int, int l_dbl, uint32_t bail_pc) {
        a.load64(gpr, RSI, idx * 8);
        a.mov_rr(R10, gpr);
        a.shr_ri8(R10, 48);
        a.cmp_ri32(R10, 0x7FFD);
        int l_not_int = a.new_label();
        a.jcc_label(CC_NE, l_not_int);
        a.shl_ri8(gpr, 16);
        a.sar_ri8(gpr, 16);
        a.jmp_label(l_int);
        a.bind_label(l_not_int);
        int l_ok_dbl = a.new_label();
        a.cmp_ri32(R10, 0x7FF9);
        a.jcc_label(CC_B, l_ok_dbl);
        a.cmp_ri32(R10, 0x8000);
        a.jcc_label(CC_AE, l_ok_dbl);
        emit_return_pc(bail_pc);
        a.bind_label(l_ok_dbl);
        a.movq_xmm_r64(xmm, gpr);
        a.jmp_label(l_dbl);
    }
    // reg 为 64 位有符号整数；越 48 位则退回 pc（(-2^47..2^47-1) ⇔ (v>>47)+1 ∈ {0,1}）
    void emit_fits48(int reg, uint32_t bail_pc) {
        a.mov_rr(R10, reg);
        a.sar_ri8(R10, 47);
        a.inc_r(R10);
        a.cmp_ri32(R10, 1);
        emit_return_if(CC_A, bail_pc);
    }
    // reg（48 位有符号）编码为 int48 并写入 base[idx]（RBP=mask48, R12=TAG_INT48）
    void emit_store_int(int idx, int reg) {
        a.alu_rr(0x21, reg, RBP); // and reg, 0xFFFFFFFFFFFF
        a.alu_rr(0x09, reg, R12); // or  reg, TAG_INT48
        a.store64(RSI, idx * 8, reg);
    }
    void emit_store_none(int idx) { a.store64(RSI, idx * 8, R13); }
    void emit_store_bool(int idx, bool val) {
        a.mov_rr(R10, R13);
        a.alu_ri32(1, R10, val ? 1 : 2);
        a.store64(RSI, idx * 8, R10);
    }
    // 比较结果（flags 已由 cmp 设置）→ 写 VAL_TRUE/VAL_FALSE 到 base[idx]
    void emit_store_cmp_bool(int idx, int cc) {
        a.setcc_al(cc);
        a.movzx_eax_al();
        a.mov_rr(R10, R13);
        a.alu_ri32(1, R10, 2);
        a.alu_rr(0x29, R10, RAX); // R10 = V_FALSE - cond
        a.store64(RSI, idx * 8, R10);
    }
    // 真值判定 → al=0/1；不支持类型/UNDEF 则退回 bail_pc
    void emit_truthy_al(int idx, uint32_t bail_pc) {
        a.load64(RAX, RSI, idx * 8);
        a.mov_rr(RDX, RAX);
        a.shr_ri8(RDX, 48);
        int l_int = a.new_label();
        int l_single = a.new_label();
        int l_dbl = a.new_label();
        int l_done = a.new_label();
        int l_high = a.new_label();
        a.cmp_ri32(RDX, 0x7FFD);
        a.jcc_label(CC_E, l_int);
        a.cmp_ri32(RDX, 0x7FFE);
        a.jcc_label(CC_E, l_single);
        a.cmp_ri32(RDX, 0x7FF9);
        a.jcc_label(CC_B, l_dbl); // tag < 0x7FF9：double（含 0..0x7FF8）
        a.jmp_label(l_high);
        // l_high: tag >= 0x7FF9：>=0x8000 为负 double，其余（HANDLE/PTR/MISC）不支持
        a.bind_label(l_high);
        a.cmp_ri32(RDX, 0x8000);
        a.jcc_label(CC_AE, l_dbl);
        emit_return_pc(bail_pc);
        a.bind_label(l_int);
        a.shl_ri8(RAX, 16);
        a.sar_ri8(RAX, 16);
        a.test_rr(RAX, RAX);
        a.setcc_al(CC_NE);
        a.jmp_label(l_done);
        a.bind_label(l_single);
        a.mov_ri64(RDX, V_UNDEF);
        a.alu_rr(0x39, RAX, RDX);
        emit_return_if(CC_E, bail_pc);
        int l_sfalse = a.new_label();
        a.mov_ri64(RDX, V_FALSE);
        a.alu_rr(0x39, RAX, RDX);
        a.jcc_label(CC_E, l_sfalse);
        a.mov_ri64(RDX, V_NONE);
        a.alu_rr(0x39, RAX, RDX);
        a.jcc_label(CC_E, l_sfalse);
        a.mov_al_imm(1);
        a.jmp_label(l_done);
        a.bind_label(l_sfalse);
        a.mov_al_imm(0);
        a.jmp_label(l_done);
        a.bind_label(l_dbl);
        a.shl_ri8(RAX, 1);
        a.test_rr(RAX, RAX);
        a.setcc_al(CC_NE);
        a.bind_label(l_done);
    }

    bool supported(uint32_t pc, uint32_t *stop) {
        Instruction inst = p->code[pc];
        Op op = (Op)i_op(inst);
        switch (op) {
        case OP_MOVE:
        case OP_LOADI:
        case OP_LOADTRUE:
        case OP_LOADNIL:
        case OP_ADDI:
        case OP_SUBI:
        case OP_MULI:
        case OP_IADDI:
        case OP_ISUBI:
        case OP_IMULI:
        case OP_ADD:
        case OP_SUB:
        case OP_MUL:
        case OP_DIV:
        case OP_IDIV:
        case OP_MOD:
        case OP_NEG:
        case OP_BNOT:
        case OP_NOT:
        case OP_BAND:
        case OP_BOR:
        case OP_BXOR:
        case OP_SHL:
        case OP_SHR:
        case OP_ISEQ:
        case OP_ISNE:
        case OP_ISLT:
        case OP_ISLE:
        case OP_ISGT:
        case OP_ISGE:
        case OP_FCMPLT:
        case OP_FCMPLE:
        case OP_FCMPGT:
        case OP_FCMPGE:
        case OP_FCMPEQ:
        case OP_FCMPNE:
        case OP_JMP:
        case OP_JMPF:
        case OP_JMPT:
            break;
        case OP_LOADK: {
            int64_t kv = 0;
            Value dv = 0;
            if (!k_int(p, i_bx(inst), &kv) && !k_dbl(p, i_bx(inst), &dv))
                return false;
            break;
        }
        case OP_ADDK:
        case OP_SUBK:
        case OP_MULK:
        case OP_DIVK:
        case OP_ISEQK:
        case OP_ISNEK:
        case OP_ISLTK:
        case OP_ISLEK:
        case OP_ISGTK:
        case OP_ISGEK: {
            uint32_t kx = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
            int64_t kv = 0;
            Value dv = 0;
            if (!k_int(p, kx, &kv) && !k_dbl(p, kx, &dv))
                return false;
            break;
        }
        case OP_BANDK:
        case OP_BORK:
        case OP_BXORK:
        case OP_SHLK:
        case OP_SHRK: {
            uint32_t kx = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
            int64_t kv = 0;
            if (!k_int(p, kx, &kv))
                return false;
            if (op == OP_SHLK || op == OP_SHRK) {
                if (kv < 0 || kv >= 48)
                    return false;
            }
            break;
        }
        case OP_IDIVK:
        case OP_MODK: {
            uint32_t kx = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
            int64_t kv = 0;
            if (!k_int(p, kx, &kv) || kv == 0)
                return false;
            break;
        }
        case OP_CONCAT: {
            if (!i_k(inst) || i_b(inst) > i_c(inst))
                return false;
            break;
        }
        case OP_FORLOOP_II:
        case OP_FORLOOP_LIST:
        case OP_FORLOOP_TUPLE:
        case OP_FORITER_LIST:
        case OP_FORITER_TUPLE:
        case OP_FORITER_BYTES:
        case OP_FORITER_STR:
            if (pc + 2 > B + 1)
                return false;
            break;
        case OP_GETTABLE:
        case OP_SETTABLE:
        case OP_LEN:
            break;
        case OP_GETFIELD:
        case OP_SETFIELD: {
            if (pc > H && (Op)i_op(p->code[pc - 1]) == OP_EXTEND)
                return false;
            if (!p->ic_map || !p->ics || p->ic_map[pc] == 0xFFFFu)
                return false;
            break;
        }
        case OP_GETGLOBAL: {
            if (!p->ic_map || !p->ics || p->ic_map[pc] == 0xFFFFu)
                return false;
            uint32_t bx = i_bx(inst);
            if (bx >= p->nk || !v_is_ptr(p->k[bx]))
                return false;
            break;
        }
        default:
            return false;
        }
        // 控制流约束：允许 [H, B] 内前向/回边（含嵌套循环与 continue）及退出分支，不允许跳到 H 之前
        if (op == OP_JMP || op == OP_JMPF || op == OP_JMPT) {
            int64_t tgt;
            if (op == OP_JMP)
                tgt = (int64_t)pc + 1 + i_sj(inst);
            else
                tgt = (int64_t)pc + 1 + i_sbx(inst);
            if (tgt < 0 || tgt >= (int64_t)p->ncode)
                return false;
            if (tgt < (int64_t)H)
                return false;
        } else if (op == OP_FCMPLT || op == OP_FCMPLE || op == OP_FCMPGT || op == OP_FCMPGE || op == OP_FCMPEQ ||
                   op == OP_FCMPNE) {
            if (pc + 1 > B)
                return false;
        }
        (void)stop;
        return true;
    }

    void emit_poll(uint32_t bail_pc) {
        // 每 64 次迭代查一次 eval_breaker 与只读判定
        a.dec_r(R15);
        int l_ok = a.new_label();
        a.jcc_label(CC_NE, l_ok);
        a.mov_ri32(R15, 64);
        a.cmp_m8_imm(R14, 0, 0);
        emit_return_if(CC_NE, bail_pc);
        a.mov_ri64(RAX, (uint64_t)(uintptr_t)&pyl_jit_backedge_due);
#ifndef _WIN32
        a.store64_rsp(32, RSI);
        a.store64_rsp(48, RDI);
#endif
        a.mov_rr(ARG0_REG, RBX);
        a.call_rax();
#ifndef _WIN32
        a.load64_rsp(RDI, 48);
        a.load64_rsp(RSI, 32);
#endif
        a.test_rr(RAX, RAX);
        emit_return_if(CC_NE, bail_pc);
        a.bind_label(l_ok);
    }

    void emit_dbl_cmp_bool(int dst, Op op, int xmmA, int xmmB) {
        if (op == OP_ISNE || op == OP_ISNEK) {
            a.mov_al_imm(1);
            a.ucomisd(xmmA, xmmB);
            int l_done = a.new_label();
            a.jcc_label(CC_P, l_done);
            a.setcc_al(CC_NE);
            a.bind_label(l_done);
        } else {
            a.mov_ri32(RAX, 0);
            a.ucomisd(xmmA, xmmB);
            int l_done = a.new_label();
            a.jcc_label(CC_P, l_done);
            int ucc = (op == OP_ISEQ || op == OP_ISEQK) ? CC_E
                      : (op == OP_ISLT || op == OP_ISLTK) ? CC_B
                      : (op == OP_ISLE || op == OP_ISLEK) ? CC_BE
                      : (op == OP_ISGT || op == OP_ISGTK) ? CC_A
                                                          : CC_AE;
            a.setcc_al(ucc);
            a.bind_label(l_done);
        }
        a.movzx_eax_al();
        a.mov_rr(R10, R13);
        a.alu_ri32(1, R10, 2);
        a.alu_rr(0x29, R10, RAX);
        a.store64(RSI, dst * 8, R10);
    }

    void emit_div_op(uint32_t pc, uint32_t dst, uint32_t b, uint32_t c, bool kconst, bool k_is_dbl, uint64_t kval) {
        int l_b_int = a.new_label(), l_b_dbl = a.new_label(), l_c_load = a.new_label();
        emit_load_num(RAX, XMM0, (int)b, l_b_int, l_b_dbl, pc);
        a.bind_label(l_b_int);
        a.cvtsi2sd(XMM0, RAX);
        a.bind_label(l_b_dbl);
        a.bind_label(l_c_load);
        if (kconst) {
            if (k_is_dbl) {
                a.mov_ri64_opt(RAX, kval);
                a.movq_xmm_r64(XMM1, RAX);
            } else {
                a.mov_ri64_opt(RAX, kval);
                a.cvtsi2sd(XMM1, RAX);
            }
        } else {
            int l_c_int = a.new_label(), l_c_dbl = a.new_label();
            emit_load_num(RCX, XMM1, (int)c, l_c_int, l_c_dbl, pc);
            a.bind_label(l_c_int);
            a.cvtsi2sd(XMM1, RCX);
            a.bind_label(l_c_dbl);
        }
        a.xorpd(XMM2, XMM2);
        a.ucomisd(XMM1, XMM2);
        int l_nz = a.new_label();
        a.jcc_label(CC_P, l_nz);
        emit_return_if(CC_E, pc);
        a.bind_label(l_nz);
        a.divsd(XMM0, XMM1);
        emit_store_dbl((int)dst, XMM0);
    }

    void emit_num_binop(Op op, uint32_t pc, uint32_t dst, uint32_t b, uint32_t c, bool kconst, bool k_is_dbl, uint64_t kval) {
        auto emit_int_core = [&]() {
            switch (op) {
            case OP_ADD:
            case OP_ADDK:
                a.alu_rr(0x01, RAX, RCX);
                emit_fits48(RAX, pc);
                emit_store_int((int)dst, RAX);
                break;
            case OP_SUB:
            case OP_SUBK:
                a.alu_rr(0x29, RAX, RCX);
                emit_fits48(RAX, pc);
                emit_store_int((int)dst, RAX);
                break;
            case OP_MUL:
            case OP_MULK:
                a.imul_rr(RAX, RCX);
                emit_return_if(CC_O, pc);
                emit_fits48(RAX, pc);
                emit_store_int((int)dst, RAX);
                break;
            case OP_ISEQ:
            case OP_ISEQK:
                a.alu_rr(0x39, RAX, RCX);
                emit_store_cmp_bool((int)dst, CC_E);
                break;
            case OP_ISNE:
            case OP_ISNEK:
                a.alu_rr(0x39, RAX, RCX);
                emit_store_cmp_bool((int)dst, CC_NE);
                break;
            case OP_ISLT:
            case OP_ISLTK:
                a.alu_rr(0x39, RAX, RCX);
                emit_store_cmp_bool((int)dst, CC_L);
                break;
            case OP_ISLE:
            case OP_ISLEK:
                a.alu_rr(0x39, RAX, RCX);
                emit_store_cmp_bool((int)dst, CC_LE);
                break;
            case OP_ISGT:
            case OP_ISGTK:
                a.alu_rr(0x39, RAX, RCX);
                emit_store_cmp_bool((int)dst, CC_G);
                break;
            case OP_ISGE:
            case OP_ISGEK:
                a.alu_rr(0x39, RAX, RCX);
                emit_store_cmp_bool((int)dst, CC_GE);
                break;
            default:
                break;
            }
        };
        auto emit_dbl_core = [&]() {
            if (op == OP_ADD || op == OP_ADDK) {
                a.addsd(XMM0, XMM1);
                emit_store_dbl((int)dst, XMM0);
            } else if (op == OP_SUB || op == OP_SUBK) {
                a.subsd(XMM0, XMM1);
                emit_store_dbl((int)dst, XMM0);
            } else if (op == OP_MUL || op == OP_MULK) {
                a.mulsd(XMM0, XMM1);
                emit_store_dbl((int)dst, XMM0);
            } else {
                emit_dbl_cmp_bool((int)dst, op, XMM0, XMM1);
            }
        };
        if (kconst && k_is_dbl) {
            int l_b_int = a.new_label(), l_b_dbl = a.new_label();
            emit_load_num(RAX, XMM0, (int)b, l_b_int, l_b_dbl, pc);
            a.bind_label(l_b_int);
            a.cvtsi2sd(XMM0, RAX);
            a.bind_label(l_b_dbl);
            a.mov_ri64_opt(RAX, kval);
            a.movq_xmm_r64(XMM1, RAX);
            emit_dbl_core();
            return;
        }
        int l_b_int = a.new_label(), l_b_dbl = a.new_label();
        int l_ii = a.new_label(), l_id = a.new_label(), l_di = a.new_label(), l_dd = a.new_label(), l_done = a.new_label();
        emit_load_num(RAX, XMM0, (int)b, l_b_int, l_b_dbl, pc);
        a.bind_label(l_b_int);
        if (kconst) {
            a.mov_ri64_opt(RCX, kval);
            emit_int_core();
            a.jmp_label(l_done);
        } else {
            emit_load_num(RCX, XMM1, (int)c, l_ii, l_id, pc);
            a.bind_label(l_ii);
            emit_int_core();
            a.jmp_label(l_done);
            a.bind_label(l_id);
            a.cvtsi2sd(XMM0, RAX);
            a.jmp_label(l_dd);
        }
        a.bind_label(l_b_dbl);
        if (kconst) {
            a.mov_ri64_opt(RCX, kval);
            a.cvtsi2sd(XMM1, RCX);
            a.jmp_label(l_dd);
        } else {
            emit_load_num(RCX, XMM1, (int)c, l_di, l_dd, pc);
            a.bind_label(l_di);
            a.cvtsi2sd(XMM1, RCX);
        }
        a.bind_label(l_dd);
        emit_dbl_core();
        a.bind_label(l_done);
    }

    void emit_binop(Op op, uint32_t pc, uint32_t dst, uint32_t b, uint32_t c, bool kconst, int64_t cval) {
        emit_load_int(RAX, (int)b, pc);
        if (kconst) {
            if (cval >= INT32_MIN && cval <= INT32_MAX)
                a.mov_ri32_sext(RCX, (int32_t)cval);
            else
                a.mov_ri64(RCX, (uint64_t)cval);
        } else {
            emit_load_int(RCX, (int)c, pc);
        }
        switch (op) {
        case OP_ADD:
        case OP_ADDK:
            a.alu_rr(0x01, RAX, RCX);
            emit_fits48(RAX, pc);
            emit_store_int((int)dst, RAX);
            break;
        case OP_SUB:
        case OP_SUBK:
            a.alu_rr(0x29, RAX, RCX);
            emit_fits48(RAX, pc);
            emit_store_int((int)dst, RAX);
            break;
        case OP_MUL:
        case OP_MULK:
            a.imul_rr(RAX, RCX);
            emit_return_if(CC_O, pc);
            emit_fits48(RAX, pc);
            emit_store_int((int)dst, RAX);
            break;
        case OP_IDIV:
        case OP_MOD: {
            a.test_rr(RCX, RCX);
            emit_return_if(CC_E, pc);
            a.cqo();
            a.idiv_r(RCX);
            int l_skip = a.new_label();
            a.test_rr(RDX, RDX);
            a.jcc_label(CC_E, l_skip);
            a.mov_rr(R10, RDX);
            a.alu_rr(0x31, R10, RCX);
            a.jcc_label(CC_NS, l_skip);
            if (op == OP_IDIV)
                a.dec_r(RAX);
            else
                a.alu_rr(0x01, RDX, RCX);
            a.bind_label(l_skip);
            if (op == OP_IDIV) {
                emit_fits48(RAX, pc);
                emit_store_int((int)dst, RAX);
            } else {
                emit_store_int((int)dst, RDX);
            }
            break;
        }
        case OP_IDIVK:
        case OP_MODK: {
            if (cval > 0 && (cval & (cval - 1)) == 0) {
                if (op == OP_IDIVK) {
                    int shift = std::countr_zero((uint64_t)cval);
                    if (shift > 0)
                        a.sar_ri8(RAX, (uint8_t)shift);
                    emit_store_int((int)dst, RAX);
                } else {
                    int64_t mask = cval - 1;
                    if (mask <= INT32_MAX)
                        a.alu_ri32(4, RAX, (int32_t)mask);
                    else {
                        a.mov_ri64_opt(RCX, (uint64_t)mask);
                        a.alu_rr(0x21, RAX, RCX);
                    }
                    emit_store_int((int)dst, RAX);
                }
                break;
            }
            a.cqo();
            a.idiv_r(RCX);
            int l_skip = a.new_label();
            a.test_rr(RDX, RDX);
            if (cval > 0)
                a.jcc_label(CC_NS, l_skip);
            else
                a.jcc_label(CC_LE, l_skip);
            if (op == OP_IDIVK)
                a.dec_r(RAX);
            else
                a.alu_rr(0x01, RDX, RCX);
            a.bind_label(l_skip);
            if (op == OP_IDIVK) {
                emit_fits48(RAX, pc);
                emit_store_int((int)dst, RAX);
            } else {
                emit_store_int((int)dst, RDX);
            }
            break;
        }
        case OP_BAND:
        case OP_BANDK:
            a.alu_rr(0x21, RAX, RCX);
            emit_store_int((int)dst, RAX);
            break;
        case OP_BOR:
        case OP_BORK:
            a.alu_rr(0x09, RAX, RCX);
            emit_store_int((int)dst, RAX);
            break;
        case OP_BXOR:
        case OP_BXORK:
            a.alu_rr(0x31, RAX, RCX);
            emit_store_int((int)dst, RAX);
            break;
        case OP_SHL:
        case OP_SHLK:
            a.cmp_ri32(RAX, 0);
            emit_return_if(CC_L, pc);
            a.cmp_ri32(RCX, 0);
            emit_return_if(CC_L, pc);
            a.cmp_ri32(RCX, 48);
            emit_return_if(CC_GE, pc);
            a.mov_rr(RDX, RAX);
            a.shl_cl(RAX);
            emit_fits48(RAX, pc);
            a.mov_rr(R10, RAX);
            a.shr_cl(R10);
            a.alu_rr(0x39, R10, RDX);
            emit_return_if(CC_NE, pc);
            emit_store_int((int)dst, RAX);
            break;
        case OP_SHR:
        case OP_SHRK:
            a.cmp_ri32(RCX, 0);
            emit_return_if(CC_L, pc);
            a.cmp_ri32(RCX, 48);
            emit_return_if(CC_GE, pc);
            a.sar_cl(RAX);
            emit_store_int((int)dst, RAX);
            break;
        case OP_ISEQ:
        case OP_ISEQK:
            a.alu_rr(0x39, RAX, RCX);
            emit_store_cmp_bool((int)dst, CC_E);
            break;
        case OP_ISNE:
        case OP_ISNEK:
            a.alu_rr(0x39, RAX, RCX);
            emit_store_cmp_bool((int)dst, CC_NE);
            break;
        case OP_ISLT:
        case OP_ISLTK:
            a.alu_rr(0x39, RAX, RCX);
            emit_store_cmp_bool((int)dst, CC_L);
            break;
        case OP_ISLE:
        case OP_ISLEK:
            a.alu_rr(0x39, RAX, RCX);
            emit_store_cmp_bool((int)dst, CC_LE);
            break;
        case OP_ISGT:
        case OP_ISGTK:
            a.alu_rr(0x39, RAX, RCX);
            emit_store_cmp_bool((int)dst, CC_G);
            break;
        case OP_ISGE:
        case OP_ISGEK:
            a.alu_rr(0x39, RAX, RCX);
            emit_store_cmp_bool((int)dst, CC_GE);
            break;
        default:
            break;
        }
    }

    void emit_getglobal(uint32_t pc, int A, uint32_t bx, int vm_disp, int env_disp, bool cached_target) {
        static_assert(sizeof(Entry) == 16, "Entry size must be 16");
        uint16_t slot_idx = p->ic_map[pc];
        a.load64_rsp(R9, env_disp);
        a.test_rr(R9, R9);
        emit_return_if(CC_E, pc);
        a.mov_ri64(RDX, (uint64_t)(uintptr_t)&p->ics[slot_idx]);
        if (vm_disp >= 0)
            a.load64_rsp(RCX, vm_disp);
        else
            a.mov_rr(RCX, RBX);
        // ic_slot_live(*vm, *ic)
        a.load16z(RAX, RDX, (int32_t)offsetof(ICSlot, addr));
        a.load8z(R10, RDX, (int32_t)offsetof(ICSlot, valid));
        a.shl_ri8(R10, 16);
        a.alu_rr(0x09, RAX, R10);
        int l_ic_ok = a.new_label();
        a.load32(R10, RCX, (int32_t)offsetof(VM, ic_check_old));
        a.alu_rr(0x39, RAX, R10);
        a.jcc_label(CC_E, l_ic_ok);
        a.load32(R10, RCX, (int32_t)offsetof(VM, ic_check_young));
        a.alu_rr(0x39, RAX, R10);
        emit_return_if(CC_NE, pc);
        a.bind_label(l_ic_ok);
        // key1 == (env | IC_PTR_BIT), key2 == name, ver1 == env->gen
        a.mov_ri64(R10, (uint64_t)((uintptr_t)1 << 63));
        a.mov_rr(RAX, R9);
        a.alu_rr(0x09, RAX, R10);
        a.load64(R10, RDX, (int32_t)offsetof(ICSlot, key1));
        a.alu_rr(0x39, RAX, R10);
        emit_return_if(CC_NE, pc);
        a.mov_ri64(R10, (uint64_t)(uintptr_t)(p->k + bx));
        a.load64(R10, R10, 0);
        a.shl_ri8(R10, 16);
        a.shr_ri8(R10, 16);
        a.load64(RAX, RDX, (int32_t)offsetof(ICSlot, key2));
        a.alu_rr(0x39, RAX, R10);
        emit_return_if(CC_NE, pc);
        a.load64(RAX, R9, (int32_t)offsetof(Dict, gen));
        a.load64(R10, RDX, (int32_t)offsetof(ICSlot, ver1));
        a.alu_rr(0x39, RAX, R10);
        emit_return_if(CC_NE, pc);
        // kind 5 (globals entry) vs kind 3 (builtins cached value)
        a.load8z(RAX, RDX, (int32_t)offsetof(ICSlot, kind));
        int l_chk3 = a.new_label(), l_got = a.new_label();
        a.cmp_ri32(RAX, 5);
        a.jcc_label(CC_NE, l_chk3);
        a.load32(RAX, RDX, (int32_t)offsetof(ICSlot, aux)); // ei
        a.load32(R10, R9, (int32_t)offsetof(Dict, esize));
        a.alu_rr(0x39, RAX, R10);
        emit_return_if(CC_AE, pc);
        a.load64(R9, R9, (int32_t)offsetof(Dict, entries));
        a.test_rr(R9, R9);
        emit_return_if(CC_E, pc);
        a.shl_ri8(RAX, 4);
        a.lea_rr(R9, R9, RAX);
        a.load64(RAX, R9, (int32_t)offsetof(Entry, k));
        a.mov_ri64(R10, (uint64_t)(uintptr_t)(p->k + bx));
        a.load64(R10, R10, 0);
        a.alu_rr(0x39, RAX, R10);
        emit_return_if(CC_NE, pc);
        a.load64(RAX, R9, (int32_t)offsetof(Entry, v));
        a.jmp_label(l_got);
        a.bind_label(l_chk3);
        a.cmp_ri32(RAX, 3);
        emit_return_if(CC_NE, pc);
        a.load64(RCX, RCX, (int32_t)offsetof(VM, builtins));
        a.test_rr(RCX, RCX);
        emit_return_if(CC_E, pc);
        a.load32(RAX, RCX, (int32_t)offsetof(Dict, version));
        a.load32(R10, RDX, (int32_t)offsetof(ICSlot, ver2));
        a.alu_rr(0x39, RAX, R10);
        emit_return_if(CC_NE, pc);
        a.load64(RAX, RDX, (int32_t)offsetof(ICSlot, val));
        a.bind_label(l_got);
        if (cached_target) {
            int mA = cmreg(A);
            if (mA >= 0) {
                a.mov_rr(R10, RAX);
                a.shr_ri8(R10, 48);
                if (c_is_dbl(A)) {
                    int l_dbl_ok = a.new_label();
                    a.cmp_ri32(R10, 0x7FF9);
                    a.jcc_label(CC_B, l_dbl_ok);
                    a.cmp_ri32(R10, 0x8000);
                    a.jcc_label(CC_AE, l_dbl_ok);
                    emit_return_pc(pc);
                    a.bind_label(l_dbl_ok);
                    a.movq_xmm_r64(mA, RAX);
                } else {
                    a.cmp_ri32(R10, 0x7FFD);
                    emit_return_if(CC_NE, pc);
                    a.shl_ri8(RAX, 16);
                    a.sar_ri8(RAX, 16);
                    a.mov_rr(mA, RAX);
                }
                return;
            }
        }
        a.store64(RSI, A * 8, RAX);
    }

    void emit_inst(uint32_t pc) {
        Instruction inst = p->code[pc];
        Op op = (Op)i_op(inst);
        uint32_t A = i_a(inst), Bv = i_b(inst), C = i_c(inst);
        switch (op) {
        case OP_LOADI:
            a.mov_ri64_opt(RAX, (uint64_t)v_int48((int64_t)i_sbx(inst)));
            a.store64(RSI, (int32_t)(A * 8), RAX);
            break;
        case OP_LOADK:
            a.mov_ri64_opt(RAX, (uint64_t)p->k[i_bx(inst)]);
            a.store64(RSI, (int32_t)(A * 8), RAX);
            break;
        case OP_LOADTRUE:
            emit_store_bool((int)A, i_k(inst) == 0); // k=0 True / k=1 False
            break;
        case OP_LOADNIL: {
            uint32_t cnt = Bv ? Bv : 1;
            for (uint32_t i = 0; i < cnt; i++)
                emit_store_none((int)(A + i));
            break;
        }
        case OP_MOVE: {
            a.load64(RAX, RSI, (int32_t)(Bv * 8));
            if (!i_k(inst)) {
                a.mov_ri64(R10, V_UNDEF);
                a.alu_rr(0x39, RAX, R10);
                emit_return_if(CC_E, pc);
            }
            a.store64(RSI, (int32_t)(A * 8), RAX);
            break;
        }
        case OP_ADDI:
        case OP_SUBI:
        case OP_MULI:
        case OP_IADDI:
        case OP_ISUBI:
        case OP_IMULI: {
            emit_load_int(RAX, (int)A, pc);
            int32_t imm = (int32_t)i_sbx(inst);
            if (op == OP_ADDI || op == OP_IADDI)
                a.alu_ri32(0, RAX, imm);
            else if (op == OP_SUBI || op == OP_ISUBI)
                a.alu_ri32(5, RAX, imm);
            else {
                a.imul_ri32(RAX, RAX, imm);
                emit_return_if(CC_O, pc);
            }
            emit_fits48(RAX, pc);
            emit_store_int((int)A, RAX);
            break;
        }
        case OP_ADD:
        case OP_SUB:
        case OP_MUL:
        case OP_ISEQ:
        case OP_ISNE:
        case OP_ISLT:
        case OP_ISLE:
        case OP_ISGT:
        case OP_ISGE:
            emit_num_binop(op, pc, A, Bv, C, false, false, 0);
            break;
        case OP_DIV:
            emit_div_op(pc, A, Bv, C, false, false, 0);
            break;
        case OP_IDIV:
        case OP_MOD:
        case OP_BAND:
        case OP_BOR:
        case OP_BXOR:
        case OP_SHL:
        case OP_SHR:
            emit_binop(op, pc, A, Bv, C, false, 0);
            break;
        case OP_NEG: {
            int l_int = a.new_label(), l_dbl = a.new_label(), l_done = a.new_label();
            emit_load_num(RAX, XMM0, (int)Bv, l_int, l_dbl, pc);
            a.bind_label(l_int);
            if (!i_k(inst)) {
                a.neg_r(RAX);
                emit_fits48(RAX, pc);
            }
            emit_store_int((int)A, RAX);
            a.jmp_label(l_done);
            a.bind_label(l_dbl);
            if (!i_k(inst)) {
                a.movq_r64_xmm(RAX, XMM0);
                a.mov_ri64(RCX, 0x8000000000000000ull);
                a.alu_rr(0x31, RAX, RCX);
                a.movq_xmm_r64(XMM0, RAX);
            }
            emit_store_dbl((int)A, XMM0);
            a.bind_label(l_done);
            break;
        }
        case OP_BNOT: {
            emit_load_int(RAX, (int)Bv, pc);
            a.not_r(RAX);
            emit_store_int((int)A, RAX);
            break;
        }
        case OP_NOT: {
            emit_truthy_al((int)Bv, pc);
            a.test_al_al();
            emit_store_cmp_bool((int)A, CC_E);
            break;
        }
        case OP_CONCAT: {
            if (!i_k(inst) || Bv > C) {
                emit_return_pc(pc);
                break;
            }
            emit_load_int(RAX, (int)Bv, pc);
            for (uint32_t r = Bv + 1; r <= C; r++) {
                emit_load_int(RCX, (int)r, pc);
                a.alu_rr(0x01, RAX, RCX);
            }
            emit_fits48(RAX, pc);
            emit_store_int((int)A, RAX);
            break;
        }
        case OP_ADDK:
        case OP_SUBK:
        case OP_MULK:
        case OP_DIVK:
        case OP_ISEQK:
        case OP_ISNEK:
        case OP_ISLTK:
        case OP_ISLEK:
        case OP_ISGTK:
        case OP_ISGEK: {
            uint32_t kx = C | ((uint32_t)i_k(inst) << 8);
            int64_t kv = 0;
            Value dv = 0;
            if (op == OP_DIVK) {
                if (k_int(p, kx, &kv))
                    emit_div_op(pc, A, Bv, 0, true, false, (uint64_t)kv);
                else if (k_dbl(p, kx, &dv))
                    emit_div_op(pc, A, Bv, 0, true, true, (uint64_t)dv);
            } else {
                if (k_int(p, kx, &kv))
                    emit_num_binop(op, pc, A, Bv, 0, true, false, (uint64_t)kv);
                else if (k_dbl(p, kx, &dv))
                    emit_num_binop(op, pc, A, Bv, 0, true, true, (uint64_t)dv);
            }
            break;
        }
        case OP_IDIVK:
        case OP_MODK:
        case OP_BANDK:
        case OP_BORK:
        case OP_BXORK:
        case OP_SHLK:
        case OP_SHRK: {
            uint32_t kx = C | ((uint32_t)i_k(inst) << 8);
            int64_t kv = 0;
            (void)k_int(p, kx, &kv);
            emit_binop(op, pc, A, Bv, 0, true, kv);
            break;
        }
        case OP_FCMPLT:
        case OP_FCMPLE:
        case OP_FCMPGT:
        case OP_FCMPGE:
        case OP_FCMPEQ:
        case OP_FCMPNE: {
            int l_a_int = a.new_label(), l_a_dbl = a.new_label();
            int l_ii = a.new_label(), l_id = a.new_label(), l_di = a.new_label(), l_dd = a.new_label(), l_false = a.new_label();
            emit_load_num(RAX, XMM0, (int)A, l_a_int, l_a_dbl, pc);
            a.bind_label(l_a_int);
            emit_load_num(RCX, XMM1, (int)Bv, l_ii, l_id, pc);
            a.bind_label(l_ii);
            a.alu_rr(0x39, RAX, RCX);
            int cc = (op == OP_FCMPLT) ? CC_L
                     : (op == OP_FCMPLE) ? CC_LE
                     : (op == OP_FCMPGT) ? CC_G
                     : (op == OP_FCMPGE) ? CC_GE
                     : (op == OP_FCMPEQ) ? CC_E
                                          : CC_NE;
            emit_jcc_pc(cc, pc + 2);
            a.jmp_label(l_false);
            a.bind_label(l_id);
            a.cvtsi2sd(XMM0, RAX);
            a.jmp_label(l_dd);
            a.bind_label(l_a_dbl);
            emit_load_num(RCX, XMM1, (int)Bv, l_di, l_dd, pc);
            a.bind_label(l_di);
            a.cvtsi2sd(XMM1, RCX);
            a.bind_label(l_dd);
            a.ucomisd(XMM0, XMM1);
            if (op == OP_FCMPNE) {
                emit_jcc_pc(CC_P, pc + 2);
                emit_jcc_pc(CC_NE, pc + 2);
            } else {
                a.jcc_label(CC_P, l_false);
                int ucc = (op == OP_FCMPEQ) ? CC_E
                          : (op == OP_FCMPLT) ? CC_B
                          : (op == OP_FCMPLE) ? CC_BE
                          : (op == OP_FCMPGT) ? CC_A
                                              : CC_AE;
                emit_jcc_pc(ucc, pc + 2);
            }
            a.bind_label(l_false);
            emit_store_bool((int)C, false);
            break;
        }
        case OP_JMP: {
            int64_t tgt = (int64_t)pc + 1 + i_sj(inst);
            emit_jmp_pc((uint32_t)tgt);
            break;
        }
        case OP_JMPF:
        case OP_JMPT: {
            emit_truthy_al((int)A, pc);
            int64_t tgt = (int64_t)pc + 1 + i_sbx(inst);
            a.test_al_al();
            emit_jcc_pc(op == OP_JMPF ? CC_E : CC_NE, (uint32_t)tgt);
            break;
        }
        case OP_FORLOOP_II: {
            // state R[A]=cur, R[A+1]=stop, R[A+2]=step；R[Bv]=loop var
            emit_load_int(RAX, (int)A, pc);
            emit_load_int(RCX, (int)(A + 1), pc);
            emit_load_int(RDX, (int)(A + 2), pc);
            int l_step_le = a.new_label();
            int l_exhaust = a.new_label();
            int l_run = a.new_label();
            a.test_rr(RDX, RDX);
            a.jcc_label(CC_LE, l_step_le);
            a.alu_rr(0x39, RAX, RCX); // cur - stop
            a.jcc_label(CC_GE, l_exhaust);
            a.jmp_label(l_run);
            a.bind_label(l_step_le);
            a.alu_rr(0x39, RAX, RCX);
            a.jcc_label(CC_LE, l_exhaust);
            a.bind_label(l_run);
            a.mov_rr(R8, RAX);
            a.alu_rr(0x01, R8, RDX); // niv = cur + step
            // 48 位越界：bail 到 pc（此时尚未写 state）
            a.mov_ri64(R10, 0xFFFF800000000000ull);
            a.alu_rr(0x39, R8, R10);
            emit_return_if(CC_L, pc);
            a.mov_ri64(R10, 0x0000800000000000ull);
            a.alu_rr(0x39, R8, R10);
            emit_return_if(CC_GE, pc);
            // base[Bv] = encode(cur)；base[A] = encode(niv)
            a.mov_rr(R9, RAX);
            emit_store_int((int)Bv, R9);
            emit_store_int((int)A, R8);
            emit_jmp_pc(pc + 2);
            a.bind_label(l_exhaust);
            // 耗尽：落入 pc+1（后继 JMP exit）
            break;
        }
        case OP_FORLOOP_LIST:
        case OP_FORLOOP_TUPLE:
        case OP_FORITER_LIST:
        case OP_FORITER_TUPLE: {
            bool is_list = (op == OP_FORLOOP_LIST || op == OP_FORITER_LIST);
            a.load64(RAX, RSI, (int32_t)(A * 8));
            a.mov_rr(R10, RAX);
            a.shr_ri8(R10, 48);
            a.cmp_ri32(R10, 0x7FFC);
            emit_return_if(CC_NE, pc);
            a.alu_rr(0x21, RAX, RBP); // RAX = Iter*
            a.load8z(R10, RAX, (int32_t)offsetof(GCObject, tt));
            a.cmp_ri32(R10, T_ITER);
            emit_return_if(CC_NE, pc);
            a.load64(RCX, RAX, (int32_t)offsetof(Iter, src));
            a.mov_rr(R10, RCX);
            a.shr_ri8(R10, 48);
            a.cmp_ri32(R10, 0x7FFC);
            emit_return_if(CC_NE, pc);
            a.alu_rr(0x21, RCX, RBP); // RCX = List* or Tuple*
            a.load8z(R10, RCX, (int32_t)offsetof(GCObject, tt));
            a.cmp_ri32(R10, is_list ? T_LIST : T_TUPLE);
            emit_return_if(CC_NE, pc);
            a.load64(RDX, RAX, (int32_t)offsetof(Iter, pos));
            a.load32(R8, RCX, is_list ? (int32_t)offsetof(List, size) : (int32_t)offsetof(Tuple, len));
            int l_exhaust = a.new_label();
            a.alu_rr(0x39, RDX, R8); // unsigned pos >= len (catches negative too)
            a.jcc_label(CC_AE, l_exhaust);
            if (is_list)
                a.load64(R8, RCX, (int32_t)offsetof(List, items));
            else
                a.lea_ri(R8, RCX, (int32_t)offsetof(Tuple, items));
            a.load64_idx(R9, R8, RDX);
            a.inc_r(RDX);
            a.store64(RAX, (int32_t)offsetof(Iter, pos), RDX);
            a.store64(RSI, (int32_t)(Bv * 8), R9);
            emit_jmp_pc(pc + 2);
            a.bind_label(l_exhaust);
            break;
        }
        case OP_FORITER_BYTES: {
            a.load64(RAX, RSI, (int32_t)(A * 8));
            a.mov_rr(R10, RAX);
            a.shr_ri8(R10, 48);
            a.cmp_ri32(R10, 0x7FFC);
            emit_return_if(CC_NE, pc);
            a.alu_rr(0x21, RAX, RBP);
            a.load8z(R10, RAX, (int32_t)offsetof(GCObject, tt));
            a.cmp_ri32(R10, T_ITER);
            emit_return_if(CC_NE, pc);
            a.load64(RCX, RAX, (int32_t)offsetof(Iter, src));
            a.mov_rr(R10, RCX);
            a.shr_ri8(R10, 48);
            a.cmp_ri32(R10, 0x7FFC);
            emit_return_if(CC_NE, pc);
            a.alu_rr(0x21, RCX, RBP);
            a.load8z(R10, RCX, (int32_t)offsetof(GCObject, tt));
            a.cmp_ri32(R10, T_BYTES);
            emit_return_if(CC_NE, pc);
            a.load64(RDX, RAX, (int32_t)offsetof(Iter, pos));
            a.load32(R8, RCX, (int32_t)offsetof(Bytes, len));
            int l_exhaust = a.new_label();
            a.alu_rr(0x39, RDX, R8);
            a.jcc_label(CC_AE, l_exhaust);
            a.lea_ri(R8, RCX, (int32_t)offsetof(Bytes, data));
            a.load8z_idx(R9, R8, RDX);
            a.mov_ri64(R10, TAG_INT48);
            a.alu_rr(0x09, R9, R10);
            a.inc_r(RDX);
            a.store64(RAX, (int32_t)offsetof(Iter, pos), RDX);
            a.store64(RSI, (int32_t)(Bv * 8), R9);
            emit_jmp_pc(pc + 2);
            a.bind_label(l_exhaust);
            break;
        }
        case OP_FORITER_STR: {
            a.load64(RAX, RSI, (int32_t)(A * 8));
            a.mov_rr(R10, RAX);
            a.shr_ri8(R10, 48);
            a.cmp_ri32(R10, 0x7FFC);
            emit_return_if(CC_NE, pc);
            a.alu_rr(0x21, RAX, RBP);
            a.load8z(R10, RAX, (int32_t)offsetof(GCObject, tt));
            a.cmp_ri32(R10, T_ITER);
            emit_return_if(CC_NE, pc);
            a.load64(RCX, RAX, (int32_t)offsetof(Iter, src));
            a.mov_rr(R10, RCX);
            a.shr_ri8(R10, 48);
            a.cmp_ri32(R10, 0x7FFC);
            emit_return_if(CC_NE, pc);
            a.alu_rr(0x21, RCX, RBP);
            a.load8z(R10, RCX, (int32_t)offsetof(GCObject, tt));
            a.cmp_ri32(R10, T_STR);
            emit_return_if(CC_NE, pc);
            a.load16z(R10, RCX, (int32_t)offsetof(GCObject, marked));
            a.and_ri32(R10, (int32_t)mm::OBJ_ASCII);
            emit_return_if(CC_E, pc);
            a.load64(RDX, RAX, (int32_t)offsetof(Iter, pos));
            a.load32(R8, RCX, (int32_t)offsetof(Str, len));
            int l_exhaust = a.new_label();
            a.alu_rr(0x39, RDX, R8);
            a.jcc_label(CC_AE, l_exhaust);
            a.lea_ri(R8, RCX, (int32_t)offsetof(Str, data));
            a.load8z_idx(R9, R8, RDX);
            a.lea_ri(R10, RBX, (int32_t)offsetof(VM, small_char_strs));
            a.load64_idx(R9, R10, R9);
            a.alu_rr(0x85, R9, R9); // test R9, R9
            emit_return_if(CC_E, pc);
            a.mov_ri64(R10, 0x7FFC000000000000ull);
            a.alu_rr(0x09, R9, R10);
            a.inc_r(RDX);
            a.store64(RAX, (int32_t)offsetof(Iter, pos), RDX);
            a.store64(RSI, (int32_t)(Bv * 8), R9);
            emit_jmp_pc(pc + 2);
            a.bind_label(l_exhaust);
            break;
        }
        case OP_GETTABLE: {
            a.load64(RAX, RSI, (int32_t)(Bv * 8));
            a.mov_rr(R10, RAX);
            a.shr_ri8(R10, 48);
            a.cmp_ri32(R10, 0x7FFC);
            emit_return_if(CC_NE, pc);
            a.alu_rr(0x21, RAX, RBP);
            emit_load_int(RCX, (int)C, pc);
            a.load8z(R10, RAX, (int32_t)offsetof(GCObject, tt));
            int l_tup = a.new_label(), l_chk = a.new_label();
            a.cmp_ri32(R10, T_LIST);
            a.jcc_label(CC_NE, l_tup);
            a.load32(R8, RAX, (int32_t)offsetof(List, size));
            a.load64(R9, RAX, (int32_t)offsetof(List, items));
            a.jmp_label(l_chk);
            a.bind_label(l_tup);
            a.cmp_ri32(R10, T_TUPLE);
            emit_return_if(CC_NE, pc);
            a.load32(R8, RAX, (int32_t)offsetof(Tuple, len));
            a.lea_ri(R9, RAX, (int32_t)offsetof(Tuple, items));
            a.bind_label(l_chk);
            int l_nonneg = a.new_label();
            a.test_rr(RCX, RCX);
            a.jcc_label(CC_NS, l_nonneg);
            a.alu_rr(0x01, RCX, R8);
            a.bind_label(l_nonneg);
            a.alu_rr(0x39, RCX, R8);
            emit_return_if(CC_AE, pc);
            a.load64_idx(RAX, R9, RCX);
            a.store64(RSI, (int32_t)(A * 8), RAX);
            break;
        }
        case OP_SETTABLE: {
            a.load64(RAX, RSI, (int32_t)(A * 8));
            a.mov_rr(R10, RAX);
            a.shr_ri8(R10, 48);
            a.cmp_ri32(R10, 0x7FFC);
            emit_return_if(CC_NE, pc);
            a.alu_rr(0x21, RAX, RBP);
            a.load8z(R10, RAX, (int32_t)offsetof(GCObject, tt));
            a.cmp_ri32(R10, T_LIST);
            emit_return_if(CC_NE, pc);
            emit_load_int(RCX, (int)Bv, pc);
            a.load32(R8, RAX, (int32_t)offsetof(List, size));
            int l_nonneg = a.new_label();
            a.test_rr(RCX, RCX);
            a.jcc_label(CC_NS, l_nonneg);
            a.alu_rr(0x01, RCX, R8);
            a.bind_label(l_nonneg);
            a.alu_rr(0x39, RCX, R8);
            emit_return_if(CC_AE, pc);
            a.load64(RDX, RSI, (int32_t)(C * 8));
            a.mov_ri64(R10, V_UNDEF);
            a.alu_rr(0x39, RDX, R10);
            emit_return_if(CC_E, pc);
            a.load64(R9, RAX, (int32_t)offsetof(List, items));
            a.store64_idx(R9, RCX, RDX);
            // Preserve ListStrat when writing compatible int48/double into a homogeneous list.
            a.load8z(R10, RAX, (int32_t)offsetof(GCObject, flags));
            a.and_ri32(R10, (int32_t)mm::OBJ_FLAG_LIST_STRAT_MASK);
            {
                int l_strat_done = a.new_label(), l_strat_clear = a.new_label(), l_chk_dbl = a.new_label();
                a.jcc_label(CC_E, l_strat_done);
                a.cmp_ri32(R10, (int32_t)(LIST_STRAT_INT48 << mm::OBJ_FLAG_LIST_STRAT_SHIFT));
                a.jcc_label(CC_NE, l_chk_dbl);
                a.mov_rr(R10, RDX);
                a.shr_ri8(R10, 48);
                a.cmp_ri32(R10, 0x7FFD);
                a.jcc_label(CC_E, l_strat_done);
                a.jmp_label(l_strat_clear);
                a.bind_label(l_chk_dbl);
                a.cmp_ri32(R10, (int32_t)(LIST_STRAT_DOUBLE << mm::OBJ_FLAG_LIST_STRAT_SHIFT));
                a.jcc_label(CC_NE, l_strat_clear);
                a.mov_rr(R10, RDX);
                a.shr_ri8(R10, 48);
                a.cmp_ri32(R10, 0x7FF9);
                a.jcc_label(CC_B, l_strat_done);
                a.cmp_ri32(R10, 0x8000);
                a.jcc_label(CC_AE, l_strat_done);
                a.bind_label(l_strat_clear);
                a.load8z(R10, RAX, (int32_t)offsetof(GCObject, flags));
                a.alu_ri32(4, R10, ~(int32_t)mm::OBJ_FLAG_LIST_STRAT_MASK);
                a.store8(RAX, (int32_t)offsetof(GCObject, flags), R10);
                a.bind_label(l_strat_done);
            }
            a.mov_rr(R10, RDX);
            a.shr_ri8(R10, 48);
            a.cmp_ri32(R10, 0x7FFC);
            int l_skip_wb = a.new_label();
            a.jcc_label(CC_NE, l_skip_wb);
            a.shr_ri8(RCX, 6);
#ifdef _WIN32
            a.mov_rr(R9, RDX);
            a.mov_rr(R8, RCX);
            a.mov_rr(RDX, RAX);
            a.mov_rr(RCX, RBX);
#else
            a.store64_rsp(32, RSI);
            a.store64_rsp(48, RDI);
            a.mov_rr(R8, RCX);
            a.mov_rr(RCX, RDX);
            a.mov_rr(RDX, R8);
            a.mov_rr(RSI, RAX);
            a.mov_rr(RDI, RBX);
#endif
            a.mov_ri64(RAX, (uint64_t)(uintptr_t)&pyl_jit_write_barrier_chunk);
            a.call_rax();
#ifndef _WIN32
            a.load64_rsp(RSI, 32);
            a.load64_rsp(RDI, 48);
#endif
            a.bind_label(l_skip_wb);
            break;
        }
        case OP_GETFIELD:
        case OP_SETFIELD: {
            uint16_t slot_idx = p->ic_map[pc];
            a.mov_ri64(R8, (uint64_t)(uintptr_t)&p->ics[slot_idx]);
            // ic_slot_live(*vm, *ic)
            a.load16z(RAX, R8, (int32_t)offsetof(ICSlot, addr));
            a.load8z(R10, R8, (int32_t)offsetof(ICSlot, valid));
            a.shl_ri8(R10, 16);
            a.alu_rr(0x09, RAX, R10);
            int l_ic_ok = a.new_label();
            a.load32(R10, RBX, (int32_t)offsetof(VM, ic_check_old));
            a.alu_rr(0x39, RAX, R10);
            a.jcc_label(CC_E, l_ic_ok);
            a.load32(R10, RBX, (int32_t)offsetof(VM, ic_check_young));
            a.alu_rr(0x39, RAX, R10);
            emit_return_if(CC_NE, pc);
            a.bind_label(l_ic_ok);
            a.load8z(R10, R8, (int32_t)offsetof(ICSlot, kind));
            a.cmp_ri32(R10, 6);
            emit_return_if(CC_NE, pc);
            a.load64(RCX, RSI, (int32_t)(Bv * 8));
            a.mov_rr(R10, RCX);
            a.shr_ri8(R10, 48);
            a.cmp_ri32(R10, 0x7FFC);
            emit_return_if(CC_NE, pc);
            a.alu_rr(0x21, RCX, RBP); // RCX = Instance*
            a.load8z(R10, RCX, (int32_t)offsetof(GCObject, tt));
            a.cmp_ri32(R10, T_INSTANCE);
            emit_return_if(CC_NE, pc);
            a.load64(R10, RCX, (int32_t)offsetof(Instance, attrs));
            a.test_rr(R10, R10);
            emit_return_if(CC_NE, pc);
            a.load64(RAX, RCX, (int32_t)offsetof(Instance, shape));
            a.test_rr(RAX, RAX);
            emit_return_if(CC_E, pc);
            a.mov_ri64(R10, (uint64_t)((uintptr_t)1 << 63));
            a.alu_rr(0x09, RAX, R10);
            a.load64(R10, R8, (int32_t)offsetof(ICSlot, key1));
            a.alu_rr(0x39, RAX, R10);
            emit_return_if(CC_NE, pc);
            a.load64(R9, RCX, (int32_t)offsetof(Instance, type));
            a.load32(RAX, R9, (int32_t)offsetof(Type, mro_epoch));
            a.load32(R10, RBX, (int32_t)offsetof(VM, type_dict_epoch));
            a.alu_rr(0x39, RAX, R10);
            emit_return_if(CC_NE, pc);
            a.load32(RAX, R9, (int32_t)offsetof(Type, mro_stamp));
            a.load32(R10, R8, (int32_t)offsetof(ICSlot, ver1));
            a.alu_rr(0x39, RAX, R10);
            emit_return_if(CC_NE, pc);
            a.load32(RAX, R8, (int32_t)offsetof(ICSlot, aux)); // sl
            a.load32(R10, RCX, (int32_t)offsetof(Instance, slot_cap));
            a.alu_ri32(4, R10, 0x7FFFFFFF);
            a.alu_rr(0x39, RAX, R10);
            emit_return_if(CC_AE, pc);
            a.load64(R9, RCX, (int32_t)offsetof(Instance, slots));
            a.test_rr(R9, R9);
            emit_return_if(CC_E, pc);
            if (op == OP_GETFIELD) {
                a.load64_idx(RAX, R9, RAX);
                a.mov_ri64(R10, V_UNDEF);
                a.alu_rr(0x39, RAX, R10);
                emit_return_if(CC_E, pc);
                a.store64(RSI, (int32_t)(A * 8), RAX);
            } else {
                a.load64(RDX, RSI, (int32_t)(A * 8));
                a.mov_ri64(R10, V_UNDEF);
                a.alu_rr(0x39, RDX, R10);
                emit_return_if(CC_E, pc);
                a.store64_idx(R9, RAX, RDX);
                a.load32(RAX, RCX, (int32_t)offsetof(Instance, attrs_version));
                a.inc_r(RAX);
                a.store32(RCX, (int32_t)offsetof(Instance, attrs_version), RAX);
                a.mov_rr(R10, RDX);
                a.shr_ri8(R10, 48);
                a.cmp_ri32(R10, 0x7FFC);
                int l_skip_wb = a.new_label();
                a.jcc_label(CC_NE, l_skip_wb);
                a.load32(RAX, R8, (int32_t)offsetof(ICSlot, aux));
                a.shr_ri8(RAX, 6);
#ifdef _WIN32
                a.mov_rr(R9, RDX);
                a.mov_rr(R8, RAX);
                a.mov_rr(RDX, RCX);
                a.mov_rr(RCX, RBX);
#else
                a.store64_rsp(32, RSI);
                a.store64_rsp(48, RDI);
                a.mov_rr(RSI, RCX);
                a.mov_rr(RCX, RDX);
                a.mov_rr(RDX, RAX);
                a.mov_rr(RDI, RBX);
#endif
                a.mov_ri64(RAX, (uint64_t)(uintptr_t)&pyl_jit_write_barrier_chunk);
                a.call_rax();
#ifndef _WIN32
                a.load64_rsp(RSI, 32);
                a.load64_rsp(RDI, 48);
#endif
                a.bind_label(l_skip_wb);
            }
            break;
        }
        case OP_GETGLOBAL:
            emit_getglobal(pc, (int)A, i_bx(inst), -1, 40, false);
            break;
        case OP_LEN: {
            a.load64(RAX, RSI, (int32_t)(Bv * 8));
            a.mov_rr(R10, RAX);
            a.shr_ri8(R10, 48);
            a.cmp_ri32(R10, 0x7FFC);
            emit_return_if(CC_NE, pc);
            a.alu_rr(0x21, RAX, RBP);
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
            emit_return_if(CC_NE, pc);
            a.load16z(R10, RAX, (int32_t)offsetof(GCObject, marked));
            a.alu_ri32(4, R10, (int32_t)GC_ASCII);
            emit_return_if(CC_E, pc);
            a.load32(RAX, RAX, (int32_t)offsetof(Str, len));
            a.bind_label(l_store);
            emit_store_int((int)A, RAX);
            break;
        }
        default:
            emit_return_pc(pc);
            break;
        }
    }

    // ---- 缓存寄存器模式：直线数值循环（无内部跳转） ----
    static bool c_int_binop(Op op) {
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
        case OP_BANDK:
        case OP_BORK:
        case OP_BXORK:
        case OP_SHLK:
        case OP_SHRK:
        case OP_IDIVK:
        case OP_MODK:
            return true;
        default:
            return false;
        }
    }
    static bool c_cmp(Op op) {
        switch (op) {
        case OP_ISEQ:
        case OP_ISNE:
        case OP_ISLT:
        case OP_ISLE:
        case OP_ISGT:
        case OP_ISGE:
        case OP_ISEQK:
        case OP_ISNEK:
        case OP_ISLTK:
        case OP_ISLEK:
        case OP_ISGTK:
        case OP_ISGEK:
            return true;
        default:
            return false;
        }
    }
    static bool c_kop(Op op) {
        switch (op) {
        case OP_ADDK:
        case OP_SUBK:
        case OP_MULK:
        case OP_DIVK:
        case OP_BANDK:
        case OP_BORK:
        case OP_BXORK:
        case OP_SHLK:
        case OP_SHRK:
        case OP_ISEQK:
        case OP_ISNEK:
        case OP_ISLTK:
        case OP_ISLEK:
        case OP_ISGTK:
        case OP_ISGEK:
        case OP_IDIVK:
        case OP_MODK:
            return true;
        default:
            return false;
        }
    }
    static bool c_fcmp(Op op) {
        return op == OP_FCMPLT || op == OP_FCMPLE || op == OP_FCMPGT || op == OP_FCMPGE || op == OP_FCMPEQ ||
               op == OP_FCMPNE;
    }
    int cidx(int r) const { return (r >= 0 && r < 256) ? cache_idx[r] : -1; }
    bool c_is_dbl(int r) const {
        int i = cidx(r);
        return i >= 0 && cache_kind[i] == 1;
    }
    int cmreg(int r) const {
        int i = cidx(r);
        return i >= 0 ? cache_mregs[i] : -1;
    }
    void c_store_single(int idx, uint64_t low) {
        a.mov_ri64(R9, TAG_SINGLE | low);
        a.store64(RSI, idx * 8, R9);
    }
    void c_store_cmp_bool(int idx, int cc) {
        a.setcc_al(cc);
        a.movzx_eax_al();
        a.mov_ri64(R9, V_FALSE);
        a.alu_rr(0x29, R9, RAX);
        a.store64(RSI, idx * 8, R9);
    }
    void c_read(int r, uint64_t &valid, uint64_t &need) const {
        int i = cidx(r);
        if (i < 0)
            return;
        uint64_t bit = 1ull << i;
        if (!(valid & bit)) {
            need |= bit;
            valid |= bit;
        }
    }
    void c_write(int r, uint64_t &valid) const {
        int i = cidx(r);
        if (i >= 0)
            valid |= 1ull << i;
    }
    void c_clear(int r, uint64_t &valid) const {
        int i = cidx(r);
        if (i >= 0)
            valid &= ~(1ull << i);
    }
    // 顺序模拟一条指令（FORLOOP_II 按 run 路径）；返回 false 表示该指令不适合缓存模式
    bool c_transfer(Instruction inst, uint64_t &valid, uint64_t &need, bool need_check) const {
        Op op = (Op)i_op(inst);
        int A = i_a(inst), Bv = i_b(inst), C = i_c(inst);
        if (op == OP_FORLOOP_II) {
            c_read(A, valid, need);
            c_read(A + 1, valid, need);
            c_read(A + 2, valid, need);
            if (need_check) {
                for (int r = A; r <= A + 2; r++) {
                    int i = cidx(r);
                    if (i < 0 || !(valid & (1ull << i)))
                        return false;
                }
            }
            c_write(A, valid);
            c_write(Bv, valid);
            return true;
        }
        if (c_fcmp(op)) {
            if (need_check) {
                for (int r : {A, Bv}) {
                    int i = cidx(r);
                    if (i < 0 || !(valid & (1ull << i)))
                        return false;
                }
            }
            c_read(A, valid, need);
            c_read(Bv, valid, need);
            return true;
        }
        if (c_int_binop(op)) {
            if (cidx(A) < 0 || cidx(Bv) < 0)
                return false;
            bool isk = c_kop(op);
            if (!isk && cidx(C) < 0)
                return false;
            if (need_check) {
                if (!(valid & (1ull << cidx(Bv))))
                    return false;
                if (!isk && !(valid & (1ull << cidx(C))))
                    return false;
            }
            c_read(Bv, valid, need);
            if (!isk)
                c_read(C, valid, need);
            c_write(A, valid);
            return true;
        }
        if (c_cmp(op)) {
            bool isk = c_kop(op);
            if (cidx(Bv) < 0 || (!isk && cidx(C) < 0))
                return false;
            if (need_check) {
                int i = cidx(Bv);
                if (!(valid & (1ull << i)))
                    return false;
                if (!isk) {
                    int j = cidx(C);
                    if (!(valid & (1ull << j)))
                        return false;
                }
            }
            c_read(Bv, valid, need);
            if (!isk)
                c_read(C, valid, need);
            return true;
        }
        switch (op) {
        case OP_ADDI:
        case OP_SUBI:
        case OP_MULI:
        case OP_IADDI:
        case OP_ISUBI:
        case OP_IMULI:
            if (cidx(A) < 0)
                return false;
            if (need_check) {
                int i = cidx(A);
                if (!(valid & (1ull << i)))
                    return false;
            }
            c_read(A, valid, need);
            c_write(A, valid);
            return true;
        case OP_LOADI:
        case OP_LOADK:
            if (cidx(A) < 0)
                return false;
            c_write(A, valid);
            return true;
        case OP_NEG:
        case OP_BNOT:
            if (cidx(A) < 0 || cidx(Bv) < 0)
                return false;
            if (need_check) {
                int i = cidx(Bv);
                if (!(valid & (1ull << i)))
                    return false;
            }
            c_read(Bv, valid, need);
            c_write(A, valid);
            return true;
        case OP_NOT: {
            if (cidx(A) >= 0)
                return false;
            int i = cidx(Bv);
            if (i >= 0) {
                if (need_check && !(valid & (1ull << i)))
                    return false;
                c_read(Bv, valid, need);
            }
            return true;
        }
        case OP_MOVE: {
            if (cidx(A) < 0 || cidx(Bv) < 0)
                return false;
            if (need_check) {
                int i = cidx(Bv);
                if (!(valid & (1ull << i)))
                    return false;
            }
            c_read(Bv, valid, need);
            c_write(A, valid);
            return true;
        }
        case OP_LOADTRUE:
            return cidx(A) < 0; // bool 写入不得落在缓存整型寄存器（k=0/1 均为 bool）
        case OP_LOADNIL: {
            int cnt = Bv ? Bv : 1;
            for (int i = 0; i < cnt; i++)
                c_clear(A + i, valid);
            return true;
        }
        case OP_JMP:
            return true;
        case OP_JMPF:
        case OP_JMPT: {
            int i = cidx(A);
            if (i >= 0) {
                if (need_check && !(valid & (1ull << i)))
                    return false;
                c_read(A, valid, need);
            }
            return true;
        }
        case OP_GETGLOBAL:
            c_write(A, valid);
            return true;
        case OP_CONCAT: {
            if (!i_k(inst) || Bv > C || cidx(A) < 0)
                return false;
            for (int r = Bv; r <= C; r++) {
                int i = cidx(r);
                if (i < 0 || (need_check && !(valid & (1ull << i))))
                    return false;
            }
            for (int r = Bv; r <= C; r++)
                c_read(r, valid, need);
            c_write(A, valid);
            return true;
        }
        default:
            return false;
        }
    }
    ProtoJit *compile_cached_impl(VM &vm) {
        if (H + 2 > B)
            return nullptr;
        Instruction hi = p->code[H];
        Op hop = (Op)i_op(hi);
        bool head_for = hop == OP_FORLOOP_II;
        bool head_seq = (hop == OP_FORLOOP_LIST || hop == OP_FORLOOP_TUPLE || hop == OP_FORITER_LIST ||
                         hop == OP_FORITER_TUPLE || hop == OP_FORITER_BYTES || hop == OP_FORITER_STR);
        bool head_fcmp = c_fcmp(hop);
        bool head_general = !head_for && !head_seq && !head_fcmp;
        uint32_t exit_target = 0;
        if (head_for || head_seq) {
            Instruction h1 = p->code[H + 1];
            if ((Op)i_op(h1) != OP_JMP)
                return nullptr;
            int64_t t = (int64_t)H + 1 + 1 + i_sj(h1);
            if (t < 0 || t >= (int64_t)p->ncode)
                return nullptr;
            if (t >= (int64_t)H && t <= (int64_t)B)
                return nullptr;
            exit_target = (uint32_t)t;
        } else if (head_fcmp) {
            Instruction h1 = p->code[H + 1];
            if ((Op)i_op(h1) != OP_JMPF || i_a(h1) != i_c(hi))
                return nullptr;
            int64_t t = (int64_t)H + 1 + 1 + i_sbx(h1);
            if (t < 0 || t >= (int64_t)p->ncode)
                return nullptr;
            if (t >= (int64_t)H && t <= (int64_t)B)
                return nullptr;
            exit_target = (uint32_t)t;
        }
        uint32_t body_start = head_general ? H : (H + 2);
        // 校验 body（body_start..B-1）指令集
        for (uint32_t pc = body_start; pc < B; pc++) {
            Instruction inst = p->code[pc];
            Op op = (Op)i_op(inst);
            bool ok = false;
            switch (op) {
            case OP_LOADI:
            case OP_LOADTRUE:
            case OP_LOADNIL:
            case OP_MOVE:
            case OP_ADDI:
            case OP_SUBI:
            case OP_MULI:
            case OP_IADDI:
            case OP_ISUBI:
            case OP_IMULI:
            case OP_ADD:
            case OP_SUB:
            case OP_MUL:
            case OP_DIV:
            case OP_IDIV:
            case OP_MOD:
            case OP_NEG:
            case OP_BNOT:
            case OP_NOT:
            case OP_BAND:
            case OP_BOR:
            case OP_BXOR:
            case OP_SHL:
            case OP_SHR:
            case OP_ISEQ:
            case OP_ISNE:
            case OP_ISLT:
            case OP_ISLE:
            case OP_ISGT:
            case OP_ISGE:
                ok = true;
                break;
            case OP_LOADK: {
                int64_t kv;
                Value dv;
                ok = k_int(p, i_bx(inst), &kv) || k_dbl(p, i_bx(inst), &dv);
                break;
            }
            case OP_ADDK:
            case OP_SUBK:
            case OP_MULK:
            case OP_DIVK:
            case OP_ISEQK:
            case OP_ISNEK:
            case OP_ISLTK:
            case OP_ISLEK:
            case OP_ISGTK:
            case OP_ISGEK: {
                uint32_t kx = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                int64_t kv;
                Value dv;
                ok = k_int(p, kx, &kv) || k_dbl(p, kx, &dv);
                break;
            }
            case OP_BANDK:
            case OP_BORK:
            case OP_BXORK:
            case OP_SHLK:
            case OP_SHRK: {
                uint32_t kx = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                int64_t kv;
                ok = k_int(p, kx, &kv);
                if (ok && (op == OP_SHLK || op == OP_SHRK) && (kv < 0 || kv >= 48))
                    ok = false;
                break;
            }
            case OP_IDIVK:
            case OP_MODK: {
                uint32_t kx = (uint32_t)i_c(inst) | ((uint32_t)i_k(inst) << 8);
                int64_t kv;
                ok = k_int(p, kx, &kv) && kv != 0;
                break;
            }
            case OP_CONCAT: {
                ok = i_k(inst) && i_b(inst) <= i_c(inst);
                break;
            }
            case OP_GETGLOBAL: {
                uint32_t bx = i_bx(inst);
                ok = p->ic_map && p->ics && p->ic_map[pc] != 0xFFFFu && bx < p->nk && v_is_ptr(p->k[bx]);
                break;
            }
            case OP_JMP: {
                int64_t t = (int64_t)pc + 1 + i_sj(inst);
                ok = (t >= 0 && t < (int64_t)p->ncode) && (t == (int64_t)H || t > (int64_t)pc);
                break;
            }
            case OP_JMPF:
            case OP_JMPT: {
                int64_t t = (int64_t)pc + 1 + i_sbx(inst);
                ok = (t >= 0 && t < (int64_t)p->ncode) && (t == (int64_t)H || t > (int64_t)pc);
                break;
            }
            case OP_FCMPLT:
            case OP_FCMPLE:
            case OP_FCMPGT:
            case OP_FCMPGE:
            case OP_FCMPEQ:
            case OP_FCMPNE: {
                ok = (pc + 1 < B);
                break;
            }
            default:
                ok = false;
                break;
            }
            if (!ok)
                return nullptr;
        }
        // 收集缓存寄存器集合（所有作为 int 操作数/状态被读写的寄存器）
        bool in_set[256] = {false};
        bool non_int_dst[256] = {false};
        auto add_set = [&](int r) {
            if (r >= 0 && r < 256)
                in_set[r] = true;
        };
        for (uint32_t pc = H; pc < B; pc++) {
            Instruction inst = p->code[pc];
            Op op = (Op)i_op(inst);
            int A = i_a(inst), Bv = i_b(inst), C = i_c(inst);
            if (op == OP_FORLOOP_II) {
                add_set(A);
                add_set(A + 1);
                add_set(A + 2);
                add_set(Bv);
            } else if (c_fcmp(op)) {
                add_set(A);
                add_set(Bv);
                non_int_dst[C] = true;
            } else if (c_int_binop(op)) {
                add_set(A);
                add_set(Bv);
                if (!c_kop(op))
                    add_set(C);
            } else if (c_cmp(op)) {
                add_set(Bv);
                if (!c_kop(op))
                    add_set(C);
                non_int_dst[A] = true;
            } else if (op == OP_ADDI || op == OP_SUBI || op == OP_MULI || op == OP_IADDI || op == OP_ISUBI ||
                       op == OP_IMULI) {
                add_set(A);
            } else if (op == OP_NEG || op == OP_BNOT) {
                add_set(A);
                add_set(Bv);
            } else if (op == OP_NOT) {
                non_int_dst[A] = true;
            } else if (op == OP_LOADTRUE) {
                non_int_dst[A] = true;
            } else if (op == OP_MOVE) {
                add_set(A);
                add_set(Bv);
            } else if (op == OP_CONCAT) {
                add_set(A);
                for (int r = Bv; r <= C; r++)
                    add_set(r);
            }
        }
        // 分类寄存器类型：0=int48(GPR), 1=double(XMM)
        bool reg_dbl[256] = {false};
        for (int r = 0; r < 256; r++) {
            if (!in_set[r])
                continue;
            if (sample_base && (uint32_t)r < p->maxstack && v_is_double(sample_base[r]))
                reg_dbl[r] = true;
        }
        for (uint32_t pc = H; pc < B; pc++) {
            Instruction inst = p->code[pc];
            Op op = (Op)i_op(inst);
            int A = i_a(inst), C = i_c(inst);
            if (op == OP_DIV || op == OP_DIVK) {
                reg_dbl[A] = true;
            } else if (op == OP_LOADK) {
                Value dv;
                if (k_dbl(p, i_bx(inst), &dv))
                    reg_dbl[A] = true;
            } else if (c_kop(op)) {
                uint32_t kx = (uint32_t)C | ((uint32_t)i_k(inst) << 8);
                Value dv;
                if (k_dbl(p, kx, &dv) && (op == OP_ADDK || op == OP_SUBK || op == OP_MULK))
                    reg_dbl[A] = true;
            }
        }
        for (int pass = 0; pass < 8; pass++) {
            for (uint32_t pc = H; pc < B; pc++) {
                Instruction inst = p->code[pc];
                Op op = (Op)i_op(inst);
                int A = i_a(inst), Bv = i_b(inst), C = i_c(inst);
                if (op == OP_ADD || op == OP_SUB || op == OP_MUL) {
                    if (reg_dbl[Bv] || reg_dbl[C])
                        reg_dbl[A] = true;
                } else if (op == OP_ADDK || op == OP_SUBK || op == OP_MULK) {
                    if (reg_dbl[Bv])
                        reg_dbl[A] = true;
                } else if (op == OP_MOVE) {
                    if (reg_dbl[A] || reg_dbl[Bv])
                        reg_dbl[A] = reg_dbl[Bv] = true;
                } else if (op == OP_NEG) {
                    if (reg_dbl[A] || reg_dbl[Bv])
                        reg_dbl[A] = reg_dbl[Bv] = true;
                }
            }
        }
        // 校验不支持 double 的指令
        for (uint32_t pc = H; pc < B; pc++) {
            Instruction inst = p->code[pc];
            Op op = (Op)i_op(inst);
            int A = i_a(inst), Bv = i_b(inst), C = i_c(inst);
            if (op == OP_FORLOOP_II) {
                if (A + 2 >= 256 || reg_dbl[A] || reg_dbl[A + 1] || reg_dbl[A + 2] || reg_dbl[Bv])
                    return nullptr;
            } else if (op == OP_ADDI || op == OP_SUBI || op == OP_MULI || op == OP_IADDI || op == OP_ISUBI ||
                       op == OP_IMULI) {
                if (reg_dbl[A])
                    return nullptr;
            } else if (op == OP_BAND || op == OP_BOR || op == OP_BXOR || op == OP_SHL || op == OP_SHR ||
                       op == OP_IDIV || op == OP_MOD || op == OP_BANDK || op == OP_BORK || op == OP_BXORK ||
                       op == OP_SHLK || op == OP_SHRK || op == OP_IDIVK || op == OP_MODK) {
                if (reg_dbl[A] || reg_dbl[Bv] || (!c_kop(op) && reg_dbl[C]))
                    return nullptr;
            } else if (op == OP_BNOT) {
                if (reg_dbl[A] || reg_dbl[Bv])
                    return nullptr;
            } else if (op == OP_CONCAT) {
                if (reg_dbl[A])
                    return nullptr;
                for (int r = Bv; r <= C; r++) {
                    if (reg_dbl[r])
                        return nullptr;
                }
            } else if (op == OP_LOADI) {
                if (reg_dbl[A])
                    return nullptr;
            } else if (op == OP_LOADK) {
                int64_t ikv = 0;
                if (reg_dbl[A] && k_int(p, i_bx(inst), &ikv))
                    return nullptr;
            } else if (op == OP_ADD || op == OP_SUB || op == OP_MUL) {
                if (reg_dbl[A] && !reg_dbl[Bv] && !reg_dbl[C])
                    return nullptr;
            } else if (op == OP_ADDK || op == OP_SUBK || op == OP_MULK) {
                uint32_t kx = (uint32_t)C | ((uint32_t)i_k(inst) << 8);
                int64_t ikv = 0;
                if (reg_dbl[A] && !reg_dbl[Bv] && k_int(p, kx, &ikv))
                    return nullptr;
            } else if (op == OP_MOVE || op == OP_NEG) {
                if (reg_dbl[A] != reg_dbl[Bv])
                    return nullptr;
            }
        }
        static const int gpr_pool[8] = {RBX, RBP, RDI, R11, R12, R13, R14, R15};
        static const int xmm_pool[4] = {XMM2, XMM3, XMM4, XMM5};
        int int_n = 0, dbl_n = 0;
        cache_n = 0;
        for (int r = 0; r < 256; r++)
            cache_idx[r] = -1;
        for (int r = 0; r < 256; r++) {
            if (!in_set[r])
                continue;
            if (non_int_dst[r])
                return nullptr; // 同一寄存器既做数值运算又接收 bool/None
            if (reg_dbl[r]) {
                if (dbl_n >= 4 || cache_n >= 12)
                    return nullptr;
                cache_idx[r] = cache_n;
                cache_regs[cache_n] = r;
                cache_kind[cache_n] = 1;
                cache_mregs[cache_n] = xmm_pool[dbl_n++];
                cache_n++;
            } else {
                if (int_n >= 8 || cache_n >= 12)
                    return nullptr;
                cache_idx[r] = cache_n;
                cache_regs[cache_n] = r;
                cache_kind[cache_n] = 0;
                cache_mregs[cache_n] = gpr_pool[int_n++];
                cache_n++;
            }
        }
        if (cache_n == 0)
            return nullptr;
        // 前向数据流计算每个 pc 的有效寄存器掩码与 entry_valid
        end_pc = B + 1;
        std::vector<uint64_t> vb((size_t)(end_pc - H + 1), 0);
        uint64_t entry_valid = 0;
        auto run_dataflow = [&](uint64_t init_mask, uint64_t *missing_out, bool *ok_out) -> bool {
            uint64_t missing = 0;
            std::vector<uint8_t> reach((size_t)(end_pc - H + 1), 0);
            std::fill(vb.begin(), vb.end(), ~0ull);
            vb[0] = init_mask;
            reach[0] = 1;
            if (head_for) {
                int fA = i_a(hi), fB = i_b(hi);
                for (int r = fA; r <= fA + 2; r++) {
                    int idx = cidx(r);
                    if (idx < 0)
                        return false;
                    if (!((vb[0] >> idx) & 1u))
                        missing |= 1ull << idx;
                }
                int idxB = cidx(fB);
                if (idxB < 0)
                    return false;
                uint64_t run_m = vb[0] | (1ull << cidx(fA)) | (1ull << idxB);
                vb[1] = vb[0];
                vb[2] = run_m;
                reach[2] = 1;
            } else if (head_seq) {
                int fB = i_b(hi);
                int idxB = cidx(fB);
                uint64_t run_m = (idxB >= 0) ? (vb[0] | (1ull << idxB)) : vb[0];
                vb[1] = vb[0];
                vb[2] = run_m;
                reach[2] = 1;
            } else if (head_fcmp) {
                int fA = i_a(hi), fB = i_b(hi);
                for (int r : {fA, fB}) {
                    int idx = cidx(r);
                    if (idx < 0)
                        return false;
                    if (!((vb[0] >> idx) & 1u))
                        missing |= 1ull << idx;
                }
                vb[1] = vb[0];
                vb[2] = vb[0];
                reach[2] = 1;
            }
            for (uint32_t pc = body_start; pc < B; pc++) {
                if (!reach[pc - H])
                    return false;
                uint64_t cur_m = vb[pc - H];
                uint64_t dummy_need = 0;
                uint64_t out_m = cur_m;
                if (!c_transfer(p->code[pc], out_m, dummy_need, true)) {
                    // 检查是否因缺少入口寄存器导致失败
                    uint64_t tmp_v = cur_m, tmp_n = 0;
                    if (!c_transfer(p->code[pc], tmp_v, tmp_n, false))
                        return false;
                    if (tmp_n & ~cur_m) {
                        missing |= (tmp_n & ~cur_m);
                        out_m = tmp_v;
                    } else {
                        return false;
                    }
                }
                Instruction inst = p->code[pc];
                Op op = (Op)i_op(inst);
                if (op == OP_JMP) {
                    int64_t t = (int64_t)pc + 1 + i_sj(inst);
                    if (t == (int64_t)H) {
                        if (init_mask & ~out_m)
                            return false;
                    } else if (t <= (int64_t)B) {
                        vb[(size_t)(t - H)] &= out_m;
                        reach[(size_t)(t - H)] = 1;
                    }
                } else if (op == OP_JMPF || op == OP_JMPT) {
                    int64_t t = (int64_t)pc + 1 + i_sbx(inst);
                    vb[pc + 1 - H] &= out_m;
                    reach[pc + 1 - H] = 1;
                    if (t == (int64_t)H) {
                        if (init_mask & ~out_m)
                            return false;
                    } else if (t <= (int64_t)B) {
                        vb[(size_t)(t - H)] &= out_m;
                        reach[(size_t)(t - H)] = 1;
                    }
                } else if (c_fcmp(op)) {
                    vb[pc + 1 - H] &= out_m;
                    reach[pc + 1 - H] = 1;
                    vb[pc + 2 - H] &= out_m;
                    reach[pc + 2 - H] = 1;
                } else {
                    vb[pc + 1 - H] &= out_m;
                    reach[pc + 1 - H] = 1;
                }
            }
            if (!reach[B - H])
                return false;
            if (init_mask & ~vb[B - H])
                return false;
            *missing_out = missing;
            *ok_out = (missing == 0);
            return true;
        };
        bool df_ok = false;
        for (int iter = 0; iter <= cache_n; iter++) {
            uint64_t missing = 0;
            if (!run_dataflow(entry_valid, &missing, &df_ok))
                return nullptr;
            if (df_ok)
                break;
            if ((entry_valid | missing) == entry_valid)
                return nullptr;
            entry_valid |= missing;
        }
        if (!df_ok)
            return nullptr;
        // 收集所有在循环内可能被写入的缓存寄存器，要求均在入口校验并在所有退出点写回
        uint64_t may_write = 0;
        auto mark_w = [&](int r) {
            int idx = cidx(r);
            if (idx >= 0)
                may_write |= 1ull << idx;
        };
        for (uint32_t pc = H; pc < B; pc++) {
            Instruction inst = p->code[pc];
            Op op = (Op)i_op(inst);
            int wA = i_a(inst), wB = i_b(inst);
            if (op == OP_FORLOOP_II) {
                mark_w(wA);
                mark_w(wB);
            } else if (op == OP_FORLOOP_LIST || op == OP_FORLOOP_TUPLE || op == OP_FORITER_LIST ||
                       op == OP_FORITER_TUPLE || op == OP_FORITER_BYTES || op == OP_FORITER_STR) {
                mark_w(wB);
            } else if (op != OP_JMP && op != OP_JMPF && op != OP_JMPT && !c_fcmp(op) && op != OP_LOADNIL) {
                mark_w(wA);
            }
        }
        if ((may_write & ~entry_valid) != 0) {
            uint64_t expanded = entry_valid | may_write;
            uint64_t missing_w = 0;
            bool ok_w = false;
            if (!run_dataflow(expanded, &missing_w, &ok_w) || !ok_w)
                return nullptr;
            entry_valid = expanded;
        }
        // 尽量将回边时所有路径均有效的寄存器也纳入 entry_valid，保证退出时局部整型变量完整写回
        if ((vb[B - H] & ~entry_valid) != 0) {
            uint64_t expanded = vb[B - H];
            uint64_t missing2 = 0;
            bool ok2 = false;
            if (run_dataflow(expanded, &missing2, &ok2) && ok2) {
                entry_valid = expanded;
            } else {
                uint64_t missing3 = 0;
                bool ok3 = false;
                if (!run_dataflow(entry_valid, &missing3, &ok3) || !ok3)
                    return nullptr;
            }
        }
        // 检查 FORLOOP_II 状态寄存器是否在循环体内被修改（未修改则可外提 fits48）
        bool forloop_invariant = head_for;
        if (head_for) {
            int fA = i_a(hi);
            for (uint32_t pc = H + 2; pc < B; pc++) {
                Instruction inst = p->code[pc];
                Op op = (Op)i_op(inst);
                int wA = i_a(inst);
                if (op == OP_LOADNIL) {
                    int cnt = i_b(inst) ? i_b(inst) : 1;
                    for (int r = wA; r < wA + cnt; r++) {
                        if (r >= fA && r <= fA + 2)
                            forloop_invariant = false;
                    }
                } else if (op != OP_JMP && op != OP_JMPF && op != OP_JMPT && !c_fcmp(op)) {
                    if (wA >= fA && wA <= fA + 2)
                        forloop_invariant = false;
                }
            }
        }
        // ---- 代码生成 ----
        cached_mode = true;
        pc_label.resize((size_t)(end_pc - H + 1));
        for (int &l : pc_label)
            l = a.new_label();
        epilogue = a.new_label();
        a.push(RBX);
        a.push(RBP);
        a.push(RSI);
        a.push(RDI);
        a.push(R12);
        a.push(R13);
        a.push(R14);
        a.push(R15);
        a.sub_rsp(120);
        a.mov_rr(RDX, ARG0_REG); // ctx（临时）
        a.load64(RAX, RDX, (int32_t)offsetof(JitCtx, vm));
        a.store64_rsp(32, RAX);
        a.load64(RAX, RDX, (int32_t)offsetof(JitCtx, breaker));
        a.store64_rsp(40, RAX);
        a.load64(RAX, RDX, (int32_t)offsetof(JitCtx, env));
        a.store64_rsp(104, RAX);
        a.load64(RSI, RDX, (int32_t)offsetof(JitCtx, base));
        a.mov_ri32(R8, 64); // 轮询计数（R8 为缓存模式保留）
        // 入口：加载并校验 entry_valid 寄存器（失败直接返回 H，不写回）
        int entry_fail = a.new_label();
        for (int i = 0; i < cache_n; i++) {
            if (!((entry_valid >> i) & 1u))
                continue;
            int m = cache_mregs[i];
            if (cache_kind[i] == 1) {
                a.load64(RAX, RSI, cache_regs[i] * 8);
                a.mov_rr(R10, RAX);
                a.shr_ri8(R10, 48);
                int l_dbl_ok = a.new_label();
                a.cmp_ri32(R10, 0x7FF9);
                a.jcc_label(CC_B, l_dbl_ok);
                a.cmp_ri32(R10, 0x8000);
                a.jcc_label(CC_AE, l_dbl_ok);
                a.jmp_label(entry_fail);
                a.bind_label(l_dbl_ok);
                a.movq_xmm_r64(m, RAX);
            } else {
                a.load64(m, RSI, cache_regs[i] * 8);
                a.mov_rr(R10, m);
                a.shr_ri8(R10, 48);
                a.cmp_ri32(R10, 0x7FFD);
                a.jcc_label(CC_NE, entry_fail);
                a.shl_ri8(m, 16);
                a.sar_ri8(m, 16);
            }
        }
        if (head_for && forloop_invariant) {
            int fA = i_a(hi);
            int mS = cmreg(fA + 1), mP = cmreg(fA + 2);
            a.test_rr(mP, mP);
            a.jcc_label(CC_E, entry_fail);
            a.lea_rr(RAX, mS, mP);
            a.mov_rr(R10, RAX);
            a.sar_ri8(R10, 47);
            a.inc_r(R10);
            a.cmp_ri32(R10, 1);
            a.jcc_label(CC_A, entry_fail);
        }
        // header label + 轮询（每 64 次迭代查一次 eval_breaker / 只读判定）
        a.bind_label(pc_label[0]);
        cur_valid = vb[0];
        {
            a.dec_r(R8);
            int l_ok = a.new_label();
            a.jcc_label(CC_NE, l_ok);
            a.load64_rsp(R9, 40);
            a.cmp_m8_imm(R9, 0, 0);
            emit_return_if(CC_NE, H);
            a.store64_rsp(48, R11); // helper 可能改写 caller-saved R11（第 8 个缓存寄存器）
#ifndef _WIN32
            a.store64_rsp(56, RSI);
            a.store64_rsp(64, RDI);
#endif
            for (int i = 0; i < cache_n; i++) {
                if (cache_kind[i] == 1)
                    a.movsd_store(RSP, 72 + (cache_mregs[i] - XMM2) * 8, cache_mregs[i]);
            }
            a.load64_rsp(ARG0_REG, 32);
            a.mov_ri64(RAX, (uint64_t)(uintptr_t)&pyl_jit_backedge_due);
            a.call_rax();
            for (int i = 0; i < cache_n; i++) {
                if (cache_kind[i] == 1)
                    a.movsd_load(cache_mregs[i], RSP, 72 + (cache_mregs[i] - XMM2) * 8);
            }
#ifndef _WIN32
            a.load64_rsp(RDI, 64);
            a.load64_rsp(RSI, 56);
#endif
            a.load64_rsp(R11, 48);
            a.test_rr(RAX, RAX);
            emit_return_if(CC_NE, H);
            a.mov_ri32(R8, 64);
            a.bind_label(l_ok);
        }
        // 逐条发射
        auto emit_cached_inst = [&](uint32_t pc, bool header) {
            Instruction inst = p->code[pc];
            Op op = (Op)i_op(inst);
            int A = i_a(inst), Bv = i_b(inst), C = i_c(inst);
            if (op == OP_FORLOOP_II) {
                int mA = cmreg(A), mS = cmreg(A + 1), mP = cmreg(A + 2), mB = cmreg(Bv);
                int l_le = a.new_label(), l_run = a.new_label();
                int l_exit = header ? add_bail_stub(exit_target, vb[0]) : a.new_label();
                a.test_rr(mP, mP);
                a.jcc_label(CC_LE, l_le);
                a.alu_rr(0x39, mA, mS);
                a.jcc_label(CC_GE, l_exit);
                a.jmp_label(l_run);
                a.bind_label(l_le);
                a.alu_rr(0x39, mA, mS);
                a.jcc_label(CC_LE, l_exit);
                a.bind_label(l_run);
                a.lea_rr(RAX, mA, mP);
                if (!(header && forloop_invariant))
                    emit_fits48(RAX, H);
                a.mov_rr(mB, mA);
                a.mov_rr(mA, RAX);
                if (!header) {
                    emit_jmp_pc(pc + 2);
                    a.bind_label(l_exit);
                }
                return;
            }
            if (op == OP_FORITER_STR) {
                int l_bail = add_bail_stub(pc, vb[0]);
                int l_exit = add_bail_stub(exit_target, vb[0]);
                int mB = cmreg(Bv);
                if (mB >= 0) {
                    a.jmp_label(l_bail);
                } else {
                    a.load64(RAX, RSI, A * 8);
                    a.mov_rr(R10, RAX);
                    a.shr_ri8(R10, 48);
                    a.cmp_ri32(R10, 0x7FFC);
                    a.jcc_label(CC_NE, l_bail);
                    a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
                    a.alu_rr(0x21, RAX, R10);
                    a.load8z(R10, RAX, (int32_t)offsetof(GCObject, tt));
                    a.cmp_ri32(R10, T_ITER);
                    a.jcc_label(CC_NE, l_bail);
                    a.load64(RCX, RAX, (int32_t)offsetof(Iter, src));
                    a.mov_rr(R10, RCX);
                    a.shr_ri8(R10, 48);
                    a.cmp_ri32(R10, 0x7FFC);
                    a.jcc_label(CC_NE, l_bail);
                    a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
                    a.alu_rr(0x21, RCX, R10);
                    a.load8z(R10, RCX, (int32_t)offsetof(GCObject, tt));
                    a.cmp_ri32(R10, T_STR);
                    a.jcc_label(CC_NE, l_bail);
                    a.load16z(R10, RCX, (int32_t)offsetof(GCObject, marked));
                    a.and_ri32(R10, (int32_t)mm::OBJ_ASCII);
                    a.jcc_label(CC_E, l_bail);
                    a.load64(RDX, RAX, (int32_t)offsetof(Iter, pos));
                    a.load32(R9, RCX, (int32_t)offsetof(Str, len));
                    a.alu_rr(0x39, RDX, R9);
                    a.jcc_label(CC_AE, l_exit);
                    a.lea_ri(R9, RCX, (int32_t)offsetof(Str, data));
                    a.load8z_idx(R9, R9, RDX);
                    a.load64_rsp(R10, 32);
                    a.lea_ri(R10, R10, (int32_t)offsetof(VM, small_char_strs));
                    a.load64_idx(R9, R10, R9);
                    a.alu_rr(0x85, R9, R9); // test R9, R9
                    a.jcc_label(CC_E, l_bail);
                    a.mov_ri64(R10, 0x7FFC000000000000ull);
                    a.alu_rr(0x09, R9, R10);
                    a.inc_r(RDX);
                    a.store64(RAX, (int32_t)offsetof(Iter, pos), RDX);
                    a.store64(RSI, Bv * 8, R9);
                }
                if (pc == H) {
                    int l_cont = a.new_label();
                    a.jmp_label(l_cont);
                    a.bind_label(l_cont);
                    pc += 1;
                }
                return;
            }
            if (op == OP_FORITER_BYTES) {
                int l_bail = add_bail_stub(pc, vb[0]);
                int l_exit = add_bail_stub(exit_target, vb[0]);
                a.load64(RAX, RSI, A * 8);
                a.mov_rr(R10, RAX);
                a.shr_ri8(R10, 48);
                a.cmp_ri32(R10, 0x7FFC);
                a.jcc_label(CC_NE, l_bail);
                a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
                a.alu_rr(0x21, RAX, R10);
                a.load8z(R10, RAX, (int32_t)offsetof(GCObject, tt));
                a.cmp_ri32(R10, T_ITER);
                a.jcc_label(CC_NE, l_bail);
                a.load64(RCX, RAX, (int32_t)offsetof(Iter, src));
                a.mov_rr(R10, RCX);
                a.shr_ri8(R10, 48);
                a.cmp_ri32(R10, 0x7FFC);
                a.jcc_label(CC_NE, l_bail);
                a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
                a.alu_rr(0x21, RCX, R10);
                a.load8z(R10, RCX, (int32_t)offsetof(GCObject, tt));
                a.cmp_ri32(R10, T_BYTES);
                a.jcc_label(CC_NE, l_bail);
                a.load64(RDX, RAX, (int32_t)offsetof(Iter, pos));
                a.load32(R9, RCX, (int32_t)offsetof(Bytes, len));
                a.alu_rr(0x39, RDX, R9);
                a.jcc_label(CC_AE, l_exit);
                a.lea_ri(R9, RCX, (int32_t)offsetof(Bytes, data));
                a.load8z_idx(R9, R9, RDX);
                int mB = cmreg(Bv);
                if (mB >= 0) {
                    if (c_is_dbl(Bv)) {
                        a.jmp_label(l_bail);
                    } else {
                        a.inc_r(RDX);
                        a.store64(RAX, (int32_t)offsetof(Iter, pos), RDX);
                        a.mov_rr(mB, R9);
                    }
                } else {
                    a.inc_r(RDX);
                    a.store64(RAX, (int32_t)offsetof(Iter, pos), RDX);
                    a.mov_ri64(R10, TAG_INT48);
                    a.alu_rr(0x09, R9, R10);
                    a.store64(RSI, Bv * 8, R9);
                }
                if (pc == H) {
                    int l_cont = a.new_label();
                    a.jmp_label(l_cont);
                    a.bind_label(l_cont);
                    pc += 1;
                }
                return;
            }
            if (op == OP_FORLOOP_LIST || op == OP_FORLOOP_TUPLE || op == OP_FORITER_LIST || op == OP_FORITER_TUPLE) {
                bool is_list = (op == OP_FORLOOP_LIST || op == OP_FORITER_LIST);
                int l_bail = add_bail_stub(pc, vb[0]);
                int l_exit = add_bail_stub(exit_target, vb[0]);
                a.load64(RAX, RSI, A * 8);
                a.mov_rr(R10, RAX);
                a.shr_ri8(R10, 48);
                a.cmp_ri32(R10, 0x7FFC);
                a.jcc_label(CC_NE, l_bail);
                a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
                a.alu_rr(0x21, RAX, R10);
                a.load8z(R10, RAX, (int32_t)offsetof(GCObject, tt));
                a.cmp_ri32(R10, T_ITER);
                a.jcc_label(CC_NE, l_bail);
                a.load64(RCX, RAX, (int32_t)offsetof(Iter, src));
                a.mov_rr(R10, RCX);
                a.shr_ri8(R10, 48);
                a.cmp_ri32(R10, 0x7FFC);
                a.jcc_label(CC_NE, l_bail);
                a.mov_ri64(R10, 0x0000FFFFFFFFFFFFull);
                a.alu_rr(0x21, RCX, R10);
                a.load8z(R10, RCX, (int32_t)offsetof(GCObject, tt));
                a.cmp_ri32(R10, is_list ? T_LIST : T_TUPLE);
                a.jcc_label(CC_NE, l_bail);
                a.load64(RDX, RAX, (int32_t)offsetof(Iter, pos));
                a.load32(R9, RCX, is_list ? (int32_t)offsetof(List, size) : (int32_t)offsetof(Tuple, len));
                a.alu_rr(0x39, RDX, R9);
                a.jcc_label(CC_AE, l_exit);
                if (is_list)
                    a.load64(R9, RCX, (int32_t)offsetof(List, items));
                else
                    a.lea_ri(R9, RCX, (int32_t)offsetof(Tuple, items));
                a.load64_idx(R9, R9, RDX);
                int mB = cmreg(Bv);
                if (mB >= 0) {
                    a.mov_rr(R10, R9);
                    a.shr_ri8(R10, 48);
                    if (c_is_dbl(Bv)) {
                        int l_dbl_ok = a.new_label();
                        a.cmp_ri32(R10, 0x7FF9);
                        a.jcc_label(CC_B, l_dbl_ok);
                        a.cmp_ri32(R10, 0x8000);
                        a.jcc_label(CC_AE, l_dbl_ok);
                        a.jmp_label(l_bail);
                        a.bind_label(l_dbl_ok);
                        a.inc_r(RDX);
                        a.store64(RAX, (int32_t)offsetof(Iter, pos), RDX);
                        a.movq_xmm_r64(mB, R9);
                    } else {
                        a.cmp_ri32(R10, 0x7FFD);
                        a.jcc_label(CC_NE, l_bail);
                        a.inc_r(RDX);
                        a.store64(RAX, (int32_t)offsetof(Iter, pos), RDX);
                        a.shl_ri8(R9, 16);
                        a.sar_ri8(R9, 16);
                        a.mov_rr(mB, R9);
                    }
                } else {
                    a.inc_r(RDX);
                    a.store64(RAX, (int32_t)offsetof(Iter, pos), RDX);
                    a.store64(RSI, Bv * 8, R9);
                }
                return;
            }
            if (c_fcmp(op)) {
                int mA = cmreg(A), mB = cmreg(Bv);
                if (c_is_dbl(A) || c_is_dbl(Bv)) {
                    if (c_is_dbl(A))
                        a.movsd_xx(XMM0, mA);
                    else
                        a.cvtsi2sd(XMM0, mA);
                    if (c_is_dbl(Bv))
                        a.movsd_xx(XMM1, mB);
                    else
                        a.cvtsi2sd(XMM1, mB);
                    a.ucomisd(XMM0, XMM1);
                    if (header) {
                        int l_false = add_bail_stub(exit_target, vb[0], C, 2);
                        if (op == OP_FCMPNE) {
                            int l_true = a.new_label();
                            a.jcc_label(CC_P, l_true);
                            a.jcc_label(CC_E, l_false);
                            a.bind_label(l_true);
                        } else {
                            a.jcc_label(CC_P, l_false);
                            int ucc = (op == OP_FCMPEQ) ? CC_E
                                      : (op == OP_FCMPLT) ? CC_B
                                      : (op == OP_FCMPLE) ? CC_BE
                                      : (op == OP_FCMPGT) ? CC_A
                                                          : CC_AE;
                            a.jcc_label(ucc ^ 1, l_false);
                        }
                    } else {
                        int l_false = a.new_label();
                        if (op == OP_FCMPNE) {
                            emit_jcc_pc(CC_P, pc + 2);
                            emit_jcc_pc(CC_NE, pc + 2);
                        } else {
                            a.jcc_label(CC_P, l_false);
                            int ucc = (op == OP_FCMPEQ) ? CC_E
                                      : (op == OP_FCMPLT) ? CC_B
                                      : (op == OP_FCMPLE) ? CC_BE
                                      : (op == OP_FCMPGT) ? CC_A
                                                          : CC_AE;
                            emit_jcc_pc(ucc, pc + 2);
                        }
                        a.bind_label(l_false);
                        c_store_single(C, 2);
                    }
                    return;
                }
                a.alu_rr(0x39, mA, mB);
                int cc = (op == OP_FCMPLT) ? CC_L
                         : (op == OP_FCMPLE) ? CC_LE
                         : (op == OP_FCMPGT) ? CC_G
                         : (op == OP_FCMPGE) ? CC_GE
                         : (op == OP_FCMPEQ) ? CC_E
                                              : CC_NE;
                if (header) {
                    // 真：落入 body；假：写 V_FALSE 后退出
                    int l_false = add_bail_stub(exit_target, vb[0], C, 2);
                    a.jcc_label(cc ^ 1, l_false);
                } else {
                    emit_jcc_pc(cc, pc + 2);
                    c_store_single(C, 2); // V_FALSE
                }
                return;
            }
            if (c_int_binop(op)) {
                bool isk = c_kop(op);
                int mA = cmreg(A), mB = cmreg(Bv);
                if (c_is_dbl(A) || op == OP_DIV || op == OP_DIVK) {
                    if (c_is_dbl(Bv))
                        a.movsd_xx(XMM0, mB);
                    else
                        a.cvtsi2sd(XMM0, mB);
                    if (isk) {
                        uint32_t kx = (uint32_t)C | ((uint32_t)i_k(inst) << 8);
                        int64_t ikv = 0;
                        Value dkv = 0;
                        if (k_dbl(p, kx, &dkv)) {
                            a.mov_ri64_opt(RAX, (uint64_t)dkv);
                            a.movq_xmm_r64(XMM1, RAX);
                        } else if (k_int(p, kx, &ikv)) {
                            a.mov_ri64_opt(RAX, (uint64_t)ikv);
                            a.cvtsi2sd(XMM1, RAX);
                        }
                    } else {
                        int mC = cmreg(C);
                        if (c_is_dbl(C))
                            a.movsd_xx(XMM1, mC);
                        else
                            a.cvtsi2sd(XMM1, mC);
                    }
                    if (op == OP_ADD || op == OP_ADDK)
                        a.addsd(XMM0, XMM1);
                    else if (op == OP_SUB || op == OP_SUBK)
                        a.subsd(XMM0, XMM1);
                    else if (op == OP_MUL || op == OP_MULK)
                        a.mulsd(XMM0, XMM1);
                    else if (op == OP_DIV || op == OP_DIVK) {
                        a.movq_r64_xmm(RAX, XMM1);
                        a.shl_ri8(RAX, 1);
                        a.test_rr(RAX, RAX);
                        emit_return_if(CC_E, pc);
                        a.divsd(XMM0, XMM1);
                    }
                    a.movsd_xx(mA, XMM0);
                    return;
                }
                int64_t kv = 0;
                if (isk) {
                    uint32_t kx = (uint32_t)C | ((uint32_t)i_k(inst) << 8);
                    (void)k_int(p, kx, &kv);
                }
                int mC = isk ? -1 : cmreg(C);
                // 无溢出且 mA == mB 的位运算/常量右移可就地执行
                if (mA == mB) {
                    if (op == OP_BAND || op == OP_BANDK) {
                        if (isk) {
                            if (kv >= INT32_MIN && kv <= INT32_MAX)
                                a.alu_ri32(4, mA, (int32_t)kv);
                            else {
                                a.mov_ri64_opt(RCX, (uint64_t)kv);
                                a.alu_rr(0x21, mA, RCX);
                            }
                        } else {
                            a.alu_rr(0x21, mA, mC);
                        }
                        return;
                    }
                    if (op == OP_BOR || op == OP_BORK) {
                        if (isk) {
                            if (kv >= INT32_MIN && kv <= INT32_MAX)
                                a.alu_ri32(1, mA, (int32_t)kv);
                            else {
                                a.mov_ri64_opt(RCX, (uint64_t)kv);
                                a.alu_rr(0x09, mA, RCX);
                            }
                        } else {
                            a.alu_rr(0x09, mA, mC);
                        }
                        return;
                    }
                    if (op == OP_BXOR || op == OP_BXORK) {
                        if (isk) {
                            if (kv >= INT32_MIN && kv <= INT32_MAX)
                                a.alu_ri32(6, mA, (int32_t)kv);
                            else {
                                a.mov_ri64_opt(RCX, (uint64_t)kv);
                                a.alu_rr(0x31, mA, RCX);
                            }
                        } else {
                            a.alu_rr(0x31, mA, mC);
                        }
                        return;
                    }
                    if (op == OP_SHRK) {
                        a.sar_ri8(mA, (uint8_t)kv);
                        return;
                    }
                }
                if (op == OP_ADD && !isk) {
                    a.lea_rr(RAX, mB, mC);
                    emit_fits48(RAX, pc);
                    a.mov_rr(mA, RAX);
                    return;
                }
                if (op == OP_ADDK && isk && kv >= INT32_MIN && kv <= INT32_MAX) {
                    a.lea_ri(RAX, mB, (int32_t)kv);
                    emit_fits48(RAX, pc);
                    a.mov_rr(mA, RAX);
                    return;
                }
                a.mov_rr(RAX, mB);
                if (op == OP_ADD || op == OP_ADDK) {
                    if (isk) {
                        if (kv >= INT32_MIN && kv <= INT32_MAX)
                            a.alu_ri32(0, RAX, (int32_t)kv);
                        else {
                            a.mov_ri64_opt(RCX, (uint64_t)kv);
                            a.alu_rr(0x01, RAX, RCX);
                        }
                    } else {
                        a.alu_rr(0x01, RAX, mC);
                    }
                    emit_fits48(RAX, pc);
                } else if (op == OP_SUB || op == OP_SUBK) {
                    if (isk) {
                        if (kv >= INT32_MIN && kv <= INT32_MAX)
                            a.alu_ri32(5, RAX, (int32_t)kv);
                        else {
                            a.mov_ri64_opt(RCX, (uint64_t)kv);
                            a.alu_rr(0x29, RAX, RCX);
                        }
                    } else {
                        a.alu_rr(0x29, RAX, mC);
                    }
                    emit_fits48(RAX, pc);
                } else if (op == OP_MUL || op == OP_MULK) {
                    if (isk) {
                        if (kv >= INT32_MIN && kv <= INT32_MAX) {
                            a.imul_ri32(RAX, RAX, (int32_t)kv);
                        } else {
                            a.mov_ri64_opt(RCX, (uint64_t)kv);
                            a.imul_rr(RAX, RCX);
                        }
                    } else {
                        a.imul_rr(RAX, mC);
                    }
                    emit_return_if(CC_O, pc);
                    emit_fits48(RAX, pc);
                } else if (op == OP_BAND || op == OP_BANDK) {
                    if (isk) {
                        if (kv >= INT32_MIN && kv <= INT32_MAX)
                            a.alu_ri32(4, RAX, (int32_t)kv);
                        else {
                            a.mov_ri64_opt(RCX, (uint64_t)kv);
                            a.alu_rr(0x21, RAX, RCX);
                        }
                    } else {
                        a.alu_rr(0x21, RAX, mC);
                    }
                } else if (op == OP_BOR || op == OP_BORK) {
                    if (isk) {
                        if (kv >= INT32_MIN && kv <= INT32_MAX)
                            a.alu_ri32(1, RAX, (int32_t)kv);
                        else {
                            a.mov_ri64_opt(RCX, (uint64_t)kv);
                            a.alu_rr(0x09, RAX, RCX);
                        }
                    } else {
                        a.alu_rr(0x09, RAX, mC);
                    }
                } else if (op == OP_BXOR || op == OP_BXORK) {
                    if (isk) {
                        if (kv >= INT32_MIN && kv <= INT32_MAX)
                            a.alu_ri32(6, RAX, (int32_t)kv);
                        else {
                            a.mov_ri64_opt(RCX, (uint64_t)kv);
                            a.alu_rr(0x31, RAX, RCX);
                        }
                    } else {
                        a.alu_rr(0x31, RAX, mC);
                    }
                } else if (op == OP_SHL || op == OP_SHLK) {
                    a.cmp_ri32(RAX, 0);
                    emit_return_if(CC_L, pc);
                    a.mov_rr(R9, RAX);
                    if (isk) {
                        a.shl_ri8(RAX, (uint8_t)kv);
                        emit_fits48(RAX, pc);
                        a.mov_rr(R10, RAX);
                        a.shr_ri8(R10, (uint8_t)kv);
                    } else {
                        a.cmp_ri32(mC, 0);
                        emit_return_if(CC_L, pc);
                        a.cmp_ri32(mC, 48);
                        emit_return_if(CC_GE, pc);
                        a.mov_rr(RCX, mC);
                        a.shl_cl(RAX);
                        emit_fits48(RAX, pc);
                        a.mov_rr(R10, RAX);
                        a.shr_cl(R10);
                    }
                    a.alu_rr(0x39, R10, R9);
                    emit_return_if(CC_NE, pc);
                } else if (op == OP_SHR || op == OP_SHRK) {
                    if (isk) {
                        a.sar_ri8(RAX, (uint8_t)kv);
                    } else {
                        a.cmp_ri32(mC, 0);
                        emit_return_if(CC_L, pc);
                        a.cmp_ri32(mC, 48);
                        emit_return_if(CC_GE, pc);
                        a.mov_rr(RCX, mC);
                        a.sar_cl(RAX);
                    }
                } else if (op == OP_IDIV || op == OP_MOD) {
                    a.test_rr(mC, mC);
                    emit_return_if(CC_E, pc);
                    a.cqo();
                    a.idiv_r(mC);
                    int l_skip = a.new_label();
                    a.test_rr(RDX, RDX);
                    a.jcc_label(CC_E, l_skip);
                    a.mov_rr(R10, RDX);
                    a.alu_rr(0x31, R10, mC);
                    a.jcc_label(CC_NS, l_skip);
                    if (op == OP_IDIV)
                        a.dec_r(RAX);
                    else
                        a.alu_rr(0x01, RDX, mC);
                    a.bind_label(l_skip);
                    if (op == OP_IDIV)
                        emit_fits48(RAX, pc);
                    else
                        a.mov_rr(RAX, RDX);
                } else if (op == OP_IDIVK || op == OP_MODK) {
                    if (kv > 0 && (kv & (kv - 1)) == 0) {
                        if (op == OP_IDIVK) {
                            int shift = std::countr_zero((uint64_t)kv);
                            if (shift > 0)
                                a.sar_ri8(RAX, (uint8_t)shift);
                        } else {
                            int64_t mask = kv - 1;
                            if (mask <= INT32_MAX)
                                a.alu_ri32(4, RAX, (int32_t)mask);
                            else {
                                a.mov_ri64_opt(RCX, (uint64_t)mask);
                                a.alu_rr(0x21, RAX, RCX);
                            }
                        }
                    } else {
                        if (kv >= INT32_MIN && kv <= INT32_MAX)
                            a.mov_ri32_sext(RCX, (int32_t)kv);
                        else
                            a.mov_ri64(RCX, (uint64_t)kv);
                        a.cqo();
                        a.idiv_r(RCX);
                        int l_skip = a.new_label();
                        a.test_rr(RDX, RDX);
                        if (kv > 0)
                            a.jcc_label(CC_NS, l_skip);
                        else
                            a.jcc_label(CC_LE, l_skip);
                        if (op == OP_IDIVK)
                            a.dec_r(RAX);
                        else
                            a.alu_rr(0x01, RDX, RCX);
                        a.bind_label(l_skip);
                        if (op == OP_IDIVK)
                            emit_fits48(RAX, pc);
                        else
                            a.mov_rr(RAX, RDX);
                    }
                }
                a.mov_rr(mA, RAX);
                return;
            }
            if (c_cmp(op)) {
                bool isk = c_kop(op);
                int mB = cmreg(Bv);
                int64_t kv = 0;
                Value dv = 0;
                bool k_is_dbl = false;
                if (isk) {
                    uint32_t kx = (uint32_t)C | ((uint32_t)i_k(inst) << 8);
                    if (!k_int(p, kx, &kv))
                        k_is_dbl = k_dbl(p, kx, &dv);
                }
                if (c_is_dbl(Bv) || k_is_dbl || (!isk && c_is_dbl(C))) {
                    if (c_is_dbl(Bv))
                        a.movsd_xx(XMM0, mB);
                    else
                        a.cvtsi2sd(XMM0, mB);
                    if (isk) {
                        if (k_is_dbl) {
                            a.mov_ri64_opt(RAX, (uint64_t)dv);
                            a.movq_xmm_r64(XMM1, RAX);
                        } else {
                            a.mov_ri64_opt(RAX, (uint64_t)kv);
                            a.cvtsi2sd(XMM1, RAX);
                        }
                    } else {
                        int mC = cmreg(C);
                        if (c_is_dbl(C))
                            a.movsd_xx(XMM1, mC);
                        else
                            a.cvtsi2sd(XMM1, mC);
                    }
                    if (op == OP_ISNE || op == OP_ISNEK) {
                        a.mov_al_imm(1);
                        a.ucomisd(XMM0, XMM1);
                        int l_done = a.new_label();
                        a.jcc_label(CC_P, l_done);
                        a.setcc_al(CC_NE);
                        a.bind_label(l_done);
                    } else {
                        a.mov_ri32(RAX, 0);
                        a.ucomisd(XMM0, XMM1);
                        int l_done = a.new_label();
                        a.jcc_label(CC_P, l_done);
                        int ucc = (op == OP_ISEQ || op == OP_ISEQK) ? CC_E
                                  : (op == OP_ISLT || op == OP_ISLTK) ? CC_B
                                  : (op == OP_ISLE || op == OP_ISLEK) ? CC_BE
                                  : (op == OP_ISGT || op == OP_ISGTK) ? CC_A
                                                                      : CC_AE;
                        a.setcc_al(ucc);
                        a.bind_label(l_done);
                    }
                    a.movzx_eax_al();
                    a.mov_ri64(R9, V_FALSE);
                    a.alu_rr(0x29, R9, RAX);
                    a.store64(RSI, A * 8, R9);
                    return;
                }
                if (isk) {
                    if (kv >= INT32_MIN && kv <= INT32_MAX)
                        a.cmp_ri32(mB, (int32_t)kv);
                    else {
                        a.mov_ri64(RCX, (uint64_t)kv);
                        a.alu_rr(0x39, mB, RCX);
                    }
                } else {
                    a.alu_rr(0x39, mB, cmreg(C));
                }
                int cc = (op == OP_ISEQ || op == OP_ISEQK)   ? CC_E
                         : (op == OP_ISNE || op == OP_ISNEK) ? CC_NE
                         : (op == OP_ISLT || op == OP_ISLTK) ? CC_L
                         : (op == OP_ISLE || op == OP_ISLEK) ? CC_LE
                         : (op == OP_ISGT || op == OP_ISGTK) ? CC_G
                                                             : CC_GE;
                c_store_cmp_bool(A, cc);
                return;
            }
            switch (op) {
            case OP_LOADI: {
                int m = cmreg(A);
                if (m >= 0 && c_is_dbl(A)) {
                    a.mov_ri64_opt(RAX, (uint64_t)(int64_t)i_sbx(inst));
                    a.cvtsi2sd(m, RAX);
                } else if (m >= 0) {
                    a.mov_ri64_opt(m, (uint64_t)(int64_t)i_sbx(inst));
                } else {
                    a.mov_ri64_opt(R9, (uint64_t)v_int48((int64_t)i_sbx(inst)));
                    a.store64(RSI, A * 8, R9);
                }
                break;
            }
            case OP_LOADK: {
                int m = cmreg(A);
                int64_t kv = 0;
                Value dv = 0;
                if (k_dbl(p, i_bx(inst), &dv)) {
                    if (m >= 0 && c_is_dbl(A)) {
                        a.mov_ri64_opt(RAX, (uint64_t)dv);
                        a.movq_xmm_r64(m, RAX);
                    } else {
                        a.mov_ri64_opt(R9, (uint64_t)dv);
                        a.store64(RSI, A * 8, R9);
                    }
                } else if (k_int(p, i_bx(inst), &kv)) {
                    if (m >= 0 && c_is_dbl(A)) {
                        a.mov_ri64_opt(RAX, (uint64_t)kv);
                        a.cvtsi2sd(m, RAX);
                    } else if (m >= 0) {
                        a.mov_ri64_opt(m, (uint64_t)kv);
                    } else {
                        a.mov_ri64_opt(R9, (uint64_t)p->k[i_bx(inst)]);
                        a.store64(RSI, A * 8, R9);
                    }
                }
                break;
            }
            case OP_NEG: {
                int mA = cmreg(A), mB = cmreg(Bv);
                if (c_is_dbl(A)) {
                    if (c_is_dbl(Bv))
                        a.movsd_xx(mA, mB);
                    else
                        a.cvtsi2sd(mA, mB);
                    if (!i_k(inst)) {
                        a.movq_r64_xmm(RAX, mA);
                        a.mov_ri64(RCX, 0x8000000000000000ull);
                        a.alu_rr(0x31, RAX, RCX);
                        a.movq_xmm_r64(mA, RAX);
                    }
                } else if (i_k(inst)) {
                    if (mA != mB)
                        a.mov_rr(mA, mB);
                } else {
                    a.mov_rr(RAX, mB);
                    a.neg_r(RAX);
                    emit_fits48(RAX, pc);
                    a.mov_rr(mA, RAX);
                }
                break;
            }
            case OP_BNOT: {
                int mA = cmreg(A), mB = cmreg(Bv);
                if (mA != mB)
                    a.mov_rr(mA, mB);
                a.not_r(mA);
                break;
            }
            case OP_NOT: {
                int mB = cmreg(Bv);
                if (mB >= 0 && c_is_dbl(Bv)) {
                    a.movq_r64_xmm(RAX, mB);
                    a.shl_ri8(RAX, 1);
                    a.test_rr(RAX, RAX);
                } else if (mB >= 0) {
                    a.test_rr(mB, mB);
                } else {
                    emit_truthy_al(Bv, pc);
                    a.test_al_al();
                }
                c_store_cmp_bool(A, CC_E);
                break;
            }
            case OP_CONCAT: {
                if (!i_k(inst) || Bv > C) {
                    emit_return_pc(pc);
                    break;
                }
                int m0 = cmreg(Bv);
                if (m0 < 0) {
                    emit_return_pc(pc);
                    break;
                }
                a.mov_rr(RAX, m0);
                for (int r = Bv + 1; r <= C; r++) {
                    int mr = cmreg(r);
                    if (mr < 0) {
                        emit_return_pc(pc);
                        break;
                    }
                    a.alu_rr(0x01, RAX, mr);
                }
                emit_fits48(RAX, pc);
                a.mov_rr(cmreg(A), RAX);
                break;
            }
            case OP_MOVE: {
                int mA = cmreg(A), mB = cmreg(Bv);
                if (mA >= 0 && mB >= 0) {
                    if (c_is_dbl(A)) {
                        if (c_is_dbl(Bv)) {
                            if (mA != mB)
                                a.movsd_xx(mA, mB);
                        } else {
                            a.cvtsi2sd(mA, mB);
                        }
                    } else if (mA != mB) {
                        a.mov_rr(mA, mB);
                    }
                } else {
                    emit_return_pc(pc);
                }
                break;
            }
            case OP_LOADTRUE:
                c_store_single(A, i_k(inst) ? 2 : 1); // k=0 True / k=1 False
                break;
            case OP_LOADNIL: {
                int cnt = Bv ? Bv : 1;
                a.mov_ri64(R9, TAG_SINGLE);
                for (int i = 0; i < cnt; i++)
                    a.store64(RSI, (A + i) * 8, R9);
                break;
            }
            case OP_ADDI:
            case OP_SUBI:
            case OP_MULI:
            case OP_IADDI:
            case OP_ISUBI:
            case OP_IMULI: {
                int mA = cmreg(A);
                int32_t imm = (int32_t)i_sbx(inst);
                if (op == OP_ADDI || op == OP_IADDI)
                    a.lea_ri(RAX, mA, imm);
                else if (op == OP_SUBI || op == OP_ISUBI)
                    a.lea_ri(RAX, mA, -imm);
                else {
                    a.mov_rr(RAX, mA);
                    a.imul_ri32(RAX, RAX, imm);
                    emit_return_if(CC_O, pc);
                }
                emit_fits48(RAX, pc);
                a.mov_rr(mA, RAX);
                break;
            }
            case OP_JMP: {
                int64_t tgt = (int64_t)pc + 1 + i_sj(inst);
                emit_jmp_pc((uint32_t)tgt);
                break;
            }
            case OP_JMPF:
            case OP_JMPT: {
                int64_t tgt = (int64_t)pc + 1 + i_sbx(inst);
                int m = cmreg(A);
                if (m >= 0 && c_is_dbl(A)) {
                    a.xorpd(XMM0, XMM0);
                    a.ucomisd(m, XMM0);
                    if (op == OP_JMPF) {
                        int l_skip = a.new_label();
                        a.jcc_label(CC_P, l_skip);
                        emit_jcc_pc(CC_E, (uint32_t)tgt);
                        a.bind_label(l_skip);
                    } else {
                        emit_jcc_pc(CC_P, (uint32_t)tgt);
                        emit_jcc_pc(CC_NE, (uint32_t)tgt);
                    }
                } else if (m >= 0) {
                    a.test_rr(m, m);
                    emit_jcc_pc(op == OP_JMPF ? CC_E : CC_NE, (uint32_t)tgt);
                } else {
                    emit_truthy_al(A, pc);
                    a.test_al_al();
                    emit_jcc_pc(op == OP_JMPF ? CC_E : CC_NE, (uint32_t)tgt);
                }
                break;
            }
            case OP_GETGLOBAL:
                emit_getglobal(pc, A, i_bx(inst), 32, 104, true);
                break;
            default:
                emit_return_pc(pc);
                break;
            }
        };
        if (head_general) {
            for (uint32_t pc = H; pc < B; pc++) {
                if (pc != H)
                    a.bind_label(pc_label[pc - H]);
                cur_valid = vb[pc - H];
                emit_cached_inst(pc, false);
            }
        } else {
            // H 指令（头部条件不成立直接退出，成立落入 H+2 body）
            cur_valid = vb[0];
            emit_cached_inst(H, true);
            if (H + 2 < B)
                a.bind_label(pc_label[2]);
            for (uint32_t pc = H + 2; pc < B; pc++) {
                if (pc != H + 2)
                    a.bind_label(pc_label[pc - H]);
                cur_valid = vb[pc - H];
                emit_cached_inst(pc, false);
            }
        }
        // 回边 JMP -> H（不写回，跳头标签）
        a.bind_label(pc_label[B - H]);
        cur_valid = vb[B - H];
        a.jmp_label(pc_label[0]);
        // 右端（不可达，占位）
        a.bind_label(pc_label[end_pc - H]);
        cur_valid = vb[B - H];
        emit_return_pc(end_pc);
        // 入口校验失败：不写回，直接返回 H
        a.bind_label(entry_fail);
        emit_return_pc_raw(H);
        // bail/退出桩（冷路径集中放置）
        for (const BailStub &st : bail_stubs) {
            a.bind_label(st.label);
            if (st.store_reg >= 0)
                c_store_single(st.store_reg, st.store_val);
            emit_flush_mask(st.mask);
            a.mov_ri32(RAX, st.pc);
            a.jmp_label(epilogue);
        }
        // epilogue
        a.bind_label(epilogue);
        a.add_rsp(120);
        a.pop(R15);
        a.pop(R14);
        a.pop(R13);
        a.pop(R12);
        a.pop(RDI);
        a.pop(RSI);
        a.pop(RBP);
        a.pop(RBX);
        a.ret();
        if (!a.resolve())
            return nullptr;
        size_t sz = a.c.size();
        JitSlab *slab = nullptr;
        uint8_t *mem = arena_publish(a.c.data(), sz, &slab);
        if (!mem)
            return nullptr;
        ProtoJit *pj = (ProtoJit *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, sizeof(ProtoJit));
        if (!pj) {
            arena_release(slab);
            slab = nullptr;
            return nullptr;
        }
        *pj = ProtoJit{};
        pj->entry_pc = H;
        pj->end_pc = end_pc;
        pj->backedge_pc = B;
        pj->full_loop = true;
        pj->code = mem;
        pj->code_size = sz;
        pj->slab = slab;
        if (jit_debug())
            fprintf(stderr, "[jit] cached OK entry=%u end=%u bytes=%zu cache_n=%d proto=%s\n", H, end_pc, sz, cache_n,
                    p->name ? p->name->data : "?");
        return pj;
    }

    ProtoJit *compile(VM &vm) {
        {
            jit::JitCompiledOut ir_out;
            if (jit::jit_ir_compile_loop(vm, p, sample_base, H, B, jit_arena_publish_cb, nullptr, &ir_out)) {
                ProtoJit *pj = (ProtoJit *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, sizeof(ProtoJit));
                if (!pj) {
                    arena_release((JitSlab *)ir_out.slab);
                    return nullptr;
                }
                *pj = ProtoJit{};
                pj->entry_pc = H;
                pj->end_pc = B + 1;
                pj->backedge_pc = B;
                pj->full_loop = true;
                pj->code = ir_out.code;
                pj->code_size = ir_out.code_size;
                pj->slab = (JitSlab *)ir_out.slab;
                pj->uses_type_epoch = ir_out.uses_type_epoch;
                pj->dep_type_epoch = vm.type_dict_epoch;
                pj->uses_builtins_epoch = ir_out.uses_builtins_epoch;
                pj->dep_builtins_epoch = vm.builtins ? vm.builtins->version : vm.builtins_epoch;
                pj->uses_young_ic = ir_out.uses_young_ic;
                pj->dep_young_epoch = vm.ic_young_epoch;
                pj->uses_old_ic = ir_out.uses_old_ic;
                pj->dep_addr_epoch = vm.ic_addr_epoch;
                if (!ir_out.guard_exits.empty()) {
                    pj->num_exits = (uint32_t)ir_out.guard_exits.size();
                    pj->exits = (GuardExit *)vm.alloc_fn(vm.alloc_ud, nullptr, 0,
                                                         sizeof(GuardExit) * pj->num_exits);
                    if (pj->exits) {
                        for (uint32_t ei = 0; ei < pj->num_exits; ei++) {
                            pj->exits[ei] = GuardExit{};
                            pj->exits[ei].bail_pc = ir_out.guard_exits[ei].bail_pc;
                        }
                    } else {
                        pj->num_exits = 0;
                    }
                }
                if (jit_debug())
                    fprintf(stderr, "[jit] IR OK entry=%u end=%u bytes=%zu proto=%s\n", H, B + 1, ir_out.code_size,
                            p->name ? p->name->data : "?");
                return pj;
            }
        }
        {
            JitCompiler cc;
            cc.p = p;
            cc.sample_base = sample_base;
            cc.H = H;
            cc.B = B;
            if (ProtoJit *pj = cc.compile_cached_impl(vm))
                return pj;
        }
        end_pc = B + 1;
        full = true;
        // 扫描区域：遇不支持指令截断为前缀
        for (uint32_t pc = H; pc <= B; pc++) {
            if (!supported(pc, nullptr)) {
                end_pc = pc;
                full = false;
                break;
            }
        }
        if (end_pc <= H)
            return nullptr;
        if (!full)
            return nullptr; // 前缀区域收益不稳定（每次回边只跑头几条就退回），只编译完整循环
        // 前缀模式下，如果恰好停在 B 之前且 B 是回边 JMP，仍按前缀处理；
        // 只有完整覆盖到 B（含回边）才算 full loop。
        if (!full && end_pc == B) {
            // 停在 B 自身（B 是 JMP 且 supported），不可能：B 的 JMP 总是 supported
        }
        pc_label.resize((size_t)(end_pc - H + 1));
        for (int &l : pc_label)
            l = a.new_label();
        epilogue = a.new_label();
        // prologue
        a.push(RBX);
        a.push(RBP);
        a.push(RSI);
        a.push(RDI);
        a.push(R12);
        a.push(R13);
        a.push(R14);
        a.push(R15);
        a.sub_rsp(56);
        a.mov_rr(RBX, ARG0_REG); // ctx
        a.load64(RAX, RBX, (int32_t)offsetof(JitCtx, env));
        a.store64_rsp(40, RAX);
        a.load64(RSI, RBX, (int32_t)offsetof(JitCtx, base));
        a.load64(RDI, RBX, (int32_t)offsetof(JitCtx, k));
        a.load64(R14, RBX, (int32_t)offsetof(JitCtx, breaker));
        a.load64(RBX, RBX, (int32_t)offsetof(JitCtx, vm));
        a.mov_ri64(RBP, 0x0000FFFFFFFFFFFFull);
        a.mov_ri64(R12, TAG_INT48);
        a.mov_ri64(R13, TAG_SINGLE);
        a.mov_ri32(R15, 64);
        // 收集内层回边目标，在所有循环头插入 safepoint 轮询
        std::vector<bool> is_loop_hdr((size_t)(end_pc - H), false);
        is_loop_hdr[0] = true;
        for (uint32_t pc = H; pc < end_pc; pc++) {
            Instruction inst = p->code[pc];
            Op op = (Op)i_op(inst);
            if (op == OP_JMP || op == OP_JMPF || op == OP_JMPT) {
                int64_t tgt = (op == OP_JMP) ? ((int64_t)pc + 1 + i_sj(inst)) : ((int64_t)pc + 1 + i_sbx(inst));
                if (tgt >= (int64_t)H && tgt <= (int64_t)pc)
                    is_loop_hdr[(size_t)(tgt - H)] = true;
            }
        }
        // 头标签 + 轮询
        for (uint32_t pc = H; pc < end_pc; pc++) {
            a.bind_label(pc_label[pc - H]);
            if (is_loop_hdr[pc - H])
                emit_poll(pc);
            emit_inst(pc);
        }
        // 区域右端：返回 end_pc
        a.bind_label(pc_label[end_pc - H]);
        emit_return_pc(end_pc);
        // epilogue
        a.bind_label(epilogue);
        a.add_rsp(56);
        a.pop(R15);
        a.pop(R14);
        a.pop(R13);
        a.pop(R12);
        a.pop(RDI);
        a.pop(RSI);
        a.pop(RBP);
        a.pop(RBX);
        a.ret();
        if (!a.resolve())
            return nullptr;
        size_t sz = a.c.size();
        JitSlab *slab = nullptr;
        uint8_t *mem = arena_publish(a.c.data(), sz, &slab);
        if (!mem)
            return nullptr;
        ProtoJit *pj = (ProtoJit *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, sizeof(ProtoJit));
        if (!pj) {
            arena_release(slab);
            slab = nullptr;
            return nullptr;
        }
        *pj = ProtoJit{};
        pj->entry_pc = H;
        pj->end_pc = end_pc;
        pj->backedge_pc = full ? B : 0xFFFFFFFFu;
        pj->full_loop = full;
        pj->code = mem;
        pj->code_size = sz;
        pj->slab = slab;
        return pj;
    }
};

constexpr int kMaxLoopsPerProto = 8;

struct LoopSlot {
    uint32_t entry_pc = 0;
    uint32_t backedge_pc = 0;
    uint32_t hot = 0; // bit31 = 永久放弃该循环
    uint8_t bail_streak = 0;
    uint8_t recompile_n = 0;
    ProtoJit *jit = nullptr;
};

struct ProtoJitTable {
    LoopSlot slots[kMaxLoopsPerProto];
    uint8_t count = 0;
};

LoopSlot *find_or_add_slot(ProtoJitTable *tbl, uint32_t entry_pc, uint32_t backedge_pc) {
    for (uint8_t i = 0; i < tbl->count; i++) {
        if (tbl->slots[i].entry_pc == entry_pc && tbl->slots[i].backedge_pc == backedge_pc)
            return &tbl->slots[i];
    }
    if (tbl->count >= kMaxLoopsPerProto)
        return nullptr;
    LoopSlot *s = &tbl->slots[tbl->count++];
    *s = LoopSlot{};
    s->entry_pc = entry_pc;
    s->backedge_pc = backedge_pc;
    return s;
}

ProtoJitTable *ensure_jit_table(VM &vm, Proto *p) {
    if (p->jit_data)
        return (ProtoJitTable *)p->jit_data;
    ProtoJitTable *tbl = (ProtoJitTable *)vm.alloc_fn(vm.alloc_ud, nullptr, 0, sizeof(ProtoJitTable));
    if (!tbl)
        return nullptr;
    *tbl = ProtoJitTable{};
    p->jit_data = tbl;
    return tbl;
}

uint32_t pyl_jit_exec(VM &vm, Frame *ci, Proto *p, ProtoJit *pj) {
    JitCtx ctx;
    ctx.vm = &vm;
    ctx.ci = ci;
    ctx.base = ci->base;
    ctx.k = p->k;
    ctx.proto = p;
    ctx.breaker = &vm.gc.eval_breaker;
    if (ci && ci->func && v_is_ptr(*ci->func) && v_ptr(*ci->func)->tt == T_FUNCTION) {
        Function *fn = (Function *)v_ptr(*ci->func);
        if (fn->nupvals > 0 && fn->upvals && fn->upvals[0] && fn->upvals[0]->slot) {
            Value ev = *fn->upvals[0]->slot;
            if (v_is_ptr(ev) && v_ptr(ev)->tt == T_DICT)
                ctx.env = (Dict *)v_ptr(ev);
        }
    }
    typedef uint32_t (*Fn)(JitCtx *);
    Fn fn = (Fn)(void *)pj->code;
    for (int hop = 0; hop < 64; hop++) {
        ctx.exit_id = -1;
        uint32_t next_pc = fn(&ctx);
        if (next_pc == 0xFFFFFFFEu) {
            if (ci && p && p->code)
                ci->saved_pc = p->code + pj->entry_pc + 1;
            vm.gc.oom_pending = 1;
            pyl_throw_oom(vm, sizeof(Tuple));
        }
        if (ctx.exit_id < 0 || (uint32_t)ctx.exit_id >= pj->num_exits || !pj->exits)
            return next_pc;
        GuardExit &gx = pj->exits[ctx.exit_id];
        if (!gx.code && !gx.dead && ++gx.fail_count >= 16) {
            jit::JitCompiledOut b_out;
            if (jit::jit_ir_compile_bridge(vm, p, ci ? ci->base : nullptr, gx.bail_pc, pj->entry_pc,
                                           pj->backedge_pc, jit_arena_publish_cb, nullptr, &b_out)) {
                gx.code = b_out.code;
                gx.code_size = b_out.code_size;
                gx.slab = (JitSlab *)b_out.slab;
                if (b_out.uses_type_epoch && !pj->uses_type_epoch) {
                    pj->uses_type_epoch = true;
                    pj->dep_type_epoch = vm.type_dict_epoch;
                }
                if (b_out.uses_builtins_epoch && !pj->uses_builtins_epoch) {
                    pj->uses_builtins_epoch = true;
                    pj->dep_builtins_epoch = vm.builtins ? vm.builtins->version : vm.builtins_epoch;
                }
                if (b_out.uses_young_ic && !pj->uses_young_ic) {
                    pj->uses_young_ic = true;
                    pj->dep_young_epoch = vm.ic_young_epoch;
                }
                if (b_out.uses_old_ic && !pj->uses_old_ic) {
                    pj->uses_old_ic = true;
                    pj->dep_addr_epoch = vm.ic_addr_epoch;
                }
            } else {
                gx.dead = true;
            }
        }
        if (!gx.code)
            return next_pc;
        Fn bfn = (Fn)(void *)gx.code;
        uint32_t bnext = bfn(&ctx);
        if (bnext == 0xFFFFFFFEu) {
            if (ci && p && p->code)
                ci->saved_pc = p->code + pj->entry_pc + 1;
            vm.gc.oom_pending = 1;
            pyl_throw_oom(vm, sizeof(Tuple));
        }
        if (bnext != pj->entry_pc || vm.gc.eval_breaker || pyl_jit_backedge_due(&vm))
            return bnext;
    }
    return pj->entry_pc;
}

bool pyl_jit_try_compile_with_base(VM &vm, Proto *p, uint32_t entry_pc, uint32_t backedge_pc, Value *sample_base) {
    if (!jit_enabled())
        return false;
    if (entry_pc >= p->ncode || backedge_pc >= p->ncode || entry_pc > backedge_pc)
        return false;
    // 触发点必须是回边 JMP -> entry_pc
    Instruction bi = p->code[backedge_pc];
    if (i_op(bi) != OP_JMP || (int64_t)backedge_pc + 1 + i_sj(bi) != (int64_t)entry_pc)
        return false;
    ProtoJitTable *tbl = ensure_jit_table(vm, p);
    if (!tbl)
        return false;
    LoopSlot *slot = find_or_add_slot(tbl, entry_pc, backedge_pc);
    if (!slot)
        return false;
    if (slot->jit)
        return true;
    try {
        JitCompiler jc;
        jc.p = p;
        jc.sample_base = sample_base;
        jc.H = entry_pc;
        jc.B = backedge_pc;
        ProtoJit *pj = jc.compile(vm);
        if (!pj)
            return false;
        slot->jit = pj;
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace

bool pyl_jit_try_compile(VM &vm, Proto *p, uint32_t entry_pc, uint32_t backedge_pc) {
    return pyl_jit_try_compile_with_base(vm, p, entry_pc, backedge_pc, nullptr);
}

uint32_t pyl_jit_run(VM &vm, Frame *ci, Proto *p) {
    ProtoJitTable *tbl = (ProtoJitTable *)p->jit_data;
    if (!tbl || tbl->count == 0 || !tbl->slots[0].jit)
        return 0;
    return pyl_jit_exec(vm, ci, p, tbl->slots[0].jit);
}

bool pyl_jit_try_run(VM &vm, Frame *ci, Proto *p, uint32_t entry_pc, uint32_t backedge_pc, uint32_t *next_pc) {
    if (!jit_enabled())
        return false;
    ProtoJitTable *tbl = ensure_jit_table(vm, p);
    if (!tbl)
        return false;
    LoopSlot *slot = find_or_add_slot(tbl, entry_pc, backedge_pc);
    if (!slot)
        return false;
    ProtoJit *pj = slot->jit;
    if (pj && ((pj->uses_type_epoch && pj->dep_type_epoch != vm.type_dict_epoch) ||
               (pj->uses_builtins_epoch &&
                pj->dep_builtins_epoch != (vm.builtins ? vm.builtins->version : vm.builtins_epoch)) ||
               (pj->uses_young_ic && pj->dep_young_epoch != vm.ic_young_epoch) ||
               (pj->uses_old_ic && pj->dep_addr_epoch != vm.ic_addr_epoch))) {
        if (pj->exits) {
            for (uint32_t ei = 0; ei < pj->num_exits; ei++) {
                if (pj->exits[ei].slab)
                    arena_release(pj->exits[ei].slab);
                else if (pj->exits[ei].code)
                    free_exec(pj->exits[ei].code, pj->exits[ei].code_size);
            }
            vm.alloc_fn(vm.alloc_ud, pj->exits, sizeof(GuardExit) * pj->num_exits, 0);
            pj->exits = nullptr;
            pj->num_exits = 0;
        }
        if (pj->slab) {
            arena_release(pj->slab);
            pj->slab = nullptr;
        } else if (pj->code) {
            free_exec(pj->code, pj->code_size);
        }
        pj->code = nullptr;
        vm.alloc_fn(vm.alloc_ud, pj, sizeof(ProtoJit), 0);
        pj = nullptr;
        slot->jit = nullptr;
        slot->bail_streak = 0;
        if (++slot->recompile_n >= 4)
            slot->hot |= 0x80000000u;
        else
            slot->hot = 0;
    }
    if (!pj) {
        if (slot->hot & 0x80000000u)
            return false;
        if (++slot->hot < 32u)
            return false;
        if (!pyl_jit_try_compile_with_base(vm, p, entry_pc, backedge_pc, ci ? ci->base : nullptr)) {
            if (jit_debug())
                fprintf(stderr, "[jit] compile FAIL entry=%u back=%u proto=%s\n", entry_pc, backedge_pc,
                        p->name ? p->name->data : "?");
            slot->hot |= 0x80000000u;
            uint32_t nback = 0;
            for (uint32_t i = 0; i < p->ncode; i++) {
                Instruction ins = p->code[i];
                if (i_op(ins) == OP_JMP && i_sj(ins) < 0)
                    nback++;
            }
            if (tbl->count >= nback) {
                bool all_dead = true;
                for (uint8_t i = 0; i < tbl->count; i++) {
                    if (tbl->slots[i].jit || !(tbl->slots[i].hot & 0x80000000u)) {
                        all_dead = false;
                        break;
                    }
                }
                if (all_dead)
                    p->jit_hot |= 0x80000000u;
            }
            return false;
        }
        pj = slot->jit;
        if (!pj)
            return false;
        if (jit_debug())
            fprintf(stderr, "[jit] compile OK entry=%u end=%u full=%d bytes=%zu proto=%s\n", pj->entry_pc, pj->end_pc,
                    (int)pj->full_loop, pj->code_size, p->name ? p->name->data : "?");
    }
    *next_pc = pyl_jit_exec(vm, ci, p, pj);
    if (*next_pc == entry_pc && !vm.gc.eval_breaker && !pyl_jit_backedge_due(&vm)) {
        if (++slot->bail_streak >= 16) {
            if (pj->exits) {
                for (uint32_t ei = 0; ei < pj->num_exits; ei++) {
                    if (pj->exits[ei].slab)
                        arena_release(pj->exits[ei].slab);
                    else if (pj->exits[ei].code)
                        free_exec(pj->exits[ei].code, pj->exits[ei].code_size);
                }
                vm.alloc_fn(vm.alloc_ud, pj->exits, sizeof(GuardExit) * pj->num_exits, 0);
                pj->exits = nullptr;
                pj->num_exits = 0;
            }
            if (pj->slab) {
                arena_release(pj->slab);
                pj->slab = nullptr;
            } else if (pj->code) {
                free_exec(pj->code, pj->code_size);
            }
            pj->code = nullptr;
            vm.alloc_fn(vm.alloc_ud, pj, sizeof(ProtoJit), 0);
            pj = nullptr;
            slot->jit = nullptr;
            slot->hot |= 0x80000000u;
        }
    } else {
        slot->bail_streak = 0;
    }
    if (jit_debug()) {
        static int dbg_n = 0;
        if (dbg_n < 20) {
            dbg_n++;
            fprintf(stderr, "[jit] run entry=%u back=%u -> next=%u\n", entry_pc, backedge_pc, *next_pc);
        }
    }
    return true;
}

void pyl_jit_free_proto(VM &vm, Proto *p) {
    if (!p || !p->jit_data)
        return;
    ProtoJitTable *tbl = (ProtoJitTable *)p->jit_data;
    for (uint8_t i = 0; i < tbl->count; i++) {
        ProtoJit *pj = tbl->slots[i].jit;
        if (!pj)
            continue;
        if (pj->exits) {
            for (uint32_t ei = 0; ei < pj->num_exits; ei++) {
                if (pj->exits[ei].slab)
                    arena_release(pj->exits[ei].slab);
                else if (pj->exits[ei].code)
                    free_exec(pj->exits[ei].code, pj->exits[ei].code_size);
            }
            vm.alloc_fn(vm.alloc_ud, pj->exits, sizeof(GuardExit) * pj->num_exits, 0);
            pj->exits = nullptr;
            pj->num_exits = 0;
        }
        if (pj->slab) {
            arena_release(pj->slab);
            pj->slab = nullptr;
        } else if (pj->code) {
            free_exec(pj->code, pj->code_size);
        }
        pj->code = nullptr;
        vm.alloc_fn(vm.alloc_ud, pj, sizeof(ProtoJit), 0);
        pj = nullptr;
        tbl->slots[i].jit = nullptr;
    }
    vm.alloc_fn(vm.alloc_ud, tbl, sizeof(ProtoJitTable), 0);
    tbl = nullptr;
    p->jit_data = nullptr;
}

#else // !(__x86_64__ || _M_X64)

bool pyl_jit_try_compile(VM &, Proto *, uint32_t, uint32_t) { return false; }
uint32_t pyl_jit_run(VM &, Frame *, Proto *) { return 0; }
bool pyl_jit_try_run(VM &, Frame *, Proto *, uint32_t, uint32_t, uint32_t *) { return false; }
void pyl_jit_free_proto(VM &, Proto *p) {
    if (p)
        p->jit_data = nullptr;
}

#endif // x86-64

} // namespace pyl

// cg_peephole.cpp — 编译器窥孔优化（复制传播 / 死 MOVE 消除 / 生产者目标重定向 / 局部原位折叠 / 复合指令）
//
// 在 finish_proto 落盘前对 FnState::code 做一次局部优化，并同步重映射行号表、异常表与局部变量区间。
// 所有改写都保持控制流与可观察语义：
//   - 只删除临时寄存器上的 MOVE（局部变量写保留，供 f_locals/调试观察）；
//   - 删除 k=0 MOVE 要求至少一次读已被改写为源寄存器（消费方均做未定义检查）；
//   - 不跨越基本块边界、跳转目标、try/局部变量区间端点与 EXTEND/skip-next 协议指令；
//   - 常量运算变体只覆盖常量池下标 < 512 的常见情形，其它回退泛型指令。

#include "codegen_internal.h"

namespace pyl {

namespace {

constexpr int PE_MAXR = 256;

inline bool mbit(const uint64_t m[4], int r) {
    return r >= 0 && r < PE_MAXR && ((m[r >> 6] >> (r & 63)) & 1u) != 0;
}
inline void mset(uint64_t m[4], int r) {
    if (r >= 0 && r < PE_MAXR)
        m[r >> 6] |= (1ull << (r & 63));
}
inline void mclear(uint64_t m[4], int r) {
    if (r >= 0 && r < PE_MAXR)
        m[r >> 6] &= ~(1ull << (r & 63));
}
inline void mor(uint64_t dst[4], const uint64_t src[4]) {
    for (int i = 0; i < 4; i++)
        dst[i] |= src[i];
}
inline bool meq(const uint64_t a[4], const uint64_t b[4]) {
    return a[0] == b[0] && a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}
inline void mcopy(uint64_t dst[4], const uint64_t src[4]) {
    for (int i = 0; i < 4; i++)
        dst[i] = src[i];
}
inline void mzero(uint64_t m[4]) { m[0] = m[1] = m[2] = m[3] = 0; }

// 单条指令的显式读/写寄存器集合（不完整处按保守处理：未知指令视为读全部寄存器、不写）。
void inst_rw(Instruction inst, uint64_t use[4], uint64_t def[4], int maxreg) {
    mzero(use);
    mzero(def);
    Op op = (Op)i_op(inst);
    int a = i_a(inst), b = i_b(inst), c = i_c(inst);
    auto U = [&](int r) { mset(use, r); };
    auto D = [&](int r) { mset(def, r); };
    switch (op) {
    case OP_MOVE:
        U(b);
        D(a);
        break;
    case OP_LOADK:
    case OP_LOADI:
    case OP_LOADTRUE:
    case OP_GETGLOBAL:
    case OP_GETUPVAL:
    case OP_CLOSURE:
        D(a);
        break;
    case OP_MISC:
        switch ((MiscSub)c) {
        case MISC_NEWSET:
            D(a);
            break;
        case MISC_SET_INSERT:
            U(a);
            U(b);
            break;
        case MISC_RAISE:
            U(a);
            if (i_k(inst))
                U(b);
            break;
        case MISC_RERAISE:
        case MISC_YIELD:
            U(a);
            break;
        case MISC_RESUMEVAL:
            D(a);
            break;
        case MISC_YIELD_FROM: // A=it, A+1=sendv（读）；A+2=result, A+3=alive（写）
            U(a);
            U(a + 1);
            D(a + 2);
            D(a + 3);
            break;
        case MISC_CLOSE:
            break;
        default:
            for (int r = 0; r < maxreg; r++)
                U(r);
            break;
        }
        break;
    case OP_LOADNIL: {
        int cnt = b ? b : 1;
        for (int i = 0; i < cnt; i++)
            D(a + i);
        break;
    }
    case OP_SETGLOBAL:
    case OP_SETUPVAL:
        U(a);
        break;
    case OP_GETFIELD:
        U(b);
        D(a);
        break;
    case OP_TRYGETFIELD:
        U(b);
        if (i_k(inst))
            U(c); // k=1：C 是表键寄存器；k=0 是属性名常量低位
        D(a);
        break;
    case OP_SETFIELD:
        U(a);
        U(b);
        break;
    case OP_GETTABLE:
        U(b);
        U(c);
        D(a);
        break;
    case OP_SETTABLE:
        U(a);
        U(b);
        U(c);
        break;
    case OP_SELF:
        U(b);
        D(a);
        D(a + 1);
        break;
    case OP_NEWLIST:
    case OP_NEWTUPLE:
        for (int i = 1; i <= b; i++)
            U(a + i);
        D(a);
        break;
    case OP_NEWDICT:
        for (int i = 1; i <= 2 * b; i++)
            U(a + i);
        D(a);
        break;
    case OP_LIST_APPEND:
        U(a);
        U(b);
        break;
    case OP_DICT_INSERT:
        U(a);
        U(b);
        U(c);
        break;
    case OP_SETDEF:
        U(a);
        U(b);
        break;
    case OP_CALL:
    case OP_CALL_GLOBAL:
        for (int i = 0; i < b; i++)
            U(a + i);
        D(a);
        break;
    case OP_CALL_KW:
        for (int i = 0; i <= b; i++)
            U(a + i);
        D(a);
        break;
    case OP_CALL_LIST:
        U(a);
        U(b);
        if (c > 0)
            U(c - 1);
        D(a);
        break;
    case OP_TAILCALL:
        for (int i = 0; i < b; i++)
            U(a + i);
        break;
    case OP_RETURN:
        U(a);
        break;
    case OP_JMP:
    case OP_EXTEND:
        break;
    case OP_ADD:
    case OP_SUB:
    case OP_MUL:
    case OP_DIV:
    case OP_IDIV:
    case OP_MOD:
    case OP_POW:
    case OP_BAND:
    case OP_BOR:
    case OP_BXOR:
    case OP_SHL:
    case OP_SHR:
    case OP_IN:
    case OP_ISEQ:
    case OP_ISNE:
    case OP_ISLT:
    case OP_ISLE:
    case OP_ISGT:
    case OP_ISGE:
    case OP_ISID:
        U(b);
        U(c);
        D(a);
        break;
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
    case OP_ISEQK:
    case OP_ISNEK:
    case OP_ISLTK:
    case OP_ISLEK:
    case OP_ISGTK:
    case OP_ISGEK:
        U(b);
        D(a);
        break;
    case OP_NEG:
    case OP_BNOT:
    case OP_NOT:
    case OP_LEN:
    case OP_ISNONE:
    case OP_TOSTR:
    case OP_GETITER:
        U(b);
        D(a);
        break;
    case OP_FCMPLT:
    case OP_FCMPLE:
    case OP_FCMPGT:
    case OP_FCMPGE:
    case OP_FCMPEQ:
    case OP_FCMPNE:
        U(a);
        U(b);
        D(c);
        break;
    case OP_ADDI:
    case OP_SUBI:
    case OP_MULI:
    case OP_IADDI:
    case OP_ISUBI:
    case OP_IMULI:
        U(a);
        D(a);
        break;
    case OP_JMPF:
    case OP_JMPT:
        U(a);
        break;
    case OP_FORPREP:
        U(a); // 源槽 R[A]；状态块 A..A+2 只写不读
        D(a);
        D(a + 1);
        D(a + 2);
        break;
    case OP_FORLOOP:
    case OP_FORLOOP_II:
    case OP_FORLOOP_LIST:
    case OP_FORLOOP_TUPLE:
        U(a);
        U(a + 1);
        U(a + 2);
        D(a);
        D(a + 1);
        D(a + 2);
        D(b);
        break;
    case OP_FORITER:
    case OP_FORITER_LIST:
    case OP_FORITER_TUPLE:
    case OP_FORITER_BYTES:
    case OP_FORITER_BYTEARRAY:
    case OP_FORITER_DICT:
    case OP_FORITER_DICT_KEYS:
    case OP_FORITER_DICT_VALUES:
    case OP_FORITER_DICT_ITEMS:
    case OP_FORITER_RANGE:
    case OP_FORITER_STR:
    case OP_FORITER_SPEC:
        U(a);
        D(a);
        D(b);
        break;
    case OP_UNPACK_SEQUENCE:
        U(b);
        if (i_k(inst)) {
            int before = c & 0x0F, after = (c >> 4) & 0x0F;
            for (int i = 0; i < before; i++)
                D(a + i);
            D(a + before);
            for (int j = 0; j < after; j++)
                D(a + before + 1 + j);
        } else {
            for (int i = 0; i < c; i++)
                D(a + i);
        }
        break;
    case OP_SLICE_GET:
        U(a + 1);
        U(a + 2);
        U(a + 3);
        U(b);
        D(a);
        break;
    case OP_CONCAT:
        for (int i = b; i <= c; i++)
            U(i);
        D(a);
        break;
    default:
        for (int r = 0; r < maxreg; r++)
            U(r);
        break;
    }
}

bool is_k_binop(Op op) {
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
    case OP_ISEQ:
    case OP_ISNE:
    case OP_ISLT:
    case OP_ISLE:
    case OP_ISGT:
    case OP_ISGE:
        return true;
    default:
        return false;
    }
}

Op k_binop_for(Op op) {
    switch (op) {
    case OP_ADD:
        return OP_ADDK;
    case OP_SUB:
        return OP_SUBK;
    case OP_MUL:
        return OP_MULK;
    case OP_DIV:
        return OP_DIVK;
    case OP_IDIV:
        return OP_IDIVK;
    case OP_MOD:
        return OP_MODK;
    case OP_BAND:
        return OP_BANDK;
    case OP_BOR:
        return OP_BORK;
    case OP_BXOR:
        return OP_BXORK;
    case OP_SHL:
        return OP_SHLK;
    case OP_SHR:
        return OP_SHRK;
    case OP_ISEQ:
        return OP_ISEQK;
    case OP_ISNE:
        return OP_ISNEK;
    case OP_ISLT:
        return OP_ISLTK;
    case OP_ISLE:
        return OP_ISLEK;
    case OP_ISGT:
        return OP_ISGTK;
    case OP_ISGE:
        return OP_ISGEK;
    default:
        return OP_COUNT;
    }
}

inline Instruction replace_a(Instruction inst, int new_a) {
    return (Instruction)((inst & ~(0xFFu << 7)) | (((uint32_t)new_a & 0xFFu) << 7));
}

struct PeepCtx {
    FnState *fs;
    int n = 0;
    int maxreg = 0;
    uint8_t local_mask[PE_MAXR];
    std::vector<uint8_t> leader;
    std::vector<uint8_t> prot;
    std::vector<uint8_t> deleted;
    std::vector<uint8_t> move_used;
};

bool producer_retargetable(PeepCtx &pc, Instruction inst, int *dst, int srcs[4], int *nsrc) {
    Op op = (Op)i_op(inst);
    int a = i_a(inst);
    *nsrc = 0;
    *dst = a;
    switch (op) {
    case OP_LOADK: {
        uint32_t bx = i_bx(inst);
        if (bx < pc.fs->k.size() && pc.fs->k[bx] == VAL_UNDEF)
            return false; // 避免吞掉 MOVE k=0 对 VAL_UNDEF 的 NameError 检查
        return true;
    }
    case OP_LOADI:
    case OP_LOADTRUE:
    case OP_GETGLOBAL:
    case OP_GETUPVAL:
    case OP_CLOSURE:
        return true;
    case OP_MISC:
        return i_c(inst) == MISC_NEWSET || i_c(inst) == MISC_RESUMEVAL;
    case OP_LOADNIL:
        return i_b(inst) <= 1;
    case OP_GETFIELD:
    case OP_NEG:
    case OP_BNOT:
    case OP_NOT:
    case OP_LEN:
    case OP_ISNONE:
    case OP_TOSTR:
        srcs[(*nsrc)++] = i_b(inst);
        return true;
    case OP_TRYGETFIELD:
        srcs[(*nsrc)++] = i_b(inst);
        if (i_k(inst))
            srcs[(*nsrc)++] = i_c(inst); // k=1 表键寄存器
        return true;
    case OP_GETTABLE:
        srcs[(*nsrc)++] = i_b(inst);
        srcs[(*nsrc)++] = i_c(inst);
        return true;
    case OP_NEWLIST:
    case OP_NEWTUPLE:
    case OP_NEWDICT:
        return i_b(inst) == 0;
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
    case OP_IN:
    case OP_ISEQ:
    case OP_ISNE:
    case OP_ISLT:
    case OP_ISLE:
    case OP_ISGT:
    case OP_ISGE:
    case OP_ISID:
        srcs[(*nsrc)++] = i_b(inst);
        srcs[(*nsrc)++] = i_c(inst);
        return true;
    default:
        return false;
    }
}

// 计算活跃性（live_in/live_out），考虑跳转、skip-next 协议、try 异常边与已删除指令（按 NOP 贯穿）。
struct Live {
    std::vector<uint64_t> in;
    std::vector<uint64_t> out;
    bool is_live_out(int i, int r) const {
        if (i < 0 || i >= (int)(out.size() / 4))
            return true;
        return mbit(&out[(size_t)i * 4], r);
    }
};

void compute_liveness(PeepCtx &pc, Live &lv) {
    const int n = pc.n;
    auto &code = pc.fs->code;
    std::vector<uint64_t> use((size_t)n * 4, 0), def((size_t)n * 4, 0);
    for (int i = 0; i < n; i++) {
        if (pc.deleted[i])
            continue;
        inst_rw(code[(size_t)i], &use[(size_t)i * 4], &def[(size_t)i * 4], pc.maxreg);
    }
    // 异常处理边：保护区内每条指令都可能落到 handler。
    std::vector<std::vector<int>> ex((size_t)n);
    for (const TryGen &tg : pc.fs->tryb) {
        int s = (int)tg.start, e = (int)tg.end, h = (int)tg.handler;
        if (s < 0)
            s = 0;
        if (e > n)
            e = n;
        if (h < 0 || h >= n)
            continue;
        for (int i = s; i < e; i++)
            ex[(size_t)i].push_back(h);
    }
    lv.in.assign((size_t)n * 4, 0);
    lv.out.assign((size_t)n * 4, 0);
    auto add_in = [&](uint64_t acc[4], int s) {
        if (s < 0 || s >= n)
            return;
        for (int w = 0; w < 4; w++)
            acc[w] |= lv.in[(size_t)s * 4 + w];
    };
    bool changed = true;
    int guard = 0;
    while (changed && guard++ < 64) {
        changed = false;
        for (int i = n - 1; i >= 0; i--) {
            uint64_t outm[4] = {0, 0, 0, 0};
            uint64_t exm[4] = {0, 0, 0, 0};
            if (!pc.deleted[i]) {
                Op op = (Op)i_op(code[(size_t)i]);
                if (op == OP_JMP) {
                    int t = i + 1 + i_sj(code[(size_t)i]);
                    add_in(outm, t);
                } else if (op == OP_JMPF || op == OP_JMPT || op == OP_FORPREP) {
                    int t = i + 1 + i_sbx(code[(size_t)i]);
                    add_in(outm, t);
                    add_in(outm, i + 1);
                } else if (op == OP_FORITER || op == OP_FORITER_LIST || op == OP_FORITER_TUPLE ||
                           op == OP_FORITER_BYTES || op == OP_FORITER_BYTEARRAY || op == OP_FORITER_DICT ||
                           op == OP_FORITER_DICT_KEYS || op == OP_FORITER_DICT_VALUES || op == OP_FORITER_DICT_ITEMS ||
                           op == OP_FORITER_RANGE || op == OP_FORITER_STR || op == OP_FORITER_SPEC || op == OP_FORLOOP ||
                           op == OP_FORLOOP_II || op == OP_FORLOOP_LIST || op == OP_FORLOOP_TUPLE ||
                           op == OP_FCMPLT || op == OP_FCMPLE || op == OP_FCMPGT || op == OP_FCMPGE ||
                           op == OP_FCMPEQ || op == OP_FCMPNE) {
                    add_in(outm, i + 1);
                    add_in(outm, i + 2);
                } else if (op == OP_RETURN || op == OP_TAILCALL ||
                           (op == OP_MISC && (i_c(code[(size_t)i]) == MISC_RAISE ||
                                              i_c(code[(size_t)i]) == MISC_RERAISE))) {
                    // 无正常后继；异常边由 ex 表补
                } else {
                    add_in(outm, i + 1);
                }
                for (int h : ex[(size_t)i])
                    add_in(exm, h);
            } else {
                add_in(outm, i + 1);
            }
            const uint64_t *um = &use[(size_t)i * 4];
            const uint64_t *dm = &def[(size_t)i * 4];
            uint64_t inm[4];
            for (int w = 0; w < 4; w++) {
                inm[w] = um[w] | exm[w] | (outm[w] & ~dm[w]);
                outm[w] |= exm[w];
            }
            bool diff = !meq(inm, &lv.in[(size_t)i * 4]) || !meq(outm, &lv.out[(size_t)i * 4]);
            if (diff) {
                for (int w = 0; w < 4; w++) {
                    lv.in[(size_t)i * 4 + w] = inm[w];
                    lv.out[(size_t)i * 4 + w] = outm[w];
                }
                changed = true;
            }
        }
    }
    if (changed) {
        std::fill(lv.in.begin(), lv.in.end(), ~0ull);
        std::fill(lv.out.begin(), lv.out.end(), ~0ull);
    }
}

} // namespace

void peephole(FnState *fs) {
    const int n0 = (int)fs->code.size();
    if (n0 < 2)
        return;
    PeepCtx pc;
    pc.fs = fs;
    pc.n = n0;
    pc.leader.assign((size_t)n0, 0);
    pc.prot.assign((size_t)n0, 0);
    pc.deleted.assign((size_t)n0, 0);
    pc.move_used.assign((size_t)n0, 0);
    memset(pc.local_mask, 0, sizeof pc.local_mask);
    static_assert(PE_MAXR >= 256, "PE_MAXR must cover uint8_t register range");
    for (const LocalVar &lv : fs->locals)
        pc.local_mask[lv.reg] = 1;
    for (const LocalVar &lv : fs->extra_locals)
        pc.local_mask[lv.reg] = 1;
    int mr = (int)fs->nregs.peak;
    for (int i = 0; i < n0; i++) {
        int h = pyl_inst_reg_hi(fs->code[(size_t)i]);
        if (h > mr)
            mr = h;
    }
    for (int r = 0; r < PE_MAXR; r++)
        if (pc.local_mask[r] && r + 1 > mr)
            mr = r + 1;
    if (mr > PE_MAXR)
        mr = PE_MAXR;
    pc.maxreg = mr;
    auto &code = fs->code;
    auto &lines = fs->lines;
    auto &cols = fs->cols;
    auto line_at = [&](int i) -> uint32_t { return i < (int)lines.size() ? lines[(size_t)i] : 0; };

    // ---- 基本块/保护点 ----
    pc.leader[0] = 1;
    for (int i = 0; i < n0; i++) {
        Instruction inst = code[(size_t)i];
        Op op = (Op)i_op(inst);
        auto mark_target = [&](int t) {
            if (t >= 0 && t < n0)
                pc.leader[(size_t)t] = 1;
        };
        if (op == OP_JMP) {
            mark_target(i + 1 + i_sj(inst));
            if (i + 1 < n0)
                pc.leader[(size_t)i + 1] = 1;
        } else if (op == OP_JMPF || op == OP_JMPT || op == OP_FORPREP) {
            mark_target(i + 1 + i_sbx(inst));
            if (i + 1 < n0)
                pc.leader[(size_t)i + 1] = 1;
        } else if (op == OP_RETURN || op == OP_TAILCALL ||
                   (op == OP_MISC && (i_c(inst) == MISC_RAISE || i_c(inst) == MISC_RERAISE))) {
            if (i + 1 < n0)
                pc.leader[(size_t)i + 1] = 1;
        } else if (op == OP_FORITER || op == OP_FORITER_LIST || op == OP_FORITER_TUPLE ||
                   op == OP_FORITER_BYTES || op == OP_FORITER_BYTEARRAY || op == OP_FORITER_DICT ||
                   op == OP_FORITER_DICT_KEYS || op == OP_FORITER_DICT_VALUES || op == OP_FORITER_DICT_ITEMS ||
                   op == OP_FORITER_RANGE || op == OP_FORITER_STR || op == OP_FORITER_SPEC || op == OP_FORLOOP || op == OP_FORLOOP_II ||
                   op == OP_FORLOOP_LIST || op == OP_FORLOOP_TUPLE || op == OP_FCMPLT || op == OP_FCMPLE ||
                   op == OP_FCMPGT || op == OP_FCMPGE || op == OP_FCMPEQ || op == OP_FCMPNE) {
            if (i + 1 < n0) {
                pc.leader[(size_t)i + 1] = 1;
                pc.prot[(size_t)i + 1] = 1;
            }
            if (i + 2 < n0)
                pc.leader[(size_t)i + 2] = 1;
        } else if (op == OP_EXTEND) {
            if (i + 1 < n0) {
                pc.leader[(size_t)i + 1] = 1;
                pc.prot[(size_t)i + 1] = 1;
            }
        }
    }
    auto mark_bound = [&](uint32_t x) {
        if (x > 0 && x < (uint32_t)n0) {
            pc.leader[(size_t)x] = 1;
            pc.prot[(size_t)x] = 1;
        }
    };
    for (const TryGen &tg : fs->tryb) {
        mark_bound(tg.start);
        mark_bound(tg.end);
        mark_bound(tg.handler);
        mark_bound(tg.hend);
    }
    auto mark_local = [&](const LocalVar &lv) {
        mark_bound(lv.start);
        if (lv.end != 0xFFFFFFFFu)
            mark_bound(lv.end);
    };
    for (const LocalVar &lv : fs->locals)
        mark_local(lv);
    for (const LocalVar &lv : fs->extra_locals)
        mark_local(lv);

    // ---- Pass A：块内复制传播（只改写显式源操作数；不删指令） ----
    int alias[PE_MAXR];
    int alias_move[PE_MAXR];
    auto clear_aliases = [&]() {
        for (int r = 0; r < PE_MAXR; r++) {
            alias[r] = -1;
            alias_move[r] = -1;
        }
    };
    auto resolve_alias = [&](int r) {
        int guard = 0;
        while (r >= 0 && r < PE_MAXR && alias[r] >= 0 && guard++ < 16)
            r = alias[r];
        return r;
    };
    auto invalidate_defs = [&](const uint64_t def[4]) {
        bool any = def[0] | def[1] | def[2] | def[3];
        if (!any)
            return;
        for (int r = 0; r < PE_MAXR; r++) {
            if (mbit(def, r)) {
                alias[r] = -1;
                alias_move[r] = -1;
            }
        }
        for (int x = 0; x < PE_MAXR; x++) {
            if (alias[x] >= 0 && mbit(def, alias[x])) {
                alias[x] = -1;
                alias_move[x] = -1;
            }
        }
    };
    clear_aliases();
    for (int i = 0; i < n0; i++) {
        if (pc.leader[(size_t)i])
            clear_aliases();
        if (pc.deleted[i])
            continue;
        Instruction inst = code[(size_t)i];
        Op op = (Op)i_op(inst);
        // 显式读改写：返回 true 表示可改写（操作数在 switch 内替换）
        auto rw_src = [&](int &r) {
            if (r < 0 || r >= PE_MAXR)
                return;
            if (alias[r] >= 0) {
                int root = resolve_alias(r);
                if (root != r) {
                    int mv = alias_move[r];
                    if (mv >= 0 && mv < n0)
                        pc.move_used[(size_t)mv] = 1;
                    r = root;
                }
            }
        };
        bool handled_explicit = true;
        Instruction nw = inst;
        switch (op) {
        case OP_MOVE: {
            int b = i_b(inst);
            if (!i_k(inst) || !(b >= 0 && b < PE_MAXR && alias_move[b] >= 0 && !i_k(code[(size_t)alias_move[b]])))
                rw_src(b);
            nw = mk_iABC(OP_MOVE, i_a(inst), b, i_c(inst)) | (inst & (1u << 15));
            code[(size_t)i] = nw;
            // def A + 建立 alias[A]=b
            uint64_t def[4];
            mzero(def);
            mset(def, i_a(inst));
            invalidate_defs(def);
            int a = i_a(inst);
            if (b != a && b >= 0 && b < PE_MAXR) {
                alias[a] = b;
                alias_move[a] = i;
            }
            continue;
        }
        case OP_LOADK:
        case OP_LOADI:
        case OP_LOADTRUE:
        case OP_GETGLOBAL:
        case OP_GETUPVAL:
        case OP_CLOSURE:
        case OP_LOADNIL:
            break; // 只写，无显式读
        case OP_MISC:
            if (i_c(inst) != MISC_NEWSET && i_c(inst) != MISC_RESUMEVAL)
                handled_explicit = false;
            break;
        case OP_SETGLOBAL:
        case OP_SETUPVAL: {
            int a = i_a(inst);
            rw_src(a);
            nw = replace_a(inst, a);
            break;
        }
        case OP_GETFIELD: {
            int b = i_b(inst);
            rw_src(b);
            nw = mk_iABC(op, i_a(inst), b, i_c(inst)) | (inst & (1u << 15));
            break;
        }
        case OP_TRYGETFIELD: {
            int b = i_b(inst), c = i_c(inst);
            rw_src(b);
            if (i_k(inst))
                rw_src(c); // k=1 表键寄存器
            nw = mk_iABC(op, i_a(inst), b, c) | (inst & (1u << 15));
            break;
        }
        case OP_SETFIELD: {
            int a = i_a(inst), b = i_b(inst);
            rw_src(a);
            rw_src(b);
            nw = mk_iABC(op, a, b, i_c(inst)) | (inst & (1u << 15));
            break;
        }
        case OP_GETTABLE: {
            int b = i_b(inst), c = i_c(inst);
            rw_src(b);
            rw_src(c);
            nw = mk_iABC(op, i_a(inst), b, c) | (inst & (1u << 15));
            break;
        }
        case OP_SETTABLE: {
            int a = i_a(inst), b = i_b(inst), c = i_c(inst);
            rw_src(a);
            rw_src(b);
            rw_src(c);
            nw = mk_iABC(op, a, b, c) | (inst & (1u << 15));
            break;
        }
        case OP_SELF: {
            int b = i_b(inst);
            rw_src(b);
            nw = mk_iABC(op, i_a(inst), b, i_c(inst)) | (inst & (1u << 15));
            break;
        }
        case OP_NEG:
        case OP_BNOT:
        case OP_NOT:
        case OP_LEN:
        case OP_ISNONE:
        case OP_TOSTR: {
            int b = i_b(inst);
            rw_src(b);
            nw = mk_iABC(op, i_a(inst), b, i_c(inst)) | (inst & (1u << 15));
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
        case OP_IN:
        case OP_ISEQ:
        case OP_ISNE:
        case OP_ISLT:
        case OP_ISLE:
        case OP_ISGT:
        case OP_ISGE:
        case OP_ISID: {
            int b = i_b(inst), c = i_c(inst);
            rw_src(b);
            rw_src(c);
            nw = mk_iABC(op, i_a(inst), b, c) | (inst & (1u << 15));
            break;
        }
        case OP_FCMPLT:
        case OP_FCMPLE:
        case OP_FCMPGT:
        case OP_FCMPGE:
        case OP_FCMPEQ:
        case OP_FCMPNE: {
            int a = i_a(inst), b = i_b(inst);
            rw_src(a);
            rw_src(b);
            nw = mk_iABC(op, a, b, i_c(inst)) | (inst & (1u << 15));
            break;
        }
        case OP_JMPF:
        case OP_JMPT: {
            int a = i_a(inst);
            rw_src(a);
            nw = mk_iAsBx(op, a, i_sbx(inst));
            break;
        }
        case OP_RETURN: {
            int a = i_a(inst);
            rw_src(a);
            nw = replace_a(inst, a);
            break;
        }
        default:
            handled_explicit = false;
            break;
        }
        if (handled_explicit) {
            code[(size_t)i] = nw;
            uint64_t use[4], def[4];
            inst_rw(nw, use, def, pc.maxreg);
            invalidate_defs(def);
            // 非纯指令（可能抛异常/重入）之后清空别名：避免把源寄存器的未定义检查推迟到错误位置。
            if (op != OP_LOADK && op != OP_LOADI && op != OP_LOADTRUE && op != OP_LOADNIL)
                clear_aliases();
        } else {
            // 隐式范围/未知：flush 别名，保守不跨该指令传播
            clear_aliases();
            if (op == OP_LOADNIL) {
                uint64_t use[4], def[4];
                inst_rw(inst, use, def, pc.maxreg);
                invalidate_defs(def);
            }
        }
    }

    Live l1;
    compute_liveness(pc, l1);

    // ---- Pass B：局部原位折叠 MOVE T,L; OP(T,...); MOVE L,T → OP(L,...) ----
    bool pass_b_changed = false;
    for (int i = 0; i + 2 < n0; i++) {
        if (pc.deleted[i] || pc.deleted[i + 1] || pc.deleted[i + 2])
            continue;
        if (pc.leader[(size_t)i + 1] || pc.leader[(size_t)i + 2] || pc.prot[(size_t)i + 1] || pc.prot[(size_t)i + 2])
            continue;
        Instruction m1 = code[(size_t)i], mid = code[(size_t)i + 1], m2 = code[(size_t)i + 2];
        if (i_op(m1) != OP_MOVE || i_k(m1) || i_op(m2) != OP_MOVE || i_k(m2))
            continue;
        int T = i_a(m1), L = i_b(m1);
        if (T == L || T >= PE_MAXR || pc.local_mask[T])
            continue;
        if (i_a(m2) != L || i_b(m2) != T)
            continue;
        if (line_at(i) != line_at(i + 1) || line_at(i) != line_at(i + 2))
            continue;
        if (l1.is_live_out(i + 2, T))
            continue;
        Op mop = (Op)i_op(mid);
        Instruction rew = 0;
        bool ok = false;
        switch (mop) {
        case OP_ADDI:
        case OP_SUBI:
        case OP_MULI:
        case OP_IADDI:
        case OP_ISUBI:
        case OP_IMULI:
            if (i_a(mid) == T) {
                rew = replace_a(mid, L);
                ok = true;
            }
            break;
        case OP_NEG:
        case OP_BNOT:
        case OP_NOT:
        case OP_LEN:
        case OP_ISNONE:
        case OP_TOSTR:
            if (i_a(mid) == T && i_b(mid) == T) {
                rew = mk_iABC(mop, L, L, i_c(mid)) | (mid & (1u << 15));
                ok = true;
            }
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
        case OP_SHR: {
            int a = i_a(mid), b = i_b(mid), c = i_c(mid);
            if (a == T && (b == T || c == T)) {
                if (b == T)
                    b = L;
                if (c == T)
                    c = L;
                rew = mk_iABC(mop, L, b, c) | (mid & (1u << 15));
                ok = true;
            }
            break;
        }
        case OP_GETFIELD: {
            int a = i_a(mid), b = i_b(mid);
            if (a == T && b == T) {
                rew = mk_iABC(mop, L, L, i_c(mid)) | (mid & (1u << 15));
                ok = true;
            }
            break;
        }
        case OP_TRYGETFIELD: {
            int a = i_a(mid), b = i_b(mid), c = i_c(mid);
            if (!i_k(mid)) { // 字段形态：A=dst, B=obj, C=名字常量低位
                if (a == T && b == T) {
                    rew = mk_iABC(mop, L, L, c);
                    ok = true;
                }
            } else if (a == T && (b == T || c == T)) { // 表键形态：A=dst, B=obj, C=key 寄存器
                if (b == T)
                    b = L;
                if (c == T)
                    c = L;
                rew = mk_iABCk(mop, L, b, c, 1);
                ok = true;
            }
            break;
        }
        case OP_GETTABLE: {
            int a = i_a(mid), b = i_b(mid), c = i_c(mid);
            if (a == T && (b == T || c == T)) {
                if (b == T)
                    b = L;
                if (c == T)
                    c = L;
                rew = mk_iABC(mop, L, b, c) | (mid & (1u << 15));
                ok = true;
            }
            break;
        }
        default:
            break;
        }
        if (!ok)
            continue;
        code[(size_t)i + 1] = rew;
        pc.deleted[i] = 1;
        pc.deleted[i + 2] = 1;
        pass_b_changed = true;
        i += 2;
    }
    if (pass_b_changed)
        compute_liveness(pc, l1);

    // ---- Pass C：生产者目标重定向 OP dst=T; MOVE D,T → OP dst=D ----
    for (int i = 0; i + 1 < n0; i++) {
        if (pc.deleted[i] || pc.deleted[i + 1])
            continue;
        if (pc.leader[(size_t)i + 1] || pc.prot[(size_t)i + 1])
            continue;
        Instruction p = code[(size_t)i], m = code[(size_t)i + 1];
        if (i_op(m) != OP_MOVE)
            continue;
        if (line_at(i) != line_at(i + 1))
            continue;
        int dst = 0, srcs[4], nsrc = 0;
        if (!producer_retargetable(pc, p, &dst, srcs, &nsrc))
            continue;
        int T = dst, D = i_a(m);
        if (i_b(m) != T || D == T || T >= PE_MAXR || pc.local_mask[T])
            continue;
        if (l1.is_live_out(i + 1, T))
            continue;
        // 纯生产者 handler 均先读操作数再写 dst，D 与源寄存器重合（如 s += x）也安全。
        code[(size_t)i] = replace_a(p, D);
        pc.deleted[i + 1] = 1;
        i++;
    }

    Live l2;
    compute_liveness(pc, l2);

    // ---- Pass D：死 MOVE 消除 ----
    for (int i = 0; i < n0; i++) {
        if (pc.deleted[i] || pc.prot[i])
            continue;
        Instruction inst = code[(size_t)i];
        if (i_op(inst) != OP_MOVE)
            continue;
        int D = i_a(inst);
        if (D >= PE_MAXR || pc.local_mask[D])
            continue;
        if (l2.is_live_out(i, D))
            continue;
        if (i_k(inst) || pc.move_used[i])
            pc.deleted[i] = 1;
    }

    Live l3;
    compute_liveness(pc, l3);

    // ---- Pass E：复合指令融合 ----
    for (int i = 0; i + 1 < n0; i++) {
        if (pc.deleted[i] || pc.deleted[i + 1])
            continue;
        if (pc.leader[(size_t)i + 1] || pc.prot[(size_t)i + 1])
            continue;
        Instruction ld = code[(size_t)i], opi = code[(size_t)i + 1];
        Op lop = (Op)i_op(ld);
        Op oop = (Op)i_op(opi);
        if (line_at(i) != line_at(i + 1))
            continue;
        if ((lop == OP_LOADK || lop == OP_LOADI) && is_k_binop(oop) && !i_k(opi)) {
            int T = i_a(ld);
            if (T >= PE_MAXR || pc.local_mask[T])
                continue;
            int a = i_a(opi), b = i_b(opi), c = i_c(opi);
            if (c != T || b == T)
                continue;
            if (a != T && l3.is_live_out(i + 1, T))
                continue;
            int kx = -1;
            if (lop == OP_LOADK) {
                uint32_t bx = i_bx(ld);
                if (bx < 512 && bx < fs->k.size() && fs->k[bx] != VAL_UNDEF)
                    kx = (int)bx;
            } else {
                int32_t imm = i_sbx(ld);
                if (fs->k.size() < 512) {
                    int idx = fs->kint((int64_t)imm);
                    if (fs->err && !fs->err->msg.empty())
                        return;
                    if (idx >= 0 && idx < 512)
                        kx = idx;
                } else {
                    Value kv = pyl_int(fs->vm, (int64_t)imm);
                    for (uint32_t ki = 0; ki < 512; ki++) {
                        if (fs->k[ki] == kv) {
                            kx = (int)ki;
                            break;
                        }
                    }
                }
            }
            if (kx < 0)
                continue;
            Op kop = k_binop_for(oop);
            code[(size_t)i + 1] = mk_iABCk(kop, a, b, kx & 0xFF, (kx >> 8) & 1);
            pc.deleted[i] = 1;
            i++;
            continue;
        }
        if (lop == OP_GETGLOBAL && i_bx(ld) < 512) {
            int g = i_a(ld);
            uint32_t bx = i_bx(ld);
            if (oop == OP_CALL && !i_k(opi) && i_a(opi) == g && i_b(opi) > 0) {
                code[(size_t)i] = mk_iABCk(OP_CALL_GLOBAL, g, i_b(opi), (int)(bx & 0xFF), (int)((bx >> 8) & 1));
                pc.deleted[i + 1] = 1;
                i++;
                continue;
            }
            for (int j = i + 1; j < n0 && j <= i + 12; j++) {
                if (pc.deleted[j])
                    continue;
                if (pc.leader[j] || pc.prot[j] || line_at(j) != line_at(i))
                    break;
                Instruction cj = code[(size_t)j];
                Op cop = (Op)i_op(cj);
                if (cop == OP_CALL && !i_k(cj) && i_a(cj) == g && i_b(cj) > 0) {
                    if (!pc.local_mask[g]) {
                        code[(size_t)j] =
                            mk_iABCk(OP_CALL_GLOBAL, g, i_b(cj), (int)(bx & 0xFF), (int)((bx >> 8) & 1));
                        pc.deleted[i] = 1;
                    }
                    break;
                }
                if ((cop == OP_LOADK || cop == OP_LOADI || cop == OP_LOADTRUE) &&
                    i_a(cj) != g)
                    continue;
                if (cop == OP_LOADNIL) {
                    int a0 = i_a(cj), cnt = i_b(cj);
                    if (cnt == 0 ? (a0 != g) : (g < a0 || g >= a0 + cnt))
                        continue;
                }
                if (cop == OP_MOVE && i_a(cj) != g && i_b(cj) != g &&
                    (i_k(cj) != 0 || !pc.local_mask[i_b(cj)]))
                    continue;
                break;
            }
            continue;
        }
    }

    // ---- 重建与重映射（行号/列号/try/局部变量区间/跳转偏移） ----
    std::vector<int> old_to_new((size_t)n0 + 1, 0);
    std::vector<Instruction> ncode;
    std::vector<uint32_t> nlines;
    std::vector<uint16_t> ncols;
    std::vector<int> src_old;
    ncode.reserve((size_t)n0);
    nlines.reserve((size_t)n0);
    ncols.reserve((size_t)n0);
    src_old.reserve((size_t)n0);
    for (int i = 0; i < n0; i++) {
        old_to_new[(size_t)i] = (int)ncode.size();
        if (pc.deleted[i])
            continue;
        ncode.push_back(code[(size_t)i]);
        nlines.push_back(line_at(i));
        if (i < (int)cols.size())
            ncols.push_back(cols[(size_t)i]);
        else
            ncols.push_back(1);
        src_old.push_back(i);
    }
    old_to_new[(size_t)n0] = (int)ncode.size();
    // 跳转偏移重算
    for (int j = 0; j < (int)ncode.size(); j++) {
        Instruction inst = ncode[(size_t)j];
        Op op = (Op)i_op(inst);
        int oi = src_old[(size_t)j];
        if (op == OP_JMP) {
            int64_t t = (int64_t)oi + 1 + i_sj(inst);
            if (t >= 0 && t <= n0) {
                int nt = old_to_new[(size_t)t];
                ncode[(size_t)j] = mk_iJ(OP_JMP, nt - j - 1);
            }
        } else if (op == OP_JMPF || op == OP_JMPT || op == OP_FORPREP) {
            int64_t t = (int64_t)oi + 1 + i_sbx(inst);
            if (t >= 0 && t <= n0) {
                int nt = old_to_new[(size_t)t];
                int32_t off = nt - j - 1;
                if (off >= -SBX_BIAS && off <= SBX_BIAS + 1)
                    ncode[(size_t)j] = mk_iAsBx(op, (int)i_a(inst), off);
            }
        }
    }
    auto remap = [&](uint32_t x) -> uint32_t {
        if (x == 0xFFFFFFFFu)
            return x;
        if (x >= (uint32_t)n0)
            return (uint32_t)old_to_new[(size_t)n0];
        return (uint32_t)old_to_new[(size_t)x];
    };
    for (TryGen &tg : fs->tryb) {
        tg.start = remap(tg.start);
        tg.end = remap(tg.end);
        tg.handler = remap(tg.handler);
        tg.hend = remap(tg.hend);
    }
    for (LocalVar &lv : fs->locals) {
        lv.start = remap(lv.start);
        lv.end = remap(lv.end);
    }
    for (LocalVar &lv : fs->extra_locals) {
        lv.start = remap(lv.start);
        lv.end = remap(lv.end);
    }
    fs->code.swap(ncode);
    fs->lines.swap(nlines);
    fs->cols.swap(ncols);
}

} // namespace pyl

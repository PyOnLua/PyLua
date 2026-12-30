// cg_stmt.cpp — 赋值目标、finally 内联、异常处理、语句与模式匹配代码生成

#include "codegen_internal.h"

namespace pyl {

// ============ 赋值目标 ============
void Codegen::store_name(FnState *fs, Node *e, int val_reg) {
    Res r = resolve(fs, e->str, true);
    switch (r.k) {
    case Res::LOCAL:
        if (fs->is_class_body)
            fs->class_assigned.insert(e->str);
        fs->emit(mk_iABC(OP_MOVE, r.idx, val_reg, 0));
        break;
    case Res::UPVAL:
        fs->emit(mk_iABC(OP_SETUPVAL, val_reg, r.idx + 1, 0));
        break;
    case Res::GLOBAL:
        fs->emit(mk_iABx(OP_SETGLOBAL, val_reg, fs->kstr(e->str)));
        break;
    }
}

// OP_LOADI 是 17 位有符号立即数（sBx）：越界会静默回绕（如解包元素数 >65535 变负数）。
// 越界改走常量表整数（审计-11 H14b）。
void Codegen::load_int(FnState *fs, int reg, int64_t v) {
    // sBx 17 位有符号域是 [-65535, +65536]（SBX_BIAS=0xFFFF，见 set_sbx 同判据）。
    if (v >= -65535 && v <= 65536)
        fs->emit(mk_iAsBx(OP_LOADI, reg, (int32_t)v));
    else
        fs->emit(mk_iABx(OP_LOADK, reg, fs->kint(v)));
}

void Codegen::store_target(FnState *fs, Node *t, int val_reg) {
    if (!t)
        return;
    switch (t->kind) {
    case NK_Name:
        if (t->star || t->unpack) { // 单独 *a = x：非法（须在元组/列表目标内）
            *fs->err = {t->line, "starred assignment target must be inside a tuple or list"};
            return;
        }
        store_name(fs, t, val_reg);
        return;
    case NK_Attribute: {
        int obj = exp(fs, t->a);
        if (err.msg.size())
            return;
        fs->kname_op(OP_SETFIELD, val_reg, obj, t->str);
        fs->nregs = obj + 1;
        return;
    }
    case NK_Subscript: {
        int obj = exp(fs, t->a);
        if (err.msg.size())
            return;
        int key;
        if (t->b->kind == NK_Slice) { // 切片赋值：l[1:3] = iterable
            key = gen_slice_value(fs, t->b);
            if (err.msg.size())
                return;
        } else {
            key = exp(fs, t->b);
            if (err.msg.size())
                return;
        }
        fs->emit(mk_iABC(OP_SETTABLE, obj, key, val_reg));
        fs->nregs = obj + 1;
        return;
    }
    case NK_TupleE:
    case NK_ListE: {
        // 星号解包：__unpack_ex(val, before, after) → (head_tuple, mid_list, tail_tuple)
        // 目标构造可能来自表达式语境（链式赋值的中间 LHS 走 parse_exprlist）：那里的 `*x`
        // 只置 unpack、不置 star。故两标志都算解包，且元素必须是 Name——NK_Comp 的 star
        // 是"生成器表达式"标志（`[(x for x in y)] = z`），旧逻辑会把它当 *name 目标并
        // 用 str==nullptr 走 store_name（常量表塞空指针 → 运行期段错误）。
        int star_i = -1;
        for (size_t i = 0; i < t->kids.size(); i++) {
            Node *k = t->kids[i];
            if (!(k->star || k->unpack))
                continue;
            if (k->kind != NK_Name) {
                *fs->err = {k->line, "starred assignment target must be a name"};
                return;
            }
            if (star_i >= 0) {
                *fs->err = {t->line, "multiple starred assignment targets"};
                return;
            }
            star_i = (int)i;
        }
        const int nkids = (int)t->kids.size();
        if (star_i < 0 && nkids >= 1 && nkids <= 255 && fs->nregs + nkids <= 250) {
            // 常规：UNPACK_SEQUENCE 直接写连续目标寄存器，省掉全局 __unpack 调用与临时容器
            int base = fs->nregs;
            fs->nregs = base + nkids;
            fs->emit(mk_iABC(OP_UNPACK_SEQUENCE, base, val_reg, nkids));
            for (int i = 0; i < nkids; i++) {
                fs->nregs = base + nkids; // 目标表达式求值临时槽必须高于解包块
                store_target(fs, t->kids[(size_t)i], base + i);
                if (err.msg.size())
                    return;
            }
            fs->nregs = base;
            return;
        }
        if (star_i >= 0) {
            int nbefore = star_i;
            int nafter = nkids - star_i - 1;
            int span = nbefore + 1 + nafter; // 前缀 + 中段列表 + 后缀
            if (nbefore <= 15 && nafter <= 15 && fs->nregs + span <= 250) {
                int base = fs->nregs;
                fs->nregs = base + span;
                fs->emit(mk_iABCk(OP_UNPACK_SEQUENCE, base, val_reg,
                                  (nbefore & 0x0F) | ((nafter & 0x0F) << 4), 1));
                for (int i = 0; i < nbefore; i++) {
                    fs->nregs = base + span;
                    store_target(fs, t->kids[(size_t)i], base + i);
                    if (err.msg.size())
                        return;
                }
                fs->nregs = base + span;
                store_name(fs, t->kids[(size_t)star_i], base + nbefore); // 中段列表
                for (int j = 0; j < nafter; j++) {
                    fs->nregs = base + span;
                    store_target(fs, t->kids[(size_t)star_i + 1 + j], base + nbefore + 1 + j);
                    if (err.msg.size())
                        return;
                }
                fs->nregs = base;
                return;
            }
        }
        if (star_i < 0) {
            // 常规：__unpack(val, n) → tuple，逐个存（寄存器不足/元素过多回退）
            int f = fs->reg();
            if (!fs->reserve_span(f, 3, t->line))
                return;
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__unpack"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, val_reg, 0));
            load_int(fs, f + 2, (int64_t)t->kids.size());
            fs->emit(mk_iABC(OP_CALL, f, 3, 0));
            int tmp = fs->reg();
            for (size_t i = 0; i < t->kids.size(); i++) {
                load_int(fs, f + 2, (int64_t)i);
                fs->emit(mk_iABC(OP_GETTABLE, tmp, f, f + 2));
                store_target(fs, t->kids[i], tmp);
                if (err.msg.size())
                    return;
            }
            fs->nregs = f;
            return;
        }
        int nbefore = star_i;
        int nafter = (int)t->kids.size() - star_i - 1;
        int f = fs->reg();
        if (!fs->reserve_span(f, 4, t->line))
            return;
        fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__unpack_ex"))));
        fs->emit(mk_iABC(OP_MOVE, f + 1, val_reg, 0));
        load_int(fs, f + 2, nbefore);
        load_int(fs, f + 3, nafter);
        fs->emit(mk_iABC(OP_CALL, f, 4, 0));
        int tmp = fs->reg();
        int idx = fs->reg();
        auto part_get = [&](int part) {
            load_int(fs, idx, part);
            fs->emit(mk_iABC(OP_GETTABLE, tmp, f, idx));
        };
        for (int i = 0; i < nbefore; i++) { // 前缀元组逐个存
            load_int(fs, idx, 0);
            fs->emit(mk_iABC(OP_GETTABLE, tmp, f, idx));
            load_int(fs, idx, i);
            fs->emit(mk_iABC(OP_GETTABLE, tmp, tmp, idx));
            store_target(fs, t->kids[i], tmp);
            if (err.msg.size())
                return;
        }
        part_get(1); // 中段列表 → 星号目标（必为 Name；直接 store_name 绕过单星守卫）
        store_name(fs, t->kids[star_i], tmp);
        for (int j = 0; j < nafter; j++) { // 后缀元组
            load_int(fs, idx, 2);
            fs->emit(mk_iABC(OP_GETTABLE, tmp, f, idx));
            load_int(fs, idx, j);
            fs->emit(mk_iABC(OP_GETTABLE, tmp, tmp, idx));
            store_target(fs, t->kids[star_i + 1 + j], tmp);
            if (err.msg.size())
                return;
        }
        fs->nregs = f;
        return;
    }
    default:
        *fs->err = {t->line, "cannot assign to this expression"};
        return;
    }
}

// ============ finally 内联 ============
// 同一 try 语句的保护区间可能被跳转内联切成多段；这些段共享 handler/hend。
size_t Codegen::try_group_new(FnState *fs, uint32_t start, uint8_t depth) {
    size_t gid = fs->try_groups.size();
    fs->try_groups.push_back({});
    fs->tryb.push_back({start, 0, 0, depth, 0});
    fs->try_groups[gid].push_back(fs->tryb.size() - 1);
    return gid;
}
// 跳转内联前把组内当前开放区间（end==0）在当前位置切开，内联副本落在保护区之外；
// 内联结束后再 reopen，后续线性代码仍受同组 handler 保护。
bool Codegen::try_group_close(FnState *fs, size_t gid, uint8_t *depth) {
    if (gid >= fs->try_groups.size())
        return false;
    auto &g = fs->try_groups[gid];
    for (size_t k = g.size(); k-- > 0;) {
        size_t idx = g[k];
        if (idx >= fs->tryb.size() || fs->tryb[idx].end != 0)
            continue;
        *depth = fs->tryb[idx].depth;
        fs->tryb[idx].end = fs->here();
        return true;
    }
    return false;
}
void Codegen::try_group_reopen(FnState *fs, size_t gid, uint8_t depth) {
    if (gid >= fs->try_groups.size())
        return;
    fs->tryb.push_back({fs->here(), 0, 0, depth, 0});
    fs->try_groups[gid].push_back(fs->tryb.size() - 1);
}
void Codegen::try_group_set_handler(FnState *fs, size_t gid, uint32_t handler) {
    if (gid >= fs->try_groups.size())
        return;
    for (size_t idx : fs->try_groups[gid])
        if (idx < fs->tryb.size())
            fs->tryb[idx].handler = handler;
}
void Codegen::try_group_set_hend(FnState *fs, size_t gid, uint32_t hend) {
    if (gid >= fs->try_groups.size())
        return;
    for (size_t idx : fs->try_groups[gid])
        if (idx < fs->tryb.size())
            fs->tryb[idx].hend = hend;
}
void Codegen::try_group_set_end(FnState *fs, size_t gid) {
    if (gid >= fs->try_groups.size())
        return;
    auto &g = fs->try_groups[gid];
    for (size_t k = g.size(); k-- > 0;) {
        size_t idx = g[k];
        if (idx < fs->tryb.size() && fs->tryb[idx].end == 0) {
            fs->tryb[idx].end = fs->here();
            return;
        }
    }
}
void Codegen::try_group_open(FnState *fs, size_t gid) { fs->active_try_groups.push_back(gid); }
void Codegen::try_group_close_active(FnState *fs, size_t gid) {
    auto &v = fs->active_try_groups;
    if (!v.empty() && v.back() == gid) {
        v.pop_back();
    } else {
        for (auto it = v.begin(); it != v.end(); ++it)
            if (*it == gid) {
                v.erase(it);
                break;
            }
    }
    try_group_set_end(fs, gid);
}

// 发射一层收尾（finally 体 / 管理器 exit）。
// reopen_out 非空：保护区不在本层立刻重开（由 emit_finally_chain 在整条链发射完后统一重开），
// 否则内层保护区会盖住随后发射的外层 finally 体——外层 finally 抛错被内层 handler 截获，
// 或内层 finally 被重复执行。
void Codegen::emit_finally_layer(FnState *fs, size_t idx, bool split_region,
                                 std::vector<std::pair<size_t, uint8_t>> *reopen_out) {
    FinallyCtx fc = fs->finallies[idx];
    uint8_t split_depth = 0;
    bool reopened = false;
    if (split_region && fc.try_group >= 0)
        reopened = try_group_close(fs, (size_t)fc.try_group, &split_depth);
    if (fs->code.size() > 200000 || fs->finallies.size() > 32) {
        if (err.msg.empty())
            err = {fc.body ? fc.body->line : 0, "too many nested finally/with blocks"};
        return;
    }
    std::vector<FinallyCtx> tail(fs->finallies.begin() + idx, fs->finallies.end());
    fs->finallies.resize(idx);
    if (fc.body) {
        for (Node *s : fc.body->kids) {
            stmt(fs, s);
            if (err.msg.size())
                break;
        }
    } else {
        if (fc.with_line) {
            fs->cur_line = fc.with_line;
            fs->cur_col = fc.with_col;
        }
        // mgr.__exit__(None, None, None)：GETFIELD 已绑定 self，三 None 参数
        int f = fs->reg();
        fs->kname_op(OP_GETFIELD, f, fc.with_local, fs->intern_c(fc.with_async ? "__aexit__" : "__exit__"));
        fs->emit(mk_iABC(OP_LOADNIL, f + 1, 0, 0));
        fs->emit(mk_iABC(OP_LOADNIL, f + 2, 0, 0));
        fs->emit(mk_iABC(OP_LOADNIL, f + 3, 0, 0));
        fs->emit(mk_iABC(OP_CALL, f, 4, 0));
        if (fc.with_async) {
            int ad = fs->reg();
            f = gen_await_to(fs, ad, f); // await 结果即抑制判定（真值链路不变）
        }
        fs->nregs = f;
    }
    fs->finallies.resize(idx + tail.size());
    std::copy(tail.begin(), tail.end(), fs->finallies.begin() + idx);
    if (reopened) {
        if (reopen_out)
            reopen_out->push_back({(size_t)fc.try_group, split_depth});
        else
            try_group_reopen(fs, (size_t)fc.try_group, split_depth);
    }
}

// 跳转路径（return / break / continue）内联收尾链：从下标 from 到链尾，由内向外。
// 每层收尾前关闭当前发射点全部内层保护区（含无 finally 的内层 try/except/with），
// 直到并含该层自己的 try_group：收尾体不受被放弃的内层 handler 保护，但外层
// 仍活动的 try/except 保护域得以保留（收尾抛错由外层的 finally/except 接手）。
// 整条链发完按外→内重开（审计-16 H9）。
void Codegen::emit_finally_chain(FnState *fs, size_t from) {
    if (from >= fs->finallies.size())
        return;
    std::vector<std::pair<size_t, uint8_t>> closed;
    size_t n = fs->finallies.size();
    for (size_t i = n; i-- > from;) {
        const int base = fs->finallies[i].try_group;
        auto &act = fs->active_try_groups;
        if (base >= 0) {
            const size_t bidx = (size_t)base;
            size_t pos = act.size();
            for (size_t k = act.size(); k-- > 0;)
                if (act[k] == bidx) {
                    pos = k;
                    break;
                }
            if (pos < act.size()) {
                while (act.size() > pos) {
                    size_t gid = act.back();
                    act.pop_back();
                    uint8_t d = 0;
                    if (try_group_close(fs, gid, &d))
                        closed.push_back({gid, d});
                }
            } else {
                uint8_t d = 0;
                if (try_group_close(fs, bidx, &d))
                    closed.push_back({bidx, d});
            }
        }
        emit_finally_layer(fs, i, false, nullptr);
        if (err.msg.size())
            return;
    }
    for (size_t k = closed.size(); k-- > 0;) {
        try_group_reopen(fs, closed[k].first, closed[k].second);
        fs->active_try_groups.push_back(closed[k].first);
    }
}
// 当前最内层循环开始以来压入的层 = 链尾连续一段（loop_depth 等于当前循环深度）
size_t Codegen::loop_finally_from(FnState *fs) {
    size_t i = fs->finallies.size();
    while (i > 0 && fs->finallies[i - 1].loop_depth == (int)fs->loops.size())
        i--;
    return i;
}

// 正常路径/本层收尾：仅发射链尾本项（避免嵌套 with/finally 提前双发）层自身收尾再调一次 = 双发且时序错乱
void Codegen::emit_finally_last(FnState *fs) {
    if (fs->finallies.empty())
        return;
    emit_finally_layer(fs, fs->finallies.size() - 1, false);
}

// gen_yf_seq(fs, dst, src, iter_helper)：yield from / await 共用委托序列。
int Codegen::gen_yf_seq(FnState *fs, int dst, int src, const char *iter_helper) {
    int it = fs->reg();
    if (!fs->check_span(it, 6, fs->cur_line))
        return 0;
    fs->emit(mk_iABx(OP_GETGLOBAL, it, fs->kstr(fs->intern_c(iter_helper))));
    fs->emit(mk_iABC(OP_MOVE, it + 1, src, 0));
    fs->emit(mk_iABC(OP_CALL, it, 2, 0));
    int v = fs->reg();
    fs->emit(mk_iABC(OP_LOADNIL, v, 0, 0));
    int r = fs->reg();
    int a = fs->reg();
    int depth = a + 1; // 异常槽：[depth, maxstack) 全为本表达式死临时（it 低于 depth 存活）
    if (!fs->reserve_span(depth, 1, fs->cur_line))
        return 0;
    uint32_t head = fs->here();
    // 单步委托（A=it：连续寄存器 it/sendv/result/alive = it, it+1, it+2, it+3）：
    // 子产出 → r=值, a=TRUE；子耗尽 → r=return 值/NONE, a=FALSE。
    fs->emit(mk_misc(MISC_YIELD_FROM, it));
    uint32_t jdone = fs->emit(mk_iAsBx(OP_JMPF, a, 0));
    uint32_t y_pc = fs->here();
    fs->emit(mk_misc(MISC_YIELD, r));     // 挂起值上浮（逐项产出 / Future / 嵌套链）
    fs->emit(mk_misc(MISC_RESUMEVAL, v)); // 外层 send 值 / loop send 回的结果 → 转投子侧
    fs->emit(mk_iJ(OP_JMP, (int32_t)(head - fs->here() - 1)));
    uint32_t end = fs->here();
    // ---- 注入异常 handler ----（临时槽用 v/r/a——均低于 depth，不得触碰异常槽） ----
    uint32_t handler = fs->here();
    fs->emit(mk_iABx(OP_GETGLOBAL, v, fs->kstr(fs->intern_c("__co_alive"))));
    fs->emit(mk_iABC(OP_MOVE, v + 1, it, 0));
    fs->emit(mk_iABC(OP_CALL, v, 2, 0));
    uint32_t jdead = fs->emit(mk_iAsBx(OP_JMPF, v, 0)); // 子侧已死 → 原样上抛
    fs->emit(mk_iABx(OP_GETGLOBAL, r, fs->kstr(fs->intern_c("__yf_throw"))));
    fs->emit(mk_iABC(OP_MOVE, r + 1, it, 0));    // 实参1 = 子迭代器
    fs->emit(mk_iABC(OP_MOVE, r + 2, depth, 0)); // 实参2 = 异常（r+2 即异常槽）
    fs->emit(mk_iABC(OP_CALL, r, 3, 0));         // 自定义/协程委托 throw；普通迭代器向上传播
    // throw 后再次判定子侧：捕获异常后正常 return → 不 yield，直接取 return 值结束；
    // 仍存活 → 产出恢复值继续循环（对齐旧版跳到 post 复查 __co_alive 的三态）。
    fs->emit(mk_iABx(OP_GETGLOBAL, a, fs->kstr(fs->intern_c("__co_alive"))));
    fs->emit(mk_iABC(OP_MOVE, a + 1, it, 0));
    fs->emit(mk_iABC(OP_CALL, a, 2, 0));
    uint32_t jdone2 = fs->emit(mk_iAsBx(OP_JMPF, a, 0));
    fs->emit(mk_iJ(OP_JMP, (int32_t)(y_pc - fs->here() - 1))); // 跳回受保护的 MISC_YIELD，使后续 .throw() 仍受 TryBlock 委托
    uint32_t hdead = fs->here();
    fs->set_sbx(jdead, OP_JMPF, v, (int32_t)(hdead - jdead - 1));
    fs->emit(mk_misc(MISC_RERAISE, depth));
    fs->tryb.push_back({head, end, handler, (uint8_t)depth, fs->here()});
    fs->set_sbx(jdone, OP_JMPF, a, (int32_t)(fs->here() - jdone - 1));
    fs->set_sbx(jdone2, OP_JMPF, a, (int32_t)(fs->here() - jdone2 - 1)); // 注意寄存器 a 已被复查写入
    fs->emit(mk_iABC(OP_MOVE, dst, r, 0)); // 表达式值 = 子侧 return 值
    fs->nregs = depth + 1;
    return dst;
}

// gen_await_to(fs, dst, src)：await 脱糖（寄存器序列 = gen_yf_seq）。
int Codegen::gen_await_to(FnState *fs, int dst, int src) {
    fs->flags |= PF_GENERATOR; // async 语句出现即生成器化（await 宽松口径同）
    return gen_yf_seq(fs, dst, src, "__await_iter");
}

// ============ 语句 ============
// 语句边界清死槽（2026-12-04）：表达式临时寄存器在语句结束后不再被读取，但模块/
// 常驻函数帧的寄存器窗在帧存活期内一直是 GC 根——已弃的大对象/生成器会被最后一个
// 临时槽钉住到帧结束。这里在每条语句结束时把 [base, session) 的临时寄存器清
// VAL_NONE：base 是进入语句时的分配器水位（其下是 locals/外层构造状态），
// session 是本语句内水位峰值。只清死槽，不动活值；钉住范围从"整个帧生命周期"
// 缩到"一条语句"。
void Codegen::stmt(FnState *fs, Node *n) {
    if (!n)
        return;
    int base = fs->nregs;
    int saved_session = fs->nregs.session;
    fs->nregs.session = base;
    stmt_core(fs, n);
    int top = fs->nregs.session;
    // 尾部清零可省的两类：
    //  - return/break/continue/raise：其后的指令不可达；
    //  - Block：每个子语句自己的 stmt() 已清过 [base, child_top)，块级再清纯属重复
    //    （continue 跳过块尾、return 离帧的既有口径不变）。
    bool no_tail_clear = n->kind == NK_Block || n->kind == NK_Return || n->kind == NK_Break || n->kind == NK_Continue ||
                         n->kind == NK_Raise;
    if (!no_tail_clear && top > base && err.msg.empty()) {
        // 一条区间清零替代逐寄存器 N 条 LOADNIL（B=count；单语句临时窗 ≤ 250，u8 足够）
        fs->emit(mk_iABC(OP_LOADNIL, base, top - base, 0));
    }
    fs->nregs.v = base;
    fs->nregs.session = saved_session;
}

void Codegen::stmt_core(FnState *fs, Node *n) {
    if (!n || err.msg.size())
        return;
    GenGuard gg(stmt_depth, &err, n->line); // elif 链等按树深递归——护栏见 GenGuard
    if (!gg.ok)
        return;
    fs->cur_line = n->line;
    fs->cur_col = n->col;
    int base_nregs = fs->nregs;
    switch (n->kind) {
    case NK_Block:
        for (Node *s : n->kids) {
            stmt(fs, s);
            if (err.msg.size())
                return;
            fs->nregs = base_nregs;
        }
        return;
    case NK_Pass:
        return;
    case NK_Ann: // 注解语句（PEP 649）
        gen_ann_stmt(fs, n);
        fs->nregs = base_nregs;
        return;
    case NK_TypeAlias: { // 类型别名语句 type X = 值（PEP 695）：X = __type_alias__(…)
        int v = gen_type_alias(fs, n);
        if (err.msg.size())
            return;
        Node nm{};
        nm.kind = NK_Name;
        nm.str = n->str;
        nm.line = n->line;
        store_name(fs, &nm, v);
        fs->nregs = base_nregs;
        return;
    }
    case NK_ExprStmt:
        exp(fs, n->a);
        fs->nregs = base_nregs;
        return;
    case NK_Assign: {
        int v = exp(fs, n->a);
        if (err.msg.size())
            return;
        for (Node *t : n->kids) {
            store_target(fs, t, v);
            if (err.msg.size())
                return;
        }
        fs->nregs = base_nregs;
        return;
    }
    case NK_AugAssign: {
        gen_augassign(fs, n);
        fs->nregs = base_nregs;
        return;
    }
    case NK_If: {
        // elif 链迭代展开：原实现递归 stmt(n->c)，~2000 级 elif 会误触 GEN_MAX_DEPTH。
        std::vector<uint32_t> jends;
        Node *cur = n;
        while (true) {
            int c;
            uint32_t jf;
            int fused_reg = -1;
            if (try_fused_cmp_jmp(fs, cur->a, &jf, &fused_reg)) {
                if (err.msg.size())
                    return;
                c = fused_reg; // 已发出 FCMP+JMPF（占位），按同一 sbx 协议回填
            } else {
                if (err.msg.size())
                    return; // 融合内部已报错（如 too many registers）：不得再编译一次
                c = exp(fs, cur->a);
                if (err.msg.size())
                    return;
                jf = fs->emit(mk_iAsBx(OP_JMPF, c, 0));
            }
            for (Node *s : cur->kids) {
                stmt(fs, s);
                if (err.msg.size())
                    return;
                fs->nregs = base_nregs;
            }
            Node *els = cur->c;
            if (els && els->kind == NK_If) { // 下一级 elif：先跨过本轮 jend JMP
                jends.push_back(fs->emit(mk_iJ(OP_JMP, 0)));
                fs->set_sbx(jf, OP_JMPF, c, (int32_t)(fs->here() - jf - 1));
                cur = els;
                fs->nregs = base_nregs;
                continue;
            }
            if (els && els->kind == NK_Block) { // else 块
                jends.push_back(fs->emit(mk_iJ(OP_JMP, 0)));
                fs->set_sbx(jf, OP_JMPF, c, (int32_t)(fs->here() - jf - 1));
                for (Node *s : els->kids) {
                    stmt(fs, s);
                    if (err.msg.size())
                        return;
                    fs->nregs = base_nregs;
                }
                break;
            }
            if (els) { // else 单语句
                jends.push_back(fs->emit(mk_iJ(OP_JMP, 0)));
                fs->set_sbx(jf, OP_JMPF, c, (int32_t)(fs->here() - jf - 1));
                stmt(fs, els);
                if (err.msg.size())
                    return;
                break;
            }
            // 无 else：JMPF 直接落到链尾
            fs->set_sbx(jf, OP_JMPF, c, (int32_t)(fs->here() - jf - 1));
            break;
        }
        for (uint32_t j : jends)
            fs->code[j] = mk_iJ(OP_JMP, (int32_t)(fs->here() - j - 1));
        fs->nregs = base_nregs;
        return;
    }
    case NK_While: {
        uint32_t head = fs->here();
        int c;
        uint32_t jexit;
        int fused_reg = -1;
        if (try_fused_cmp_jmp(fs, n->a, &jexit, &fused_reg)) {
            if (err.msg.size())
                return;
            c = fused_reg; // 占位 JMPF 的被测寄存器 = 慢路径 dst（不成立时执行且恒 FALSE）  // 占位
        } else {
            if (err.msg.size())
                return;
            c = exp(fs, n->a);
            if (err.msg.size())
                return;
            jexit = fs->emit(mk_iAsBx(OP_JMPF, c, 0));
        }
        fs->loops.push_back({head, {}});
        for (Node *s : n->kids) {
            stmt(fs, s);
            if (err.msg.size())
                return;
            fs->nregs = base_nregs;
        }
        fs->emit(mk_iJ(OP_JMP, (int32_t)(head - fs->here() - 1)));
        fs->set_sbx(jexit, OP_JMPF, c, (int32_t)(fs->here() - jexit - 1));
        if (n->c) { // else：正常耗尽路径
            // CPython：else 子句不在循环体内——先弹出本循环上下文，else 里的 break/continue
            // 绑定到外层循环；本循环体的 break 目标仍是 else 结束处（审计-11 H14a）。
            LoopCtx lp = fs->loops.back();
            fs->loops.pop_back();
            for (Node *s : n->c->kids) {
                stmt(fs, s);
                if (err.msg.size())
                    return;
                fs->nregs = base_nregs;
            }
            for (uint32_t pc : lp.break_pcs)
                fs->code[pc] = mk_iJ(OP_JMP, (int32_t)(fs->here() - pc - 1));
            fs->nregs = base_nregs;
            return;
        }
        patch_breaks(fs);
        fs->loops.pop_back();
        fs->nregs = base_nregs;
        return;
    }
    case NK_For: {
        if (n->async_stmt) {
            // it = obj.__aiter__（同步调用，3.10 语义）
            int src = exp(fs, n->b);
            if (err.msg.size())
                return;
            int it = fs->reg();
            fs->kname_op(OP_GETFIELD, it, src, fs->intern_c("__aiter__"));
            fs->emit(mk_iABC(OP_CALL, it, 1, 0));
            int val = fs->reg();
            uint8_t adep = (uint8_t)(val + 1 > (int)fs->locals.size() ? val + 1 : fs->locals.size());
            uint32_t head = fs->here();
            fs->tryb.push_back({head, 0, 0, adep, 0});
            size_t tb_idx = fs->tryb.size() - 1;
            int f = fs->reg();
            fs->kname_op(OP_GETFIELD, f, it, fs->intern_c("__anext__"));
            fs->emit(mk_iABC(OP_CALL, f, 1, 0));
            int ad = fs->reg();
            f = gen_await_to(fs, ad, f);
            uint32_t end = fs->here();
            fs->emit(mk_iABC(OP_MOVE, val, f, 0));
            store_target(fs, n->a, val);
            if (err.msg.size())
                return;
            fs->nregs = adep + 1; // 保护异常槽：body 临时自 adep+1 起
            fs->loops.push_back({head, {}});
            for (Node *s : n->kids) {
                stmt(fs, s);
                if (err.msg.size())
                    return;
                fs->nregs = adep + 1;
            }
            fs->emit(mk_iJ(OP_JMP, (int32_t)(head - fs->here() - 1)));
            uint32_t jexit = fs->emit(mk_iJ(OP_JMP, 0)); // 占位（正常路径恒走异常出口）
            uint32_t handler = fs->here();
            {
                int m = fs->reg();
                fs->emit(mk_iABx(OP_GETGLOBAL, m, fs->kstr(fs->intern_c("__exc_match__"))));
                // __exc_match__(cls_or_tuple, exc)：类在前、异常在后（except 匹配同序）
                fs->emit(mk_iABx(OP_GETGLOBAL, m + 1, fs->kstr(fs->intern_c("StopAsyncIteration"))));
                fs->emit(mk_iABC(OP_MOVE, m + 2, adep, 0));
                fs->emit(mk_iABC(OP_CALL, m, 3, 0));
                uint32_t jdone2 = fs->emit(mk_iAsBx(OP_JMPT, m, 0)); // 匹配 → 耗尽
                fs->emit(mk_misc(MISC_RERAISE, adep));
                fs->set_sbx(jdone2, OP_JMPT, m, (int32_t)(fs->here() - jdone2 - 1));
                fs->nregs = m + 1;
            }
            fs->tryb[tb_idx].end = end;
            fs->tryb[tb_idx].handler = handler;
            fs->tryb[tb_idx].hend = fs->here();
            fs->code[jexit] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jexit - 1));
            if (n->c) {
                // else 不在循环体内：先弹本循环上下文（break/continue 绑定外层；审计-11 H14a）
                LoopCtx lp = fs->loops.back();
                fs->loops.pop_back();
                for (Node *s : n->c->kids) {
                    stmt(fs, s);
                    if (err.msg.size())
                        return;
                    fs->nregs = adep + 1;
                }
                for (uint32_t pc : lp.break_pcs)
                    fs->code[pc] = mk_iJ(OP_JMP, (int32_t)(fs->here() - pc - 1));
                fs->nregs = base_nregs;
                return;
            }
            patch_breaks(fs);
            fs->loops.pop_back();
            fs->nregs = base_nregs;
            return;
        }
        int src = exp(fs, n->b);
        if (err.msg.size())
            return;
        fs->nregs = src + 3;
        int val_alloc = fs->reg(); // = src+3（状态块之后的临时槽）
        int val = val_alloc;
        bool direct_local = false;
        if (n->a && n->a->kind == NK_Name && !n->a->star && !n->a->unpack && !fs->is_class_body) {
            Res tr = resolve(fs, n->a->str, true);
            if (tr.k == Res::LOCAL && tr.idx < src) {
                val = tr.idx;
                direct_local = true; // FORLOOP 直接写局部变量槽，省掉逐次 MOVE 搬运
            }
        }
        uint32_t jprep = fs->emit(mk_iAsBx(OP_FORPREP, src, 0)); // sBx 占位（空循环/出口偏移）
        uint32_t head = fs->here();
        fs->emit(mk_iABC(OP_FORLOOP, src, val, 0));
        uint32_t jexit = fs->emit(mk_iJ(OP_JMP, 0));
        if (!direct_local)
            store_target(fs, n->a, val);
        if (err.msg.size())
            return;
        fs->loops.push_back({head, {}});
        for (Node *s : n->kids) {
            stmt(fs, s);
            if (err.msg.size())
                return;
            fs->nregs = val_alloc + 1;
        }
        fs->emit(mk_iJ(OP_JMP, (int32_t)(head - fs->here() - 1)));
        fs->code[jexit] = mk_iJ(OP_JMP, (int32_t)(fs->here() - jexit - 1));
        fs->set_sbx(jprep, OP_FORPREP, src, (int32_t)(fs->here() - jprep - 1));
        if (n->c) {
            // else 不在循环体内：先弹本循环上下文（break/continue 绑定外层；审计-11 H14a）
            LoopCtx lp = fs->loops.back();
            fs->loops.pop_back();
                for (Node *s : n->c->kids) {
                    stmt(fs, s);
                    if (err.msg.size())
                        return;
                    fs->nregs = val_alloc + 1;
                }
            for (uint32_t pc : lp.break_pcs)
                fs->code[pc] = mk_iJ(OP_JMP, (int32_t)(fs->here() - pc - 1));
            fs->nregs = base_nregs;
            return;
        }
        patch_breaks(fs);
        fs->loops.pop_back();
        fs->nregs = base_nregs;
        return;
    }
    case NK_Def:
        gen_def(fs, n, true);
        fs->nregs = base_nregs;
        return;
    case NK_Class:
        gen_class(fs, n, true);
        fs->nregs = base_nregs;
        return;
    case NK_Return: {
        int r;
        bool tail_cand =
            n->a && n->a->kind == NK_Call && fs->finallies.empty() && fs->try_depth == 0 && !(fs->flags & PF_GENERATOR);
        if (n->a) {
            r = exp(fs, n->a);
            if (err.msg.size())
                return;
        } else {
            r = fs->reg();
            fs->emit(mk_iABC(OP_LOADNIL, r, 0, 0));
        }
        if (tail_cand && fs->here() > 0) {
            Instruction li = fs->code[fs->here() - 1];
            if ((li & 0x7F) == (Instruction)OP_CALL && i_a(li) == (uint8_t)r)
                fs->code[fs->here() - 1] = (li & ~(Instruction)0x7F) | (Instruction)OP_TAILCALL;
        }
        emit_finally_chain(fs);
        if (err.msg.size())
            return;
        fs->emit(mk_iABC(OP_RETURN, r, 0, 0));
        fs->nregs = base_nregs;
        return;
    }
    case NK_Break: {
        if (fs->loops.empty()) {
            *fs->err = {n->line, "'break' outside loop"};
            return;
        }
        emit_finally_chain(fs, loop_finally_from(fs));
        if (err.msg.size())
            return;
        { // 跳转前的临时寄存器清理：内联 finally/with 退出可能留下结果临时槽，不清会被帧钉住
            int top = fs->nregs.session;
            if (top > base_nregs)
                fs->emit(mk_iABC(OP_LOADNIL, base_nregs, top - base_nregs, 0));
            fs->nregs = base_nregs;
        }
        fs->loops.back().break_pcs.push_back(fs->emit(mk_iJ(OP_JMP, 0)));
        return;
    }
    case NK_Continue: {
        if (fs->loops.empty()) {
            *fs->err = {n->line, "'continue' outside loop"};
            return;
        }
        emit_finally_chain(fs, loop_finally_from(fs)); // 同 break：只退本循环内的层
        if (err.msg.size())
            return;
        { // 同 break：清 finally 内联产生的临时槽后再跳回循环头
            int top = fs->nregs.session;
            if (top > base_nregs)
                fs->emit(mk_iABC(OP_LOADNIL, base_nregs, top - base_nregs, 0));
            fs->nregs = base_nregs;
        }
        fs->emit(mk_iJ(OP_JMP, (int32_t)(fs->loops.back().cont_pc - fs->here() - 1)));
        return;
    }
    case NK_Global:
    case NK_Nonlocal:
        return; // 预扫描已处理
    case NK_Import: {
        for (Node *im : n->kids) {
            int f = fs->reg();
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__import__"))));
            fs->emit(mk_iABx(OP_LOADK, f + 1, fs->kstr(im->str)));
            fs->emit(mk_iABC(OP_CALL, f, 2, 0));
            // import a.b：__import__ 返回完整模块 a.b；无别名时再导入顶层包 a 绑定之
            Str *bindto = !im->names.empty() ? im->names[0] : im->str;
            if (im->names.empty()) {
                uint32_t dl = 0;
                while (dl < im->str->len && im->str->data[dl] != '.')
                    dl++;
                if (dl < im->str->len) {
                    bindto = pyl_str_new(vm, im->str->data, dl, true);
                    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__import__"))));
                    fs->emit(mk_iABx(OP_LOADK, f + 1, fs->kstr(bindto)));
                    fs->emit(mk_iABC(OP_CALL, f, 2, 0));
                }
            }
            Node nm{};
            nm.kind = NK_Name;
            nm.str = bindto;
            nm.line = n->line;
            store_name(fs, &nm, f);
            fs->nregs = f; // 临时寄存器回收：每项 import 复用同一槽（审计-11 M10）
        }
        fs->nregs = base_nregs;
        return;
    }
    case NK_ImportFrom: {
        if (n->star) { // from x import *：导入并整表并入当前 env（跳过 '_' 前缀）
            int f = fs->reg();
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__import_star__"))));
            fs->emit(mk_iABx(OP_LOADK, f + 1, fs->kstr(n->str)));
            fs->emit(mk_iABC(OP_CALL, f, 2, 0));
            fs->nregs = f + 1;
            fs->nregs = base_nregs;
            return;
        }
        if (n->op >= 1 && n->str->len == (uint32_t)n->op) {
            for (size_t i = 0; i + 1 < n->names.size(); i += 2) {
                Str *nm = n->names[i];
                Str *asname = n->names[i + 1];
                int f = fs->reg();
                fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__import_rel__"))));
                fs->emit(mk_iABx(OP_LOADK, f + 1, fs->kstr(n->str)));
                fs->emit(mk_iABx(OP_LOADK, f + 2, fs->kstr(nm)));
                fs->emit(mk_iABC(OP_CALL, f, 3, 0));
                Node tgt{};
                tgt.kind = NK_Name;
                tgt.str = asname ? asname : nm;
                tgt.line = n->line;
                store_name(fs, &tgt, f);
                fs->nregs = f; // 临时寄存器回收（审计-11 M10）
            }
            fs->nregs = base_nregs;
            return;
        }
        int mod = fs->reg();
        if (!fs->reserve_span(mod, 2, n->line))
            return;
        fs->emit(mk_iABx(OP_GETGLOBAL, mod, fs->kstr(fs->intern_c("__import__"))));
        fs->emit(mk_iABx(OP_LOADK, mod + 1, fs->kstr(n->str)));
        fs->emit(mk_iABC(OP_CALL, mod, 2, 0));
        for (size_t i = 0; i + 1 < n->names.size(); i += 2) {
            Str *nm = n->names[i];
            Str *asname = n->names[i + 1];
            int f = fs->reg();
            if (!fs->reserve_span(f, 5, n->line))
                return;
            // 取值走 __import_from__（CPython IMPORT_FROM 同型）：模块属性缺失且模块为包时回退导入子模块
            fs->nregs = f + 5; // 实参位 f+1..f+3：写之前抬高水位（maxstack 依据是峰值）
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__import_from__"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, mod, 0));
            fs->emit(mk_iABx(OP_LOADK, f + 2, fs->kstr(n->str)));
            fs->emit(mk_iABx(OP_LOADK, f + 3, fs->kstr(nm)));
            fs->nregs = f + 1;
            fs->emit(mk_iABC(OP_CALL, f, 4, 0));
            Node tgt{};
            tgt.kind = NK_Name;
            tgt.str = asname ? asname : nm;
            tgt.line = n->line;
            store_name(fs, &tgt, f);
            fs->nregs = f; // 临时寄存器回收（审计-11 M10）
        }
        fs->nregs = base_nregs;
        return;
    }
    case NK_Raise: {
        if (!n->a) {
            // 裸 raise：RERAISE k=1 由运行期取当前活跃异常（except / 异常传播中的 finally / 被调函数
            // 均可重抛；无活跃异常则 RuntimeError——CPython 同，不再编译期拒绝）。
            fs->emit(mk_misc(MISC_RERAISE, 0, 0, 1));
            return;
        }
        int r = exp(fs, n->a);
        if (err.msg.size())
            return;
        if (n->b) {
            int rc = exp(fs, n->b); // 求值序：先 A 后 B（CPython 同）
            if (err.msg.size())
                return;
            fs->emit(mk_misc(MISC_RAISE, r, rc, 1));
        } else {
            fs->emit(mk_misc(MISC_RAISE, r));
        }
        fs->nregs = base_nregs;
        return;
    }
    case NK_Match:
        gen_match(fs, n);
        fs->nregs = base_nregs;
        return;
    case NK_Try:
        gen_try(fs, n);
        fs->nregs = base_nregs;
        return;
    case NK_Assert: {
        int c = exp(fs, n->a);
        if (err.msg.size())
            return;
        uint32_t jok = fs->emit(mk_iAsBx(OP_JMPT, c, 0));
        int f = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("AssertionError"))));
        if (n->b) {
            int m = exp(fs, n->b);
            if (err.msg.size())
                return;
            fs->emit(mk_iABC(OP_MOVE, f + 1, m, 0));
            fs->emit(mk_iABC(OP_CALL, f, 2, 0));
        }
        fs->emit(mk_misc(MISC_RAISE, f));
        fs->set_sbx(jok, OP_JMPT, c, (int32_t)(fs->here() - jok - 1));
        fs->nregs = base_nregs;
        return;
    }
    case NK_With:
        gen_with(fs, n);
        fs->nregs = base_nregs;
        return;
    case NK_Del: {
        if (n->a->kind == NK_Name) {
            Res r = resolve(fs, n->a->str, true);
            // 局部名写 VAL_UNDEF（不是 None）：调度循环的 chk_def 在后续任何读取点抛
            // "local variable referenced before assignment"；先自读一次让重复 del 也报错（审计-11 L5）。
            if (r.k == Res::LOCAL) {
                if (fs->is_class_body)
                    fs->class_assigned.erase(n->a->str);
                fs->emit(mk_iABC(OP_MOVE, r.idx, r.idx, 0)); // k=0：UNDEF 即 chk_def
                fs->emit(mk_iABx(OP_LOADK, r.idx, fs->kconst(VAL_UNDEF)));
            } else if (r.k == Res::GLOBAL) {
                // 真删除：__delglobal__(name) 经调用帧 env 删除模块绑定
                int f = fs->reg();
                fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__delglobal__"))));
                fs->emit(mk_iABx(OP_LOADK, f + 1, fs->kstr(n->a->str)));
                fs->emit(mk_iABC(OP_CALL, f, 2, 0));
                fs->nregs = f + 1;
            } else
                *fs->err = {n->line, "cannot delete this name"};
        } else if (n->a->kind == NK_Attribute) {
            int obj = exp(fs, n->a->a);
            if (err.msg.size())
                return;
            int f = fs->reg();
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("delattr"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, obj, 0));
            fs->emit(mk_iABx(OP_LOADK, f + 2, fs->kstr(n->a->str)));
            fs->emit(mk_iABC(OP_CALL, f, 3, 0));
        } else if (n->a->kind == NK_Subscript) {
            int obj = exp(fs, n->a->a);
            if (err.msg.size())
                return;
            int key;
            if (n->a->b->kind == NK_Slice) { // del l[1:3]
                key = gen_slice_value(fs, n->a->b);
                if (err.msg.size())
                    return;
            } else {
                key = exp(fs, n->a->b);
                if (err.msg.size())
                    return;
            }
            int f = fs->reg();
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__delitem__"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, obj, 0));
            fs->emit(mk_iABC(OP_MOVE, f + 2, key, 0));
            fs->emit(mk_iABC(OP_CALL, f, 3, 0));
            fs->nregs = f + 1;
        } else {
            *fs->err = {n->line, "cannot delete this target"};
        }
        return;
    }
    default:
        *fs->err = {n->line, "internal: bad stmt node"};
        return;
    }
}

void Codegen::patch_breaks(FnState *fs) {
    LoopCtx &lp = fs->loops.back();
    for (uint32_t pc : lp.break_pcs)
        fs->code[pc] = mk_iJ(OP_JMP, (int32_t)(fs->here() - pc - 1));
    lp.break_pcs.clear();
}

void Codegen::gen_augassign(FnState *fs, Node *n) {
    Node *t = n->a;
    if (t->kind == NK_Name) {
        // 装载 → 运算 → 存回
        Res r = resolve(fs, t->str);
        int cur = fs->reg();
        switch (r.k) {
        case Res::LOCAL:
            fs->emit(mk_iABC(OP_MOVE, cur, r.idx, 0));
            break;
        case Res::UPVAL:
            fs->emit(mk_iABC(OP_GETUPVAL, cur, r.idx + 1, 0));
            break;
        case Res::GLOBAL:
            fs->emit(mk_iABx(OP_GETGLOBAL, cur, fs->kstr(t->str)));
            break;
        }
        if ((n->op == P_PLUS || n->op == P_MINUS || n->op == P_STAR) && n->b && n->b->kind == NK_Num && n->b->op == 0 &&
            n->b->ival >= -65535 && n->b->ival <= 65535) {
            Op io = n->op == P_PLUS ? OP_IADDI : n->op == P_MINUS ? OP_ISUBI : OP_IMULI;
            fs->emit(mk_iAsBx(io, cur, (int32_t)n->b->ival));
        } else {
            int rhs = exp(fs, n->b);
            if (err.msg.size())
                return;
            fs->emit(mk_iABCk(pop_to_op(n->op), cur, cur, rhs));
        }
        store_name(fs, t, cur);
        fs->nregs = cur + 1;
        return;
    }
    if (t->kind == NK_Attribute) {
        int obj = exp(fs, t->a);
        if (err.msg.size())
            return;
        int cur = fs->reg();
        fs->kname_op(OP_GETFIELD, cur, obj, t->str);
        if ((n->op == P_PLUS || n->op == P_MINUS || n->op == P_STAR) && n->b && n->b->kind == NK_Num && n->b->op == 0 &&
            n->b->ival >= -65535 && n->b->ival <= 65535) {
            Op io = n->op == P_PLUS ? OP_IADDI : n->op == P_MINUS ? OP_ISUBI : OP_IMULI;
            fs->emit(mk_iAsBx(io, cur, (int32_t)n->b->ival));
        } else {
            int rhs = exp(fs, n->b);
            if (err.msg.size())
                return;
            fs->emit(mk_iABCk(pop_to_op(n->op), cur, cur, rhs));
        }
        fs->kname_op(OP_SETFIELD, cur, obj, t->str);
        fs->nregs = obj + 1;
        return;
    }
    if (t->kind == NK_Subscript) {
        int obj = exp(fs, t->a);
        if (err.msg.size())
            return;
        int key = t->b->kind == NK_Slice ? gen_slice_value(fs, t->b) : exp(fs, t->b);
        if (err.msg.size())
            return;
        int cur = fs->reg();
        fs->emit(mk_iABC(OP_GETTABLE, cur, obj, key));
        if ((n->op == P_PLUS || n->op == P_MINUS || n->op == P_STAR) && n->b && n->b->kind == NK_Num && n->b->op == 0 &&
            n->b->ival >= -65535 && n->b->ival <= 65535) {
            Op io = n->op == P_PLUS ? OP_IADDI : n->op == P_MINUS ? OP_ISUBI : OP_IMULI;
            fs->emit(mk_iAsBx(io, cur, (int32_t)n->b->ival));
        } else {
            int rhs = exp(fs, n->b);
            if (err.msg.size())
                return;
            fs->emit(mk_iABCk(pop_to_op(n->op), cur, cur, rhs));
        }
        fs->emit(mk_iABC(OP_SETTABLE, obj, key, cur));
        fs->nregs = obj + 1;
        return;
    }
    *fs->err = {n->line, "invalid augmented assignment target"};
}

// ============ 模式匹配============
// 主体求值一次存寄存器 vreg（整个 match 存活：nregs 恒 ≥ vreg+1，case 体后不复位到 vreg 以下）。
void Codegen::gen_pattern(FnState *fs, Node *pat, int vreg, std::vector<uint32_t> *fails) {
    if (err.msg.size())
        return;
    fs->cur_line = pat->line;
    fs->cur_col = pat->col;
    switch (pat->kind) {
    case NK_Name:
        if (pat->str == fs->intern_c("_"))
            return;                // 通配
        store_name(fs, pat, vreg); // 捕获
        return;
    case NK_PatAs: { // p as name：内层匹配成功后整体捕获（失败跳转由内层收集）
        gen_pattern(fs, pat->a, vreg, fails);
        if (err.msg.size())
            return;
        store_name(fs, pat, vreg);
        return;
    }
    case NK_Num:
    case NK_Str:
    case NK_UnaryOp:
    case NK_Attribute: { // 字面量 / 点分值模式：求值 ==
        int t = exp(fs, pat);
        if (err.msg.size())
            return;
        int r = fs->reg();
        fs->emit(mk_iABC(OP_ISEQ, r, vreg, t));
        fails->push_back(fs->emit(mk_iAsBx(OP_JMPF, r, 0)));
        fs->nregs = vreg + 1;
        return;
    }
    // PEP 634：None/True/False 字面量模式按 identity 比较（1 不匹配 True）
    case NK_None:
    case NK_True:
    case NK_False: {
        int t = exp(fs, pat);
        if (err.msg.size())
            return;
        int r = fs->reg();
        fs->emit(mk_iABC(OP_ISID, r, vreg, t));
        fails->push_back(fs->emit(mk_iAsBx(OP_JMPF, r, 0)));
        fs->nregs = vreg + 1;
        return;
    }
    case NK_PatOr: { // 备选逐个试；非末位失败跳下一备选，成功跳末位之后
        std::vector<uint32_t> oks;
        for (size_t i = 0; i + 1 < pat->kids.size(); i++) {
            std::vector<uint32_t> local;
            gen_pattern(fs, pat->kids[i], vreg, &local);
            if (err.msg.size())
                return;
            oks.push_back(fs->emit(mk_iJ(OP_JMP, 0)));
            uint32_t next_alt = fs->here();
            for (uint32_t j : local) // 本备选失败 → 下一备选
                fs->set_sbx(j, (Op)i_op(fs->code[j]), i_a(fs->code[j]), (int32_t)(next_alt - j - 1));
        }
        gen_pattern(fs, pat->kids.back(), vreg, fails);
        if (err.msg.size())
            return;
        uint32_t after = fs->here();
        for (uint32_t j : oks)
            fs->code[j] = mk_iJ(OP_JMP, (int32_t)(after - j - 1));
        return;
    }
    case NK_PatSeq: { // __match_seq(v, nmin, nmax) → 序列|None；nmax=-1 任意上界
        int nmin = 0, star_i = -1;
        for (size_t i = 0; i < pat->kids.size(); i++) {
            if (pat->kids[i]->star)
                star_i = (int)i;
            else
                nmin++;
        }
        int nmax = star_i >= 0 ? -1 : nmin;
        int f = fs->reg();
        if (!fs->reserve_span(f, 4, pat->line))
            return;
        fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__match_seq"))));
        fs->emit(mk_iABC(OP_MOVE, f + 1, vreg, 0));
        load_int(fs, f + 2, nmin);
        load_int(fs, f + 3, nmax);
        fs->emit(mk_iABC(OP_CALL, f, 4, 0));
        int isn = fs->reg();
        fs->emit(mk_iABC(OP_ISNONE, isn, f, 0));
        fails->push_back(fs->emit(mk_iAsBx(OP_JMPT, isn, 0)));
        int idx = fs->reg();
        int pos = 0;
        int nafter = star_i >= 0 ? (int)pat->kids.size() - star_i - 1 : 0;
        for (size_t i = 0; i < pat->kids.size(); i++) {
            Node *el = pat->kids[i];
            if (el->star) { // 中段捕获：__match_star(seq, before, after)
                if (el->str != fs->intern_c("_")) {
                    int g = fs->reg();
                    fs->emit(mk_iABx(OP_GETGLOBAL, g, fs->kstr(fs->intern_c("__match_star"))));
                    fs->emit(mk_iABC(OP_MOVE, g + 1, f, 0));
                    load_int(fs, g + 2, pos);
                    load_int(fs, g + 3, nafter);
                    fs->emit(mk_iABC(OP_CALL, g, 4, 0));
                    store_name(fs, el, g);
                    fs->nregs = g + 1;
                }
                continue; // 星号自身必匹配（长度检查已过）
            }
            // 星号前的元素按正向下标；星号后的元素按负向下标（旧版沿用 pos → 错取星后剩余段开头）
            int p = pos;
            if (star_i >= 0 && (int)i > star_i)
                p = (int)i - star_i - 1 - nafter;
            load_int(fs, idx, p);
            fs->emit(mk_iABC(OP_GETTABLE, idx, f, idx));
            gen_pattern(fs, el, idx, fails);
            if (err.msg.size())
                return;
            pos++;
            fs->nregs = idx + 1;
        }
        fs->nregs = vreg + 1;
        return;
    }
    case NK_PatMap: { // __match_map(v) → dict|None；逐键存在性 + 值递归（部分匹配）
        // **rest：__match_rest(d, 排除键列表) → 剩余子 dict 绑定
        int f = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__match_map"))));
        fs->emit(mk_iABC(OP_MOVE, f + 1, vreg, 0));
        fs->emit(mk_iABC(OP_CALL, f, 2, 0));
        int isn = fs->reg();
        fs->emit(mk_iABC(OP_ISNONE, isn, f, 0));
        fails->push_back(fs->emit(mk_iAsBx(OP_JMPT, isn, 0)));
        bool has_rest = pat->b != nullptr;
        int keys = 0; // rest 场景：排除键列表寄存器
        if (has_rest) {
            keys = fs->reg();
            fs->emit(mk_iABC(OP_NEWLIST, keys, 0, 0));
        }
        const int pm_loop_base = fs->nregs; // 每项临时寄存器水位复位（防逐个元素泄漏；L8）
        for (size_t i = 0; i < pat->kids.size(); i++) {
            fs->nregs = pm_loop_base;
            Node *pair = pat->kids[i];
            int k = exp(fs, pair->a); // 键常量（str/int[大整数]/bool/None；-int 一元）
            if (err.msg.size())
                return;
            if (has_rest)
                fs->emit(mk_iABC(OP_LIST_APPEND, keys, k, 0)); // A=list B=elem
            int r = fs->reg();
            fs->emit(mk_iABC(OP_IN, r, k, f));
            fails->push_back(fs->emit(mk_iAsBx(OP_JMPF, r, 0)));
            int v = fs->reg();
            fs->emit(mk_iABC(OP_GETTABLE, v, f, k));
            gen_pattern(fs, pair->b, v, fails);
            if (err.msg.size())
                return;
        }
        fs->nregs = pm_loop_base;
        if (has_rest) {          // rest = __match_rest(源 dict, 排除键)
            Node *rest = pat->b; // NK_Name（dstar 标记；_ 不绑定）
            bool wildcard = rest->str->len == 1 && rest->str->data[0] == '_';
            if (!wildcard) {
                int g = fs->reg();
                fs->nregs = g + 3; // 预留 g+1/g+2 实参槽（maxstack 峰值；L8）
                fs->emit(mk_iABx(OP_GETGLOBAL, g, fs->kstr(fs->intern_c("__match_rest"))));
                fs->emit(mk_iABC(OP_MOVE, g + 1, f, 0));
                fs->emit(mk_iABC(OP_MOVE, g + 2, keys, 0));
                fs->emit(mk_iABC(OP_CALL, g, 3, 0));
                store_name(fs, rest, g);
            }
        }
        fs->nregs = vreg + 1;
        return;
    }
    case NK_ClassPat: { // isinstance 过滤 + 逐属性 __match_attr（缺失→哨兵→fail）
        int cls = exp(fs, pat->a);
        if (err.msg.size())
            return;
        int f = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("isinstance"))));
        fs->emit(mk_iABC(OP_MOVE, f + 1, vreg, 0));
        fs->emit(mk_iABC(OP_MOVE, f + 2, cls, 0));
        fs->emit(mk_iABC(OP_CALL, f, 3, 0));
        fails->push_back(fs->emit(mk_iAsBx(OP_JMPF, f, 0)));
        int ma = 0;
        int npos = (int)pat->ival;
        if (npos > 0) { // ma = cls.__match_args__（类型属性）
            ma = fs->reg();
            fs->kname_op(OP_GETFIELD, ma, cls, fs->intern_c("__match_args__"));
        }
        size_t total = pat->names.size() + (size_t)npos;
        const int cp_loop_base = fs->nregs; // 每项临时寄存器水位复位（L8）
        for (size_t i = 0; i < total; i++) {
            fs->nregs = cp_loop_base;
            int a, g = -1;
            if (i < (size_t)npos) { // 属性名经 __match_posattr（越界 TypeError，CPython 形态）
                g = fs->reg();      // 先占名值槽，再开 __match_attr 帧防重叠
                fs->nregs = g + 5;  // 预留实参槽 g+1..g+4（maxstack 峰值）
                fs->emit(mk_iABx(OP_GETGLOBAL, g, fs->kstr(fs->intern_c("__match_posattr"))));
                fs->emit(mk_iABC(OP_MOVE, g + 1, cls, 0));
                fs->emit(mk_iABC(OP_MOVE, g + 2, ma, 0));
                load_int(fs, g + 3, (int64_t)i);
                load_int(fs, g + 4, (int64_t)npos);
                fs->emit(mk_iABC(OP_CALL, g, 5, 0));
                fs->nregs = g + 1; // 结果在 g，实参位释放
            }
            a = fs->reg();
            fs->nregs = a + 3; // 实参 a+1/a+2（maxstack 峰值）
            fs->emit(mk_iABx(OP_GETGLOBAL, a, fs->kstr(fs->intern_c("__match_attr"))));
            fs->emit(mk_iABC(OP_MOVE, a + 1, vreg, 0));
            if (g >= 0)
                fs->emit(mk_iABC(OP_MOVE, a + 2, g, 0));
            else
                fs->emit(mk_iABx(OP_LOADK, a + 2, fs->kstr(pat->names[i - npos])));
            fs->emit(mk_iABC(OP_CALL, a, 3, 0));
            fs->nregs = a + 1;
            int s = fs->reg();
            fs->emit(mk_iABx(OP_LOADK, s, fs->kstr(fs->intern_c("@__match_missing__"))));
            int r = fs->reg();
            fs->emit(mk_iABC(OP_ISID, r, a, s));
            fails->push_back(fs->emit(mk_iAsBx(OP_JMPT, r, 0)));
            gen_pattern(fs, pat->kids[i], a, fails);
            if (err.msg.size())
                return;
        }
        fs->nregs = vreg + 1;
        return;
    }
    default:
        *fs->err = {pat->line, "invalid pattern"};
    }
}

void Codegen::gen_match(FnState *fs, Node *n) {
    int vreg = fs->reg(); // 主体槽
    exp_to(fs, n->a, vreg);
    if (err.msg.size())
        return;
    std::vector<uint32_t> exits;
    for (size_t ci = 0; ci < n->kids.size(); ci++) {
        Node *cs = n->kids[ci];
        std::vector<uint32_t> fails;
        gen_pattern(fs, cs->a, vreg, &fails);
        if (err.msg.size())
            return;
        if (cs->b) { // 守卫：失败 → 下一 case
            fs->cur_line = cs->b->line;
            fs->cur_col = cs->b->col;
            int g = exp(fs, cs->b);
            if (err.msg.size())
                return;
            fails.push_back(fs->emit(mk_iAsBx(OP_JMPF, g, 0)));
            fs->nregs = vreg + 1;
        }
        for (Node *s : cs->kids) {
            stmt(fs, s);
            if (err.msg.size())
                return;
            fs->nregs = vreg + 1;
        }
        if (ci + 1 < n->kids.size())
            exits.push_back(fs->emit(mk_iJ(OP_JMP, 0))); // 体完 → match 出口（无贯穿）
        uint32_t ftgt = fs->here();
        for (uint32_t j : fails) // 本 case 全部失败点 → 下一 case
            fs->set_sbx(j, (Op)i_op(fs->code[j]), i_a(fs->code[j]), (int32_t)(ftgt - j - 1));
    }
    uint32_t end = fs->here();
    for (uint32_t j : exits)
        fs->code[j] = mk_iJ(OP_JMP, (int32_t)(end - j - 1));
}

void Codegen::gen_try(FnState *fs, Node *n) {
    // 异常槽水位 = 当前活跃寄存器峰值
    uint8_t depth = (uint8_t)(fs->nregs > (int)fs->locals.size() ? fs->nregs : fs->locals.size());
    bool has_finally = n->b != nullptr;
    fs->try_depth++;
    size_t body_gid = try_group_new(fs, fs->here(), depth);
    try_group_open(fs, body_gid);
    if (has_finally) {
        fs->finallies.push_back({n->b, -1, false, (int)fs->loops.size(), (int)body_gid}); // try 体/子句编译期内联可见
    }
    for (Node *s : n->kids) {
        stmt(fs, s);
        if (err.msg.size())
            return;
    }
    try_group_close_active(fs, body_gid);
    uint32_t j_after = fs->emit(mk_iJ(OP_JMP, 0));
    uint32_t handler = fs->here();
    try_group_set_handler(fs, body_gid, handler);
    // finally 存在时，handler（except 子句）与 else 整体再包一层 TryBlock：
    // 旧版只在各路径末尾内联 finally，except/else 中途抛错直接把异常交给外层 → finally 完全不执行。
    size_t outer_gid = 0;
    if (has_finally) {
        outer_gid = try_group_new(fs, handler, depth);
        try_group_open(fs, outer_gid);
        fs->finallies.back().try_group = (int)outer_gid; // 子句内跳转要切外层保护区
    }
    // 依次匹配 handler（临时寄存器从 depth+1 起，异常值常驻 R[depth]）
    fs->exc_regs.push_back(depth);
    fs->nregs = depth + 1;
    std::vector<uint32_t> clause_exits;
    for (Node *h = n->a; h; h = h->d) {
        fs->cur_line = h->line;
        fs->cur_col = h->col;
        uint32_t j_body = 0xFFFFFFFF;
        int j_reg = 0;
        if (h->a) { // except 类型
            int t = exp(fs, h->a);
            if (err.msg.size())
                return;
            int f = fs->reg();
            fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("__exc_match__"))));
            fs->emit(mk_iABC(OP_MOVE, f + 1, t, 0));
            fs->emit(mk_iABC(OP_MOVE, f + 2, depth, 0));
            fs->emit(mk_iABC(OP_CALL, f, 3, 0));
            j_body = fs->emit(mk_iAsBx(OP_JMPF, f, 0));
            j_reg = f;
            fs->nregs = f + 1;
        }
        if (h->str) { // except ... as e
            Node nm{};
            nm.kind = NK_Name;
            nm.str = h->str;
            nm.line = h->line;
            store_name(fs, &nm, depth);
        }
        fs->nregs = depth + 1;
        for (Node *s : h->kids) {
            stmt(fs, s);
            if (err.msg.size())
                return;
            fs->nregs = depth + 1;
        }
        // finally 统一由公共出口/外层异常处理器执行（不再各子句内联：否则子句抛错时漏执行且路径重复）
        clause_exits.push_back(fs->emit(mk_iJ(OP_JMP, 0)));
        if (j_body != 0xFFFFFFFF)
            // （顺次执行点），TRUE 跳 +0、FALSE 亦落入体内——任何子句恒"匹配"（首个子句吞全部异常，__exc_match__
            // 形同虚设）。
            fs->set_sbx(j_body, OP_JMPF, (uint8_t)j_reg, (int32_t)(fs->here() - j_body - 1));
    }
    // 无匹配：重抛；finally 由外层处理器统一执行
    fs->emit(mk_misc(MISC_RERAISE, depth));
    fs->exc_regs.pop_back();
    try_group_set_hend(fs, body_gid, fs->here()); // handler 区间终点（RERAISE 后合并点；else/正常路径在区间外）
    // 正常路径
    fs->code[j_after] = mk_iJ(OP_JMP, (int32_t)(fs->here() - j_after - 1));
    if (n->c) { // try-else
        for (Node *s : n->c->kids) {
            stmt(fs, s);
            if (err.msg.size())
                return;
        }
    }
    uint32_t common_exit = fs->here(); // except 子句完成 + else 完成 + 正常路径的公共汇合点
    if (has_finally) {
        try_group_close_active(fs, outer_gid); // 外层保护域：handler + else（不含收尾本身）
        emit_finally_last(fs);                 // 正常/子句完成：执行一次
        if (err.msg.size())
            return;
        uint32_t j_end = fs->emit(mk_iJ(OP_JMP, 0));
        uint32_t outer_handler = fs->here();
        try_group_set_handler(fs, outer_gid, outer_handler);
        emit_finally_last(fs); // except/else 抛错：执行 finally 后重抛
        if (err.msg.size())
            return;
        fs->emit(mk_misc(MISC_RERAISE, depth));
        try_group_set_hend(fs, outer_gid, fs->here());
        fs->finallies.pop_back();
        fs->code[j_end] = mk_iJ(OP_JMP, (int32_t)(fs->here() - j_end - 1));
    }
    fs->try_depth--;
    for (uint32_t ce : clause_exits)
        fs->code[ce] = mk_iJ(OP_JMP, (int32_t)(common_exit - ce - 1));
}

// with A, B: body ≡ with A: with B: body（CPython 语义）
void Codegen::gen_with(FnState *fs, Node *n) { with_item(fs, n, 0, n->async_stmt); }

void Codegen::with_item(FnState *fs, Node *n, size_t idx, bool is_async) {
    Node *item = n->kids[idx];
    int mgr = exp(fs, item->a);
    if (err.msg.size())
        return;
    // 管理器存水位临时寄存器。
    int wl = fs->reg();
    fs->emit(mk_iABC(OP_MOVE, wl, mgr, 0));
    // finally 上下文先压栈再编译 body：break/continue/return 内联 exit(None)
    fs->finallies.push_back({nullptr, wl, is_async, (int)fs->loops.size()});
    fs->finallies.back().with_line = n->line;
    fs->finallies.back().with_col = n->col;
    fs->try_depth++;
    // val = mgr.__enter__：GETFIELD 绑定 self，无参调用；async → __aenter__ + await
    int f = fs->reg();
    fs->kname_op(OP_GETFIELD, f, wl, fs->intern_c(is_async ? "__aenter__" : "__enter__"));
    fs->emit(mk_iABC(OP_CALL, f, 1, 0));
    if (is_async) {
        int ad = fs->reg();
        f = gen_await_to(fs, ad, f);
    }
    if (item->str) {
        Node nm{};
        nm.kind = NK_Name;
        nm.str = item->str;
        nm.line = item->line;
        store_name(fs, &nm, f);
    }
    fs->nregs = f + 1;
    // 异常槽水位 = max(nregs, locals)
    uint8_t depth = (uint8_t)(fs->nregs > (int)fs->locals.size() ? fs->nregs : fs->locals.size());
    if (!fs->check_span(depth, 5, n->line))
        return;
    if (fs->nregs < depth + 1)
        fs->nregs = depth + 1;
    // body（或嵌套的内层管理器）在本管理器 try 区内
    size_t gid = try_group_new(fs, fs->here(), depth);
    try_group_open(fs, gid);
    fs->finallies.back().try_group = (int)gid;
    if (idx + 1 < n->kids.size()) {
        with_item(fs, n, idx + 1, is_async);
        if (err.msg.size())
            return;
    } else {
        for (Node *s : n->c->kids) {
            stmt(fs, s);
            if (err.msg.size())
                return;
            fs->nregs = depth + 1;
        }
    }
    try_group_close_active(fs, gid);
    uint32_t j_after = fs->emit(mk_iJ(OP_JMP, 0));
    uint32_t handler = fs->here();
    try_group_set_handler(fs, gid, handler);
    fs->cur_line = n->line; // handler 的 __exit__/RERAISE 归 with 语句行（CPython 同）
    fs->cur_col = n->col;
    // handler：__exit__(exc_type, exc_val, None)；真值 → 抑制（本管理器吞掉，外层不再见异常）
    int sup = depth + 1;
    fs->emit(mk_iABCk(OP_LOADTRUE, sup, 0, 0, 1));
    fs->nregs = sup + 1;
    {
        int f2 = fs->reg();
        fs->kname_op(OP_GETFIELD, f2, wl, fs->intern_c(is_async ? "__aexit__" : "__exit__"));
        // exc_type = type(exc)（经 builtin type 取类型对象）
        int t = fs->reg();
        fs->emit(mk_iABx(OP_GETGLOBAL, t, fs->kstr(fs->intern_c("type"))));
        fs->emit(mk_iABC(OP_MOVE, t + 1, depth, 0));
        fs->emit(mk_iABC(OP_CALL, t, 2, 0));
        fs->emit(mk_iABC(OP_MOVE, f2 + 1, t, 0));     // exc_type
        fs->emit(mk_iABC(OP_MOVE, f2 + 2, depth, 0)); // exc_val
        fs->emit(mk_iABC(OP_LOADNIL, f2 + 3, 0, 0));  // traceback（未实现，恒 None）
        fs->emit(mk_iABC(OP_CALL, f2, 4, 0));
        if (is_async) { // 抑制判定 = await __aexit__(...) 的结果
            int ad2 = fs->reg();
            f2 = gen_await_to(fs, ad2, f2);
        }
        uint32_t j_sup = fs->emit(mk_iAsBx(OP_JMPF, f2, 0));
        fs->emit(mk_iABC(OP_LOADTRUE, sup, 0, 0));
        fs->set_sbx(j_sup, OP_JMPF, f2, (int32_t)(fs->here() - j_sup - 1));
        fs->nregs = f2 + 1;
    }
    if (fs->nregs < sup + 1)
        fs->nregs = sup + 1;
    uint32_t j_ok = fs->emit(mk_iAsBx(OP_JMPT, sup, 0)); // 抑制 → 跳过重抛与正常 exit
    fs->emit(mk_misc(MISC_RERAISE, depth));          // 不抑制 → 原异常上抛
    // handler 区间终点（RERAISE 属处理体内）：__exit__ 抛新异常时按此区间挂 __context__
    try_group_set_hend(fs, gid, fs->here());
    fs->code[j_after] = mk_iJ(OP_JMP, (int32_t)(fs->here() - j_after - 1));
    // 正常路径 exit(None)：只发本管理器项
    emit_finally_last(fs);
    if (err.msg.size())
        return;
    fs->finallies.pop_back();
    fs->try_depth--;
    // 抑制路径汇合点（__exit__ 已按异常调用过，不再走正常 exit）
    fs->set_sbx(j_ok, OP_JMPT, sup, (int32_t)(fs->here() - j_ok - 1));
}

} // namespace pyl

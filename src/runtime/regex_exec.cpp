// regex_exec.cpp — 正则回溯执行器与匹配驱动
#include "regex_internal.h"

namespace pyl {

// ---------------- 执行器 ----------------
struct RexCtx {
    VM *vm = nullptr; // 报错入口（显式传递；旧 thread_local+ReVmGuard 在异常展开后留悬垂指针）
    const uint8_t *s;
    uint32_t n;
    const RegexProg *prog;
    int32_t *caps;
    uint64_t steps = 0;
    uint32_t depth = 0;
    uint32_t look_depth = 0; // 嵌套前后顾层数（见 rex_look）
    bool full_anchor = false;
    int32_t loop_sp[256] = {}; // R_MARK：每个"体可能为空"的循环本轮迭代的入口位置（按循环号）
    uint64_t step_base = 0;
    uint64_t step_total = UINT64_MAX;
    uint64_t steps_prior = 0; // per_start_reset：已结束起点的累计步数（总预算用）
    uint64_t look_steps = 0;  // 前后顾子程序累计步数（跨候选起点，不随 per_start_reset 清零）
    uint64_t look_total = UINT64_MAX;
    bool in_look = false;        // 当前处于前后顾子程序：计入 look_steps 总额
    bool per_start_reset = true; // 由 search 驱动按 prog->per_start_reset 设置
    bool in_behind = false;      // 变宽后顾子程序：消费字符计入步数（主模式线性扫描不计）
    int32_t end_require = -1;    // 后顾：子匹配必须恰好结束在此位置（支持变宽回溯；M17）
    bool is_str = false;         // 主串为 str：通配/字符类按 UTF-8 码点消费（bytes 仍按字节）
    bool is_ascii = false;       // 主串为纯 ASCII：R_REP 可走零分配 rex_rep_bytes
};

static bool rex_word(uint8_t c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

// str 主串的“一个字符”步长：ASCII 1 字节，非 ASCII 解码整条 UTF-8 序列（非法→1）。
static inline uint32_t rex_char_adv(const RexCtx &c, uint32_t sp) {
    if (!c.is_str || sp >= c.n || (c.s[sp] & 0x80) == 0)
        return 1;
    uint32_t adv = 1;
    (void)pyl_utf8_get(c.s + sp, c.n - sp, &adv);
    return adv ? adv : 1;
}

// 单字符类匹配：str 按解码后的码点与 ranges 比较（并给出消费字节步长）；
// bytes 按字节位图比较，步长恒 1。sp 必须 < c.n（调用方保证）。
static inline bool re_class_match_at(const RegexProg &prog, uint32_t ci, const RexCtx &c, uint32_t sp,
                                     uint32_t *adv_out) {
    if (c.is_str) {
        uint32_t adv = 1;
        uint32_t cp = pyl_utf8_decode_tolerant((const char *)c.s + sp, (const char *)c.s + c.n, &adv);
        if (!adv)
            adv = 1;
        *adv_out = adv;
        const CPRanges &rs = prog.class_ranges[ci];
        if (!rs.empty())
            return cp_ranges_has(rs, cp);
        return cp <= 255 && bm_has(prog.classes[ci], (uint8_t)cp);
    }
    *adv_out = 1;
    return bm_has(prog.classes[ci], c.s[sp]);
}

static bool rex_exec(RexCtx &c, uint32_t pc, uint32_t sp);

// 前后顾：原先两个 512 项的快照数组长在 rex_exec 的栈帧里
constexpr uint32_t RE_LOOK_LIMIT = 100;

// 捕获组快照：组数 ≤255（ncap ≤512）走调用方的栈内数组；更多时改用堆缓冲。
// 原实现固定 512 槽，组数 >255 时回滚只恢复前 255 组——失败的负向断言/后顾分支
// 会把自己的捕获泄漏进最终结果（纯语义错误，无越界）。堆缓冲经 CxxGuard 登记，
// 子程序 pyl_error 长跳时不会泄漏。
struct LookSnap {
    std::vector<int32_t> v;
    int32_t *p;
    LookSnap(VM &vm, uint32_t ncap, int32_t *inl) : p(inl) {
        (void)vm;
        if (ncap > 8) { // 栈内只留 8 槽：组数多时堆分配，避免每层 4KB 快照叠爆线程栈（审计-11 M14）
            v.assign(ncap, 0);
            p = v.data();
        }
    }
};
static bool rex_look(RexCtx &c, uint32_t pc, uint32_t sp) {
    const RegexProg &prog = *c.prog;
    // 子程序独立执行；正向前顾成功的组捕获保留，失败/负向回滚（CPython 语义）
    const RegexProg &sub = c.prog->subs[prog.code_x[pc]];
    bool neg = prog.code_y[pc] & 1, behind = prog.code_y[pc] & 2;
    uint32_t ncap = 2 * (c.prog->ngroups + 1);
    if (c.look_depth >= RE_LOOK_LIMIT)
        pyl_error(*c.vm, EXC_RUNTIME, "regex lookaround nesting too deep");
    c.look_depth++;
    int32_t snap_inl[8];
    LookSnap snap(*c.vm, ncap, snap_inl);
    for (uint32_t i = 0; i < ncap; i++)
        snap.p[i] = c.caps[i];
    bool m = false;
    RexCtx sc = c;          // 共享 caps/subject；步数预算累计
    sc.full_anchor = false; // fullmatch 的到尾判定只作用于主程序（前瞻子程序独立验收）
    sc.prog = &sub;         // step_total/look_total 随主程序共享：前后顾不得各自开新预算
    // 仅正向/负向前瞻计入 look_total：变宽后顾本身每起点枚举 O(剩余长度) 个起点，
    // 单起点预算（392/368 用例冻结的语义）已足够；若把后顾也计入总额，n=400 的
    // 正常用例会被误报。前瞻套后顾时仍算前瞻子树。
    sc.in_look = c.in_look || !behind;
    sc.end_require = -1; // 嵌套断言独立验收（同 full_anchor 重置）
    if (!behind) {
        sc.steps = c.steps;
        sc.depth = c.depth;
        m = rex_exec(sc, 0, sp);
        c.steps = sc.steps;
    } else {
        // 后顾：定长子模式唯一起点 sp-len（旧版每个位置枚举并拷贝 caps → O(n²)）；
        // 变宽后顾按最大长度上界收窄起点窗口（无界时仍逐位置），str 模式跳过 UTF-8 续字节起点。
        uint32_t st_begin = 0, st_end = sp;
        if (sub.is_fixed) {
            if ((uint32_t)sp >= sub.fixed_len) {
                st_begin = st_end = sp - sub.fixed_len;
            } else {
                st_begin = 1;
                st_end = 0; // 空区间：不可能匹配
            }
        } else if (sub.has_max_len && sub.max_len < sp) {
            st_begin = sp - sub.max_len;
        }
        for (uint32_t st = st_begin; st <= st_end && !m; st++) { // nogc: 执行器不分配 GC 对象（caps 为 C 数组）
            if (c.is_str && st > 0 && st < c.n && ((c.s[st] & 0xC0) == 0x80))
                continue;
            int32_t snap2_inl[8];
            LookSnap snap2(*c.vm, ncap, snap2_inl);
            for (uint32_t i = 0; i < ncap; i++)
                snap2.p[i] = c.caps[i];
            sc.steps = c.steps;
            sc.depth = c.depth;
            sc.look_steps = c.look_steps;
            sc.in_behind = true;
            sc.end_require = (int32_t)sp; // 必须回溯到恰好在 sp 结束的匹配（M17）
            // 步数预算每次尝试后无条件写回
            bool hit = rex_exec(sc, 0, st);
            c.steps = sc.steps;
            c.look_steps = sc.look_steps;
            if (hit && sc.caps[1] == (int32_t)sp) {
                m = true;
            } else {
                for (uint32_t i = 0; i < ncap; i++)
                    c.caps[i] = snap2.p[i];
                // sc.caps 与 c.caps 同一数组：恢复即同步
            }
        }
    }
    if (!behind)
        c.look_steps = sc.look_steps;
    if (!m || neg)
        for (uint32_t i = 0; i < ncap; i++)
            c.caps[i] = snap.p[i];
    c.look_depth--;
    return m != neg;
}

// R_REP 拆出独立函数：避免每次 rex_exec 递归帧都带 vector/CxxGuard（长 (ab)+ 4000+ 层
// 递归会因帧膨胀撞 OS 栈）。bytes 路径保持原逐字节公式，无容器。
__attribute__((noinline)) static bool rex_rep_bytes(RexCtx &c, uint32_t pc, uint32_t sp, const RegexProg &prog) {
    const uint32_t x = prog.code_x[pc];
    const uint32_t y = prog.code_y[pc];
    const uint32_t kind = x & 3;
    const uint32_t ci = x >> 2;
    uint32_t p = sp;
    while (p < c.n) {
        uint8_t ch = c.s[p];
        if (kind == 0) {
            if (!bm_has(prog.classes[ci], ch))
                break;
        } else if (kind == 1 && ch == '\n')
            break;
        p++;
    }
    const uint32_t kmax = p - sp;
    if (c.in_behind)
        c.steps += kmax;
    const uint32_t g = y & 0xFFFFu;
    const int32_t old0 = g ? c.caps[2 * g] : 0, old1 = g ? c.caps[2 * g + 1] : 0;
    const bool lazy = (y & (1u << 16)) != 0;
    const bool mand = (y & (1u << 17)) != 0;
    const bool whole = (y & (1u << 19)) != 0;
    const bool zero_sets_empty = (y & (1u << 18)) != 0;
    for (uint32_t t = 0; t <= kmax; t++) { // nogc: 执行器不分配 GC 对象（caps 为 C 数组）
        const uint32_t k = lazy ? t : kmax - t;
        if (g) {
            if (k > 0) {
                if (whole) {
                    c.caps[2 * g] = mand ? old0 : (int32_t)sp;
                    c.caps[2 * g + 1] = (int32_t)(sp + k);
                } else {
                    c.caps[2 * g] = (int32_t)(sp + k - 1);
                    c.caps[2 * g + 1] = (int32_t)(sp + k);
                }
            } else if (zero_sets_empty) {
                c.caps[2 * g] = (int32_t)sp;
                c.caps[2 * g + 1] = (int32_t)sp;
            } else {
                c.caps[2 * g] = old0;
                c.caps[2 * g + 1] = old1;
            }
        }
        if (rex_exec(c, pc + 1, sp + k))
            return true;
    }
    if (g) {
        c.caps[2 * g] = old0;
        c.caps[2 * g + 1] = old1;
    }
    return false;
}

__attribute__((noinline)) static bool rex_rep_str(RexCtx &c, uint32_t pc, uint32_t sp, const RegexProg &prog) {
    const uint32_t x = prog.code_x[pc];
    const uint32_t y = prog.code_y[pc];
    const uint32_t kind = x & 3;
    const uint32_t ci = x >> 2;
    std::vector<uint32_t> bounds;
    bounds.push_back(sp);
    uint32_t p = sp;
    while (p < c.n) {
        uint32_t adv = 1;
        bool ok = true;
        if (kind == 0) {
            ok = re_class_match_at(prog, ci, c, p, &adv);
        } else if (kind == 1) {
            if (c.s[p] == '\n')
                ok = false;
            else
                adv = rex_char_adv(c, p);
        } else {
            adv = rex_char_adv(c, p);
        }
        if (!ok)
            break;
        p += adv;
        bounds.push_back(p);
    }
    const uint32_t kmax = (uint32_t)bounds.size() - 1;
    if (c.in_behind)
        c.steps += kmax;
    const uint32_t g = y & 0xFFFFu;
    const int32_t old0 = g ? c.caps[2 * g] : 0, old1 = g ? c.caps[2 * g + 1] : 0;
    const bool lazy = (y & (1u << 16)) != 0;
    const bool mand = (y & (1u << 17)) != 0;
    const bool whole = (y & (1u << 19)) != 0;
    const bool zero_sets_empty = (y & (1u << 18)) != 0;
    for (uint32_t t = 0; t <= kmax; t++) { // nogc: 执行器不分配 GC 对象（caps 为 C 数组）
        const uint32_t k = lazy ? t : kmax - t;
        const uint32_t end_sp = bounds[k];
        if (g) {
            if (k > 0) {
                if (whole) {
                    c.caps[2 * g] = mand ? old0 : (int32_t)sp;
                    c.caps[2 * g + 1] = (int32_t)end_sp;
                } else {
                    c.caps[2 * g] = (int32_t)bounds[k - 1];
                    c.caps[2 * g + 1] = (int32_t)end_sp;
                }
            } else if (zero_sets_empty) {
                c.caps[2 * g] = (int32_t)sp;
                c.caps[2 * g + 1] = (int32_t)sp;
            } else {
                c.caps[2 * g] = old0;
                c.caps[2 * g + 1] = old1;
            }
        }
        if (rex_exec(c, pc + 1, end_sp))
            return true;
    }
    if (g) {
        c.caps[2 * g] = old0;
        c.caps[2 * g + 1] = old1;
    }
    return false;
}

__attribute__((noinline)) static bool rex_exec(RexCtx &c, uint32_t pc, uint32_t sp) {
    // 单起点上限（steps 自 step_base 起算）+ 总预算：
    // 主模式总预算按 RE_STEP_PER_POS_MAIN 给每个候选起点留出足够回溯（a*b 这类二次回溯
    // 不被误报）；零宽/可空模式每起点重开单起点预算时用 steps_prior 累计，仍受总额约束。
    // 前后顾子程序另记 look_steps（更紧的 RE_STEP_PER_POS），防止每起点重开预算放大。
    if (++c.steps - c.step_base > RE_STEP_LIMIT || (c.in_look && ++c.look_steps > c.look_total) ||
        (!c.per_start_reset && c.steps > c.step_total) || c.steps_prior + (c.steps - c.step_base) > c.step_total ||
        ++c.depth > RE_DEPTH_LIMIT) {
        c.depth--;
        pyl_error(*c.vm, EXC_RUNTIME, "regex backtrack/depth limit exceeded (pathological pattern?)");
    }
    const RegexProg &prog = *c.prog;
    while (true) { // nogc: 执行器不分配 GC 对象（caps 为 C 数组）
        const uint8_t op = prog.code_op[pc];
        switch (op) {
        case R_CHAR:
            if (sp >= c.n || c.s[sp] != prog.code_x[pc]) {
                c.depth--;
                return false;
            }
            pc++;
            sp++;
            continue;
        case R_CLASS: {
            if (sp >= c.n) {
                c.depth--;
                return false;
            }
            uint32_t adv = 1;
            if (!re_class_match_at(prog, prog.code_x[pc], c, sp, &adv)) {
                c.depth--;
                return false;
            }
            pc++;
            sp += adv; // str：按码点区间匹配并消费整个码点
            continue;
        }
        case R_ANY:
            if (sp >= c.n) {
                c.depth--;
                return false;
            }
            if (c.s[sp] == '\n') {
                c.depth--;
                return false;
            } // S 由解析期分流 R_ANYALL
            pc++;
            sp += rex_char_adv(c, sp);
            continue;
        case R_ANYALL:
            if (sp >= c.n) {
                c.depth--;
                return false;
            }
            pc++;
            sp += rex_char_adv(c, sp);
            continue;
        case R_BACKREF: {
            uint32_t arg = prog.code_x[pc];
            uint32_t g = arg & 0x7FFFFFFFu;
            bool ic = (arg >> 31) != 0;
            int32_t a = c.caps[2 * g], b = c.caps[2 * g + 1];
            if (a < 0 || b < a) {
                c.depth--;
                return false;
            }
            uint32_t len = (uint32_t)(b - a);
            bool eq = (uint64_t)sp + len <= c.n;
            if (eq && len) {
                if (ic) { // re.I 作用域：ASCII 大小写折叠（与解析期字面量折叠同口径）
                    for (uint32_t k = 0; k < len; k++) {
                        unsigned char x = (unsigned char)c.s[sp + k], y = (unsigned char)c.s[a + k];
                        if (x >= 'A' && x <= 'Z')
                            x = (unsigned char)(x + 32);
                        if (y >= 'A' && y <= 'Z')
                            y = (unsigned char)(y + 32);
                        if (x != y) {
                            eq = false;
                            break;
                        }
                    }
                } else {
                    eq = memcmp(c.s + sp, c.s + a, len) == 0;
                }
            }
            if (!eq) {
                c.depth--;
                return false;
            }
            pc++;
            sp += len;
            continue;
        }
        case R_LOOK:
            if (rex_look(c, pc, sp)) {
                pc++;
                continue;
            } // 前后顾结果符合预期 → 零宽通过
            c.depth--;
            return false;
        case R_SPLIT:
            if (rex_exec(c, prog.code_x[pc], sp)) {
                c.depth--;
                return true;
            }
            pc = prog.code_y[pc];
            continue;
        case R_MARK: { // 循环入口位置：回溯时必须恢复旧值，否则内层迭代改写 loop_sp 后回溯进空分支
            const uint32_t id = prog.code_x[pc] & 255u;
            const int32_t old = c.loop_sp[id];
            c.loop_sp[id] = (int32_t)sp;
            if (rex_exec(c, pc + 1, sp)) {
                c.depth--;
                return true;
            }
            c.loop_sp[id] = old;
            c.depth--;
            return false;
        }
        case R_PROGRESS: // 体跑完位置没动：这一轮是空迭代——循环到此为止，从出口继续
            // 空匹配终止循环且算成功，这一轮体里的捕获保留
            if (c.loop_sp[prog.code_x[pc] & 255u] == (int32_t)sp) {
                pc = prog.code_y[pc];
                continue;
            }
            pc++;
            continue;
        case R_JMP:
            pc = prog.code_x[pc];
            continue;
        case R_COND: // 组参与（caps 起点非 -1）→ yes 直落；否则 no
            if (c.caps[2 * prog.code_x[pc]] >= 0) {
                pc++;
                continue;
            }
            pc = prog.code_y[pc];
            continue;
        case R_SAVE: {
            int32_t old = c.caps[prog.code_x[pc]];
            c.caps[prog.code_x[pc]] = (int32_t)sp;
            if (rex_exec(c, pc + 1, sp)) {
                c.depth--;
                return true;
            }
            c.caps[prog.code_x[pc]] = old;
            c.depth--;
            return false;
        }
        case R_BOL:
            if (!(sp == 0 || c.s[sp - 1] == '\n')) {
                c.depth--;
                return false;
            }
            pc++;
            continue;
        case R_EOL:
            if (!(sp == c.n || c.s[sp] == '\n')) {
                c.depth--;
                return false;
            }
            pc++;
            continue;
        case R_BOI:
            if (sp != 0) {
                c.depth--;
                return false;
            }
            pc++;
            continue;
        case R_EOI:
            if (sp != c.n) {
                c.depth--;
                return false;
            }
            pc++;
            continue;
        case R_EOI_NL: // 非 M 的 '$'：串尾或最后一个换行之前（CPython AT_END）
            if (!(sp == c.n || (sp + 1 == c.n && c.s[sp] == '\n'))) {
                c.depth--;
                return false;
            }
            pc++;
            continue;
        case R_WB: {
            bool before = sp > 0 && rex_word(c.s[sp - 1]);
            bool after = sp < c.n && rex_word(c.s[sp]);
            if (before == after) {
                c.depth--;
                return false;
            }
            pc++;
            continue;
        }
        case R_NWB: {
            bool before = sp > 0 && rex_word(c.s[sp - 1]);
            bool after = sp < c.n && rex_word(c.s[sp]);
            if (before != after) {
                c.depth--;
                return false;
            }
            pc++;
            continue;
        }
        case R_REP: {
            // 单字符原子的 *：先一口气吃满，再按贪婪 / 惰性序逐个起点尝试后继；纯 ASCII 走零分配字节路径。
            bool r = (c.is_str && !c.is_ascii) ? rex_rep_str(c, pc, sp, prog) : rex_rep_bytes(c, pc, sp, prog);
            c.depth--;
            return r;
        }
        case R_MATCH:
            if (c.full_anchor && sp != c.n) { // fullmatch：未到尾即拒绝本路径，继续回溯
                c.depth--;
                return false;
            }
            if (c.end_require >= 0 && sp != (uint32_t)c.end_require) { // 后顾：结束位置不符须继续回溯
                c.depth--;
                return false;
            }
            c.caps[1] = (int32_t)sp;
            c.depth--;
            return true;
        }
    }
}

// ---- str|bytes 统一视图 ----

// ---------------- 匹配驱动 ----
// 整次搜索的总预算 = RE_STEP_LIMIT + 每候选起点额度 × 候选起点数（见 re_search_from）。
// 主模式额度按"单起点可能 legitimately 回溯 O(剩余长度)"给足（a*b 等二次回溯不误报）；
// 前后顾额度更紧：断言子程序的成本不应随起点线性放大。
constexpr uint64_t RE_STEP_PER_POS_MAIN = 131'072;
constexpr uint64_t RE_STEP_PER_POS_LOOK = 4096;

bool re_search_from(VM &vm, const RegexProg &prog, const SubjV &s, uint32_t start, int32_t *caps) {
    if (start > s.n)
        start = s.n;
    const uint32_t plen = (uint32_t)prog.prefix.size();
    if (s.n - start < prog.min_len)
        return false;
    if (prog.literal) { // 纯字面量：整段匹配即前缀本身（ngroups == 0，caps 仅 2 槽）
        int64_t r = strfind::fastsearch(s.p + start, (int64_t)(s.n - start), (const char *)prog.prefix.data(),
                                        (int64_t)plen, INT64_MAX, strfind::FAST_SEARCH);
        if (r < 0)
            return false;
        caps[0] = (int32_t)(start + r);
        caps[1] = (int32_t)(start + r + plen);
        return true;
    }
    const bool anchored = !prog.code_op.empty() && prog.code_op[0] == R_BOI;
    // 最晚候选起点：空匹配合法（min_len 为 0 或模式可能零宽匹配时最晚起点就是 n）。
    const bool may_empty = prog.min_len == 0;
    const uint32_t limit = may_empty ? s.n : s.n - prog.min_len;
    RexCtx ctx;
    ctx.vm = &vm;
    ctx.s = (const uint8_t *)s.p;
    ctx.n = s.n;
    ctx.prog = &prog;
    ctx.caps = caps;
    ctx.per_start_reset = prog.per_start_reset;
    ctx.is_str = !s.is_b;
    ctx.is_ascii = s.is_ascii;
    // 主模式总预算对两类都生效：非重置族用累计 steps，直接比较；重置族用 steps_prior 累计。
    ctx.step_total = RE_STEP_LIMIT + RE_STEP_PER_POS_MAIN * (uint64_t)(limit - start + 1);
    // 前后顾总额：零宽/可空模式的主循环每起点重置，但 look 子程序的累计步数不重置，
    // 否则 `(?=...)*n` 之类可在每个起点各自烧掉满额预算（旧版每 look 还独立预算）。
    ctx.look_total = RE_STEP_LIMIT + RE_STEP_PER_POS_LOOK * (uint64_t)(limit - start + 1);
    uint32_t pos = start;
    while (pos <= limit) { // nogc: 执行器不分配 GC 对象（caps 为 C 数组）
        if (!s.is_b) {     // str 候选起点必须落在码点边界（跳过 UTF-8 续字节）
            while (pos <= limit && pos < s.n && ((unsigned char)s.p[pos] & 0xC0) == 0x80)
                pos++;
            if (pos > limit)
                return false;
        }
        if (!anchored) {
            if (plen) {
                int64_t r = strfind::fastsearch(s.p + pos, (int64_t)(s.n - pos), (const char *)prog.prefix.data(),
                                                (int64_t)plen, INT64_MAX, strfind::FAST_SEARCH);
                if (r < 0)
                    return false;
                pos += (uint32_t)r;
                if (pos > limit)
                    return false;
            } else if (prog.has_first_set) {
                while (pos <= limit && !bm_has(prog.first_set, (uint8_t)s.p[pos]))
                    pos++;
                if (pos > limit)
                    return false;
            }
        }
        if (!s.is_b) { // H-30：快速扫描后也必须是码点边界（拒绝续字节起始匹配）
            while (pos <= limit && pos < s.n && ((unsigned char)s.p[pos] & 0xC0) == 0x80)
                pos++;
            if (pos > limit)
                return false;
        }
        for (uint32_t i = 0; i < 2 * (prog.ngroups + 1); i++)
            caps[i] = -1;
        caps[0] = (int32_t)pos;
        if (prog.per_start_reset) {
            ctx.steps = 0; // 旧语义：每起点一份预算（单起点成本无界的模式）
            ctx.step_base = 0;
        } else {
            ctx.step_base = ctx.steps; // steps 累计不重置（总额预算族）
        }
        ctx.depth = 0;
        if (rex_exec(ctx, 0, pos))
            return true;
        if (prog.per_start_reset)
            ctx.steps_prior += ctx.steps - ctx.step_base;
        if (anchored)
            return false;
        pos++;
    }
    return false;
}

// ---- str|bytes 统一辅助 ----
// 🔴 memoryview 轮偏差：re 主串不收 memoryview（CPython 收）。
SubjV subj_view(VM &vm, Value v, const char *who) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
        Str *s = (Str *)v_ptr(v);
        return {s->data, s->len, false, (s->h.flags & GC_ASCII) != 0};
    }
    if (v_is_memview(v))
        pyl_error(vm, EXC_TYPE, "%s: memoryview is not supported (use bytes(mv))", who);
    if (v_is_byteslike(v))
        return {(const char *)v_bl_data(v), v_bl_len(v), true, true};
    pyl_error(vm, EXC_TYPE, "%s expects str or bytes", who);
}
// pattern×subject 混型拒绝（CPython：cannot use a string pattern on a bytes-like object）
void subj_check_mix(VM &vm, Regex *re, Value subj) {
    bool pb = v_is_byteslike(re->pattern), sb = v_is_byteslike(subj);
    if (pb != sb)
        pyl_error(vm, EXC_TYPE, "cannot use a %s pattern on a %s-like object", pb ? "bytes" : "string",
                  pb ? "string" : "bytes");
}
// 组切片：按 subject 类型产 str|bytes
Value subj_slice(VM &vm, Value subj, int32_t a, int32_t b) {
    if (v_is_byteslike(subj)) {
        // bytearray 可变：Match 建立之后它可能被改短（re.sub 的回调里、或 match
        // 之后）——记下的区间按当前长度夹取，不越界读
        const int32_t len = (int32_t)v_bl_len(subj);
        if (a < 0)
            a = 0;
        if (b > len)
            b = len;
        if (b <= a)
            return v_ptrv(pyl_new_bytes(vm, "", 0));
        return v_ptrv(pyl_new_bytes(vm, (const char *)v_bl_data(subj) + a, (uint32_t)(b - a)));
    }
    Str *s = (Str *)v_ptr(subj);
    return v_ptrv(pyl_str_new(vm, s->data + a, (uint32_t)(b - a), false));
}
Value subj_empty(VM &vm, bool is_b) {
    return is_b ? v_ptrv(pyl_new_bytes(vm, "", 0)) : v_ptrv(pyl_str_new(vm, "", 0, false));
}

Value make_match(VM &vm, Regex *re, Value subject, const int32_t *caps, int32_t pos, int32_t endpos) {
    uint32_t ng = ((const RegexProg *)re->prog)->ngroups;
    ReMatch *m = (ReMatch *)gc_alloc(vm, T_REMATCH, sizeof(ReMatch) + 2 * (ng + 1) * sizeof(int32_t));
    m->subject = subject;
    gc_barrier(vm, (GCObject *)m, subject); // subject 可为 T_BYTEARRAY（可搬）；清扫期 ReMatch 出生即 OLD
    m->re = re;
    m->ngrp = ng;
    SubjV sv = subj_view(vm, subject, "subject");
    m->pos = pos;
    m->endpos = endpos < 0 ? (int32_t)sv.n : endpos;
    for (uint32_t i = 0; i < 2 * (ng + 1); i++)
        m->spans[i] = caps[i];
    return v_ptrv(m);
}

// mode: 0=match（锚定起点）1=search 2=fullmatch（起点锚定+消费至尾）。
// pos/endpos 为绝对下标（调用方已钳位）；锚点/后顾/词边界仍按完整主串判定。
Value re_do_match(VM &vm, Regex *re, Value subj, int mode, uint32_t pos, uint32_t endpos) {
    const RegexProg *prog = (const RegexProg *)re->prog;
    SubjV sv = subj_view(vm, subj, "subject");
    if (endpos > sv.n)
        endpos = sv.n;
    if (pos > endpos || pos > sv.n)
        return VAL_NONE;
    SubjV view{sv.p, endpos, sv.is_b, sv.is_ascii};
    std::vector<int32_t> caps(2 * (prog->ngroups + 1));
    bool ok = false;
    if (view.n - pos < prog->min_len)
        return VAL_NONE;
    if (mode == 0 || mode == 2) {
        RexCtx ctx;
        ctx.vm = &vm;
        ctx.s = (const uint8_t *)view.p;
        ctx.n = view.n;
        ctx.prog = prog;
        ctx.caps = caps.data();
        ctx.full_anchor = (mode == 2);
        ctx.is_str = !view.is_b;
        ctx.is_ascii = view.is_ascii;
        for (uint32_t i = 0; i < caps.size(); i++)
            caps[i] = -1;
        caps[0] = (int32_t)pos;
        if (rex_exec(ctx, 0, pos))
            ok = true; // mode 2 的到末尾已由 full_anchor 保证（caps[1] 必 == n）
    } else {
        ok = re_search_from(vm, *prog, view, pos, caps.data());
    }
    if (!ok)
        return VAL_NONE;
    return make_match(vm, re, subj, caps.data(), (int32_t)pos, (int32_t)endpos);
}

// 组切片：按 subject 类型产 str|bytes；未参与组返回 VAL_UNDEF
Value match_group_val(VM &vm, ReMatch *m, uint32_t g) {
    int32_t a = m->spans[2 * g], b = m->spans[2 * g + 1];
    if (a < 0)
        return VAL_UNDEF;
    return subj_slice(vm, m->subject, a, b);
}

// 组索引解析：int 直用；str 查命名组表（Pattern.names）
bool match_group_index(VM &vm, ReMatch *m, Value v, uint32_t *out) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_STR) {
        Str *name = (Str *)v_ptr(v);
        const RegexProg *prog = (const RegexProg *)m->re->prog;
        for (auto &np : prog->names)
            if (np.first.size() == name->len && memcmp(np.first.data(), name->data, name->len) == 0) {
                *out = np.second;
                return true;
            }
        pyl_error(vm, EXC_INDEX, "no such group");
    }
    int64_t g;
    // 与 int64 比：原先先截成 uint32 再比——group(2**32) 截成 0，返回整段匹配
    if (!v_as_int64(vm, v, &g) || g < 0 || g > (int64_t)m->ngrp)
        pyl_error(vm, EXC_INDEX, "no such group");
    *out = (uint32_t)g;
    return true;
}


} // namespace pyl

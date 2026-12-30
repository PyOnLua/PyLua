// cg_fstr.cpp — f-string 子表达式解析与代码生成
#include "codegen_internal.h"

namespace pyl {

Node *Codegen::parse_fstr_part(const FStrPart &part, uint32_t line) {
    auto it = fstr_cache.find(&part.expr);
    if (it != fstr_cache.end())
        return it->second;
    if (fstr_depth >= FSTR_MAX_DEPTH) {
        if (err.msg.empty())
            err = {line, "f-string nesting too deep"};
        return nullptr;
    }
    struct FstrDepthGuard {
        int &d;
        ~FstrDepthGuard() { d--; }
    } fg{(fstr_depth++, fstr_depth)};
    Node *sub = parse_subexpr(part.expr, line);
    fstr_cache.emplace(&part.expr, sub);
    return sub;
}
int Codegen::gen_fspec(FnState *fs, const std::string &spec, uint32_t line, int fspec_depth) {
    if (fspec_depth >= 32) {
        *fs->err = {line, "too many nested format specs"};
        return 0;
    }
    int dst = fs->reg();
    int start = dst + 1;
    // 直写 f+1/f+2 的临时窗：寄存器下标上限 249（reg() 在 249 仍合法，但 f+2 会越界）
    auto tmp_need = [&](int f, int span) -> bool {
        if (f + span > 250) {
            *fs->err = {line, "format spec too complex"};
            return false;
        }
        if (f + span > fs->nregs)
            fs->nregs = f + span; // 抬水位/峰值，maxstack 不靠事后反推
        return true;
    };
    int cnt = 0;
    std::string lit;
    auto flush = [&]() {
        if (lit.empty())
            return;
        if (start + cnt >= 250) {
            *fs->err = {line, "format spec too complex"};
            lit.clear();
            return;
        }
        fs->emit(mk_iABx(OP_LOADK, start + cnt, fs->kstr(pyl_str_new(vm, lit.data(), (uint32_t)lit.size(), false))));
        fs->nregs = start + cnt + 1;
        cnt++;
        lit.clear();
    };
    size_t i = 0;
    while (i < spec.size()) {
        char c = spec[i];
        if (c == '{') {
            if (i + 1 < spec.size() && spec[i + 1] == '{') {
                lit.push_back('{');
                i += 2;
                continue;
            }
            flush();
            if (err.msg.size())
                return 0;
            size_t j = i + 1;
            std::string expr;
            int depth = 0;
            char quote = 0;
            bool esc = false;
            while (j < spec.size()) {
                char d = spec[j];
                if (quote) {
                    expr.push_back(d);
                    if (esc)
                        esc = false;
                    else if (d == '\\')
                        esc = true;
                    else if (d == quote)
                        quote = 0;
                    j++;
                    continue;
                }
                if (d == '\'' || d == '"') {
                    quote = d;
                    expr.push_back(d);
                    j++;
                    continue;
                }
                if (d == '(' || d == '[' || d == '{') {
                    depth++;
                    expr.push_back(d);
                    j++;
                    continue;
                }
                if (d == ')' || d == ']' || d == '}') {
                    if (d == '}' && depth == 0)
                        break;
                    if (depth > 0)
                        depth--;
                    expr.push_back(d);
                    j++;
                    continue;
                }
                if (depth == 0 && d == '!') {
                    // `!=` 是表达式运算符，不是转换符起点（审计-11 M11：嵌套 f-string 格式说明）
                    if (j + 1 < spec.size() && spec[j + 1] == '=') {
                        expr.push_back('!');
                        expr.push_back('=');
                        j += 2;
                        continue;
                    }
                    break;
                }
                if (depth == 0 && d == ':')
                    break;
                expr.push_back(d);
                j++;
            }
            if (j >= spec.size()) {
                *fs->err = {line, "unmatched '{' in format spec"};
                return 0;
            }
            char conv = 0;
            if (spec[j] == '!') {
                if (j + 1 >= spec.size() || spec[j + 1] == '}' || spec[j + 1] == ':') {
                    *fs->err = {line, "unmatched '{' in format spec"};
                    return 0;
                }
                conv = spec[j + 1];
                if (conv != 'r' && conv != 's' && conv != 'a') {
                    *fs->err = {line, "Unknown conversion specifier"};
                    return 0;
                }
                j += 2;
            }
            std::string nested;
            bool has_colon = false;
            if (j < spec.size() && spec[j] == ':') {
                has_colon = true;
                j++;
                int sdepth = 0;
                while (j < spec.size()) {
                    char d = spec[j];
                    if (d == '{') {
                        sdepth++;
                        nested.push_back(d);
                        j++;
                        continue;
                    }
                    if (d == '}') {
                        if (sdepth == 0)
                            break;
                        sdepth--;
                        nested.push_back(d);
                        j++;
                        continue;
                    }
                    nested.push_back(d);
                    j++;
                }
            }
            if (j >= spec.size() || spec[j] != '}') {
                *fs->err = {line, "unmatched '{' in format spec"};
                return 0;
            }
            Node *sub = parse_subexpr(expr, line);
            if (!sub)
                return 0;
            int v = exp(fs, sub);
            if (err.msg.size())
                return 0;
            if (conv == 'r') {
                int f = fs->reg();
                fs->emit(mk_iABCk(OP_TOSTR, f, v, 0, 1));
                v = f;
                fs->nregs = f + 1;
            } else if (conv == 's' || conv == 'a') {
                const char *nm = conv == 's' ? "str" : "ascii";
                int f = fs->reg();
                if (!tmp_need(f, 2))
                    return 0;
                fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c(nm))));
                fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
                fs->emit(mk_iABC(OP_CALL, f, 2, 0));
                v = f;
                fs->nregs = f + 1;
            } else if (!has_colon) {
                // 无转换、无规格：CPython 用 format(v, "")
                int f = fs->reg();
                if (!tmp_need(f, 3))
                    return 0;
                fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
                fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
                fs->emit(mk_iABx(OP_LOADK, f + 2, fs->kstr(fs->intern_c(""))));
                fs->emit(mk_iABC(OP_CALL, f, 3, 0));
                v = f;
                fs->nregs = f + 1;
            }
            if (has_colon) {
                int sp = gen_fspec(fs, nested, line, fspec_depth + 1);
                if (err.msg.size())
                    return 0;
                int f = fs->reg();
                if (!tmp_need(f, 3))
                    return 0;
                fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
                fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
                fs->emit(mk_iABC(OP_MOVE, f + 2, sp, 0));
                fs->emit(mk_iABC(OP_CALL, f, 3, 0));
                v = f;
                fs->nregs = f + 1;
            }
            if (start + cnt >= 250) {
                *fs->err = {line, "format spec too complex"};
                return 0;
            }
            fs->emit(mk_iABC(OP_MOVE, start + cnt, v, 0));
            cnt++;
            fs->nregs = start + cnt;
            i = j + 1;
            continue;
        }
        if (c == '}') {
            if (i + 1 < spec.size() && spec[i + 1] == '}') {
                lit.push_back('}');
                i += 2;
                continue;
            }
            lit.push_back('}');
            i++;
            continue;
        }
        lit.push_back(c);
        i++;
    }
    flush();
    if (err.msg.size())
        return 0;
    if (cnt == 0) {
        fs->emit(mk_iABx(OP_LOADK, dst, fs->kstr(fs->intern_c(""))));
        fs->nregs = dst + 1;
        return dst;
    }
    fs->emit(mk_iABC(OP_CONCAT, dst, start, start + cnt - 1));
    fs->nregs = start + cnt;
    return dst;
}

int Codegen::gen_fstr(FnState *fs, Node *e) {
    if (fstr_depth >= FSTR_MAX_DEPTH) {
        *fs->err = {e->line, "f-string nesting too deep"};
        return 0;
    }
    struct FstrDepthGuard {
        int &d;
        ~FstrDepthGuard() { d--; }
    } fg{(fstr_depth++, fstr_depth)};
    int dst = fs->reg();
    int start = dst + 1;
    if (err.msg.size())
        return 0;
    int cnt = 0;
    // 结果槽（start+cnt）与 f+1/f+2 临时窗的边界必须在发射前判：写到 250 只能靠
    // finish_proto 的 code_hi 事后报"frame too large"，文案错且已经产出非法指令。
    auto slot_need = [&]() -> bool {
        if (start + cnt >= 250) {
            *fs->err = {e->line, "f-string too long"};
            return false;
        }
        return true;
    };
    auto tmp_need = [&](int f, int span) -> bool {
        if (f + span > 250) {
            *fs->err = {e->line, "f-string too long"};
            return false;
        }
        if (f + span > fs->nregs)
            fs->nregs = f + span; // 抬水位/峰值，maxstack 不靠事后反推
        return true;
    };
    for (FStrPart &part : e->fparts) {
        if (part.lit && part.lit->len) {
            if (!slot_need())
                return 0;
            fs->emit(mk_iABx(OP_LOADK, start + cnt, fs->kstr(part.lit)));
            fs->nregs = start + cnt + 1; // 占位后推进水位，防表达式求值覆盖
            cnt++;
        }
        if (part.eq.size()) {
            if (!slot_need())
                return 0;
            fs->emit(mk_iABx(OP_LOADK, start + cnt,
                             fs->kstr(pyl_str_new(vm, part.eq.data(), (uint32_t)part.eq.size(), false))));
            fs->nregs = start + cnt + 1;
            cnt++;
        }
        if (part.expr.size()) {
            Node *sub = parse_fstr_part(part, e->line);
            if (!sub)
                return 0;
            int v = exp(fs, sub);
            if (err.msg.size())
                return 0;
            if (part.conv == 'r') {
                int f = fs->reg();
                if (err.msg.size())
                    return 0;
                fs->emit(mk_iABCk(OP_TOSTR, f, v, 0, 1));
                v = f;
                fs->nregs = f + 1;
            } else if (part.conv == 's' || part.conv == 'a' || (part.conv == 0 && part.spec.empty())) {
                // 无转换且无规格 → format(v, '')（调用 __format__，不能直接 OP_TOSTR）；
                // !a → ascii()（非 ASCII 转义，不能走 OP_TOSTR）
                if (part.conv == 'a') {
                    int f = fs->reg();
                    if (err.msg.size())
                        return 0;
                    if (!tmp_need(f, 2))
                        return 0;
                    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("ascii"))));
                    fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
                    fs->emit(mk_iABC(OP_CALL, f, 2, 0));
                    v = f;
                    fs->nregs = f + 1;
                } else if (part.conv == 0 && part.eq.size()) {
                    int f = fs->reg();
                    if (err.msg.size())
                        return 0;
                    fs->emit(mk_iABCk(OP_TOSTR, f, v, 0, 1)); // {y=} 自文档：repr
                    v = f;
                    fs->nregs = f + 1;
                } else if (part.conv == 0) {
                    int f = fs->reg();
                    if (err.msg.size())
                        return 0;
                    if (!tmp_need(f, 2))
                        return 0;
                    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
                    fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
                    fs->emit(mk_iABC(OP_CALL, f, 2, 0));
                    v = f;
                    fs->nregs = f + 1;
                } else {
                    int f = fs->reg();
                    if (err.msg.size())
                        return 0;
                    fs->emit(mk_iABC(OP_TOSTR, f, v, 0)); // str
                    v = f;
                    fs->nregs = f + 1;
                }
            }
            if (part.spec.size()) {
                if (part.spec.find('{') != std::string::npos) {
                    int sp = gen_fspec(fs, part.spec, e->line);
                    if (err.msg.size())
                        return 0;
                    int f = fs->reg();
                    if (err.msg.size())
                        return 0;
                    if (!tmp_need(f, 3))
                        return 0;
                    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
                    fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
                    fs->emit(mk_iABC(OP_MOVE, f + 2, sp, 0));
                    fs->emit(mk_iABC(OP_CALL, f, 3, 0));
                    v = f;
                    fs->nregs = f + 1;
                } else {
                    int f = fs->reg();
                    if (err.msg.size())
                        return 0;
                    if (!tmp_need(f, 3))
                        return 0;
                    fs->emit(mk_iABx(OP_GETGLOBAL, f, fs->kstr(fs->intern_c("format"))));
                    fs->emit(mk_iABC(OP_MOVE, f + 1, v, 0));
                    fs->emit(mk_iABx(OP_LOADK, f + 2,
                                     fs->kstr(pyl_str_new(vm, part.spec.data(), (uint32_t)part.spec.size(), false))));
                    fs->emit(mk_iABC(OP_CALL, f, 3, 0));
                    v = f;
                    fs->nregs = f + 1;
                }
            }
            if (!slot_need())
                return 0;
            fs->emit(mk_iABC(OP_MOVE, start + cnt, v, 0));
            cnt++;
            fs->nregs = start + cnt;
        }
    }
    if (cnt == 0) {
        fs->emit(mk_iABx(OP_LOADK, dst, fs->kstr(fs->intern_c(""))));
        return dst;
    }
    fs->emit(mk_iABC(OP_CONCAT, dst, start, start + cnt - 1));
    fs->nregs = start + cnt;
    return dst;
}


} // namespace pyl

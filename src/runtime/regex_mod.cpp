// regex_mod.cpp — _re 模块原生函数、Pattern/Match 方法与模块注册
#include "regex_internal.h"

namespace pyl {

// ---------------- re 模块 natives ----
#define MSELF ARG(0)

static Regex *as_regex(VM &vm, Value v) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_REGEX))
        pyl_error(vm, EXC_TYPE, "expected compiled regex");
    return (Regex *)v_ptr(v);
}
static ReMatch *as_match(VM &vm, Value v) {
    if (!(v_is_ptr(v) && v_ptr(v)->tt == T_REMATCH))
        pyl_error(vm, EXC_TYPE, "expected regex match object");
    return (ReMatch *)v_ptr(v);
}

// pattern 为 str/bytes 时现场编译的 fresh Regex 仅存 C++ 局部（Value 即弃）
static Value re_arg_pattern(VM &vm, Value v, uint32_t flags) {
    if (v_is_ptr(v) && v_ptr(v)->tt == T_REGEX)
        return v;
    if ((v_is_ptr(v) && v_ptr(v)->tt == T_STR) || v_is_byteslike(v))
        return re_compile_wrapped(vm, v, flags);
    pyl_error(vm, EXC_TYPE, "re pattern must be str, bytes or compiled pattern");
}
static int64_t opt_int(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, int idx, const char *name) {
    int64_t v = 0;
    if (nargs > idx)
        return v_as_int64(vm, vm.co->vs.slots[args_base + idx], &v) ? v : 0;
    Value kv;
    if (kw && dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, name), &kv) && v_as_int64(vm, kv, &v))
        return v;
    return 0;
}
static uint32_t opt_flags(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, int idx) {
    return (uint32_t)opt_int(vm, args_base, nargs, kw, idx, "flags");
}

// ---- 模块形实现——不对外注册，Pattern 方法 rm_* 与 stdlib/re.pyl 前端经此复用
static Value rn_compile(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    uint32_t flags = opt_flags(vm, args_base, nargs, KW(), 1);
    Value pat = nargs >= 1 ? ARG(0) : VAL_NONE;
    if (nargs < 1 || !((v_is_ptr(pat) && v_ptr(pat)->tt == T_STR) || v_is_byteslike(pat)))
        pyl_error(vm, EXC_TYPE, "re.compile(pattern, flags=0) expects str or bytes");
    return re_compile_wrapped(vm, pat, flags);
}
// 实参个数下限：模块级入口与 Pattern 方法此前不设防——re.search("ab") / re.search / pat.search
// 把调用方寄存器的残留当成模式和主串
static void need_args(VM &vm, int nargs, int n, const char *who) {
    if (nargs < n)
        pyl_error(vm, EXC_TYPE, "%s() missing required argument%s (%d given, need %d)", who, n - 1 == 1 ? "" : "s",
                  nargs < 0 ? 0 : nargs, n);
}
static Value rn_match(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    need_args(vm, nargs, 2, "match");
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    uint32_t flags = opt_flags(vm, args_base, nargs, KW(), 2);
    Value pat = ARG(0); // flags 的 kw 查询可重入搬迁：之后按当前栈槽重取
    RootScope s(vm);
    Value rev = re_arg_pattern(vm, pat, flags);
    Root<Value> lpre(RootLocalTag{}, vm, rev);
    Regex *re = (Regex *)v_ptr(rev);
    subj_check_mix(vm, re, ARG(1));
    SubjV sv = subj_view(vm, ARG(1), "subject");
    return re_do_match(vm, re, ARG(1), 0, 0, sv.n);
}
static Value rn_findall(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    need_args(vm, nargs, 2, "findall");
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    uint32_t flags = opt_flags(vm, args_base, nargs, KW(), 2);
    Value pat = ARG(0);
    RootScope s(vm);
    Value rev = re_arg_pattern(vm, pat, flags);
    Root<Value> lpre(RootLocalTag{}, vm, rev);
    Regex *re = (Regex *)v_ptr(rev);
    subj_check_mix(vm, re, ARG(1));
    Value subj = ARG(1);
    SubjV sv = subj_view(vm, subj, "subject");
    List *out = pyl_new_list(vm);
    s.pin(v_ptrv(out));
    RootScope::Slot pin_it = s.slot(VAL_NONE);
    RootScope::Slot pin_scratch = s.slot(VAL_NONE);
    re_iter_all(vm, re, sv, [&](const int32_t *caps, uint32_t ng) {
        Value item;
        if (ng == 0) {
            item = subj_slice(vm, subj, caps[0], caps[1]);
        } else if (ng == 1) {
            int32_t a = caps[2], b = caps[3];
            item = a < 0 ? subj_empty(vm, sv.is_b) : subj_slice(vm, subj, a, b);
        } else {
            List *t = nullptr;
            Value sv_t = s.get(pin_scratch);
            if (sv_t == VAL_NONE) {
                t = pyl_new_list(vm);
                s.set(pin_scratch, v_ptrv(t));
            } else {
                t = (List *)v_ptr(sv_t);
                t->size = 0;
            }
            for (uint32_t g = 1; g <= ng; g++) {
                int32_t a = caps[2 * g];
                Value gs = a < 0 ? subj_empty(vm, sv.is_b) : subj_slice(vm, subj, a, caps[2 * g + 1]);
                t = (List *)v_ptr(s.get(pin_scratch));
                list_push(vm, t, gs);
            }
            t = (List *)v_ptr(s.get(pin_scratch));
            item = v_ptrv(pyl_new_tuple(vm, t->items, t->size));
            ((List *)v_ptr(s.get(pin_scratch)))->size = 0;
        }
        s.set(pin_it, item); // push 前临时根
        list_push(vm, out, item);
        return true;
    });
    return v_ptrv(out);
}
static Value rn_finditer(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    need_args(vm, nargs, 2, "finditer");
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    uint32_t flags = opt_flags(vm, args_base, nargs, KW(), 2);
    Value pat = ARG(0);
    RootScope s(vm); // re / out / Match 槽统一由作用域回收
    Value rev = re_arg_pattern(vm, pat, flags);
    Root<Value> lpre(RootLocalTag{}, vm, rev);
    Regex *re = (Regex *)v_ptr(rev);
    subj_check_mix(vm, re, ARG(1));
    Value subj = ARG(1);
    SubjV sv = subj_view(vm, subj, "subject");
    List *out = pyl_new_list(vm);
    s.pin(v_ptrv(out));
    RootScope::Slot pin_m = s.slot(VAL_NONE);
    re_iter_all(vm, re, sv, [&](const int32_t *caps, uint32_t) {
        Value m = make_match(vm, re, subj, caps);
        s.set(pin_m, m);
        list_push(vm, out, m);
        return true;
    });
    return v_ptrv(out);
}
// sub(subn=false) / subn(subn=true)：单次扫描完成替换并统计命中次数
static Value re_sub_common(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, bool want_count) {
    need_args(vm, nargs, 3, want_count ? "subn" : "sub");
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    uint32_t flags = opt_flags(vm, args_base, nargs, KW(), 4);
    Value pat = ARG(0);
    RootScope s(vm); // re / subj / Match 槽统一由作用域回收
    Value rev = re_arg_pattern(vm, pat, flags);
    Root<Value> lpre(RootLocalTag{}, vm, rev);
    Regex *re = (Regex *)v_ptr(rev);
    Value repl = ARG(1);
    Root<Value> lprepl(RootLocalTag{}, vm, repl); // 回调可搬（T_FUNCTION/T_BOUND）：每轮 pyl_call 用更新后的局部
    bool fn_repl = !((v_is_ptr(repl) && v_ptr(repl)->tt == T_STR) || v_is_byteslike(repl));
    subj_check_mix(vm, re, ARG(2));
    if (!fn_repl)
        subj_check_mix(vm, re, repl); // 字面 repl 须与 pattern 同型
    Value subj = ARG(2);
    Root<Value> lpsubj(RootLocalTag{}, vm, subj);
    int64_t count = opt_int(vm, args_base, nargs, KW(), 3, "count");
    SubjV sv = subj_view(vm, subj, "subject");
    // 主题是 bytearray 且替换是回调
    if (fn_repl && v_is_ptr(subj) && v_ptr(subj)->tt == T_BYTEARRAY) {
        Bytes *snap = pyl_new_bytes(vm, v_bl_data(subj), v_bl_len(subj));
        s.pin(v_ptrv(snap));
        sv = SubjV{(const char *)snap->data, snap->len, sv.is_b};
    }
    // W6b：短 Str/Bytes 可在 make_match / pyl_call(repl) 期间被 minor GC 搬移；拷贝为稳定缓冲。
    std::string subj_buf(sv.p ? sv.p : "", sv.n);
    sv.p = subj_buf.data();
    SubjV rv = fn_repl ? SubjV{nullptr, 0, sv.is_b} : subj_view(vm, repl, "repl");
    std::string repl_buf;
    if (!fn_repl) {
        repl_buf.assign(rv.p ? rv.p : "", rv.n);
        rv.p = repl_buf.data();
    }
    // count 在位置 3 或关键字；flags 在位置 4（模块级 pattern, repl, string, count, flags）
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb); // put 的 OOM/用户异常窗——异常出口兜底；多路径出口自动摘登记
    uint32_t last = 0, done = 0;
    RootScope::Slot pin_m = s.slot(VAL_NONE);
    re_iter_all(vm, re, sv, [&](const int32_t *caps, uint32_t ng) -> bool {
        // 0 = 不限；负数 = 零次（同 rn_split）。已达上限：余下主串由循环后的 tail 拼回——停止扫描
        if (count < 0 || (count > 0 && done >= (uint64_t)count))
            return false;
        sb.put(vm, sv.p + last, (uint32_t)caps[0] - last);
        Value m = make_match(vm, re, subj, caps);
        s.set(pin_m, m);
        if (fn_repl) {
            Value r = pyl_call(vm, repl, &m, 1);
            SubjV rs = subj_view(vm, r, "repl callback result");
            if (rs.is_b != sv.is_b)
                pyl_error(vm, EXC_TYPE, "sequence item: expected %s, %s found", sv.is_b ? "bytes-like object" : "str",
                          rs.is_b ? "bytes-like object" : "str");
            sb.put(vm, rs.p, rs.n);
        } else {
            uint32_t i = 0;
            while (i < rv.n) {
                char ch = rv.p[i];
                if (ch != '\\') {
                    sb.putc1(vm, ch);
                    i++;
                    continue;
                }
                if (i + 1 >= rv.n) {
                    sb.putc1(vm, '\\');
                    i++;
                    continue;
                }
                char nx = rv.p[i + 1];
                if (nx == '\\') {
                    sb.putc1(vm, '\\');
                    i += 2;
                    continue;
                }
                if (nx == 'g' && i + 2 < rv.n && rv.p[i + 2] == '<') {
                    uint32_t j = i + 3, name_at = j;
                    while (j < rv.n && rv.p[j] != '>')
                        j++;
                    if (j >= rv.n)
                        pyl_throw_module_exc(vm, "_re", "error", "%s", "missing '>' in group name");
                    uint32_t nlen = j - name_at;
                    if (nlen == 0)
                        pyl_throw_module_exc(vm, "_re", "error", "%s", "missing group name in replacement template");
                    bool all_digits = true;
                    for (uint32_t k = name_at; k < j; k++)
                        if (rv.p[k] < '0' || rv.p[k] > '9') {
                            all_digits = false;
                            break;
                        }
                    uint32_t g = 0;
                    if (all_digits) {
                        for (uint32_t k = name_at; k < j; k++)
                            if (g <= 1000000u)
                                g = g * 10 + (uint32_t)(rv.p[k] - '0');
                        if (g > ng) {
                            char eb[64];
                            snprintf(eb, sizeof eb, "invalid group reference %u", g);
                            pyl_throw_module_exc(vm, "_re", "error", "%s", eb);
                        }
                    } else {
                        // 命名组引用 \g<name>（CPython 支持；此前非数字一律误报 missing '>'，审计-11 L8）
                        const RegexProg *prog = (const RegexProg *)re->prog;
                        bool found = false;
                        for (auto &np : prog->names)
                            if (np.first.size() == nlen && memcmp(np.first.data(), rv.p + name_at, nlen) == 0) {
                                g = np.second;
                                found = true;
                                break;
                            }
                        if (!found)
                            pyl_throw_module_exc(vm, "_re", "error", "%s",
                                                 "unknown group name in replacement template");
                    }
                    if (caps[2 * g] >= 0)
                        sb.put(vm, sv.p + caps[2 * g], (uint32_t)(caps[2 * g + 1] - caps[2 * g]));
                    i = j + 1;
                    continue;
                }
                if (nx >= '0' && nx <= '9') { // 组引用（0=整匹配；1–2 位；\12 引用第 12 组）
                    uint32_t g = (uint32_t)(nx - '0'), k = i + 2;
                    if (k < rv.n && rv.p[k] >= '0' && rv.p[k] <= '9') {
                        g = g * 10 + (uint32_t)(rv.p[k] - '0');
                        k++;
                    }
                    if (g > ng) {
                        char eb[64];
                        snprintf(eb, sizeof eb, "invalid group reference %u", g);
                        pyl_throw_module_exc(vm, "_re", "error", "%s", eb);
                    }
                    if (caps[2 * g] >= 0)
                        sb.put(vm, sv.p + caps[2 * g], (uint32_t)(caps[2 * g + 1] - caps[2 * g]));
                    i = k;
                    continue;
                }
                switch (nx) {
                case 'n':
                    sb.putc1(vm, '\n');
                    break;
                case 'r':
                    sb.putc1(vm, '\r');
                    break;
                case 't':
                    sb.putc1(vm, '\t');
                    break;
                case 'f':
                    sb.putc1(vm, '\f');
                    break;
                case 'v':
                    sb.putc1(vm, '\v');
                    break;
                case 'a':
                    sb.putc1(vm, '\a');
                    break;
                case 'b':
                    sb.putc1(vm, '\b');
                    break;
                default:
                    if ((nx >= 'A' && nx <= 'Z') || (nx >= 'a' && nx <= 'z')) {
                        char eb[32];
                        snprintf(eb, sizeof eb, "bad escape \\%c", nx);
                        pyl_throw_module_exc(vm, "_re", "error", "%s", eb);
                    }
                    sb.putc1(vm, nx);
                    break;
                }
                i += 2;
            }
        }
        done++;
        last = caps[1] >= caps[0] ? (uint32_t)caps[1] : (uint32_t)caps[0];
        return count <= 0 || done < (uint64_t)count; // 够数即停：不再找下一个匹配
    });
    if (sv.n > last)
        sb.put(vm, sv.p + last, sv.n - last);
    Value res;
    if (sv.is_b) { // bytes 模式：缓冲直转 bytes
        Bytes *b = pyl_new_bytes(vm, sb.p, sb.len);
        sb.free_buf(vm);
        res = v_ptrv(b);
    } else {
        res = v_ptrv(sb.finish(vm, false));
    }
    if (!want_count)
        return res;
    auto sres = s.slot(res);
    Value cntv = pyl_int(vm, (int64_t)done);
    Value vals[2] = {s.get(sres), cntv};
    return v_ptrv(pyl_new_tuple(vm, vals, 2));
}
static Value rn_sub(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return re_sub_common(vm, args_base, nargs, kw, false);
}
static Value rn_split(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    need_args(vm, nargs, 2, "split");
    Root<Value> pkw(vm, kw.value());
    auto KW = [&]() -> Handle<Dict> { return kw; };
    uint32_t flags = opt_flags(vm, args_base, nargs, KW(), 3);
    Value pat = ARG(0);
    RootScope s(vm); // re / out / 临时项槽统一由作用域回收
    Value rev = re_arg_pattern(vm, pat, flags);
    Root<Value> lpre(RootLocalTag{}, vm, rev);
    Regex *re = (Regex *)v_ptr(rev);
    subj_check_mix(vm, re, ARG(1));
    Value subj = ARG(1);
    Root<Value> lpsubj(RootLocalTag{}, vm, subj);
    int64_t maxsplit = opt_int(vm, args_base, nargs, KW(), 2, "maxsplit");
    re = (Regex *)v_ptr(lpre.get());
    subj = lpsubj.get();
    SubjV sv = subj_view(vm, subj, "subject");
    List *out = pyl_new_list(vm);
    s.pin(v_ptrv(out));
    RootScope::Slot pin_it = s.slot(VAL_NONE);
    uint32_t last = 0, nsplits = 0;
    re_iter_all(vm, re, sv, [&](const int32_t *caps, uint32_t ng) -> bool {
        // 0 = 不限；负数 = 零次（CPython 3.12 同：re.split(p, s, -1) 不切、re.sub(p, r, s, -1) 不换）。
        if (maxsplit < 0 || (maxsplit > 0 && nsplits >= (uint64_t)maxsplit))
            return false;
        Value piece = subj_slice(vm, subj, (int32_t)last, caps[0]);
        s.set(pin_it, piece);
        list_push(vm, out, piece);
        for (uint32_t g = 1; g <= ng; g++) {
            int32_t a = caps[2 * g];
            Value gp = a < 0 ? VAL_NONE // CPython：未参与匹配的捕获组输出 None（str/bytes 同）
                             : subj_slice(vm, subj, a, caps[2 * g + 1]);
            s.set(pin_it, gp);
            list_push(vm, out, gp);
        }
        nsplits++;
        last = caps[1] >= caps[0] ? (uint32_t)caps[1] : (uint32_t)caps[0];
        return maxsplit <= 0 || nsplits < (uint64_t)maxsplit; // 够数即停
    });
    Value tail = subj_slice(vm, subj, (int32_t)last, (int32_t)sv.n);
    s.set(pin_it, tail);
    list_push(vm, out, tail);
    return v_ptrv(out);
}
static Value rn_escape(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    if (nargs < 1 || !((v_is_ptr(ARG(0)) && v_ptr(ARG(0))->tt == T_STR) || v_is_byteslike(ARG(0))))
        pyl_error(vm, EXC_TYPE, "re.escape expects str or bytes");
    SubjV sv = subj_view(vm, ARG(0), "escape");
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    for (uint32_t i = 0; i < sv.n; i++) {
        unsigned char c = (unsigned char)sv.p[i];
        if (isalnum(c) || c == '_' || (!sv.is_b && c >= 0x80))
            sb.putc1(vm, (char)c);
        else {
            sb.putc1(vm, '\\');
            sb.putc1(vm, (char)c);
        }
    }
    if (sv.is_b) {
        Bytes *b = pyl_new_bytes(vm, sb.p, sb.len);
        sb.free_buf(vm);
        return v_ptrv(b);
    }
    Value _sb_r = v_ptrv(sb.finish(vm, false));
    return _sb_r;
}

// ---- Pattern 方法（MSELF = Regex；ARG(0)=self 与模块级 pattern 形位对齐） ----
// Pattern.match/search/fullmatch 的可选 pos/endpos（位置参数或关键字）。
// 语义对齐 CPython：pos<0 钳到 0；endpos<0 或 pos>endpos/len → 无匹配；
// endpos>len 钳到 len；锚点/后顾仍按完整主串判定。
static bool re_bounds(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, const SubjV &sv, const char *who,
                      uint32_t *pos, uint32_t *endpos) {
    if (nargs > 4)
        pyl_error(vm, EXC_TYPE, "%s() takes at most 3 arguments (%d given)", who, nargs - 1);
    // pos/endpos 两次查 kw：generic 键的 __eq__ 可搬迁字典，Handle 槽随 GC 更新。
    int64_t p = 0, e = (int64_t)sv.n;
    bool has_end = false;
    auto rd = [&](int idx, const char *name, int64_t *out) -> bool {
        if (nargs > idx) {
            if (!v_as_int64(vm, ARG(idx), out))
                pyl_error(vm, EXC_TYPE, "%s must be an integer", name);
            return true;
        }
        Value kv;
        if (kw && dict_get_str_internal(vm, ::pyl::root_arg(vm, kw), pyl_str_c(vm, name), &kv)) {
            if (!v_as_int64(vm, kv, out))
                pyl_error(vm, EXC_TYPE, "%s must be an integer", name);
            return true;
        }
        return false;
    };
    rd(2, "pos", &p);
    has_end = rd(3, "endpos", &e);
    if (p < 0)
        p = 0;
    if (p > (int64_t)sv.n)
        return false;
    if (!has_end)
        e = (int64_t)sv.n;
    if (e < 0)
        return false;
    if (e > (int64_t)sv.n)
        e = (int64_t)sv.n;
    if (e < p)
        return false;
    *pos = (uint32_t)p;
    *endpos = (uint32_t)e;
    return true;
}

// pos/endpos 的对外单位：str=码点，bytes=字节。re_bounds 按对外单位钳位后，
// 匹配器仍用字节偏移，这里统一换算（str 主串的锚点/后顾也按完整主串字节判定）。
static bool re_bounds_units(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw, const SubjV &sv,
                            const char *who, uint32_t *pos, uint32_t *endpos) {
    // 默认 pos=0/endpos=len：str 主串免整串码点计数与两次码点→字节换算（长非 ASCII 热路径）
    if (nargs <= 2 && (!kw || kw->elive == 0)) {
        *pos = 0;
        *endpos = sv.n;
        return true;
    }
    SubjV bsv = sv;
    if (!sv.is_b)
        bsv.n = pyl_str_cplen_vm(vm, (Str *)v_ptr(ARG(1)));
    if (!re_bounds(vm, args_base, nargs, kw, bsv, who, pos, endpos))
        return false;
    if (!sv.is_b) {
        Str *s = (Str *)v_ptr(ARG(1));
        *pos = pyl_str_cp_to_byte_vm(vm, s, *pos);
        *endpos = pyl_str_cp_to_byte_vm(vm, s, *endpos);
    } else {
        SubjV sv2 = subj_view(vm, ARG(1), "subject");
        if (*pos > sv2.n)
            *pos = sv2.n;
        if (*endpos > sv2.n)
            *endpos = sv2.n;
        if (*pos > *endpos)
            return false;
    }
    return true;
}

static Value rm_match(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    need_args(vm, nargs, 2, "match");
    Regex *re = as_regex(vm, MSELF);
    subj_check_mix(vm, re, ARG(1));
    SubjV sv = subj_view(vm, ARG(1), "subject");
    uint32_t p, e;
    if (!re_bounds_units(vm, args_base, nargs, kw, sv, "prefixmatch", &p, &e))
        return VAL_NONE;
    re = as_regex(vm, MSELF);
    return re_do_match(vm, re, ARG(1), 0, p, e);
}
static Value rm_search(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    need_args(vm, nargs, 2, "search");
    Regex *re = as_regex(vm, MSELF);
    subj_check_mix(vm, re, ARG(1));
    SubjV sv = subj_view(vm, ARG(1), "subject");
    uint32_t p, e;
    if (!re_bounds_units(vm, args_base, nargs, kw, sv, "search", &p, &e))
        return VAL_NONE;
    re = as_regex(vm, MSELF);
    return re_do_match(vm, re, ARG(1), 1, p, e);
}
static Value rm_fullmatch(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    need_args(vm, nargs, 2, "fullmatch");
    Regex *re = as_regex(vm, MSELF);
    subj_check_mix(vm, re, ARG(1));
    SubjV sv = subj_view(vm, ARG(1), "subject");
    uint32_t p, e;
    if (!re_bounds_units(vm, args_base, nargs, kw, sv, "fullmatch", &p, &e))
        return VAL_NONE;
    re = as_regex(vm, MSELF);
    return re_do_match(vm, re, ARG(1), 2, p, e);
}
static Value rm_findall(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return rn_findall(vm, args_base, nargs, kw);
}
static Value rm_finditer(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return rn_finditer(vm, args_base, nargs, kw);
}
static Value rm_sub(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) { return rn_sub(vm, args_base, nargs, kw); }
static Value rm_subn(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return re_sub_common(vm, args_base, nargs, kw, true);
}
static Value rm_split(VM &vm, uint32_t args_base, int nargs, Handle<Dict> kw) {
    return rn_split(vm, args_base, nargs, kw);
}
// Pattern.groupindex → {名: 组号}（方法形——CPython 为属性，见语言规范 §9a）Pattern.pattern
static Value rm_pattern(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    (void)nargs;
    return as_regex(vm, MSELF)->pattern;
}
static Value rm_groupindex(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    Regex *re = as_regex(vm, MSELF);
    const RegexProg *prog = (const RegexProg *)re->prog;
    Dict *d = pyl_new_dict(vm);
    for (auto &np : prog->names) {
        Str *name = pyl_str_new(vm, np.first.data(), (uint32_t)np.first.size(), true);
        dict_set_str_internal(vm, ::pyl::root_arg(vm, d), name, pyl_int(vm, (int64_t)np.second));
    }
    return v_ptrv(d);
}

// ---- Match 方法 ----
static Value mm_group(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ReMatch *m = as_match(vm, MSELF);
    if (nargs <= 2) { // 无索引（=0）或单索引（int/命名）→ 字符串
        uint32_t g = 0;
        if (nargs == 2 && !match_group_index(vm, m, ARG(1), &g))
            return VAL_NONE;
        Value gv = match_group_val(vm, m, g);
        return gv == VAL_UNDEF ? VAL_NONE : gv;
    }
    // 多索引 → tuple
    Root<List> t(vm, pyl_new_list(vm));
    for (int i = 1; i < nargs; i++) {
        uint32_t gi;
        if (!match_group_index(vm, m, ARG(i), &gi))
            return VAL_NONE;
        Value gs = match_group_val(vm, m, gi);
        Value gv = gs == VAL_UNDEF ? VAL_NONE : gs;
        list_push(vm, t, gv);
    }
    return v_ptrv(pyl_new_tuple(vm, t->items, t->size));
}
static Value mm_groupdict(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ReMatch *m = as_match(vm, MSELF);
    const RegexProg *prog = (const RegexProg *)m->re->prog;
    Dict *d = pyl_new_dict(vm);
    for (auto &np : prog->names) {
        Str *name = pyl_str_new(vm, np.first.data(), (uint32_t)np.first.size(), true);
        Value gs = match_group_val(vm, m, np.second);
        dict_set_str_internal(vm, ::pyl::root_arg(vm, d), name, gs == VAL_UNDEF ? VAL_NONE : gs);
    }
    return v_ptrv(d);
}
static Value mm_groups(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ReMatch *m = as_match(vm, MSELF);
    List *t = pyl_new_list(vm);
    for (uint32_t g = 1; g <= m->ngrp; g++) {
        Value gs = match_group_val(vm, m, g);
        list_push(vm, t, gs == VAL_UNDEF ? VAL_NONE : gs);
    }
    return v_ptrv(pyl_new_tuple(vm, t->items, t->size));
}
static uint32_t opt_group_idx(VM &vm, ReMatch *m, uint32_t args_base, int nargs) {
    if (nargs < 2)
        return 0;
    uint32_t gi = 0;
    match_group_index(vm, m, ARG(1), &gi);
    return gi;
}
// 对外位置单位：str=码点，bytes=字节（内部 caps 始终是字节偏移，group() 切片仍用字节）。
static int32_t match_span_unit(VM &vm, ReMatch *m, int32_t b) {
    if (b < 0)
        return -1;
    const Value sv = m->subject;
    if (!(v_is_ptr(sv) && v_ptr(sv)->tt == T_STR))
        return b;
    Str *s = (Str *)v_ptr(sv);
    uint32_t ub = (uint32_t)b > s->len ? s->len : (uint32_t)b;
    if (s->h.marked & GC_ASCII)
        return (int32_t)ub; // 全 ASCII：码点下标==字节偏移（免 O(offset) 扫描）
    if (s->h.marked & GC_STR_SIDE) {
        if (const uint32_t *offs = pyl_str_pos_offsets(vm, s)) {
            uint32_t cplen = pyl_str_cplen_vm(vm, s);
            return (int32_t)(std::lower_bound(offs, offs + cplen, ub) - offs);
        }
    }
    uint32_t i = 0, cp = 0;
    while (i < ub) {
        uint32_t adv = 1;
        (void)pyl_utf8_get((const uint8_t *)s->data + i, s->len - i, &adv);
        i += adv ? adv : 1;
        cp++;
    }
    return (int32_t)cp;
}
static Value mm_start(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ReMatch *m = as_match(vm, MSELF);
    uint32_t g = opt_group_idx(vm, m, args_base, nargs);
    return pyl_int(vm, match_span_unit(vm, m, m->spans[2 * g]));
}
static Value mm_end(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ReMatch *m = as_match(vm, MSELF);
    uint32_t g = opt_group_idx(vm, m, args_base, nargs);
    return pyl_int(vm, match_span_unit(vm, m, m->spans[2 * g + 1]));
}
static Value mm_span(VM &vm, uint32_t args_base, int nargs, Handle<Dict>) {
    ReMatch *m = as_match(vm, MSELF);
    uint32_t g = opt_group_idx(vm, m, args_base, nargs);
    Value kv[2] = {pyl_int(vm, match_span_unit(vm, m, m->spans[2 * g])),
                   pyl_int(vm, match_span_unit(vm, m, m->spans[2 * g + 1]))};
    return v_ptrv(pyl_new_tuple(vm, kv, 2));
}

static void re_mod_fn(VM &vm, Module *m, const char *name, NativeFn fn) {
    pyl_reg_native(vm, ::pyl::root_arg<Dict>(vm, m->globals), name, fn);
}
static void re_method(VM &vm, PrimKind k, const char *name, NativeFn fn) {
    reg_method(vm, k, name, fn); // 唯一实身（methods.cpp）
}


// GC 回收 T_REGEX 时释放 C++ 编译产物（gc.cpp 经此导出，类型不外泄）

void rt_register_re(VM &vm) {
    // 建并注册（native_register_module 唯一实身；注册进 vm.modules 即生根）
    Module *m = (Module *)v_ptr(native_register_module(vm, "_re"));

    // re.error（继承 Exception；编译错误抛其实例）
    {
        Value cc;
        if (dict_get_str_internal(vm, ::pyl::root_arg(vm, vm.builtins), pyl_str_c(vm, "__create_class__"), &cc) &&
            vm.exc_types[EXC_EXCEPTION]) {
            // 惰性注册期 GC 已开启：实参须挂根（bootstrap 冻结窗内无此风险）
            Root<Value> pname(vm, v_ptrv(pyl_str_c(vm, "error")));
            Root<Value> pbases(vm, v_ptrv(pyl_new_tuple(
                                      vm, (Value[]){v_ptrv(vm.exc_types[EXC_EXCEPTION])}, 1)));
            Root<Value> pdict(vm, v_ptrv(pyl_new_dict(vm)));
            Value args[3] = {pname.get(), pbases.get(), pdict.get()};
            Value cls = pyl_call(vm, cc, args, 3);
            Root<Value> pcls(vm, cls);
            dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "error"), pcls.get());
        }
    }

    // 模块名 _re（单下划线=原生内核）：只挂编译、转义与 error 类
    re_mod_fn(vm, m, "compile", rn_compile);
    re_mod_fn(vm, m, "escape", rn_escape);
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "I"), pyl_int(vm, RE_I));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "IGNORECASE"), pyl_int(vm, RE_I));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "S"), pyl_int(vm, RE_S));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "DOTALL"), pyl_int(vm, RE_S));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "M"), pyl_int(vm, RE_M));
    dict_set_str_internal(vm, ::pyl::root_arg(vm, m->globals), pyl_str_c(vm, "MULTILINE"), pyl_int(vm, RE_M));

    re_method(vm, PK_REGEX, "match", rm_match);
    re_method(vm, PK_REGEX, "search", rm_search);
    re_method(vm, PK_REGEX, "fullmatch", rm_fullmatch);
    re_method(vm, PK_REGEX, "findall", rm_findall);
    re_method(vm, PK_REGEX, "finditer", rm_finditer);
    re_method(vm, PK_REGEX, "sub", rm_sub);
    re_method(vm, PK_REGEX, "subn", rm_subn);
    re_method(vm, PK_REGEX, "split", rm_split);
    re_method(vm, PK_REGEX, "pattern", rm_pattern);
    re_method(vm, PK_REGEX, "groupindex", rm_groupindex);
    re_method(vm, PK_REMATCH, "group", mm_group);
    re_method(vm, PK_REMATCH, "groupdict", mm_groupdict);
    re_method(vm, PK_REMATCH, "groups", mm_groups);
    re_method(vm, PK_REMATCH, "start", mm_start);
    re_method(vm, PK_REMATCH, "end", mm_end);
    re_method(vm, PK_REMATCH, "span", mm_span);
}


} // namespace pyl

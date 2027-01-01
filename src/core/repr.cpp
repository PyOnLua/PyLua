// repr.cpp — repr/str 值字符串化（Python 风格）。

#include "../pyl.h"
#include "thread_shared.h"

namespace pyl {

static Str *repr_impl(VM &vm, Value v, int depth);

static bool uni_is_cf(uint32_t cp) {
    static const uint32_t kCf[][2] = {
        {0xAD, 0xAD},       {0x600, 0x605},     {0x61C, 0x61C},     {0x6DD, 0x6DD},     {0x70F, 0x70F},
        {0x890, 0x891},     {0x8E2, 0x8E2},     {0x180E, 0x180E},   {0x200B, 0x200F},   {0x202A, 0x202E},
        {0x2060, 0x2064},   {0x2066, 0x206F},   {0xFEFF, 0xFEFF},   {0xFFF9, 0xFFFB},   {0x110BD, 0x110BD},
        {0x110CD, 0x110CD}, {0x13430, 0x1343F}, {0x1BCA0, 0x1BCA3}, {0x1D173, 0x1D17A}, {0xE0001, 0xE0001},
        {0xE0020, 0xE007F},
    };
    for (const auto &r : kCf)
        if (cp >= r[0] && cp <= r[1])
            return true;
    return false;
}

// Unicode 可打印性近似（CPython str_repr 的 Py_UNICODE_ISPRINTABLE）：
// 只转义 Cc/Cf/Cs/Co/Cn/Zl/Zp/Zs（空格例外）。本仓无完整 Unicode 类别表，
// 这里覆盖控制字符、格式字符（完整 Cf 区间表）、代理、私用区、非字符与常见空白分隔符；
// 其余非 ASCII（字母/汉字/emoji）按可打印直书。
static bool uni_printable(uint32_t cp) {
    if (cp < 0x7F)
        return cp >= 0x20;
    if (cp <= 0x9F)
        return false; // C1 控制
    if (cp == 0xA0)
        return false; // NBSP（Zs）
    if (uni_is_cf(cp))
        return false; // 格式字符（Cf）
    if (cp == 0x1680)
        return false;
    if (cp >= 0x2000 && cp <= 0x200A)
        return false; // 各类空格
    if (cp >= 0x2028 && cp <= 0x2029)
        return false; // Zl/Zp
    if (cp == 0x202F || cp == 0x205F || cp == 0x3000)
        return false; // Zs
    if (cp >= 0xD800 && cp <= 0xDFFF)
        return false; // 代理
    if (cp >= 0xE000 && cp <= 0xF8FF)
        return false; // 私用区 BMP
    if (cp >= 0xF0000 && cp <= 0xFFFFD)
        return false; // 私用区平面 15
    if (cp >= 0x100000 && cp <= 0x10FFFD)
        return false; // 私用区平面 16
    if (cp >= 0xFDD0 && cp <= 0xFDEF)
        return false; // 非字符
    if ((cp & 0xFFFE) == 0xFFFE)
        return false; // 每平面末两位非字符
    return true;
}

static Str *str_escape(VM &vm, Str *s) {
    char q = '\'';
    bool has_sq = false, has_dq = false;
    for (uint32_t i = 0; i < s->len; i++) {
        if (s->data[i] == '\'')
            has_sq = true;
        if (s->data[i] == '"')
            has_dq = true;
    }
    if (has_sq && !has_dq)
        q = '"';
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    sb.putc1(vm, q);
    for (uint32_t i = 0; i < s->len;) {
        unsigned char c = (unsigned char)s->data[i];
        if (c < 0x80) {
            i++;
            switch (c) {
            case '\n':
                sb.put(vm, "\\n", 2);
                break;
            case '\t':
                sb.put(vm, "\\t", 2);
                break;
            case '\r':
                sb.put(vm, "\\r", 2);
                break;
            case '\\':
                sb.put(vm, "\\\\", 2);
                break;
            default:
                if (c == (unsigned char)q) {
                    sb.putc1(vm, '\\');
                    sb.putc1(vm, (char)c);
                } else if (c < 0x20 || c == 0x7F)
                    sb.printfmt(vm, "\\x%02x", c);
                else
                    sb.putc1(vm, (char)c);
            }
            continue;
        }
        uint32_t adv = 1, cp = pyl_utf8_get((const uint8_t *)s->data + i, s->len - i, &adv);
        bool valid_fffd =
            adv == 3 && c == 0xEF && (unsigned char)s->data[i + 1] == 0xBF && (unsigned char)s->data[i + 2] == 0xBD;
        if (cp == 0xFFFD && !valid_fffd) { // 非法 UTF-8（str 不变量破口）
            if (adv == 3 && c == 0xED) {   // WTF-8 代理（chr(0xD800..0xDFFF)）：按 \uXXXX 转义
                uint32_t scp = ((c & 0x0Fu) << 12) | (((unsigned char)s->data[i + 1] & 0x3Fu) << 6) |
                               ((unsigned char)s->data[i + 2] & 0x3Fu);
                sb.printfmt(vm, "\\u%04x", scp);
                i += adv;
                continue;
            }
            for (uint32_t k = 0; k < adv; k++)
                sb.printfmt(vm, "\\x%02x", (unsigned char)s->data[i + k]);
            i += adv;
            continue;
        }
        i += adv;
        if (uni_printable(cp)) {
            sb.put(vm, s->data + (i - adv), adv);
        } else if (cp <= 0xFF) {
            sb.printfmt(vm, "\\x%02x", cp);
        } else if (cp <= 0xFFFF) {
            sb.printfmt(vm, "\\u%04x", cp);
        } else {
            sb.printfmt(vm, "\\U%08x", cp);
        }
    }
    sb.putc1(vm, q);
    return sb.finish(vm, false);
}

// bytes repr：b'..'（可打印 ASCII 直书；非打印/非 ASCII → \xHH；CPython 风格）
static Str *bytes_escape(VM &vm, const uint8_t *p, uint32_t n) {
    char q = '\'';
    bool has_sq = false, has_dq = false;
    for (uint32_t i = 0; i < n; i++) {
        if (p[i] == '\'')
            has_sq = true;
        if (p[i] == '"')
            has_dq = true;
    }
    if (has_sq && !has_dq)
        q = '"';
    StrBuf sb;
    sb.init();
    SbGuard sbg(vm, sb);
    sb.put(vm, "b", 1);
    sb.putc1(vm, q);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        switch (c) {
        case '\n':
            sb.put(vm, "\\n", 2);
            break;
        case '\t':
            sb.put(vm, "\\t", 2);
            break;
        case '\r':
            sb.put(vm, "\\r", 2);
            break;
        case '\\':
            sb.put(vm, "\\\\", 2);
            break;
        default:
            if (c == (uint8_t)q) {
                sb.putc1(vm, '\\');
                sb.putc1(vm, (char)c);
            } else if (c < 0x20 || c >= 0x7F)
                sb.printfmt(vm, "\\x%02x", c);
            else
                sb.putc1(vm, (char)c);
        }
    }
    sb.putc1(vm, q);
    return sb.finish(vm, false);
}

// dunder 返回值收口：__repr__/__str__ 必须返回 str（CPython 同）。
// 旧版直接 pyl_strvalue(r) 会：非 str 实例 → 再次进 __repr__ → C 栈无限递归 SIGSEGV。
static Str *dunder_text(VM &vm, Value r, const char *which) {
    if (v_is_ptr(r) && v_ptr(r)->tt == T_STR)
        return (Str *)v_ptr(r);
    pyl_error(vm, EXC_TYPE, "%s returned non-string (type %s)", which, pyl_type_name(vm, r));
}

// 容器 repr 的活跃路径环检测（审计-11 H10）：仅靠 depth>20 时，[a,a,a,a] 自引用会
// 展开 4^21 次（指数级 DoS）且输出不符合 Python 的 [...] 语义。活跃集合按对象地址
// 判环（只比较不解引用；搬迁导致地址变化最多多展开一层，循环引用仍会被下一层命中）。
// 顶层入口用 ReprActiveScope 记录水位：异常展开时由 CxxGuard 恢复计数。
struct ReprActive {
    GCObject *objs[64];
    uint32_t n = 0;
};
static thread_local ReprActive g_repr_active;
static inline bool repr_active_push(GCObject *o) {
    for (uint32_t i = 0; i < g_repr_active.n; i++)
        if (g_repr_active.objs[i] == o)
            return false; // 已在当前路径 → 循环引用
    if (g_repr_active.n >= (uint32_t)(sizeof(g_repr_active.objs) / sizeof(g_repr_active.objs[0])))
        return false; // 路径过深（depth 上限 20，正常不可达）：按循环处理防爆栈
    g_repr_active.objs[g_repr_active.n++] = o;
    return true;
}
struct ReprActivePop {
    ~ReprActivePop() {
        if (g_repr_active.n)
            g_repr_active.n--;
    }
};
struct ReprActiveScope {
    uint32_t saved;
    ReprActiveScope() : saved(g_repr_active.n) {}
    ~ReprActiveScope() { g_repr_active.n = saved; }
};

static Str *repr_impl(VM &vm, Value v, int depth) {
    if (depth > 20)
        return pyl_str_new(vm, "...", 3, false);
    if (v == VAL_NONE)
        return pyl_str_new(vm, "None", 4, true);
    if (v == VAL_TRUE)
        return pyl_str_new(vm, "True", 4, true);
    if (v == VAL_FALSE)
        return pyl_str_new(vm, "False", 5, true);
    if (v == VAL_UNDEF)
        return pyl_str_new(vm, "<undef>", 7, false);
    if (v_is_int(v))
        return int_to_str(vm, v_int(v));
    if (v_is_double(v))
        return dbl_repr(vm, v_dbl(v));
    if (!v_is_ptr(v))
        return pyl_str_new(vm, "?", 1, false);
    GCObject *o = v_ptr(v);
    switch (o->tt) {
    case T_INT64:
        return int_to_str(vm, ((Int64 *)o)->v);
    case T_BIGINT:
        return bi_to_str(vm, (BigInt *)o);
    case T_DECIMAL:
        return dec_to_repr(vm, (Decimal *)o);
    case T_STR:
        return str_escape(vm, (Str *)o);
    case T_BYTES:
        return bytes_escape(vm, (const uint8_t *)((Bytes *)o)->data, ((Bytes *)o)->len);
    case T_BYTEARRAY: { // bytearray(b'..') 包裹形态（CPython 一致）
        Str *inner = bytes_escape(vm, ((ByteArray *)o)->data, ((ByteArray *)o)->size);
        StrBuf sb;
        sb.init();
        SbGuard sbg(vm, sb);
        sb.put(vm, "bytearray(", 10);
        sb.put(vm, inner->data, inner->len);
        sb.putc1(vm, ')');
        return sb.finish(vm, false);
    }
    case T_LIST: {
        Root<Value> pself(RootLocalTag{}, vm, v); // 元素 __repr__ 可能清空外层容器并触发 GC：v 自动更新
        if (!repr_active_push(o))
            return pyl_str_new(vm, "[...]", 5, true);
        ReprActivePop rap;
        Root<Value> pe(vm, VAL_NONE);
        StrBuf sb;
        sb.init();
        SbGuard sbg(vm, sb);
        sb.putc1(vm, '[');
        for (uint32_t i = 0;; i++) {
            GCObject *o2 = v_ptr(v);
            if (!o2 || o2->tt != T_LIST)
                break;
            List *l = (List *)o2;
            if (i >= l->size)
                break;
            if (i)
                sb.put(vm, ", ", 2);
            Value elem = l->items[i];
            pe.rebind(elem);
            Str *s = repr_impl(vm, elem, depth + 1);
            sb.put(vm, s->data, s->len);
        }
        sb.putc1(vm, ']');
        return sb.finish(vm, false);
    }
    case T_TUPLE: {
        Root<Value> pself(RootLocalTag{}, vm, v); // 元素 __repr__ 可重入 GC：v 自动更新
        if (!repr_active_push(o))
            return pyl_str_new(vm, "(...)", 5, true);
        ReprActivePop rap;
        StrBuf sb;
        sb.init();
        SbGuard sbg(vm, sb);
        sb.putc1(vm, '(');
        for (uint32_t i = 0;; i++) {
            GCObject *o2 = v_ptr(v);
            if (!o2 || o2->tt != T_TUPLE)
                break;
            Tuple *t = (Tuple *)o2;
            if (i >= t->len)
                break;
            if (i)
                sb.put(vm, ", ", 2);
            Str *s = repr_impl(vm, t->items[i], depth + 1);
            sb.put(vm, s->data, s->len);
        }
        {
            GCObject *o2 = v_ptr(v);
            if (o2 && o2->tt == T_TUPLE && ((Tuple *)o2)->len == 1)
                sb.putc1(vm, ',');
        }
        sb.putc1(vm, ')');
        return sb.finish(vm, false);
    }
    case T_DICT: {
        Root<Value> pself(vm, v); // 嵌套字典：元素 __repr__ 可能清空外层容器并触发 GC
        if (!repr_active_push(o))
            return pyl_str_new(vm, "{...}", 5, true);
        ReprActivePop rap;
        StrBuf sb;
        sb.init();
        SbGuard sbg(vm, sb);
        sb.putc1(vm, '{');
        bool first = true;
        for (uint32_t i = 0;; i++) {
            Dict *d = (Dict *)v_ptr(pself.get());
            if (!d->entries || i >= d->esize)
                break;
            if (d->entries[i].k == VAL_UNDEF)
                continue;
            if (!first)
                sb.put(vm, ", ", 2);
            first = false;
            Value kv = d->entries[i].k, vv = d->entries[i].v;
            Root<Value> rk(vm, kv), rv(vm, vv);
            Str *k = repr_impl(vm, kv, depth + 1);
            Root<Value> rks(vm, v_ptrv(k)); // k 跨下方第二个 repr_impl 递归（可跑用户 __repr__）保活
            sb.put(vm, k->data, k->len);
            sb.put(vm, ": ", 2);
            Str *val = repr_impl(vm, rv.get(), depth + 1);
            sb.put(vm, val->data, val->len);
        }
        // 不因迭代期间字典被改而报错：CPython 的 dict_repr 在这种情况下照常完成（对拍）
        sb.putc1(vm, '}');
        return sb.finish(vm, false);
    }
    case T_MEMVIEW: {
        MemView *mv = (MemView *)o;
        return mv_is_released(mv) ? pyl_str_fmt(vm, "<released memory at 0x%llx>", (unsigned long long)(uintptr_t)o)
                                  : pyl_str_fmt(vm, "<memory at 0x%llx>", (unsigned long long)(uintptr_t)o);
    }
    case T_SHARED: {
        SharedObj *s = (SharedObj *)o;
        if (s->kind == SHARED_KIND_BUFFER)
            return pyl_str_fmt(vm, "<thread_shared.Buffer len=%u>", s->len);
        if (s->kind == SHARED_KIND_ARRAY)
            return pyl_str_fmt(vm, "<thread_shared.Array len=%u>", s->len);
        if (s->kind == SHARED_KIND_MAP)
            return pyl_str_fmt(vm, "<thread_shared.SharedMap cap=%u entries=%llu>", s->len,
                               (unsigned long long)pyl_thread_shared_map_count(s));
        if (pyl_shared_kind_is_sync(s->kind))
            return pyl_str_fmt(vm, "<thread_shared.%s>", ::pyl::ts_kind_name(s->kind));
        return pyl_str_fmt(vm, "<thread_shared.Queue capacity=%u>", s->len);
    }
    case T_MAPPINGPROXY: { // mappingproxy({...})
        MappingProxy *mp = (MappingProxy *)o;
        Value dv = v_ptrv(mp->d);
        Root<Value> pself(vm, v); // 保活视图及底层 d：下面 repr_impl(字典) 会重入（元素的 __repr__）
        Root<Value> pd(vm, dv);
        Str *inner = repr_impl(vm, dv, depth); // 字典 repr 自带 "{'k': v, ...}"，深度沿用（替换外层）
        StrBuf sb;
        sb.init();
        SbGuard sbg(vm, sb); // L3：多路径出口自动摘登记
        sb.put(vm, "mappingproxy(", 13);
        sb.put(vm, inner->data, inner->len);
        sb.put(vm, ")", 1);
        return sb.finish(vm, false);
    }
    case T_DICTVIEW: {
        DictView *dv = (DictView *)o;
        Root<Value> pself(vm, v);                                // 保活视图及底层 d，防元素 __repr__ 清外层容器并 GC
        if (!repr_active_push(o))                                // 同 set：活跃路径环检测防指数展开
            return pyl_str_new(vm, "dict_view(...)", 14, false); // 字面量长 14（M18）
        ReprActivePop rap;
        Root<Value> pe(vm, VAL_NONE);
        const char *head = dv->kind == 0 ? "dict_keys([" : dv->kind == 1 ? "dict_values([" : "dict_items([";
        StrBuf sb;
        sb.init();
        SbGuard sbg(vm, sb);
        sb.put(vm, head, (uint32_t)strlen(head));
        bool first = true;
        for (uint32_t i = 0;; i++) {
            dv = (DictView *)v_ptr(pself.get());
            Dict *d = dv->d;
            if (!d->entries || i >= d->esize)
                break;
            if (d->entries[i].k == VAL_UNDEF)
                continue;
            if (!first)
                sb.put(vm, ", ", 2);
            first = false;
            Str *es = nullptr; // R12：规范 §8 创建即 nullptr
            if (dv->kind == 0) {
                Value elem = d->entries[i].k;
                pe.rebind(elem);
                es = repr_impl(vm, elem, depth + 1);
            } else if (dv->kind == 1) {
                Value elem = d->entries[i].v;
                pe.rebind(elem);
                es = repr_impl(vm, elem, depth + 1);
            } else {
                Value kv[2] = {d->entries[i].k, d->entries[i].v};
                Value tup = v_ptrv(pyl_new_tuple(vm, kv, 2));
                pe.rebind(tup);
                es = repr_impl(vm, tup, depth + 1);
            }
            sb.put(vm, es->data, es->len);
        }
        sb.put(vm, "])", 2);
        return sb.finish(vm, false);
    }
    case T_RANGE: {
        Range *r = (Range *)o;
        if (r->start == 0 && r->step == 1)
            return pyl_str_fmt(vm, "range(%lld)", (long long)r->stop);
        if (r->step == 1)
            return pyl_str_fmt(vm, "range(%lld, %lld)", (long long)r->start, (long long)r->stop);
        return pyl_str_fmt(vm, "range(%lld, %lld, %lld)", (long long)r->start, (long long)r->stop, (long long)r->step);
    }
    case T_SLICE: {
        // 槽位原样存（3.12+ 不收窄）：印各分量的 repr——None 槽印 None，slice(2) → slice(None, 2, None)
        StrBuf sb;
        sb.init();
        SbGuard sbg(vm, sb);   // 分量 repr 可跑用户 __repr__（可长跳）
        Root<Value> ps(vm, v); // 用户 __repr__ 期间 slice 自身保活
        sb.put(vm, "slice(", 6);
        for (int i = 0; i < 3; i++) { // nogc: slice 已 pin（三分量可达）；每轮 repr_impl 产物直接入 sb，无 fresh 悬挂
            if (i)
                sb.put(vm, ", ", 2);
            Slice *s = (Slice *)v_ptr(ps.get());
            Value c = i == 0 ? s->start : (i == 1 ? s->stop : s->step);
            Str *part = repr_impl(vm, c, depth + 1);
            sb.put(vm, part->data, part->len);
        }
        sb.putc1(vm, ')');
        return sb.finish(vm, false);
    }
    case T_ARRAY:
        return arr_repr(vm, ::pyl::root_arg<Array>(vm, (Array *)o));
    case T_PARTIAL:
        return pyl_partial_repr(vm, v);
    case T_DEQUE:
        return pyl_deque_repr(vm, v);
    case T_DEFAULTDICT:
        return pyl_defaultdict_repr(vm, v);
    case T_TIMEDELTA:
        return pyl_timedelta_repr(vm, v);
    case T_DATETIME:
        return pyl_datetime_repr(vm, v);
    case T_FUNCTION: {
        Function *f = (Function *)o;
        return pyl_str_fmt(vm, "<function %s at %p>", f->p->name ? f->p->name->data : "<lambda>", (void *)o);
    }
    case T_NATIVE:
        return pyl_str_fmt(vm, "<built-in function %s>", ((Native *)o)->name ? ((Native *)o)->name->data : "?");
    case T_BOUND: {
        Bound *b = (Bound *)o;
        const char *inner = "<fn>";
        if (v_is_ptr(b->func)) {
            if (v_ptr(b->func)->tt == T_NATIVE)
                inner = ((Native *)v_ptr(b->func))->name ? ((Native *)v_ptr(b->func))->name->data : "?";
            else if (v_ptr(b->func)->tt == T_FUNCTION)
                inner =
                    ((Function *)v_ptr(b->func))->p->name ? ((Function *)v_ptr(b->func))->p->name->data : "<lambda>";
        }
        return pyl_str_fmt(vm, "<bound method %s>", inner);
    }
    case T_TYPE: {
        // 元类覆盖了 __repr__：以它为准（CPython：repr(C) 调 type(C).__repr__(C)）。
        Type *ty = (Type *)o;
        Type *meta = ty->meta ? ty->meta : vm.prim_types[PK_TYPE];
        if (meta != vm.prim_types[PK_TYPE]) {
            Value f = type_find_attr(vm, meta, pyl_str_c(vm, "__repr__"));
            if (v_is_ptr(f) && v_ptr(f)->tt == T_FUNCTION) {
                Value r = pyl_call(vm, f, &v, 1);
                Root<Value> pr(vm, r); // 用户 __repr__ 结果须跨错误分支的重入/异常构造保活（审计-11 H9）
                // 返回值须是 str（CPython：__repr__ must return a str, not int）
                if (!(v_is_ptr(pr.get()) && v_ptr(pr.get())->tt == T_STR)) {
                    Str *mn = meta->name ? meta->name : nullptr;
                    Str *mname = mn ? mn : pyl_str_c(vm, "?");
                    Str *qn = mname;
                    Value qv;
                    if (meta->dict &&
                        dict_get_str_internal(vm, ::pyl::root_arg(vm, meta->dict), pyl_str_c(vm, "__qualname__"), &qv) &&
                        v_is_ptr(qv) && v_ptr(qv)->tt == T_STR)
                        qn = (Str *)v_ptr(qv);
                    else if (meta->qualname)
                        qn = meta->qualname;
                    pyl_error(vm, EXC_TYPE, "%s.__repr__() must return a str, not %s", qn->data,
                              pyl_type_name(vm, pr.get()));
                }
                return (Str *)v_ptr(pr.get());
            }
        }
        // CPython 同型：静态（内建）类型只印类名 <class 'int'>
        Value mv, qv;
        Root<Value> pmv(vm, VAL_NONE), pqv(vm, VAL_NONE);
        if (ty->dict) {
            if (dict_get_str_internal(vm, ::pyl::root_arg(vm, ty->dict), pyl_rstr(vm, RID_MODULE), &mv) && v_is_ptr(mv) &&
                v_ptr(mv)->tt == T_STR && ((Str *)v_ptr(mv))->len)
                pmv.rebind(mv);
            if (ty->prim_kind == 0xFF && ty != vm.object_type &&
                dict_get_str_internal(vm, ::pyl::root_arg(vm, ty->dict), pyl_str_c(vm, "__qualname__"), &qv) && v_is_ptr(qv) &&
                v_ptr(qv)->tt == T_STR)
                pqv.rebind(qv);
        }
        const char *nm = ty->name ? ty->name->data : "?";
        const char *mod = nullptr;
        const char *qual = ty->qualname ? ty->qualname->data : nm;
        if (v_is_ptr(pmv.get()))
            mod = ((Str *)v_ptr(pmv.get()))->data;
        if (v_is_ptr(pqv.get()))
            qual = ((Str *)v_ptr(pqv.get()))->data;
        if (ty->prim_kind != 0xFF || ty == vm.object_type)
            qual = nm;
        if (!mod || strcmp(mod, "builtins") == 0)
            return pyl_str_fmt(vm, "<class '%s'>", qual);
        return pyl_str_fmt(vm, "<class '%s.%s'>", mod, qual);
    }
    case T_MODULE:
        return pyl_str_fmt(vm, "<module '%s'>", ((Module *)o)->name ? ((Module *)o)->name->data : "?");
    case T_COROUTINE:
        return pyl_str_new(vm, "<generator object>", 18, false);
    case T_ITER:
        return pyl_str_new(vm, "<iterator>", 10, false);
    case T_NATITER: {
        // 本仓迭代器 repr 惯例同 <iterator>，地址不可断言
        switch (((NatIter *)o)->kind) {
        case 1:
            return pyl_str_new(vm, "<map object>", 12, false);
        case 2:
            return pyl_str_new(vm, "<filter object>", 15, false);
        case 3:
            return pyl_str_new(vm, "<zip object>", 12, false);
        case 5:
            return pyl_str_new(vm, "<enumerate object>", 18, false);
        case 6:
        case 7:
            return pyl_str_new(vm, "<reversed object>", 17, false);
        default:
            return pyl_str_new(vm, "<callable_iterator object>", 26, false);
        }
    }
    case T_SUPER:
        return pyl_str_new(vm, "<super>", 7, false);
    case T_WRAPPER: {
        // 描述符三件套（真类型化轮）：property 无地址（引擎惯例）；classmethod/staticmethod 嵌函数 repr
        Wrapper *w = (Wrapper *)o;
        if (w->kind == W_PROPERTY)
            return pyl_str_new(vm, "<property object>", 16, false);
        const char *head = w->kind == W_CLASSMETHOD ? "<classmethod(" : "<staticmethod(";
        StrBuf sb;
        sb.init();
        SbGuard sbg(vm, sb);   // 内层 repr 可跑用户 __repr__（可长跳）
        Root<Value> pw(vm, v); // 期间 wrapper 自身保活
        sb.put(vm, head, (uint32_t)(w->kind == W_CLASSMETHOD ? 13 : 14));
        Str *inner = repr_impl(vm, w->a, depth + 1);
        sb.put(vm, inner->data, inner->len);
        sb.put(vm, ")>", 2);
        return sb.finish(vm, false);
    }
    case T_FILE: {
        File *f = (File *)o;
        if (f->closed)
            return pyl_str_new(vm, "<closed file>", 13, false);
        return pyl_str_fmt(vm, "<file %s%s>", f->writable ? "w" : "r", f->writable ? "" : "");
    }
    case T_FRAME:
        return mon_frame_repr(vm, (FrameObj *)o);
    case T_REGEX: {
        Regex *re = (Regex *)o;
        // pattern 为 Value——按 repr 规则转义（避免裸拷贝引号/控制字符/非法 UTF-8；M10）
        StrBuf sb;
        sb.init();
        SbGuard sbg(vm, sb);
        sb.put(vm, "re.compile(", 11);
        if (v_is_ptr(re->pattern) && v_ptr(re->pattern)->tt == T_STR) {
            Str *es = str_escape(vm, (Str *)v_ptr(re->pattern));
            sb.put(vm, es->data, es->len);
        } else {
            Str *es = bytes_escape(vm, (const uint8_t *)v_bl_data(re->pattern), v_bl_len(re->pattern));
            sb.put(vm, es->data, es->len);
        }
        sb.putc1(vm, ')');
        return sb.finish(vm, false);
    }
    case T_CHANNEL:
        return pyl_str_fmt(vm, "<Channel id=%d>", ((Channel *)o)->cid);
    case T_THREAD:
        return pyl_str_fmt(vm, "<Thread id=%d>", ((ThreadH *)o)->tid);
    case T_PLUGIN: {
        PluginObj *po = (PluginObj *)o;
        const pyl_obj_hooks *hk = po->hooks;
        if (hk && PYL_OBJ_HAS(hk, repr) && hk->repr) { // v5：插件 repr 钩子
            Root<Value> ppo(vm, v);                    // 钩子可重入 GC/搬迁，后读 hooks/type 须用根槽（M10）
            int err = 0;
            Value r = pyl_ext_hook_repr(vm, po, &err);
            if (!err && v_is_ptr(r) && v_ptr(r)->tt == T_STR)
                return (Str *)v_ptr(r);
            po = (PluginObj *)v_ptr(ppo.get());
            hk = po->hooks;
        }
        const char *tn =
            hk && hk->type_name ? hk->type_name : (po->type && po->type->name ? po->type->name->data : "plugin");
        return pyl_str_fmt(vm, "<plugin object %s>", tn);
    }
    case T_REMATCH: {
        ReMatch *m = (ReMatch *)o;
        bool is_bl = v_is_byteslike(m->subject);
        const char *p = is_bl ? (const char *)v_bl_data(m->subject) : ((Str *)v_ptr(m->subject))->data;
        uint32_t slen = is_bl ? v_bl_len(m->subject) : ((Str *)v_ptr(m->subject))->len;
        int32_t s0 = m->spans[0], s1 = m->spans[1];
        if (!p || s0 < 0 || s1 < s0 || (uint32_t)s1 > slen) {
            if (s0 < 0)
                s0 = 0;
            if ((uint32_t)s0 > slen)
                s0 = (int32_t)slen;
            if (s1 < s0)
                s1 = s0;
            if ((uint32_t)s1 > slen)
                s1 = (int32_t)slen;
        }
        // 匹配片段按 repr 规则转义（str 非法字节/bytes 非 ASCII 均安全，不破坏 Str 不变量；M10）
        StrBuf sb;
        sb.init();
        SbGuard sbg(vm, sb);
        sb.printfmt(vm, "<re.Match object; span=(%d, %d), match=", m->spans[0], m->spans[1]);
        if (!p || s1 <= s0) {
            sb.put(vm, is_bl ? "b''" : "''", is_bl ? 3 : 2);
        } else if (is_bl) {
            Str *es = bytes_escape(vm, (const uint8_t *)(p + s0), (uint32_t)(s1 - s0));
            sb.put(vm, es->data, es->len);
        } else {
            Str *raw = pyl_str_new(vm, p + s0, (uint32_t)(s1 - s0), false);
            Str *es = str_escape(vm, raw);
            sb.put(vm, es->data, es->len);
        }
        sb.putc1(vm, '>');
        return sb.finish(vm, false);
    }
    case T_SET: {
        GCObject *o0 = v_ptr(v);
        Set *s0 = (Set *)o0;
        bool frozen = s0->frozen != 0;
        if (s0->items && s0->items->elive == 0)
            return pyl_str_new(vm, frozen ? "frozenset()" : "set()", frozen ? 11 : 5, false);
        Root<Value> pself(RootLocalTag{}, vm, v); // 元素 __repr__ 可能清空外层容器并触发 GC：v 自动更新
        if (!repr_active_push(o0))                // 活跃路径环检测：多元素自引用会指数展开
            return pyl_str_new(vm, frozen ? "frozenset(...)" : "set(...)", frozen ? 14 : 8, false);
        ReprActivePop rap;
        Root<Value> pe(vm, VAL_NONE);
        StrBuf sb;
        sb.init();
        SbGuard sbg(vm, sb);
        if (frozen)
            sb.put(vm, "frozenset(", 10);
        sb.putc1(vm, '{');
        bool first = true;
        for (uint32_t i = 0;; i++) {
            GCObject *o2 = v_ptr(v);
            if (!o2 || o2->tt != T_SET)
                break;
            Set *s = (Set *)o2;
            if (!s->items || i >= s->items->esize)
                break;
            if (!s->items->entries || s->items->entries[i].k == VAL_UNDEF)
                continue;
            if (!first)
                sb.put(vm, ", ", 2);
            first = false;
            Value elem = s->items->entries[i].k;
            pe.rebind(elem);
            Str *es = repr_impl(vm, elem, depth + 1);
            sb.put(vm, es->data, es->len);
        }
        sb.putc1(vm, '}');
        if (frozen)
            sb.putc1(vm, ')');
        return sb.finish(vm, false);
    }
    case T_INSTANCE: {
        Instance *in = (Instance *)o;
        Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__repr__"));
        if (f != VAL_UNDEF) {
            // 传不钉：v 只作为实参传出，调用后不再解引用——无需 pin。
            Value r = pyl_call(vm, f, &v, 1);
            return dunder_text(vm, r, "__repr__"); // 收口前后无 GC 安全点（类型检查/可选转码）
        }
        return pyl_str_fmt(vm, "<%s object at %p>", pyl_type_name(vm, v), (void *)o);
    }
    default:
        return pyl_str_new(vm, "<object>", 8, false);
    }
}

Str *pyl_repr(VM &vm, Value v) {
    PYL_APICHECK_VALUE(vm, v, "pyl_repr");
    ReprActiveScope scope; // 异常展开经过 repr 时由守卫恢复活跃路径水位（审计-11 H10）
    return repr_impl(vm, v, 0);
}

Str *pyl_strvalue(VM &vm, Value v) {
    PYL_APICHECK_VALUE(vm, v, "pyl_strvalue");
    if (v_is_ptr(v) && v_ptr(v)->tt == T_STR)
        return (Str *)v_ptr(v);
    if (v_is_ptr(v) && v_ptr(v)->tt == T_DECIMAL)
        return dec_to_str(vm, (Decimal *)v_ptr(v));
    if (v_is_ptr(v) && v_ptr(v)->tt == T_TIMEDELTA)
        return pyl_timedelta_str(vm, v);
    if (v_is_ptr(v) && v_ptr(v)->tt == T_DATETIME)
        return pyl_datetime_str(vm, v);
    if (v_is_ptr(v) && v_ptr(v)->tt == T_INSTANCE) {
        Instance *in = (Instance *)v_ptr(v);
        const char *which = "__str__";
        Value f = type_find_attr(vm, in->type, pyl_str_c(vm, "__str__"));
        if (f == VAL_UNDEF) {
            which = "__repr__";
            f = type_find_attr(vm, in->type, pyl_str_c(vm, "__repr__"));
        }
        if (f != VAL_UNDEF) {
            // 传不钉：v 只作为实参传出，调用后不再解引用——无需 pin（str 快路径与本分支前均零开销）
            Value r = pyl_call(vm, f, &v, 1);
            return dunder_text(vm, r, which); // 收口前后无 GC 安全点（类型检查/可选转码）
        }
    }
    if (v_is_ptr(v) && v_ptr(v)->tt == T_PLUGIN) {
        PluginObj *po = (PluginObj *)v_ptr(v);
        const pyl_obj_hooks *hk = po->hooks;
        if (hk && PYL_OBJ_HAS(hk, str) && hk->str) {
            Root<Value> ppo(vm, v);
            int err = 0;
            Value r = pyl_ext_hook_str(vm, po, &err);
            if (!err && v_is_ptr(r) && v_ptr(r)->tt == T_STR)
                return (Str *)v_ptr(r);
        }
    }
    ReprActiveScope scope; // 异常展开经过 repr 时由守卫恢复活跃路径水位（审计-11 H10）
    return repr_impl(vm, v, 0);
}

} // namespace pyl
